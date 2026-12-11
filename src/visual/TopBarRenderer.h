#pragma once

#include "core/TopBarController.h"
#include "visual/PreviewImage.h"
#include "visual/TrayBridge.h"

#include <windows.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace stagedeck::visual {

struct TopBarMediaButtonAnim {
    float hover = 0.0f;          // [0..1] spring hover pill & specular rim
    float scale = 1.0f;          // icon scale (tactile squash ~0.81 -> elastic rebound ~1.09 -> 1.0)
    float pillScale = 1.0f;      // capsule pill scale (~0.90 -> 1.04 -> 1.0)
    float pressGlow = 0.0f;      // [0..1] brief glass sheen flash on press
    float kickX = 0.0f;          // leading chevron signed DIP offset (Prev < 0, Next > 0)
    float trailKickX = 0.0f;     // trailing chevron signed DIP offset (accordion separation)
    float barShiftX = 0.0f;      // stop-bar signed DIP impact shift
    float barScaleY = 1.0f;      // stop-bar elastic vertical stretch on impact
    float rippleProgress = 1.0f; // [0..1] expanding glass tap ring progress (1.0 = settled)
    float rippleAlpha = 0.0f;    // [0..1] tap ring opacity (0.0 = settled)
};

struct TopBarMediaAnimState {
    // 0 = MediaPrev, 1 = MediaPlayPause, 2 = MediaNext
    TopBarMediaButtonAnim buttons[3]{};
    // 0.0 = Play triangle, 1.0 = Pause twin rounded bars
    float playPauseMorph = 0.0f;
    // Subtle rotational flourish in degrees mid-morph (0 at rest)
    float playMorphTwistDeg = 0.0f;
    // Brief luminous accent halo pulse when starting playback [0..1]
    float playStartPulse = 0.0f;
    // Live audio equalizer phase (used inside open Control Center media mini card)
    float playingWavePhase = 0.0f;
    float playingWaveMix = 0.0f;

    static TopBarMediaAnimState settled(bool mediaPlaying) noexcept {
        TopBarMediaAnimState s{};
        s.playPauseMorph = mediaPlaying ? 1.0f : 0.0f;
        s.playingWaveMix = mediaPlaying ? 1.0f : 0.0f;
        return s;
    }

    uint64_t quantizedKey() const noexcept {
        auto mix = [](uint64_t h, int32_t v) noexcept -> uint64_t {
            return (h ^ static_cast<uint64_t>(static_cast<uint32_t>(v))) * 1099511628211ull;
        };
        auto q = [](float v, float scale) noexcept -> int32_t {
            const float scaled = v * scale;
            return static_cast<int32_t>(scaled >= 0.0f ? (scaled + 0.5f) : (scaled - 0.5f));
        };
        uint64_t h = 14695981039346656037ull;
        for (int i = 0; i < 3; ++i) {
            const auto& b = buttons[i];
            h = mix(h, q(b.hover, 200.0f));
            h = mix(h, q(b.scale, 250.0f));
            h = mix(h, q(b.pillScale, 250.0f));
            h = mix(h, q(b.pressGlow, 100.0f));
            h = mix(h, q(b.kickX, 40.0f));
            h = mix(h, q(b.trailKickX, 40.0f));
            h = mix(h, q(b.barShiftX, 40.0f));
            h = mix(h, q(b.barScaleY, 200.0f));
            h = mix(h, q(b.rippleProgress, 120.0f));
            h = mix(h, q(b.rippleAlpha, 120.0f));
        }
        h = mix(h, q(playPauseMorph, 250.0f));
        h = mix(h, q(playMorphTwistDeg, 20.0f));
        h = mix(h, q(playStartPulse, 120.0f));
        h = mix(h, q(playingWavePhase, 24.0f));
        h = mix(h, q(playingWaveMix, 120.0f));
        return h;
    }
};

