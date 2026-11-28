#pragma once

#include "core/TopBarController.h"
#include "visual/PreviewImage.h"
#include "visual/TrayBridge.h"

#include <windows.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace stagedeck::visual {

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
        PreviewPixels* outPixels = nullptr);
    bool copyBarPixels(HWND barHwnd, PreviewPixels& outPixels) const;

    bool renderPopup(
        HWND popupHwnd,
        const core::TopBarController& controller,
        const std::vector<TrayAppRecord>& trayApps,
        int originPadPx,
        PreviewPixels* outPixels = nullptr);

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
        bool snapSettled = false);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace stagedeck::visual
