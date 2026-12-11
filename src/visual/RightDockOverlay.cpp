#include "visual/RightDockOverlay.h"

#include "common/Logger.h"
#include "common/PerfDiag.h"
#include "visual/FileTransferHelper.h"
#include "window/SafeCalls.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <filesystem>

namespace stagedeck::visual {
namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kRightPillClassName[] = L"StageDeckRightDockPill";
constexpr wchar_t kRightFolderClassName[] = L"StageDeckRightDockFolder";
constexpr wchar_t kRightZoomClassName[] = L"StageDeckRightDockWeChatZoom";
constexpr wchar_t kRightPreviewClassName[] = L"StageDeckRightDockPreview";

constexpr UINT kMsgAnimTick = WM_APP + 81;
constexpr UINT kMsgDelayTick = WM_APP + 82;
constexpr UINT kMsgFolderReady = WM_APP + 83;
constexpr UINT kMsgFolderBackdropFrame = WM_APP + 84;
constexpr UINT_PTR kTimerWeChatPoll = 11;

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_EXCLUDED_FROM_PEEK
#define DWMWA_EXCLUDED_FROM_PEEK 12
#endif
#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif
constexpr DWORD kDwmwcpDoNotRound = 1;

std::wstring lowerFileLeaf(const std::wstring& path) {
    std::wstring leaf = std::filesystem::path(path).filename().wstring();
    for (wchar_t& ch : leaf) ch = static_cast<wchar_t>(std::towlower(ch));
    return leaf;
}

bool isWeChatExecutablePath(const std::wstring& lowerLeaf) {
    return lowerLeaf == L"weixin.exe" || lowerLeaf == L"wechat.exe";
}

std::wstring queryProcessImagePath(DWORD pid) {
    if (pid == 0) return {};
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) return {};
    wchar_t buf[1024]{};
    DWORD sz = static_cast<DWORD>(std::size(buf));
    std::wstring res;
    if (QueryFullProcessImageNameW(hp, 0, buf, &sz) && sz > 0) {
        res.assign(buf, sz);
    }
    CloseHandle(hp);
    return res;
}

std::wstring findWeChatExeOnDiskUncached() {
    static constexpr const wchar_t* kCandidates[] = {
        L"C:\\Program Files\\Tencent\\Weixin\\Weixin.exe",
        L"C:\\Program Files (x86)\\Tencent\\Weixin\\Weixin.exe",
        L"C:\\Program Files\\Tencent\\WeChat\\WeChat.exe",
        L"C:\\Program Files (x86)\\Tencent\\WeChat\\WeChat.exe",
    };
    std::error_code ec;
    for (const wchar_t* p : kCandidates) {
        if (std::filesystem::exists(p, ec)) return p;
    }
    for (const wchar_t* key : {
            L"SOFTWARE\\Tencent\\Weixin",
            L"SOFTWARE\\Tencent\\WeChat" }) {
        wchar_t val[1024]{};
        DWORD cb = sizeof(val);
        if (RegGetValueW(HKEY_CURRENT_USER, key, L"InstallPath", RRF_RT_REG_SZ, nullptr, val, &cb) == ERROR_SUCCESS ||
            RegGetValueW(HKEY_LOCAL_MACHINE, key, L"InstallPath", RRF_RT_REG_SZ, nullptr, val, &cb) == ERROR_SUCCESS) {
            std::filesystem::path dir(val);
            for (const wchar_t* exe : { L"Weixin.exe", L"WeChat.exe" }) {
                if (std::filesystem::exists(dir / exe, ec)) return (dir / exe).wstring();
            }
        }
    }
    return {};
}

std::wstring findWeChatExeOnDisk() {
    // Install path doesn't change while we run; cache a hit so later launches skip disk/registry probing.
    static std::wstring cached;
    if (!cached.empty()) return cached;
    cached = findWeChatExeOnDiskUncached();
    return cached;
}

bool isHwndWeChatProcess(HWND hw) {
    if (!hw || !IsWindow(hw)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hw, &pid);
    if (pid == 0) return false;
    return isWeChatExecutablePath(lowerFileLeaf(queryProcessImagePath(pid)));
}

} // namespace

RightDockOverlay::RightDockOverlay() {
    QueryPerformanceFrequency(&qpcFreq_);
    QueryPerformanceCounter(&qpcStart_);
}

RightDockOverlay::~RightDockOverlay() {
    stop();
}

double RightDockOverlay::currentClockMs() const noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double dt = static_cast<double>(now.QuadPart - qpcStart_.QuadPart);
    return (qpcFreq_.QuadPart > 0) ? (dt * 1000.0 / static_cast<double>(qpcFreq_.QuadPart)) : 0.0;
}

bool RightDockOverlay::start(
    const RECT& monitorRect,
    const RECT& workAreaRect,
    float dpiScale,
    RightDockCallbacks callbacks,
    bool allowCapture) {
    stop();
    monitorRect_ = monitorRect;
    workAreaRect_ = workAreaRect;
    dpiScale_ = std::clamp(dpiScale, 0.75f, 4.0f);
    callbacks_ = std::move(callbacks);
    allowCapture_ = allowCapture;

    const HINSTANCE hInst = GetModuleHandleW(nullptr);
    auto regCls = [hInst](const wchar_t* name, WNDPROC proc) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
        wc.lpfnWndProc = proc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = name;
        RegisterClassExW(&wc);
    };
    regCls(kRightPillClassName, &RightDockOverlay::pillWndProc);
    regCls(kRightFolderClassName, &RightDockOverlay::folderWndProc);
    regCls(kRightZoomClassName, &RightDockOverlay::wechatZoomWndProc);
    regCls(kRightPreviewClassName, &RightDockOverlay::previewWndProc);

    core::RightDockConfig cfg = controller_.config();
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
    refreshTargetDirectory();

    auto configureDcompWindow = [](HWND hw, LiquidGlassSurface& surf) {
        if (!hw) return;
        if (!surf.hasGpuPipeline()) {
            SetWindowLongPtrW(hw, GWL_EXSTYLE,
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED);
            SetWindowPos(hw, nullptr, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        } else {
            const BOOL exPeek = TRUE;
            DwmSetWindowAttribute(hw, DWMWA_EXCLUDED_FROM_PEEK, &exPeek, sizeof(exPeek));
            DwmSetWindowAttribute(hw, DWMWA_WINDOW_CORNER_PREFERENCE, &kDwmwcpDoNotRound, sizeof(kDwmwcpDoNotRound));
        }
    };

    const auto snap = controller_.buildSnapshot();
    const DWORD dcompEx = WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    const DWORD layeredEx = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED;

    // Right dock icon bar uses live-transparent WS_EX_LAYERED (ULW_ALPHA) so dynamic desktop
    // wallpapers and behind-dock windows remain genuinely transparent with zero static frosted card box.
    pillHwnd_ = CreateWindowExW(
        layeredEx, kRightPillClassName, L"StageDeckRightDockPill", WS_POPUP,
        static_cast<int>(std::lround(snap.pillBarRectScreen.left)),
        static_cast<int>(std::lround(snap.pillBarRectScreen.top)),
        90, 180, nullptr, nullptr, hInst, this);
    folderHwnd_ = CreateWindowExW(
        dcompEx, kRightFolderClassName, L"StageDeckRightDockFolder", WS_POPUP,
        static_cast<int>(std::lround(snap.folderRectScreen.left)),
        static_cast<int>(std::lround(snap.folderRectScreen.top)),
        320, 480, nullptr, nullptr, hInst, this);
    wechatZoomHwnd_ = CreateWindowExW(
        dcompEx | WS_EX_TRANSPARENT, kRightZoomClassName, L"StageDeckRightDockWeChatZoom", WS_POPUP,
        static_cast<int>(std::lround(snap.wechatDockRectScreen.left)),
        static_cast<int>(std::lround(snap.wechatDockRectScreen.top)),
        400, 560, nullptr, nullptr, hInst, this);
    previewHwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
        kRightPreviewClassName, L"StageDeckRightDockTip", WS_POPUP,
        0, 0, 160, 40, nullptr, nullptr, hInst, this);

    if (!pillHwnd_ || !folderHwnd_ || !wechatZoomHwnd_ ||
        !folderGlass_.init(folderHwnd_) || !zoomGlass_.init(wechatZoomHwnd_)) {
        stop();
        return false;
    }
    const BOOL exPeek = TRUE;
    DwmSetWindowAttribute(pillHwnd_, DWMWA_EXCLUDED_FROM_PEEK, &exPeek, sizeof(exPeek));
    configureDcompWindow(folderHwnd_, folderGlass_);
    configureDcompWindow(wechatZoomHwnd_, zoomGlass_);

    folderExcludeFromCaptureOk_ = false;
    folderLiveBackdropOn_ = false;
    if (!allowCapture_) {
        for (HWND hw : { pillHwnd_, folderHwnd_, wechatZoomHwnd_, previewHwnd_ }) {
            if (!hw) continue;
            const BOOL ok = SetWindowDisplayAffinity(hw, WDA_EXCLUDEFROMCAPTURE);
            if (hw == folderHwnd_) folderExcludeFromCaptureOk_ = (ok != FALSE);
        }
    }

    ensureLayoutsAndBackdrops(false, false, false);
    pacer_.start(folderHwnd_, kMsgAnimTick, kMsgDelayTick);
    SetTimer(pillHwnd_, kTimerWeChatPoll, 1200, nullptr);
    startWatcherThread();

    controller_.setWeChatRunning(findWeChatMainWindow() != nullptr);
    pillUiDirty_ = true;
    const auto initSnap = controller_.buildSnapshot();
    renderPillFrame(initSnap);
    syncVisibility(initSnap);
    return true;
}

void RightDockOverlay::stop() {
    syncFolderLiveBackdrop(false);
    restoreHiddenWeChatOnExit();
    if (pillHwnd_) KillTimer(pillHwnd_, kTimerWeChatPoll);
    pacer_.stop();
    stopWatcherThread();

    fallbackPill_.release();
    fallbackFolder_.release();
    fallbackZoom_.release();
    previewTip_.release();
    shortcutBmpCache_.clear();
    shortcutIcons_.clear();
    lastPillRt_ = nullptr;
    wcFrameSrv_.Reset();
    wcFrameTex_.Reset();
    wcFrameW_ = wcFrameH_ = 0;

    for (HWND* hw : { &previewHwnd_, &wechatZoomHwnd_, &folderHwnd_, &pillHwnd_ }) {
        if (*hw) {
            if (IsWindow(*hw)) DestroyWindow(*hw);
            *hw = nullptr;
        }
    }
    folderGlass_.shutdown();
    zoomGlass_.shutdown();
    folderExcludeFromCaptureOk_ = false;
    folderLiveBackdropOn_ = false;
    wechatTargetHwnd_ = nullptr;
    wechatHiddenByUs_ = nullptr;
    wechatHiddenForFullscreen_ = nullptr;
    waitingWeChatUntilMs_ = -1.0;
    lastWeChatLaunchCheckMs_ = 0.0;
    pillUiDirty_ = true;
    folderUiDirty_ = true;
    folderGlintDirty_ = false;
    zoomUiCleared_ = false;
    folderPressed_ = false;
    pillPressed_ = false;
    lastPillShown_ = false;
    lastFolderShown_ = false;
    lastZoomShown_ = false;
    lastPreviewShown_ = false;
    pillWinX_ = pillWinY_ = pillWinW_ = pillWinH_ = 0;
    folderWinX_ = folderWinY_ = folderWinW_ = folderWinH_ = 0;
    zoomWinX_ = zoomWinY_ = zoomWinW_ = zoomWinH_ = 0;
    lastTipLabel_.clear();
}

void RightDockOverlay::syncPacer(double nowMs) {
    const bool anim = controller_.isAnimating() || folderGlintDirty_;
    pacer_.setAnimating(anim);
    if (!anim) {
        double delayMs = controller_.nextTimerDelayMs(nowMs);
        if (waitingWeChatUntilMs_ > 0.0) {
            const double wcDelay = 250.0;
            delayMs = (delayMs < 0.0) ? wcDelay : std::min(delayMs, wcDelay);
        }
        if (delayMs >= 0.0) {
            pacer_.armDelay(static_cast<uint32_t>(std::max(1.0, std::ceil(delayMs))));
        } else {
            pacer_.cancelDelay();
        }
    } else {
        pacer_.cancelDelay();
    }
}

void RightDockOverlay::refreshTargetDirectory() {
    resolvedFolderDir_ = DesktopItemsBridge::resolveDesktopSubfolder(controller_.config().folderTitle);
}

void RightDockOverlay::onDisplayMetricsChanged(const RECT& monitorRect, const RECT& workAreaRect, float dpiScale) {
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
    pillUiDirty_ = true;
    folderUiDirty_ = true;
    ensureLayoutsAndBackdrops(folderHwnd_ && !IsWindowVisible(folderHwnd_), true);
    const auto snap = controller_.buildSnapshot();
    renderPillFrame(snap);
    renderFolderFrame(snap);
    syncVisibility(snap);
}

