module;

#include <common.hxx>
#include "FusionLog.hpp"
#include <psapi.h>
#include <tlhelp32.h>
#include <DbgHelp.h>
#include "inflate.hpp"
#include <mmsystem.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#pragma comment(lib, "winmm.lib") // timeBeginPeriod()/timeEndPeriod()

export module profiler;

import common;
import cpuscopes;

// A sampling profiler ([DEBUG] Profiler in the ini): a thread of its own stops the busiest threads of the game
// Profiler times a second for an instant each, takes where each one is (its instruction and the return addresses
// on its stack) and lets it go, and every ProfilerInterval seconds writes GTAIV.EFLC.FusionFix.Profiler.log: every
// thread's CPU time, and for the sampled ones the functions they were in (self) and the ones on their stack (total).
// Game functions are named by their address in the Complete Edition exe (base 0x400000), whatever base it got;
// FusionFix's by their names in its PDB (Symbols); others by their module and the nearest export.
//
// Two more things are kept over the whole session:
//  - every call stack sampled, with its count, written with each report to GTAIV.EFLC.FusionFix.Profiler.folded
//    (one line a stack, "thread;outermost;...;innermost count", the input of flame graph tools);
//  - each sampled thread's samples of the last seconds: a frame (from one CGame::Process to the next) longer than
//    ProfilerSpikeMs gets a block of its own in the log, where the main thread was in that frame and what the two
//    threads that worked most meanwhile worked on (the main thread mostly waits for the render thread then).
//
// While a thread is stopped only its context and a copy of the top of its stack are taken: nothing is allocated
// or locked then, as the stopped thread may hold the heap's lock or the loader's. Every read of memory that isn't
// ours (stacks, code, module headers) goes through a structured exception handler, so a bad one costs a sample, not
// the game, and an exception in the profiler's thread stops the profiler with a line in its log. Threads of the
// Social Club, Steam and overlays are never stopped: their own protection may end the game when one is.
//
// A session (Session, the debug server's "cpu_profile"): the profiler for a given number of seconds, at its own
// rate, threads and long frame length, started for it if the ini has it off and stopped after; the counts start
// afresh with it, the periodic reports wait meanwhile, and its report (as the log's, with more functions, the
// session's most common stacks and its long frames) is the answer, also written to the log as Profiler.Session,
// with the .folded file of the whole run.
namespace Profiler
{
    constexpr uint32_t StackCopy = 4096;    // bytes of a stopped thread's stack looked at for return addresses; 1 KB
                                            // lost the callers of functions with large frames (an _alloca of 768)
    constexpr uint32_t MaxFrames = 12;
    constexpr uint32_t TopFunctions = 20;

    int32_t nRate = 0;                      // samples a second of each sampled thread, 0: off
    int32_t nThreads = 4;                   // how many of the busiest threads are sampled
    int32_t nInterval = 30;                 // seconds a report
    std::atomic<int32_t> nSpikeMs = 50;     // a frame longer than this is reported on its own, 0: off
    std::atomic<bool> bRunning = false;
    std::atomic<bool> bThreadAlive = false; // the sampler's thread has not returned yet

    // A session's request and answer, between the debug server's thread and the sampler's
    export struct SessionSettings
    {
        int seconds = 10, rate = 1000, threads = 8, spikeMs = 50, functions = 40, stacks = 40, spikes = 10;
        bool includeWaits = false;
    };
    std::mutex sessionMutex;
    std::condition_variable sessionDone;
    bool bSessionAsked = false, bSessionAnswered = false, bStopAfterSession = false;
    SessionSettings session;
    std::string sessionAnswer;
    uint64_t nSessionNumber = 0, nSessionAnswered = 0;
    bool bInSession = false;                                // the sampler's thread is in one
    std::unordered_map<std::string, uint64_t> sessionFolded; // its stacks by count (key as `folded`'s)

    constexpr LONGLONG SpikeLongestMs = 3000;   // a longer gap between frames is a pause or a load
    constexpr uint32_t SpikesPerReport = 20;
    constexpr size_t FoldedLimit = 200000;      // different stacks kept, the rest counted as one

    // The frames: when each CGame::Process started, written by the main thread only
    constexpr uint32_t FrameRing = 256;
    LONGLONG frameTimes[FrameRing] = {};
    std::atomic<uint32_t> frameCount = 0;

    // Each sampled thread's last samples (about 16 s at 500 a second), by the sampler only: a long frame of the main
    // thread is told with what the others did meanwhile, the render thread it waited for above all
    struct RingSample
    {
        LONGLONG time = 0;
        uint32_t count = 0;
        uintptr_t frames[MaxFrames + 1] = {};
    };
    constexpr size_t RingSize = 8192;

    // System calls a thread waits in (ntdll's and win32u's exports with Wait, Delay or RemoveIoCompletion in their
    // name): a sample there is a thread waiting, not working
    std::unordered_set<uintptr_t> waitFunctions;
    bool IsWait(uintptr_t function) { return waitFunctions.contains(function); }

    // What the sampling costs the game: how long a thread is held stopped, and the work on each sample after
    uint64_t nCostSamples = 0;
    LONGLONG nHeldTicks = 0, nWorkTicks = 0;

    // Executable ranges of the loaded modules, and their exports
    struct Module
    {
        uintptr_t base = 0, end = 0;
        std::string name;
        bool game = false;
        std::vector<std::pair<uintptr_t, uintptr_t>> code;      // executable, committed
        std::vector<std::pair<uintptr_t, std::string>> exports; // sorted by address
    };
    std::vector<Module> modules;
    std::vector<std::pair<uintptr_t, uintptr_t>> codeRanges;   // every module's executable ranges, sorted

    void LoadExports(Module& module)
    {
        auto base = (uint8_t*)module.base;
        auto dos = (IMAGE_DOS_HEADER*)base;
        if (dos->e_magic != IMAGE_DOS_SIGNATURE)
            return;
        auto nt = (IMAGE_NT_HEADERS32*)(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXPORT)
            return;
        auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (!directory.VirtualAddress || !directory.Size)
            return;
        auto exports = (IMAGE_EXPORT_DIRECTORY*)(base + directory.VirtualAddress);
        auto names = (DWORD*)(base + exports->AddressOfNames);
        auto ordinals = (WORD*)(base + exports->AddressOfNameOrdinals);
        auto functions = (DWORD*)(base + exports->AddressOfFunctions);
        for (DWORD i = 0; i < exports->NumberOfNames; i++)
        {
            auto rva = functions[ordinals[i]];
            // Forwarders point into the export directory itself
            if (rva >= directory.VirtualAddress && rva < directory.VirtualAddress + directory.Size)
                continue;
            module.exports.emplace_back(module.base + rva, (const char*)(base + names[i]));
        }
        std::sort(module.exports.begin(), module.exports.end());
    }

