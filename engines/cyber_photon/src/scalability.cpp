#include <cyber/photon/scalability.h>

#include <algorithm>
#include <cmath>

namespace cyber::photon
{

namespace
{

// Smoothing of the cost model: the last ~8 frames dominate.
constexpr double kCostBlend = 0.125;
// Upward resolution steps: a fraction of the way per frame, past a dead band.
constexpr float kRiseBlend = 0.2f;
constexpr float kRiseBand = 1.03f;
constexpr float kFallBand = 0.98f;
constexpr float kQuantum = 1.0f / 128.0f;
// Tier steps: frames over budget at the lowest resolution before stepping
// down (fewer during the first second, when the start tier is a guess), frames
// the next tier must fit before stepping up, and the pause after a step down.
constexpr std::uint32_t kDownFrames = 20;
constexpr std::uint32_t kDownFramesStartup = 6;
constexpr std::uint32_t kStartupFrames = 90;
constexpr std::uint32_t kUpFrames = 180;
constexpr std::uint32_t kUpBlockFrames = 1800;
// Relative cost per render pixel of each tier (for tiers not measured yet).
constexpr double kTierCost[kQualityTierCount] = {0.55, 0.75, 1.0, 1.35, 1.9};
// The lowest render resolution of a tier the host chose (r.DynamicRes's 50%).
constexpr float kManualMinScreen = 0.5f;
// Probe updates may take this share of the budget; the smallest share of a
// tier's probe rays a frame traces.
constexpr double kProbeBudgetShare = 0.2;
constexpr float kMinProbeShare = 1.0f / 32.0f;

// The probe rays a frame of `tier` traces at a share of 1 (as the renderer
// allocates them).
double TierProbeRays(const TierSettings& tier) noexcept
{
    const double perFrame = static_cast<double>(tier.quality.probeRaysPerFrame);
    const double minimum = static_cast<double>(tier.quality.probeRays) * 8.0;
    return perFrame > minimum ? perFrame : minimum;
}

float Clampf(float v, float lo, float hi) noexcept
{
    return v < lo ? lo : (v > hi ? hi : v);
}

}  // namespace

TierSettings SettingsForTier(QualityTier tier) noexcept
{
    TierSettings t;
    switch (tier)
    {
    case QualityTier::Low:
        t.quality.edgeSamples = 4;
        t.quality.probeSpacing = 2.0f;
        t.quality.probeRays = 32;
        t.quality.probeRaysPerFrame = 16384;
        t.quality.materialFootprint = 2.0f;
        t.glossyScale = 0.35f;
        // Temporal super resolution rebuilds detail from 40% (2.5x per axis, as
        // Unreal's TSR performance modes do), so a weak GPU keeps its frame rate
        // with a sharper image than a fixed 50% would give.
        t.minScreen = 0.4f;
        t.maxScreen = 1.0f;
        break;
    case QualityTier::Medium:
        t.quality.edgeSamples = 4;
        t.quality.probeSpacing = 1.5f;
        t.quality.probeRays = 48;
        t.quality.probeRaysPerFrame = 32768;
        t.quality.materialFootprint = 1.75f;
        t.glossyScale = 0.5f;
        t.minScreen = 0.6f;
        t.maxScreen = 1.0f;
        break;
    case QualityTier::High:
        t.quality.edgeSamples = 8;
        t.quality.probeSpacing = 1.0f;
        t.quality.probeRays = 64;
        t.quality.probeRaysPerFrame = 65536;
        t.quality.materialFootprint = 1.5f;
        t.glossyScale = 0.5f;
        t.minScreen = 0.7f;
        t.maxScreen = 1.0f;
        break;
    case QualityTier::Epic:
        t.quality.edgeSamples = 8;
        t.quality.probeSpacing = 1.0f;
        t.quality.probeRays = 96;
        t.quality.probeRaysPerFrame = 196608;
        t.quality.materialFootprint = 1.25f;
        t.glossyScale = 0.75f;
        t.minScreen = 0.8f;
        t.maxScreen = 1.25f;
        break;
    case QualityTier::Cinematic:
        t.quality.edgeSamples = 16;
        t.quality.probeSpacing = 0.75f;
        t.quality.probeRays = 128;
        t.quality.probeRaysPerFrame = 524288;
        t.quality.materialFootprint = 1.0f;
        t.glossyScale = 1.0f;
        t.minScreen = 0.85f;
        t.maxScreen = 1.5f;
        break;
    }
    t.quality.maxScreenScale = t.maxScreen;
    return t;
}

const char* TierName(QualityTier tier) noexcept
{
    switch (tier)
    {
    case QualityTier::Low:
        return "Low";
    case QualityTier::Medium:
        return "Medium";
    case QualityTier::High:
        return "High";
    case QualityTier::Epic:
        return "Epic";
    case QualityTier::Cinematic:
        return "Cinematic";
    }
    return "High";
}

void Scalability::Configure(const ScalabilityConfig& config) noexcept
{
    ScalabilityConfig c = config;
    if (!std::isfinite(c.frameBudgetMs) || c.frameBudgetMs < 0.0f)
        c.frameBudgetMs = 0.0f;
    c.headroom = std::isfinite(c.headroom) ? Clampf(c.headroom, 0.0f, 0.5f) : 0.1f;
    if (static_cast<std::uint32_t>(c.tier) >= kQualityTierCount)
        c.tier = QualityTier::High;
    const bool restart = c.automatic != m_config.automatic || (!c.automatic && c.tier != m_tier) ||
                         (c.automatic && c.tier != m_config.tier);
    m_config = c;
    if (restart)
    {
        SetTier(c.tier);
        m_frames = 0;
        m_upBlocked = 0;
    }
    if (m_config.frameBudgetMs <= 0.0f)
        m_screen = m_settings.maxScreen;
    m_screen = Clampf(m_screen, m_settings.minScreen, m_settings.maxScreen);
}

void Scalability::SetTier(QualityTier tier) noexcept
{
    if (tier != m_tier || m_tierChanged)
        m_tierChanged = true;
    m_tier = tier;
    m_settings = SettingsForTier(tier);
    // A tier the host chose keeps its features however slow the GPU, so the
    // budget may take the resolution down to the dynamic-resolution floor.
    // Automatic mode keeps each tier's own floor and changes tier instead.
    if (!m_config.automatic)
        m_settings.minScreen = std::min(m_settings.minScreen, kManualMinScreen);
    m_screen = Clampf(m_screen, m_settings.minScreen, m_settings.maxScreen);
    m_samples = 0;
    m_overBudget = 0;
    m_roomToGrow = 0;
}

bool Scalability::ConsumeTierChange() noexcept
{
    const bool changed = m_tierChanged;
    m_tierChanged = false;
    return changed;
}

void Scalability::Reset() noexcept
{
    m_msPerPixel.fill(0.0);
    m_msPerProbeRay = 0.0;
    m_probesActive = false;
    m_probeShare = 1.0f;
    m_samples = 0;
    m_overBudget = 0;
    m_roomToGrow = 0;
}

double Scalability::Budget() const noexcept
{
    const double budget = m_config.frameBudgetMs > 0.0f ? m_config.frameBudgetMs : 1000.0 / 60.0;
    return budget * (1.0 - m_config.headroom);
}

double Scalability::ProbeLoad() const noexcept
{
    if (!m_probesActive || m_msPerProbeRay <= 0.0)
        return 0.0;
    return m_msPerProbeRay * TierProbeRays(m_settings) * static_cast<double>(m_probeShare);
}

void Scalability::OnFrame(const GpuTimings& gpu, double screenPixels) noexcept
{
    ++m_frames;
    if (m_upBlocked > 0)
        --m_upBlocked;
    if (!gpu.valid || !(gpu.nativePixels > 0.0) || !(screenPixels > 0.0) ||
        !std::isfinite(gpu.total))
        return;
    // The probes refresh only while the light changes (the first frame builds
    // them all at once): they have their own cost model, per ray traced, and
    // stay out of the per-pixel one.
    const double probeMs = std::max(gpu.probes, 0.0);
    m_probesActive = gpu.probeRays > 0.0;
    if (m_probesActive && std::isfinite(probeMs))
    {
        const double perRay = probeMs / gpu.probeRays;
        m_msPerProbeRay = m_msPerProbeRay <= 0.0
                              ? perRay
                              : m_msPerProbeRay + (perRay - m_msPerProbeRay) * kCostBlend;
    }
    const double steady = std::max(gpu.total - probeMs, 0.0);
    const std::uint32_t index = static_cast<std::uint32_t>(m_tier);
    const double cost = steady / gpu.nativePixels;
    double& model = m_msPerPixel[index];
    model = (m_samples == 0 || model <= 0.0) ? cost : model + (cost - model) * kCostBlend;
    ++m_samples;

    // ---- Probe share: the tier's probe budget, or as much of it as fits ----
    m_probeShare = 1.0f;
    if (m_config.frameBudgetMs > 0.0f && m_msPerProbeRay > 0.0)
    {
        const double full = m_msPerProbeRay * TierProbeRays(m_settings);
        const double allowed = Budget() * kProbeBudgetShare;
        if (full > allowed)
            m_probeShare = Clampf(static_cast<float>(allowed / full), kMinProbeShare, 1.0f);
    }

    // The pixels get what the probe updates leave of the budget.
    const double target = std::max(Budget() - ProbeLoad(), Budget() * 0.5);
    const auto predict = [screenPixels](double msPerPixel, float scale)
    { return msPerPixel * screenPixels * static_cast<double>(scale) * static_cast<double>(scale); };

    // ---- Resolution within the tier ---------------------------------------
    float best = m_settings.maxScreen;
    if (m_config.frameBudgetMs > 0.0f && predict(model, best) > target)
    {
        best = static_cast<float>(std::sqrt(target / std::max(model * screenPixels, 1.0e-12)));
        best = Clampf(best, m_settings.minScreen, m_settings.maxScreen);
    }
    float next = m_screen;
    const bool over = m_config.frameBudgetMs > 0.0f && gpu.total > m_config.frameBudgetMs;
    if (over)
        next = std::min(best, m_screen);
    else if (best < m_screen * kFallBand)
        next = best;
    else if (best > m_screen * kRiseBand)
        next = m_screen + (best - m_screen) * kRiseBlend;
    next = std::round(next / kQuantum) * kQuantum;
    m_screen = Clampf(next, m_settings.minScreen, m_settings.maxScreen);

    if (!m_config.automatic || m_samples < 4)
        return;

    // ---- Tier ---------------------------------------------------------------
    const bool atFloor = m_screen <= m_settings.minScreen + kQuantum;
    const bool missing = predict(model, m_settings.minScreen) > target * 1.05;
    if (atFloor && missing && index > 0)
    {
        ++m_overBudget;
        if (m_overBudget >= (m_frames < kStartupFrames ? kDownFramesStartup : kDownFrames))
        {
            SetTier(static_cast<QualityTier>(index - 1));
            // Do not climb straight back (unless the start tier was a guess
            // that turned out to be far too high).
            m_upBlocked = kUpBlockFrames;
        }
        return;
    }
    m_overBudget = 0;
    if (index + 1 >= kQualityTierCount || m_upBlocked > 0)
        return;
    const TierSettings up = SettingsForTier(static_cast<QualityTier>(index + 1));
    double upModel = m_msPerPixel[index + 1];
    if (upModel <= 0.0)
        upModel = model * kTierCost[index + 1] / kTierCost[index];
    const bool fits = predict(upModel, up.maxScreen) <= target * 0.85;
    m_roomToGrow = fits ? m_roomToGrow + 1 : 0;
    if (m_roomToGrow >= kUpFrames)
        SetTier(static_cast<QualityTier>(index + 1));
}

}  // namespace cyber::photon
