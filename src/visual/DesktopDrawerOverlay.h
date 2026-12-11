#pragma once

#include "core/DesktopDrawerController.h"
#include "visual/DesktopItemsBridge.h"
#include "visual/LiquidGlassSurface.h"
#include "visual/PreviewImage.h"
#include "visual/StripOverlay.h"

#include <windows.h>

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace stagedeck::visual {

struct DesktopDrawerCallbacks {
    std::function<void()> onCollapsedByUser;
    std::function<void(const core::DesktopDrawerItem&)> onItemOpened;
    std::function<void(const std::vector<std::wstring>&)> onOrderChanged;
};

// Apple WWDC25 Liquid Glass bottom desktop drawer + reveal pill.
// Uses shared LiquidGlassSurface (D3D11 + DirectComposition + Snell refraction + RGB chromatic dispersion +
// continuous Squircle SDF + coupled viscous fluid springs) with zero Gaussian blur or style-flip flicker.
class DesktopDrawerOverlay {
public:
    DesktopDrawerOverlay();
    ~DesktopDrawerOverlay();
    DesktopDrawerOverlay(const DesktopDrawerOverlay&) = delete;
    DesktopDrawerOverlay& operator=(const DesktopDrawerOverlay&) = delete;

    bool start(const RECT& monitorRect, const RECT& workAreaRect, float dpiScale,
        DesktopDrawerCallbacks callbacks = {}, bool allowCapture = false);
    void stop();

    void onDisplayMetricsChanged(const RECT& monitorRect, const RECT& workAreaRect, float dpiScale);
    void setConfig(const core::DrawerConfig& cfg);
    void setDarkWallpaperTheme(bool darkWallpaper);
    void setExcludedDesktopNames(std::vector<std::wstring> excludedNames);
    void setCustomItemOrder(std::vector<std::wstring> orderedIds);
    void resetCustomItemOrder();
    const std::vector<std::wstring>& customItemOrder() const noexcept { return customItemOrder_; }

    void setStageEmptyContext(bool emptyDesktopNoPopup);
    void setFullscreenHidden(bool hidden);
    void setVramSleep(bool sleeping);
    void dismissManually();
    void revealFromBottom();
    void requestItemsRefresh();

    bool isExpandedOrAnimating() const noexcept;
    bool isSheetVisible() const noexcept;
    bool isTileDragging() const noexcept { return controller_.isTileDragging() || tilePress_.dragStarted; }
    bool ownsHwnd(HWND hw) const noexcept;
    HWND drawerHwnd() const noexcept { return drawerHwnd_; }
    HWND pillHwnd() const noexcept { return pillHwnd_; }

    void syncZOrderBelow(HWND topBarHwnd, HWND topBarPopupHwnd, HWND stripHwnd, HWND flightHwnd);

    // Test hooks for deterministic verification of GPU Liquid Glass, Squircle shading & drag reorder
    void setTestExternalItems(std::vector<DesktopBridgeRecord> records);
    bool renderSheetToPixelsForTest(PreviewPixels& outPixels);
    bool injectTestTileDragReorder(int fromIndex, int toIndex);
    const core::DesktopDrawerController& controller() const noexcept { return controller_; }
    const std::vector<DesktopBridgeRecord>& recordsForTest() const noexcept { return uiBridge_.records(); }
    bool isGpuLiquidGlassActive() const noexcept;

    // Test hook: drive `frames` real scroll animation ticks through the live GPU path and report per-stage timings.
    struct PerfStats {
        int frames = 0;
        int uiRedraws = 0;
        double uiMsTotal = 0.0;     // renderUiTexture (Direct2D UI raster)
        double glassMsTotal = 0.0;  // LiquidGlassSurface::render (shader + Present)
        double tickMsTotal = 0.0;   // whole onAnimTick
        double tickMsMax = 0.0;
        int ticksOver16ms = 0;
    };
    bool benchmarkScrollForTest(int frames, PerfStats& out);

private:
    static LRESULT CALLBACK drawerWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK pillWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleDrawerMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handlePillMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    void startWatcherThread();
    void stopWatcherThread();
    void applyPendingItems();
    void ensureWindowLayoutAndBackdrop(bool recaptureBackdrop);
    void syncLiveBackdrop(bool enable);
    void onAnimTick(double nowMs);
    void drawDrawerUiContents(
        ID2D1RenderTarget* rt,
        ID2D1DeviceContext* dc,
        std::unordered_map<std::wstring, GlassCachedBitmap>& bmpCache,
        const core::DrawerVisualSnapshot& snap,
        float offsetX,
        float offsetY,
        float opacityMul);
    void renderUiTexture();
    void renderFrame(const core::DrawerVisualSnapshot& snap, PreviewPixels* outTestPixels = nullptr);
    void renderPillContent(const core::DrawerVisualSnapshot& snap);
    void syncWindowVisibility(const core::DrawerVisualSnapshot& snap);
    void showItemContextMenu(int itemIndex, int screenX, int screenY);
    void cancelTilePressAndDrag(bool restorePending);
    void finishTileDrag(bool cancelled);
    double currentClockMs() const noexcept;

    struct PendingTilePress {
        bool active = false;
        bool dragStarted = false;
        int itemIndex = -1;
        float downLocalX = 0.0f;
        float downLocalY = 0.0f;
    };

    LiquidGlassSurface glass_;
    GlassDibSurface fallbackSheet_;
    GlassDibSurface fallbackPill_;

    HWND drawerHwnd_ = nullptr;
    HWND pillHwnd_ = nullptr;
    RECT monitorRect_{};
    RECT workAreaRect_{};
    float dpiScale_ = 1.0f;
    bool allowCapture_ = false;
    bool drawerExcludeFromCaptureOk_ = false;
    bool liveBackdropOn_ = false;
    bool darkWallpaper_ = true;
    bool testExternalItems_ = false;
    bool menuOpen_ = false;
    bool initialScanDone_ = false;
    bool deferredEmptyContext_ = false;
    bool hasSyncedEmptyContext_ = false;
    bool uiDirty_ = true;
    bool glintDirty_ = false;
    bool drawerPressed_ = false;
    bool pillPressed_ = false;
    PendingTilePress tilePress_{};
    bool pendingDeferredDuringDrag_ = false;
    std::vector<std::wstring> customItemOrder_;
    bool lastSheetShown_ = false;
    bool lastPillShown_ = false;
    bool vramSleep_ = false;

    int winX_ = 0;
    int winY_ = 0;
    int winW_ = 0;
    int winH_ = 0;
    int pillWinX_ = 0;
    int pillWinY_ = 0;
    int pillWinW_ = 0;
    int pillWinH_ = 0;
    int lastPillAlpha_ = -1;
    size_t lastPillCount_ = 0;
    bool lastPillDark_ = true;
    int lastPillPaintW_ = 0;
    int lastPillPaintH_ = 0;
    float cardCenterXInWin_ = 0.0f;
    float cardBottomYInWin_ = 0.0f;

    core::DesktopDrawerController controller_;
    DesktopDrawerCallbacks callbacks_;
    DesktopItemsBridge uiBridge_;

    StripFramePacer pacer_;
    PerfStats* perfProbe_ = nullptr;
    LARGE_INTEGER qpcFreq_{};
    LARGE_INTEGER qpcStart_{};

    std::mutex excludedMu_;
    std::vector<std::wstring> excludedDesktopNames_;

    std::mutex itemsMu_;
    std::vector<DesktopBridgeRecord> pendingRecords_;
    bool pendingReady_ = false;
    HANDLE stopWatchEvent_ = nullptr;
    HANDLE refreshWatchEvent_ = nullptr;
    std::thread watchThread_;
};

} // namespace stagedeck::visual
