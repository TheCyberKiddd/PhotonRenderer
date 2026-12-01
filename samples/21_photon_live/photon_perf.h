#pragma once

// Photon's performance engine: picks the best image the machine can afford and
// keeps the frame rate there.
//
// 1. Hardware detection: GPU (name, vendor, dedicated and shared memory,
//    integrated or discrete), CPU, system memory and display refresh rate.
// 2. Calibration: the first second or so of real frames is measured with GPU
//    timestamps and split into a cost that scales with the output resolution
//    and one that scales with glossy-lighting work. That cost model
//    predicts every quality preset, and the engine picks the highest one that
//    meets the frame-rate target. The result is cached per GPU and driver in
//    photon_live.ini, so later launches start at the right preset at once.
// 3. Dynamic resolution: every few frames, glossy-reflection resolution is steered
//    within the preset's range to hold the target (the output stays native).
// 4. Scalability presets in the style of Unreal Engine's scalability groups:
//    Low / Medium / High / Epic / Cinematic, each a bundle of glossy scale
//    range, bounces, glossy-filter passes and detail filtering.
//
// Everything is overridable: keys at run time, --quality / --target-fps /
// --scale on the command line, or by editing photon_live.ini.

#include <cyber/photon/live_renderer.h>
#include <cyber/rhi/capabilities.h>

#include <cstdint>
#include <string>

namespace cyber::photon
{

enum class QualityLevel : std::uint32_t
{
    Low = 0,
    Medium,
    High,
    Epic,
    Cinematic,
    Count
};

struct QualityPreset
{
    const char* name;
    float minScale;  // dynamic resolution range of glossy reflections
    float maxScale;
    std::uint32_t bounces;
    std::uint32_t denoisePasses;  // legacy name: glossy reflection filter passes
    float detailBias;             // > 1 filters procedural detail earlier
    float screenScale;            // screen percentage of the geometry passes (1 = native)
};

const QualityPreset& Preset(QualityLevel level) noexcept;
const char* QualityName(QualityLevel level) noexcept;
bool ParseQuality(const char* text, QualityLevel& out) noexcept;

struct HardwareProfile
{
    std::string gpuName;
    std::uint32_t vendorId = 0;
    std::uint32_t deviceId = 0;
    std::uint32_t driverVersion = 0;
    std::uint64_t dedicatedMb = 0;
    std::uint64_t sharedMb = 0;
    bool integrated = false;
    std::string cpuName;
    std::uint32_t cpuThreads = 0;
    std::uint64_t systemMb = 0;
    std::uint32_t refreshHz = 60;

    [[nodiscard]] std::string Key() const;  // identifies GPU + driver for the cache
};

HardwareProfile DetectHardware(const cyber::rhi::AdapterInfo& adapter);

// Persistent user settings (photon_live.ini next to the executable).
struct PerfConfig
{
    bool autoQuality = true;
    QualityLevel quality = QualityLevel::High;
    float targetFps = 0.0f;  // 0: chosen from the hardware
    bool dynamicResolution = true;
    float fixedScale = 0.0f;        // > 0: fixed glossy-reflection scale (dynamic off)
    float screenPercentage = 0.0f;  // > 0: overrides the preset (50..100)
    bool overlay = true;
    // Calibration cache.
    std::string calibratedKey;
    double nativeMsPerMpx = 0.0;  // ms per million output pixels
    double lightMsPerMpx = 0.0;   // ms per million glossy-lighting pixels (High settings)

    static std::string DefaultPath();
    bool Load(const std::string& path);
    bool Save(const std::string& path) const;
};

class PerformanceEngine
{
public:
    void Init(const HardwareProfile& hardware, const PerfConfig& config, bool recalibrate);

    // Feed one frame: GPU timings when valid (else the CPU frame time).
    void OnFrame(const GpuTimings& gpu, float cpuFrameMs, std::uint32_t outWidth,
                 std::uint32_t outHeight);

    // What to render with next.
    [[nodiscard]] float LightingScale() const noexcept
    {
        return m_scale;
    }
    [[nodiscard]] float MaxScale() const noexcept;
    [[nodiscard]] float ScreenScale() const noexcept;
    [[nodiscard]] QualityLevel Level() const noexcept
    {
        return m_level;
    }
    void Apply(RenderSettings& settings) const noexcept;

    // User controls.
    void CycleQuality();    // auto -> Low -> ... -> Cinematic -> auto
    void CycleTargetFps();  // 30 -> 45 -> 60 -> 90 -> 120 -> uncapped
    void ToggleDynamicResolution();
    void SetFixedScale(float scale);  // stops dynamic resolution

    [[nodiscard]] bool Calibrating() const noexcept
    {
        return m_calibrating;
    }
    [[nodiscard]] bool AutoQuality() const noexcept
    {
        return m_config.autoQuality;
    }
    [[nodiscard]] bool Dynamic() const noexcept
    {
        return m_config.dynamicResolution && m_config.fixedScale <= 0.0f;
    }
    [[nodiscard]] float TargetFps() const noexcept
    {
        return m_targetFps;
    }
    [[nodiscard]] const PerfConfig& Config() const noexcept
    {
        return m_config;
    }
    [[nodiscard]] const HardwareProfile& Hardware() const noexcept
    {
        return m_hardware;
    }
    // Smoothed timings for the overlay.
    [[nodiscard]] const GpuTimings& Smoothed() const noexcept
    {
        return m_smooth;
    }
    [[nodiscard]] double SmoothedFrameMs() const noexcept
    {
        return m_frameMs;
    }
    // A one-line description of the last decision, for the console.
    [[nodiscard]] const std::string& LastDecision() const noexcept
    {
        return m_decision;
    }
    // True once after a decision changed the quality level.
    bool TakeLevelChange() noexcept;

private:
    void FinishCalibration();
    void ChooseLevel();
    void SteerResolution();
    [[nodiscard]] double Predict(QualityLevel level, float scale, double nativePixels) const;
    [[nodiscard]] double TargetMs() const noexcept;

    HardwareProfile m_hardware{};
    PerfConfig m_config{};
    QualityLevel m_level = QualityLevel::High;
    float m_scale = 0.5f;
    float m_targetFps = 30.0f;
    bool m_calibrating = false;
    bool m_levelChanged = false;
    std::uint32_t m_frames = 0;
    std::uint32_t m_samples = 0;
    double m_sumNativeMsPerMpx = 0.0;
    double m_sumLightMsPerMpx = 0.0;
    double m_nativePixels = 0.0;
    GpuTimings m_smooth{};
    double m_frameMs = 0.0;
    double m_nativeEma = 0.0;  // ms
    double m_lightEma = 0.0;   // ms
    std::uint32_t m_sinceSteer = 0;
    std::string m_decision;
};

}  // namespace cyber::photon