void RightDockOverlay::setConfig(const core::RightDockConfig& cfg) {
    const bool dirChanged = (cfg.folderTitle != controller_.config().folderTitle);
    if (!cfg.enabled) {
        syncFolderLiveBackdrop(false);
        restoreHiddenWeChatOnExit();
    }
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
    if (dirChanged) {
        refreshTargetDirectory();
        startWatcherThread();
    }
    pillUiDirty_ = true;
    folderUiDirty_ = true;
    ensureLayoutsAndBackdrops(false, false);
    syncPacer(currentClockMs());
    const auto snap = controller_.buildSnapshot();
    renderPillFrame(snap);
    renderFolderFrame(snap);
    syncVisibility(snap);
}

void RightDockOverlay::setPinnedShortcuts(std::vector<core::RightPinnedShortcut> shortcuts) {
    controller_.setPinnedShortcuts(std::move(shortcuts));
    pillUiDirty_ = true;
    ensureLayoutsAndBackdrops(false, false);
    const auto snap = controller_.buildSnapshot();
    renderPillFrame(snap);
    syncVisibility(snap);
}

bool RightDockOverlay::addOrPromoteShortcut(core::RightPinnedShortcut shortcut) {
    if (!controller_.addOrPromoteShortcut(std::move(shortcut))) return false;
    pillUiDirty_ = true;
    ensureLayoutsAndBackdrops(false, false);
    const auto snap = controller_.buildSnapshot();
    renderPillFrame(snap);
    syncVisibility(snap);
    return true;
}

void RightDockOverlay::setDragDropHover(bool hovering) {
    const auto prev = controller_.buildSnapshot();
    const double nowMs = currentClockMs();
    controller_.setDragDropHover(hovering, nowMs);
    if (hovering == prev.dragDropHovered) return;
    syncPacer(nowMs);
    pillUiDirty_ = true;
    ensureLayoutsAndBackdrops(false, false);
    const auto snap = controller_.buildSnapshot();
    renderPillFrame(snap);
    syncVisibility(snap);
}

void RightDockOverlay::setFullscreenHidden(bool hidden) {
    if (vramSleep_) hidden = true;
    const bool prev = controller_.isFullscreenHidden();
    const double nowMs = currentClockMs();
    if (hidden) syncFolderLiveBackdrop(false);
    controller_.setFullscreenHidden(hidden, nowMs);
    if (prev == hidden && !hidden) return;
    syncPacer(nowMs);
    const auto snap = controller_.buildSnapshot();
    if (!hidden && !vramSleep_) {
        pillUiDirty_ = true;
        renderPillFrame(snap);
        renderFolderFrame(snap);
    }
    syncVisibility(snap);
}

void RightDockOverlay::setVramSleep(bool sleeping) {
    if (sleeping) {
        vramSleep_ = true;
        syncFolderLiveBackdrop(false);
        controller_.setFullscreenHidden(true, currentClockMs());
        pacer_.setAnimating(false);
        pacer_.cancelDelay();
        for (HWND hw : { previewHwnd_, wechatZoomHwnd_, folderHwnd_, pillHwnd_ }) {
            if (hw) ShowWindow(hw, SW_HIDE);
        }
        lastPillShown_ = lastFolderShown_ = lastZoomShown_ = lastPreviewShown_ = false;
        wcFrameSrv_.Reset();
        wcFrameTex_.Reset();
        wcFrameW_ = wcFrameH_ = 0;
        folderGlass_.suspendGpuForSleep();
        zoomGlass_.suspendGpuForSleep();
        shortcutBmpCache_.clear();
        lastPillRt_ = nullptr;
        fallbackFolder_.release();
        fallbackZoom_.release();
        previewTip_.release();
    } else if (vramSleep_) {
        vramSleep_ = false;
        pillUiDirty_ = true;
        folderUiDirty_ = true;
        ensureLayoutsAndBackdrops(false, false, false);
    }
}

void RightDockOverlay::setDarkWallpaperTheme(bool darkWallpaper) {
    if (darkWallpaper_ == darkWallpaper) return;
    darkWallpaper_ = darkWallpaper;
    pillUiDirty_ = true;
    folderUiDirty_ = true;
    const auto snap = controller_.buildSnapshot();
    renderPillFrame(snap);
    renderFolderFrame(snap);
}

void RightDockOverlay::collapseAll() {
    const double nowMs = currentClockMs();
    if (controller_.isFolderVisibleOrAnimating()) controller_.setFolderOpen(false, nowMs);
    if (controller_.isWeChatExpandedOrAnimating()) {
        hideWeChatForCollapse();
        controller_.setWeChatOpen(false, nowMs);
    }
    pillUiDirty_ = true;
    syncPacer(nowMs);
    const auto snap = controller_.buildSnapshot();
    renderPillFrame(snap);
    renderFolderFrame(snap);
    renderWeChatZoomFrame(snap);
    syncVisibility(snap);
}

bool RightDockOverlay::ownsHwnd(HWND hw) const noexcept {
    return hw && (hw == pillHwnd_ || hw == folderHwnd_ || hw == wechatZoomHwnd_ ||
        hw == previewHwnd_ || hw == wechatTargetHwnd_);
}

void RightDockOverlay::syncZOrderBelow(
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
    for (HWND hw : { pillHwnd_, folderHwnd_, wechatZoomHwnd_, previewHwnd_ }) {
        if (!hw || !IsWindowVisible(hw)) continue;
        if (flightHwnd && IsWindowVisible(flightHwnd)) keepBelow(flightHwnd, hw);
        if (stripHwnd && IsWindowVisible(stripHwnd)) keepBelow(stripHwnd, hw);
        if (topBarPopupHwnd && IsWindowVisible(topBarPopupHwnd)) keepBelow(topBarPopupHwnd, hw);
        if (topBarHwnd && IsWindowVisible(topBarHwnd)) keepBelow(topBarHwnd, hw);
    }
}

void RightDockOverlay::startWatcherThread() {
    stopWatcherThread();
    if (testExternalItems_) return;
    stopWatchEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    refreshWatchEvent_ = CreateEventW(nullptr, FALSE, TRUE, nullptr);
    if (!stopWatchEvent_ || !refreshWatchEvent_) return;

    const std::wstring dirCopy = resolvedFolderDir_;
    const HWND target = folderHwnd_;
    watcherDir_ = dirCopy;
    watchThread_ = std::thread([this, target, dirCopy]() {
        const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        DesktopItemsBridge bridge;
        bridge.setCustomDirectory(dirCopy, true);

        HANDLE hDir = (!dirCopy.empty())
            ? FindFirstChangeNotificationW(dirCopy.c_str(), FALSE,
                FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE)
            : INVALID_HANDLE_VALUE;

        bool initialSent = false;
        for (;;) {
            if (hDir == INVALID_HANDLE_VALUE && !dirCopy.empty()) {
                hDir = FindFirstChangeNotificationW(dirCopy.c_str(), FALSE,
                    FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE);
            }
            std::vector<HANDLE> waits{ stopWatchEvent_, refreshWatchEvent_ };
            if (hDir != INVALID_HANDLE_VALUE) waits.push_back(hDir);

            // If target folder doesn't exist yet, wake periodically (5s) to attach a watcher once created.
            const DWORD waitMs = (hDir == INVALID_HANDLE_VALUE && !dirCopy.empty()) ? 5000u : INFINITE;
            const DWORD wr = WaitForMultipleObjects(static_cast<DWORD>(waits.size()), waits.data(), FALSE, waitMs);
            if (wr == WAIT_OBJECT_0 || wr == WAIT_FAILED) break;
            if (wr == WAIT_TIMEOUT) {
                if (hDir == INVALID_HANDLE_VALUE && !dirCopy.empty()) {
                    hDir = FindFirstChangeNotificationW(dirCopy.c_str(), FALSE,
                        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE);
                    if (hDir == INVALID_HANDLE_VALUE) continue;
                } else {
                    continue;
                }
            }

            if (hDir != INVALID_HANDLE_VALUE && wr == WAIT_OBJECT_0 + 2) {
                if (WaitForSingleObject(stopWatchEvent_, 150) == WAIT_OBJECT_0) break;
                while (hDir != INVALID_HANDLE_VALUE && WaitForSingleObject(hDir, 0) == WAIT_OBJECT_0) {
                    if (!FindNextChangeNotification(hDir)) {
                        FindCloseChangeNotification(hDir);
                        hDir = INVALID_HANDLE_VALUE;
                        break;
                    }
                }
            }

            const bool changed = bridge.refresh();
            if (changed || !initialSent || wr == WAIT_OBJECT_0 + 1) {
                initialSent = true;
                {
                    std::lock_guard<std::mutex> lk(folderMu_);
                    pendingRecords_ = bridge.records();
                    pendingReady_ = true;
                }
                if (target && IsWindow(target)) {
                    PostMessageW(target, kMsgFolderReady, 0, 0);
                }
            }
        }
        if (hDir != INVALID_HANDLE_VALUE) FindCloseChangeNotification(hDir);
        if (SUCCEEDED(hrCom)) CoUninitialize();
    });
}

void RightDockOverlay::stopWatcherThread() {
    if (stopWatchEvent_) SetEvent(stopWatchEvent_);
    if (watchThread_.joinable()) watchThread_.join();
    if (stopWatchEvent_) { CloseHandle(stopWatchEvent_); stopWatchEvent_ = nullptr; }
    if (refreshWatchEvent_) { CloseHandle(refreshWatchEvent_); refreshWatchEvent_ = nullptr; }
}

void RightDockOverlay::requestFolderRefresh() {
    if (refreshWatchEvent_) SetEvent(refreshWatchEvent_);
}

void RightDockOverlay::applyPendingFolderItems() {
    if (testExternalItems_) return;
    std::vector<DesktopBridgeRecord> recs;
    {
        std::lock_guard<std::mutex> lk(folderMu_);
        if (!pendingReady_) return;
        pendingReady_ = false;
        recs = std::move(pendingRecords_);
    }
    folderBridge_.applyExternalSnapshot(std::move(recs));
    controller_.setFolderItems(folderBridge_.coreItems());
    pillUiDirty_ = true;
    folderUiDirty_ = true;

    const auto snap = controller_.buildSnapshot();
    renderPillFrame(snap);
    renderFolderFrame(snap);
}

void RightDockOverlay::setTestExternalFolderItems(std::vector<DesktopBridgeRecord> records) {
    testExternalItems_ = true;
    stopWatcherThread();
    folderBridge_.applyExternalSnapshot(std::move(records));
    controller_.setFolderItems(folderBridge_.coreItems());
    pillUiDirty_ = true;
    folderUiDirty_ = true;
    ensureLayoutsAndBackdrops(true, true);
}

bool RightDockOverlay::isGpuLiquidGlassActive() const noexcept {
    return folderGlass_.isGpuActive();
}

void RightDockOverlay::syncFolderLiveBackdrop(bool enable) {
    const bool want = enable && folderHwnd_ && !allowCapture_ && !testExternalItems_ &&
        folderExcludeFromCaptureOk_ && folderGlass_.isGpuActive() && folderWinW_ > 0 && folderWinH_ > 0;
    if (!want) {
        if (folderLiveBackdropOn_) {
            folderGlass_.setLiveBackdropActive(false, nullptr, 0, 0, 0, 0, 0);
            folderLiveBackdropOn_ = false;
        }
        return;
    }
    folderGlass_.setLiveBackdropActive(true, folderHwnd_, kMsgFolderBackdropFrame,
        folderWinX_, folderWinY_, folderWinW_, folderWinH_);
    folderLiveBackdropOn_ = true;
}