struct TopBarChromeAnimState {
    // Fluid sliding Liquid Glass hover pill across all non-media TopBar items
    bool hasHoverPill = false;
    RectF hoverPillRect{};
    float hoverPillAlpha = 0.0f;     // [0..1]
    float hoverPillScale = 1.0f;     // tactile press ~0.91 -> rebound ~1.04 -> 1.0

    // Universal tactile press compression + rebound + expanding glass tap ripple
    core::TopBarHitId pressedItemId = core::TopBarHitId::None;
    int pressedTrayIndex = -2;       // >= 0 tray icon, -1 "..." overflow, -2 none
    float pressedItemScale = 1.0f;   // ~0.84 -> ~1.08 -> 1.0
    float pressedPressGlow = 0.0f;   // [0..1]
    RectF rippleTargetRect{};
    float rippleProgress = 1.0f;     // [0..1] (1.0 = settled)
    float rippleAlpha = 0.0f;        // [0..1] (0.0 = settled)

    // Smooth hover micro-lift on the currently hovered TopBar icon/tray app
    core::TopBarHitId hoveredItemId = core::TopBarHitId::None;
    int hoveredTrayIndex = -2;
    float hoveredLift = 0.0f;        // [0..1]

    // Signature per-icon micro-animations (pqoqubbw/icons MIT + macOS SF Symbols)
    float wifiWaveProgress = 1.0f;      // [0..1] sequential dot -> arc1 -> arc2 -> arc3 signal wave
    float bluetoothPulse = 0.0f;        // [0..1] crisp electric pulse
    float sunAngleDeg = 0.0f;           // spring rotation of sun rays
    float sunRayExpand = 0.0f;          // [0..1] radial breathing of sun rays
    float volumeWaveProgress = 1.0f;    // [0..1] staggered sound-wave pulse
    float volumeMuteShakeDip = 0.0f;    // damped horizontal wiggle on mute toggle
    float searchNudge = 0.0f;           // inquisitive magnifying-glass tilt & bounce
    float controlKnobMix = 0.0f;        // [0..1] dual horizontal Control Center knobs sliding opposite ways
    float stageActiveMorph = 1.0f;      // [0..1] smooth Stage Manager center fill & glow
    float stageHoverSlide = 0.0f;       // [0..1] left mini-cards cascade slide
    float imeFlipScaleX = 1.0f;         // [0.2..1.1] crisp flip-pop on 中/A switch
    float trayDotsSpread = 0.0f;        // [0..1] "..." overflow 3-dot outward spread
    bool hasResourceSprings = false;
    float resourceBars[3]{ 0.30f, 0.40f, 0.25f }; // smooth interpolated SSD/MEM/CPU fractions

    uint64_t quantizedKey() const noexcept {
        auto mix = [](uint64_t h, int32_t v) noexcept -> uint64_t {
            return (h ^ static_cast<uint64_t>(static_cast<uint32_t>(v))) * 1099511628211ull;
        };
        auto q = [](float v, float scale) noexcept -> int32_t {
            const float scaled = v * scale;
            return static_cast<int32_t>(scaled >= 0.0f ? (scaled + 0.5f) : (scaled - 0.5f));
        };
        uint64_t h = 14695981039346656037ull;
        h = mix(h, hasHoverPill ? 1 : 0);
        h = mix(h, q(hoverPillRect.left, 4.0f));
        h = mix(h, q(hoverPillRect.right, 4.0f));
        h = mix(h, q(hoverPillAlpha, 160.0f));
        h = mix(h, q(hoverPillScale, 200.0f));
        h = mix(h, static_cast<int32_t>(pressedItemId));
        h = mix(h, pressedTrayIndex);
        h = mix(h, q(pressedItemScale, 220.0f));
        h = mix(h, q(pressedPressGlow, 100.0f));
        h = mix(h, q(rippleTargetRect.left, 2.0f));
        h = mix(h, q(rippleProgress, 120.0f));
        h = mix(h, q(rippleAlpha, 120.0f));
        h = mix(h, static_cast<int32_t>(hoveredItemId));
        h = mix(h, hoveredTrayIndex);
        h = mix(h, q(hoveredLift, 160.0f));
        h = mix(h, q(wifiWaveProgress, 120.0f));
        h = mix(h, q(bluetoothPulse, 120.0f));
        h = mix(h, q(sunAngleDeg, 12.0f));
        h = mix(h, q(sunRayExpand, 120.0f));
        h = mix(h, q(volumeWaveProgress, 120.0f));
        h = mix(h, q(volumeMuteShakeDip, 40.0f));
        h = mix(h, q(searchNudge, 120.0f));
        h = mix(h, q(controlKnobMix, 160.0f));
        h = mix(h, q(stageActiveMorph, 160.0f));
        h = mix(h, q(stageHoverSlide, 120.0f));
        h = mix(h, q(imeFlipScaleX, 160.0f));
        h = mix(h, q(trayDotsSpread, 120.0f));
        h = mix(h, hasResourceSprings ? 1 : 0);
        h = mix(h, q(resourceBars[0], 120.0f));
        h = mix(h, q(resourceBars[1], 120.0f));
        h = mix(h, q(resourceBars[2], 120.0f));
        return h;
    }
};

