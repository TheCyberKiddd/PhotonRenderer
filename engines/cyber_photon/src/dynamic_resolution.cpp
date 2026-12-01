#include <cyber/photon/dynamic_resolution.h>

#include <algorithm>
#include <cmath>

namespace cyber::photon
{

namespace
{

// Smoothing of the cost model: the last ~8 frames dominate, so a camera turn
// towards a costlier part of the scene is followed within a few frames.
constexpr double kCostBlend = 0.125;
// Upward steps: a fraction of the way to the target per frame, and only when
// the target lies this far above the current factor (dead band).
constexpr float kRiseBlend = 0.2f;
constexpr float kRiseBand = 1.03f;
constexpr float kFallBand = 0.98f;
// Factors are quantized so near-equal frames do not shift the sample grid.
constexpr float kQuantum = 1.0f / 128.0f;

float Saturate(float v, float lo, float hi) noexcept
{
    return v < lo ? lo : (v > hi ? hi : v);
}

}  // namespace

void DynamicResolution::Configure(const DynamicResolutionConfig& config) noexcept
{
    DynamicResolutionConfig c = config;
    c.maxScreen = Saturate(std::isfinite(c.maxScreen) ? c.maxScreen : 1.0f, 0.5f, 1.0f);
    c.minScreen = Saturate(std::isfinite(c.minScreen) ? c.minScreen : 0.5f, 0.5f, c.maxScreen);
    c.maxLighting = Saturate(std::isfinite(c.maxLighting) ? c.maxLighting : 1.0f, 0.25f, 1.0f);
    c.minLighting =
        Saturate(std::isfinite(c.minLighting) ? c.minLighting : 0.35f, 0.25f, c.maxLighting);
    c.headroom = Saturate(std::isfinite(c.headroom) ? c.headroom : 0.1f, 0.0f, 0.5f);
    if (!std::isfinite(c.frameBudgetMs))
        c.frameBudgetMs = 0.0f;
    m_config = c;
    m_factor = std::max(std::min(m_factor, 1.0f), MinFactor());
    if (m_config.frameBudgetMs <= 0.0f)
        m_factor = 1.0f;
}

void DynamicResolution::Reset() noexcept
{
    m_nativeMsPerPixel = 0.0;
    m_lightingMsPerPixel = 0.0;
    m_samples = 0;
}

float DynamicResolution::MinFactor() const noexcept
{
    // Each scale stops at its own floor; below the higher of the two floors
    // only the other one still falls, and below both nothing changes.
    const float screenFloor = m_config.minScreen / m_config.maxScreen;
    const float lightingFloor = m_config.minLighting / m_config.maxLighting;
    return std::min(screenFloor, lightingFloor);
}

float DynamicResolution::ScreenScale() const noexcept
{
    return std::max(m_config.maxScreen * m_factor, m_config.minScreen);
}

float DynamicResolution::LightingScale() const noexcept
{
    return std::max(m_config.maxLighting * m_factor, m_config.minLighting);
}

double DynamicResolution::Predict(float factor, double outputPixels) const noexcept
{
    const double screen = std::max(m_config.maxScreen * factor, m_config.minScreen);
    const double lighting = std::max(m_config.maxLighting * factor, m_config.minLighting);
    const double renderPixels = outputPixels * screen * screen;
    const double lightingPixels = renderPixels * lighting * lighting;
    return m_nativeMsPerPixel * renderPixels + m_lightingMsPerPixel * lightingPixels;
}

void DynamicResolution::OnFrame(const GpuTimings& gpu, double outputPixels) noexcept
{
    if (m_config.frameBudgetMs <= 0.0f)
    {
        m_factor = 1.0f;
        return;
    }
    if (!gpu.valid || !(gpu.nativePixels > 0.0) || !(gpu.lightingPixels > 0.0) ||
        !(outputPixels > 0.0) || !std::isfinite(gpu.total))
        return;

    // Fit the model. Render-resolution work: visibility (with the upload),
    // bloom, composite + upscale, present. Lighting-resolution work: path
    // tracing and the denoiser. The upscale and present really scale with the
    // output, not the render resolution; folding them into the render term
    // makes the model underestimate the savings of a lower resolution a
    // little, which the per-frame refit corrects within a few frames.
    const double nativeMs = gpu.visibility + gpu.bloom + gpu.resolve + gpu.present;
    const double lightingMs = gpu.lighting + gpu.denoise;
    const double nativeCost = nativeMs / gpu.nativePixels;
    const double lightingCost = lightingMs / gpu.lightingPixels;
    if (m_samples == 0)
    {
        m_nativeMsPerPixel = nativeCost;
        m_lightingMsPerPixel = lightingCost;
    }
    else
    {
        m_nativeMsPerPixel += (nativeCost - m_nativeMsPerPixel) * kCostBlend;
        m_lightingMsPerPixel += (lightingCost - m_lightingMsPerPixel) * kCostBlend;
    }
    ++m_samples;

    // The largest factor that fits (the prediction rises monotonically).
    const double target = static_cast<double>(m_config.frameBudgetMs) * (1.0 - m_config.headroom);
    const float lowest = MinFactor();
    float best = lowest;
    if (Predict(1.0f, outputPixels) <= target)
    {
        best = 1.0f;
    }
    else if (Predict(lowest, outputPixels) < target)
    {
        float lo = lowest;
        float hi = 1.0f;
        for (int i = 0; i < 20; ++i)
        {
            const float mid = 0.5f * (lo + hi);
            if (Predict(mid, outputPixels) <= target)
                lo = mid;
            else
                hi = mid;
        }
        best = lo;
    }

    float next = m_factor;
    const bool overBudget = gpu.total > static_cast<double>(m_config.frameBudgetMs);
    if (overBudget)
        next = std::min(best, m_factor);  // never up while over budget
    else if (best < m_factor * kFallBand)
        next = best;  // down at once
    else if (best > m_factor * kRiseBand)
        next = m_factor + (best - m_factor) * kRiseBlend;  // up gently
    next = std::round(next / kQuantum) * kQuantum;
    m_factor = Saturate(next, lowest, 1.0f);
}

}  // namespace cyber::photon
