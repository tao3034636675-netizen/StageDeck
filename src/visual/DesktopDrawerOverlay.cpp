#include "visual/DesktopDrawerOverlay.h"

#include "common/Logger.h"
#include "common/PerfDiag.h"
#include "common/AnimActivity.h"

#include <dwmapi.h>
#include <shlobj.h>
#include <shellapi.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace stagedeck::visual {
namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kDrawerClassName[] = L"StageDeckDesktopDrawerOverlay";
constexpr wchar_t kPillClassName[] = L"StageDeckDesktopDrawerPillOverlay";

constexpr UINT kMsgAnimTick = WM_APP + 71;
constexpr UINT kMsgDelayTick = WM_APP + 72;
constexpr UINT kMsgItemsReady = WM_APP + 73;
constexpr UINT kMsgBackdropFrame = WM_APP + 74;
constexpr UINT_PTR kTimerTileLongPress = 19;
constexpr UINT kTileLongPressMs = 200;

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_EXCLUDED_FROM_PEEK
#define DWMWA_EXCLUDED_FROM_PEEK 12
#endif
constexpr DWORD kDwmwcpDoNotRound = 1;

std::wstring knownDir(REFKNOWNFOLDERID fid) {
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(fid, KF_FLAG_DEFAULT, nullptr, &raw)) || !raw) return {};
    std::wstring res(raw);
    CoTaskMemFree(raw);
    return res;
}

} // namespace

DesktopDrawerOverlay::DesktopDrawerOverlay() {
    QueryPerformanceFrequency(&qpcFreq_);
    QueryPerformanceCounter(&qpcStart_);
}

DesktopDrawerOverlay::~DesktopDrawerOverlay() {
    stop();
}

double DesktopDrawerOverlay::currentClockMs() const noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double dt = static_cast<double>(now.QuadPart - qpcStart_.QuadPart);
    return (qpcFreq_.QuadPart > 0) ? (dt * 1000.0 / static_cast<double>(qpcFreq_.QuadPart)) : 0.0;
}

bool DesktopDrawerOverlay::start(
    const RECT& monitorRect,
    const RECT& workAreaRect,
    float dpiScale,
    DesktopDrawerCallbacks callbacks,
    bool allowCapture) {
    stop();
    monitorRect_ = monitorRect;
    workAreaRect_ = workAreaRect;
    dpiScale_ = std::clamp(dpiScale, 0.75f, 4.0f);
    callbacks_ = std::move(callbacks);
    allowCapture_ = allowCapture;

    const HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &DesktopDrawerOverlay::drawerWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kDrawerClassName;
    RegisterClassExW(&wc);

    WNDCLASSEXW pwc{};
    pwc.cbSize = sizeof(pwc);
    pwc.style = CS_HREDRAW | CS_VREDRAW;
    pwc.lpfnWndProc = &DesktopDrawerOverlay::pillWndProc;
    pwc.hInstance = hInst;
    pwc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    pwc.lpszClassName = kPillClassName;
    RegisterClassExW(&pwc);

    core::DrawerConfig cfg = controller_.config();
    controller_.setConfig(
        cfg,
        RectF{
            static_cast<float>(monitorRect_.left), static_cast<float>(monitorRect_.top),
            static_cast<float>(monitorRect_.right), static_cast<float>(monitorRect_.bottom),
        },
        RectF{
            static_cast<float>(workAreaRect_.left), static_cast<float>(workAreaRect_.top),
            static_cast<float>(workAreaRect_.right), static_cast<float>(workAreaRect_.bottom),
        },
        dpiScale_);

    const auto snap = controller_.buildSnapshot();
    drawerHwnd_ = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kDrawerClassName, L"StageDeckDesktopDrawer",
        WS_POPUP,
        static_cast<int>(std::lround(snap.cardRectScreen.left)),
        static_cast<int>(std::lround(snap.cardRectScreen.top)),
        320, 240,
        nullptr, nullptr, hInst, this);
    if (!drawerHwnd_ || !glass_.init(drawerHwnd_)) {
        stop();
        return false;
    }

    if (!glass_.hasGpuPipeline()) {
        SetWindowLongPtrW(drawerHwnd_, GWL_EXSTYLE,
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED);
        SetWindowPos(drawerHwnd_, nullptr, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    } else {
        const BOOL excludePeek = TRUE;
        DwmSetWindowAttribute(drawerHwnd_, DWMWA_EXCLUDED_FROM_PEEK, &excludePeek, sizeof(excludePeek));
        DwmSetWindowAttribute(drawerHwnd_, DWMWA_WINDOW_CORNER_PREFERENCE, &kDwmwcpDoNotRound, sizeof(kDwmwcpDoNotRound));
    }

    pillHwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
        kPillClassName, L"StageDeckDesktopDrawerPill",
        WS_POPUP,
        static_cast<int>(std::lround(snap.pillRectScreen.left)),
        static_cast<int>(std::lround(snap.pillRectScreen.top)),
        static_cast<int>(std::max(1.0f, std::round(snap.pillRectScreen.width()))),
        static_cast<int>(std::max(1.0f, std::round(snap.pillRectScreen.height()))),
        nullptr, nullptr, hInst, this);
    if (!pillHwnd_) {
        stop();
        return false;
    }

    drawerExcludeFromCaptureOk_ = false;
    liveBackdropOn_ = false;
    if (!allowCapture_) {
        drawerExcludeFromCaptureOk_ = (SetWindowDisplayAffinity(drawerHwnd_, WDA_EXCLUDEFROMCAPTURE) != FALSE);
        SetWindowDisplayAffinity(pillHwnd_, WDA_EXCLUDEFROMCAPTURE);
    }

    ensureWindowLayoutAndBackdrop(false);
    pacer_.start(drawerHwnd_, kMsgAnimTick, kMsgDelayTick);
    startWatcherThread();
    return true;
}

void DesktopDrawerOverlay::stop() {
    syncLiveBackdrop(false);
    pacer_.stop();
    stopWatcherThread();
    fallbackSheet_.release();
    fallbackPill_.release();
    if (pillHwnd_) {
        if (IsWindow(pillHwnd_)) DestroyWindow(pillHwnd_);
        pillHwnd_ = nullptr;
    }
    if (drawerHwnd_) {
        if (IsWindow(drawerHwnd_)) DestroyWindow(drawerHwnd_);
        drawerHwnd_ = nullptr;
    }
    glass_.shutdown();
    drawerExcludeFromCaptureOk_ = false;
    liveBackdropOn_ = false;
    initialScanDone_ = false;
    deferredEmptyContext_ = false;
    hasSyncedEmptyContext_ = false;
    uiDirty_ = true;
    glintDirty_ = false;
    drawerPressed_ = false;
    pillPressed_ = false;
    tilePress_ = PendingTilePress{};
    pendingDeferredDuringDrag_ = false;
    lastSheetShown_ = false;
    lastPillShown_ = false;
    winX_ = winY_ = winW_ = winH_ = 0;
    pillWinX_ = pillWinY_ = pillWinW_ = pillWinH_ = 0;
    lastPillAlpha_ = -1;
    lastPillPaintW_ = lastPillPaintH_ = 0;
}

void DesktopDrawerOverlay::setExcludedDesktopNames(std::vector<std::wstring> excludedNames) {
    {
        std::lock_guard<std::mutex> lk(excludedMu_);
        excludedDesktopNames_ = std::move(excludedNames);
    }
    requestItemsRefresh();
}

void DesktopDrawerOverlay::setCustomItemOrder(std::vector<std::wstring> orderedIds) {
    if (customItemOrder_ == orderedIds) return;
    customItemOrder_ = std::move(orderedIds);
    if (controller_.isTileDragging() || tilePress_.dragStarted) return;
    if (!customItemOrder_.empty() && !uiBridge_.records().empty()) {
        std::vector<DesktopBridgeRecord> recs = uiBridge_.records();
        DesktopItemsBridge::applyCustomOrder(recs, customItemOrder_);
        uiBridge_.applyExternalSnapshot(std::move(recs));
        controller_.setItems(uiBridge_.coreItems());
        uiDirty_ = true;
        ensureWindowLayoutAndBackdrop(false);
        const auto snap = controller_.buildSnapshot();
        renderFrame(snap);
        renderPillContent(snap);
    } else if (customItemOrder_.empty() && !testExternalItems_) {
        requestItemsRefresh();
    }
}

void DesktopDrawerOverlay::resetCustomItemOrder() {
    cancelTilePressAndDrag(false);
    const bool hadCustom = !customItemOrder_.empty();
    customItemOrder_.clear();
    if (hadCustom && callbacks_.onOrderChanged) {
        callbacks_.onOrderChanged(customItemOrder_);
    }
    if (!testExternalItems_) {
        requestItemsRefresh();
    }
}