struct TopBarPopupAnimState {
    // Fluid sliding hover focus pill for dropdown menus & tray grid tiles
    bool hasSlidingRow = false;
    RectF slidingRowRect{};
    float slidingRowAlpha = 0.0f;

    // Fluid 2D sliding hover highlight for Calendar dates
    bool hasSlidingCal = false;
    RectF slidingCalRect{};
    float slidingCalAlpha = 0.0f;

    // Tactile press compression on clicked popup row / Control Center Bento tile / button
    int pressedRowIndex = -1;
    float pressedRowScale = 1.0f;
    float pressedRowGlow = 0.0f;

    // Circular Bento toggle icon bounce on toggle/click
    int bouncedBadgeRow = -1;
    float bouncedBadgeScale = 1.0f;

    // Smooth viscous spring sliders (0..100) + active drag thumb bloom
    bool hasSliderSprings = false;
    float displaySliderValue = 0.0f;
    float volumeSliderValue = 50.0f;
    float displaySliderActive = 0.0f;
    float volumeSliderActive = 0.0f;

    // Live icon micro-motion mirrored inside Control Center
    float wifiWaveProgress = 1.0f;
    float sunAngleDeg = 0.0f;
    float volumeWaveProgress = 1.0f;

    uint64_t quantizedKey() const noexcept {
        auto mix = [](uint64_t h, int32_t v) noexcept -> uint64_t {
            return (h ^ static_cast<uint64_t>(static_cast<uint32_t>(v))) * 1099511628211ull;
        };
        auto q = [](float v, float scale) noexcept -> int32_t {
            const float scaled = v * scale;
            return static_cast<int32_t>(scaled >= 0.0f ? (scaled + 0.5f) : (scaled - 0.5f));
        };
        uint64_t h = 14695981039346656037ull;
        h = mix(h, hasSlidingRow ? 1 : 0);
        h = mix(h, q(slidingRowRect.left, 4.0f));
        h = mix(h, q(slidingRowRect.top, 4.0f));
        h = mix(h, q(slidingRowRect.right, 4.0f));
        h = mix(h, q(slidingRowRect.bottom, 4.0f));
        h = mix(h, q(slidingRowAlpha, 140.0f));
        h = mix(h, hasSlidingCal ? 1 : 0);
        h = mix(h, q(slidingCalRect.left, 4.0f));
        h = mix(h, q(slidingCalRect.top, 4.0f));
        h = mix(h, q(slidingCalAlpha, 140.0f));
        h = mix(h, pressedRowIndex);
        h = mix(h, q(pressedRowScale, 200.0f));
        h = mix(h, q(pressedRowGlow, 100.0f));
        h = mix(h, bouncedBadgeRow);
        h = mix(h, q(bouncedBadgeScale, 200.0f));
        h = mix(h, hasSliderSprings ? 1 : 0);
        h = mix(h, q(displaySliderValue, 10.0f));
        h = mix(h, q(volumeSliderValue, 10.0f));
        h = mix(h, q(displaySliderActive, 100.0f));
        h = mix(h, q(volumeSliderActive, 100.0f));
        h = mix(h, q(wifiWaveProgress, 100.0f));
        h = mix(h, q(sunAngleDeg, 8.0f));
        h = mix(h, q(volumeWaveProgress, 100.0f));
        return h;
    }
};

