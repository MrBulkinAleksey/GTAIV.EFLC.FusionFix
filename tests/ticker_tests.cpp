#include "check.hpp"
#include "ticker_capture.hpp"

namespace Ticker = RayTracingSceneProtocol;

TEST(ticker_keeps_the_dot_cursor_across_skipped_corners)
{
    Ticker::TickerCursor cursor;
    CHECK(cursor.Advance(100,0,45) == 0);
    CHECK(cursor.Advance(100,1,80) == 45);
    // Two zero-column corners are absent from the capture.
    CHECK(cursor.Advance(100,4,91) == 80);
    CHECK(cursor.Advance(100,5,91) == 91);
    CHECK(cursor.Advance(100,6,3) == 0); // native buffer flushed
    CHECK(cursor.Advance(100,0,10) == 0);
    CHECK(cursor.Advance(200,2,30) == 0);
    cursor = {};
    CHECK(cursor.Advance(200,3,50) == 0);
}

TEST(ticker_rejects_reversed_text_from_the_opposite_wall)
{
    RenderScene::TickerData data{};
    const RenderScene::TickerRun front{{-234.525f,460.252f,19.51f},0.184f,
        {0.186f,0.f,0.f},(57u << 16) | 12u};
    const float backDot[]{-230.805f,531.962f,19.142f};
    const float frontDot[]{-230.805f,460.252f,19.142f};
    CHECK(!Ticker::StoreTickerDot(front,backDot,data.Masks));
    CHECK(data.Masks[32] == 0);
    CHECK(Ticker::StoreTickerDot(front,frontDot,data.Masks));
    CHECK(!Ticker::StoreTickerDot(front,frontDot,data.Masks));
    CHECK(data.Masks[32] == 4u);
}

TEST(ticker_preserves_native_direction_and_row_pitch_on_sloping_runs)
{
    RenderScene::TickerData data{};
    const RenderScene::TickerRun run{{5.f,4.f,3.f},0.25f,{-0.2f,0.1f,0.05f},(8u << 16) | 3u};
    const float last[]{3.6f,4.7f,2.35f};
    const float first[]{5.f,4.f,3.f};
    const float pastEnd[]{3.4f,4.8f,3.4f};
    CHECK(Ticker::StoreTickerDot(run,last,data.Masks));
    CHECK(Ticker::StoreTickerDot(run,first,data.Masks));
    CHECK(!Ticker::StoreTickerDot(run,pastEnd,data.Masks));
    CHECK(data.Masks[3] == 1u && data.Masks[10] == 16u);
}