void RightDockOverlay::ensureLayoutsAndBackdrops(bool recaptureFolderBg, bool recapturePillBg, bool recaptureZoomBg) {
    (void)recapturePillBg;
    const auto snap = controller_.buildSnapshot();

    // 1. Live-transparent Floating Pill Dock surface layout
    if (pillHwnd_) {
        const int pw = std::max(1, static_cast<int>(std::lround(snap.pillBarRectScreen.width())));
        const int ph = std::max(1, static_cast<int>(std::lround(snap.pillBarRectScreen.height())));
        const float pad = std::round(16.0f * dpiScale_);
        const int nX = static_cast<int>(std::lround(snap.pillBarRectScreen.left - pad));
        const int nY = static_cast<int>(std::lround(snap.pillBarRectScreen.top - pad));
        const int nW = pw + static_cast<int>(2.0f * pad);
        const int nH = ph + static_cast<int>(2.0f * pad);
        if (nX != pillWinX_ || nY != pillWinY_ || nW != pillWinW_ || nH != pillWinH_) {
            pillWinX_ = nX; pillWinY_ = nY; pillWinW_ = nW; pillWinH_ = nH;
            SetWindowPos(pillHwnd_, nullptr, pillWinX_, pillWinY_, pillWinW_, pillWinH_, SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    // 2. Folder Sheet surface layout (left-leading viscous bulge padding + right anchor)
    if (folderHwnd_) {
        const int fw = std::max(1, static_cast<int>(std::lround(snap.folderRectScreen.width())));
        const int fh = std::max(1, static_cast<int>(std::lround(snap.folderRectScreen.height())));
        const float padLeft = std::round(40.0f * dpiScale_);
        const float padRight = std::round(24.0f * dpiScale_);
        const float padY = std::round(24.0f * dpiScale_);
        const int nX = static_cast<int>(std::lround(snap.folderRectScreen.left - padLeft));
        const int nY = static_cast<int>(std::lround(snap.folderRectScreen.top - padY));
        const int nW = fw + static_cast<int>(padLeft + padRight);
        const int nH = fh + static_cast<int>(2.0f * padY);
        folderAnchorXInWin_ = padLeft + static_cast<float>(fw);
        folderAnchorYInWin_ = padY + static_cast<float>(fh) * 0.5f;

        bool folderBoundsChanged = false;
        if (nX != folderWinX_ || nY != folderWinY_ || nW != folderWinW_ || nH != folderWinH_) {
            folderWinX_ = nX; folderWinY_ = nY; folderWinW_ = nW; folderWinH_ = nH;
            folderBoundsChanged = true;
            SetWindowPos(folderHwnd_, nullptr, folderWinX_, folderWinY_, folderWinW_, folderWinH_, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        if (folderGlass_.hasGpuPipeline()) {
            folderGlass_.ensureSwapChainSize(folderWinW_, folderWinH_);
            folderGlass_.ensureUiTextureSize(fw, fh);
            if ((recaptureFolderBg || testExternalItems_) && !IsWindowVisible(folderHwnd_)) {
                folderGlass_.captureScreenRectAsBg(folderWinX_, folderWinY_, folderWinW_, folderWinH_, testExternalItems_);
            }
            if (folderBoundsChanged && folderLiveBackdropOn_) {
                syncFolderLiveBackdrop(true);
            }
        }
    }

    // 3. WeChat Zoom Transition surface spanning [wechatStart .. wechatDock]
    if (wechatZoomHwnd_) {
        const float minL = std::min(snap.wechatStartRectScreen.left, snap.wechatDockRectScreen.left) - 28.0f * dpiScale_;
        const float minT = std::min(snap.wechatStartRectScreen.top, snap.wechatDockRectScreen.top) - 28.0f * dpiScale_;
        const float maxR = std::max(snap.wechatStartRectScreen.right, snap.wechatDockRectScreen.right) + 28.0f * dpiScale_;
        const float maxB = std::max(snap.wechatStartRectScreen.bottom, snap.wechatDockRectScreen.bottom) + 28.0f * dpiScale_;
        const int nX = static_cast<int>(std::floor(minL));
        const int nY = static_cast<int>(std::floor(minT));
        const int nW = std::max(1, static_cast<int>(std::ceil(maxR - minL)));
        const int nH = std::max(1, static_cast<int>(std::ceil(maxB - minT)));
        if (nX != zoomWinX_ || nY != zoomWinY_ || nW != zoomWinW_ || nH != zoomWinH_) {
            zoomWinX_ = nX; zoomWinY_ = nY; zoomWinW_ = nW; zoomWinH_ = nH;
            SetWindowPos(wechatZoomHwnd_, nullptr, zoomWinX_, zoomWinY_, zoomWinW_, zoomWinH_, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        if (zoomGlass_.hasGpuPipeline()) {
            zoomGlass_.ensureSwapChainSize(zoomWinW_, zoomWinH_);
            if ((recaptureZoomBg || testExternalItems_) && !IsWindowVisible(wechatZoomHwnd_)) {
                zoomGlass_.captureScreenRectAsBg(zoomWinX_, zoomWinY_, zoomWinW_, zoomWinH_, testExternalItems_);
            }
        }
    }
}

ID2D1Bitmap* RightDockOverlay::resolveShortcutBitmap(ID2D1RenderTarget* rt, const core::RightPinnedShortcut& sc) {
    if (!rt || sc.exePath.empty()) return nullptr;
    if (lastPillRt_ != rt) {
        shortcutBmpCache_.clear();
        lastPillRt_ = rt;
    }
    const std::wstring key = sc.id.empty() ? sc.exePath : sc.id;
    if (auto it = shortcutBmpCache_.find(key); it != shortcutBmpCache_.end() && it->second) {
        return it->second.Get();
    }
    std::shared_ptr<const PreviewPixels> px;
    if (auto iIt = shortcutIcons_.find(key); iIt != shortcutIcons_.end()) {
        px = iIt->second;
    } else if (!testExternalItems_) {
        px = DesktopItemsBridge::extractIconForPath(sc.exePath);
        shortcutIcons_[key] = px;
    }
    if (!px || px->bgra.empty() || px->width == 0 || px->height == 0) return nullptr;
    D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1Bitmap> bmp;
    if (FAILED(rt->CreateBitmap(D2D1::SizeU(px->width, px->height), px->bgra.data(),
            px->width * 4u, props, &bmp)) || !bmp) {
        return nullptr;
    }
    shortcutBmpCache_[key] = bmp;
    return bmp.Get();
}

void RightDockOverlay::renderPillFrame(const core::RightDockSnapshot& snap, PreviewPixels* outTestPixels) {
    if ((!pillHwnd_ && !outTestPixels) || !folderGlass_.initialized()) return;
    if (!controller_.config().enabled && !outTestPixels) return;
    if (!outTestPixels && !pillUiDirty_ && !controller_.isPillAnimating()) return;

    ensureLayoutsAndBackdrops(false, false);
    const float d = dpiScale_;
    const float pad = std::round(16.0f * d);
    const int pw = std::max(1, static_cast<int>(std::lround(snap.pillBarRectScreen.width())));
    const int ph = std::max(1, static_cast<int>(std::lround(snap.pillBarRectScreen.height())));
    const int w = std::max(1, pw + static_cast<int>(2.0f * pad));
    const int h = std::max(1, ph + static_cast<int>(2.0f * pad));

    if (!folderGlass_.ensureDibSurface(fallbackPill_, w, h) || !folderGlass_.ensureTexts(d)) return;
    auto* rt = fallbackPill_.rt.Get();
    auto* factory = folderGlass_.d2dFactory();
    const auto& texts = folderGlass_.texts();

    auto offRect = [&](const RectF& r) {
        return RectF{ r.left + pad, r.top + pad, r.right + pad, r.bottom + pad };
    };

    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    ComPtr<ID2D1SolidColorBrush> hitB, shadowB, hoverFillB, hoverRimB, divB, dotBr, dotRing;
    rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 2.0f / 255.0f), &hitB);
    rt->CreateSolidColorBrush(glass_ui::rgbaF(0, 0, 0, 0.24f), &shadowB);
    rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, darkWallpaper_ ? 0.18f : 0.36f), &hoverFillB);
    rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, darkWallpaper_ ? 0.56f : 0.86f), &hoverRimB);
    rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, darkWallpaper_ ? 0.28f : 0.48f), &divB);

    auto paintSlotHalo = [&](const RectF& localRc, float hoverVal, bool activeGlow) -> RectF {
        const RectF base = offRect(localRc);
        if (hitB) rt->FillRectangle(glass_ui::toD2Rect(base), hitB.Get());

        const float boost = (hoverVal * 2.2f + (activeGlow ? 0.8f : 0.0f)) * d;
        const RectF drawRc{ base.left - boost * 0.5f, base.top - boost * 0.5f,
            base.right + boost * 0.5f, base.bottom + boost * 0.5f };

        if (shadowB) {
            const RectF shRc{ drawRc.left - 1.0f * d, drawRc.top + 1.5f * d, drawRc.right + 1.0f * d, drawRc.bottom + 3.2f * d };
            if (auto shSq = glass_ui::buildSquirclePath(factory, shRc, 14.0f * d, 1.60f, 3.8f)) {
                rt->FillGeometry(shSq.Get(), shadowB.Get());
            }
        }
        const float glow = std::max(hoverVal, activeGlow ? 0.52f : 0.0f);
        if (glow > 0.02f) {
            const RectF haloRc{ drawRc.left - 3.0f * d, drawRc.top - 3.0f * d, drawRc.right + 3.0f * d, drawRc.bottom + 3.0f * d };
            if (auto hSq = glass_ui::buildSquirclePath(factory, haloRc, 15.5f * d, 1.60f, 3.8f)) {
                ComPtr<ID2D1SolidColorBrush> hf, hr;
                rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, (darkWallpaper_ ? 0.16f : 0.34f) * glow), &hf);
                rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, (darkWallpaper_ ? 0.55f : 0.88f) * glow), &hr);
                if (hf) rt->FillGeometry(hSq.Get(), hf.Get());
                if (hr) rt->DrawGeometry(hSq.Get(), hr.Get(), 1.0f * d);
            }
        }
        return drawRc;
    };

    // 1. Floating WeChat badge
    const RectF wcDrawRc = paintSlotHalo(snap.wechatBtnLocal, snap.wechatBtnHover,
        snap.wechatState != core::RightWeChatAnimState::Collapsed);
    glass_ui::drawVectorWeChatBadge(rt, factory, wcDrawRc, d,
        snap.wechatBtnHover > 0.1f || snap.wechatState != core::RightWeChatAnimState::Collapsed);
    if (snap.wechatRunning || snap.wechatState != core::RightWeChatAnimState::Collapsed) {
        rt->CreateSolidColorBrush(glass_ui::rgbaF(52, 211, 153, 1.0f), &dotBr);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.94f), &dotRing);
        const float dx = wcDrawRc.right - 4.0f * d;
        const float dy = wcDrawRc.top + 4.0f * d;
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dx, dy), 3.6f * d, 3.6f * d), dotBr.Get());
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(dx, dy), 3.6f * d, 3.6f * d), dotRing.Get(), 1.1f * d);
    }

    // 2. Floating AirDrop Folder badge
    const RectF fldDrawRc = paintSlotHalo(snap.folderBtnLocal, snap.folderBtnHover,
        snap.folderState != core::RightFolderAnimState::Hidden);
    glass_ui::drawVectorAirDropFolderBadge(rt, factory, folderGlass_.roundStroke(),
        fldDrawRc, d, snap.folderBtnHover > 0.1f || snap.folderState != core::RightFolderAnimState::Hidden);
    if (!folderBridge_.records().empty() && texts.badge) {
        ComPtr<ID2D1SolidColorBrush> cntBg, cntRim, cntFg;
        rt->CreateSolidColorBrush(glass_ui::rgbaF(20, 26, 36, 0.90f), &cntBg);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.72f), &cntRim);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.98f), &cntFg);
        const std::wstring nTxt = std::to_wstring(folderBridge_.records().size());
        const float bw = (nTxt.size() >= 2 ? 22.0f : 16.0f) * d;
        const float bh = 15.0f * d;
        const RectF cRc{ fldDrawRc.right - bw + 3.0f * d, fldDrawRc.top - 3.0f * d,
            fldDrawRc.right + 3.0f * d, fldDrawRc.top - 3.0f * d + bh };
        if (auto sq = glass_ui::buildSquirclePath(factory, cRc, bh * 0.5f, 1.45f, 3.6f)) {
            rt->FillGeometry(sq.Get(), cntBg.Get());
            rt->DrawGeometry(sq.Get(), cntRim.Get(), 0.9f * d);
        }
        rt->DrawText(nTxt.c_str(), static_cast<UINT32>(nTxt.size()), texts.badge.Get(),
            glass_ui::toD2Rect(cRc), cntFg.Get());
    }

    // 3. Subtle separator when pinned window shortcuts or drag-drop target slot exist
    const bool hasBottomSection = !snap.shortcutBtnsLocal.empty() || snap.dragDropHighlightAlpha > 0.02f;
    if (hasBottomSection && divB) {
        const float sepY = offRect(snap.folderBtnLocal).bottom + 9.0f * d;
        rt->DrawLine(
            D2D1::Point2F(pad + 12.0f * d, sepY),
            D2D1::Point2F(pad + static_cast<float>(pw) - 12.0f * d, sepY),
            divB.Get(), 1.0f * d, folderGlass_.roundStroke());
    }

    // 4. Floating Pinned Window Shortcuts (live transparent containers)
    for (size_t i = 0; i < snap.shortcutBtnsLocal.size() && i < snap.shortcuts.size(); ++i) {
        const float hovVal = (i < snap.shortcutBtnHovers.size()) ? snap.shortcutBtnHovers[i] : 0.0f;
        const RectF drawRc = paintSlotHalo(snap.shortcutBtnsLocal[i], hovVal, false);
        const auto& sc = snap.shortcuts[i];
        if (auto tileGeo = glass_ui::buildSquirclePath(factory, drawRc, 13.0f * d, 1.60f, 3.8f)) {
            ComPtr<ID2D1SolidColorBrush> tileBg, tileRim;
            rt->CreateSolidColorBrush(
                darkWallpaper_ ? glass_ui::rgbaF(255, 255, 255, 0.14f + 0.10f * hovVal)
                               : glass_ui::rgbaF(255, 255, 255, 0.42f + 0.18f * hovVal),
                &tileBg);
            rt->CreateSolidColorBrush(
                darkWallpaper_ ? glass_ui::rgbaF(255, 255, 255, 0.42f + 0.28f * hovVal)
                               : glass_ui::rgbaF(255, 255, 255, 0.78f),
                &tileRim);
            rt->FillGeometry(tileGeo.Get(), tileBg.Get());
            if (ID2D1Bitmap* bmp = resolveShortcutBitmap(rt, sc)) {
                const float inset = 7.0f * d;
                const D2D1_RECT_F dst = D2D1::RectF(drawRc.left + inset, drawRc.top + inset,
                    drawRc.right - inset, drawRc.bottom - inset);
                rt->DrawBitmap(bmp, dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else if (texts.title) {
                ComPtr<ID2D1SolidColorBrush> txtBr;
                rt->CreateSolidColorBrush(
                    darkWallpaper_ ? glass_ui::rgbaF(250, 252, 255, 0.96f) : glass_ui::rgbaF(22, 24, 30, 0.94f),
                    &txtBr);
                const std::wstring ch = sc.displayName.empty() ? L"★" : sc.displayName.substr(0, 1);
                texts.title->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                rt->DrawText(ch.c_str(), static_cast<UINT32>(ch.size()), texts.title.Get(),
                    glass_ui::toD2Rect(drawRc), txtBr.Get());
                texts.title->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }
            rt->DrawGeometry(tileGeo.Get(), tileRim.Get(), 1.0f * d);
        }
    }

    // 5. Drag-to-Pin crystal drop slot while dragging a window near the right dock
    if (snap.dragDropHighlightAlpha > 0.02f && snap.dropSlotRectLocal.width() > 8.0f) {
        const float a = std::clamp(snap.dragDropHighlightAlpha, 0.0f, 1.0f);
        const RectF dropRc = offRect(snap.dropSlotRectLocal);
        if (auto dSq = glass_ui::buildSquirclePath(factory, dropRc, 13.0f * d, 1.60f, 3.8f)) {
            ComPtr<ID2D1SolidColorBrush> dBg, dRim, dPlus;
            rt->CreateSolidColorBrush(glass_ui::rgbaF(56, 152, 255, 0.28f * a), &dBg);
            rt->CreateSolidColorBrush(glass_ui::rgbaF(130, 206, 255, 0.92f * a), &dRim);
            rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.96f * a), &dPlus);
            rt->FillGeometry(dSq.Get(), dBg.Get());
            rt->DrawGeometry(dSq.Get(), dRim.Get(), 1.4f * d);
            const float cx = (dropRc.left + dropRc.right) * 0.5f;
            const float cy = (dropRc.top + dropRc.bottom) * 0.5f;
            const float arm = 7.5f * d;
            rt->DrawLine(D2D1::Point2F(cx - arm, cy), D2D1::Point2F(cx + arm, cy), dPlus.Get(), 2.0f * d, folderGlass_.roundStroke());
            rt->DrawLine(D2D1::Point2F(cx, cy - arm), D2D1::Point2F(cx, cy + arm), dPlus.Get(), 2.0f * d, folderGlass_.roundStroke());
        }
    }

    rt->EndDraw();
    fallbackPill_.copyToDibBits();
    pillUiDirty_ = false;

    if (outTestPixels) {
        outTestPixels->width = static_cast<uint32_t>(w);
        outTestPixels->height = static_cast<uint32_t>(h);
        const size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
        outTestPixels->bgra.resize(bytes);
        if (fallbackPill_.bits) std::memcpy(outTestPixels->bgra.data(), fallbackPill_.bits, bytes);
        return;
    }

    if (pillHwnd_ && !snap.fullscreenHidden) {
        POINT ptDst{ pillWinX_, pillWinY_ };
        POINT ptSrc{ 0, 0 };
        SIZE sz{ w, h };
        BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        HDC screenDc = GetDC(nullptr);
        UpdateLayeredWindow(pillHwnd_, screenDc, &ptDst, &sz, fallbackPill_.memDc, &ptSrc, 0, &bf, ULW_ALPHA);
        if (screenDc) ReleaseDC(nullptr, screenDc);
    }
}

