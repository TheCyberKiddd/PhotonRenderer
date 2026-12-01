#pragma once

// What the Photon renderer plugin needs to know about the window it presents
// into and the display that shows it. Kept apart from the plugin's main file
// so no Windows header meets the RHI's and renderer's own.

namespace photon_plugin
{

// The refresh timing display pacing follows.
struct DisplayTiming
{
    // Seconds per refresh; 0 when unknown.
    double periodSeconds = 0.0;
    // A recent refresh on the cyber::platform::Clock::NowSeconds() timeline,
    // when the compositor's clock matches the window's display.
    double vblankSeconds = 0.0;
    bool hasPhase = false;
};

// True when `window` names a live native window (an HWND on Windows).
[[nodiscard]] bool IsNativeWindow(const void* window) noexcept;

// Fills `out` for the display that shows most of `window`: its refresh period,
// and the compositor's refresh phase when the compositor runs at that rate.
// Returns false, leaving `out` empty, when neither is known.
[[nodiscard]] bool QueryDisplayTiming(const void* window, DisplayTiming& out) noexcept;

}  // namespace photon_plugin
