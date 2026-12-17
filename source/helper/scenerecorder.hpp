#pragma once

#include "renderer/archive.hpp"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>

namespace RenderScene
{
    class Recorder
    {
        using Logger = void (*)(const char*, ...);
        struct Session
        {
            Logger log;
            std::filesystem::path path;
            std::mutex mutex;
            std::condition_variable changed;
            std::deque<std::vector<uint8_t>> queue;
            size_t queued = 0;
            uint64_t bytes = sizeof(Archive::Header);
            uint32_t epoch, limit, frames = 0, lastSerial = 0, lastHorizon = 0;
            bool ending = false;
            std::atomic<bool> done{false};
            std::thread worker;

            Session(const Packet& p, const std::filesystem::path& directory, Logger logger)
                : log(logger), epoch(p.Frame.SceneEpoch), limit((std::min)(p.RecordFrames,Archive::MaxFrames))
            {
                SYSTEMTIME t{};
                GetLocalTime(&t);
                wchar_t name[128];
                std::swprintf(name,128,L"Scene-%04u%02u%02u-%02u%02u%02u-%03u-%lu.ffscene",
                    unsigned(t.wYear),unsigned(t.wMonth),unsigned(t.wDay),unsigned(t.wHour),
                    unsigned(t.wMinute),unsigned(t.wSecond),unsigned(t.wMilliseconds),GetCurrentProcessId());
                path = directory/name;
                worker = std::thread([this] { Write(); });
            }

            ~Session()
            {
                Finish();
                if (worker.joinable()) worker.join();
            }

            void Finish()
            {
                std::lock_guard lock(mutex);
                ending = true;
                changed.notify_one();
            }

            void Write()
            {
                auto* file = _wfopen(path.c_str(),L"wbx");
                Archive::Output stream(file);
                bool ok = stream.Begin();
                while (ok)
                {
                    std::vector<uint8_t> data;
                    {
                        std::unique_lock lock(mutex);
                        changed.wait(lock,[&] { return ending || !queue.empty(); });
                        if (queue.empty()) break;
                        data = std::move(queue.front());
                        queue.pop_front();
                        queued -= data.size();
                    }
                    ok = stream.Append(data);
                }
                if (ok) ok = stream.Finish();
                if (file && std::fclose(file)!=0) ok = false;
                log("Scene recording %s: %u frames, %ls",ok ? "complete" : "failed",stream.Count(),path.c_str());
                done.store(true);
            }

            void Submit(const Packet& p, uint32_t w, uint32_t h, bool updated)
            {
                if (lastSerial == p.FrameSerial) return;
                lastSerial = p.FrameSerial;
                auto data = Archive::Encode(p,w,h,frames,updated,lastHorizon);
                std::lock_guard lock(mutex);
                // Stop at a valid prefix. Dropping an upload would break later refits.
                if (queued+data.size() > 64u*1024*1024 || bytes+data.size() > Archive::MaxBytes)
                {
                    log("Scene recording capped at %u frames by queue or archive limit",frames);
                    ending = true;
                }
                else
                {
                    const auto size = data.size();
                    queue.push_back(std::move(data));
                    if (updated) lastHorizon = p.FarHorizonSerial;
                    queued += size;
                    bytes += size;
                    ending = ++frames >= limit;
                }
                changed.notify_one();
            }
        };
        std::unique_ptr<Session> session;
        bool armed = true, active = false;

    public:
        void Stop()
        {
            if (active) session->Finish();
            active = false;
        }

        void Observe(const Packet& p, uint32_t w, uint32_t h, bool updated, bool first,
            const wchar_t* logPath, Logger log)
        {
            if (session && session->done.load())
            {
                session.reset();
                active = false;
            }
            if (!p.RecordFrames)
            {
                Stop();
                armed = true;
                return;
            }
            if (p.Result != Status::Ready) { Stop(); return; }
            try
            {
                if (armed && first && updated && !p.MotionOnly)
                {
                    armed = false;
                    if (session && !session->done.load())
                    {
                        log("Scene recorder still flushing, rearm after completion");
                        return;
                    }
                    session = std::make_unique<Session>(p,std::filesystem::path(logPath).parent_path(),log);
                    active = true;
                    log("Scene recording up to %u frames: %ls",session->limit,session->path.c_str());
                }
                if (!active) return;
                if (session->done.load() || p.Frame.SceneEpoch != session->epoch)
                {
                    Stop();
                    return;
                }
                session->Submit(p,w,h,updated);
                if (session->ending) active = false;
            }
            catch (const std::exception& e)
            {
                Stop();
                log("Scene recording stopped: %s",e.what());
            }
        }

        void Close()
        {
            Stop();
            session.reset();
        }
    };
}