bool RightDockOverlay::renderPillToPixelsForTest(PreviewPixels& outPixels) {
    const auto snap = controller_.buildSnapshot();
    renderPillFrame(snap, &outPixels);
    return !outPixels.bgra.empty();
}

void RightDockOverlay::drawFolderUiContents(
    ID2D1RenderTarget* rt,
    ID2D1DeviceContext* dc,
    std::unordered_map<std::wstring, GlassCachedBitmap>& bmpCache,
    const core::RightDockSnapshot& snap,
    float offsetX,
    float offsetY,
    float opacityMul) {
    if (!rt) return;
    const float d = dpiScale_;
    const float op = std::clamp(opacityMul, 0.0f, 1.0f);
    const auto& cfg = controller_.config();
    const auto& texts = folderGlass_.texts();

    auto offR = [offsetX, offsetY](const RectF& r) noexcept -> RectF {
        return RectF{ r.left + offsetX, r.top + offsetY, r.right + offsetX, r.bottom + offsetY };
    };

    ComPtr<ID2D1SolidColorBrush> textPri, textSec, chipBg, chipRim, hoverFill, hoverRim, scrollB, iconShadow;
    if (darkWallpaper_) {
        rt->CreateSolidColorBrush(glass_ui::rgbaF(252, 253, 255, 0.98f * op), &textPri);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(232, 236, 245, 0.78f * op), &textSec);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.14f * op), &chipBg);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.30f * op), &chipRim);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.24f * op), &hoverFill);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.56f * op), &hoverRim);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.38f * op), &scrollB);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(0, 0, 0, 0.52f * op), &iconShadow);
    } else {
        rt->CreateSolidColorBrush(glass_ui::rgbaF(20, 22, 26, 0.96f * op), &textPri);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(46, 50, 58, 0.72f * op), &textSec);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.42f * op), &chipBg);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.78f * op), &chipRim);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.62f * op), &hoverFill);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(10, 132, 255, 0.46f * op), &hoverRim);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(60, 64, 72, 0.32f * op), &scrollB);
        rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.40f * op), &iconShadow);
    }
    if (!textPri || !textSec) return;

    const std::wstring headerTitle = cfg.folderTitle.empty() ? L"隔空传送" : cfg.folderTitle;
    const RectF titleRc = offR(snap.folderButtons.titleRect);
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

    const std::wstring countTxt = std::to_wstring(folderBridge_.records().size()) + L" 项";
    const RectF badgeRc = offR(snap.folderButtons.badgeRect);
    if (auto bPath = glass_ui::buildSquirclePath(folderGlass_.d2dFactory(), badgeRc, 10.5f * d, 1.55f, 3.8f)) {
        if (chipBg) rt->FillGeometry(bPath.Get(), chipBg.Get());
        if (chipRim) rt->DrawGeometry(bPath.Get(), chipRim.Get(), 0.75f * d);
    }
    if (texts.badge) {
        rt->DrawText(countTxt.c_str(), static_cast<UINT32>(countTxt.size()),
            texts.badge.Get(), glass_ui::toD2Rect(badgeRc), textSec.Get());
    }

    auto drawCircleBtn = [&](const RectF& rawBr, core::DrawerButtonHit id) {
        const RectF br = offR(rawBr);
        const bool hov = (snap.hoveredFolderBtn == id);
        const float cx = (br.left + br.right) * 0.5f;
        const float cy = (br.top + br.bottom) * 0.5f;
        const float r = std::min(br.width(), br.height()) * 0.5f;
        const D2D1_ELLIPSE el = D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r);
        if (ID2D1Brush* fillBr = hov ? hoverFill.Get() : chipBg.Get()) rt->FillEllipse(el, fillBr);
        if (ID2D1Brush* rimBr = hov ? hoverRim.Get() : chipRim.Get()) rt->DrawEllipse(el, rimBr, 0.90f * d);
        ID2D1Brush* fg = hov ? textPri.Get() : textSec.Get();
        if (id == core::DrawerButtonHit::OpenFolder) {
            glass_ui::drawVectorFolderIcon(rt, folderGlass_.roundStroke(), br, d, fg);
        } else if (id == core::DrawerButtonHit::Refresh) {
            glass_ui::drawVectorRefreshIcon(rt, folderGlass_.roundStroke(), br, d, fg);
        } else if (id == core::DrawerButtonHit::Collapse) {
            glass_ui::drawVectorCloseIcon(rt, folderGlass_.roundStroke(), br, d, fg);
        }
    };
    drawCircleBtn(snap.folderButtons.openFolderBtn, core::DrawerButtonHit::OpenFolder);
    drawCircleBtn(snap.folderButtons.refreshBtn,    core::DrawerButtonHit::Refresh);
    drawCircleBtn(snap.folderButtons.collapseBtn,   core::DrawerButtonHit::Collapse);

    const RectF vp = offR(snap.folderViewportLocal);
    rt->PushAxisAlignedClip(glass_ui::toD2Rect(vp), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    const auto& recs = folderBridge_.records();
    if (recs.empty()) {
        if (texts.emptyHint) {
            const std::wstring msg = L"文件夹暂无素材，拖入或隔空投送即现";
            rt->DrawText(msg.c_str(), static_cast<UINT32>(msg.size()), texts.emptyHint.Get(),
                glass_ui::toD2Rect(vp), textSec.Get());
        }
    } else {
        for (const auto& tv : snap.tiles) {
            if (tv.itemIndex < 0 || static_cast<size_t>(tv.itemIndex) >= recs.size()) continue;
            const auto& rec = recs[static_cast<size_t>(tv.itemIndex)];
            const RectF tr = offR(tv.tileRectLocal);

            if (tv.hoverAlpha > 0.01f) {
                if (auto tileSq = glass_ui::buildSquirclePath(folderGlass_.d2dFactory(), tr, 17.0f * d, 1.60f, 3.8f)) {
                    ComPtr<ID2D1SolidColorBrush> hFill, hRim;
                    rt->CreateSolidColorBrush(
                        darkWallpaper_ ? glass_ui::rgbaF(255, 255, 255, 0.22f * tv.hoverAlpha * op)
                                       : glass_ui::rgbaF(255, 255, 255, 0.56f * tv.hoverAlpha * op),
                        &hFill);
                    rt->CreateSolidColorBrush(
                        darkWallpaper_ ? glass_ui::rgbaF(255, 255, 255, 0.50f * tv.hoverAlpha * op)
                                       : glass_ui::rgbaF(10, 132, 255, 0.46f * tv.hoverAlpha * op),
                        &hRim);
                    if (hFill) rt->FillGeometry(tileSq.Get(), hFill.Get());
                    if (hRim) rt->DrawGeometry(tileSq.Get(), hRim.Get(), 1.0f * d);
                }
            }

            const float baseIconSz = 56.0f * d;
            const float effIconSz = baseIconSz * tv.hoverScale;
            const float cx = (tr.left + tr.right) * 0.5f;
            const float cy = tr.top + 6.0f * d + baseIconSz * 0.5f;
            const D2D1_RECT_F iconDst = D2D1::RectF(
                cx - effIconSz * 0.5f, cy - effIconSz * 0.5f,
                cx + effIconSz * 0.5f, cy + effIconSz * 0.5f);

            if (ID2D1Bitmap* bmp = folderGlass_.resolveBitmap(rt, bmpCache, rec)) {
                if (dc) {
                    dc->DrawBitmap(bmp, iconDst, op, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                } else {
                    rt->DrawBitmap(bmp, iconDst, op, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                }
            } else if (chipBg) {
                const RectF ph{ iconDst.left + 4.0f * d, iconDst.top + 4.0f * d,
                    iconDst.right - 4.0f * d, iconDst.bottom - 4.0f * d };
                if (auto pSq = glass_ui::buildSquirclePath(folderGlass_.d2dFactory(), ph, 13.0f * d, 1.60f, 3.8f)) {
                    rt->FillGeometry(pSq.Get(), chipBg.Get());
                }
            }

            if (texts.itemLabel && !rec.item.displayName.empty()) {
                const float txtTop = tr.top + 6.0f * d + baseIconSz + 4.0f * d;
                const D2D1_RECT_F txtRc = D2D1::RectF(tr.left + 3.0f * d, txtTop, tr.right - 3.0f * d, tr.bottom - 2.0f * d);
                if (darkWallpaper_ && iconShadow) {
                    const D2D1_RECT_F sRc = D2D1::RectF(txtRc.left, txtRc.top + 1.0f * d, txtRc.right, txtRc.bottom + 1.0f * d);
                    rt->DrawText(rec.item.displayName.c_str(), static_cast<UINT32>(rec.item.displayName.size()),
                        texts.itemLabel.Get(), sRc, iconShadow.Get());
                }
                rt->DrawText(rec.item.displayName.c_str(), static_cast<UINT32>(rec.item.displayName.size()),
                    texts.itemLabel.Get(), txtRc, textPri.Get());
            }
        }
    }
    rt->PopAxisAlignedClip();

    if (snap.maxScrollPx > 1.0f && scrollB) {
        const float trackH = vp.height() - 8.0f * d;
        const float totalH = vp.height() + snap.maxScrollPx;
        const float thumbH = std::max(24.0f * d, trackH * (vp.height() / std::max(1.0f, totalH)));
        const float ratio = std::clamp(snap.scrollOffsetPx / snap.maxScrollPx, 0.0f, 1.0f);
        const float thumbY = vp.top + 4.0f * d + (trackH - thumbH) * ratio;
        const float thumbW = 4.0f * d;
        const float thumbX = offsetX + snap.folderRectScreen.width() - 9.0f * d;
        rt->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(thumbX, thumbY, thumbX + thumbW, thumbY + thumbH), thumbW * 0.5f, thumbW * 0.5f), scrollB.Get());
    }

    if (snap.toastAlpha > 0.02f && !snap.toastText.empty() && texts.toastText) {
        const float tw = std::min(snap.folderRectScreen.width() - 36.0f * d, 250.0f * d);
        const float th = 28.0f * d;
        const float tl = offsetX + (snap.folderRectScreen.width() - tw) * 0.5f;
        const float tt = offsetY + snap.folderRectScreen.height() - th - 12.0f * d;
        const RectF tRc{ tl, tt, tl + tw, tt + th };
        if (auto tSq = glass_ui::buildSquirclePath(folderGlass_.d2dFactory(), tRc, 14.0f * d, 1.55f, 3.8f)) {
            ComPtr<ID2D1SolidColorBrush> tBg, tRim, tFg;
            rt->CreateSolidColorBrush(glass_ui::rgbaF(20, 140, 78, 0.88f * snap.toastAlpha * op), &tBg);
            rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.65f * snap.toastAlpha * op), &tRim);
            rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.98f * snap.toastAlpha * op), &tFg);
            if (tBg) rt->FillGeometry(tSq.Get(), tBg.Get());
            if (tRim) rt->DrawGeometry(tSq.Get(), tRim.Get(), 0.95f * d);
            if (tFg) {
                rt->DrawText(snap.toastText.c_str(), static_cast<UINT32>(snap.toastText.size()),
                    texts.toastText.Get(), glass_ui::toD2Rect(tRc), tFg.Get());
            }
        }
    }
}

