#include "photon_display.h"

#include <cyber/platform/time.h>

#include <cmath>

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <dwmapi.h>
#include <windows.h>

namespace photon_plugin
{
namespace
{

[[nodiscard]] HWND ToWindow(const void* window) noexcept
{
    return static_cast<HWND>(const_cast<void*>(window));
}

// The refresh rate of the monitor that shows most of `window`. Windows reports
// whole hertz: the 59, 119, 143 and 239 Hz modes run at 1000/1001 of the next
// whole rate (59.94 Hz and so on).
[[nodiscard]] double MonitorRefreshHz(HWND window) noexcept
{
    HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
    if (monitor == nullptr)
    {
        return 0.0;
    }
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info) == FALSE)
    {
        return 0.0;
    }
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) == FALSE ||
        mode.dmDisplayFrequency <= 1)
    {
        return 0.0;
    }
    const DWORD hertz = mode.dmDisplayFrequency;
    if ((hertz + 1) % 24 == 0 || (hertz + 1) % 30 == 0)
    {
        return static_cast<double>(hertz + 1) * 1000.0 / 1001.0;
    }
    return static_cast<double>(hertz);
}

}  // namespace

bool IsNativeWindow(const void* window) noexcept
{
    return window != nullptr && IsWindow(ToWindow(window)) != FALSE;
}

bool QueryDisplayTiming(const void* window, DisplayTiming& out) noexcept
{
    out = DisplayTiming{};
    if (!IsNativeWindow(window))
    {
        return false;
    }
    const double monitorHz = MonitorRefreshHz(ToWindow(window));

    // The compositor's clock: a windowed swapchain is shown at its refreshes.
    DWM_TIMING_INFO timing{};
    timing.cbSize = sizeof(timing);
    LARGE_INTEGER frequency{};
    LARGE_INTEGER counter{};
    if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &timing)) && timing.qpcRefreshPeriod > 0 &&
        QueryPerformanceFrequency(&frequency) != FALSE && frequency.QuadPart > 0 &&
        QueryPerformanceCounter(&counter) != FALSE)
    {
        const double ticks = static_cast<double>(frequency.QuadPart);
        const double period = static_cast<double>(timing.qpcRefreshPeriod) / ticks;
        // A desktop with displays of different rates composes at one of them;
        // its phase belongs to the window's display only when the rates agree.
        if (monitorHz <= 0.0 || std::fabs(1.0 / period - monitorHz) <= monitorHz * 0.03)
        {
            const double age =
                (static_cast<double>(counter.QuadPart) - static_cast<double>(timing.qpcVBlank)) /
                ticks;
            out.periodSeconds = period;
            out.vblankSeconds = cyber::platform::Clock::NowSeconds() - age;
            out.hasPhase = true;
            return true;
        }
    }
    if (monitorHz > 0.0)
    {
        out.periodSeconds = 1.0 / monitorHz;
        return true;
    }
    return false;
}

}  // namespace photon_plugin

#else

namespace photon_plugin
{

bool IsNativeWindow(const void* window) noexcept
{
    return window != nullptr;
}

bool QueryDisplayTiming(const void* window, DisplayTiming& out) noexcept
{
    (void)window;
    out = DisplayTiming{};
    return false;
}

}  // namespace photon_plugin

#endif
