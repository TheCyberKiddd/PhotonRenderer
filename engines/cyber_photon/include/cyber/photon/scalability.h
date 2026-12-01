#pragma once

// Photon's scalability: what the frame spends its GPU time on, chosen for the
// GPU it runs on (in the manner of Unreal's scalability groups with
// auto-detection, plus r.DynamicRes).
//
// Five quality tiers (Low .. Cinematic) set the frame's features: edge
// anti-aliasing samples, the probe density and update budget, the glossy
// reflection resolution, how finely procedural detail is resolved, and the
// range of render resolutions (from 50% up to 150% of the screen: fast GPUs
// supersample). Every tier renders a complete, stable image; higher tiers
// render a finer one.
//
// The controller fits a cost model (GPU milliseconds per render pixel at the
// current tier) from timestamps every frame and
//   - within a tier, picks the render resolution that holds the frame budget
//     (down at once when over budget, up gently past a dead band);
//   - in automatic mode, steps down a tier when even the tier's lowest
//     resolution misses the budget for a while, and up a tier when the next
//     tier's highest resolution would fit with room to spare for a few
//     seconds. Costs learned at a tier are remembered, and a tier that was
//     just left for being too slow is not retried for a while, so the choice
//     settles instead of oscillating.
// Hosts persist Tier() per GPU and pass it back as the starting point.

#include <cyber/photon/live_renderer.h>

#include <array>
#include <cstdint>

namespace cyber::photon
{

enum class QualityTier : std::uint32_t
{
    Low = 0,
    Medium = 1,
    High = 2,
    Epic = 3,
    Cinematic = 4,
};

inline constexpr std::uint32_t kQualityTierCount = 5;

struct TierSettings
{
    QualitySettings quality{};
    float glossyScale = 0.5f;  // glossy reflection resolution (fraction of the render resolution)
    float minScreen = 0.7f;    // render resolution range the budget may use
    float maxScreen = 1.0f;
};

// The settings of a tier.
[[nodiscard]] TierSettings SettingsForTier(QualityTier tier) noexcept;
[[nodiscard]] const char* TierName(QualityTier tier) noexcept;

struct ScalabilityConfig
{
    // GPU frame-time budget in milliseconds; <= 0 renders at the tier's
    // largest resolution (automatic mode then chooses the tier against 60 fps).
    float frameBudgetMs = 16.667f;
    bool automatic = true;                 // choose the tier from the measured GPU speed
    QualityTier tier = QualityTier::High;  // the tier when not automatic; automatic mode's start
    float headroom = 0.1f;                 // share of the budget kept free
};

class Scalability
{
public:
    void Configure(const ScalabilityConfig& config) noexcept;
    [[nodiscard]] const ScalabilityConfig& Config() const noexcept
    {
        return m_config;
    }

    // Feeds the timings of one completed frame (ignored when not valid).
    // `screenPixels` is the output size in pixels.
    void OnFrame(const GpuTimings& gpu, double screenPixels) noexcept;

    [[nodiscard]] QualityTier Tier() const noexcept
    {
        return m_tier;
    }
    [[nodiscard]] const TierSettings& Settings() const noexcept
    {
        return m_settings;
    }
    // What to render the next frame with.
    [[nodiscard]] float ScreenScale() const noexcept
    {
        return m_screen;
    }
    [[nodiscard]] float GlossyScale() const noexcept
    {
        return m_settings.glossyScale;
    }
    // FrameDesc::probeShare: probe updates take at most about a fifth of the
    // budget; beyond that they are spread over more frames.
    [[nodiscard]] float ProbeShare() const noexcept
    {
        return m_probeShare;
    }
    // True once after the tier changed (the host applies Settings().quality).
    [[nodiscard]] bool ConsumeTierChange() noexcept;
    // Forgets the cost model (the scene changed a lot).
    void Reset() noexcept;

private:
    void SetTier(QualityTier tier) noexcept;
    [[nodiscard]] double Budget() const noexcept;
    // GPU milliseconds the probe updates take this frame at the current share
    // (0 while the probes are frozen).
    [[nodiscard]] double ProbeLoad() const noexcept;

    ScalabilityConfig m_config{};
    QualityTier m_tier = QualityTier::High;
    TierSettings m_settings = SettingsForTier(QualityTier::High);
    float m_screen = 1.0f;
    bool m_tierChanged = true;
    // Smoothed GPU milliseconds per render pixel, per tier (0: never measured).
    std::array<double, kQualityTierCount> m_msPerPixel{};
    // Smoothed GPU milliseconds per probe ray (0: never measured), whether
    // the probes updated in the last measured frame, and the share of the
    // tier's probe rays the next frame may trace.
    double m_msPerProbeRay = 0.0;
    bool m_probesActive = false;
    float m_probeShare = 1.0f;
    std::uint32_t m_samples = 0;     // frames measured at the current tier
    std::uint32_t m_overBudget = 0;  // consecutive frames over budget at the lowest resolution
    std::uint32_t m_roomToGrow = 0;  // consecutive frames the next tier would fit
    std::uint32_t m_upBlocked = 0;   // frames before stepping up is allowed again
    std::uint32_t m_frames = 0;      // frames since Configure
};

}  // namespace cyber::photon