void RightDockOverlay::renderFolderUiTexture(const core::RightDockSnapshot& snap) {
    const float d = dpiScale_;
    if (!folderGlass_.ensureTexts(d)) return;
    auto* rt = folderGlass_.beginUiDraw();
    if (!rt) return;

    drawFolderUiContents(rt, rt, folderGlass_.gpuBmpCache(), snap, 0.0f, 0.0f, 1.0f);

    folderGlass_.endUiDraw();
    folderUiDirty_ = false;
}

void RightDockOverlay::renderFolderFrame(const core::RightDockSnapshot& snap, PreviewPixels* outTestPixels) {
    if (!folderGlass_.initialized()) return;
    if (!snap.folderVisible && !outTestPixels) return;

    const float fw = snap.folderRectScreen.width();
    const float fh = snap.folderRectScreen.height();
    const auto& cfg = controller_.config();

    if (folderGlass_.isGpuActive()) {
        if (folderUiDirty_) renderFolderUiTexture(snap);
        LiquidGlassFrameParams params{};
        params.anchorX = outTestPixels ? folderAnchorXInWin_ : (folderAnchorXInWin_ + snap.folderTranslateX);
        params.anchorY = folderAnchorYInWin_;
        params.centerFromAnchorX = -fw * 0.5f;
        params.centerFromAnchorY = 0.0f;
        params.cardWidth = fw;
        params.cardHeight = fh;
        params.scaleX = outTestPixels ? 1.0f : snap.folderScaleX;
        params.scaleY = outTestPixels ? 1.0f : snap.folderScaleY;
        params.cornerRadiusPx = snap.folderCornerRadPx;
        params.smoothRatio = cfg.folderSmoothRatio;
        params.squircleExp = cfg.folderExponent;
        params.opacity = outTestPixels ? 1.0f : snap.folderOpacity;
        params.archPx = outTestPixels ? 0.0f : snap.folderArchPx;
        params.fluidEnergy = outTestPixels ? 0.0f : snap.folderFluidEnergy;
        params.phaseTimeSec = snap.phaseTimeSec;
        params.meniscusAxis = GlassMeniscusAxis::LeftSideDome;
        params.darkTheme = darkWallpaper_;
        params.cursorLocalX = snap.cursorLocalX;
        params.cursorLocalY = snap.cursorLocalY;
        params.cursorGlintAlpha = snap.cursorGlintAlpha;
        params.dpiScale = dpiScale_;
        folderGlass_.render(params, outTestPixels);
        return;
    }

    const int dibW = std::max(1, folderWinW_);
    const int dibH = std::max(1, folderWinH_);
    if (!folderGlass_.ensureDibSurface(fallbackFolder_, dibW, dibH) || !folderGlass_.ensureTexts(dpiScale_)) return;
    auto* rt = fallbackFolder_.rt.Get();
    const RectF cardLocal{
        folderAnchorXInWin_ - fw + (outTestPixels ? 0.0f : snap.folderTranslateX),
        folderAnchorYInWin_ - fh * 0.5f,
        folderAnchorXInWin_ + (outTestPixels ? 0.0f : snap.folderTranslateX),
        folderAnchorYInWin_ + fh * 0.5f,
    };
    auto sq = glass_ui::buildSquirclePath(folderGlass_.d2dFactory(), cardLocal,
        snap.folderCornerRadPx, cfg.folderSmoothRatio, cfg.folderExponent);
    if (!sq) return;
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    ComPtr<ID2D1SolidColorBrush> bg, rim;
    const float op = outTestPixels ? 1.0f : snap.folderOpacity;
    rt->CreateSolidColorBrush(
        darkWallpaper_ ? glass_ui::rgbaF(26, 28, 36, 0.88f * op) : glass_ui::rgbaF(246, 248, 252, 0.92f * op), &bg);
    rt->CreateSolidColorBrush(
        darkWallpaper_ ? glass_ui::rgbaF(255, 255, 255, 0.56f * op) : glass_ui::rgbaF(255, 255, 255, 0.86f * op), &rim);
    if (bg) rt->FillGeometry(sq.Get(), bg.Get());
    if (rim) rt->DrawGeometry(sq.Get(), rim.Get(), 1.3f * dpiScale_);
    drawFolderUiContents(rt, nullptr, fallbackFolder_.bmpCache, snap, cardLocal.left, cardLocal.top, op);
    rt->EndDraw();
    fallbackFolder_.copyToDibBits();

    if (outTestPixels) {
        outTestPixels->width = static_cast<uint32_t>(dibW);
        outTestPixels->height = static_cast<uint32_t>(dibH);
        const size_t bytes = static_cast<size_t>(dibW) * static_cast<size_t>(dibH) * 4u;
        outTestPixels->bgra.resize(bytes);
        if (fallbackFolder_.bits) std::memcpy(outTestPixels->bgra.data(), fallbackFolder_.bits, bytes);
        return;
    }
    if (folderHwnd_) {
        POINT srcPt{ 0, 0 };
        SIZE sz{ dibW, dibH };
        BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        UpdateLayeredWindow(folderHwnd_, nullptr, nullptr, &sz, fallbackFolder_.memDc, &srcPt, 0, &bf, ULW_ALPHA);
    }
}

bool RightDockOverlay::renderFolderSheetToPixelsForTest(PreviewPixels& outPixels) {
    const auto snap = controller_.buildSnapshot();
    renderFolderFrame(snap, &outPixels);
    return !outPixels.bgra.empty();
}

void RightDockOverlay::renderWeChatZoomFrame(const core::RightDockSnapshot& snap) {
    if (!wechatZoomHwnd_ || !zoomGlass_.initialized() || !snap.wechatZoomLayerVisible) return;

    const float curCx = 0.5f * (snap.wechatCurrentRectScreen.left + snap.wechatCurrentRectScreen.right) -
        static_cast<float>(zoomWinX_);
    const float curCy = 0.5f * (snap.wechatCurrentRectScreen.top + snap.wechatCurrentRectScreen.bottom) -
        static_cast<float>(zoomWinY_);
    const float baseW = std::max(40.0f, snap.wechatDockRectScreen.width());
    const float baseH = std::max(40.0f, snap.wechatDockRectScreen.height());
    const float sx = std::max(0.08f, snap.wechatCurrentRectScreen.width() / baseW);
    const float sy = std::max(0.08f, snap.wechatCurrentRectScreen.height() / baseH);

    if (zoomGlass_.isGpuActive()) {
        zoomGlass_.ensureUiTextureSize(static_cast<int>(std::lround(baseW)), static_cast<int>(std::lround(baseH)));
        if (!wcFrameSrv_) {
            zoomUiCleared_ = false;
            if (auto* rt = zoomGlass_.beginUiDraw()) {
                const float badgeSz = 96.0f * dpiScale_;
                const RectF bRc{ (baseW - badgeSz) * 0.5f, (baseH - badgeSz) * 0.5f,
                    (baseW + badgeSz) * 0.5f, (baseH + badgeSz) * 0.5f };
                glass_ui::drawVectorWeChatBadge(rt, zoomGlass_.d2dFactory(), bRc, dpiScale_ * 1.4f, true);
                zoomGlass_.endUiDraw();
            }
        } else if (!zoomUiCleared_) {
            if (zoomGlass_.beginUiDraw()) zoomGlass_.endUiDraw();
            zoomUiCleared_ = true;
        }
        LiquidGlassFrameParams params{};
        params.anchorX = curCx;
        params.anchorY = curCy;
        params.cardWidth = baseW;
        params.cardHeight = baseH;
        params.scaleX = sx;
        params.scaleY = sy;
        params.cornerRadiusPx = 26.0f * dpiScale_;
        params.smoothRatio = 1.60f;
        params.squircleExp = 3.8f;
        params.opacity = snap.wechatOpacity;
        params.meniscusAxis = GlassMeniscusAxis::Calm;
        params.darkTheme = darkWallpaper_;
        params.dpiScale = dpiScale_;
        params.bevelWidthDip = 26.0f;
        params.refractOffsetDip = 24.0f;
        params.fgContentSrv = wcFrameSrv_.Get();
        params.fgContentAlpha = wcFrameSrv_ ? 0.96f : 0.0f;
        zoomGlass_.render(params);
    }
}

