#include "photon_perf.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace cyber::photon
{

namespace
{

// The scalability table. Lighting scale ranges are fractions of the output
// resolution per axis; the output itself is always native.
constexpr QualityPreset kPresets[] = {
    // Lighting ranges are fractions of the render size; the render size is
    // the screen percentage of the swapchain.
    //  name         min    max   bounces passes detail screen
    {"Low", 0.33f, 0.60f, 1, 2, 1.0f, 0.65f},       {"Medium", 0.45f, 0.70f, 1, 3, 1.0f, 0.85f},
    {"High", 0.50f, 0.85f, 1, 3, 1.0f, 1.00f},      {"Epic", 0.67f, 1.00f, 2, 3, 1.0f, 1.00f},
    {"Cinematic", 1.00f, 1.00f, 3, 3, 1.0f, 1.00f},
};
static_assert(sizeof(kPresets) / sizeof(kPresets[0]) ==
              static_cast<std::size_t>(QualityLevel::Count));

constexpr float kTargets[] = {30.0f, 45.0f, 60.0f, 90.0f, 120.0f, 0.0f};

// Relative cost of a preset's lighting work per lighting pixel (High = 1):
// each extra bounce adds a traced segment, and the denoiser is about a
// quarter of it.
double LightingWork(const QualityPreset& p) noexcept
{
    const double trace = (1.0 + 0.55 * (static_cast<double>(p.bounces) - 1.0));
    return trace * 0.75 + 0.25 * (static_cast<double>(p.denoisePasses) / 3.0);
}

std::string Trim(const std::string& s)
{
    std::size_t a = 0;
    std::size_t b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a])) != 0)
        ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])) != 0)
        --b;
    return s.substr(a, b - a);
}

}  // namespace

const QualityPreset& Preset(QualityLevel level) noexcept
{
    const auto i = static_cast<std::size_t>(level);
    return kPresets[i < static_cast<std::size_t>(QualityLevel::Count) ? i : 2];
}

const char* QualityName(QualityLevel level) noexcept
{
    return Preset(level).name;
}

bool ParseQuality(const char* text, QualityLevel& out) noexcept
{
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(QualityLevel::Count); ++i)
    {
#if defined(_WIN32)
        if (_stricmp(text, kPresets[i].name) == 0)
#else
        if (strcasecmp(text, kPresets[i].name) == 0)
#endif
        {
            out = static_cast<QualityLevel>(i);
            return true;
        }
    }
    return false;
}

std::string HardwareProfile::Key() const
{
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "|%04x:%04x|%u", vendorId, deviceId, driverVersion);
    return gpuName + buffer;
}