void DesktopDrawerOverlay::startWatcherThread() {
    stopWatcherThread();
    stopWatchEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    refreshWatchEvent_ = CreateEventW(nullptr, FALSE, TRUE, nullptr);
    if (!stopWatchEvent_ || !refreshWatchEvent_) return;

    const HWND target = drawerHwnd_;
    watchThread_ = std::thread([this, target]() {
        const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        DesktopItemsBridge workerBridge;

        const std::wstring uDir = knownDir(FOLDERID_Desktop);
        const std::wstring pDir = knownDir(FOLDERID_PublicDesktop);
        HANDLE hUserDir = !uDir.empty()
            ? FindFirstChangeNotificationW(uDir.c_str(), FALSE,
                FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE)
            : INVALID_HANDLE_VALUE;
        HANDLE hPubDir = (!pDir.empty() && _wcsicmp(pDir.c_str(), uDir.c_str()) != 0)
            ? FindFirstChangeNotificationW(pDir.c_str(), FALSE,
                FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE)
            : INVALID_HANDLE_VALUE;

        bool initialSent = false;
        for (;;) {
            std::vector<HANDLE> waits{ stopWatchEvent_, refreshWatchEvent_ };
            if (hUserDir != INVALID_HANDLE_VALUE) waits.push_back(hUserDir);
            if (hPubDir != INVALID_HANDLE_VALUE) waits.push_back(hPubDir);

            const DWORD wr = WaitForMultipleObjects(static_cast<DWORD>(waits.size()), waits.data(), FALSE, INFINITE);
            if (wr == WAIT_OBJECT_0 || wr == WAIT_FAILED) break;

            if (wr >= WAIT_OBJECT_0 + 2) {
                if (WaitForSingleObject(stopWatchEvent_, 140) == WAIT_OBJECT_0) break;
                while (hUserDir != INVALID_HANDLE_VALUE && WaitForSingleObject(hUserDir, 0) == WAIT_OBJECT_0) {
                    if (!FindNextChangeNotification(hUserDir)) {
                        FindCloseChangeNotification(hUserDir);
                        hUserDir = INVALID_HANDLE_VALUE;
                        break;
                    }
                }
                while (hPubDir != INVALID_HANDLE_VALUE && WaitForSingleObject(hPubDir, 0) == WAIT_OBJECT_0) {
                    if (!FindNextChangeNotification(hPubDir)) {
                        FindCloseChangeNotification(hPubDir);
                        hPubDir = INVALID_HANDLE_VALUE;
                        break;
                    }
                }
            }

            {
                std::lock_guard<std::mutex> lk(excludedMu_);
                workerBridge.setExcludedNames(excludedDesktopNames_);
            }
            const bool changed = workerBridge.refresh();
            if (changed || !initialSent || wr == WAIT_OBJECT_0 + 1) {
                initialSent = true;
                {
                    std::lock_guard<std::mutex> lk(itemsMu_);
                    pendingRecords_ = workerBridge.records();
                    pendingReady_ = true;
                }
                if (target && IsWindow(target)) {
                    PostMessageW(target, kMsgItemsReady, 0, 0);
                }
            }
        }

        if (hUserDir != INVALID_HANDLE_VALUE) FindCloseChangeNotification(hUserDir);
        if (hPubDir != INVALID_HANDLE_VALUE) FindCloseChangeNotification(hPubDir);
        if (SUCCEEDED(hrCom)) CoUninitialize();
    });
}

void DesktopDrawerOverlay::stopWatcherThread() {
    if (stopWatchEvent_) SetEvent(stopWatchEvent_);
    if (watchThread_.joinable()) watchThread_.join();
    if (stopWatchEvent_) { CloseHandle(stopWatchEvent_); stopWatchEvent_ = nullptr; }
    if (refreshWatchEvent_) { CloseHandle(refreshWatchEvent_); refreshWatchEvent_ = nullptr; }
}

void DesktopDrawerOverlay::applyPendingItems() {
    if (testExternalItems_) return;
    if (controller_.isTileDragging() || tilePress_.dragStarted) {
        pendingDeferredDuringDrag_ = true;
        return;
    }
    std::vector<DesktopBridgeRecord> recs;
    {
        std::lock_guard<std::mutex> lk(itemsMu_);
        if (!pendingReady_) return;
        pendingReady_ = false;
        recs = std::move(pendingRecords_);
    }
    pendingDeferredDuringDrag_ = false;
    const bool firstReady = !initialScanDone_;
    initialScanDone_ = true;

    DesktopItemsBridge::applyCustomOrder(recs, customItemOrder_);
    uiBridge_.applyExternalSnapshot(std::move(recs));
    controller_.setItems(uiBridge_.coreItems());
    uiDirty_ = true;

    // Defer backdrop capture until the sheet is actually about to reveal.
    ensureWindowLayoutAndBackdrop(false);

    if (firstReady && deferredEmptyContext_) {
        hasSyncedEmptyContext_ = false;
        setStageEmptyContext(true);
    } else {
        const auto snap = controller_.buildSnapshot();
        renderFrame(snap);
        renderPillContent(snap);
    }
}

void DesktopDrawerOverlay::requestItemsRefresh() {
    if (refreshWatchEvent_) SetEvent(refreshWatchEvent_);
}

void DesktopDrawerOverlay::onDisplayMetricsChanged(const RECT& monitorRect, const RECT& workAreaRect, float dpiScale) {
    monitorRect_ = monitorRect;
    workAreaRect_ = workAreaRect;
    dpiScale_ = std::clamp(dpiScale, 0.75f, 4.0f);
    controller_.setConfig(
        controller_.config(),
        RectF{
            static_cast<float>(monitorRect_.left), static_cast<float>(monitorRect_.top),
            static_cast<float>(monitorRect_.right), static_cast<float>(monitorRect_.bottom),
        },
        RectF{
            static_cast<float>(workAreaRect_.left), static_cast<float>(workAreaRect_.top),
            static_cast<float>(workAreaRect_.right), static_cast<float>(workAreaRect_.bottom),
        },
        dpiScale_);
    uiDirty_ = true;
    ensureWindowLayoutAndBackdrop(drawerHwnd_ && !IsWindowVisible(drawerHwnd_));
    const auto snap = controller_.buildSnapshot();
    renderFrame(snap);
    renderPillContent(snap);
    syncWindowVisibility(snap);
}

void DesktopDrawerOverlay::setConfig(const core::DrawerConfig& cfg) {
    controller_.setConfig(
        cfg,
        RectF{
            static_cast<float>(monitorRect_.left), static_cast<float>(monitorRect_.top),
            static_cast<float>(monitorRect_.right), static_cast<float>(monitorRect_.bottom),
        },
        RectF{
            static_cast<float>(workAreaRect_.left), static_cast<float>(workAreaRect_.top),
            static_cast<float>(workAreaRect_.right), static_cast<float>(workAreaRect_.bottom),
        },
        dpiScale_);
    uiDirty_ = true;
    ensureWindowLayoutAndBackdrop(false);
    pacer_.setAnimating(controller_.isAnimating());
    const auto snap = controller_.buildSnapshot();
    renderFrame(snap);
    renderPillContent(snap);
    syncWindowVisibility(snap);
}

void DesktopDrawerOverlay::setDarkWallpaperTheme(bool darkWallpaper) {
    if (darkWallpaper_ == darkWallpaper) return;
    darkWallpaper_ = darkWallpaper;
    uiDirty_ = true;
    const auto snap = controller_.buildSnapshot();
    renderFrame(snap);
    renderPillContent(snap);
    syncWindowVisibility(snap);
}

void DesktopDrawerOverlay::syncLiveBackdrop(bool enable) {
    const bool want = enable && drawerHwnd_ && !allowCapture_ && !testExternalItems_ &&
        drawerExcludeFromCaptureOk_ && glass_.isGpuActive() && winW_ > 0 && winH_ > 0;
    if (!want) {
        if (liveBackdropOn_) {
            glass_.setLiveBackdropActive(false, nullptr, 0, 0, 0, 0, 0);
            liveBackdropOn_ = false;
        }
        return;
    }
    glass_.setLiveBackdropActive(true, drawerHwnd_, kMsgBackdropFrame, winX_, winY_, winW_, winH_);
    liveBackdropOn_ = true;
}

