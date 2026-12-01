// 21_photon_live: Photon's live, interactive, path-traced scene.
//
// Everything the renderer has grown so far in one real-time view: physically
// based materials (GGX metal and dielectric, glass, water), ray-traced
// reflections and refraction, soft sun shadows, one-bounce-plus global
// illumination, emissive area lights, a physically based sky, light shafts
// through haze, depth of field, temporal accumulation with motion vectors, an
// edge-aware denoiser, bloom, auto exposure and ACES tone mapping.
//
// The camera uses Unreal Engine's viewport controls. Hold the right mouse
// button and use WASD to fly; Alt + left mouse orbits. Press H for the rest.
//
// Usage: cyber_sample_photon_live [--width=N] [--height=N] [--frames=N]
//        [--bounces=N] [--capture=file.bmp] [--capture-frame=N] [--paused]
//        [--camera=x,y,z,yawDeg,pitchDeg]
//
// F12 saves a screenshot next to the working directory.

#include "photon_camera.h"
#include "photon_perf.h"

#include <cyber/core/error.h>
#include <cyber/memory/heap_allocator.h>
#include <cyber/photon/live_renderer.h>
#include <cyber/photon/scene.h>
#include <cyber/platform/filesystem.h>
#include <cyber/platform/input.h>
#include <cyber/platform/platform.h>
#include <cyber/platform/window.h>
#include <cyber/rhi/backend.h>
#include <cyber/rhi/command_list.h>
#include <cyber/rhi/d3d12.h>
#include <cyber/rhi/device.h>
#include <cyber/rhi/submission.h>
#include <cyber/rhi/swapchain.h>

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
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using cyber::photon::Vec3;
using cyber::platform::Key;
using cyber::platform::MouseButton;

namespace
{

void PrintFailure(const char* what, const cyber::core::Error& error)
{
    std::fprintf(stderr, "%s failed: %s (%s)\n", what, cyber::core::ErrorCodeName(error.code),
                 error.message != nullptr ? error.message : "no diagnostic");
}

void PrintHelp()
{
    std::printf(
        "\nPhoton Live -- controls (Unreal Engine viewport style)\n"
        "  RMB + mouse ........ look around\n"
        "  RMB + W A S D ...... fly    Q / E down / up    Shift faster\n"
        "  RMB + wheel ........ fly speed\n"
        "  LMB drag ........... move forward/back and turn\n"
        "  MMB or LMB+RMB drag  pan\n"
        "  Wheel .............. dolly\n"
        "  Alt + LMB .......... orbit what is under the view centre\n"
        "  Alt + RMB / MMB .... dolly / pan around the orbit point\n"
        "  F .................. focus the point under the view centre\n"
        "  Arrow keys ......... move\n"
        "\n"
        "  1 lit  2 albedo  3 normals  4 raw accumulation (no denoiser)\n"
        "  T / Y .............. sun later / earlier (time of day)\n"
        "  G .................. light shafts (haze) on/off\n"
        "  B .................. depth of field on/off (focus follows the view centre)\n"
        "  P .................. pause / resume animation\n"
        "  F1 ................. statistics overlay on/off\n"
        "  F2 ................. bounces 1 / 2 / 3 / 4 (overrides the preset)\n"
        "  F3 ................. fixed lighting resolution 100 / 85 / ... / 33%% (stops dynamic)\n"
        "  F4 ................. quality: Auto / Low / Medium / High / Epic / Cinematic\n"
        "  F5 ................. frame-rate target 30 / 45 / 60 / 90 / 120 / uncapped\n"
        "  F6 ................. dynamic resolution on/off\n"
        "  PageUp / PageDown .. exposure +/-\n"
        "  R .................. reset camera     F11 fullscreen     Esc quit\n\n");
}

// Locks and hides the cursor while a mouse button drags the view, the way the
// Unreal viewport does, so a drag never runs out of screen.
class MouseLock
{
public:
    explicit MouseLock(void* window) noexcept : m_window(window) {}

    // Returns this frame's mouse movement in pixels.
    void Update(bool wantLock, bool focused, float& dx, float& dy) noexcept
    {
        dx = 0.0f;
        dy = 0.0f;
#if defined(_WIN32)
        HWND hwnd = static_cast<HWND>(m_window);
        const bool lock = wantLock && focused;
        if (lock && !m_locked)
        {
            GetCursorPos(&m_anchor);
            SetCapture(hwnd);
            while (ShowCursor(FALSE) >= 0)
            {
            }
            m_locked = true;
            return;
        }
        if (!lock && m_locked)
        {
            SetCursorPos(m_anchor.x, m_anchor.y);
            ReleaseCapture();
            while (ShowCursor(TRUE) < 0)
            {
            }
            m_locked = false;
            return;
        }
        if (m_locked)
        {
            POINT p{};
            GetCursorPos(&p);
            dx = static_cast<float>(p.x - m_anchor.x);
            dy = static_cast<float>(p.y - m_anchor.y);
            SetCursorPos(m_anchor.x, m_anchor.y);
        }
#else
        (void)wantLock;
        (void)focused;
#endif
    }