    bool SafeLoadExports(Module& module)
    {
        __try
        {
            LoadExports(module);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    void LoadModules()
    {
        modules.clear();
        HMODULE handles[1024];
        DWORD needed = 0;
        auto process = GetCurrentProcess();
        if (!EnumProcessModules(process, handles, sizeof(handles), &needed))
            return;
        auto game = GetModuleHandleW(nullptr);
        for (DWORD i = 0; i < std::min<DWORD>(needed / sizeof(HMODULE), DWORD(std::size(handles))); i++)
        {
            MODULEINFO info{};
            char name[MAX_PATH] = {};
            if (!GetModuleInformation(process, handles[i], &info, sizeof(info)))
                continue;
            GetModuleBaseNameA(process, handles[i], name, sizeof(name));
            Module module;
            module.base = uintptr_t(info.lpBaseOfDll);
            module.end = module.base + info.SizeOfImage;
            module.name = name;
            module.game = handles[i] == game;
            for (uintptr_t address = module.base; address < module.end;)
            {
                MEMORY_BASIC_INFORMATION memory{};
                if (!VirtualQuery((void*)address, &memory, sizeof(memory)) || !memory.RegionSize)
                    break;
                auto regionEnd = std::min<uintptr_t>(module.end, uintptr_t(memory.BaseAddress) + memory.RegionSize);
                constexpr DWORD executable = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
                if (memory.State == MEM_COMMIT && (memory.Protect & executable) && !(memory.Protect & PAGE_GUARD))
                {
                    if (!module.code.empty() && module.code.back().second == address)
                        module.code.back().second = regionEnd;
                    else
                        module.code.emplace_back(address, regionEnd);
                }
                address = regionEnd;
            }
            if (!module.game && !SafeLoadExports(module))
                module.exports.clear();
            modules.push_back(std::move(module));
        }
        std::sort(modules.begin(), modules.end(), [](auto& a, auto& b) { return a.base < b.base; });
        codeRanges.clear();
        for (auto& module : modules)
            codeRanges.insert(codeRanges.end(), module.code.begin(), module.code.end());
        std::sort(codeRanges.begin(), codeRanges.end());

        waitFunctions.clear();
        for (auto& module : modules)
        {
            std::string name = module.name;
            std::transform(name.begin(), name.end(), name.begin(), [](char c) { return char(std::tolower((unsigned char)c)); });
            if (name != "ntdll.dll" && name != "win32u.dll")
                continue;
            for (auto& [address, exported] : module.exports)
                if (exported.find("Wait") != std::string::npos || exported.find("DelayExecution") != std::string::npos ||
                    exported.find("RemoveIoCompletion") != std::string::npos)
                    waitFunctions.insert(address);
        }
    }

    const Module* FindModule(uintptr_t address)
    {
        auto it = std::upper_bound(modules.begin(), modules.end(), address, [](uintptr_t a, const Module& m) { return a < m.base; });
        if (it == modules.begin())
            return nullptr;
        --it;
        return address < it->end ? &*it : nullptr;
    }

    // The executable range of a module that address is in
    const std::pair<uintptr_t, uintptr_t>* FindCode(const Module* module, uintptr_t address)
    {
        if (!module)
            return nullptr;
        for (auto& range : module->code)
            if (address >= range.first && address < range.second)
                return &range;
        return nullptr;
    }

    // The executable range address is in, of any module: most values on a stack are not code, so this is what
    // the stack's scan asks first, by a binary search over all ranges
    const std::pair<uintptr_t, uintptr_t>* CodeRange(uintptr_t address)
    {
        if (codeRanges.empty() || address < codeRanges.front().first || address >= codeRanges.back().second)
            return nullptr;
        auto it = std::upper_bound(codeRanges.begin(), codeRanges.end(), address, [](uintptr_t a, const auto& r) { return a < r.first; });
        if (it == codeRanges.begin())
            return nullptr;
        --it;
        return address < it->second ? &*it : nullptr;
    }

    // Whether the instruction before address is a call: 1 for E8 rel32, 2 for FF /2 as call reg, [reg], [reg+disp8],
    // [reg+disp32], [disp32] and with a SIB byte, 0 for none
    bool IsIndirectCall(const uint8_t* p);
    int CallBefore(uintptr_t address)
    {
        auto code = CodeRange(address);
        if (!code || address < code->first + 8)
            return 0;
        auto p = (const uint8_t*)address;
        if (p[-5] == 0xE8)
            return 1;
        return IsIndirectCall(p) ? 2 : 0;
    }

    bool IsIndirectCall(const uint8_t* p)
    {
        auto isCall = [](uint8_t modrm) { return ((modrm >> 3) & 7) == 2; };
        if (p[-2] == 0xFF && isCall(p[-1]) && (p[-1] >> 6) == 3)
            return true;
        if (p[-2] == 0xFF && isCall(p[-1]) && (p[-1] >> 6) == 0 && (p[-1] & 7) != 4 && (p[-1] & 7) != 5)
            return true;
        if (p[-3] == 0xFF && isCall(p[-2]) && (p[-2] >> 6) == 1 && (p[-2] & 7) != 4)
            return true;
        if (p[-3] == 0xFF && isCall(p[-2]) && (p[-2] >> 6) == 0 && (p[-2] & 7) == 4)
            return true;
        if (p[-4] == 0xFF && isCall(p[-3]) && (p[-3] >> 6) == 1 && (p[-3] & 7) == 4)
            return true;
        if (p[-6] == 0xFF && isCall(p[-5]) && ((p[-5] >> 6) == 2 || ((p[-5] >> 6) == 0 && (p[-5] & 7) == 5)) && (p[-5] & 7) != 4)
            return true;
        if (p[-7] == 0xFF && isCall(p[-6]) && ((p[-6] & 7) == 4) && ((p[-6] >> 6) == 2 || ((p[-6] >> 6) == 0 && (p[-5] & 7) == 5)))
            return true;
        return false;
    }

    // Where the function holding address starts: functions are 16-byte aligned with int3 padding before them
    // (or follow a ret right at their start), so the nearest such boundary below it, within 64 KB. In other modules a
    // nearer export below wins: the system call stubs of ntdll follow each other with no padding, and all of them
    // were named after the first
    std::unordered_map<uintptr_t, uintptr_t> functionStarts;
    uintptr_t FunctionStart(uintptr_t address)
    {
        if (auto it = functionStarts.find(address); it != functionStarts.end())
            return it->second;
        uintptr_t start = address;
        auto module = FindModule(address);
        if (auto code = FindCode(module, address))
        {
            uintptr_t found = 0;
            uintptr_t floor = std::max(code->first + 1, address > 0x10000 ? address - 0x10000 : 0);
            for (uintptr_t a = address & ~uintptr_t(15); a >= floor; a -= 16)
            {
                auto before = *(const uint8_t*)(a - 1);
                if (before == 0xCC || before == 0xC3)
                {
                    found = a;
                    break;
                }
            }
            if (!module->game)
            {
                auto it = std::upper_bound(module->exports.begin(), module->exports.end(), address,
                    [](uintptr_t a, const std::pair<uintptr_t, std::string>& e) { return a < e.first; });
                if (it != module->exports.begin() && std::prev(it)->first >= code->first && std::prev(it)->first > found)
                    found = std::prev(it)->first;
            }
            if (found)
                start = found;
        }
        functionStarts.emplace(address, start);
        return start;
    }

    // The function a direct call reaches, through a jmp rel32 or jmp [import] thunk
    uintptr_t CallTarget(uintptr_t target)
    {
        for (int hop = 0; hop < 2; hop++)
        {
            if (!FindCode(FindModule(target), target))
                break;
            auto p = (const uint8_t*)target;
            if (p[0] == 0xE9)
                target = target + 5 + *(const int32_t*)(p + 1);
            else if (p[0] == 0xFF && p[1] == 0x25)
            {
                auto slot = *(const uintptr_t*)(p + 2);
                auto module = FindModule(slot);
                if (!module)
                    break;
                target = *(const uintptr_t*)slot;
            }
            else
                break;
        }
        return FunctionStart(target);
    }

    // FusionFix's own functions by name, from its PDB through DbgHelp. A CI build carries the PDB inside the ASI
    // (release.bat's EmbedPDB: zlib data, then its size unpacked and packed as two u64 and "PDB_EMBED_V1" with four
    // zeros); it is unpacked once per build into %TEMP%\GTAIV.EFLC.FusionFix.Symbols\<the ASI's link time>, by a thread
    // of its own when the sampler starts, so the first report may wait for it a little. A local build's PDB is found
    // next to the ASI. Without one, the module and offset as before.
    namespace Symbols
    {
        using SymSetOptions_t = DWORD(WINAPI*)(DWORD);
        using SymGetOptions_t = DWORD(WINAPI*)();
        using SymInitializeW_t = BOOL(WINAPI*)(HANDLE, PCWSTR, BOOL);
        using SymLoadModuleExW_t = DWORD64(WINAPI*)(HANDLE, HANDLE, PCWSTR, PCWSTR, DWORD64, DWORD, PMODLOAD_DATA, DWORD);
        using SymFromAddr_t = BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO);

        // DbgHelp's handle of this session: any unique value when the process isn't invaded, kept apart from the
        // crash log's
        const HANDLE session = reinterpret_cast<HANDLE>(uintptr_t(0x46467379));
        SymFromAddr_t pSymFromAddr = nullptr;
        uintptr_t base = 0, end = 0;
        std::atomic<int> state = 0;     // 0 not started, 1 preparing, 2 ready, 3 none
        std::mutex mutex;               // DbgHelp is not thread-safe
        std::string status;

        constexpr char kMagic[] = "PDB_EMBED_V1";

        // The embedded PDB unpacked into `pdb`, unless it is there already; false when the ASI has none
        bool Unpack(const std::filesystem::path& asi, const std::filesystem::path& pdb)
        {
            std::ifstream in(asi, std::ios::binary | std::ios::ate);
            if (!in)
                return false;
            const uint64_t fileSize = uint64_t(in.tellg());
            if (fileSize < 64)
                return false;
            uint8_t trailer[32];
            in.seekg(std::streamoff(fileSize - sizeof(trailer)));
            in.read(reinterpret_cast<char*>(trailer), sizeof(trailer));
            if (!in || std::memcmp(trailer + 16, kMagic, sizeof(kMagic) - 1) != 0)
                return false;
            uint64_t rawSize, packedSize;
            std::memcpy(&rawSize, trailer, 8);
            std::memcpy(&packedSize, trailer + 8, 8);
            if (!packedSize || packedSize > fileSize - sizeof(trailer) || rawSize > (uint64_t(1) << 30))
                return false;
            std::error_code ec;
            if (std::filesystem::exists(pdb, ec) && std::filesystem::file_size(pdb, ec) == rawSize)
                return true;

            std::vector<uint8_t> packed(static_cast<size_t>(packedSize));
            in.seekg(std::streamoff(fileSize - sizeof(trailer) - packedSize));
            in.read(reinterpret_cast<char*>(packed.data()), std::streamsize(packed.size()));
            if (!in)
                return false;
            std::vector<uint8_t> raw;
            raw.reserve(size_t(rawSize));
            if (!Inflate::Zlib(packed.data(), packed.size(), raw, size_t(rawSize)) || raw.size() != rawSize)
            {
                status = "the PDB in the ASI could not be unpacked";
                return false;
            }
            // Written aside and renamed, so a game closed meanwhile leaves no half PDB to be taken for whole
            std::filesystem::create_directories(pdb.parent_path(), ec);
            auto part = pdb;
            part += L".part";
            {
                std::ofstream out(part, std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char*>(raw.data()), std::streamsize(raw.size()));
                if (!out)
                {
                    status = "the PDB could not be written to " + pdb.parent_path().string();
                    return false;
                }
            }
            std::filesystem::rename(part, pdb, ec);
            return !ec;
        }

        void Prepare()
        {
            HMODULE self = nullptr;
            MODULEINFO info{};
            wchar_t path[MAX_PATH] = {};
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&Prepare), &self) ||
                !GetModuleInformation(GetCurrentProcess(), self, &info, sizeof(info)) || !GetModuleFileNameW(self, path, MAX_PATH))
            {
                state = 3;
                return;
            }
            const std::filesystem::path asi = path;
            auto searchDir = asi.parent_path();
            auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(self);
            auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const uint8_t*>(self) + dos->e_lfanew);
            wchar_t temp[MAX_PATH] = {};
            if (GetTempPathW(MAX_PATH, temp))
            {
                auto dir = std::filesystem::path(temp) / L"GTAIV.EFLC.FusionFix.Symbols" / std::format(L"{:08x}", nt->FileHeader.TimeDateStamp);
                auto pdb = dir / asi.stem();
                pdb += L".pdb";
                if (Unpack(asi, pdb))
                    searchDir = dir;
            }

            auto dbghelp = LoadLibraryW(L"dbghelp.dll");
            auto pSymGetOptions = dbghelp ? reinterpret_cast<SymGetOptions_t>(GetProcAddress(dbghelp, "SymGetOptions")) : nullptr;
            auto pSymSetOptions = dbghelp ? reinterpret_cast<SymSetOptions_t>(GetProcAddress(dbghelp, "SymSetOptions")) : nullptr;
            auto pSymInitializeW = dbghelp ? reinterpret_cast<SymInitializeW_t>(GetProcAddress(dbghelp, "SymInitializeW")) : nullptr;
            auto pSymLoadModuleExW = dbghelp ? reinterpret_cast<SymLoadModuleExW_t>(GetProcAddress(dbghelp, "SymLoadModuleExW")) : nullptr;
            auto symFromAddr = dbghelp ? reinterpret_cast<SymFromAddr_t>(GetProcAddress(dbghelp, "SymFromAddr")) : nullptr;
            if (!pSymGetOptions || !pSymSetOptions || !pSymInitializeW || !pSymLoadModuleExW || !symFromAddr)
            {
                status = "dbghelp.dll is missing";
                state = 3;
                return;
            }
            std::lock_guard lock(mutex);
            pSymSetOptions(pSymGetOptions() | SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS);
            if (!pSymInitializeW(session, searchDir.c_str(), FALSE) ||
                !pSymLoadModuleExW(session, nullptr, asi.c_str(), nullptr, uintptr_t(self), info.SizeOfImage, nullptr, 0))
            {
                status = std::format("DbgHelp could not load the module (error {})", GetLastError());
                state = 3;
                return;
            }
            // Loaded from its own exports alone without the PDB: a name of one of ours that isn't exported tells
            alignas(SYMBOL_INFO) uint8_t buffer[sizeof(SYMBOL_INFO) + 256] = {};
            auto symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = 255;
            DWORD64 displacement = 0;
            if (!symFromAddr(session, uintptr_t(&Unpack), &displacement, symbol) || displacement != 0)
            {
                status = "no PDB of this build was found";
                state = 3;
                return;
            }
            base = uintptr_t(self);
            end = base + info.SizeOfImage;
            pSymFromAddr = symFromAddr;
            status = "from " + searchDir.string();
            state = 2;
        }

        // Once, on a thread of its own
        void Start()
        {
            int expected = 0;
            if (state.compare_exchange_strong(expected, 1))
                std::thread([]()
                {
                    Prepare();
                    FusionLog::Write("Profiler", "Symbols", "FusionFix's functions %s: %s\n", state == 2 ? "named" : "not named", status.c_str());
                }).detach();
        }

        // Before a report: the names are being got ready, for at most `ms`
        void Wait(DWORD ms)
        {
            for (DWORD waited = 0; state == 1 && waited < ms; waited += 50)
                Sleep(50);
        }

        // FusionFix's function at `address`, empty when unknown
        std::string Find(uintptr_t address)
        {
            if (state != 2 || address < base || address >= end)
                return {};
            alignas(SYMBOL_INFO) uint8_t buffer[sizeof(SYMBOL_INFO) + 512] = {};
            auto symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = 511;
            DWORD64 displacement = 0;
            {
                std::lock_guard lock(mutex);
                if (!pSymFromAddr(session, address, &displacement, symbol))
                    return {};
            }
            // Templates and lambdas can run to hundreds of characters
            std::string name(symbol->Name, std::min<size_t>(symbol->NameLen, 160));
            if (symbol->NameLen > 160)
                name += "...";
            return displacement ? std::format("FusionFix!{}+{:#x}", name, displacement) : "FusionFix!" + name;
        }
    }

    std::string Name(uintptr_t function)
    {
        auto module = FindModule(function);
        if (!module)
            return std::format("{:#x}", function);
        if (module->game)
            return std::format("GTAIV {:#x}", function - module->base + 0x400000);
        if (auto named = Symbols::Find(function); !named.empty())
            return named;
        auto it = std::upper_bound(module->exports.begin(), module->exports.end(), function,
            [](uintptr_t a, const std::pair<uintptr_t, std::string>& e) { return a < e.first; });
        if (it != module->exports.begin())
        {
            --it;
            if (function - it->first < 0x4000)
                return function == it->first ? std::format("{}!{}", module->name, it->second)
                                             : std::format("{}!{}+{:#x}", module->name, it->second, function - it->first);
        }
        return std::format("{}+{:#x}", module->name, function - module->base);
    }

    // Threads
    using NtQueryInformationThread_t = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    NtQueryInformationThread_t pNtQueryInformationThread = nullptr;
    using GetThreadDescription_t = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    GetThreadDescription_t pGetThreadDescription = nullptr;

    struct Thread
    {
        DWORD id = 0;
        HANDLE handle = nullptr;
        std::string name;
        uint64_t cpuLast = 0, cpuSecond = 0, cpuInterval = 0;
        bool alive = false, sampled = false, main = false, excluded = false;
        uintptr_t stackLow = 0, stackHigh = 0;  // the committed region the stack was last found in
        uint32_t samples = 0;
        std::unordered_map<uintptr_t, uint32_t> self, total;
        std::vector<RingSample> ring;
        uint64_t ringCount = 0;
    };

    // The session's stacks: thread id and frames, innermost first, as bytes
    std::unordered_map<std::string, uint64_t> folded;
    std::unordered_map<DWORD, std::string> foldedNames;
    uint64_t foldedOther = 0;
    std::unordered_map<DWORD, Thread> threads;

    uint64_t CpuTime(HANDLE handle)
    {
        FILETIME creation, exit, kernel, user;
        if (!GetThreadTimes(handle, &creation, &exit, &kernel, &user))
            return 0;
        return (uint64_t(kernel.dwHighDateTime) << 32 | kernel.dwLowDateTime) + (uint64_t(user.dwHighDateTime) << 32 | user.dwLowDateTime);
    }

    // Threads that are never stopped, by the module they started in
    bool Excluded(HANDLE handle)
    {
        uintptr_t start = 0;
        if (!pNtQueryInformationThread || pNtQueryInformationThread(handle, 9, &start, sizeof(start), nullptr) < 0)
            return false;
        auto module = FindModule(start);
        if (!module)
            return false;
        std::string name = module->name;
        std::transform(name.begin(), name.end(), name.begin(), [](char c) { return char(std::tolower((unsigned char)c)); });
        if (name.find("overlay") != std::string::npos)
            return true;
        for (auto prefix : { "socialclub", "steam", "mtlx", "rgsc", "discord", "rtss", "nvspcap" })
            if (name.starts_with(prefix))
                return true;
        return false;
    }

    std::string ThreadName(DWORD id, HANDLE handle)
    {
        std::string name;
        if (pGetThreadDescription)
        {
            PWSTR description = nullptr;
            if (SUCCEEDED(pGetThreadDescription(handle, &description)) && description)
            {
                for (auto p = description; *p; p++)
                    name += *p < 0x80 ? char(*p) : '?';
                LocalFree(description);
            }
        }
        uintptr_t start = 0;
        if (pNtQueryInformationThread)
            pNtQueryInformationThread(handle, 9 /* ThreadQuerySetWin32StartAddress */, &start, sizeof(start), nullptr);
        auto at = start ? Name(start) : std::string("?");
        if (id == CpuScopes::MainThreadId())
            return name.empty() ? "main, " + at : name + ", main, " + at;
        return name.empty() ? at : name + ", " + at;
    }

    // Once a second: new threads in, ended ones out, the CPU time of each, and the busiest picked for sampling
    void RefreshThreads()
    {
        for (auto& [id, thread] : threads)
            thread.alive = false;
        auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot != INVALID_HANDLE_VALUE)
        {
            THREADENTRY32 entry{ sizeof(entry) };
            auto self = GetCurrentThreadId();
            auto process = GetCurrentProcessId();
            for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry))
            {
                if (entry.th32OwnerProcessID != process || entry.th32ThreadID == self)
                    continue;
                auto& thread = threads[entry.th32ThreadID];
                if (!thread.handle)
                {
                    thread.id = entry.th32ThreadID;
                    thread.handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
                    if (!thread.handle)
                    {
                        threads.erase(entry.th32ThreadID);
                        continue;
                    }
                    thread.name = ThreadName(thread.id, thread.handle);
                    thread.excluded = Excluded(thread.handle);
                    if (thread.excluded)
                        thread.name += " (not sampled)";
                    thread.cpuLast = CpuTime(thread.handle);
                }
                thread.alive = true;
                if (!thread.main && thread.id == CpuScopes::MainThreadId())
                {
                    thread.main = true;
                    thread.name = ThreadName(thread.id, thread.handle);
                }
                auto cpu = CpuTime(thread.handle);
                thread.cpuSecond = cpu - std::min(cpu, thread.cpuLast);
                thread.cpuInterval += thread.cpuSecond;
                thread.cpuLast = cpu;
            }
            CloseHandle(snapshot);
        }
        for (auto it = threads.begin(); it != threads.end();)
        {
            if (!it->second.alive && !it->second.samples && !it->second.cpuInterval)
            {
                CloseHandle(it->second.handle);
                it = threads.erase(it);
            }
            else
                ++it;
        }

        std::vector<Thread*> busiest;
        for (auto& [id, thread] : threads)
        {
            thread.sampled = false;
            if (thread.alive && !thread.excluded && thread.cpuSecond > 100000) // 10 ms of the last second
                busiest.push_back(&thread);
        }
        std::sort(busiest.begin(), busiest.end(), [](auto a, auto b) { return a->cpuSecond > b->cpuSecond; });
        for (size_t i = 0; i < busiest.size() && i < size_t(nThreads); i++)
            busiest[i]->sampled = true;
    }

    // Reads of memory that isn't ours: false when it faulted
    bool SafeCopy(void* to, const void* from, size_t size)
    {
        __try
        {
            memcpy(to, from, size);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    // The function the thread is in and its callers from the copy of its stack. A return address after a direct
    // call counts only if that call goes to the function found below it: older return addresses left deeper on the
    // stack fail that. Three refused in a row (a tail call breaks the chain) and the next one is taken anyway.
    // Indirect calls can't be checked and are taken
    uint32_t Walk(uintptr_t eip, const uint8_t* stack, uint32_t copied, uintptr_t* frames)
    {
        uint32_t count = 0;
        frames[count++] = FunctionStart(eip);
        uint32_t refused = 0;
        for (uint32_t offset = 0; offset + 4 <= copied && count <= MaxFrames; offset += 4)
        {
            uintptr_t value = *(const uint32_t*)(stack + offset);
            int call = CallBefore(value);
            if (!call)
                continue;
            if (call == 1 && refused < 3 && CallTarget(value + *(const int32_t*)(value - 4)) != frames[count - 1])
            {
                refused++;
                continue;
            }
            refused = 0;
            frames[count++] = FunctionStart(value);
        }
        return count;
    }

    // 0 when reading the code faulted
    uint32_t SafeWalk(uintptr_t eip, const uint8_t* stack, uint32_t copied, uintptr_t* frames)
    {
        __try
        {
            return Walk(eip, stack, copied, frames);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return 0;
        }
    }

    // A fault reading code is most likely a module unloaded since the list was taken (the WMI ones come and go in
    // the menu): the list is taken again before the next samples
    uint32_t nFaults = 0;
    bool bModulesStale = false;

    // One sample of a thread: stopped, its instruction and the top of its stack copied, let go
    void Sample(Thread& thread, std::string& stackKey)
    {
        alignas(16) uint8_t stack[StackCopy];
        uint32_t copied = 0;
        CONTEXT context{};
        context.ContextFlags = CONTEXT_CONTROL;
        LARGE_INTEGER time, held, resumed, done;
        QueryPerformanceCounter(&held);
        if (SuspendThread(thread.handle) == DWORD(-1))
        {
            thread.alive = false;
            return;
        }
        // A thread that ended since the last look: its stack may be gone
        DWORD exitCode = 0;
        if (!GetExitCodeThread(thread.handle, &exitCode) || exitCode != STILL_ACTIVE)
        {
            ResumeThread(thread.handle);
            thread.alive = false;
            return;
        }
        bool ok = GetThreadContext(thread.handle, &context) != FALSE;
        QueryPerformanceCounter(&time);
        if (ok)
        {
            uintptr_t esp = context.Esp;
            if (esp < thread.stackLow || esp >= thread.stackHigh)
            {
                MEMORY_BASIC_INFORMATION memory{};
                if (VirtualQuery((void*)esp, &memory, sizeof(memory)) && memory.State == MEM_COMMIT && !(memory.Protect & PAGE_GUARD))
                {
                    thread.stackLow = uintptr_t(memory.BaseAddress);
                    thread.stackHigh = thread.stackLow + memory.RegionSize;
                }
                else
                    thread.stackLow = thread.stackHigh = 0;
            }
            if (esp >= thread.stackLow && esp < thread.stackHigh)
            {
                copied = uint32_t(std::min<uintptr_t>(StackCopy, thread.stackHigh - esp)) & ~3u;
                if (!SafeCopy(stack, (void*)esp, copied))
                {
                    copied = 0;
                    thread.stackLow = thread.stackHigh = 0;
                    nFaults++;
                }
            }
        }
        ResumeThread(thread.handle);
        QueryPerformanceCounter(&resumed);
        nHeldTicks += resumed.QuadPart - held.QuadPart;
        if (!ok)
            return;

        uintptr_t frames[MaxFrames + 1];
        uint32_t count = SafeWalk(context.Eip, stack, copied, frames);
        if (!count)
        {
            nFaults++;
            bModulesStale = true;
            return;
        }
        thread.samples++;
        thread.self[frames[0]]++;
        for (uint32_t i = 0; i < count; i++)
        {
            bool seen = false;
            for (uint32_t j = 0; j < i && !seen; j++)
                seen = frames[j] == frames[i];
            if (!seen)
                thread.total[frames[i]]++;
        }

        // The lifetime and session histograms use identical binary keys.
        // Reuse the sampler's scratch string for repeated stacks.
        stackKey.assign(reinterpret_cast<const char*>(&thread.id), sizeof(thread.id));
        stackKey.append(reinterpret_cast<const char*>(frames), count * sizeof(uintptr_t));
        const auto record = [&](auto& histogram)
        {
            if (histogram.size() < FoldedLimit)
            {
                ++histogram[stackKey];
                return true;
            }
            const auto it = histogram.find(stackKey);
            if (it == histogram.end()) return false;
            ++it->second;
            return true;
        };
        if (!record(folded)) ++foldedOther;
        foldedNames.try_emplace(thread.id, thread.name);
        if (bInSession) record(sessionFolded);

        if (nSpikeMs > 0)
        {
            if (thread.ring.empty())
                thread.ring.resize(RingSize);
            auto& sample = thread.ring[thread.ringCount++ % RingSize];
            sample.time = time.QuadPart;
            sample.count = count;
            std::copy_n(frames, count, sample.frames);
        }
        QueryPerformanceCounter(&done);
        nWorkTicks += done.QuadPart - resumed.QuadPart;
        nCostSamples++;
    }

    std::string Stack(const uintptr_t* frames, uint32_t count, const char* separator)
    {
        std::string text;
        for (uint32_t i = 0; i < count; i++)
        {
            if (i)
                text += separator;
            text += Name(frames[i]);
        }
        return text;
    }

    // The session's stacks to the .folded file, outermost first; the file is written whole each time
    void WriteFolded()
    {
        Symbols::Wait(30000);
        auto path = FusionLog::PathFor("Profiler", L".folded");
        FILE* file = nullptr;
        if (_wfopen_s(&file, path.c_str(), L"wb") || !file)
            return;
        std::unordered_map<uintptr_t, std::string> names;
        auto name = [&](uintptr_t function) -> const std::string&
        {
            auto it = names.find(function);
            if (it == names.end())
                it = names.emplace(function, Name(function)).first;
            return it->second;
        };
        for (auto& [key, count] : folded)
        {
            DWORD id = *(const DWORD*)key.data();
            auto frames = (const uintptr_t*)(key.data() + sizeof(DWORD));
            uint32_t n = uint32_t((key.size() - sizeof(DWORD)) / sizeof(uintptr_t));
            std::string line = std::format("tid {} {}", id, foldedNames[id]);
            for (uint32_t i = n; i-- > 0;)
            {
                line += ';';
                line += name(frames[i]);
            }
            line += std::format(" {}\n", count);
            fwrite(line.data(), 1, line.size(), file);
        }
        if (foldedOther)
        {
            auto line = std::format("[stacks past {}] {}\n", FoldedLimit, foldedOther);
            fwrite(line.data(), 1, line.size(), file);
        }
        fclose(file);
    }

    // A long frame: where the main thread was between its start and end, and the other threads busiest meanwhile;
    // during a session also kept for its answer (the longest ones)
    uint32_t nSpikes = 0, nSpikesSkipped = 0;
    std::vector<std::pair<double, std::string>> sessionSpikes;

    // One thread's samples in [start, end]: how many, how many working, and what it did while working
    struct Window
    {
        uint32_t samples = 0, working = 0;
        std::unordered_map<uintptr_t, uint32_t> self;
        std::unordered_map<std::string, uint32_t> stacks;
    };

    Window Gather(const Thread& thread, LONGLONG start, LONGLONG end, bool waitsToo)
    {
        Window window;
        if (thread.ring.empty())
            return window;
        uint64_t first = thread.ringCount > RingSize ? thread.ringCount - RingSize : 0;
        for (uint64_t i = first; i < thread.ringCount; i++)
        {
            auto& sample = thread.ring[i % RingSize];
            if (sample.time < start || sample.time > end || !sample.count)
                continue;
            window.samples++;
            bool waiting = IsWait(sample.frames[0]);
            window.working += !waiting;
            if (waiting && !waitsToo)
                continue;
            window.self[sample.frames[0]]++;
            window.stacks[std::string((const char*)sample.frames, sample.count * sizeof(uintptr_t))]++;
        }
        return window;
    }

    void Describe(std::string& text, const Window& window, uint32_t of, size_t functions, size_t paths)
    {
        std::vector<std::pair<uintptr_t, uint32_t>> top(window.self.begin(), window.self.end());
        std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.second > b.second; });
        text += "    in (self):\n";
        for (size_t i = 0; i < top.size() && i < functions; i++)
            text += std::format("      {:5.1f}%  {}\n", top[i].second * 100.0 / of, Name(top[i].first));
        std::vector<std::pair<std::string, uint32_t>> sorted(window.stacks.begin(), window.stacks.end());
        std::sort(sorted.begin(), sorted.end(), [](auto& a, auto& b) { return a.second > b.second; });
        text += "    stacks (innermost first):\n";
        for (size_t i = 0; i < sorted.size() && i < paths; i++)
            text += std::format("      {:5.1f}%  {}\n", sorted[i].second * 100.0 / of,
                Stack((const uintptr_t*)sorted[i].first.data(), uint32_t(sorted[i].first.size() / sizeof(uintptr_t)), " < "));
    }

    void ReportSpike(LONGLONG start, LONGLONG end, LONGLONG frequency)
    {
        if (nSpikes >= SpikesPerReport && !bInSession)
        {
            nSpikesSkipped++;
            return;
        }
        nSpikes++;
        std::string text = std::format("frame of {:.1f} ms\n", double(end - start) * 1000.0 / double(frequency));
        const DWORD mainId = CpuScopes::MainThreadId();
        if (auto main = threads.find(mainId); main != threads.end())
        {
            auto window = Gather(main->second, start, end, true);
            text += std::format("  main thread: {} samples, working {:.0f}%\n", window.samples,
                window.samples ? window.working * 100.0 / window.samples : 0.0);
            if (window.samples)
                Describe(text, window, window.samples, 10, 5);
        }
        // The others by their work in it, waits left out: the two that worked most
        std::vector<std::pair<const Thread*, Window>> others;
        for (auto& [id, thread] : threads)
            if (id != mainId)
                if (auto window = Gather(thread, start, end, false); window.working >= 3)
                    others.emplace_back(&thread, std::move(window));
        std::sort(others.begin(), others.end(), [](auto& a, auto& b) { return a.second.working > b.second.working; });
        for (size_t i = 0; i < others.size() && i < 2; i++)
        {
            auto& [thread, window] = others[i];
            text += std::format("  tid {} ({}): {} samples, working {:.0f}%, what it worked on:\n", thread->id, thread->name,
                window.samples, window.working * 100.0 / window.samples);
            Describe(text, window, window.samples, 6, 3);
        }
        if (nSpikes <= SpikesPerReport)
            FusionLog::WriteText("Profiler", "Spike", text);
        if (bInSession)
            sessionSpikes.emplace_back(double(end - start) * 1000.0 / double(frequency), std::move(text));
    }

    // Frames that ended since the last look, the long ones reported
    uint32_t framesSeen = 0;
    void CheckFrames(LONGLONG frequency)
    {
        uint32_t count = frameCount.load(std::memory_order_acquire);
        uint32_t from = std::max<uint32_t>({ framesSeen, 1u, count > FrameRing - 1 ? count - (FrameRing - 1) : 0u });
        for (uint32_t i = from; i < count; i++)
        {
            LONGLONG start = frameTimes[(i - 1) % FrameRing], end = frameTimes[i % FrameRing];
            LONGLONG ms = (end - start) * 1000 / frequency;
            if (ms >= nSpikeMs && ms < SpikeLongestMs)
                ReportSpike(start, end, frequency);
        }
        framesSeen = count;
    }

    uint64_t selfCpuLast = 0;
    void ClearCounts();

    // The report of the last `seconds`: each thread's CPU time, the sampled threads' busiest `functions`; the counts
    // start over
    std::string ReportText(double seconds, size_t functions)
    {
        // The PDB unpacked at the sampler's start is usually ready long before
        Symbols::Wait(30000);
        auto selfCpu = CpuTime(GetCurrentThread());
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        double perSample = nCostSamples ? 1.0e6 / double(frequency.QuadPart) / double(nCostSamples) : 0.0;
        std::string text = std::format("{:.1f} s, {} samples a second of the {} busiest threads; the profiler itself took {:.1f}% of a core, "
            "a thread held stopped {:.1f} us a sample, {:.1f} us of work on it after\n",
            seconds, nRate, nThreads, (selfCpu - selfCpuLast) * 100.0 / (seconds * 1.0e7), double(nHeldTicks) * perSample, double(nWorkTicks) * perSample);
        selfCpuLast = selfCpu;
        nCostSamples = 0;
        nHeldTicks = nWorkTicks = 0;
        std::vector<Thread*> order;
        for (auto& [id, thread] : threads)
            if (thread.cpuInterval || thread.samples)
                order.push_back(&thread);
        std::sort(order.begin(), order.end(), [](auto a, auto b) { return a->cpuInterval > b->cpuInterval; });

        text += "CPU time by thread:\n";
        for (auto thread : order)
            if (thread->cpuInterval * 100.0 / (seconds * 1.0e7) >= 0.5)
                text += std::format("  {:6.1f}%  tid {:5}  {}\n", thread->cpuInterval * 100.0 / (seconds * 1.0e7), thread->id, thread->name);

        auto top = [&](const std::unordered_map<uintptr_t, uint32_t>& counts, uint32_t samples, const char* title)
        {
            std::vector<std::pair<uintptr_t, uint32_t>> sorted(counts.begin(), counts.end());
            std::sort(sorted.begin(), sorted.end(), [](auto& a, auto& b) { return a.second > b.second; });
            text += std::format("    {}:\n", title);
            for (size_t i = 0; i < sorted.size() && i < functions; i++)
                text += std::format("      {:5.1f}%  {}\n", sorted[i].second * 100.0 / samples, Name(sorted[i].first));
        };
        for (auto thread : order)
        {
            if (!thread->samples)
                continue;
            text += std::format("tid {} ({}), {} samples, CPU {:.1f}%\n", thread->id, thread->name, thread->samples,
                thread->cpuInterval * 100.0 / (seconds * 1.0e7));
            top(thread->self, thread->samples, "in (self)");
            top(thread->total, thread->samples, "on the stack (total)");
        }
        if (nSpikeMs > 0)
            text += std::format("frames over {} ms: {} reported{}\n", nSpikeMs.load(), nSpikes,
                nSpikesSkipped ? std::format(", {} more not ({} at most a report)", nSpikesSkipped, SpikesPerReport) : std::string());
        nSpikes = nSpikesSkipped = 0;
        if (nFaults)
            text += std::format("samples dropped on a fault reading memory: {}\n", nFaults);
        nFaults = 0;
        ClearCounts();
        return text;
    }

    void Report(double seconds)
    {
        FusionLog::WriteText("Profiler", "Report", ReportText(seconds, TopFunctions));
        WriteFolded();
    }

    // The session's answer: the report, its most common stacks (outermost first, as a flame graph reads), its
    // longest frames
    std::string SessionText(double seconds)
    {
        std::string text = ReportText(seconds, size_t(session.functions));
        if (session.includeWaits)
            text = std::format("Frame threads including waits (0 if unknown)  main {}  render {}\n",
                CpuScopes::MainThreadId(), CpuScopes::RenderThreadId()) + text;
        std::vector<std::pair<const std::string*, uint64_t>> sorted;
        uint64_t all = 0;
        for (auto& [key, count] : sessionFolded)
        {
            sorted.emplace_back(&key, count);
            all += count;
        }
        std::sort(sorted.begin(), sorted.end(), [](auto& a, auto& b) { return a.second > b.second; });
        text += std::format("most common stacks ({} samples; thread, then outermost to innermost):\n", all);
        for (size_t i = 0; i < sorted.size() && i < size_t(session.stacks); i++)
        {
            const std::string& key = *sorted[i].first;
            DWORD id = *(const DWORD*)key.data();
            auto frames = (const uintptr_t*)(key.data() + sizeof(DWORD));
            uint32_t n = uint32_t((key.size() - sizeof(DWORD)) / sizeof(uintptr_t));
            std::string line = std::format("  {:5.1f}%  tid {}", sorted[i].second * 100.0 / double((std::max)(all, uint64_t(1))), id);
            for (uint32_t k = n; k-- > 0;)
                line += (k + 1 == n ? ": " : " > ") + Name(frames[k]);
            text += line + "\n";
        }
        std::sort(sessionSpikes.begin(), sessionSpikes.end(), [](auto& a, auto& b) { return a.first > b.first; });
        text += std::format("frames over {} ms: {}{}\n", nSpikeMs.load(), sessionSpikes.size(),
            sessionSpikes.empty() ? std::string() : std::format(", the {} longest:", (std::min)(sessionSpikes.size(), size_t(session.spikes))));
        for (size_t i = 0; i < sessionSpikes.size() && i < size_t(session.spikes); i++)
            text += sessionSpikes[i].second;
        return text;
    }

    void ClearCounts()
    {
        for (auto& [id, thread] : threads)
        {
            thread.samples = 0;
            thread.cpuInterval = 0;
            thread.self.clear();
            thread.total.clear();
        }
    }

    void Loop();

    // The profiler's thread: an exception here would end the game without a word (std::terminate), so it ends the
    // profiler instead, said in its log
    void Run()
    {
        timeBeginPeriod(1);
        try
        {
            Loop();
        }
        catch (const std::exception& e)
        {
            FusionLog::Write("Profiler", "Stopped", "exception: %s\n", e.what());
        }
        catch (...)
        {
            FusionLog::Write("Profiler", "Stopped", "unknown exception\n");
        }
        timeEndPeriod(1);
        bRunning = false;
        // A session still waiting gets an answer
        {
            std::lock_guard lock(sessionMutex);
            if (bSessionAsked || bInSession)
            {
                bSessionAsked = bInSession = false;
                sessionAnswer = "the profiler stopped (see Profiler.Stopped in its log)";
                bSessionAnswered = false;
                nSessionAnswered = nSessionNumber;
            }
        }
        sessionDone.notify_all();
        bThreadAlive = false;
    }

    void Loop()
    {
        LoadModules();
        Symbols::Start();
        auto ntdll = GetModuleHandleW(L"ntdll.dll");
        pNtQueryInformationThread = ntdll ? (NtQueryInformationThread_t)GetProcAddress(ntdll, "NtQueryInformationThread") : nullptr;
        auto kernelBase = GetModuleHandleW(L"KernelBase.dll");
        pGetThreadDescription = kernelBase ? (GetThreadDescription_t)GetProcAddress(kernelBase, "GetThreadDescription") : nullptr;
        if (!pGetThreadDescription)
            pGetThreadDescription = (GetThreadDescription_t)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        FusionLog::Write("Profiler", "Settings", "sampler running, %u modules\n", uint32_t(modules.size()));

        LARGE_INTEGER frequency, now, lastRefresh, lastReport, next;
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&now);
        lastRefresh = lastReport = next = now;
        selfCpuLast = CpuTime(GetCurrentThread());
        RefreshThreads();
        uint64_t moduleRefresh = 0;
        std::string stackKey;
        stackKey.reserve(sizeof(DWORD) + (MaxFrames + 1) * sizeof(uintptr_t));
        LARGE_INTEGER sessionStart{};
        SessionSettings before;     // the ini's, put back after a session
        while (bRunning)
        {
            // A session asked for: its settings, the counts afresh; ended: its answer, the ini's settings back
            {
                std::unique_lock lock(sessionMutex);
                if (bSessionAsked && !bInSession)
                {
                    bSessionAsked = false;
                    bInSession = true;
                    before = { 0, nRate, nThreads, nSpikeMs.load() };
                    nRate = session.rate, nThreads = session.threads, nSpikeMs = session.spikeMs;
                    lock.unlock();
                    QueryPerformanceCounter(&sessionStart);
                    ClearCounts();
                    sessionFolded.clear();
                    sessionSpikes.clear();
                    nSpikes = nSpikesSkipped = 0;
                    nFaults = 0;
                    nCostSamples = 0;
                    nHeldTicks = nWorkTicks = 0;
                    selfCpuLast = CpuTime(GetCurrentThread());
                    framesSeen = frameCount.load(std::memory_order_acquire);
                    RefreshThreads();
                    lastRefresh = sessionStart;
                }
            }
            if (bInSession)
            {
                QueryPerformanceCounter(&now);
                if (now.QuadPart - sessionStart.QuadPart >= frequency.QuadPart * session.seconds)
                {
                    // The last second's CPU time in too
                    RefreshThreads();
                    const double seconds = double(now.QuadPart - sessionStart.QuadPart) / double(frequency.QuadPart);
                    std::string text = SessionText(seconds);
                    FusionLog::WriteText("Profiler", "Session", text);
                    WriteFolded();
                    sessionFolded.clear();
                    sessionSpikes.clear();
                    nRate = before.rate, nThreads = before.threads, nSpikeMs = before.spikeMs;
                    lastReport = now;
                    {
                        std::lock_guard lock(sessionMutex);
                        bInSession = false;
                        sessionAnswer = std::move(text);
                        bSessionAnswered = true;
                        nSessionAnswered = nSessionNumber;
                        if (bStopAfterSession)
                        {
                            bStopAfterSession = false;
                            bRunning = false;
                        }
                    }
                    sessionDone.notify_all();
                    if (!bRunning)
                        break;
                }
            }
            const auto tick = frequency.QuadPart / std::max(nRate, 1);

            // The busiest list omits blocked threads. Include the frame
            // owners on request even if no frame ran during the session.
            const bool waits = bInSession && session.includeWaits;
            const DWORD mainId = (waits || nSpikeMs > 0) ? CpuScopes::MainThreadId() : 0;
            const DWORD renderId = waits ? CpuScopes::RenderThreadId() : 0;
            for (auto& [id, thread] : threads)
                if (thread.alive && !thread.excluded && (thread.sampled || id == mainId || id == renderId))
                    Sample(thread, stackKey);
            if (nSpikeMs > 0)
                CheckFrames(frequency.QuadPart);

            // Sleep takes whole milliseconds (1 to 2 with timeBeginPeriod), so at 1000 a second and more the rate is
            // what the timer gives; the report counts the samples taken
            next.QuadPart += tick;
            QueryPerformanceCounter(&now);
            if (next.QuadPart < now.QuadPart)
                next = now;
            Sleep(DWORD(std::max<LONGLONG>(1, (next.QuadPart - now.QuadPart) * 1000 / frequency.QuadPart)));

            QueryPerformanceCounter(&now);
            if (now.QuadPart - lastRefresh.QuadPart >= frequency.QuadPart)
            {
                lastRefresh = now;
                RefreshThreads();
                // Modules loaded later (plugins, the driver) are named too
                if (++moduleRefresh % 10 == 0 || bModulesStale)
                {
                    bModulesStale = false;
                    LoadModules();
                    functionStarts.clear();
                }
            }
            if (!bInSession && now.QuadPart - lastReport.QuadPart >= frequency.QuadPart * nInterval)
            {
                Report(double(now.QuadPart - lastReport.QuadPart) / double(frequency.QuadPart));
                lastReport = now;
            }
        }
    }

    // A session of `settings.seconds` (debug server): its report, or an exception saying why there is none
    export std::string Session(const SessionSettings& settings)
    {
        {
            std::unique_lock lock(sessionMutex);
            if (bSessionAsked || bInSession)
                throw std::runtime_error("a CPU profile is being taken already");
            session = settings;
            bSessionAsked = true;
            ++nSessionNumber;
        }
        if (!bRunning)
        {
            // The sampler's last thread gone first: two would sample at once
            for (int i = 0; i < 200 && bThreadAlive; ++i)
                Sleep(10);
            if (bThreadAlive)
            {
                std::lock_guard lock(sessionMutex);
                bSessionAsked = false;
                throw std::runtime_error("the profiler's thread is still stopping");
            }
            {
                std::lock_guard lock(sessionMutex);
                bStopAfterSession = true;
            }
            bRunning = true;
            bThreadAlive = true;
            std::thread(Run).detach();
        }
        std::unique_lock lock(sessionMutex);
        const uint64_t number = nSessionNumber;
        if (!sessionDone.wait_for(lock, std::chrono::seconds(settings.seconds + 30), [number] { return nSessionAnswered == number; }))
            throw std::runtime_error("no answer from the profiler's thread");
        if (!bSessionAnswered)
            throw std::runtime_error(sessionAnswer);
        return sessionAnswer;
    }
}