HardwareProfile DetectHardware(const cyber::rhi::AdapterInfo& adapter)
{
    HardwareProfile h;
    h.gpuName = adapter.name;
    h.vendorId = adapter.vendorId;
    h.deviceId = adapter.deviceId;
    h.driverVersion = adapter.driverVersion;
    h.dedicatedMb = adapter.dedicatedVideoMemoryBytes >> 20;
    h.sharedMb = adapter.sharedSystemMemoryBytes >> 20;
    // Integrated GPUs share system memory and report little or none of their
    // own. Intel's Arc cards are the discrete exception from that vendor.
    const bool intel = h.vendorId == 0x8086;
    const bool arc = h.gpuName.find("Arc") != std::string::npos;
    h.integrated = h.dedicatedMb < 512 || (intel && !arc);
    h.cpuThreads = std::max(1u, std::thread::hardware_concurrency());
#if defined(_WIN32)
    char cpu[128] = {};
    DWORD size = sizeof(cpu);
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                     "ProcessorNameString", RRF_RT_REG_SZ, nullptr, cpu, &size) == ERROR_SUCCESS)
        h.cpuName = Trim(cpu);
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (GlobalMemoryStatusEx(&memory))
        h.systemMb = memory.ullTotalPhys >> 20;
    DEVMODEA mode{};
    mode.dmSize = sizeof(mode);
    if (EnumDisplaySettingsA(nullptr, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
        h.refreshHz = mode.dmDisplayFrequency;
#endif
    if (h.cpuName.empty())
        h.cpuName = "unknown CPU";
    return h;
}

// ---- Config file -------------------------------------------------------------

std::string PerfConfig::DefaultPath()
{
#if defined(_WIN32)
    char path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameA(nullptr, path, MAX_PATH);
    if (n > 0 && n < MAX_PATH)
    {
        std::string s(path, n);
        const std::size_t slash = s.find_last_of("\\/");
        if (slash != std::string::npos)
            return s.substr(0, slash + 1) + "photon_live.ini";
    }
#endif
    return "photon_live.ini";
}

bool PerfConfig::Load(const std::string& path)
{
    std::FILE* file = std::fopen(path.c_str(), "r");
    if (file == nullptr)
        return false;
    char line[512];
    while (std::fgets(line, sizeof(line), file) != nullptr)
    {
        const std::string text = Trim(line);
        if (text.empty() || text[0] == ';' || text[0] == '#' || text[0] == '[')
            continue;
        const std::size_t eq = text.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = Trim(text.substr(0, eq));
        const std::string value = Trim(text.substr(eq + 1));
        if (key == "Quality")
        {
            QualityLevel level{};
            autoQuality = !ParseQuality(value.c_str(), level);
            if (!autoQuality)
                quality = level;
        }
        else if (key == "TargetFps")
            targetFps = static_cast<float>(std::atof(value.c_str()));
        else if (key == "DynamicResolution")
            dynamicResolution = std::atoi(value.c_str()) != 0;
        else if (key == "FixedLightingScale")
            fixedScale = static_cast<float>(std::atof(value.c_str()));
        else if (key == "ScreenPercentage")
            screenPercentage = static_cast<float>(std::atof(value.c_str()));
        else if (key == "StatsOverlay")
            overlay = std::atoi(value.c_str()) != 0;
        else if (key == "CalibratedGpu")
            calibratedKey = value;
        else if (key == "NativeMsPerMegapixel")
            nativeMsPerMpx = std::atof(value.c_str());
        else if (key == "LightingMsPerMegapixel")
            lightMsPerMpx = std::atof(value.c_str());
    }
    std::fclose(file);
    return true;
}

bool PerfConfig::Save(const std::string& path) const
{
    std::FILE* file = std::fopen(path.c_str(), "w");
    if (file == nullptr)
        return false;
    std::fprintf(file,
                 "; Photon Live settings. Written by the viewer; safe to edit.\n"
                 "[Scalability]\n"
                 "; Auto, Low, Medium, High, Epic or Cinematic\n"
                 "Quality=%s\n"
                 "; Frame-rate target for the automatic choices (0 = chosen from the hardware)\n"
                 "TargetFps=%g\n"
                 "DynamicResolution=%d\n"
                 "; Above 0: a fixed lighting resolution (fraction of the output), dynamic off\n"
                 "FixedLightingScale=%g\n"
                 "; 50..100 overrides the preset's screen percentage (0 = use the preset)\n"
                 "ScreenPercentage=%g\n"
                 "StatsOverlay=%d\n"
                 "\n[Calibration]\n"
                 "; Measured by the viewer; delete this section to measure again.\n"
                 "CalibratedGpu=%s\n"
                 "NativeMsPerMegapixel=%.4f\n"
                 "LightingMsPerMegapixel=%.4f\n",
                 autoQuality ? "Auto" : QualityName(quality), targetFps, dynamicResolution ? 1 : 0,
                 fixedScale, screenPercentage, overlay ? 1 : 0, calibratedKey.c_str(),
                 nativeMsPerMpx, lightMsPerMpx);
    std::fclose(file);
    return true;
}

// ---- Engine ------------------------------------------------------------------

void PerformanceEngine::Init(const HardwareProfile& hardware, const PerfConfig& config,
                             bool recalibrate)
{
    m_hardware = hardware;
    m_config = config;
    // Frame-rate target: integrated GPUs aim for a steady 30, discrete ones
    // for 60 (or the display's refresh if lower).
    m_targetFps =
        config.targetFps > 0.0f
            ? config.targetFps
            : (hardware.integrated ? 30.0f
                                   : std::min(60.0f, static_cast<float>(hardware.refreshHz)));
    if (config.targetFps < 0.0f)
        m_targetFps = 0.0f;

    // First guess from the hardware alone.
    QualityLevel guess = QualityLevel::High;
    if (hardware.integrated)
        guess = QualityLevel::Low;
    else if (hardware.dedicatedMb >= 8000)
        guess = QualityLevel::Epic;
    m_level = config.autoQuality ? guess : config.quality;

    const bool cached = !recalibrate && config.calibratedKey == hardware.Key() &&
                        config.nativeMsPerMpx > 0.0 && config.lightMsPerMpx > 0.0;
    m_calibrating = config.autoQuality && !cached && config.fixedScale <= 0.0f;
    const QualityPreset& p = Preset(m_level);
    m_scale = config.fixedScale > 0.0f ? Clamp(config.fixedScale, 0.25f, 1.0f)
                                       : 0.5f * (p.minScale + p.maxScale);
    m_scale = std::min(m_scale, MaxScale());
    if (config.autoQuality && cached)
    {
        m_nativeEma = 0.0;
        m_lightEma = 0.0;
        // The cost model is known: choose straight away (for the 1080p-ish
        // default; the first frames refine it with the real output size).
        m_nativePixels = 1920.0 * 1080.0;
        ChooseLevel();
        m_decision =
            std::string("Using the cached calibration for this GPU: ") + QualityName(m_level);
    }
    else if (m_calibrating)
    {
        m_decision = "Calibrating: measuring this GPU for about a second...";
    }
    else
    {
        m_decision = std::string("Quality: ") + QualityName(m_level) + " (manual)";
    }
    m_levelChanged = true;
}

float PerformanceEngine::MaxScale() const noexcept
{
    if (m_config.fixedScale > 0.0f)
        return Clamp(m_config.fixedScale, 0.25f, 1.0f);
    return Preset(m_level).maxScale;
}

float PerformanceEngine::ScreenScale() const noexcept
{
    if (m_config.screenPercentage > 0.0f)
        return Clamp(m_config.screenPercentage / 100.0f, 0.5f, 1.0f);
    return Preset(m_level).screenScale;
}

void PerformanceEngine::Apply(RenderSettings& settings) const noexcept
{
    const QualityPreset& p = Preset(m_level);
    settings.maxBounces = p.bounces;
    settings.denoisePasses = p.denoisePasses;
    settings.detailBias = p.detailBias;
}

double PerformanceEngine::TargetMs() const noexcept
{
    return m_targetFps > 0.0f ? 1000.0 / m_targetFps : 0.0;
}

double PerformanceEngine::Predict(QualityLevel level, float scale, double screenPixels) const
{
    const double s = m_config.screenPercentage > 0.0f ? ScreenScale() : Preset(level).screenScale;
    const double renderMpx = screenPixels * s * s * 1.0e-6;
    const double light = renderMpx * scale * scale;
    return m_config.nativeMsPerMpx * renderMpx +
           m_config.lightMsPerMpx * light * LightingWork(Preset(level));
}

void PerformanceEngine::ChooseLevel()
{
    if (!m_config.autoQuality)
        return;
    const double target = TargetMs();
    QualityLevel best = QualityLevel::Low;
    if (target <= 0.0)
    {
        best = QualityLevel::Cinematic;
    }
    else
    {
        // The highest preset whose middle of the range fits with 10% headroom
        // (dynamic resolution then has room to move either way).
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(QualityLevel::Count); ++i)
        {
            const auto level = static_cast<QualityLevel>(i);
            const QualityPreset& p = Preset(level);
            const float mid =
                level == QualityLevel::Cinematic ? 1.0f : 0.5f * (p.minScale + p.maxScale);
            if (Predict(level, mid, m_nativePixels) <= target * 0.9)
                best = level;
        }
    }
    if (best != m_level)
        m_levelChanged = true;
    m_level = best;
    const QualityPreset& p = Preset(m_level);
    // Start at the scale the model predicts for the target.
    if (target > 0.0 && m_config.lightMsPerMpx > 0.0)
    {
        const double s = ScreenScale();
        const double renderMpx = m_nativePixels * s * s * 1.0e-6;
        const double nativeMs = m_config.nativeMsPerMpx * renderMpx;
        const double budget = std::max(target * 0.9 - nativeMs, 0.5);
        const double perScale2 = m_config.lightMsPerMpx * renderMpx * LightingWork(p);
        m_scale = static_cast<float>(std::sqrt(budget / std::max(perScale2, 1.0e-6)));
    }
    else
    {
        m_scale = p.maxScale;
    }
    m_scale = Clamp(m_scale, p.minScale, p.maxScale);
}