    ~MouseLock()
    {
#if defined(_WIN32)
        if (m_locked)
        {
            ReleaseCapture();
            while (ShowCursor(TRUE) < 0)
            {
            }
        }
#endif
    }

private:
    void* m_window = nullptr;
    bool m_locked = false;
#if defined(_WIN32)
    POINT m_anchor{};
#endif
};

// Writes a BGRA8 image (rows `pitch` bytes apart) as a 24-bit BMP.
bool WriteBmp(const char* path, const unsigned char* bgra, unsigned width, unsigned height,
              unsigned pitch)
{
    std::FILE* file = std::fopen(path, "wb");
    if (file == nullptr)
        return false;
    const unsigned rowBytes = (width * 3 + 3) & ~3u;
    const unsigned dataBytes = rowBytes * height;
    unsigned char header[54]{};
    header[0] = 'B';
    header[1] = 'M';
    const unsigned fileBytes = 54 + dataBytes;
    std::memcpy(header + 2, &fileBytes, 4);
    const unsigned offset = 54;
    std::memcpy(header + 10, &offset, 4);
    const unsigned infoBytes = 40;
    std::memcpy(header + 14, &infoBytes, 4);
    std::memcpy(header + 18, &width, 4);
    std::memcpy(header + 22, &height, 4);
    header[26] = 1;
    header[28] = 24;
    std::memcpy(header + 34, &dataBytes, 4);
    bool ok = std::fwrite(header, 1, 54, file) == 54;
    // Sized to the image: a fixed 8192-pixel row buffer was read past its end
    // (rowBytes comes from `width`) for wider screenshots.
    std::vector<unsigned char> row(rowBytes, 0);
    for (unsigned y = 0; ok && y < height; ++y)
    {
        const unsigned char* src = bgra + static_cast<std::size_t>(height - 1 - y) * pitch;
        for (unsigned x = 0; x < width; ++x)
        {
            row[x * 3 + 0] = src[x * 4 + 0];
            row[x * 3 + 1] = src[x * 4 + 1];
            row[x * 3 + 2] = src[x * 4 + 2];
        }
        ok = std::fwrite(row.data(), 1, rowBytes, file) == rowBytes;
    }
    std::fclose(file);
    return ok;
}

// Fixed lighting resolutions F3 steps through, as a fraction of the output.
constexpr float kScales[] = {1.0f, 0.85f, 0.75f, 0.67f, 0.6f, 0.5f, 0.4f, 0.33f};
constexpr int kScaleCount = static_cast<int>(sizeof(kScales) / sizeof(kScales[0]));

bool ParseUnsigned(const char* argument, const char* prefix, unsigned& out)
{
    const std::size_t length = std::strlen(prefix);
    if (std::strncmp(argument, prefix, length) != 0)
        return false;
    out = static_cast<unsigned>(std::strtoul(argument + length, nullptr, 10));
    return true;
}

// The benchmark flight (--bench): a fixed, repeatable camera path that covers
// what stresses the renderer: a slow orbit, a fast pull-back to a wide shot
// (screen edges disocclude every frame), a sweep at the horizon and a close
// fly-by of the reflective pieces. `t` is seconds; returns false when done.
bool BenchCamera(float t, Vec3& eye, Vec3& target)
{
    constexpr float kLength = 24.0f;
    if (t >= kLength)
        return false;
    const Vec3 courtyard = cyber::photon::V3(0.0f, 0.9f, -0.5f);
    if (t < 6.0f)
    {
        const float a = 0.4f + t * 0.25f;
        eye = cyber::photon::V3(std::sin(a) * 7.0f, 2.2f, -0.5f + std::cos(a) * 7.0f);
        target = courtyard;
    }
    else if (t < 10.0f)
    {
        // Pull back fast: 7 m to 45 m in four seconds.
        const float k = (t - 6.0f) / 4.0f;
        const float s = k * k * (3.0f - 2.0f * k);
        const float a = 1.9f;
        const float r = 7.0f + 38.0f * s;
        eye = cyber::photon::V3(std::sin(a) * r, 2.2f + 10.0f * s, -0.5f + std::cos(a) * r);
        target = courtyard;
    }
    else if (t < 16.0f)
    {
        // Wide shot, sweeping the view across the horizon.
        const float a = 1.9f + (t - 10.0f) * 0.12f;
        eye = cyber::photon::V3(std::sin(a) * 45.0f, 12.2f, -0.5f + std::cos(a) * 45.0f);
        const float look = std::sin((t - 10.0f) * 0.9f) * 12.0f;
        target = courtyard + cyber::photon::V3(look, 0.0f, -look * 0.5f);
    }
    else
    {
        // Swoop back in to a close pass along the pedestal and bench.
        const float k = (t - 16.0f) / 8.0f;
        const float s = k * k * (3.0f - 2.0f * k);
        const Vec3 farEye =
            cyber::photon::V3(std::sin(2.62f) * 45.0f, 12.2f, -0.5f + std::cos(2.62f) * 45.0f);
        const Vec3 nearEye = cyber::photon::V3(-3.0f + 6.0f * k, 1.1f, 4.6f - 1.2f * k);
        eye = farEye + (nearEye - farEye) * s;
        target = cyber::photon::V3(-0.5f + 1.5f * k, 0.8f, 1.0f) * s + courtyard * (1.0f - s);
    }
    return true;
}

}  // namespace

