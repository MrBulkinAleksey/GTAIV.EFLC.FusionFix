#include "check.hpp"
#include "renderer/dxr_retry.hpp"

TEST(RendererRetryLimitsPersistentMemoryPressureAndResetsAfterRecovery)
{
    RenderScene::RetryBackoff retry;
    CHECK(!retry.Pending());
    CHECK(!retry.Due(0));
    uint64_t now = 1234;
    for (uint32_t interval : {2000u, 4000u, 8000u, 16000u, 32000u, 60000u, 60000u})
    {
        retry.Failed(now);
        CHECK(retry.Pending());
        now += interval;
        CHECK(!retry.Due(now - 1));
        CHECK(retry.Due(now));
    }
    retry.Reset();
    CHECK(!retry.Pending());
    CHECK(!retry.Due(now));
    retry.Failed(now);
    CHECK(!retry.Due(now + 1999));
    CHECK(retry.Due(now + 2000));
}

TEST(DxrRetryRequiresStableUpscalingAndCooldown)
{
    RenderScene::DxrRetry retry;
    retry.Failed(100);
    CHECK(retry.Suppressed());
    for (int i = 0; i < 60; ++i) CHECK(!retry.Evaluated(2099, false));
    CHECK(retry.Evaluated(2100, false));
    CHECK(!retry.Suppressed());
    CHECK(!retry.Evaluated(2101, false));
}

TEST(DxrRetryBacksOffAndRecovers)
{
    RenderScene::DxrRetry retry;
    retry.Failed(0);
    for (int i = 0; i < 59; ++i) CHECK(!retry.Evaluated(2000, false));
    retry.Interrupted();
    for (int i = 0; i < 59; ++i) CHECK(!retry.Evaluated(3000, false));
    CHECK(retry.Evaluated(3000, false));
    retry.Failed(4000);
    for (int i = 0; i < 60; ++i) CHECK(!retry.Evaluated(6000, false));
    CHECK(retry.Evaluated(8000, false));
    for (int i = 0; i < 60; ++i) CHECK(!retry.Evaluated(9000, true));
    retry.Failed(10000);
    for (int i = 0; i < 59; ++i) CHECK(!retry.Evaluated(12000, false));
    CHECK(retry.Evaluated(12000, false));
}

TEST(GpuFailureRecoveryLimitsRepeatedDeviceFailuresAcrossSuccessfulFrames)
{
    using Recovery = RenderScene::GpuFailureRecovery;
    using Action = Recovery::Action;
    Recovery recovery;
    // Captured exits after 2706, 2731, 2836 and 2992. The two longer
    // intervals used to clear the general 60-frame restart counter.
    CHECK(recovery.Failed(0, true) == Action::Restart);
    CHECK(recovery.Failed(4370, true) == Action::RestartWithoutDxr);
    CHECK(recovery.Failed(16322, false) == Action::Restart);
    CHECK(recovery.Failed(30769, false) == Action::Stop);
}

TEST(GpuFailureRecoveryRetainsExactCountsAcrossTheQuietInterval)
{
    using Recovery = RenderScene::GpuFailureRecovery;
    using Action = Recovery::Action;
    Recovery recovery;
    CHECK(!recovery.UseExactCounts());
    CHECK(recovery.Failed(0, false) == Action::Restart);
    CHECK(!recovery.UseExactCounts());
    CHECK(recovery.Failed(1000, true) == Action::Restart);
    CHECK(recovery.UseExactCounts());
    CHECK(recovery.Failed(61000, false) == Action::Restart);
    CHECK(recovery.UseExactCounts());
    CHECK(recovery.Failed(62000, true) == Action::Restart);
    CHECK(recovery.Failed(62001, true) == Action::RestartWithoutDxr);
}

TEST(GpuFailureRecoveryRequiresTwoRecentRayTracingFailures)
{
    using Recovery = RenderScene::GpuFailureRecovery;
    using Action = Recovery::Action;
    Recovery recovery;
    CHECK(recovery.Failed(0, true) == Action::Restart);
    CHECK(recovery.Failed(30000, false) == Action::Restart);
    CHECK(recovery.Failed(60000, true) == Action::Restart);
    CHECK(recovery.Failed(120000, true) == Action::Restart);
    CHECK(recovery.Failed(179999, true) == Action::RestartWithoutDxr);
    CHECK(recovery.Failed(10, true) == Action::Restart);
}
