#pragma once
#include <mutex>
#include <renderer/water.hpp>

namespace GtaIV
{
    // Native collision queries must stay on the game thread. A frame only
    // needs a 4 KiB copy and never waits on the native calls.
    struct CoastSurvey
    {
        std::mutex guard;
        RenderScene::WaterGrid latest{};
        void Publish(const RenderScene::WaterGrid& next)
        {
            std::lock_guard lock(guard);
            latest = next;
        }
        void Read(RenderScene::WaterGrid& dst)
        {
            std::lock_guard lock(guard);
            dst = latest;
        }
    };
    inline CoastSurvey coastSurvey;
}