// Hardware-accelerated Apple-style Direct2D + DirectWrite + Apple WWDC25 Optical Liquid Glass renderer
// for TopBarOverlay (100% transparent top menu bar + optical refraction Liquid Glass Control Center / menus / calendar).
class TopBarRenderer {
public:
    TopBarRenderer();
    ~TopBarRenderer();
    TopBarRenderer(const TopBarRenderer&) = delete;
    TopBarRenderer& operator=(const TopBarRenderer&) = delete;

    // Initializes shared D3D11/D2D1/DWrite/WIC resources. Always safe to call on UI thread.
    bool initialize();
    void shutdown();
    void suspendGpuForSleep();
    void resumeGpuFromSleep();

    // Attaches top bar (transparent layered surface, returns false) or popup window (GPU Liquid Glass, returns true).
    bool attachWindowSurface(HWND hwnd, int widthPx, int heightPx, bool isPopup, bool darkTheme);
    void updateWindowThemeAndBounds(HWND hwnd, int widthPx, int heightPx, bool isPopup, bool darkTheme, bool isShown);
    void detachWindowSurface(HWND hwnd);

    bool isAcrylicActive(HWND hwnd) const noexcept;
    HDC fallbackDc(HWND hwnd) const noexcept;

    void capturePopupBackdrop(
        HWND popupHwnd,
        int screenX,
        int screenY,
        int widthPx,
        int heightPx,
        bool forceSyntheticIfBlack = false);
    bool hasPopupBackdropForSize(HWND popupHwnd, int widthPx, int heightPx) const noexcept;
    void setPopupLiveBackdrop(
        HWND popupHwnd,
        bool active,
        HWND notifyHwnd,
        UINT notifyMsg,
        int screenX,
        int screenY,
        int widthPx,
        int heightPx);
    bool refreshPopupLiveBackdrop(HWND popupHwnd, bool presentNow = true);

    bool renderBar(
        HWND barHwnd,
        const core::TopBarController& controller,
        const std::vector<TrayAppRecord>& trayApps,
        PreviewPixels* outPixels = nullptr,
        const TopBarMediaAnimState* mediaAnim = nullptr,
        const TopBarChromeAnimState* chromeAnim = nullptr);
    bool copyBarPixels(HWND barHwnd, PreviewPixels& outPixels) const;

    bool renderPopup(
        HWND popupHwnd,
        const core::TopBarController& controller,
        const std::vector<TrayAppRecord>& trayApps,
        int originPadPx,
        PreviewPixels* outPixels = nullptr,
        const TopBarMediaAnimState* mediaAnim = nullptr,
        const TopBarPopupAnimState* popupAnim = nullptr);

    bool renderPopupGlass(
        HWND popupHwnd,
        const core::TopBarController& controller,
        const std::vector<TrayAppRecord>& trayApps,
        int originPadPx,
        float openScaleX,
        float openScaleY,
        float openOpacity,
        float translateY,
        float archPx,
        float fluidEnergy,
        float phaseTimeSec,
        float cursorLocalX,
        float cursorLocalY,
        float cursorGlintAlpha,
        PreviewPixels* outPixels = nullptr,
        bool snapSettled = false,
        const TopBarMediaAnimState* mediaAnim = nullptr,
        const TopBarPopupAnimState* popupAnim = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace stagedeck::visual