void RightDockOverlay::renderTooltipPreview(const core::RightDockSnapshot& snap) {
    if (!previewHwnd_ || !folderGlass_.initialized()) return;
    const bool showTip = (snap.hoveredPill != core::RightPillHit::None) && !menuOpen_ && !snap.fullscreenHidden;
    if (!showTip) {
        if (lastPreviewShown_) {
            lastPreviewShown_ = false;
            ShowWindow(previewHwnd_, SW_HIDE);
        }
        return;
    }

    const float d = dpiScale_;
    if (!folderGlass_.ensureTexts(d)) return;
    std::wstring label;
    RectF btnRef = snap.folderBtnLocal;
    if (snap.hoveredPill == core::RightPillHit::WeChat) {
        btnRef = snap.wechatBtnLocal;
        label = (snap.wechatState == core::RightWeChatAnimState::Expanded)
            ? L"微信 · 点击缩放收起"
            : L"微信 · 点击缩放展开到右侧";
    } else if (snap.hoveredPill == core::RightPillHit::Folder) {
        btnRef = snap.folderBtnLocal;
        label = L"隔空传送 · " + std::to_wstring(folderBridge_.records().size()) + L" 项素材";
    } else if (snap.hoveredPill == core::RightPillHit::Shortcut &&
               snap.hoveredShortcutIndex >= 0 &&
               static_cast<size_t>(snap.hoveredShortcutIndex) < snap.shortcuts.size() &&
               static_cast<size_t>(snap.hoveredShortcutIndex) < snap.shortcutBtnsLocal.size()) {
        const size_t idx = static_cast<size_t>(snap.hoveredShortcutIndex);
        btnRef = snap.shortcutBtnsLocal[idx];
        label = snap.shortcuts[idx].displayName + L" · 点击置前 / 打开";
    } else {
        if (lastPreviewShown_) {
            lastPreviewShown_ = false;
            ShowWindow(previewHwnd_, SW_HIDE);
        }
        return;
    }

    const int tw = static_cast<int>(std::lround(std::clamp(120.0f + static_cast<float>(label.size()) * 9.5f, 168.0f, 260.0f) * d));
    const int th = static_cast<int>(std::lround(32.0f * d));
    const int px = static_cast<int>(std::lround(snap.pillBarRectScreen.left - 8.0f * d - static_cast<float>(tw)));
    const int py = static_cast<int>(std::lround(snap.pillBarRectScreen.top + 0.5f * (btnRef.top + btnRef.bottom) - static_cast<float>(th) * 0.5f));
    const size_t itemCnt = folderBridge_.records().size();
    if (lastPreviewShown_ &&
        lastTipPill_ == snap.hoveredPill &&
        lastTipShortcutIdx_ == snap.hoveredShortcutIndex &&
        lastTipWeChatState_ == snap.wechatState &&
        lastTipItemCount_ == itemCnt &&
        lastTipDark_ == darkWallpaper_ &&
        lastTipX_ == px && lastTipY_ == py &&
        lastTipLabel_ == label) {
        return;
    }

    if (!folderGlass_.ensureDibSurface(previewTip_, tw, th)) return;
    SetWindowPos(previewHwnd_, HWND_TOPMOST, px, py, tw, th, SWP_NOACTIVATE);

    auto* rt = previewTip_.rt.Get();
    const RectF rc{ 1.0f * d, 1.0f * d, static_cast<float>(tw) - 1.0f * d, static_cast<float>(th) - 1.0f * d };
    auto sq = glass_ui::buildSquirclePath(folderGlass_.d2dFactory(), rc, 12.0f * d, 1.58f, 3.8f);
    if (!sq) return;
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    ComPtr<ID2D1SolidColorBrush> bg, rim, topRim, fg;
    rt->CreateSolidColorBrush(
        darkWallpaper_ ? glass_ui::rgbaF(26, 30, 42, 0.78f) : glass_ui::rgbaF(248, 250, 254, 0.88f), &bg);
    rt->CreateSolidColorBrush(
        darkWallpaper_ ? glass_ui::rgbaF(255, 255, 255, 0.44f) : glass_ui::rgbaF(255, 255, 255, 0.90f), &rim);
    rt->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.72f), &topRim);
    rt->CreateSolidColorBrush(
        darkWallpaper_ ? glass_ui::rgbaF(252, 253, 255, 0.98f) : glass_ui::rgbaF(18, 20, 26, 0.96f), &fg);
    if (bg) rt->FillGeometry(sq.Get(), bg.Get());
    if (rim) rt->DrawGeometry(sq.Get(), rim.Get(), 0.95f * d);
    if (topRim && rc.width() > 24.0f * d) {
        rt->DrawLine(
            D2D1::Point2F(rc.left + 10.0f * d, rc.top + 0.9f),
            D2D1::Point2F(rc.right - 10.0f * d, rc.top + 0.9f),
            topRim.Get(), 0.85f * d, folderGlass_.roundStroke());
    }
    if (folderGlass_.texts().toastText && fg) {
        rt->DrawText(label.c_str(), static_cast<UINT32>(label.size()),
            folderGlass_.texts().toastText.Get(), glass_ui::toD2Rect(rc), fg.Get());
    }
    rt->EndDraw();
    previewTip_.copyToDibBits();

    POINT srcPt{ 0, 0 };
    SIZE sz{ tw, th };
    BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UpdateLayeredWindow(previewHwnd_, nullptr, nullptr, &sz, previewTip_.memDc, &srcPt, 0, &bf, ULW_ALPHA);
    if (!lastPreviewShown_) {
        lastPreviewShown_ = true;
        ShowWindow(previewHwnd_, SW_SHOWNOACTIVATE);
    }
    lastTipPill_ = snap.hoveredPill;
    lastTipShortcutIdx_ = snap.hoveredShortcutIndex;
    lastTipWeChatState_ = snap.wechatState;
    lastTipItemCount_ = itemCnt;
    lastTipDark_ = darkWallpaper_;
    lastTipLabel_ = std::move(label);
    lastTipX_ = px;
    lastTipY_ = py;
}

void RightDockOverlay::syncVisibility(const core::RightDockSnapshot& snap) {
    if (pillHwnd_) {
        const bool want = controller_.config().enabled && !snap.fullscreenHidden;
        if (want != lastPillShown_) {
            lastPillShown_ = want;
            ShowWindow(pillHwnd_, want ? SW_SHOWNOACTIVATE : SW_HIDE);
        }
    }
    if (folderHwnd_) {
        const bool want = snap.folderVisible && !snap.fullscreenHidden;
        if (want != lastFolderShown_) {
            lastFolderShown_ = want;
            ShowWindow(folderHwnd_, want ? SW_SHOWNOACTIVATE : SW_HIDE);
        }
        syncFolderLiveBackdrop(want && controller_.config().enabled);
    }
    if (wechatZoomHwnd_) {
        const bool want = snap.wechatZoomLayerVisible && !snap.fullscreenHidden;
        if (want != lastZoomShown_) {
            lastZoomShown_ = want;
            ShowWindow(wechatZoomHwnd_, want ? SW_SHOWNOACTIVATE : SW_HIDE);
        }
    }
    if (snap.fullscreenHidden) {
        if (wechatTargetHwnd_ && IsWindow(wechatTargetHwnd_) && IsWindowVisible(wechatTargetHwnd_)) {
            ShowWindow(wechatTargetHwnd_, SW_HIDE);
            wechatHiddenForFullscreen_ = wechatTargetHwnd_;
        }
    } else if (wechatHiddenForFullscreen_) {
        if (IsWindow(wechatHiddenForFullscreen_) && !IsWindowVisible(wechatHiddenForFullscreen_)) {
            if (snap.wechatState == core::RightWeChatAnimState::Expanded) {
                ShowWindow(wechatHiddenForFullscreen_, SW_SHOWNOACTIVATE);
                applyWeChatDockedWindow(snap);
            } else {
                // Never strand WeChat SW_HIDE if dock was collapsed/disabled during fullscreen.
                ShowWindow(wechatHiddenForFullscreen_, SW_SHOWNOACTIVATE);
            }
        }
        wechatHiddenForFullscreen_ = nullptr;
    }
    renderTooltipPreview(snap);
}

HWND RightDockOverlay::findWeChatMainWindow() const {
    if (testIsolateExternal_) return nullptr;
    if (wechatHiddenByUs_ && isHwndWeChatProcess(wechatHiddenByUs_)) return wechatHiddenByUs_;
    if (wechatHiddenForFullscreen_ && isHwndWeChatProcess(wechatHiddenForFullscreen_)) return wechatHiddenForFullscreen_;
    if (wechatTargetHwnd_ && isHwndWeChatProcess(wechatTargetHwnd_) &&
        (IsWindowVisible(wechatTargetHwnd_) || IsIconic(wechatTargetHwnd_))) {
        return wechatTargetHwnd_;
    }
    if (HWND fast = FindWindowW(L"WeChatMainWndForPC", nullptr)) {
        if (IsWindowVisible(fast) || IsIconic(fast)) return fast;
    }

    struct Search {
        HWND best = nullptr;
        int bestArea = 0;
    } ctx{};

    EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        if (!hw || !IsWindow(hw)) return TRUE;
        // Cheap geometry/style checks BEFORE OpenProcess + QueryFullProcessImageNameW
        const bool vis = IsWindowVisible(hw) != FALSE;
        const bool iconic = IsIconic(hw) != FALSE;
        if (!vis && !iconic) return TRUE;

        const LONG_PTR ex = GetWindowLongPtrW(hw, GWL_EXSTYLE);
        if ((ex & WS_EX_TOOLWINDOW) != 0) return TRUE;

        RECT rc{};
        if (!iconic) {
            if (!GetWindowRect(hw, &rc)) return TRUE;
            if ((rc.right - rc.left) < 220 || (rc.bottom - rc.top) < 220) return TRUE;
        }

        DWORD pid = 0;
        GetWindowThreadProcessId(hw, &pid);
        const std::wstring leaf = lowerFileLeaf(queryProcessImagePath(pid));
        if (!isWeChatExecutablePath(leaf)) return TRUE;

        auto* s = reinterpret_cast<Search*>(lp);
        const int area = iconic ? (400 * 500) : ((rc.right - rc.left) * (rc.bottom - rc.top));
        if (area > s->bestArea) {
            s->bestArea = area;
            s->best = hw;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    return ctx.best;
}

bool RightDockOverlay::captureWindowToZoomSrv(HWND targetHwnd) {
    if (!targetHwnd || !IsWindow(targetHwnd)) return false;
    zoomGlass_.recoverIfDeviceLost();
    if (!zoomGlass_.hasGpuPipeline() || !zoomGlass_.d3dDevice()) return false;
    RECT rc{};
    if (!GetWindowRect(targetHwnd, &rc)) return false;
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w < 64 || h < 64 || w > 4096 || h > 4096) return false;

    auto* dev = zoomGlass_.d3dDevice();
    ComPtr<ID3D11DeviceContext> ctx;
    dev->GetImmediateContext(&ctx);
    if (!ctx) return false;

    bool uploaded = false;
    if (HDC screenDc = GetDC(nullptr)) {
        if (HDC memDc = CreateCompatibleDC(screenDc)) {
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = w;
            bi.bmiHeader.biHeight = -h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            if (HBITMAP hbm = CreateDIBSection(screenDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0); hbm && bits) {
                HGDIOBJ old = SelectObject(memDc, hbm);
                auto hasVisiblePixels = [](const uint8_t* p, size_t totalBytes) noexcept {
                    for (size_t i = 0; i + 3 < totalBytes; i += 64) {
                        if ((p[i] | p[i + 1] | p[i + 2]) > 8) return true;
                    }
                    return false;
                };
                auto* bytes = static_cast<uint8_t*>(bits);
                const size_t totalBytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
                bool got = false;
                if (PrintWindow(targetHwnd, memDc, PW_RENDERFULLCONTENT)) {
                    got = hasVisiblePixels(bytes, totalBytes);
                }
                if (!got) {
                    std::memset(bytes, 0, totalBytes);
                    if (PrintWindow(targetHwnd, memDc, 0)) {
                        got = hasVisiblePixels(bytes, totalBytes);
                    }
                }
                if (got) {
                    if (true) {
                        for (size_t i = 3; i < totalBytes; i += 4) bytes[i] = 255;
                        bool texReady = (wcFrameTex_ != nullptr && wcFrameW_ == w && wcFrameH_ == h);
                        if (texReady) {
                            ComPtr<ID3D11Device> texDev;
                            wcFrameTex_->GetDevice(&texDev);
                            if (texDev.Get() != dev) {
                                texReady = false;
                            }
                        }
                        if (!texReady) {
                            wcFrameSrv_.Reset();
                            wcFrameTex_.Reset();
                            D3D11_TEXTURE2D_DESC td{};
                            td.Width = static_cast<UINT>(w);
                            td.Height = static_cast<UINT>(h);
                            td.MipLevels = 1;
                            td.ArraySize = 1;
                            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                            td.SampleDesc.Count = 1;
                            td.Usage = D3D11_USAGE_DEFAULT;
                            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                            if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &wcFrameTex_)) &&
                                SUCCEEDED(dev->CreateShaderResourceView(wcFrameTex_.Get(), nullptr, &wcFrameSrv_))) {
                                wcFrameW_ = w;
                                wcFrameH_ = h;
                                texReady = true;
                            } else {
                                wcFrameSrv_.Reset();
                                wcFrameTex_.Reset();
                                wcFrameW_ = wcFrameH_ = 0;
                            }
                        }
                        if (texReady) {
                            ctx->UpdateSubresource(wcFrameTex_.Get(), 0, nullptr, bytes, static_cast<UINT>(w) * 4u, 0);
                            uploaded = true;
                        }
                    }
                }
                SelectObject(memDc, old);
                DeleteObject(hbm);
            }
            DeleteDC(memDc);
        }
        ReleaseDC(nullptr, screenDc);
    }
    return uploaded;
}

void RightDockOverlay::launchOrWakeWeChat() {
    if (testIsolateExternal_) return;
    if (HWND hw = findWeChatMainWindow()) {
        wechatTargetHwnd_ = hw;
        controller_.setWeChatRunning(true);
        if (IsWindowVisible(hw) && !IsIconic(hw)) captureWindowToZoomSrv(hw);
        controller_.markWeChatLiveWindowReady(true);
        return;
    }

    const std::wstring exe = findWeChatExeOnDisk();
    if (!exe.empty()) {
        // WeChat hidden in its own tray (or not running): re-running Weixin.exe wakes it. ShellExecute /
        // Explorer ShellDispatch can block for ~0.5s, so launch off the UI thread; onAnimTick's
        // waitingWeChatUntilMs_ poll picks the window up when it appears.
        std::thread([exe]() {
            const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            win::safe::shellExecuteDeElevated(exe, {}, {}, L"open", SW_SHOWNORMAL);
            if (SUCCEEDED(hrCom)) CoUninitialize();
        }).detach();
        waitingWeChatUntilMs_ = currentClockMs() + 4500.0;
    }
}