void DesktopDrawerOverlay::ensureWindowLayoutAndBackdrop(bool recaptureBackdrop) {
    if (!drawerHwnd_) return;
    const auto snap = controller_.buildSnapshot();
    const int cardW = std::max(1, static_cast<int>(std::lround(snap.cardRectScreen.width())));
    const int cardH = std::max(1, static_cast<int>(std::lround(snap.cardRectScreen.height())));

    const float padX = std::round(36.0f * dpiScale_);
    const float topBouncePad = std::round(52.0f * dpiScale_);
    const int nextWinX = static_cast<int>(std::lround(snap.cardRectScreen.left - padX));
    const int nextWinY = static_cast<int>(std::lround(snap.cardRectScreen.top - topBouncePad));
    const int waBottom = static_cast<int>(std::max<LONG>(workAreaRect_.bottom, static_cast<LONG>(std::lround(snap.cardRectScreen.bottom))));
    const int nextWinW = cardW + static_cast<int>(2.0f * padX);
    const int nextWinH = std::max(cardH + static_cast<int>(topBouncePad) + 8, waBottom - nextWinY);

    cardCenterXInWin_ = padX + static_cast<float>(cardW) * 0.5f;
    cardBottomYInWin_ = topBouncePad + static_cast<float>(cardH);

    bool boundsChanged = false;
    if (nextWinX != winX_ || nextWinY != winY_ || nextWinW != winW_ || nextWinH != winH_) {
        winX_ = nextWinX;
        winY_ = nextWinY;
        winW_ = nextWinW;
        winH_ = nextWinH;
        boundsChanged = true;
        SetWindowPos(drawerHwnd_, nullptr, winX_, winY_, winW_, winH_, SWP_NOZORDER | SWP_NOACTIVATE);
    }

    if (glass_.hasGpuPipeline()) {
        glass_.ensureSwapChainSize(winW_, winH_);
        glass_.ensureUiTextureSize(cardW, cardH);
        if ((recaptureBackdrop || testExternalItems_) && !IsWindowVisible(drawerHwnd_)) {
            glass_.captureScreenRectAsBg(winX_, winY_, winW_, winH_, testExternalItems_);
        }
        if (boundsChanged && liveBackdropOn_) {
            syncLiveBackdrop(true);
        }
    }

    if (pillHwnd_) {
        const int px = static_cast<int>(std::lround(snap.pillRectScreen.left));
        const int py = static_cast<int>(std::lround(snap.pillRectScreen.top));
        const int pw = std::max(1, static_cast<int>(std::lround(snap.pillRectScreen.width())));
        const int ph = std::max(1, static_cast<int>(std::lround(snap.pillRectScreen.height())));
        if (px != pillWinX_ || py != pillWinY_ || pw != pillWinW_ || ph != pillWinH_) {
            pillWinX_ = px; pillWinY_ = py; pillWinW_ = pw; pillWinH_ = ph;
            SetWindowPos(pillHwnd_, nullptr, px, py, pw, ph, SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
}

void DesktopDrawerOverlay::setStageEmptyContext(bool emptyDesktopNoPopup) {
    if (vramSleep_) return;
    const bool target = emptyDesktopNoPopup && controller_.config().autoShowOnEmptyStage;
    if (!initialScanDone_) {
        deferredEmptyContext_ = target;
        if (!target) hasSyncedEmptyContext_ = false;
        return;
    }
    if (hasSyncedEmptyContext_ && target == controller_.stageEmptyActive()) return;
    hasSyncedEmptyContext_ = true;

    const bool wasHidden = !controller_.isExpandedOrAnimating() && (!drawerHwnd_ || !IsWindowVisible(drawerHwnd_));
    if (target && wasHidden) {
        ensureWindowLayoutAndBackdrop(true);
    }

    controller_.onStageEmptyChanged(emptyDesktopNoPopup, currentClockMs());
    pacer_.setAnimating(controller_.isAnimating());

    const auto snap = controller_.buildSnapshot();
    renderFrame(snap);
    renderPillContent(snap);
    syncWindowVisibility(snap);
}

void DesktopDrawerOverlay::setFullscreenHidden(bool hidden) {
    if (vramSleep_) hidden = true;
    const bool prev = controller_.isFullscreenHidden();
    if (hidden) {
        cancelTilePressAndDrag(false);
    }
    if (!hidden && !vramSleep_ && controller_.stageEmptyActive() && controller_.config().autoShowOnEmptyStage &&
        (!drawerHwnd_ || !IsWindowVisible(drawerHwnd_))) {
        ensureWindowLayoutAndBackdrop(true);
    }
    controller_.setFullscreenHidden(hidden, currentClockMs());
    if (hidden) {
        hasSyncedEmptyContext_ = false;
        syncLiveBackdrop(false);
    }
    if (hidden || prev != hidden) {
        pacer_.setAnimating(controller_.isAnimating());
        const auto snap = controller_.buildSnapshot();
        if (!vramSleep_) {
            renderFrame(snap);
            renderPillContent(snap);
        }
        syncWindowVisibility(snap);
    }
}

void DesktopDrawerOverlay::setVramSleep(bool sleeping) {
    if (sleeping) {
        vramSleep_ = true;
        cancelTilePressAndDrag(false);
        controller_.setFullscreenHidden(true, currentClockMs());
        hasSyncedEmptyContext_ = false;
        syncLiveBackdrop(false);
        pacer_.setAnimating(false);
        pacer_.cancelDelay();
        if (drawerHwnd_) { ShowWindow(drawerHwnd_, SW_HIDE); lastSheetShown_ = false; }
        if (pillHwnd_) { ShowWindow(pillHwnd_, SW_HIDE); lastPillShown_ = false; }
        glass_.suspendGpuForSleep();
        fallbackSheet_.release();
        fallbackPill_.release();
    } else if (vramSleep_) {
        vramSleep_ = false;
        uiDirty_ = true;
        ensureWindowLayoutAndBackdrop(false);
    }
}

void DesktopDrawerOverlay::dismissManually() {
    cancelTilePressAndDrag(false);
    controller_.dismissManually(currentClockMs());
    pacer_.setAnimating(controller_.isAnimating());
    const auto snap = controller_.buildSnapshot();
    renderFrame(snap);
    renderPillContent(snap);
    syncWindowVisibility(snap);
}

void DesktopDrawerOverlay::revealFromBottom() {
    if (vramSleep_) return;
    const bool wasHidden = !controller_.isExpandedOrAnimating() && (!drawerHwnd_ || !IsWindowVisible(drawerHwnd_));
    if (wasHidden) {
        if (pillHwnd_ && lastPillShown_) {
            lastPillShown_ = false;
            ShowWindow(pillHwnd_, SW_HIDE);
        }
        ensureWindowLayoutAndBackdrop(true);
    }
    controller_.revealFromBottom(currentClockMs());
    pacer_.setAnimating(controller_.isAnimating());
    const auto snap = controller_.buildSnapshot();
    renderFrame(snap);
    renderPillContent(snap);
    syncWindowVisibility(snap);
}

bool DesktopDrawerOverlay::isExpandedOrAnimating() const noexcept { return controller_.isExpandedOrAnimating(); }
bool DesktopDrawerOverlay::isSheetVisible() const noexcept { return drawerHwnd_ && IsWindowVisible(drawerHwnd_); }
bool DesktopDrawerOverlay::ownsHwnd(HWND hw) const noexcept { return hw && (hw == drawerHwnd_ || hw == pillHwnd_); }
bool DesktopDrawerOverlay::isGpuLiquidGlassActive() const noexcept { return glass_.isGpuActive(); }

void DesktopDrawerOverlay::setTestExternalItems(std::vector<DesktopBridgeRecord> records) {
    testExternalItems_ = true;
    initialScanDone_ = true;
    deferredEmptyContext_ = false;
    DesktopItemsBridge::applyCustomOrder(records, customItemOrder_);
    uiBridge_.applyExternalSnapshot(std::move(records));
    controller_.setItems(uiBridge_.coreItems());
    uiDirty_ = true;
    ensureWindowLayoutAndBackdrop(true);
}

bool DesktopDrawerOverlay::injectTestTileDragReorder(int fromIndex, int toIndex) {
    const auto& recs = uiBridge_.records();
    const int n = static_cast<int>(recs.size());
    if (fromIndex < 0 || toIndex < 0 || fromIndex >= n || toIndex >= n) return false;
    const auto snap = controller_.buildSnapshot();
    RectF fromRc{};
    RectF toRc{};
    bool foundFrom = false;
    bool foundTo = false;
    for (const auto& tv : snap.tiles) {
        if (tv.itemIndex == fromIndex) { fromRc = tv.tileRectLocal; foundFrom = true; }
        if (tv.itemIndex == toIndex) { toRc = tv.tileRectLocal; foundTo = true; }
    }
    if (!foundFrom || !foundTo) return false;
    const double t0 = currentClockMs();
    if (!controller_.beginTileDrag(fromIndex, (fromRc.left + fromRc.right) * 0.5f, (fromRc.top + fromRc.bottom) * 0.5f, t0)) {
        return false;
    }
    controller_.updateTileDragLocal((toRc.left + toRc.right) * 0.5f, (toRc.top + toRc.bottom) * 0.5f, t0 + 40.0);
    finishTileDrag(false);
    return true;
}

void DesktopDrawerOverlay::onAnimTick(double nowMs) {
    if (perfdiag::enabled()) {
        static double lastTick = 0.0;
        const double t = perfdiag::nowMs();
        if (lastTick > 0.0 && t - lastTick > 12.0 && t - lastTick < 500.0 && controller_.isAnimating()) {
            perfdiag::logLine("drawer tick gap %.1fms", t - lastTick);
        }
        lastTick = t;
    }
    if ((tilePress_.active || controller_.isTileDragging()) && (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) {
        cancelTilePressAndDrag(true);
        return;
    }
    const auto prevSnap = controller_.buildSnapshot();
    const bool prevAnim = controller_.isAnimating();
    const bool hadGlintDirty = glintDirty_;
    glintDirty_ = false;
    const bool changed = controller_.tick(nowMs);
    pacer_.setAnimating(controller_.isAnimating() || glintDirty_);
    if (!changed && !prevAnim && !hadGlintDirty) return;

    const auto snap = controller_.buildSnapshot();
    if (std::fabs(snap.scrollOffsetPx - prevSnap.scrollOffsetPx) > 0.1f ||
        snap.hoveredTileIndex != prevSnap.hoveredTileIndex ||
        snap.hoveredButton != prevSnap.hoveredButton ||
        snap.dragActive != prevSnap.dragActive ||
        snap.dragTargetIndex != prevSnap.dragTargetIndex ||
        snap.settlingTileIndex != prevSnap.settlingTileIndex ||
        std::fabs(snap.dragLiftProgress - prevSnap.dragLiftProgress) > 0.002f ||
        snap.tiles.size() != prevSnap.tiles.size()) {
        uiDirty_ = true;
    } else {
        for (size_t i = 0; i < snap.tiles.size(); ++i) {
            const auto& a = snap.tiles[i];
            const auto& b = prevSnap.tiles[i];
            if (a.itemIndex != b.itemIndex ||
                std::fabs(a.hoverAlpha - b.hoverAlpha) > 0.004f ||
                std::fabs(a.hoverScale - b.hoverScale) > 0.002f ||
                std::fabs(a.liftProgress - b.liftProgress) > 0.002f ||
                std::fabs(a.pressProgress - b.pressProgress) > 0.004f ||
                std::fabs(a.tileRectLocal.left - b.tileRectLocal.left) > 0.15f ||
                std::fabs(a.tileRectLocal.top - b.tileRectLocal.top) > 0.15f) {
                uiDirty_ = true;
                break;
            }
        }
    }

    if (controller_.isAnimating()) anim_activity::markFrame();
    renderFrame(snap);
    if (snap.pillVisible || prevSnap.pillVisible) renderPillContent(snap);
    syncWindowVisibility(snap);
}

void DesktopDrawerOverlay::syncWindowVisibility(const core::DrawerVisualSnapshot& snap) {
    if (drawerHwnd_) {
        const bool wantSheet = snap.sheetVisible;
        if (wantSheet != lastSheetShown_) {
            lastSheetShown_ = wantSheet;
            ShowWindow(drawerHwnd_, wantSheet ? SW_SHOWNOACTIVATE : SW_HIDE);
        }
        syncLiveBackdrop(wantSheet && !controller_.isFullscreenHidden());
    }
    if (pillHwnd_) {
        const bool wantPill = snap.pillVisible;
        if (wantPill != lastPillShown_) {
            lastPillShown_ = wantPill;
            ShowWindow(pillHwnd_, wantPill ? SW_SHOWNOACTIVATE : SW_HIDE);
        }
    }
}

void DesktopDrawerOverlay::syncZOrderBelow(
    HWND topBarHwnd,
    HWND topBarPopupHwnd,
    HWND stripHwnd,
    HWND flightHwnd) {
    auto keepBelow = [](HWND anchorAbove, HWND lowerTarget) {
        if (!anchorAbove || !lowerTarget || !IsWindow(anchorAbove) || !IsWindow(lowerTarget)) return;
        if (!IsWindowVisible(anchorAbove) || !IsWindowVisible(lowerTarget)) return;
        if (!glass_ui::isWindowStrictlyAbove(anchorAbove, lowerTarget)) {
            SetWindowPos(lowerTarget, anchorAbove, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    };
    for (HWND overlayWnd : { drawerHwnd_, pillHwnd_ }) {
        if (!overlayWnd || !IsWindowVisible(overlayWnd)) continue;
        if (flightHwnd && IsWindowVisible(flightHwnd)) keepBelow(flightHwnd, overlayWnd);
        if (stripHwnd && IsWindowVisible(stripHwnd)) keepBelow(stripHwnd, overlayWnd);
        if (topBarPopupHwnd && IsWindowVisible(topBarPopupHwnd)) keepBelow(topBarPopupHwnd, overlayWnd);
        if (topBarHwnd && IsWindowVisible(topBarHwnd)) keepBelow(topBarHwnd, overlayWnd);
    }
}

void DesktopDrawerOverlay::drawDrawerUiContents(
    ID2D1RenderTarget* rt,
    ID2D1DeviceContext* dc,
    std::unordered_map<std::wstring, GlassCachedBitmap>& bmpCache,
    const core::DrawerVisualSnapshot& snap,
    float offsetX,
    float offsetY,
    float opacityMul) {
    if (!rt) return;
    const float d = dpiScale_;
    const float op = std::clamp(opacityMul, 0.0f, 1.0f);
    const auto& cfg = controller_.config();
    const auto& texts = glass_.texts();

    auto offR = [offsetX, offsetY](const RectF& r) noexcept -> RectF {
        return RectF{ r.left + offsetX, r.top + offsetY, r.right + offsetX, r.bottom + offsetY };
    };

    ComPtr<ID2D1SolidColorBrush> textPri, textSec, chipBg, chipRim, hoverFill, hoverRim, grabberB, scrollB, iconShadow;
    if (darkWallpaper_) {
        rt->CreateSolidColorBrush(glass_ui::rgbaF(252, 253, 255, 0.98f * op), &textPri);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(232, 236, 245, 0.78f * op), &textSec);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.14f * op), &chipBg);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.30f * op), &chipRim);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.24f * op), &hoverFill);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.56f * op), &hoverRim);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.44f * op), &grabberB);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.38f * op), &scrollB);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(0, 0, 0, 0.52f * op), &iconShadow);
    } else {
        rt->CreateSolidColorBrush(glass_ui::rgbaF(20, 22, 26, 0.96f * op), &textPri);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(46, 50, 58, 0.72f * op), &textSec);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.42f * op), &chipBg);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.78f * op), &chipRim);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.62f * op), &hoverFill);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(10, 132, 255, 0.46f * op), &hoverRim);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(60, 64, 72, 0.32f * op), &grabberB);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(60, 64, 72, 0.32f * op), &scrollB);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.40f * op), &iconShadow);
    }
    if (!textPri || !textSec) return;

    const float grabW = 40.0f * d;
    const float grabH = 4.2f * d;
    const float grabX = offsetX + (snap.cardRectScreen.width() - grabW) * 0.5f;
    const float grabY = offsetY + 8.0f * d;
    if (grabberB) {
        rt->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(grabX, grabY, grabX + grabW, grabY + grabH), grabH * 0.5f, grabH * 0.5f), grabberB.Get());
    }

    const std::wstring headerTitle = L"桌面文件";
    const RectF titleRc = offR(snap.buttons.titleRect);
    if (texts.title) {
        if (darkWallpaper_ && iconShadow) {
            const D2D1_RECT_F sRc = D2D1::RectF(titleRc.left, titleRc.top + 1.0f * d,
                titleRc.right, titleRc.bottom + 1.0f * d);
            rt->DrawText(headerTitle.c_str(), static_cast<UINT32>(headerTitle.size()),
                texts.title.Get(), sRc, iconShadow.Get());
        }
        rt->DrawText(headerTitle.c_str(), static_cast<UINT32>(headerTitle.size()),
            texts.title.Get(), glass_ui::toD2Rect(titleRc), textPri.Get());
    }

    const std::wstring countTxt = snap.dragActive
        ? L"松手换位"
        : (std::to_wstring(uiBridge_.records().size()) + L" 项");
    const RectF badgeRc = offR(snap.buttons.badgeRect);
    if (auto bPath = glass_ui::buildSquirclePath(glass_.d2dFactory(), badgeRc, 11.0f * d, 1.55f, 3.8f)) {
        if (ID2D1Brush* fillBr = snap.dragActive ? hoverFill.Get() : chipBg.Get()) rt->FillGeometry(bPath.Get(), fillBr);
        if (ID2D1Brush* rimBr = snap.dragActive ? hoverRim.Get() : chipRim.Get()) rt->DrawGeometry(bPath.Get(), rimBr, 0.80f * d);
    }
    if (texts.badge) {
        rt->DrawText(countTxt.c_str(), static_cast<UINT32>(countTxt.size()),
            texts.badge.Get(), glass_ui::toD2Rect(badgeRc), snap.dragActive ? textPri.Get() : textSec.Get());
    }

    auto drawCircleBtn = [&](const RectF& rawBr, core::DrawerButtonHit id) {
        const RectF br = offR(rawBr);
        const bool hov = (snap.hoveredButton == id);
        const float cx = (br.left + br.right) * 0.5f;
        const float cy = (br.top + br.bottom) * 0.5f;
        const float r = std::min(br.width(), br.height()) * 0.5f;
        const D2D1_ELLIPSE el = D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r);
        if (ID2D1Brush* fillBr = hov ? hoverFill.Get() : chipBg.Get()) rt->FillEllipse(el, fillBr);
        if (ID2D1Brush* rimBr = hov ? hoverRim.Get() : chipRim.Get()) rt->DrawEllipse(el, rimBr, 0.90f * d);
        ID2D1Brush* fg = hov ? textPri.Get() : textSec.Get();
        if (id == core::DrawerButtonHit::OpenFolder) {
            glass_ui::drawVectorFolderIcon(rt, glass_.roundStroke(), br, d, fg);
        } else if (id == core::DrawerButtonHit::Refresh) {
            glass_ui::drawVectorRefreshIcon(rt, glass_.roundStroke(), br, d, fg);
        } else if (id == core::DrawerButtonHit::Collapse) {
            glass_ui::drawVectorCloseIcon(rt, glass_.roundStroke(), br, d, fg);
        }
    };
    drawCircleBtn(snap.buttons.openFolderBtn, core::DrawerButtonHit::OpenFolder);
    drawCircleBtn(snap.buttons.refreshBtn,    core::DrawerButtonHit::Refresh);
    drawCircleBtn(snap.buttons.collapseBtn,   core::DrawerButtonHit::Collapse);

    const RectF vp = offR(snap.gridViewportLocal);
    rt->PushAxisAlignedClip(glass_ui::toD2Rect(vp), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    const auto& recs = uiBridge_.records();
    auto drawSingleTile = [&](const core::DrawerTileVisual& tv) {
        if (tv.itemIndex < 0 || static_cast<size_t>(tv.itemIndex) >= recs.size()) return;
        const auto& rec = recs[static_cast<size_t>(tv.itemIndex)];
        const RectF tr = offR(tv.tileRectLocal);
        const float lift = std::clamp(tv.liftProgress, 0.0f, 1.0f);

        if (lift > 0.01f) {
            // Soft floating drop shadow directly beneath the lifted icon tile.
            const RectF shRc{
                tr.left - 2.0f * d * lift,
                tr.top + 5.5f * d * lift,
                tr.right + 2.0f * d * lift,
                tr.bottom + 8.5f * d * lift,
            };
            if (auto shSq = glass_ui::buildSquirclePath(glass_.d2dFactory(), shRc, 19.0f * d, 1.60f, 3.8f)) {
                ComPtr<ID2D1SolidColorBrush> shBrush;
                rt->CreateSolidColorBrush(
                    darkWallpaper_ ? glass_ui::rgbaF(0, 0, 0, 0.30f * lift * op)
                                   : glass_ui::rgbaF(16, 24, 40, 0.18f * lift * op),
                    &shBrush);
                if (shBrush) rt->FillGeometry(shSq.Get(), shBrush.Get());
            }
        }

        const float pillAlpha = std::max(tv.hoverAlpha, lift);
        if (pillAlpha > 0.01f) {
            if (auto tileSq = glass_ui::buildSquirclePath(glass_.d2dFactory(), tr, 18.0f * d, 1.60f, 3.8f)) {
                ComPtr<ID2D1SolidColorBrush> hFill, hRim;
                const float fillMul = (lift > 0.01f) ? (darkWallpaper_ ? 0.30f : 0.76f) : (darkWallpaper_ ? 0.22f : 0.54f);
                const float rimMul = (lift > 0.01f) ? (darkWallpaper_ ? 0.64f : 0.68f) : (darkWallpaper_ ? 0.48f : 0.44f);
                rt->CreateSolidColorBrush(
                    darkWallpaper_ ? glass_ui::rgbaF(255, 255, 255, fillMul * pillAlpha * op)
                                   : glass_ui::rgbaF(255, 255, 255, fillMul * pillAlpha * op),
                    &hFill);
                rt->CreateSolidColorBrush(
                    darkWallpaper_ ? glass_ui::rgbaF(255, 255, 255, rimMul * pillAlpha * op)
                                   : glass_ui::rgbaF(10, 132, 255, rimMul * pillAlpha * op),
                    &hRim);
                if (hFill) rt->FillGeometry(tileSq.Get(), hFill.Get());
                if (hRim) rt->DrawGeometry(tileSq.Get(), hRim.Get(), (lift > 0.01f ? 1.25f : 1.0f) * d);
            }
        }

        const float baseIconSz = 52.0f * d;
        const float effIconSz = baseIconSz * tv.hoverScale;
        const float cx = (tr.left + tr.right) * 0.5f;
        const float cy = tr.top + 8.0f * d + baseIconSz * 0.5f;
        const D2D1_RECT_F iconDst = D2D1::RectF(
            cx - effIconSz * 0.5f, cy - effIconSz * 0.5f,
            cx + effIconSz * 0.5f, cy + effIconSz * 0.5f);

        if (ID2D1Bitmap* bmp = glass_.resolveBitmap(rt, bmpCache, rec)) {
            if (dc) {
                dc->DrawBitmap(bmp, iconDst, op, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            } else {
                rt->DrawBitmap(bmp, iconDst, op, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            }
        } else if (chipBg) {
            const RectF ph{ iconDst.left + 4.0f * d, iconDst.top + 4.0f * d,
                iconDst.right - 4.0f * d, iconDst.bottom - 4.0f * d };
            if (auto pSq = glass_ui::buildSquirclePath(glass_.d2dFactory(), ph, 13.0f * d, 1.60f, 3.8f)) {
                rt->FillGeometry(pSq.Get(), chipBg.Get());
            }
        }

        if (texts.itemLabel && !rec.item.displayName.empty()) {
            const float txtTop = tr.top + 8.0f * d + baseIconSz + 4.0f * d;
            const D2D1_RECT_F txtRc = D2D1::RectF(tr.left + 4.0f * d, txtTop, tr.right - 4.0f * d, tr.bottom - 2.0f * d);
            if (darkWallpaper_ && iconShadow) {
                const D2D1_RECT_F sRc = D2D1::RectF(txtRc.left, txtRc.top + 1.0f * d, txtRc.right, txtRc.bottom + 1.0f * d);
                rt->DrawText(rec.item.displayName.c_str(), static_cast<UINT32>(rec.item.displayName.size()),
                    texts.itemLabel.Get(), sRc, iconShadow.Get());
            }
            rt->DrawText(rec.item.displayName.c_str(), static_cast<UINT32>(rec.item.displayName.size()),
                texts.itemLabel.Get(), txtRc, textPri.Get());
        }
    };

    const core::DrawerTileVisual* floatingTile = nullptr;
    if (recs.empty()) {
        if (texts.emptyHint) {
            const std::wstring msg = L"桌面干净整洁，暂无文件";
            rt->DrawText(msg.c_str(), static_cast<UINT32>(msg.size()), texts.emptyHint.Get(),
                glass_ui::toD2Rect(vp), textSec.Get());
        }
    } else {
        if (snap.dragActive && snap.dragPlaceholderRectLocal.width() > 4.0f && snap.dragPlaceholderRectLocal.height() > 4.0f) {
            const float inset = 4.0f * d;
            const RectF pr = offR(RectF{
                snap.dragPlaceholderRectLocal.left + inset,
                snap.dragPlaceholderRectLocal.top + inset,
                snap.dragPlaceholderRectLocal.right - inset,
                snap.dragPlaceholderRectLocal.bottom - inset,
            });
            if (auto phSq = glass_ui::buildSquirclePath(glass_.d2dFactory(), pr, 16.0f * d, 1.60f, 3.8f)) {
                ComPtr<ID2D1SolidColorBrush> phFill, phRim;
                rt->CreateSolidColorBrush(
                    darkWallpaper_ ? glass_ui::rgbaF(255, 255, 255, 0.10f * op)
                                   : glass_ui::rgbaF(24, 30, 42, 0.06f * op),
                    &phFill);
                rt->CreateSolidColorBrush(
                    darkWallpaper_ ? glass_ui::rgbaF(255, 255, 255, 0.34f * op)
                                   : glass_ui::rgbaF(10, 132, 255, 0.38f * op),
                    &phRim);
                if (phFill) rt->FillGeometry(phSq.Get(), phFill.Get());
                if (phRim) rt->DrawGeometry(phSq.Get(), phRim.Get(), 1.15f * d);
            }
        }

        for (const auto& tv : snap.tiles) {
            if (tv.isDragged || tv.isSettling) {
                floatingTile = &tv;
                continue;
            }
            drawSingleTile(tv);
        }
    }
    rt->PopAxisAlignedClip();

    if (floatingTile) {
        const RectF floatClip{
            offsetX + 4.0f * d,
            offsetY + std::max(4.0f * d, snap.gridViewportLocal.top - 12.0f * d),
            offsetX + snap.cardRectScreen.width() - 4.0f * d,
            offsetY + snap.cardRectScreen.height() - 4.0f * d,
        };
        rt->PushAxisAlignedClip(glass_ui::toD2Rect(floatClip), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        drawSingleTile(*floatingTile);
        rt->PopAxisAlignedClip();
    }

    if (snap.maxScrollPx > 1.0f && scrollB) {
        const float trackH = vp.height() - 8.0f * d;
        const float totalH = vp.height() + snap.maxScrollPx;
        const float thumbH = std::max(24.0f * d, trackH * (vp.height() / std::max(1.0f, totalH)));
        const float ratio = std::clamp(snap.scrollOffsetPx / snap.maxScrollPx, 0.0f, 1.0f);
        const float thumbY = vp.top + 4.0f * d + (trackH - thumbH) * ratio;
        const float thumbW = 4.0f * d;
        const float thumbX = offsetX + snap.cardRectScreen.width() - (cfg.horizontalPadDip * 0.45f) * d;
        rt->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(thumbX, thumbY, thumbX + thumbW, thumbY + thumbH), thumbW * 0.5f, thumbW * 0.5f), scrollB.Get());
    }
}

void DesktopDrawerOverlay::renderUiTexture() {
    const float d = dpiScale_;
    if (!glass_.ensureTexts(d)) return;
    auto* rt = glass_.beginUiDraw();
    if (!rt) return;

    const auto snap = controller_.buildSnapshot();
    drawDrawerUiContents(rt, rt, glass_.gpuBmpCache(), snap, 0.0f, 0.0f, 1.0f);

    glass_.endUiDraw();
    uiDirty_ = false;
}

void DesktopDrawerOverlay::renderFrame(const core::DrawerVisualSnapshot& snap, PreviewPixels* outTestPixels) {
    if (!glass_.initialized()) return;
    if (!snap.sheetVisible && !outTestPixels) return;

    const float cardW = snap.cardRectScreen.width();
    const float cardH = snap.cardRectScreen.height();
    const auto& cfg = controller_.config();

    if (glass_.isGpuActive()) {
        LARGE_INTEGER pf{}, p0{}, p1{}, p2{};
        if (perfProbe_) { QueryPerformanceFrequency(&pf); QueryPerformanceCounter(&p0); }
        if (uiDirty_) {
            renderUiTexture();
            if (perfProbe_) ++perfProbe_->uiRedraws;
        }
        if (perfProbe_) QueryPerformanceCounter(&p1);

        LiquidGlassFrameParams params{};
        params.anchorX = cardCenterXInWin_;
        params.anchorY = outTestPixels ? cardBottomYInWin_ : (cardBottomYInWin_ + snap.translateY);
        params.centerFromAnchorX = 0.0f;
        params.centerFromAnchorY = -cardH * 0.5f;
        params.cardWidth = cardW;
        params.cardHeight = cardH;
        params.scaleX = outTestPixels ? 1.0f : snap.scaleX;
        params.scaleY = outTestPixels ? 1.0f : snap.scaleY;
        params.cornerRadiusPx = snap.cornerRadiusPx;
        params.smoothRatio = cfg.cornerSmoothRatio;
        params.squircleExp = cfg.cornerExponent;
        params.opacity = outTestPixels ? 1.0f : snap.opacity;
        params.archPx = outTestPixels ? 0.0f : snap.archPx;
        params.fluidEnergy = outTestPixels ? 0.0f : snap.fluidEnergy;
        params.phaseTimeSec = snap.phaseTimeSec;
        params.meniscusAxis = GlassMeniscusAxis::TopDome;
        params.darkTheme = darkWallpaper_;
        params.cursorLocalX = snap.cursorLocalX;
        params.cursorLocalY = snap.cursorLocalY;
        params.cursorGlintAlpha = snap.cursorGlintAlpha;
        params.dpiScale = dpiScale_;
        glass_.render(params, outTestPixels);
        if (perfProbe_) {
            QueryPerformanceCounter(&p2);
            const double f = static_cast<double>(pf.QuadPart) / 1000.0;
            perfProbe_->uiMsTotal += static_cast<double>(p1.QuadPart - p0.QuadPart) / f;
            perfProbe_->glassMsTotal += static_cast<double>(p2.QuadPart - p1.QuadPart) / f;
        }
        return;
    }

    const int dibW = std::max(1, winW_);
    const int dibH = std::max(1, winH_);
    if (!glass_.ensureDibSurface(fallbackSheet_, dibW, dibH) || !glass_.ensureTexts(dpiScale_)) return;

    auto* rt = fallbackSheet_.rt.Get();
    const RectF cardLocal{
        cardCenterXInWin_ - cardW * 0.5f,
        cardBottomYInWin_ - cardH + (outTestPixels ? 0.0f : snap.translateY),
        cardCenterXInWin_ + cardW * 0.5f,
        cardBottomYInWin_ + (outTestPixels ? 0.0f : snap.translateY),
    };
    auto sqPath = glass_ui::buildSquirclePath(glass_.d2dFactory(), cardLocal,
        snap.cornerRadiusPx, cfg.cornerSmoothRatio, cfg.cornerExponent);
    if (!sqPath) return;

    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    ComPtr<ID2D1SolidColorBrush> fillB, rimB;
    const float op = outTestPixels ? 1.0f : snap.opacity;
    rt->CreateSolidColorBrush(
        darkWallpaper_ ? glass_ui::rgbaF(26, 28, 36, 0.88f * op) : glass_ui::rgbaF(246, 248, 252, 0.92f * op), &fillB);
    rt->CreateSolidColorBrush(
        darkWallpaper_ ? glass_ui::rgbaF(255, 255, 255, 0.56f * op) : glass_ui::rgbaF(255, 255, 255, 0.86f * op), &rimB);
    if (fillB) rt->FillGeometry(sqPath.Get(), fillB.Get());
    if (rimB) rt->DrawGeometry(sqPath.Get(), rimB.Get(), 1.4f * dpiScale_);
    drawDrawerUiContents(rt, nullptr, fallbackSheet_.bmpCache, snap, cardLocal.left, cardLocal.top, op);
    rt->EndDraw();
    fallbackSheet_.copyToDibBits();

    if (outTestPixels) {
        outTestPixels->width = static_cast<uint32_t>(dibW);
        outTestPixels->height = static_cast<uint32_t>(dibH);
        const size_t bytes = static_cast<size_t>(dibW) * static_cast<size_t>(dibH) * 4u;
        outTestPixels->bgra.resize(bytes);
        if (fallbackSheet_.bits) std::memcpy(outTestPixels->bgra.data(), fallbackSheet_.bits, bytes);
        return;
    }
    if (drawerHwnd_) {
        POINT srcPt{ 0, 0 };
        SIZE sz{ dibW, dibH };
        BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        UpdateLayeredWindow(drawerHwnd_, nullptr, nullptr, &sz, fallbackSheet_.memDc, &srcPt, 0, &bf, ULW_ALPHA);
    }
}

bool DesktopDrawerOverlay::renderSheetToPixelsForTest(PreviewPixels& outPixels) {
    const auto snap = controller_.buildSnapshot();
    renderFrame(snap, &outPixels);
    return !outPixels.bgra.empty();
}

bool DesktopDrawerOverlay::benchmarkScrollForTest(int frames, PerfStats& out) {
    out = PerfStats{};
    if (!glass_.isGpuActive() || frames <= 0) return false;
    double t = currentClockMs();
    controller_.revealFromBottom(t);
    for (int i = 0; i < 90; ++i) { t += 1000.0 / 60.0; controller_.tick(t); }
    ensureWindowLayoutAndBackdrop(true);
    uiDirty_ = true;
    renderFrame(controller_.buildSnapshot());

    LARGE_INTEGER pf{};
    QueryPerformanceFrequency(&pf);
    const double f = static_cast<double>(pf.QuadPart) / 1000.0;
    perfProbe_ = &out;
    float dir = -3.0f;
    for (int i = 0; i < frames; ++i) {
        t += 1000.0 / 60.0;
        if (i % 24 == 0) {
            controller_.onWheel(dir, t);
            dir = -dir;
        }
        LARGE_INTEGER a{}, b{};
        QueryPerformanceCounter(&a);
        onAnimTick(t);
        QueryPerformanceCounter(&b);
        const double ms = static_cast<double>(b.QuadPart - a.QuadPart) / f;
        out.tickMsTotal += ms;
        out.tickMsMax = std::max(out.tickMsMax, ms);
        if (ms > 16.0) ++out.ticksOver16ms;
        ++out.frames;
    }
    perfProbe_ = nullptr;
    pacer_.setAnimating(false);
    return out.frames > 0;
}

void DesktopDrawerOverlay::renderPillContent(const core::DrawerVisualSnapshot& snap) {
    if (!pillHwnd_ || !glass_.initialized() || !snap.pillVisible) return;

    const float d = dpiScale_;
    const int pw = std::max(1, static_cast<int>(std::lround(snap.pillRectScreen.width())));
    const int ph = std::max(1, static_cast<int>(std::lround(snap.pillRectScreen.height())));
    const int alphaByte = std::clamp(static_cast<int>(std::lround(snap.pillOpacity * 255.0f)), 0, 255);
    const size_t itemCount = uiBridge_.records().size();
    if (lastPillAlpha_ == alphaByte && lastPillCount_ == itemCount &&
        lastPillDark_ == darkWallpaper_ && lastPillPaintW_ == pw && lastPillPaintH_ == ph) {
        return;
    }
    if (!glass_.ensureDibSurface(fallbackPill_, pw, ph) || !glass_.ensureTexts(d)) return;

    auto* rt = fallbackPill_.rt.Get();
    const RectF pillRc{ 1.0f * d, 1.0f * d, static_cast<float>(pw) - 1.0f * d, static_cast<float>(ph) - 1.0f * d };
    auto sqPill = glass_ui::buildSquirclePath(glass_.d2dFactory(), pillRc, 15.0f * d, 1.60f, 3.8f);
    if (!sqPill) return;

    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    ComPtr<ID2D1SolidColorBrush> bg, rim, fg;
    if (darkWallpaper_) {
        rt->CreateSolidColorBrush(glass_ui::rgbaF(24, 28, 38, 0.56f * snap.pillOpacity), &bg);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.52f * snap.pillOpacity), &rim);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(250, 252, 255, 0.98f * snap.pillOpacity), &fg);
    } else {
        rt->CreateSolidColorBrush(glass_ui::rgbaF(248, 250, 255, 0.62f * snap.pillOpacity), &bg);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.88f * snap.pillOpacity), &rim);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(22, 24, 28, 0.96f * snap.pillOpacity), &fg);
    }
    if (bg) rt->FillGeometry(sqPill.Get(), bg.Get());
    if (rim) rt->DrawGeometry(sqPill.Get(), rim.Get(), 1.15f * d);

    const std::wstring txt = L"▲  桌面文件 · " + std::to_wstring(itemCount);
    if (glass_.texts().pillText && fg) {
        rt->DrawText(txt.c_str(), static_cast<UINT32>(txt.size()), glass_.texts().pillText.Get(),
            glass_ui::toD2Rect(pillRc), fg.Get());
    }
    rt->EndDraw();
    fallbackPill_.copyToDibBits();

    POINT srcPt{ 0, 0 };
    SIZE sz{ pw, ph };
    BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UpdateLayeredWindow(pillHwnd_, nullptr, nullptr, &sz, fallbackPill_.memDc, &srcPt, 0, &bf, ULW_ALPHA);
    lastPillAlpha_ = alphaByte;
    lastPillCount_ = itemCount;
    lastPillDark_ = darkWallpaper_;
    lastPillPaintW_ = pw;
    lastPillPaintH_ = ph;
}