void PerformanceEngine::FinishCalibration()
{
    m_calibrating = false;
    // The measured lighting cost is normalised to High-equivalent work.
    const double work = LightingWork(Preset(m_level));
    m_config.nativeMsPerMpx = m_sumNativeMsPerMpx / m_samples;
    m_config.lightMsPerMpx = m_sumLightMsPerMpx / m_samples / work;
    m_config.calibratedKey = m_hardware.Key();
    const QualityLevel before = m_level;
    ChooseLevel();
    char text[256];
    std::snprintf(
        text, sizeof(text),
        "Calibrated: native %.2f ms/Mpx, lighting %.2f ms/Mpx -> %s (was %s), lighting %d%%, "
        "target %.0f fps",
        m_config.nativeMsPerMpx, m_config.lightMsPerMpx, QualityName(m_level), QualityName(before),
        static_cast<int>(m_scale * 100.0f + 0.5f), m_targetFps);
    m_decision = text;
    m_levelChanged = true;
}

void PerformanceEngine::OnFrame(const GpuTimings& gpu, float cpuFrameMs, std::uint32_t outWidth,
                                std::uint32_t outHeight)
{
    ++m_frames;
    m_nativePixels = static_cast<double>(outWidth) * outHeight;
    const double k = 0.1;
    if (gpu.valid)
    {
        const double native = gpu.visibility + gpu.bloom + gpu.resolve + gpu.present;
        const double light = gpu.lighting + gpu.denoise;
        auto ema = [k](double& v, double x) { v = v <= 0.0 ? x : v + (x - v) * k; };
        ema(m_smooth.visibility, gpu.visibility);
        ema(m_smooth.lighting, gpu.lighting);
        ema(m_smooth.denoise, gpu.denoise);
        ema(m_smooth.bloom, gpu.bloom);
        ema(m_smooth.resolve, gpu.resolve);
        ema(m_smooth.present, gpu.present);
        ema(m_smooth.total, gpu.total);
        m_smooth.valid = true;
        ema(m_nativeEma, native);
        ema(m_lightEma, light);
        // Calibration: skip warm-up frames (pipelines, caches, clocks).
        if (m_calibrating && m_frames > 20 && gpu.nativePixels > 0.0 && gpu.lightingPixels > 0.0)
        {
            m_sumNativeMsPerMpx += native / (gpu.nativePixels * 1.0e-6);
            m_sumLightMsPerMpx += light / (gpu.lightingPixels * 1.0e-6);
            if (++m_samples >= 40)
                FinishCalibration();
        }
    }
    m_frameMs = m_frameMs <= 0.0 ? cpuFrameMs : m_frameMs + (cpuFrameMs - m_frameMs) * k;
    if (!m_calibrating)
        SteerResolution();
}