void RightDockOverlay::applyWeChatDockedWindow(const core::RightDockSnapshot& snap) {
    if (testIsolateExternal_) return;
    HWND hw = (wechatTargetHwnd_ && IsWindow(wechatTargetHwnd_)) ? wechatTargetHwnd_ : findWeChatMainWindow();
    if (!hw) return;
    wechatTargetHwnd_ = hw;
    wechatHiddenByUs_ = nullptr;
    if (IsIconic(hw) || IsZoomed(hw)) {
        ShowWindow(hw, SW_RESTORE);
    }
    const int x = static_cast<int>(std::lround(snap.wechatDockRectScreen.left));
    const int y = static_cast<int>(std::lround(snap.wechatDockRectScreen.top));
    const int w = static_cast<int>(std::lround(snap.wechatDockRectScreen.width()));
    const int h = static_cast<int>(std::lround(snap.wechatDockRectScreen.height()));
    // Move/size first while still hidden, then show via ShowWindow so WeChat receives WM_SHOWWINDOW(TRUE).
    // SetWindowPos(SWP_SHOWWINDOW) alone never sends it after our SW_HIDE, and WeChat then keeps treating its main
    // window as "hidden to tray" and silently refuses files dragged in from Explorer.
    SetWindowPos(hw, HWND_TOP, x, y, w, h, SWP_NOACTIVATE);
    if (!IsWindowVisible(hw)) {
        ShowWindow(hw, SW_SHOWNOACTIVATE);
        SetWindowPos(hw, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    controller_.markWeChatLiveWindowReady(true);
}

void RightDockOverlay::hideWeChatForCollapse() {
    if (testIsolateExternal_) return;
    HWND hw = (wechatTargetHwnd_ && IsWindow(wechatTargetHwnd_)) ? wechatTargetHwnd_ : findWeChatMainWindow();
    if (hw && IsWindow(hw)) {
        captureWindowToZoomSrv(hw);
        ShowWindow(hw, SW_HIDE);
        wechatHiddenByUs_ = hw;
        wechatTargetHwnd_ = hw;
    }
    controller_.markWeChatLiveWindowReady(false);
}

void RightDockOverlay::restoreHiddenWeChatOnExit() {
    if (wechatHiddenByUs_ && IsWindow(wechatHiddenByUs_) && !IsWindowVisible(wechatHiddenByUs_)) {
        ShowWindow(wechatHiddenByUs_, SW_SHOWNOACTIVATE);
    }
    wechatHiddenByUs_ = nullptr;
    if (wechatHiddenForFullscreen_ && IsWindow(wechatHiddenForFullscreen_) && !IsWindowVisible(wechatHiddenForFullscreen_)) {
        ShowWindow(wechatHiddenForFullscreen_, SW_SHOWNOACTIVATE);
    }
    wechatHiddenForFullscreen_ = nullptr;
}

void RightDockOverlay::onAnimTick(double nowMs) {
    const auto prevSnap = controller_.buildSnapshot();
    const bool prevAnim = controller_.isAnimating();
    const bool hadGlintDirty = folderGlintDirty_;
    folderGlintDirty_ = false;

    bool wechatBecameReady = false;
    bool wechatTimedOut = false;
    if (waitingWeChatUntilMs_ > 0.0 && (nowMs - lastWeChatLaunchCheckMs_ >= 240.0 || nowMs >= waitingWeChatUntilMs_)) {
        lastWeChatLaunchCheckMs_ = nowMs;
        if (HWND hw = findWeChatMainWindow()) {
            waitingWeChatUntilMs_ = -1.0;
            wechatTargetHwnd_ = hw;
            controller_.setWeChatRunning(true);
            controller_.markWeChatLiveWindowReady(true);
            captureWindowToZoomSrv(hw);
            pillUiDirty_ = true;
            wechatBecameReady = true;
        } else if (nowMs >= waitingWeChatUntilMs_) {
            waitingWeChatUntilMs_ = -1.0;
            wechatTimedOut = true;
            controller_.markWeChatLiveWindowReady(false);
            if (controller_.isWeChatExpandedOrAnimating()) {
                controller_.setWeChatOpen(false, nowMs);
            }
            pillUiDirty_ = true;
        }
    }

    const bool changed = controller_.tick(nowMs);
    syncPacer(nowMs);
    if (!changed && !prevAnim && !hadGlintDirty && !wechatBecameReady && !wechatTimedOut) return;

    const auto snap = controller_.buildSnapshot();
    if (std::fabs(snap.dragDropHighlightAlpha - prevSnap.dragDropHighlightAlpha) > 0.01f ||
        snap.dragDropHovered != prevSnap.dragDropHovered ||
        snap.shortcuts.size() != prevSnap.shortcuts.size() ||
        snap.hoveredPill != prevSnap.hoveredPill ||
        snap.hoveredShortcutIndex != prevSnap.hoveredShortcutIndex ||
        snap.wechatState != prevSnap.wechatState ||
        snap.folderState != prevSnap.folderState) {
        pillUiDirty_ = true;
    }
    if (std::fabs(snap.scrollOffsetPx - prevSnap.scrollOffsetPx) > 0.1f ||
        snap.hoveredFolderBtn != prevSnap.hoveredFolderBtn ||
        snap.hoveredTileIndex != prevSnap.hoveredTileIndex ||
        std::fabs(snap.toastAlpha - prevSnap.toastAlpha) > 0.01f) {
        folderUiDirty_ = true;
    } else if (snap.tiles.size() == prevSnap.tiles.size()) {
        for (size_t i = 0; i < snap.tiles.size(); ++i) {
            if (std::fabs(snap.tiles[i].hoverAlpha - prevSnap.tiles[i].hoverAlpha) > 0.004f) {
                folderUiDirty_ = true;
                break;
            }
        }
    }

    if (snap.wechatState == core::RightWeChatAnimState::Expanded &&
        (prevSnap.wechatState != core::RightWeChatAnimState::Expanded || wechatBecameReady)) {
        applyWeChatDockedWindow(snap);
    }

    renderPillFrame(snap);
    renderFolderFrame(snap);
    renderWeChatZoomFrame(snap);
    syncVisibility(snap);
    if (wechatTimedOut && callbacks_.onExpandedStateChanged) {
        callbacks_.onExpandedStateChanged();
    }
}

void RightDockOverlay::showFolderItemContextMenu(int itemIndex, int screenX, int screenY) {
    const auto& recs = folderBridge_.records();
    if (itemIndex < 0 || static_cast<size_t>(itemIndex) >= recs.size() || !folderHwnd_) return;
    const auto item = recs[static_cast<size_t>(itemIndex)].item;

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    constexpr UINT kCmdCopy = 4301;
    constexpr UINT kCmdOpen = 4302;
    constexpr UINT kCmdReveal = 4303;
    constexpr UINT kCmdRefresh = 4304;
    constexpr UINT kCmdClose = 4305;
    AppendMenuW(menu, MF_STRING, kCmdCopy, L"复制给 Agent（Ctrl+V 直接粘贴）");
    AppendMenuW(menu, MF_STRING, kCmdOpen, L"打开文件");
    AppendMenuW(menu, MF_STRING, kCmdReveal, L"在资源管理器中显示");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdRefresh, L"刷新素材列表");
    AppendMenuW(menu, MF_STRING, kCmdClose, L"收起右侧文件夹");

    menuOpen_ = true;
    SetForegroundWindow(folderHwnd_);
    const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(
        menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_TOPALIGN, screenX, screenY, folderHwnd_, nullptr));
    menuOpen_ = false;
    PostMessageW(folderHwnd_, WM_NULL, 0, 0);
    DestroyMenu(menu);

    if (cmd == kCmdCopy) {
        bool hasBmp = false;
        if (copyFileAndImageToClipboard(item.parsingPath, hasBmp, folderHwnd_)) {
            const double nowMs = currentClockMs();
            controller_.triggerCopyToast(hasBmp ? L"✓ 已复制图片与文件，可 Ctrl+V" : L"✓ 已复制文件，可 Ctrl+V", nowMs);
            syncPacer(nowMs);
            folderUiDirty_ = true;
            renderFolderFrame(controller_.buildSnapshot());
        }
    } else if (cmd == kCmdOpen) {
        DesktopItemsBridge::openItem(item);
    } else if (cmd == kCmdReveal) {
        DesktopItemsBridge::revealInExplorer(item);
    } else if (cmd == kCmdRefresh) {
        requestFolderRefresh();
    } else if (cmd == kCmdClose) {
        const double nowMs = currentClockMs();
        controller_.setFolderOpen(false, nowMs);
        syncPacer(nowMs);
        const auto snap = controller_.buildSnapshot();
        renderFolderFrame(snap);
        syncVisibility(snap);
        if (callbacks_.onExpandedStateChanged) callbacks_.onExpandedStateChanged();
    }
}