void DesktopDrawerOverlay::showItemContextMenu(int itemIndex, int screenX, int screenY) {
    const auto& recs = uiBridge_.records();
    if (itemIndex < 0 || static_cast<size_t>(itemIndex) >= recs.size() || !drawerHwnd_) return;
    const auto item = recs[static_cast<size_t>(itemIndex)].item;

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    constexpr UINT kCmdOpen = 4101;
    constexpr UINT kCmdReveal = 4102;
    constexpr UINT kCmdRefresh = 4103;
    constexpr UINT kCmdHide = 4104;
    constexpr UINT kCmdResetOrder = 4105;
    constexpr UINT kCmdEmptyRecycleBin = 4106;
    AppendMenuW(menu, MF_STRING, kCmdOpen, L"打开");
    if (!item.isRecycleBin) {
        AppendMenuW(menu, MF_STRING, kCmdReveal, L"在资源管理器中显示");
    } else {
        // Same as Explorer: greyed out while the bin is empty (all drives).
        SHQUERYRBINFO rb{};
        rb.cbSize = sizeof(rb);
        const bool hasItems = FAILED(SHQueryRecycleBinW(nullptr, &rb)) || rb.i64NumItems > 0;
        AppendMenuW(menu, MF_STRING | (hasItems ? 0u : MF_GRAYED), kCmdEmptyRecycleBin, L"清空回收站");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    if (!customItemOrder_.empty()) {
        AppendMenuW(menu, MF_STRING, kCmdResetOrder, L"恢复默认排序");
    }
    AppendMenuW(menu, MF_STRING, kCmdRefresh, L"刷新桌面文件");
    AppendMenuW(menu, MF_STRING, kCmdHide, L"收起桌面文件栏");

    menuOpen_ = true;
    SetForegroundWindow(drawerHwnd_);
    const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(
        menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_TOPALIGN, screenX, screenY, drawerHwnd_, nullptr));
    menuOpen_ = false;
    PostMessageW(drawerHwnd_, WM_NULL, 0, 0);
    DestroyMenu(menu);

    if (cmd == kCmdOpen) {
        DesktopItemsBridge::openItem(item);
        if (callbacks_.onItemOpened) callbacks_.onItemOpened(item);
    } else if (cmd == kCmdReveal) {
        DesktopItemsBridge::revealInExplorer(item);
        if (callbacks_.onItemOpened) callbacks_.onItemOpened(item);
    } else if (cmd == kCmdEmptyRecycleBin) {
        // Windows shows its own "permanently delete?" confirmation; nothing is removed unless the user confirms there.
        const HRESULT hr = SHEmptyRecycleBinW(drawerHwnd_, nullptr, 0);
        SD_LOG_INFO("drawer", "Empty recycle bin hr=0x%08lX", static_cast<unsigned long>(hr));
        requestItemsRefresh(); // Full/empty bin icon.
    } else if (cmd == kCmdResetOrder) {
        resetCustomItemOrder();
    } else if (cmd == kCmdRefresh) {
        requestItemsRefresh();
    } else if (cmd == kCmdHide) {
        dismissManually();
        if (callbacks_.onCollapsedByUser) callbacks_.onCollapsedByUser();
    }
}

