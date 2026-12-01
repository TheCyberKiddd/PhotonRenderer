// The scalability controller against simulated GPUs: frame time is a cost per
// render pixel for each tier times the pixels the controller asked for.

#include <cyber/photon/scalability.h>
#include <cyber/test/test.h>

#include <cstdint>

using cyber::photon::GpuTimings;
using cyber::photon::QualityTier;
using cyber::photon::Scalability;
using cyber::photon::ScalabilityConfig;

namespace
{

constexpr double kScreenPixels = 1170.0 * 800.0;
// How much more each tier costs per pixel than High on the simulated GPU.
constexpr double kRelativeCost[] = {0.5, 0.72, 1.0, 1.4, 2.0};

struct SimulatedGpu
{
    double highFullFrameMs = 10.0;  // High at 100% screen

    [[nodiscard]] GpuTimings Frame(QualityTier tier, float screenScale) const noexcept
    {
        GpuTimings gpu;
        gpu.valid = true;
        gpu.nativePixels = kScreenPixels * screenScale * screenScale;
        gpu.total = highFullFrameMs / kScreenPixels *
                    kRelativeCost[static_cast<std::uint32_t>(tier)] * gpu.nativePixels;
        return gpu;
    }
};

struct RunResult
{
    std::uint32_t tierChanges = 0;
    double lastFrameMs = 0.0;
};

RunResult Run(Scalability& controller, const SimulatedGpu& gpu, std::uint32_t frames) noexcept
{
    RunResult result;
    for (std::uint32_t i = 0; i < frames; ++i)
    {
        const GpuTimings timings = gpu.Frame(controller.Tier(), controller.ScreenScale());
        result.lastFrameMs = timings.total;
        controller.OnFrame(timings, kScreenPixels);
        if (controller.ConsumeTierChange())
        {
            ++result.tierChanges;
        }
    }
    return result;
}

ScalabilityConfig Automatic(float budgetMs) noexcept
{
    ScalabilityConfig config;
    config.automatic = true;
    config.tier = QualityTier::High;
    config.frameBudgetMs = budgetMs;
    return config;
}

}  // namespace

CG_TEST(scalability_slow_gpu_steps_down_until_the_budget_holds)
{
    Scalability controller;
    controller.Configure(Automatic(16.667f));
    (void)controller.ConsumeTierChange();
    // High at full resolution takes 50 ms (an integrated GPU at 1170x800).
    const SimulatedGpu gpu{50.0};
    const RunResult result = Run(controller, gpu, 600);
    CG_EXPECT_TRUE(static_cast<std::uint32_t>(controller.Tier()) <
                   static_cast<std::uint32_t>(QualityTier::High));
    CG_EXPECT_TRUE(result.lastFrameMs <= 16.667);
    CG_EXPECT_TRUE(controller.ScreenScale() >= controller.Settings().minScreen);
    // Settled: a few steps down at start-up, then no more changes.
    const RunResult later = Run(controller, gpu, 3000);
    CG_EXPECT_EQ(later.tierChanges, 0u);
    CG_EXPECT_TRUE(later.lastFrameMs <= 16.667);
}

CG_TEST(scalability_fast_gpu_climbs_and_supersamples)
{
    Scalability controller;
    controller.Configure(Automatic(16.667f));
    (void)controller.ConsumeTierChange();
    const SimulatedGpu gpu{2.0};
    const RunResult result = Run(controller, gpu, 1200);
    CG_EXPECT_EQ(controller.Tier(), QualityTier::Cinematic);
    CG_EXPECT_TRUE(controller.ScreenScale() > 1.0f);
    CG_EXPECT_TRUE(result.lastFrameMs <= 16.667);
}

CG_TEST(scalability_fixed_tier_keeps_its_features_and_lowers_resolution)
{
    Scalability controller;
    ScalabilityConfig config;
    config.automatic = false;
    config.tier = QualityTier::Cinematic;
    config.frameBudgetMs = 16.667f;
    controller.Configure(config);
    CG_EXPECT_TRUE(controller.ConsumeTierChange());  // the host applies the chosen tier once
    const SimulatedGpu gpu{50.0};
    const RunResult result = Run(controller, gpu, 600);
    CG_EXPECT_EQ(controller.Tier(), QualityTier::Cinematic);
    CG_EXPECT_EQ(result.tierChanges, 0u);
    // Too slow even at the floor: the floor is the 50% dynamic-resolution one.
    CG_EXPECT_NEAR(controller.ScreenScale(), 0.5f, 1.0e-3f);
}

CG_TEST(scalability_without_a_budget_renders_the_tier_at_full_resolution)
{
    Scalability controller;
    ScalabilityConfig config;
    config.automatic = false;
    config.tier = QualityTier::High;
    config.frameBudgetMs = 0.0f;
    controller.Configure(config);
    const SimulatedGpu gpu{50.0};
    (void)Run(controller, gpu, 120);
    CG_EXPECT_NEAR(controller.ScreenScale(), controller.Settings().maxScreen, 1.0e-3f);
}

CG_TEST(scalability_keeps_probe_updates_within_a_share_of_the_budget)
{
    Scalability controller;
    ScalabilityConfig config;
    config.automatic = false;
    config.tier = QualityTier::Cinematic;
    config.frameBudgetMs = 16.667f;
    controller.Configure(config);
    const SimulatedGpu gpu{4.0};
    // Probe rays cost 0.1 us each: the Cinematic budget of 524288 rays would
    // take 52 ms a frame on its own.
    constexpr double kMsPerRay = 1.0e-4;
    double last = 0.0;
    for (int i = 0; i < 300; ++i)
    {
        GpuTimings timings = gpu.Frame(controller.Tier(), controller.ScreenScale());
        const double fullRays =
            static_cast<double>(controller.Settings().quality.probeRaysPerFrame);
        timings.probeRays = fullRays * controller.ProbeShare();
        timings.probes = timings.probeRays * kMsPerRay;
        timings.total += timings.probes;
        last = timings.total;
        controller.OnFrame(timings, kScreenPixels);
    }
    CG_EXPECT_TRUE(controller.ProbeShare() < 1.0f);
    CG_EXPECT_TRUE(last <= 16.667);
    // Frozen probes give the whole budget back to the pixels.
    const float withProbes = controller.ScreenScale();
    for (int i = 0; i < 300; ++i)
    {
        controller.OnFrame(gpu.Frame(controller.Tier(), controller.ScreenScale()), kScreenPixels);
    }
    CG_EXPECT_TRUE(controller.ScreenScale() > withProbes);
}

CG_TEST(scalability_reconfiguring_with_the_same_settings_keeps_the_state)
{
    Scalability controller;
    controller.Configure(Automatic(16.667f));
    (void)controller.ConsumeTierChange();
    const SimulatedGpu gpu{50.0};
    (void)Run(controller, gpu, 600);
    const QualityTier tier = controller.Tier();
    const float scale = controller.ScreenScale();
    // Hosts send their settings again whenever anything (exposure, time) changes.
    controller.Configure(Automatic(16.667f));
    CG_EXPECT_EQ(controller.Tier(), tier);
    CG_EXPECT_NEAR(controller.ScreenScale(), scale, 1.0e-6f);
    CG_EXPECT_FALSE(controller.ConsumeTierChange());
}
