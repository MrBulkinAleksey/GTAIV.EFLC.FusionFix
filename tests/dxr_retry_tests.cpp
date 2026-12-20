#include "check.hpp"
#include "renderer/dxr_retry.hpp"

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