class ProfilerFeature
{
public:
    ProfilerFeature()
    {
        using namespace Profiler;

        FusionFix::onInitEvent() += []()
        {
            CIniReader iniReader("");
            nRate = std::clamp(iniReader.ReadInteger("DEBUG", "Profiler", 0), 0, 4000);
            nThreads = std::clamp(iniReader.ReadInteger("DEBUG", "ProfilerThreads", 4), 1, 32);
            nInterval = std::clamp(iniReader.ReadInteger("DEBUG", "ProfilerInterval", 30), 5, 600);
            nSpikeMs = std::clamp(iniReader.ReadInteger("DEBUG", "ProfilerSpikeMs", 50), 0, 2000);
            if (!nRate)
                return;
            bRunning = true;
            bThreadAlive = true;
            std::thread(Run).detach();
            FusionLog::Write("Profiler", "Settings", "%d samples a second of the %d busiest threads, a report every %d s, frames over %d ms on their own\n",
                nRate, nThreads, nInterval, nSpikeMs.load());
        };

        // Each frame of the main thread starts here
        FusionFix::onGameProcessEvent() += []()
        {
            if (!Profiler::bRunning)
                return;
            if (Profiler::nSpikeMs <= 0)
                return;
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            auto n = Profiler::frameCount.load(std::memory_order_relaxed);
            Profiler::frameTimes[n % Profiler::FrameRing] = now.QuadPart;
            Profiler::frameCount.store(n + 1, std::memory_order_release);
        };

        FusionFix::onShutdownEvent() += []()
        {
            Profiler::bRunning = false;
        };
    }
} ProfilerFeature;