// Dynamic resolution: steer the lighting scale so the frame lands at 92% of the
// budget. Lighting cost goes with the square of the scale; the native passes
// do not change. Small steps every few frames keep it from oscillating.
void PerformanceEngine::SteerResolution()
{
    if (!Dynamic() || m_targetFps <= 0.0f)
        return;
    if (++m_sinceSteer < 4)
        return;
    m_sinceSteer = 0;
    const QualityPreset& p = Preset(m_level);
    const double target = TargetMs() * 0.92;
    double nativeMs = m_nativeEma;
    double lightMs = m_lightEma;
    if (lightMs <= 0.0)
    {
        // No GPU timestamps: treat the whole CPU frame time as lighting cost.
        nativeMs = 0.0;
        lightMs = m_frameMs;
    }
    if (lightMs <= 0.0)
        return;
    const double budget = std::max(target - nativeMs, 0.25 * lightMs);
    const float ideal = m_scale * static_cast<float>(std::sqrt(budget / lightMs));
    const float next = Clamp(m_scale + (ideal - m_scale) * 0.35f, p.minScale, p.maxScale);
    if (std::fabs(next - m_scale) >= 0.005f)
        m_scale = next;
}

bool PerformanceEngine::TakeLevelChange() noexcept
{
    const bool changed = m_levelChanged;
    m_levelChanged = false;
    return changed;
}