int main(int argc, char** argv)
{
    unsigned width = 1280;
    unsigned height = 720;
    unsigned frameLimit = 0;
    unsigned bounces = 1;
    float startScale = 0.0f;  // 0: choose automatically
    unsigned captureFrame = 0;
    unsigned captureCount = 1;
    const char* capturePath = nullptr;
    bool startPaused = false;
    bool noHaze = false;
    bool hazeOn = false;
    bool demo = false;
    float demoTime = 0.0f;
    unsigned startView = 1;
    bool customCamera = false;
    float cameraArgs[5] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    float turnDegrees = 0.0f;  // --turn: yaw per frame, for disocclusion tests
    float targetFpsArg = 0.0f;
    const char* qualityArg = nullptr;
    bool recalibrate = false;
    bool noOverlay = false;
    bool bench = false;
    float screenArg_ = 0.0f;
    for (int i = 1; i < argc; ++i)
    {
        if (ParseUnsigned(argv[i], "--width=", width) ||
            ParseUnsigned(argv[i], "--height=", height) ||
            ParseUnsigned(argv[i], "--frames=", frameLimit) ||
            ParseUnsigned(argv[i], "--bounces=", bounces) ||
            ParseUnsigned(argv[i], "--capture-frame=", captureFrame) ||
            ParseUnsigned(argv[i], "--capture-count=", captureCount))
            continue;
        unsigned scaleArg = 0;
        if (ParseUnsigned(argv[i], "--scale=", scaleArg))
        {
            // Percent of the output resolution the lighting is traced at.
            startScale = static_cast<float>(scaleArg) / 100.0f;
            continue;
        }
        unsigned fpsArg = 0;
        if (ParseUnsigned(argv[i], "--target-fps=", fpsArg))
        {
            targetFpsArg = static_cast<float>(fpsArg);
            continue;
        }
        if (std::strncmp(argv[i], "--quality=", 10) == 0)
        {
            qualityArg = argv[i] + 10;
            continue;
        }
        unsigned screenArg = 0;
        if (ParseUnsigned(argv[i], "--screen=", screenArg))
        {
            screenArg_ = static_cast<float>(screenArg);
            continue;
        }
        if (std::strcmp(argv[i], "--recalibrate") == 0)
        {
            recalibrate = true;
            continue;
        }
        if (std::strcmp(argv[i], "--no-overlay") == 0)
        {
            noOverlay = true;
            continue;
        }
        if (std::strcmp(argv[i], "--bench") == 0)
        {
            bench = true;
            continue;
        }
        unsigned viewArg = 0;
        if (ParseUnsigned(argv[i], "--view=", viewArg))
        {
            startView = viewArg;
            continue;
        }
        if (std::strcmp(argv[i], "--demo") == 0)
        {
            demo = true;
            continue;
        }
        if (std::strcmp(argv[i], "--haze") == 0)
        {
            hazeOn = true;
            continue;
        }
        if (std::strcmp(argv[i], "--no-haze") == 0)
        {
            noHaze = true;
            continue;
        }
        if (std::strcmp(argv[i], "--paused") == 0)
        {
            startPaused = true;
            continue;
        }
        if (std::strncmp(argv[i], "--camera=", 9) == 0)
        {
            customCamera =
                std::sscanf(argv[i] + 9, "%f,%f,%f,%f,%f", &cameraArgs[0], &cameraArgs[1],
                            &cameraArgs[2], &cameraArgs[3], &cameraArgs[4]) == 5;
            continue;
        }
        if (std::strncmp(argv[i], "--turn=", 7) == 0)
        {
            turnDegrees = static_cast<float>(std::atof(argv[i] + 7));
            continue;
        }
        if (std::strncmp(argv[i], "--capture=", 10) == 0)
        {
            capturePath = argv[i] + 10;
            continue;
        }
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0)
        {
            std::printf("usage: cyber_sample_photon_live [--width=N] [--height=N] [--frames=N]\n"
                        "  [--quality=auto|low|medium|high|epic|cinematic] [--target-fps=N]\n"
                        "  [--scale=P] [--screen=P] [--recalibrate] [--no-overlay] [--bench] "
                        "[--bounces=N]\n"
                        "  [--haze] [--demo] [--paused] [--camera=x,y,z,yaw,pitch] [--turn=deg]\n"
                        "  [--capture=file.bmp --capture-frame=N]\n");
            PrintHelp();
            return 0;
        }
        std::fprintf(stderr, "unknown argument: %s\n", argv[i]);
        return 2;
    }
    if (!cyber::platform::IsWindowSystemSupported())
    {
        std::printf("Photon Live needs a window system.\n");
        return 77;
    }
    const cyber::rhi::Backend* backend = cyber::rhi::D3D12Backend();
    if (backend == nullptr || backend->enumerateAdapters(nullptr, 0) == 0)
    {
        std::printf("Photon Live needs a Direct3D 12 adapter.\n");
        return 77;
    }

    cyber::memory::HeapAllocator heap;
    cyber::platform::WindowDesc windowDesc{};
    windowDesc.title = "Photon Renderer - Live";
    windowDesc.width = static_cast<int>(width);
    windowDesc.height = static_cast<int>(height);
    auto createdWindow = cyber::platform::Window::Create(windowDesc, heap);
    if (!createdWindow)
    {
        PrintFailure("Window::Create", createdWindow.Error());
        return 1;
    }
    cyber::platform::Window window = std::move(createdWindow.Value());

    cyber::rhi::DeviceDesc deviceDesc{};
    deviceDesc.backend = backend;
    deviceDesc.validation = cyber::rhi::ValidationLevel::Off;
    deviceDesc.label = "Photon Live";
    auto createdDevice = cyber::rhi::Device::Create(deviceDesc, heap);
    if (!createdDevice)
    {
        PrintFailure("Device::Create", createdDevice.Error());
        return 1;
    }
    cyber::rhi::Device device = std::move(createdDevice.Value());

    cyber::rhi::SwapChainDesc swapDesc{};
    swapDesc.surface.nativeWindow = window.NativeHandle();
    swapDesc.surface.width = static_cast<cyber::core::u32>(window.Width());
    swapDesc.surface.height = static_cast<cyber::core::u32>(window.Height());
    swapDesc.format = cyber::rhi::Format::BGRA8Unorm;
    swapDesc.imageCount = 2;
    swapDesc.presentMode = cyber::rhi::PresentMode::Fifo;
    swapDesc.label = "Photon Live swapchain";
    // Mailbox: no tearing and no waiting for the display, so a frame that
    // misses a refresh does not lose a whole second one. Fifo is the fallback.
    swapDesc.imageCount = 3;
    swapDesc.presentMode = cyber::rhi::PresentMode::Mailbox;
    auto createdSwap = device.CreateSwapChain(swapDesc);
    if (!createdSwap)
    {
        swapDesc.imageCount = 2;
        swapDesc.presentMode = cyber::rhi::PresentMode::Fifo;
        createdSwap = device.CreateSwapChain(swapDesc);
    }
    if (!createdSwap)
    {
        PrintFailure("CreateSwapChain", createdSwap.Error());
        return 1;
    }
    cyber::rhi::SwapChain swapChain = std::move(createdSwap.Value());

    cyber::photon::Scene scene;
    cyber::photon::BuildShowcaseScene(scene);

    // ---- Performance engine: hardware, settings, calibration ---------------
    const cyber::photon::HardwareProfile hardware =
        cyber::photon::DetectHardware(device.Capabilities().adapter);
    std::printf("GPU: %s (%s, %llu MB dedicated, %llu MB shared)\n", hardware.gpuName.c_str(),
                hardware.integrated ? "integrated" : "discrete",
                static_cast<unsigned long long>(hardware.dedicatedMb),
                static_cast<unsigned long long>(hardware.sharedMb));
    std::printf("CPU: %s, %u threads, %llu MB RAM, display %u Hz\n", hardware.cpuName.c_str(),
                hardware.cpuThreads, static_cast<unsigned long long>(hardware.systemMb),
                hardware.refreshHz);
    const std::string configPath = cyber::photon::PerfConfig::DefaultPath();
    cyber::photon::PerfConfig config;
    (void)config.Load(configPath);
    // Command-line choices win over the file (scripted runs never write it).
    const bool scriptedRun = capturePath != nullptr || frameLimit != 0 || bench;
    if (qualityArg != nullptr)
    {
        cyber::photon::QualityLevel level{};
        config.autoQuality = !cyber::photon::ParseQuality(qualityArg, level);
        if (!config.autoQuality)
            config.quality = level;
    }
    if (targetFpsArg > 0.0f)
        config.targetFps = targetFpsArg;
    if (startScale > 0.0f)
        config.fixedScale = startScale;
    if (noOverlay)
        config.overlay = false;
    if (screenArg_ > 0.0f)
        config.screenPercentage = screenArg_;
    cyber::photon::PerformanceEngine perf;
    perf.Init(hardware, config, recalibrate);
    std::printf("%s\n", perf.LastDecision().c_str());
    bool overlayOn = config.overlay;
    unsigned bounceOverride = bounces != 1 ? bounces : 0;

    cyber::photon::LiveRenderer renderer;
    {
        const auto info = swapChain.Info();
        // Compiled pipelines persist per user (shared with the Photon renderer
        // plugin): the first run compiles them, later runs start at once.
        char cachePath[512] = {};
        if (const char* localAppData = std::getenv("LOCALAPPDATA"))
        {
            char directory[448];
            std::snprintf(directory, sizeof(directory), "%s\\Cyber Labs\\Photon", localAppData);
            if (cyber::platform::CreateDirectories(directory))
                std::snprintf(cachePath, sizeof(cachePath), "%s\\pipelines.bin", directory);
        }
        if (!renderer.Create(device, info.width, info.height, perf.MaxScale(), perf.ScreenScale(),
                             cachePath[0] != '\0' ? cachePath : nullptr))
        {
            std::fprintf(stderr, "Photon renderer initialisation failed.\n");
            return 1;
        }
    }

    cyber::photon::CameraController camera;
    const Vec3 homePosition = cyber::photon::V3(0.6f, 2.1f, 9.4f);
    const float homeYaw = 0.03f;
    const float homePitch = -0.11f;
    camera.Reset(homePosition, homeYaw, homePitch);
    if (customCamera)
        camera.Reset(cyber::photon::V3(cameraArgs[0], cameraArgs[1], cameraArgs[2]),
                     cameraArgs[3] * cyber::photon::kPi / 180.0f,
                     cameraArgs[4] * cyber::photon::kPi / 180.0f);

    cyber::photon::RenderSettings settings;
    if (startView >= 1 && startView <= 4)
        settings.view = static_cast<cyber::photon::DebugView>(startView);
    settings.maxBounces = bounces > 6 ? 6 : bounces;
    if (noHaze)
        settings.fog = false;
    if (hazeOn)
        settings.fog = true;
    const float verticalFov = 55.0f * cyber::photon::kPi / 180.0f;
    bool paused = startPaused;
    float sceneTime = 0.0f;
    MouseLock mouseLock(window.NativeHandle());
    bool focused = true;
    bool resetHistory = false;

    PrintHelp();
    std::printf("Rendering on %s. %s\n", device.BackendName(),
                "Hold the right mouse button and use WASD to fly.");

    auto lastTime = std::chrono::steady_clock::now();
    double titleTimer = 0.0;
    double frameTimeAccum = 0.0;
    unsigned framesInWindow = 0;
    unsigned renderedFrames = 0;
    auto benchStart = std::chrono::steady_clock::now();
    double timingRecord = 0.0;
    double timingPresent = 0.0;
    double timingWait = 0.0;
    const bool timing = std::getenv("PHOTON_TIMING") != nullptr;
    cyber::photon::GpuTimings gpuSum{};
    unsigned gpuSamples = 0;
    cyber::photon::GpuTimings lastGpu{};
    cyber::photon::OverlayText overlay;
    float lastFrameMs = 16.0f;
    // Benchmark statistics: every frame's time, for the average and 1% low.
    std::vector<float> benchFrames;
    cyber::photon::GpuTimings benchGpu{};
    unsigned benchGpuSamples = 0;
    float benchTime = 0.0f;
    bool failed = false;
    float focusDistance = 6.0f;

    // Frames in flight: one persistent command list per slot, one fence whose
    // value each submission advances.
    auto createdFence = device.CreateFence(cyber::rhi::FenceDesc{});
    if (!createdFence)
    {
        PrintFailure("CreateFence", createdFence.Error());
        return 1;
    }
    const cyber::rhi::FenceHandle frameFence = createdFence.Value();
    std::array<cyber::rhi::CommandList, cyber::photon::kFramesInFlight> frameLists;
    for (std::uint32_t i = 0; i < cyber::photon::kFramesInFlight; ++i)
    {
        cyber::rhi::CommandListDesc listDesc{};
        listDesc.label = "photon frame";
        auto createdList = device.CreateCommandList(listDesc);
        if (!createdList)
        {
            PrintFailure("CreateCommandList", createdList.Error());
            return 1;
        }
        frameLists[i] = std::move(createdList.Value());
    }
    std::uint64_t slotFenceValue[cyber::photon::kFramesInFlight]{};
    std::uint64_t nextFenceValue = 1;
    std::uint64_t frameSerial = 0;
    bool screenshotRequested = false;
    unsigned screenshotIndex = 0;
    if (capturePath != nullptr && captureFrame == 0)
        captureFrame = 120;

    while (window.IsOpen() && !failed)
    {
        window.BeginFrame();
        window.PollEvents();
        cyber::platform::WindowEvent event{};
        bool resized = false;
        while (window.PollEvent(event))
        {
            using cyber::platform::WindowEventType;
            const cyber::platform::InputState& in = window.Input();
            const bool flying = in.IsMouseButtonDown(MouseButton::Right);
            switch (event.type)
            {
            case WindowEventType::Close:
                window.RequestClose();
                break;
            case WindowEventType::Resize:
                resized = true;
                break;
            case WindowEventType::FocusGained:
                focused = true;
                break;
            case WindowEventType::FocusLost:
                focused = false;
                break;
            case WindowEventType::KeyDown:
                if (event.key == Key::Escape)
                    window.RequestClose();
                else if (event.key == Key::F12)
                    screenshotRequested = true;
                else if (event.key == Key::F11)
                    (void)window.SetFullscreen(!window.IsFullscreen());
                else if (event.key == Key::Digit1)
                    settings.view = cyber::photon::DebugView::Lit;
                else if (event.key == Key::Digit2)
                    settings.view = cyber::photon::DebugView::Albedo;
                else if (event.key == Key::Digit3)
                    settings.view = cyber::photon::DebugView::Normals;
                else if (event.key == Key::Digit4)
                    settings.view = cyber::photon::DebugView::Raw;
                else if (event.key == Key::F1)
                    overlayOn = !overlayOn;
                else if (event.key == Key::F2)
                {
                    bounceOverride = settings.maxBounces % 4 + 1;
                    resetHistory = true;
                    std::printf("Bounces: %u\n", bounceOverride);
                }
                else if (event.key == Key::F3)
                {
                    // Step a fixed lighting resolution; the output stays native.
                    const float current = renderer.RenderScale();
                    float next = kScales[0];
                    for (int i = 0; i < kScaleCount; ++i)
                        if (kScales[i] < current - 0.001f)
                        {
                            next = kScales[i];
                            break;
                        }
                    perf.SetFixedScale(next);
                    std::printf("%s\n", perf.LastDecision().c_str());
                }
                else if (event.key == Key::F4)
                {
                    perf.CycleQuality();
                    bounceOverride = 0;
                    resetHistory = true;
                    std::printf("%s\n", perf.LastDecision().c_str());
                }
                else if (event.key == Key::F5)
                {
                    perf.CycleTargetFps();
                    std::printf("%s\n", perf.LastDecision().c_str());
                }
                else if (event.key == Key::F6)
                {
                    perf.ToggleDynamicResolution();
                    std::printf("%s\n", perf.LastDecision().c_str());
                }
                else if (event.key == Key::PageUp)
                    settings.exposureEv += 0.25f;
                else if (event.key == Key::PageDown)
                    settings.exposureEv -= 0.25f;
                else if (!flying && event.key == Key::G)
                {
                    settings.fog = !settings.fog;
                    resetHistory = true;
                    std::printf("Light shafts: %s\n", settings.fog ? "on" : "off");
                }
                else if (!flying && event.key == Key::B)
                {
                    settings.depthOfField = !settings.depthOfField;
                    resetHistory = true;
                    std::printf("Depth of field: %s\n", settings.depthOfField ? "on" : "off");
                }
                else if (!flying && event.key == Key::P)
                {
                    paused = !paused;
                    std::printf("Animation: %s\n", paused ? "paused" : "running");
                }
                else if (!flying && event.key == Key::R)
                    camera.Reset(homePosition, homeYaw, homePitch);
                else if (!flying && event.key == Key::H)
                    PrintHelp();
                else if (!flying && event.key == Key::F)
                {
                    const cyber::photon::RayHit hit =
                        cyber::photon::Raycast(scene, camera.Position(), camera.Forward());
                    if (hit.hit)
                    {
                        const float d = hit.t < 2.0f ? 2.0f : (hit.t > 6.0f ? 6.0f : hit.t);
                        camera.Focus(hit.position, d);
                    }
                }
                break;
            default:
                break;
            }
        }
        if (!window.IsOpen())
            break;

        if (resized)
        {
            const int w = window.Width();
            const int h = window.Height();
            if (w > 0 && h > 0)
            {
                const auto info = swapChain.Info();
                if (info.width != static_cast<cyber::core::u32>(w) ||
                    info.height != static_cast<cyber::core::u32>(h))
                {
                    if (!device.WaitIdle() || !swapChain.Resize(static_cast<cyber::core::u32>(w),
                                                                static_cast<cyber::core::u32>(h)))
                    {
                        std::fprintf(stderr, "Swapchain resize failed.\n");
                        break;
                    }
                }
                const auto resizedInfo = swapChain.Info();
                if (!renderer.Resize(resizedInfo.width, resizedInfo.height))
                {
                    std::fprintf(stderr, "Renderer resize failed.\n");
                    break;
                }
            }
        }

        const auto now = std::chrono::steady_clock::now();
        float dt = std::chrono::duration<float>(now - lastTime).count();
        lastTime = now;
        if (dt > 0.1f)
            dt = 0.1f;
        // Captures step time by a fixed 1/30 s per frame, so a frame sequence
        // shows the same motion whatever the GPU speed and builds compare fairly.
        if (capturePath != nullptr)
            dt = 1.0f / 30.0f;

        // ---- Input -----------------------------------------------------------
        const cyber::platform::InputState& in = window.Input();
        cyber::photon::CameraInput camIn;
        camIn.leftButton = in.IsMouseButtonDown(MouseButton::Left);
        camIn.rightButton = in.IsMouseButtonDown(MouseButton::Right);
        camIn.middleButton = in.IsMouseButtonDown(MouseButton::Middle);
        camIn.alt = in.IsKeyDown(Key::Alt);
        camIn.shift = in.IsKeyDown(Key::Shift);
        const bool flying = camIn.rightButton;
        camIn.forward = (flying && in.IsKeyDown(Key::W)) || in.IsKeyDown(Key::Up);
        camIn.back = (flying && in.IsKeyDown(Key::S)) || in.IsKeyDown(Key::Down);
        camIn.left = (flying && in.IsKeyDown(Key::A)) || in.IsKeyDown(Key::Left);
        camIn.right = (flying && in.IsKeyDown(Key::D)) || in.IsKeyDown(Key::Right);
        camIn.up = flying && in.IsKeyDown(Key::E);
        camIn.down = flying && in.IsKeyDown(Key::Q);
        camIn.wheel = in.WheelDelta();
        mouseLock.Update(camera.WantsMouseLock(camIn), focused, camIn.mouseDx, camIn.mouseDy);
        if (camIn.alt)
        {
            const cyber::photon::RayHit pivot =
                cyber::photon::Raycast(scene, camera.Position(), camera.Forward());
            camIn.pivotValid = pivot.hit;
            camIn.pivot = pivot.position;
        }
        // Automated captures ignore the mouse and keys so they are repeatable.
        if (capturePath != nullptr)
            camIn = cyber::photon::CameraInput{};
        // Demo mode: a slow orbit around the courtyard until any mouse button.
        if (demo && (camIn.leftButton || camIn.rightButton || camIn.middleButton))
            demo = false;
        if (demo)
        {
            demoTime += dt;
            const float angle = 0.5f + demoTime * 0.12f;
            const Vec3 target = cyber::photon::V3(0.0f, 0.9f, 0.5f);
            const float radius = 5.6f + 0.9f * std::sin(demoTime * 0.07f);
            const Vec3 eye = cyber::photon::V3(std::sin(angle) * radius,
                                               1.9f + 0.6f * std::sin(demoTime * 0.09f),
                                               0.5f + std::cos(angle) * radius);
            const Vec3 d = cyber::photon::Normalize(target - eye);
            camera.Reset(eye, std::atan2(-d.x, -d.z), std::asin(d.y));
        }
        // Benchmark flight: fixed steps of 1/60 s so every run (and every
        // build) renders exactly the same frames.
        bool benchMoving = false;
        if (bench)
        {
            camIn = cyber::photon::CameraInput{};
            Vec3 eye{};
            Vec3 target{};
            if (!BenchCamera(benchTime, eye, target))
            {
                window.RequestClose();
                break;
            }
            benchTime += 1.0f / 60.0f;
            const Vec3 d = cyber::photon::Normalize(target - eye);
            camera.Reset(eye, std::atan2(-d.x, -d.z), std::asin(d.y));
            benchMoving = true;
        }
        // --turn: a steady yaw of a fixed angle per frame from the start view, so a
        // capture shows exactly what a camera turn reveals.
        bool turning = false;
        if (turnDegrees != 0.0f && customCamera)
        {
            camIn = cyber::photon::CameraInput{};
            camera.Reset(cyber::photon::V3(cameraArgs[0], cameraArgs[1], cameraArgs[2]),
                         (cameraArgs[3] + turnDegrees * static_cast<float>(renderedFrames)) *
                             cyber::photon::kPi / 180.0f,
                         cameraArgs[4] * cyber::photon::kPi / 180.0f);
            turning = true;
        }
        const bool cameraMoved = camera.Update(camIn, dt) || demo || benchMoving || turning;

        // Time of day.
        if (!flying && (in.IsKeyDown(Key::T) || in.IsKeyDown(Key::Y)))
        {
            const float direction = in.IsKeyDown(Key::T) ? -1.0f : 1.0f;
            float& elevation = scene.sun.elevationDegrees;
            elevation = cyber::photon::Clamp(elevation + direction * dt * 12.0f, -4.0f, 85.0f);
            scene.sun.azimuthDegrees += direction * dt * 6.0f;
        }

        // ---- Animation (the engine's job; Photon only renders the result) ----
        if (!paused)
        {
            sceneTime += dt;
            cyber::photon::AnimateShowcaseScene(scene, sceneTime);
        }

        // Autofocus for depth of field: whatever sits under the view centre.
        if (settings.depthOfField)
        {
            const cyber::photon::RayHit hit =
                cyber::photon::Raycast(scene, camera.Position(), camera.Forward());
            const float target = hit.hit ? hit.t : 30.0f;
            focusDistance += (target - focusDistance) * (1.0f - std::exp(-dt * 6.0f));
            settings.focusDistance = focusDistance;
        }

        const auto swapInfo = swapChain.Info();
        // Minimised, the window reports 0x0 while the swapchain keeps its old
        // size: nothing is visible, so an interactive session pauses instead of
        // path tracing full tilt for a hidden window. Scripted runs (--frames,
        // --capture) keep rendering so they always finish.
        const bool minimised = window.Width() <= 0 || window.Height() <= 0;
        const bool scripted = capturePath != nullptr || frameLimit != 0;
        if (swapInfo.width == 0 || swapInfo.height == 0 || (minimised && !scripted))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            continue;
        }

        cyber::photon::FrameDesc frame;
        frame.scene = &scene;
        frame.view.position = camera.Position();
        frame.view.forward = camera.Forward();
        frame.view.right = camera.Right();
        frame.view.up = camera.Up();
        frame.view.tanHalfFovY = std::tan(verticalFov * 0.5f);
        frame.view.tanHalfFovX = frame.view.tanHalfFovY * static_cast<float>(swapInfo.width) /
                                 static_cast<float>(swapInfo.height);
        frame.time = sceneTime;
        frame.deltaTime = dt;
        frame.cameraMoved = cameraMoved;
        frame.sceneAnimated = !paused;
        frame.resetHistory = resetHistory;
        // The performance engine owns the scalability settings; F2 still
        // overrides the bounce count.
        perf.Apply(settings);
        if (bounceOverride != 0)
            settings.maxBounces = bounceOverride;
        if (perf.ScreenScale() != renderer.ScreenScale() &&
            !renderer.SetScreenScale(perf.ScreenScale()))
        {
            std::fprintf(stderr, "Render targets could not be resized.\n");
            break;
        }
        if (perf.MaxScale() != renderer.MaxScale() && !renderer.SetMaxScale(perf.MaxScale()))
        {
            std::fprintf(stderr, "Lighting buffers could not be resized.\n");
            break;
        }
        frame.settings = settings;
        frame.lightingScale = perf.LightingScale();
        frame.overlay = overlayOn ? &overlay : nullptr;
        resetHistory = false;

        // ---- Render ------------------------------------------------------------
        // Up to kFramesInFlight frames are queued: the CPU records frame N+1
        // while the GPU still works on frame N. Before reusing a slot's command
        // list and staging memory, wait for the frame that last used it.
        const auto tSlot0 = std::chrono::steady_clock::now();
        const std::uint32_t slot =
            static_cast<std::uint32_t>(frameSerial % cyber::photon::kFramesInFlight);
        if (slotFenceValue[slot] != 0)
        {
            if (auto waited = device.WaitFence(frameFence, slotFenceValue[slot]); !waited)
            {
                PrintFailure("WaitFence", waited.Error());
                break;
            }
            // The GPU timings of the frame that last used this slot feed the
            // performance engine (and PHOTON_TIMING / --bench reports).
            lastGpu = renderer.ReadTimings(slot, frameFence, slotFenceValue[slot]);
            if (lastGpu.valid)
            {
                auto add = [](cyber::photon::GpuTimings& sum, const cyber::photon::GpuTimings& t)
                {
                    sum.visibility += t.visibility;
                    sum.lighting += t.lighting;
                    sum.denoise += t.denoise;
                    sum.bloom += t.bloom;
                    sum.resolve += t.resolve;
                    sum.present += t.present;
                    sum.total += t.total;
                };
                add(gpuSum, lastGpu);
                ++gpuSamples;
                if (bench && benchTime > 0.5f)
                {
                    add(benchGpu, lastGpu);
                    ++benchGpuSamples;
                }
            }
        }
        else
        {
            lastGpu = cyber::photon::GpuTimings{};
        }
        const auto tRecord0 = std::chrono::steady_clock::now();
        auto acquired = swapChain.AcquireNextImage();
        if (!acquired)
        {
            if (acquired.Error().code == cyber::core::ErrorCode::NotFound)
                continue;
            PrintFailure("AcquireNextImage", acquired.Error());
            break;
        }
        cyber::rhi::CommandList& list = frameLists[slot];
        if (!list.Begin() ||
            !renderer.Record(list, frame, acquired.Value().texture, acquired.Value().view, slot))
        {
            std::fprintf(stderr, "Frame recording failed.\n");
            failed = true;
            break;
        }

        // Screenshot: copy the finished image into a readback buffer.
        const bool capturing =
            screenshotRequested || (capturePath != nullptr && renderedFrames + 1 >= captureFrame &&
                                    renderedFrames + 1 < captureFrame + captureCount);
        cyber::rhi::BufferHandle readback{};
        const unsigned pitch = (swapInfo.width * 4 + 255) & ~255u;
        if (capturing)
        {
            cyber::rhi::BufferDesc readDesc{};
            readDesc.usage = cyber::rhi::BufferUsage::Readback;
            readDesc.sizeBytes = static_cast<cyber::core::u64>(pitch) * swapInfo.height;
            readDesc.label = "photon screenshot";
            auto createdReadback = device.CreateBuffer(readDesc);
            if (createdReadback)
            {
                readback = createdReadback.Value();
                const cyber::rhi::TextureHandle image = acquired.Value().texture;
                const cyber::rhi::TextureBarrier toCopy{image, cyber::rhi::SubresourceRange{},
                                                        cyber::rhi::ResourceState::Present,
                                                        cyber::rhi::ResourceState::CopySource};
                const cyber::rhi::TextureBarrier back{image, cyber::rhi::SubresourceRange{},
                                                      cyber::rhi::ResourceState::CopySource,
                                                      cyber::rhi::ResourceState::Present};
                cyber::rhi::BufferTextureCopy copy{};
                copy.buffer = readback;
                copy.bufferRowPitch = pitch;
                copy.texture = image;
                copy.width = swapInfo.width;
                copy.height = swapInfo.height;
                if (!list.Barrier(
                        {}, cyber::memory::Span<const cyber::rhi::TextureBarrier>(&toCopy, 1)) ||
                    !list.CopyTextureToBuffer(copy) ||
                    !list.Barrier({},
                                  cyber::memory::Span<const cyber::rhi::TextureBarrier>(&back, 1)))
                {
                    std::fprintf(stderr, "Screenshot copy could not be recorded.\n");
                }
            }
        }
        if (!list.End())
        {
            std::fprintf(stderr, "Frame recording failed.\n");
            failed = true;
            break;
        }
        const cyber::rhi::CommandListHandle handle = list.Handle();
        const cyber::rhi::FenceSignal signal{frameFence, nextFenceValue};
        cyber::rhi::SubmitDesc submit{};
        submit.queue = cyber::rhi::QueueKind::Graphics;
        submit.commandLists = cyber::memory::Span<const cyber::rhi::CommandListHandle>(&handle, 1);
        submit.signals = cyber::memory::Span<const cyber::rhi::FenceSignal>(&signal, 1);
        submit.label = "photon frame";
        if (auto submitted = device.Submit(submit); !submitted)
        {
            PrintFailure("Submit", submitted.Error());
            break;
        }
        slotFenceValue[slot] = nextFenceValue++;
        ++frameSerial;
        const auto tPresent0 = std::chrono::steady_clock::now();
        if (auto presented = swapChain.Present(); !presented)
        {
            PrintFailure("Present", presented.Error());
            break;
        }
        const auto tEnd = std::chrono::steady_clock::now();
        // Read-backs need this frame finished.
        if (readback.IsValid() && !device.WaitFence(frameFence, slotFenceValue[slot]))
        {
            std::fprintf(stderr, "Waiting for the captured frame failed.\n");
            break;
        }
        ++renderedFrames;
        if (timing)
        {
            using Ms = std::chrono::duration<double, std::milli>;
            timingWait += Ms(tRecord0 - tSlot0).count();
            timingRecord += Ms(tPresent0 - tRecord0).count();
            timingPresent += Ms(tEnd - tPresent0).count();
            if (renderedFrames % 60 == 0)
            {
                std::printf("CPU: wait %.2f  record+submit %.2f  present %.2f ms",
                            timingWait / 60.0, timingRecord / 60.0, timingPresent / 60.0);
                if (gpuSamples > 0)
                {
                    const double n = static_cast<double>(gpuSamples);
                    std::printf(
                        "  |  GPU: visibility %.2f  lighting %.2f  denoise %.2f  bloom %.2f  "
                        "resolve %.2f  present %.2f  total %.2f ms  (lighting %ux%u)",
                        gpuSum.visibility / n, gpuSum.lighting / n, gpuSum.denoise / n,
                        gpuSum.bloom / n, gpuSum.resolve / n, gpuSum.present / n, gpuSum.total / n,
                        renderer.RenderWidth(), renderer.RenderHeight());
                }
                std::printf("\n");
                timingRecord = timingPresent = timingWait = 0.0;
                gpuSum = cyber::photon::GpuTimings{};
                gpuSamples = 0;
            }
        }

        // ---- Performance engine: calibration and dynamic resolution ---------
        lastFrameMs = dt * 1000.0f;
        if (bench && benchTime > 0.5f)
            benchFrames.push_back(lastFrameMs);
        perf.OnFrame(lastGpu, lastFrameMs, swapInfo.width, swapInfo.height);
        if (perf.TakeLevelChange())
        {
            std::printf("%s\n", perf.LastDecision().c_str());
            resetHistory = true;
        }
        if (renderedFrames == 20)
            benchStart = std::chrono::steady_clock::now();

        if (readback.IsValid())
        {
            const std::size_t bytes = static_cast<std::size_t>(pitch) * swapInfo.height;
            unsigned char* pixels = static_cast<unsigned char*>(std::malloc(bytes));
            char name[64];
            std::string sequenceName;
            const char* path = capturePath;
            if (screenshotRequested || path == nullptr)
            {
                std::snprintf(name, sizeof(name), "photon_screenshot_%02u.bmp", screenshotIndex++);
                path = name;
            }
            else if (captureCount > 1)
            {
                // A sequence: file_00.bmp, file_01.bmp, ... (for flicker measurements).
                std::string base(capturePath);
                if (base.size() > 4 && base.compare(base.size() - 4, 4, ".bmp") == 0)
                    base.resize(base.size() - 4);
                std::snprintf(name, sizeof(name), "_%02u.bmp", renderedFrames - captureFrame);
                sequenceName = base + name;
                path = sequenceName.c_str();
            }
            if (pixels != nullptr &&
                device.ReadBuffer(readback, 0,
                                  cyber::memory::Span<cyber::memory::Byte>(
                                      reinterpret_cast<cyber::memory::Byte*>(pixels), bytes)) &&
                WriteBmp(path, pixels, swapInfo.width, swapInfo.height, pitch))
                std::printf("Saved %s (%u spp)\n", path, renderer.StillFrames());
            else
                std::fprintf(stderr, "Could not save the screenshot.\n");
            std::free(pixels);
            (void)device.DestroyBuffer(readback);
            screenshotRequested = false;
            if (capturePath != nullptr && renderedFrames + 1 >= captureFrame + captureCount &&
                frameLimit == 0)
                window.RequestClose();
        }

        // ---- HUD in the title bar -------------------------------------------
        frameTimeAccum += dt;
        ++framesInWindow;
        titleTimer += dt;
        if (titleTimer >= 0.25)
        {
            const double ms = 1000.0 * frameTimeAccum / framesInWindow;
            const char* viewName = settings.view == cyber::photon::DebugView::Lit       ? "Lit"
                                   : settings.view == cyber::photon::DebugView::Albedo  ? "Albedo"
                                   : settings.view == cyber::photon::DebugView::Normals ? "Normals"
                                                                                        : "Raw";
            char title[320];
            std::snprintf(
                title, sizeof(title),
                "Photon Renderer - Live  |  %ux%u (lighting %ux%u, %d%%)  |  %.1f ms "
                "(%.0f fps)  |  %u spp  |  %u bounces  |  %s%s%s  |  speed %.1f m/s  |  "
                "H = help",
                swapInfo.width, swapInfo.height, renderer.RenderWidth(), renderer.RenderHeight(),
                static_cast<int>(renderer.RenderScale() * 100.0f + 0.5f), ms, 1000.0 / ms,
                renderer.StillFrames(), settings.maxBounces, viewName, settings.fog ? "  haze" : "",
                settings.depthOfField ? "  DOF" : "", camera.Speed());
            window.SetTitle(title);

            // Statistics overlay (F1): frame rate, GPU time per pass, what the
            // performance engine chose and the hardware it chose it for.
            overlay.Clear();
            const cyber::photon::GpuTimings& g = perf.Smoothed();
            const double fps = 1000.0 / ms;
            const std::uint32_t fpsColour =
                perf.TargetFps() <= 0.0f || fps >= perf.TargetFps() * 0.95 ? 0x7CFC7Cu
                : fps >= perf.TargetFps() * 0.8                            ? 0xFFD54Au
                                                                           : 0xFF6A5Au;
            char text[160];
            std::snprintf(
                text, sizeof(text), "PHOTON LIVE   %.0f fps   %.2f ms   %ux%u (render %ux%u, %d%%)",
                fps, ms, swapInfo.width, swapInfo.height, renderer.OutputWidth(),
                renderer.OutputHeight(), static_cast<int>(renderer.ScreenScale() * 100.0f + 0.5f));
            overlay.Add(fpsColour, text);
            if (g.valid)
            {
                std::snprintf(text, sizeof(text),
                              "GPU %.2f ms   vis %.2f  light %.2f  denoise %.2f", g.total,
                              g.visibility, g.lighting, g.denoise);
                overlay.Add(0xE8E8E8u, text);
                std::snprintf(text, sizeof(text),
                              "              bloom %.2f  resolve %.2f  present %.2f", g.bloom,
                              g.resolve, g.present);
                overlay.Add(0xE8E8E8u, text);
            }
            {
                char target[16] = "uncapped";
                if (perf.TargetFps() > 0.0f)
                    std::snprintf(target, sizeof(target), "%.0f fps", perf.TargetFps());
                std::snprintf(
                    text, sizeof(text), "Quality %s%s   target %s   lighting %ux%u (%d%%)%s",
                    perf.AutoQuality() ? "Auto: " : "", cyber::photon::QualityName(perf.Level()),
                    target, renderer.RenderWidth(), renderer.RenderHeight(),
                    static_cast<int>(renderer.RenderScale() * 100.0f + 0.5f),
                    perf.Calibrating() ? "   calibrating..."
                                       : (perf.Dynamic() ? "   dynamic" : "   fixed"));
            }
            overlay.Add(0x8FD3FFu, text);
            std::snprintf(text, sizeof(text), "%u bounces   %u spp   %s%s%s", settings.maxBounces,
                          renderer.StillFrames(), viewName, settings.fog ? "  haze" : "",
                          settings.depthOfField ? "  DOF" : "");
            overlay.Add(0xB8B8B8u, text);
            std::snprintf(text, sizeof(text), "%s  |  %s", hardware.gpuName.c_str(),
                          hardware.cpuName.c_str());
            overlay.Add(0x909090u, text);
            overlay.Add(0x909090u, "F1 stats  F4 quality  F5 target fps  F6 dynamic res  H help");
            titleTimer = 0.0;
            frameTimeAccum = 0.0;
            framesInWindow = 0;
        }
        if (frameLimit != 0 && renderedFrames >= frameLimit)
            window.RequestClose();
    }

    if (renderedFrames > 20)
    {
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - benchStart).count();
        std::printf("Average frame time: %.2f ms over %u frames\n",
                    1000.0 * seconds / (renderedFrames - 20), renderedFrames - 20);
    }
    if (bench && !benchFrames.empty())
    {
        // Average and 1% low (the mean of the slowest 1% of frames).
        std::vector<float> sorted = benchFrames;
        std::sort(sorted.begin(), sorted.end());
        double sum = 0.0;
        for (float f : sorted)
            sum += f;
        const std::size_t worst = std::max<std::size_t>(1, sorted.size() / 100);
        double worstSum = 0.0;
        for (std::size_t i = sorted.size() - worst; i < sorted.size(); ++i)
            worstSum += sorted[i];
        const double avg = sum / static_cast<double>(sorted.size());
        const double low = worstSum / static_cast<double>(worst);
        std::printf("BENCH: %zu frames  avg %.2f ms (%.1f fps)  1%% low %.2f ms (%.1f fps)\n",
                    sorted.size(), avg, 1000.0 / avg, low, 1000.0 / low);
        if (benchGpuSamples > 0)
        {
            const double n = static_cast<double>(benchGpuSamples);
            std::printf("BENCH GPU: total %.2f  visibility %.2f  lighting %.2f  denoise %.2f  "
                        "bloom %.2f  resolve %.2f  present %.2f ms\n",
                        benchGpu.total / n, benchGpu.visibility / n, benchGpu.lighting / n,
                        benchGpu.denoise / n, benchGpu.bloom / n, benchGpu.resolve / n,
                        benchGpu.present / n);
        }
    }
    // Remember the choices and the calibration for the next launch.
    if (!scriptedRun)
    {
        cyber::photon::PerfConfig saved = perf.Config();
        saved.overlay = overlayOn;
        if (!saved.Save(configPath))
            std::fprintf(stderr, "Could not write %s\n", configPath.c_str());
    }
    (void)device.WaitIdle();
    renderer.Destroy();
    (void)device.DestroyFence(frameFence);
    return failed ? 1 : 0;
}