void DesktopDrawerOverlay::cancelTilePressAndDrag(bool restorePending) {
    if (drawerHwnd_) KillTimer(drawerHwnd_, kTimerTileLongPress);
    const bool wasDragging = tilePress_.dragStarted || controller_.isTileDragging();
    tilePress_ = PendingTilePress{};
    drawerPressed_ = false;
    controller_.setPressedTile(-1, currentClockMs());
    if (drawerHwnd_ && GetCapture() == drawerHwnd_) {
        ReleaseCapture();
    }
    if (wasDragging) {
        finishTileDrag(true);
    } else if (restorePending && pendingDeferredDuringDrag_) {
        applyPendingItems();
    }
}

void DesktopDrawerOverlay::finishTileDrag(bool cancelled) {
    const auto res = controller_.endTileDrag(currentClockMs(), cancelled);
    if (res.committed) {
        uiBridge_.moveRecord(res.fromIndex, res.toIndex);
        customItemOrder_.clear();
        customItemOrder_.reserve(uiBridge_.records().size());
        for (const auto& r : uiBridge_.records()) {
            if (!r.item.id.empty()) customItemOrder_.push_back(r.item.id);
        }
        if (callbacks_.onOrderChanged) {
            callbacks_.onOrderChanged(customItemOrder_);
        }
    }
    uiDirty_ = true;
    pacer_.setAnimating(controller_.isAnimating());
    const auto snap = controller_.buildSnapshot();
    renderFrame(snap);
    renderPillContent(snap);
    syncWindowVisibility(snap);
    if (pendingDeferredDuringDrag_) {
        applyPendingItems();
    }
}

