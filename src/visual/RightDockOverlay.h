#pragma once

#include "core/RightDockController.h"
#include "visual/DesktopItemsBridge.h"
#include "visual/LiquidGlassSurface.h"
#include "visual/PreviewImage.h"
#include "visual/StripOverlay.h"

#include <windows.h>
#include <wrl/client.h>

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace stagedeck::visual {

struct RightDockCallbacks {
    std::function<void()> onExpandedStateChanged;
    std::function<void(const core::RightPinnedShortcut&)> onActivateShortcut;
    std::function<void(const std::vector<core::RightPinnedShortcut>&)> onPinnedShortcutsChanged;
};

// Persistent right-edge Apple Liquid Glass dock isolating "微信" (zoom scale to right dock)
// and "隔空传送" folder (viscous Liquid Glass lateral drawer + OLE file drag + 1-click Agent copy).
class RightDockOverlay {
public:
    RightDockOverlay();
    ~RightDockOverlay();
    RightDockOverlay(const RightDockOverlay&) = delete;
    RightDockOverlay& operator=(const RightDockOverlay&) = delete;

    bool start(const RECT& monitorRect, const RECT& workAreaRect, float dpiScale,
        RightDockCallbacks callbacks = {}, bool allowCapture = false);
    void stop();

    void onDisplayMetricsChanged(const RECT& monitorRect, const RECT& workAreaRect, float dpiScale);
    void setConfig(const core::RightDockConfig& cfg);
    void setPinnedShortcuts(std::vector<core::RightPinnedShortcut> shortcuts);
    bool addOrPromoteShortcut(core::RightPinnedShortcut shortcut);
    void setDragDropHover(bool hovering);
    void setFullscreenHidden(bool hidden);
    void setVramSleep(bool sleeping);
    bool isEnabled() const noexcept { return controller_.config().enabled; }
    void setDarkWallpaperTheme(bool darkWallpaper);
    void requestFolderRefresh();
    void collapseAll();

    bool isFolderOpenOrAnimating() const noexcept { return controller_.isFolderVisibleOrAnimating(); }
    bool isWeChatExpandedOrAnimating() const noexcept { return controller_.isWeChatExpandedOrAnimating(); }
    bool isExpandedOrZoomed() const noexcept { return controller_.isAnyExpandedOrAnimating(); }
    bool ownsHwnd(HWND hw) const noexcept;
    void syncZOrderBelow(HWND topBarHwnd, HWND topBarPopupHwnd, HWND stripHwnd, HWND flightHwnd);

    // Deterministic verification hooks
    void setTestExternalFolderItems(std::vector<DesktopBridgeRecord> records);
    void setTestIsolateExternalActions(bool isolate) noexcept { testIsolateExternal_ = isolate; }
    bool renderFolderSheetToPixelsForTest(PreviewPixels& outPixels);
    bool renderPillToPixelsForTest(PreviewPixels& outPixels);
    bool isGpuLiquidGlassActive() const noexcept;
    core::RightDockController& controller() noexcept { return controller_; }
    const core::RightDockController& controller() const noexcept { return controller_; }

private:
    static LRESULT CALLBACK pillWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK folderWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK wechatZoomWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK previewWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    LRESULT handlePillMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleFolderMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleWeChatZoomMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    void startWatcherThread();
    void stopWatcherThread();
    void applyPendingFolderItems();
    void refreshTargetDirectory();

    void ensureLayoutsAndBackdrops(bool recaptureFolderBg, bool recapturePillBg, bool recaptureZoomBg = false);
    void syncFolderLiveBackdrop(bool enable);
    void syncPacer(double nowMs);
    void onAnimTick(double nowMs);
    void renderPillFrame(const core::RightDockSnapshot& snap, PreviewPixels* outTestPixels = nullptr);
    void drawFolderUiContents(
        ID2D1RenderTarget* rt,
        ID2D1DeviceContext* dc,
        std::unordered_map<std::wstring, GlassCachedBitmap>& bmpCache,
        const core::RightDockSnapshot& snap,
        float offsetX,
        float offsetY,
        float opacityMul);
    void renderFolderUiTexture(const core::RightDockSnapshot& snap);
    void renderFolderFrame(const core::RightDockSnapshot& snap, PreviewPixels* outTestPixels = nullptr);
    void renderWeChatZoomFrame(const core::RightDockSnapshot& snap);
    void renderTooltipPreview(const core::RightDockSnapshot& snap);
    void syncVisibility(const core::RightDockSnapshot& snap);
    ID2D1Bitmap* resolveShortcutBitmap(ID2D1RenderTarget* rt, const core::RightPinnedShortcut& sc);
    void showShortcutContextMenu(int shortcutIndex, int screenX, int screenY);

    HWND findWeChatMainWindow() const;
    bool captureWindowToZoomSrv(HWND targetHwnd);
    void launchOrWakeWeChat();
    void applyWeChatDockedWindow(const core::RightDockSnapshot& snap);
    void hideWeChatForCollapse();
    void restoreHiddenWeChatOnExit();
    void showFolderItemContextMenu(int itemIndex, int screenX, int screenY);
    double currentClockMs() const noexcept;

    LiquidGlassSurface folderGlass_;
    LiquidGlassSurface zoomGlass_;
    GlassDibSurface fallbackPill_;
    GlassDibSurface fallbackFolder_;
    GlassDibSurface fallbackZoom_;
    GlassDibSurface previewTip_;
    std::unordered_map<std::wstring, std::shared_ptr<const PreviewPixels>> shortcutIcons_;
    std::unordered_map<std::wstring, Microsoft::WRL::ComPtr<ID2D1Bitmap>> shortcutBmpCache_;
    ID2D1RenderTarget* lastPillRt_ = nullptr;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> wcFrameTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> wcFrameSrv_;
    int wcFrameW_ = 0;
    int wcFrameH_ = 0;

    HWND pillHwnd_ = nullptr;
    HWND folderHwnd_ = nullptr;
    HWND wechatZoomHwnd_ = nullptr;
    HWND previewHwnd_ = nullptr;
    HWND wechatTargetHwnd_ = nullptr;
    HWND wechatHiddenByUs_ = nullptr;
    HWND wechatHiddenForFullscreen_ = nullptr;
    double waitingWeChatUntilMs_ = -1.0;
    double lastWeChatLaunchCheckMs_ = 0.0;

    RECT monitorRect_{};
    RECT workAreaRect_{};
    float dpiScale_ = 1.0f;
    bool allowCapture_ = false;
    bool folderExcludeFromCaptureOk_ = false;
    bool folderLiveBackdropOn_ = false;
    bool darkWallpaper_ = true;
    bool testExternalItems_ = false;
    bool testIsolateExternal_ = false;
    bool menuOpen_ = false;
    bool pillUiDirty_ = true;
    bool folderUiDirty_ = true;
    bool folderGlintDirty_ = false;
    bool zoomUiCleared_ = false;
    bool lastPillShown_ = false;
    bool lastFolderShown_ = false;
    bool lastZoomShown_ = false;
    bool lastPreviewShown_ = false;
    bool vramSleep_ = false;
    core::RightPillHit lastTipPill_ = core::RightPillHit::None;
    int lastTipShortcutIdx_ = -1;
    core::RightWeChatAnimState lastTipWeChatState_ = core::RightWeChatAnimState::Collapsed;
    size_t lastTipItemCount_ = 0;
    bool lastTipDark_ = true;
    std::wstring lastTipLabel_;
    int lastTipX_ = 0;
    int lastTipY_ = 0;

    int pillWinX_ = 0, pillWinY_ = 0, pillWinW_ = 0, pillWinH_ = 0;
    int folderWinX_ = 0, folderWinY_ = 0, folderWinW_ = 0, folderWinH_ = 0;
    float folderAnchorXInWin_ = 0.0f;
    float folderAnchorYInWin_ = 0.0f;
    int zoomWinX_ = 0, zoomWinY_ = 0, zoomWinW_ = 0, zoomWinH_ = 0;

    // File drag-out tracking for direct Drag & Drop into Agent apps
    int dragCandidateIdx_ = -1;
    POINT dragStartPt_{};
    bool didStartDrag_ = false;
    bool suppressNextUp_ = false;
    bool pillPressed_ = false;
    bool folderPressed_ = false;

    core::RightDockController controller_;
    RightDockCallbacks callbacks_;
    DesktopItemsBridge folderBridge_;
    std::wstring resolvedFolderDir_;

    StripFramePacer pacer_;
    LARGE_INTEGER qpcFreq_{};
    LARGE_INTEGER qpcStart_{};

    std::mutex folderMu_;
    std::vector<DesktopBridgeRecord> pendingRecords_;
    bool pendingReady_ = false;
    std::wstring watcherDir_;
    HANDLE stopWatchEvent_ = nullptr;
    HANDLE refreshWatchEvent_ = nullptr;
    std::thread watchThread_;
};

} // namespace stagedeck::visual
