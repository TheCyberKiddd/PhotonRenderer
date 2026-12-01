#pragma once

// Photon's dynamic resolution: holds a GPU frame-time budget by steering the
// render resolution (screen percentage) and the lighting resolution every
// frame, in the manner of Unreal Engine's r.DynamicRes (FrameTimeBudget,
// TargetedGPUHeadRoom, Min/MaxScreenPercentage). The temporal upscaler
// reconstructs the output resolution from the jittered render samples, so a
// lower render resolution costs sharpness gradually instead of features: the
// preset's bounces, effects and glossy-filter settings stay as they are.
//
// The controller keeps a two-term cost model fitted from GPU timestamps:
//
//   frame ms = nativeCost * render pixels + lightingCost * lighting pixels
//
// (visibility, materials, light visibility and post scale with the render
// resolution; probe updates, glossy reflections and shading scale with the
// lighting resolution). Each frame it solves for the largest single
// resolution factor s that fits the budget minus the headroom, where
//
//   screen percentage = maxScreen * s     (never under minScreen)
//   lighting fraction = maxLighting * s   (never under minLighting)
//
// and moves towards it: down at once when over budget (a dropped frame is
// worse than a softer one), up gently and only past a dead band, so the
// resolution does not hunt. Changes are free (LiveRenderer allocates for the
// largest sizes), so there is no minimum period between them.

#include <cyber/photon/live_renderer.h>

#include <cstdint>

namespace cyber::photon
{

struct DynamicResolutionConfig
{
    float frameBudgetMs = 16.667f;  // <= 0: dynamic resolution off (always the maximum)
    float headroom = 0.1f;   // fraction of the budget kept free (r.DynamicRes.TargetedGPUHeadRoom)
    float minScreen = 0.5f;  // Unreal's default MinScreenPercentage is 50
    float maxScreen = 1.0f;  // the quality preset's screen percentage
    float minLighting = 0.35f;  // lighting resolution as a fraction of the render resolution
    float maxLighting = 1.0f;   // the quality preset's lighting fraction
};

class DynamicResolution
{
public:
    void Configure(const DynamicResolutionConfig& config) noexcept;
    [[nodiscard]] const DynamicResolutionConfig& Config() const noexcept
    {
        return m_config;
    }

    // Feeds the timings of one completed frame (ignored when not valid).
    // `outputPixels` is the output (swapchain) size in pixels.
    void OnFrame(const GpuTimings& gpu, double outputPixels) noexcept;

    // What to render the next frame with.
    [[nodiscard]] float ScreenScale() const noexcept;
    [[nodiscard]] float LightingScale() const noexcept;
    // The resolution factor s in [sMin, 1] (1 = the preset's full resolution).
    [[nodiscard]] float Factor() const noexcept
    {
        return m_factor;
    }
    // Forgets the cost model (the scene or the quality changed a lot).
    void Reset() noexcept;

private:
    [[nodiscard]] double Predict(float factor, double outputPixels) const noexcept;
    [[nodiscard]] float MinFactor() const noexcept;

    DynamicResolutionConfig m_config{};
    float m_factor = 1.0f;
    double m_nativeMsPerPixel = 0.0;  // smoothed cost model
    double m_lightingMsPerPixel = 0.0;
    std::uint32_t m_samples = 0;
};

}  // namespace cyber::photon