LRESULT CALLBACK DesktopDrawerOverlay::drawerWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    auto* self = reinterpret_cast<DesktopDrawerOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) return self->handleDrawerMessage(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK DesktopDrawerOverlay::pillWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    auto* self = reinterpret_cast<DesktopDrawerOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) return self->handlePillMessage(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT DesktopDrawerOverlay::handleDrawerMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto screenToCardLocal = [&](int sx, int sy) -> std::pair<float, float> {
        const auto snap = controller_.buildSnapshot();
        const float lx = static_cast<float>(sx) - snap.cardRectScreen.left;
        const float ly = static_cast<float>(sy) - (snap.cardRectScreen.top + snap.translateY);
        return { lx, ly };
    };

    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST: {
        const auto snap = controller_.buildSnapshot();
        const float fx = static_cast<float>(GET_X_LPARAM(lp));
        const float fy = static_cast<float>(GET_Y_LPARAM(lp));
        const float top = snap.cardRectScreen.top + snap.translateY;
        const float bot = snap.cardRectScreen.bottom + snap.translateY;
        if (!snap.sheetVisible || snap.opacity <= 0.02f ||
            fx < snap.cardRectScreen.left || fx >= snap.cardRectScreen.right ||
            fy < top || fy >= bot) {
            return HTTRANSPARENT;
        }
        return HTCLIENT;
    }
    case kMsgItemsReady:
        applyPendingItems();
        return 0;
    case kMsgAnimTick:
        pacer_.acknowledgeAnimTick();
        onAnimTick(currentClockMs());
        return 0;
    case kMsgDelayTick:
        pacer_.acknowledgeDelayTick();
        return 0;
    case kMsgBackdropFrame: {
        const auto snap = controller_.buildSnapshot();
        if (snap.sheetVisible && IsWindowVisible(hwnd) && glass_.consumeLiveBackdropFrame()) {
            renderFrame(snap);
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (menuOpen_) return 0;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ClientToScreen(hwnd, &pt);
        const auto [lx, ly] = screenToCardLocal(pt.x, pt.y);
        const double nowMs = currentClockMs();
        if (tilePress_.active) {
            if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) {
                cancelTilePressAndDrag(true);
                return 0;
            }
            if (!tilePress_.dragStarted) {
                const float dist = std::hypot(lx - tilePress_.downLocalX, ly - tilePress_.downLocalY);
                if (dist >= 12.0f * dpiScale_) {
                    KillTimer(hwnd, kTimerTileLongPress);
                    tilePress_.dragStarted = controller_.beginTileDrag(tilePress_.itemIndex, lx, ly, nowMs);
                    if (tilePress_.dragStarted) {
                        uiDirty_ = true;
                        pacer_.setAnimating(true);
                        renderFrame(controller_.buildSnapshot());
                    }
                }
            } else {
                controller_.updateTileDragLocal(lx, ly, nowMs);
                uiDirty_ = true;
                pacer_.setAnimating(controller_.isAnimating() || glass_.isGpuActive());
                renderFrame(controller_.buildSnapshot());
            }
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            return 0;
        }
        const auto prevSnap = controller_.buildSnapshot();
        controller_.onCursorMoveLocal(lx, ly, nowMs);
        const auto snap = controller_.buildSnapshot();
        if (snap.hoveredButton != prevSnap.hoveredButton || snap.hoveredTileIndex != prevSnap.hoveredTileIndex) {
            uiDirty_ = true;
            glintDirty_ = false;
            pacer_.setAnimating(controller_.isAnimating());
            renderFrame(snap);
        } else if (glass_.isGpuActive()) {
            glintDirty_ = true;
            pacer_.setAnimating(true);
        } else {
            pacer_.setAnimating(controller_.isAnimating());
        }
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (tilePress_.active) return 0;
        glintDirty_ = false;
        controller_.clearHover(currentClockMs());
        pacer_.setAnimating(controller_.isAnimating());
        uiDirty_ = true;
        renderFrame(controller_.buildSnapshot());
        return 0;
    case WM_LBUTTONDOWN: {
        if (menuOpen_) return 0;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ClientToScreen(hwnd, &pt);
        const auto [lx, ly] = screenToCardLocal(pt.x, pt.y);
        const double nowMs = currentClockMs();
        const int hitTile = controller_.hitTestTileAtLocal(lx, ly);
        if (hitTile >= 0) {
            KillTimer(hwnd, kTimerTileLongPress);
            tilePress_.active = true;
            tilePress_.dragStarted = false;
            tilePress_.itemIndex = hitTile;
            tilePress_.downLocalX = lx;
            tilePress_.downLocalY = ly;
            drawerPressed_ = false;
            controller_.setPressedTile(hitTile, nowMs);
            uiDirty_ = true;
            pacer_.setAnimating(controller_.isAnimating());
            renderFrame(controller_.buildSnapshot());
            SetCapture(hwnd);
            SetTimer(hwnd, kTimerTileLongPress, kTileLongPressMs, nullptr);
            return 0;
        }
        drawerPressed_ = true;
        SetCapture(hwnd);
        return 0;
    }
    case WM_TIMER:
        if (wp == kTimerTileLongPress) {
            KillTimer(hwnd, kTimerTileLongPress);
            const int primaryBtnVk = (GetSystemMetrics(SM_SWAPBUTTON) != 0) ? VK_RBUTTON : VK_LBUTTON;
            if (tilePress_.active && !tilePress_.dragStarted && (GetAsyncKeyState(primaryBtnVk) & 0x8000) != 0) {
                POINT pt{};
                float lx = tilePress_.downLocalX;
                float ly = tilePress_.downLocalY;
                if (GetCursorPos(&pt)) {
                    const auto loc = screenToCardLocal(pt.x, pt.y);
                    lx = loc.first;
                    ly = loc.second;
                }
                tilePress_.dragStarted = controller_.beginTileDrag(tilePress_.itemIndex, lx, ly, currentClockMs());
                if (tilePress_.dragStarted) {
                    uiDirty_ = true;
                    pacer_.setAnimating(true);
                    renderFrame(controller_.buildSnapshot());
                }
            }
            return 0;
        }
        break;
    case WM_CAPTURECHANGED:
        if (tilePress_.active || controller_.isTileDragging()) {
            cancelTilePressAndDrag(true);
            return 0;
        }
        drawerPressed_ = false;
        return 0;
    case WM_LBUTTONUP: {
        if (tilePress_.active) {
            KillTimer(hwnd, kTimerTileLongPress);
            const bool wasDrag = tilePress_.dragStarted;
            tilePress_ = PendingTilePress{};
            if (GetCapture() == hwnd) ReleaseCapture();
            if (menuOpen_) {
                if (wasDrag) finishTileDrag(true);
                else controller_.setPressedTile(-1, currentClockMs());
                return 0;
            }
            if (wasDrag) {
                finishTileDrag(false);
                return 0;
            }
            controller_.setPressedTile(-1, currentClockMs());
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ClientToScreen(hwnd, &pt);
            const auto [lx, ly] = screenToCardLocal(pt.x, pt.y);
            const auto res = controller_.onMouseClickLocal(lx, ly, currentClockMs());
            pacer_.setAnimating(controller_.isAnimating());
            uiDirty_ = true;
            const auto snap = controller_.buildSnapshot();
            renderFrame(snap);
            renderPillContent(snap);
            syncWindowVisibility(snap);
            if (res.action == core::DrawerActionId::OpenItem &&
                res.itemIndex >= 0 && static_cast<size_t>(res.itemIndex) < uiBridge_.records().size()) {
                const auto item = uiBridge_.records()[static_cast<size_t>(res.itemIndex)].item;
                DesktopItemsBridge::openItem(item);
                if (callbacks_.onItemOpened) callbacks_.onItemOpened(item);
            }
            return 0;
        }
        const bool wasPressed = drawerPressed_;
        drawerPressed_ = false;
        if (GetCapture() == hwnd) ReleaseCapture();
        if (menuOpen_ || !wasPressed) return 0;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ClientToScreen(hwnd, &pt);
        const auto [lx, ly] = screenToCardLocal(pt.x, pt.y);
        const auto res = controller_.onMouseClickLocal(lx, ly, currentClockMs());
        pacer_.setAnimating(controller_.isAnimating());
        uiDirty_ = true;
        const auto snap = controller_.buildSnapshot();
        renderFrame(snap);
        renderPillContent(snap);
        syncWindowVisibility(snap);

        if (res.action == core::DrawerActionId::OpenItem &&
            res.itemIndex >= 0 && static_cast<size_t>(res.itemIndex) < uiBridge_.records().size()) {
            const auto item = uiBridge_.records()[static_cast<size_t>(res.itemIndex)].item;
            DesktopItemsBridge::openItem(item);
            if (callbacks_.onItemOpened) callbacks_.onItemOpened(item);
        } else if (res.action == core::DrawerActionId::OpenDesktopFolder) {
            DesktopItemsBridge::openDesktopFolder();
        } else if (res.action == core::DrawerActionId::RefreshItems) {
            requestItemsRefresh();
        } else if (res.action == core::DrawerActionId::CollapseDrawer) {
            if (callbacks_.onCollapsedByUser) callbacks_.onCollapsedByUser();
        }
        return 0;
    }
    case WM_RBUTTONDOWN:
        if (tilePress_.active || controller_.isTileDragging()) {
            cancelTilePressAndDrag(true);
            return 0;
        }
        break;
    case WM_RBUTTONUP: {
        if (menuOpen_ || tilePress_.active || controller_.isTileDragging()) return 0;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ClientToScreen(hwnd, &pt);
        const auto [lx, ly] = screenToCardLocal(pt.x, pt.y);
        controller_.onCursorMoveLocal(lx, ly, currentClockMs());
        const int idx = controller_.buildSnapshot().hoveredTileIndex;
        if (idx >= 0) {
            showItemContextMenu(idx, pt.x, pt.y);
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        const float notches = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / static_cast<float>(WHEEL_DELTA);
        const double nowMs = currentClockMs();
        if (controller_.onWheel(notches, nowMs)) {
            if (controller_.isTileDragging()) {
                POINT pt{};
                if (GetCursorPos(&pt)) {
                    const auto [lx, ly] = screenToCardLocal(pt.x, pt.y);
                    controller_.updateTileDragLocal(lx, ly, nowMs);
                }
            }
            pacer_.setAnimating(controller_.isAnimating());
            uiDirty_ = true;
            renderFrame(controller_.buildSnapshot());
        }
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) {
            if (tilePress_.active || controller_.isTileDragging()) {
                cancelTilePressAndDrag(true);
                return 0;
            }
            dismissManually();
            if (callbacks_.onCollapsedByUser) callbacks_.onCollapsedByUser();
            return 0;
        }
        break;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT DesktopDrawerOverlay::handlePillMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST: {
        const auto snap = controller_.buildSnapshot();
        const float fx = static_cast<float>(GET_X_LPARAM(lp));
        const float fy = static_cast<float>(GET_Y_LPARAM(lp));
        if (!snap.pillVisible ||
            fx < snap.pillRectScreen.left || fx >= snap.pillRectScreen.right ||
            fy < snap.pillRectScreen.top || fy >= snap.pillRectScreen.bottom) {
            return HTTRANSPARENT;
        }
        return HTCLIENT;
    }
    case WM_LBUTTONDOWN:
        pillPressed_ = true;
        SetCapture(hwnd);
        return 0;
    case WM_CAPTURECHANGED:
        pillPressed_ = false;
        return 0;
    case WM_LBUTTONUP: {
        const bool wasPressed = pillPressed_;
        pillPressed_ = false;
        if (GetCapture() == hwnd) ReleaseCapture();
        if (!wasPressed) return 0;
        revealFromBottom();
        return 0;
    }
    case WM_RBUTTONUP:
        revealFromBottom();
        return 0;
    case WM_MOUSEWHEEL: {
        if (GET_WHEEL_DELTA_WPARAM(wp) > 0) {
            revealFromBottom();
        }
        return 0;
    }
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace stagedeck::visual