void PerformanceEngine::CycleQuality()
{
    if (m_config.autoQuality)
    {
        m_config.autoQuality = false;
        m_level = QualityLevel::Low;
    }
    else if (m_level == QualityLevel::Cinematic)
    {
        m_config.autoQuality = true;
        if (m_config.lightMsPerMpx > 0.0)
            ChooseLevel();
    }
    else
    {
        m_level = static_cast<QualityLevel>(static_cast<std::uint32_t>(m_level) + 1);
    }
    m_config.quality = m_level;
    const QualityPreset& p = Preset(m_level);
    if (m_config.fixedScale <= 0.0f)
        m_scale = Clamp(m_scale, p.minScale, p.maxScale);
    m_decision =
        std::string("Quality: ") + (m_config.autoQuality ? "Auto -> " : "") + QualityName(m_level);
    m_levelChanged = true;
}

void PerformanceEngine::CycleTargetFps()
{
    std::size_t i = 0;
    const std::size_t n = sizeof(kTargets) / sizeof(kTargets[0]);
    while (i < n && kTargets[i] != m_targetFps)
        ++i;
    m_targetFps = kTargets[(i + 1) % n];
    m_config.targetFps = m_targetFps > 0.0f ? m_targetFps : -1.0f;
    if (m_config.autoQuality && m_config.lightMsPerMpx > 0.0)
        ChooseLevel();
    char text[96];
    if (m_targetFps > 0.0f)
        std::snprintf(text, sizeof(text), "Target: %.0f fps", m_targetFps);
    else
        std::snprintf(text, sizeof(text), "Target: uncapped (quality first)");
    m_decision = text;
    m_levelChanged = true;
}

void PerformanceEngine::ToggleDynamicResolution()
{
    if (m_config.fixedScale > 0.0f)
    {
        m_config.fixedScale = 0.0f;
        m_config.dynamicResolution = true;
    }
    else
    {
        m_config.dynamicResolution = !m_config.dynamicResolution;
    }
    m_decision = std::string("Dynamic resolution: ") + (Dynamic() ? "on" : "off");
}

void PerformanceEngine::SetFixedScale(float scale)
{
    m_config.fixedScale = Clamp(scale, 0.25f, 1.0f);
    m_scale = m_config.fixedScale;
    m_calibrating = false;
    char text[96];
    std::snprintf(text, sizeof(text), "Lighting resolution fixed at %d%%",
                  static_cast<int>(m_scale * 100.0f + 0.5f));
    m_decision = text;
    m_levelChanged = true;
}

}  // namespace cyber::photon