LRESULT CALLBACK RightDockOverlay::pillWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    auto* self = reinterpret_cast<RightDockOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return self ? self->handlePillMessage(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK RightDockOverlay::folderWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    auto* self = reinterpret_cast<RightDockOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return self ? self->handleFolderMessage(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK RightDockOverlay::wechatZoomWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    auto* self = reinterpret_cast<RightDockOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return self ? self->handleWeChatZoomMessage(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK RightDockOverlay::previewWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void RightDockOverlay::showShortcutContextMenu(int shortcutIndex, int screenX, int screenY) {
    const auto& shortcuts = controller_.pinnedShortcuts();
    if (shortcutIndex < 0 || static_cast<size_t>(shortcutIndex) >= shortcuts.size() || !pillHwnd_) return;
    const auto sc = shortcuts[static_cast<size_t>(shortcutIndex)];

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    constexpr UINT kCmdOpen = 4401;
    constexpr UINT kCmdRemove = 4402;
    const std::wstring openLbl = L"打开 / 置前 " + sc.displayName;
    AppendMenuW(menu, MF_STRING, kCmdOpen, openLbl.c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdRemove, L"从右侧快捷栏移除");

    menuOpen_ = true;
    SetForegroundWindow(pillHwnd_);
    const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(
        menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_TOPALIGN, screenX, screenY, pillHwnd_, nullptr));
    menuOpen_ = false;
    PostMessageW(pillHwnd_, WM_NULL, 0, 0);
    DestroyMenu(menu);

    if (cmd == kCmdOpen) {
        if (callbacks_.onActivateShortcut) callbacks_.onActivateShortcut(sc);
    } else if (cmd == kCmdRemove) {
        const auto& curShortcuts = controller_.pinnedShortcuts();
        size_t removeIdx = curShortcuts.size();
        for (size_t i = 0; i < curShortcuts.size(); ++i) {
            if ((!sc.id.empty() && curShortcuts[i].id == sc.id) ||
                (sc.id.empty() && curShortcuts[i].exePath == sc.exePath)) {
                removeIdx = i;
                break;
            }
        }
        if (removeIdx < curShortcuts.size() && controller_.removeShortcutAt(removeIdx)) {
            pillUiDirty_ = true;
            ensureLayoutsAndBackdrops(false, false);
            const auto snap = controller_.buildSnapshot();
            renderPillFrame(snap);
            syncVisibility(snap);
            if (callbacks_.onPinnedShortcutsChanged) {
                callbacks_.onPinnedShortcutsChanged(controller_.pinnedShortcuts());
            }
        }
    }
}

LRESULT RightDockOverlay::handlePillMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto screenToPillLocal = [&](int sx, int sy) -> std::pair<float, float> {
        const auto s = controller_.pillBarRectScreen();
        return { static_cast<float>(sx) - s.left, static_cast<float>(sy) - s.top };
    };
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST: {
        const auto snap = controller_.buildSnapshot();
        if (!controller_.config().enabled || snap.fullscreenHidden) {
            return HTTRANSPARENT;
        }
        const float lx = static_cast<float>(GET_X_LPARAM(lp)) - snap.pillBarRectScreen.left;
        const float ly = static_cast<float>(GET_Y_LPARAM(lp)) - snap.pillBarRectScreen.top;
        auto hitIn = [&](const RectF& rc) noexcept {
            return lx >= rc.left && lx < rc.right && ly >= rc.top && ly < rc.bottom;
        };
        if (hitIn(snap.wechatBtnLocal) || hitIn(snap.folderBtnLocal)) return HTCLIENT;
        for (const auto& scRc : snap.shortcutBtnsLocal) {
            if (hitIn(scRc)) return HTCLIENT;
        }
        return HTTRANSPARENT;
    }
    case WM_TIMER:
        if (wp == kTimerWeChatPoll) {
            if (!controller_.config().enabled || controller_.isFullscreenHidden() || testIsolateExternal_) {
                return 0;
            }
            if (wechatHiddenByUs_ && (!isHwndWeChatProcess(wechatHiddenByUs_) || IsWindowVisible(wechatHiddenByUs_))) {
                wechatHiddenByUs_ = nullptr;
            }
            const auto preSnap = controller_.buildSnapshot();
            if (preSnap.wechatState == core::RightWeChatAnimState::Expanded && waitingWeChatUntilMs_ <= 0.0) {
                const bool targetAliveVisible = wechatTargetHwnd_ && isHwndWeChatProcess(wechatTargetHwnd_) &&
                    (IsWindowVisible(wechatTargetHwnd_) || IsIconic(wechatTargetHwnd_));
                if (!targetAliveVisible) {
                    wechatTargetHwnd_ = nullptr;
                    controller_.markWeChatLiveWindowReady(false);
                    const double nowMs = currentClockMs();
                    controller_.setWeChatOpen(false, nowMs);
                    syncPacer(nowMs);
                    pillUiDirty_ = true;
                    const auto snap = controller_.buildSnapshot();
                    renderPillFrame(snap);
                    renderWeChatZoomFrame(snap);
                    syncVisibility(snap);
                    if (callbacks_.onExpandedStateChanged) callbacks_.onExpandedStateChanged();
                }
            }
            const bool alive = (findWeChatMainWindow() != nullptr);
            if (alive != controller_.wechatRunning()) {
                controller_.setWeChatRunning(alive);
                pillUiDirty_ = true;
                renderPillFrame(controller_.buildSnapshot());
            }
            return 0;
        }
        break;
    case WM_MOUSEMOVE: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ClientToScreen(hwnd, &pt);
        const auto [lx, ly] = screenToPillLocal(pt.x, pt.y);
        const auto prevPill = controller_.hoveredPill();
        const int prevScIdx = controller_.hoveredShortcutIndex();
        const double nowMs = currentClockMs();
        controller_.onPillHoverLocal(lx, ly, nowMs);
        syncPacer(nowMs);
        if (controller_.hoveredPill() != prevPill || controller_.hoveredShortcutIndex() != prevScIdx) {
            pillUiDirty_ = true;
            const auto snap = controller_.buildSnapshot();
            renderPillFrame(snap);
            renderTooltipPreview(snap);
        }
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE: {
        pillPressed_ = false;
        const double nowMs = currentClockMs();
        controller_.clearPillHover(nowMs);
        syncPacer(nowMs);
        pillUiDirty_ = true;
        const auto snap = controller_.buildSnapshot();
        renderPillFrame(snap);
        renderTooltipPreview(snap);
        return 0;
    }
    case WM_LBUTTONDOWN:
        pillPressed_ = true;
        SetCapture(hwnd);
        return 0;
    case WM_CAPTURECHANGED:
        pillPressed_ = false;
        return 0;
    case WM_RBUTTONUP: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ClientToScreen(hwnd, &pt);
        const auto [lx, ly] = screenToPillLocal(pt.x, pt.y);
        const auto snap = controller_.buildSnapshot();
        for (size_t i = 0; i < snap.shortcutBtnsLocal.size(); ++i) {
            const auto& r = snap.shortcutBtnsLocal[i];
            if (lx >= r.left && lx < r.right && ly >= r.top && ly < r.bottom) {
                showShortcutContextMenu(static_cast<int>(i), pt.x, pt.y);
                break;
            }
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        const bool wasPressed = pillPressed_;
        pillPressed_ = false;
        if (GetCapture() == hwnd) ReleaseCapture();
        if (!wasPressed) return 0;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ClientToScreen(hwnd, &pt);
        const auto [lx, ly] = screenToPillLocal(pt.x, pt.y);
        const auto pre = controller_.buildSnapshot();
        const double nowMs = currentClockMs();
        double perfMark = perfdiag::enabled() ? perfdiag::nowMs() : 0.0;
        auto perfStep = [&](const char* what) {
            if (!perfdiag::enabled()) return;
            const double t = perfdiag::nowMs();
            if (t - perfMark > 2.0) perfdiag::logLine("dock click step %s %.1fms", what, t - perfMark);
            perfMark = t;
        };
        const auto res = controller_.onPillClickDetailLocal(lx, ly, nowMs);
        perfStep("controllerClick");
        if (res.hit == core::RightPillHit::Folder) {
            if (pre.wechatState != core::RightWeChatAnimState::Collapsed) {
                hideWeChatForCollapse();
            }
            if (!IsWindowVisible(folderHwnd_)) ensureLayoutsAndBackdrops(true, false, false);
        } else if (res.hit == core::RightPillHit::WeChat) {
            const bool wantExpand = (pre.wechatState == core::RightWeChatAnimState::Collapsed ||
                pre.wechatState == core::RightWeChatAnimState::Collapsing);
            if (wantExpand) {
                launchOrWakeWeChat();
            } else {
                hideWeChatForCollapse();
            }
            ensureLayoutsAndBackdrops(false, false, !IsWindowVisible(wechatZoomHwnd_));
        } else if (res.hit == core::RightPillHit::Shortcut &&
                   res.shortcutIndex >= 0 &&
                   static_cast<size_t>(res.shortcutIndex) < pre.shortcuts.size()) {
            if (callbacks_.onActivateShortcut) {
                callbacks_.onActivateShortcut(pre.shortcuts[static_cast<size_t>(res.shortcutIndex)]);
            }
        }
        perfStep("hitAction(layout/backdrop/wechat)");
        pillUiDirty_ = true;
        folderUiDirty_ = true;
        syncPacer(nowMs);
        const auto snap = controller_.buildSnapshot();
        renderPillFrame(snap);
        perfStep("renderPill");
        renderFolderFrame(snap);
        perfStep("renderFolder");
        renderWeChatZoomFrame(snap);
        perfStep("renderZoom");
        syncVisibility(snap);
        perfStep("syncVisibility");
        if (callbacks_.onExpandedStateChanged) callbacks_.onExpandedStateChanged();
        perfStep("onExpandedStateChanged");
        return 0;
    }
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT RightDockOverlay::handleFolderMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto screenToSheetLocal = [&](int sx, int sy) -> std::pair<float, float> {
        const auto snap = controller_.buildSnapshot();
        return {
            static_cast<float>(sx) - (snap.folderRectScreen.left + snap.folderTranslateX),
            static_cast<float>(sy) - snap.folderRectScreen.top,
        };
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
        const float left = snap.folderRectScreen.left + snap.folderTranslateX;
        const float right = snap.folderRectScreen.right + snap.folderTranslateX;
        if (!snap.folderVisible || snap.folderOpacity <= 0.02f ||
            fx < left || fx >= right ||
            fy < snap.folderRectScreen.top || fy >= snap.folderRectScreen.bottom) {
            return HTTRANSPARENT;
        }
        return HTCLIENT;
    }
    case kMsgFolderReady:
        applyPendingFolderItems();
        return 0;
    case kMsgAnimTick:
        pacer_.acknowledgeAnimTick();
        onAnimTick(currentClockMs());
        return 0;
    case kMsgDelayTick:
        pacer_.acknowledgeDelayTick();
        onAnimTick(currentClockMs());
        return 0;
    case kMsgFolderBackdropFrame: {
        const auto snap = controller_.buildSnapshot();
        if (snap.folderVisible && IsWindowVisible(hwnd) && folderGlass_.consumeLiveBackdropFrame()) {
            renderFolderFrame(snap);
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        if (menuOpen_) return 0;
        folderPressed_ = true;
        SetCapture(hwnd);
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ClientToScreen(hwnd, &pt);
        const auto [lx, ly] = screenToSheetLocal(pt.x, pt.y);
        dragCandidateIdx_ = controller_.hitTestFolderTileLocal(lx, ly);
        dragStartPt_ = pt;
        didStartDrag_ = false;
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (menuOpen_) return 0;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ClientToScreen(hwnd, &pt);

        if (dragCandidateIdx_ >= 0 && (wp & MK_LBUTTON) != 0) {
            const float dx = static_cast<float>(pt.x - dragStartPt_.x);
            const float dy = static_cast<float>(pt.y - dragStartPt_.y);
            if (std::hypot(dx, dy) >= 6.0f * dpiScale_) {
                const int idx = dragCandidateIdx_;
                dragCandidateIdx_ = -1;
                folderPressed_ = false;
                didStartDrag_ = true;
                if (GetCapture() == hwnd) ReleaseCapture();
                const auto& recs = folderBridge_.records();
                if (idx >= 0 && static_cast<size_t>(idx) < recs.size()) {
                    startOleFileDrag(recs[static_cast<size_t>(idx)].item.parsingPath);
                    POINT afterPt{};
                    if (GetCursorPos(&afterPt)) {
                        const auto [ax, ay] = screenToSheetLocal(afterPt.x, afterPt.y);
                        controller_.onFolderHoverLocal(ax, ay, currentClockMs());
                    }
                    folderUiDirty_ = true;
                    renderFolderFrame(controller_.buildSnapshot());
                }
                return 0;
            }
        }

        const auto [lx, ly] = screenToSheetLocal(pt.x, pt.y);
        const auto prevBtn = controller_.hoveredFolderButton();
        const int prevTile = controller_.hoveredTileIndex();
        const double nowMs = currentClockMs();
        controller_.onFolderHoverLocal(lx, ly, nowMs);
        if (controller_.hoveredFolderButton() != prevBtn || controller_.hoveredTileIndex() != prevTile) {
            folderUiDirty_ = true;
            folderGlintDirty_ = false;
            syncPacer(nowMs);
            renderFolderFrame(controller_.buildSnapshot());
        } else if (folderGlass_.isGpuActive()) {
            folderGlintDirty_ = true;
            syncPacer(nowMs);
        } else {
            syncPacer(nowMs);
        }
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE: {
        const double nowMs = currentClockMs();
        controller_.clearFolderHover(nowMs);
        folderGlintDirty_ = false;
        syncPacer(nowMs);
        folderUiDirty_ = true;
        renderFolderFrame(controller_.buildSnapshot());
        return 0;
    }
    case WM_CAPTURECHANGED:
        dragCandidateIdx_ = -1;
        didStartDrag_ = false;
        folderPressed_ = false;
        return 0;
    case WM_LBUTTONUP: {
        const bool wasPressed = folderPressed_;
        folderPressed_ = false;
        if (GetCapture() == hwnd) ReleaseCapture();
        dragCandidateIdx_ = -1;
        if (didStartDrag_ || suppressNextUp_ || !wasPressed) {
            didStartDrag_ = false;
            suppressNextUp_ = false;
            return 0;
        }
        if (menuOpen_) return 0;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ClientToScreen(hwnd, &pt);
        const auto [lx, ly] = screenToSheetLocal(pt.x, pt.y);
        const double nowMs = currentClockMs();
        const auto res = controller_.onFolderClickLocal(lx, ly, false, nowMs);
        if (res.action == core::RightFolderAction::CopyItem &&
            res.itemIndex >= 0 && static_cast<size_t>(res.itemIndex) < folderBridge_.records().size()) {
            const auto& item = folderBridge_.records()[static_cast<size_t>(res.itemIndex)].item;
            bool hasBmp = false;
            if (copyFileAndImageToClipboard(item.parsingPath, hasBmp, folderHwnd_)) {
                controller_.triggerCopyToast(hasBmp ? L"✓ 已复制图片与文件，可直接 Ctrl+V" : L"✓ 已复制文件，可直接 Ctrl+V", nowMs);
            }
        } else if (res.action == core::RightFolderAction::OpenExplorer) {
            if (!resolvedFolderDir_.empty()) {
                std::error_code ec;
                if (!std::filesystem::exists(resolvedFolderDir_, ec)) {
                    std::filesystem::create_directories(resolvedFolderDir_, ec);
                }
                DesktopItemsBridge::openDirectoryPath(resolvedFolderDir_);
                requestFolderRefresh();
            }
        } else if (res.action == core::RightFolderAction::Refresh) {
            requestFolderRefresh();
        }
        syncPacer(nowMs);
        pillUiDirty_ = true;
        folderUiDirty_ = true;
        const auto snap = controller_.buildSnapshot();
        renderPillFrame(snap);
        renderFolderFrame(snap);
        syncVisibility(snap);
        if (res.action == core::RightFolderAction::Collapse && callbacks_.onExpandedStateChanged) {
            callbacks_.onExpandedStateChanged();
        }
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        dragCandidateIdx_ = -1;
        folderPressed_ = false;
        if (GetCapture() == hwnd) ReleaseCapture();
        suppressNextUp_ = true;
        if (menuOpen_) return 0;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ClientToScreen(hwnd, &pt);
        const auto [lx, ly] = screenToSheetLocal(pt.x, pt.y);
        const auto res = controller_.onFolderClickLocal(lx, ly, true, currentClockMs());
        if (res.action == core::RightFolderAction::OpenItem &&
            res.itemIndex >= 0 && static_cast<size_t>(res.itemIndex) < folderBridge_.records().size()) {
            DesktopItemsBridge::openItem(folderBridge_.records()[static_cast<size_t>(res.itemIndex)].item);
        }
        return 0;
    }
    case WM_RBUTTONUP: {
        if (menuOpen_) return 0;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ClientToScreen(hwnd, &pt);
        const auto [lx, ly] = screenToSheetLocal(pt.x, pt.y);
        controller_.onFolderHoverLocal(lx, ly, currentClockMs());
        const int idx = controller_.hoveredTileIndex();
        if (idx >= 0) {
            showFolderItemContextMenu(idx, pt.x, pt.y);
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        const float notches = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / static_cast<float>(WHEEL_DELTA);
        const double nowMs = currentClockMs();
        if (controller_.onFolderWheel(notches, nowMs)) {
            syncPacer(nowMs);
            folderUiDirty_ = true;
            renderFolderFrame(controller_.buildSnapshot());
        }
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) {
            const double nowMs = currentClockMs();
            controller_.setFolderOpen(false, nowMs);
            syncPacer(nowMs);
            const auto snap = controller_.buildSnapshot();
            renderFolderFrame(snap);
            syncVisibility(snap);
            if (callbacks_.onExpandedStateChanged) callbacks_.onExpandedStateChanged();
            return 0;
        }
        break;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT RightDockOverlay::handleWeChatZoomMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace stagedeck::visual
