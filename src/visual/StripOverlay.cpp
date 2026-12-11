#include "visual/StripOverlay.h"

#include "common/Logger.h"
#include "common/PerfDiag.h"
#include "common/AnimActivity.h"
#include "visual/LiquidGlassSurface.h"

#include <dwmapi.h>
#include <roapi.h>
#include <shellscalingapi.h>

#include <algorithm>
#include <cmath>
#include <unordered_set>
#include <vector>

namespace stagedeck::visual {
namespace {

constexpr wchar_t kStripOverlayClass[] = L"StageDeckStripOverlay";
constexpr float kPi = 3.14159265358979323846f;

RectF scaleRectAround(const RectF& rect, float cx, float cy, float scale) noexcept {
    if (std::fabs(scale - 1.0f) <= 1e-4f) return rect;
    return RectF{
        cx + (rect.left - cx) * scale,
        cy + (rect.top - cy) * scale,
        cx + (rect.right - cx) * scale,
        cy + (rect.bottom - cy) * scale,
    };
}

bool pointInConvexQuad(
    float px, float py,
    const layout::Point2F& p0,
    const layout::Point2F& p1,
    const layout::Point2F& p2,
    const layout::Point2F& p3) noexcept {
    const layout::Point2F pts[4]{ p0, p1, p2, p3 };
    int pos = 0, neg = 0;
    for (int i = 0; i < 4; ++i) {
        const auto& a = pts[i];
        const auto& b = pts[(i + 1) & 3];
        const float cross = (b.x - a.x) * (py - a.y) - (b.y - a.y) * (px - a.x);
        if (cross > 0.0f) ++pos;
        else if (cross < 0.0f) ++neg;
        if (pos > 0 && neg > 0) return false;
    }
    return true;
}

bool sameGroupMap(
    const std::vector<GroupId>& orderA,
    const std::unordered_map<GroupId, StripGroup>& mapA,
    const std::vector<GroupId>& orderB,
    const std::unordered_map<GroupId, StripGroup>& mapB) {
    if (orderA != orderB || mapA.size() != mapB.size()) return false;
    for (GroupId gid : orderA) {
        const auto itA = mapA.find(gid);
        const auto itB = mapB.find(gid);
        if (itA == mapA.end() || itB == mapB.end()) return false;
        const auto& ga = itA->second;
        const auto& gb = itB->second;
        if (ga.size() != gb.size()) return false;
        for (size_t j = 0; j < ga.size(); ++j) {
            if (ga[j].source.hwnd != gb[j].source.hwnd ||
                ga[j].source.pid != gb[j].source.pid ||
                ga[j].source.captureAllowed != gb[j].source.captureAllowed ||
                std::abs(ga[j].width - gb[j].width) > 0.5f ||
                std::abs(ga[j].height - gb[j].height) > 0.5f) {
                return false;
            }
        }
    }
    return true;
}

bool sameSources(const std::vector<CaptureSource>& a, const std::vector<CaptureSource>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].hwnd != b[i].hwnd || a[i].pid != b[i].pid || a[i].captureAllowed != b[i].captureAllowed) {
            return false;
        }
    }
    return true;
}

uint32_t computeOverlayWidthPx(
    const std::unordered_map<GroupId, StripGroup>& groupMap,
    float dpiScale,
    const layout::LayoutTokens& tokens) {
    const float shadowPad = std::ceil((tokens.cardShadowSpreadDip + std::abs(tokens.cardShadowOffsetYDip)) * dpiScale) + 4.0f;
    // Account for hoverScale around card center so enlarged cards + shadow never clip at the overlay's right edge.
    const float hoverHalf = tokens.cardMaxWidthDip() * 0.5f * std::max(1.0f, tokens.hoverScale);
    const float hoverRight = (tokens.cardLeftDip + tokens.cardMaxWidthDip() * 0.5f + hoverHalf) * dpiScale + shadowPad;
    float rightEdge = std::max(hoverRight, tokens.stripZoneWidthDip * dpiScale + shadowPad);

    for (const auto& [gid, group] : groupMap) {
        if (group.empty()) continue;
        const int last = static_cast<int>(group.size()) - 1;
        const float badgeRight =
            (tokens.iconFirstLeftDip + tokens.iconStepDip * static_cast<float>(last) + tokens.iconSizeDip) * dpiScale;
        rightEdge = std::max(rightEdge, badgeRight + shadowPad);
    }
    return std::max<uint32_t>(64, static_cast<uint32_t>(std::ceil(rightEdge + 8.0f * dpiScale)));
}

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

} // namespace

StripFramePacer::~StripFramePacer() {
    stop();
}

bool StripFramePacer::start(HWND target, UINT animMsg, UINT delayMsg) {
    stop();
    if (!target || animMsg == 0 || delayMsg == 0) return false;

    wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!wakeEvent_) return false;

    delayTimer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!delayTimer_) {
        delayTimer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }
    if (!delayTimer_) {
        CloseHandle(wakeEvent_);
        wakeEvent_ = nullptr;
        return false;
    }

    target_ = target;
    animMsg_ = animMsg;
    delayMsg_ = delayMsg;
    stopRequested_.store(false, std::memory_order_release);
    animating_.store(false, std::memory_order_release);
    animPosted_.store(false, std::memory_order_release);
    delayArmed_.store(false, std::memory_order_release);
    delayPosted_.store(false, std::memory_order_release);
    delayGen_.store(0, std::memory_order_release);
    wakeCount_.store(0, std::memory_order_release);
    dwmFlushCount_.store(0, std::memory_order_release);
    threadId_.store(0, std::memory_order_release);

    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ready) {
        stop();
        return false;
    }
    try {
        thread_ = std::thread([this, ready] { threadMain(ready); });
    } catch (...) {
        CloseHandle(ready);
        stop();
        return false;
    }
    WaitForSingleObject(ready, INFINITE);
    CloseHandle(ready);
    return thread_.joinable();
}

void StripFramePacer::stop() {
    stopRequested_.store(true, std::memory_order_release);
    animating_.store(false, std::memory_order_release);
    delayArmed_.store(false, std::memory_order_release);
    delayGen_.fetch_add(1, std::memory_order_acq_rel);
    if (delayTimer_) CancelWaitableTimer(delayTimer_);
    if (wakeEvent_) SetEvent(wakeEvent_);
    if (thread_.joinable()) thread_.join();
    if (delayTimer_) {
        CloseHandle(delayTimer_);
        delayTimer_ = nullptr;
    }
    if (wakeEvent_) {
        CloseHandle(wakeEvent_);
        wakeEvent_ = nullptr;
    }
    animPosted_.store(false, std::memory_order_release);
    delayPosted_.store(false, std::memory_order_release);
    threadId_.store(0, std::memory_order_release);
    target_ = nullptr;
}

void StripFramePacer::setAnimating(bool active) noexcept {
    const bool prev = animating_.exchange(active, std::memory_order_acq_rel);
    if (active && !prev && wakeEvent_) {
        SetEvent(wakeEvent_);
    }
}

void StripFramePacer::armDelay(double delayMs) noexcept {
    if (!delayTimer_ || stopRequested_.load(std::memory_order_acquire)) return;
    delayGen_.fetch_add(1, std::memory_order_acq_rel);
    delayArmed_.store(false, std::memory_order_release);
    LARGE_INTEGER due{};
    const double clampedMs = std::max(1.0, delayMs);
    due.QuadPart = -std::max<LONGLONG>(10000LL, static_cast<LONGLONG>(std::llround(clampedMs * 10000.0)));
    SetWaitableTimer(delayTimer_, &due, 0, nullptr, nullptr, FALSE);
    delayArmed_.store(true, std::memory_order_release);
    if (wakeEvent_) SetEvent(wakeEvent_);
}

void StripFramePacer::cancelDelay() noexcept {
    delayGen_.fetch_add(1, std::memory_order_acq_rel);
    const bool prev = delayArmed_.exchange(false, std::memory_order_acq_rel);
    if (delayTimer_) CancelWaitableTimer(delayTimer_);
    if (prev && wakeEvent_) SetEvent(wakeEvent_);
}

void StripFramePacer::threadMain(HANDLE ready) {
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    const double qpcFreqMs = (freq.QuadPart > 0) ? (static_cast<double>(freq.QuadPart) / 1000.0) : 1.0;
    auto qpcMs = [&]() noexcept -> double {
        LARGE_INTEGER li{};
        QueryPerformanceCounter(&li);
        return static_cast<double>(li.QuadPart) / qpcFreqMs;
    };

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    threadId_.store(GetCurrentThreadId(), std::memory_order_release);
    if (ready) SetEvent(ready);

    int fastFlushStreak = 0;
    while (!stopRequested_.load(std::memory_order_acquire)) {
        if (animating_.load(std::memory_order_acquire)) {
            const double t0 = qpcMs();
            const HRESULT hr = DwmFlush();
            const double dt = qpcMs() - t0;
            if (stopRequested_.load(std::memory_order_acquire)) break;

            if (SUCCEEDED(hr)) {
                dwmFlushCount_.fetch_add(1, std::memory_order_relaxed);
            }
            if (FAILED(hr) || dt < 0.5) {
                ++fastFlushStreak;
            } else {
                fastFlushStreak = 0;
            }
            // In isolated headless desktops DwmFlush may return immediately; avoid spinning CPU while keeping stop() wakeable.
            if (FAILED(hr) || fastFlushStreak >= 2) {
                WaitForSingleObject(wakeEvent_, 10);
                if (stopRequested_.load(std::memory_order_acquire)) break;
            }
            if (!animating_.load(std::memory_order_acquire)) {
                fastFlushStreak = 0;
                continue;
            }

            wakeCount_.fetch_add(1, std::memory_order_relaxed);
            if (!animPosted_.exchange(true, std::memory_order_acq_rel)) {
                if (!target_ || !PostMessageW(target_, animMsg_, 0, 0)) {
                    animPosted_.store(false, std::memory_order_release);
                }
            }
            continue;
        }

        fastFlushStreak = 0;
        if (delayArmed_.load(std::memory_order_acquire) && delayTimer_) {
            const uint64_t gen = delayGen_.load(std::memory_order_acquire);
            HANDLE hs[2]{ wakeEvent_, delayTimer_ };
            const DWORD r = WaitForMultipleObjects(2, hs, FALSE, INFINITE);
            if (stopRequested_.load(std::memory_order_acquire)) break;
            if (r == WAIT_OBJECT_0 + 1 &&
                delayGen_.load(std::memory_order_acquire) == gen &&
                delayArmed_.exchange(false, std::memory_order_acq_rel)) {
                wakeCount_.fetch_add(1, std::memory_order_relaxed);
                if (!delayPosted_.exchange(true, std::memory_order_acq_rel)) {
                    if (!target_ || !PostMessageW(target_, delayMsg_, 0, 0)) {
                        delayPosted_.store(false, std::memory_order_release);
                    }
                }
            }
            continue;
        }

        // Hidden / static state: 0 timers, 0 wakeups, 0 redraws.
        WaitForSingleObject(wakeEvent_, INFINITE);
    }

    threadId_.store(0, std::memory_order_release);
}

StripOverlay::StripOverlay() {
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    qpcFreqMs_ = (freq.QuadPart > 0) ? (static_cast<double>(freq.QuadPart) / 1000.0) : 1.0;
}

StripOverlay::~StripOverlay() {
    stop();
}

double StripOverlay::nowMs() const noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return static_cast<double>(li.QuadPart) / qpcFreqMs_;
}

double StripOverlay::clockNow() noexcept {
    lastControllerMs_ = std::max(lastControllerMs_, nowMs());
    return lastControllerMs_;
}

bool StripOverlay::updateMonitorMetrics() {
    virtualRect_.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    virtualRect_.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    virtualRect_.right = virtualRect_.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
    virtualRect_.bottom = virtualRect_.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
    const HMONITOR mon = targetMonitor_ ? targetMonitor_ : MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) {
        monitorRect_ = RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
        dpiScale_ = static_cast<float>(GetDpiForSystem()) / 96.0f;
        return monitorRect_.right > monitorRect_.left && monitorRect_.bottom > monitorRect_.top;
    }

    monitorRect_ = mi.rcMonitor;
    UINT dpiX = 96;
    UINT dpiY = 96;
    if (SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) && dpiY > 0) {
        dpiScale_ = static_cast<float>(dpiY) / 96.0f;
    } else {
        dpiScale_ = static_cast<float>(GetDpiForSystem()) / 96.0f;
    }
    if (!std::isfinite(dpiScale_) || dpiScale_ <= 0.0f) dpiScale_ = 1.0f;
    return monitorRect_.right > monitorRect_.left && monitorRect_.bottom > monitorRect_.top;
}

float StripOverlay::canvasOriginLocalX() const noexcept {
    const int monW = static_cast<int>(std::max<LONG>(1, monitorRect_.right - monitorRect_.left));
    if (controller_.config().layout.rightSide) {
        return static_cast<float>(monW - static_cast<int>(widthPx_));
    }
    return 0.0f;
}

bool StripOverlay::resizeOverlayToFit() {
    if (!hwnd_ || !renderer_) return false;
    const uint32_t fullW = static_cast<uint32_t>(std::max<LONG>(1, monitorRect_.right - monitorRect_.left));
    const uint32_t targetH = static_cast<uint32_t>(std::max<LONG>(1, monitorRect_.bottom - monitorRect_.top));
    const uint32_t targetW = std::min<uint32_t>(
        fullW,
        computeOverlayWidthPx(groupMap_, dpiScale_, controller_.config().layout));

    const bool rightSide = controller_.config().layout.rightSide;
    const int targetX = rightSide
        ? (monitorRect_.right - static_cast<int>(targetW))
        : monitorRect_.left;
    RECT curRc{};
    const bool posChanged = !GetWindowRect(hwnd_, &curRc) || curRc.left != targetX || curRc.top != monitorRect_.top;
    const bool sizeChanged = (targetW != widthPx_ || targetH != heightPx_);
    if (!posChanged && !sizeChanged) return true;

    const UINT flags = SWP_NOACTIVATE | (overlayShown_ ? SWP_SHOWWINDOW : SWP_HIDEWINDOW);
    SetWindowPos(hwnd_, HWND_TOPMOST, targetX, monitorRect_.top,
        static_cast<int>(targetW), static_cast<int>(targetH), flags);
    if (overlayShown_) {
        glass_ui::raiseTopBarAboveOverlay(topBarHwnd_, topBarPopupHwnd_);
    }
    if (sizeChanged && !renderer_->resize(targetW, targetH)) {
        if (renderer_->isDeviceLost() && recoverFromDeviceLost()) {
            renderer_->resize(targetW, targetH);
        } else {
            return false;
        }
    }
    widthPx_ = targetW;
    heightPx_ = targetH;
    controller_.setDisplayMetrics(static_cast<int>(heightPx_), dpiScale_, static_cast<int>(fullW));
    return true;
}

bool StripOverlay::start(const core::StripControllerConfig& config, bool enableMouseHook,
    bool allowOverlayCaptureForTest) {
    if (hwnd_) return true;

    const HRESULT hrRo = RoInitialize(RO_INIT_SINGLETHREADED);
    if (SUCCEEDED(hrRo)) {
        winrtInitialized_ = true;
    } else if (hrRo != RPC_E_CHANGED_MODE) {
        SD_LOG_ERROR("strip", "RoInitialize failed hr=0x%08lX", static_cast<unsigned long>(hrRo));
        return false;
    }

    if (!updateMonitorMetrics()) {
        SD_LOG_ERROR("strip", "Failed to query primary monitor metrics");
        stop();
        return false;
    }

    const int monW = static_cast<int>(std::max<LONG>(1, monitorRect_.right - monitorRect_.left));
    const int monH = static_cast<int>(std::max<LONG>(1, monitorRect_.bottom - monitorRect_.top));
    controller_.setDisplayMetrics(monH, dpiScale_, monW);
    controller_.setConfig(config, clockNow());

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &StripOverlay::wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kStripOverlayClass;
    RegisterClassExW(&wc);

    widthPx_ = std::min<uint32_t>(
        static_cast<uint32_t>(monW),
        computeOverlayWidthPx(groupMap_, dpiScale_, controller_.config().layout));
    heightPx_ = static_cast<uint32_t>(monH);
    const int initialX = controller_.config().layout.rightSide
        ? (monitorRect_.right - static_cast<int>(widthPx_))
        : monitorRect_.left;

    hwnd_ = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kStripOverlayClass,
        L"StageDeckStrip",
        WS_POPUP,
        initialX,
        monitorRect_.top,
        static_cast<int>(widthPx_),
        static_cast<int>(heightPx_),
        nullptr,
        nullptr,
        wc.hInstance,
        this);
    if (!hwnd_) {
        SD_LOG_ERROR("strip", "CreateWindowExW failed err=%lu", GetLastError());
        stop();
        return false;
    }

    // Prevent recursive self-capture when a tracked window sits behind the left strip.
    if (!allowOverlayCaptureForTest) {
        SetWindowDisplayAffinity(hwnd_, WDA_EXCLUDEFROMCAPTURE);
    } else {
        SD_LOG_WARN("strip", "WDA_EXCLUDEFROMCAPTURE disabled for test capture verification");
    }
    const BOOL excludePeek = TRUE;
    DwmSetWindowAttribute(hwnd_, DWMWA_EXCLUDED_FROM_PEEK, &excludePeek, sizeof(excludePeek));

    renderer_ = std::make_unique<StripRenderer>();
    if (!renderer_->initialize(hwnd_)) {
        SD_LOG_ERROR("strip", "StripRenderer initialization failed");
        stop();
        return false;
    }

    try {
        captures_ = std::make_unique<CaptureService>(renderer_->device(), hwnd_, kMsgCaptureDirty);
    } catch (...) {
        SD_LOG_ERROR("strip", "CaptureService initialization failed");
        stop();
        return false;
    }

    if (!pacer_.start(hwnd_, kMsgAnimTick, kMsgDelayTick)) {
        SD_LOG_ERROR("strip", "StripFramePacer initialization failed");
        stop();
        return false;
    }

    publishInput();
    hookWanted_ = enableMouseHook;
    inputHook_.bind(inputGate_, hwnd_, kMsgPointer, kMsgWheel, kMsgDesktopClick);
    if (enableMouseHook && !inputHook_.start(inputGate_, hwnd_, kMsgPointer, kMsgWheel, kMsgDesktopClick)) {
        SD_LOG_WARN("strip", "Edge and wheel interaction is disabled");
    }

    overlayShown_ = controller_.isVisible();
    ShowWindow(hwnd_, overlayShown_ ? SW_SHOWNOACTIVATE : SW_HIDE);
    if (overlayShown_) redraw(true);
    updateTimersAndVisibility();

    const char* modeName = (config.mode == core::StripDisplayMode::AlwaysVisible) ? "always" : "auto";
    SD_LOG_INFO("strip", "Strip overlay started (mode=%s %ux%u @ %.0f%%)",
        modeName, widthPx_, heightPx_, dpiScale_ * 100.0f);
    return true;
}

void StripOverlay::stop() {
    if (hwnd_) KillTimer(hwnd_, kTimerCardLongPress);
    cancelCardPress(false);
    inputHook_.stop(); // First: nothing posts input to the window any more.
    pacer_.stop();     // Second: pacer stops posting frame/delay ticks before destroying renderer/window.
    hookWanted_ = false;
    animTimerActive_ = false;
    delayTimerActive_ = false;
    armedDelayDeadlineMs_ = 0.0;
    overlayShown_ = false;
    captures_.reset();
    renderer_.reset();
    if (titlePillHwnd_) {
        DestroyWindow(titlePillHwnd_);
        titlePillHwnd_ = nullptr;
    }
    pillRenderedGroup_ = 0;
    pillRenderedTitle_.clear();
    pillRenderedW_ = 0;
    pillRenderedH_ = 0;
    lastNotifiedHoverGroup_ = 0;
    groupTitles_.clear();
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    orderedGroupIds_.clear();
    groupMap_.clear();
    allModelSources_.clear();
    lastSources_.clear();
    excludedGroups_.clear();
    hideTopBadgeGroups_.clear();
    extraCaptureSources_.clear();
    visibleStripHwnds_.clear();
    updatedCaptureHwnds_.clear();
    badgeFadeAnims_.clear();
    externalAnimating_ = false;
    clickThrough_ = true;
    stripExclusionDirty_ = false;
    captureSourcesDirty_ = true;
    captureDirtyPending_ = false;
    widthPx_ = 0;
    heightPx_ = 0;
    if (winrtInitialized_) {
        RoUninitialize();
        winrtInitialized_ = false;
    }
}

ID3D11Device* StripOverlay::d3dDevice() const noexcept {
    return renderer_ ? renderer_->device() : nullptr;
}

void StripOverlay::setExternalAnimating(bool active) {
    if (externalAnimating_ == active) return;
    externalAnimating_ = active;
    updateTimersAndVisibility();
}

void StripOverlay::setAnimTickCallback(std::function<void(double nowMs, uint64_t dwmFlushCount)> cb) {
    animTickCallback_ = std::move(cb);
}

void StripOverlay::setCaptureDirtyCallback(std::function<void()> cb) {
    captureDirtyCallback_ = std::move(cb);
}

void StripOverlay::setCardClickCallback(
    std::function<void(GroupId groupId, int slotIndex, std::vector<CardLayerGeometry> startLayers)> cb) {
    cardClickCallback_ = std::move(cb);
    updateHitTestExStyle();
}

void StripOverlay::setCardPullCallbacks(
    std::function<void(GroupId groupId, std::vector<CardLayerGeometry> startLayers, int screenX, int screenY)> onBegin,
    std::function<void(int screenX, int screenY)> onMove,
    std::function<void(int screenX, int screenY, bool cancelled)> onEnd) {
    cardPullBeginCallback_ = std::move(onBegin);
    cardPullMoveCallback_ = std::move(onMove);
    cardPullEndCallback_ = std::move(onEnd);
    updateHitTestExStyle();
}

void StripOverlay::setDesktopClickCallback(std::function<void(int screenX, int screenY)> cb) {
    desktopClickCallback_ = std::move(cb);
}

void StripOverlay::setCaptureDesktopClicks(bool enable) {
    if (captureDesktopClicks_ == enable) return;
    captureDesktopClicks_ = enable;
    if (hwnd_) publishInput();
}

void StripOverlay::setCardContextMenuCallback(std::function<void(GroupId groupId, int screenX, int screenY)> cb) {
    cardContextMenuCallback_ = std::move(cb);
}

void StripOverlay::setHoverChangedCallback(std::function<void(GroupId hoveredGroupId)> cb) {
    hoverChangedCallback_ = std::move(cb);
}

void StripOverlay::setHoverShowTitle(bool enable) {
    if (hoverShowTitle_ == enable) return;
    hoverShowTitle_ = enable;
    pillRenderedGroup_ = 0;
    updateHoverTitlePill();
}

void StripOverlay::setControllerConfig(const core::StripControllerConfig& config) {
    controller_.setConfig(config, clockNow());
    if (hwnd_) {
        resizeOverlayToFit();
        publishInput();
        updateTimersAndVisibility();
        if (controller_.isVisible()) redraw(true);
    }
}

void StripOverlay::setDesktopVisibleContext(bool desktopOrEmptyStage) {
    if (!hwnd_) return;
    controller_.setDesktopVisibleContext(desktopOrEmptyStage, clockNow());
    updateCaptureSources();
    updateTimersAndVisibility();
    notifyHoverChangeIfNeeded();
    if (controller_.isVisible()) redraw(true);
}

void StripOverlay::setFullscreenHidden(bool hidden) {
    if (!hwnd_) return;
    if (vramSleep_) hidden = true;
    const bool prev = controller_.isFullscreenHidden();
    controller_.setFullscreenHidden(hidden, clockNow());
    if (hidden || prev != hidden) {
        if (hidden) {
            pillRenderedGroup_ = 0;
            pillRenderedTitle_.clear();
            updateHoverTitlePill();
        }
        updateCaptureSources();
        updateTimersAndVisibility();
        notifyHoverChangeIfNeeded();
        if (controller_.isVisible()) redraw(true);
    }
}

void StripOverlay::setVramSleep(bool sleeping) {
    if (!hwnd_) return;
    if (sleeping) {
        vramSleep_ = true;
        cancelCardPress(true);
        controller_.setFullscreenHidden(true, clockNow());
        pillRenderedGroup_ = 0;
        pillRenderedTitle_.clear();
        updateHoverTitlePill();
        if (overlayShown_) {
            overlayShown_ = false;
            ShowWindow(hwnd_, SW_HIDE);
        }
        animTimerActive_ = false;
        delayTimerActive_ = false;
        armedDelayDeadlineMs_ = 0.0;
        pacer_.setAnimating(false);
        pacer_.cancelDelay();
        lastSources_.clear();
        extraCaptureSources_.clear();
        visibleStripHwnds_.clear();
        captureSourcesDirty_ = true;
        captureDirtyPending_ = false;
        if (captures_) {
            captures_->setInteractionBusy(false);
            captures_->clear();
        }
        if (renderer_) {
            renderer_->suspendGpu();
        }
        updateHitTestExStyle();
        publishInput();
        SD_LOG_INFO("strip", "StripOverlay entered VRAM sleep (captures & swapchain released)");
    } else if (vramSleep_) {
        vramSleep_ = false;
        if (renderer_) {
            renderer_->resumeGpu();
        }
        captureSourcesDirty_ = true;
        updateCaptureSources();
        updateTimersAndVisibility();
        notifyHoverChangeIfNeeded();
        if (controller_.isVisible()) redraw(true);
        SD_LOG_INFO("strip", "StripOverlay exited VRAM sleep");
    }
}

bool StripOverlay::toggleHotkeyReveal() {
    if (!hwnd_ || vramSleep_) return false;
    const bool shown = controller_.toggleHotkeyReveal(clockNow());
    updateCaptureSources();
    updateTimersAndVisibility();
    notifyHoverChangeIfNeeded();
    if (controller_.isVisible()) redraw(true);
    return shown;
}

void StripOverlay::setExcludedGroups(std::unordered_set<GroupId> groups) {
    if (excludedGroups_ == groups) return;
    excludedGroups_ = std::move(groups);
    stripExclusionDirty_ = true;
    updateHitTestExStyle();
}

void StripOverlay::setHideTopBadgeGroups(std::unordered_set<GroupId> groups) {
    if (hideTopBadgeGroups_ == groups) return;
    hideTopBadgeGroups_ = std::move(groups);
    stripExclusionDirty_ = true;
}

void StripOverlay::notifyDragMove(float screenX, float screenY, double nowMs) {
    if (!hwnd_) return;
    const float relX = screenX - static_cast<float>(monitorRect_.left);
    const float relY = screenY - static_cast<float>(monitorRect_.top);
    const auto prevState = controller_.state();
    const GroupId prevHover = controller_.hoveredGroupId();
    controller_.onDragMove(relX, relY, nowMs);
    updateCaptureSources();
    updateTimersAndVisibility();
    if (controller_.isVisible() && (controller_.state() != prevState || controller_.hoveredGroupId() != prevHover)) {
        renderStripFrame();
    }
    notifyHoverChangeIfNeeded();
}

void StripOverlay::notifyDragEnd(float screenX, float screenY, double nowMs) {
    if (!hwnd_) return;
    const float relX = screenX - static_cast<float>(monitorRect_.left);
    const float relY = screenY - static_cast<float>(monitorRect_.top);
    controller_.onDragEnd(relX, relY, nowMs);
    updateCaptureSources();
    updateTimersAndVisibility();
    notifyHoverChangeIfNeeded();
    if (controller_.isVisible()) {
        renderStripFrame();
    }
}

void StripOverlay::notifyStripPullPointer(int screenX, int screenY) {
    if (!hwnd_) return;
    const double now = clockNow();
    const float relX = static_cast<float>(screenX - monitorRect_.left);
    const float relY = static_cast<float>(screenY - monitorRect_.top);
    const auto& lay = controller_.config().layout;
    const float zonePx = lay.stripZoneWidthDip * dpiScale_;
    const bool inZoneX = lay.rightSide
        ? (relX >= static_cast<float>(monitorRect_.right - monitorRect_.left) - zonePx &&
           relX <= static_cast<float>(monitorRect_.right - monitorRect_.left) + 4.0f)
        : (relX >= -4.0f && relX <= zonePx);
    const bool inZoneY = (screenY >= monitorRect_.top - 4 && screenY <= monitorRect_.bottom + 4);
    const auto prevState = controller_.state();
    const GroupId prevHover = controller_.hoveredGroupId();
    if (inZoneX && inZoneY && controller_.state() == core::StripAnimState::Hidden) {
        controller_.revealNow(now);
    }
    controller_.onPointerMove(relX, relY, now);
    updateCaptureSources();
    updateTimersAndVisibility();
    notifyHoverChangeIfNeeded();
    if (controller_.isVisible() &&
        (controller_.hoveredGroupId() != prevHover || controller_.state() != prevState)) {
        renderStripFrame();
    }
}

void StripOverlay::releaseCardPressWithoutCallback() {
    cancelCardPress(false);
}

void StripOverlay::setExtraCaptureSources(std::vector<CaptureSource> sources) {
    extraCaptureSources_ = std::move(sources);
    updateCaptureSources();
}

void StripOverlay::triggerBadgeFadeIn(GroupId groupId) {
    if (groupId == 0) return;
    const double now = clockNow();
    auto [it, inserted] = badgeFadeAnims_.try_emplace(groupId, core::AnimatedScalar(0.0f));
    it->second.snap(0.0f);
    const motion::MotionSpec fadeSpec{
        controller_.config().motion.reducedMotionFadeMs,
        { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f
    };
    it->second.animateTo(1.0f, now, fadeSpec, controller_.config().motion.speedMultiplier);
    updateTimersAndVisibility();
}

void StripOverlay::forceRedrawNow() {
    if (controller_.isVisible()) {
        stripExclusionDirty_ = false;
        renderStripFrame();
    }
}

bool StripOverlay::snapshotGroupCardGeometry(
    GroupId groupId,
    std::vector<CardLayerGeometry>& outLayers,
    int* outSlotIndex) const {
    outLayers.clear();
    if (outSlotIndex) *outSlotIndex = -1;
    if (!captures_) return false;
    const auto gIt = groupMap_.find(groupId);
    if (gIt == groupMap_.end() || gIt->second.empty()) return false;

    const auto& tokens = controller_.config().layout;
    const auto visualStates = controller_.buildVisualStates();
    const core::StripCardVisualState* foundState = nullptr;
    for (const auto& st : visualStates) {
        if (st.groupId == groupId) {
            foundState = &st;
            break;
        }
    }
    if (!foundState) return false;
    if (outSlotIndex) *outSlotIndex = static_cast<int>(std::lround(foundState->relativeSlot));

    const StripGroup& group = gIt->second;
    const int layerCount = static_cast<int>(group.size());
    std::vector<RectF> layerRects;
    layerRects.reserve(group.size());
    for (int layer = 0; layer < layerCount; ++layer) {
        const auto& w = group[static_cast<size_t>(layer)];
        const PreviewImage frame = captures_->frame(w.source.hwnd);
        const float srcW = frame ? static_cast<float>(frame.width) : w.width;
        const float srcH = frame ? static_cast<float>(frame.height) : w.height;
        layerRects.push_back(core::computeCardLayer(foundState->slotBox, srcW, srcH, layer, layerCount, tokens));
    }

    RectF bounds = layerRects[0];
    for (size_t i = 1; i < layerRects.size(); ++i) {
        bounds.left = std::min(bounds.left, layerRects[i].left);
        bounds.top = std::min(bounds.top, layerRects[i].top);
        bounds.right = std::max(bounds.right, layerRects[i].right);
        bounds.bottom = std::max(bounds.bottom, layerRects[i].bottom);
    }
    const float cx = (bounds.left + bounds.right) * 0.5f;
    const float cy = (bounds.top + bounds.bottom) * 0.5f;
    const float hScale = std::max(0.1f, foundState->hoverScale);
    const float axisX = controller_.slotGeometry().axisPx;
    const float radius = tokens.cardCornerRadiusDip * dpiScale_ * hScale;

    for (size_t i = 0; i < group.size(); ++i) {
        const RectF scaled = scaleRectAround(layerRects[i], cx, cy, hScale);
        CardLayerGeometry cg{};
        cg.hwnd = group[i].source.hwnd;
        cg.pid = group[i].source.pid;
        cg.screenRect = {
            scaled.left + static_cast<float>(monitorRect_.left),
            scaled.top + static_cast<float>(monitorRect_.top),
            scaled.right + static_cast<float>(monitorRect_.left),
            scaled.bottom + static_cast<float>(monitorRect_.top),
        };
        cg.tilt = foundState->tilt;
        cg.slideX = foundState->slideX;
        cg.pivotOffsetX = scaled.left - axisX;
        cg.radius = radius;
        cg.opacity = foundState->opacity;
        outLayers.push_back(cg);
    }
    return !outLayers.empty();
}

bool StripOverlay::computeSlotCardGeometry(
    const std::vector<CaptureSource>& groupWindows,
    int visibleSlotIndex,
    std::vector<CardLayerGeometry>& outLayers,
    float targetTilt,
    float targetSlideX) const {
    outLayers.clear();
    if (groupWindows.empty() || !captures_) return false;
    const auto& geom = controller_.slotGeometry();
    if (geom.visibleCount <= 0) return false;

    const auto& tokens = controller_.config().layout;
    const RectF slotBox = core::computeSlotBox(geom, visibleSlotIndex);
    const float axisX = geom.axisPx;
    const float radius = tokens.cardCornerRadiusDip * dpiScale_;
    const int layerCount = static_cast<int>(groupWindows.size());

    for (int i = 0; i < layerCount; ++i) {
        const auto& src = groupWindows[static_cast<size_t>(i)];
        const PreviewImage frame = captures_->frame(src.hwnd);
        float w = frame ? static_cast<float>(frame.width) : 0.0f;
        float h = frame ? static_cast<float>(frame.height) : 0.0f;
        if (w <= 0.0f || h <= 0.0f) {
            RECT wr{};
            if (GetWindowRect(src.hwnd, &wr)) {
                w = static_cast<float>(std::max<LONG>(1, wr.right - wr.left));
                h = static_cast<float>(std::max<LONG>(1, wr.bottom - wr.top));
            }
        }
        const RectF lr = core::computeCardLayer(slotBox, w, h, i, layerCount, tokens);
        CardLayerGeometry cg{};
        cg.hwnd = src.hwnd;
        cg.pid = src.pid;
        cg.screenRect = {
            lr.left + static_cast<float>(monitorRect_.left),
            lr.top + static_cast<float>(monitorRect_.top),
            lr.right + static_cast<float>(monitorRect_.left),
            lr.bottom + static_cast<float>(monitorRect_.top),
        };
        cg.tilt = targetTilt;
        cg.slideX = targetSlideX;
        cg.pivotOffsetX = lr.left - axisX;
        cg.radius = radius;
        cg.opacity = 1.0f;
        outLayers.push_back(cg);
    }
    return !outLayers.empty();
}

std::optional<GroupId> StripOverlay::hitTestCardAtScreenPoint(
    int screenX,
    int screenY,
    int* outSlotIndex) const {
    if (outSlotIndex) *outSlotIndex = -1;
    if (!controller_.isVisible() || !captures_) return std::nullopt;

    const float px = static_cast<float>(screenX - monitorRect_.left);
    const float py = static_cast<float>(screenY - monitorRect_.top);
    const auto& tokens = controller_.config().layout;
    const float axisX = controller_.slotGeometry().axisPx;
    const float perspDist = tokens.perspectiveDistanceDip * dpiScale_;
    const float screenMidY = static_cast<float>(heightPx_) * 0.5f;
    const float fullTiltRad = (tokens.rightSide ? -1.0f : 1.0f) * tokens.tiltAngleDeg * (kPi / 180.0f);

    const auto visualStates = controller_.buildVisualStates();
    for (auto it = visualStates.rbegin(); it != visualStates.rend(); ++it) {
        const auto& st = *it;
        if (st.opacity <= 1e-3f || excludedGroups_.contains(st.groupId)) continue;
        const auto gIt = groupMap_.find(st.groupId);
        if (gIt == groupMap_.end() || gIt->second.empty()) continue;

        const StripGroup& group = gIt->second;
        const int layerCount = static_cast<int>(group.size());
        std::vector<RectF> rects;
        rects.reserve(group.size());
        for (int layer = 0; layer < layerCount; ++layer) {
            const auto& w = group[static_cast<size_t>(layer)];
            const PreviewImage frame = captures_->frame(w.source.hwnd);
            const float srcW = frame ? static_cast<float>(frame.width) : w.width;
            const float srcH = frame ? static_cast<float>(frame.height) : w.height;
            rects.push_back(core::computeCardLayer(st.slotBox, srcW, srcH, layer, layerCount, tokens));
        }

        RectF bounds = rects[0];
        for (size_t i = 1; i < rects.size(); ++i) {
            bounds.left = std::min(bounds.left, rects[i].left);
            bounds.top = std::min(bounds.top, rects[i].top);
            bounds.right = std::max(bounds.right, rects[i].right);
            bounds.bottom = std::max(bounds.bottom, rects[i].bottom);
        }
        const float cx = (bounds.left + bounds.right) * 0.5f;
        const float cy = (bounds.top + bounds.bottom) * 0.5f;
        const float hScale = std::max(0.1f, st.hoverScale);
        const float theta = fullTiltRad * std::clamp(st.tilt, 0.0f, 1.0f);

        auto proj = [&](float x, float y) -> layout::Point2F {
            if (st.tilt <= 1e-4f) return { x + st.slideX, y };
            auto pt = layout::projectTiltPoint(x - axisX, y, axisX + st.slideX, screenMidY, theta, perspDist);
            return pt;
        };

        for (const RectF& raw : rects) {
            const RectF r = scaleRectAround(raw, cx, cy, hScale);
            const auto p0 = proj(r.left, r.top);
            const auto p1 = proj(r.right, r.top);
            const auto p2 = proj(r.right, r.bottom);
            const auto p3 = proj(r.left, r.bottom);
            if (pointInConvexQuad(px, py, p0, p1, p2, p3)) {
                if (outSlotIndex) *outSlotIndex = static_cast<int>(std::lround(st.relativeSlot));
                return st.groupId;
            }
        }
    }
    return std::nullopt;
}

bool StripOverlay::injectTestClickGroup(GroupId groupId) {
    if (!hwnd_ || !cardClickCallback_ || groupId == 0) return false;
    std::vector<CardLayerGeometry> layers;
    int slotIdx = -1;
    if (!snapshotGroupCardGeometry(groupId, layers, &slotIdx)) {
        // Fallback when strip was not visible yet: reveal flat or compute directly from slot.
        const auto itOrder = std::find(orderedGroupIds_.begin(), orderedGroupIds_.end(), groupId);
        const auto itGrp = groupMap_.find(groupId);
        if (itOrder == orderedGroupIds_.end() || itGrp == groupMap_.end()) return false;
        const int idx = static_cast<int>(itOrder - orderedGroupIds_.begin()) - controller_.targetScroll();
        slotIdx = std::max(0, idx);
        std::vector<CaptureSource> srcs;
        for (const auto& sw : itGrp->second) srcs.push_back(sw.source);
        const float tilt = controller_.isVisible() ? controller_.tilt() : 1.0f;
        const float sx = controller_.isVisible() ? controller_.slideX() : 0.0f;
        if (!computeSlotCardGeometry(srcs, slotIdx, layers, tilt, sx)) return false;
    }
    cardClickCallback_(groupId, slotIdx, std::move(layers));
    return true;
}

void StripOverlay::updateCaptureSources() {
    if (!captures_ || vramSleep_) return;
    captureSourcesDirty_ = false;
    const bool visible = controller_.isVisible();
    std::unordered_set<GroupId> visibleGroupIds;
    if (visible) {
        for (const auto& st : controller_.buildVisualStates()) {
            visibleGroupIds.insert(st.groupId);
        }
    }

    // Keep cached icons & lastGoodFrames for tracked strip windows, but ONLY keep live WGC capture sessions
    // running for currently visible cards or explicitly tracked flying windows (0 active sessions when idle!).
    std::vector<CaptureSource> nextSources;
    visibleStripHwnds_.clear();
    for (GroupId gid : orderedGroupIds_) {
        const auto it = groupMap_.find(gid);
        if (it == groupMap_.end()) continue;
        const bool groupVisible = visible && visibleGroupIds.contains(gid);
        for (const auto& sw : it->second) {
            CaptureSource cs = sw.source;
            cs.captureAllowed = cs.captureAllowed && groupVisible;
            if (groupVisible && cs.hwnd) {
                visibleStripHwnds_.insert(cs.hwnd);
            }
            nextSources.push_back(cs);
        }
    }

    for (const CaptureSource& extra : extraCaptureSources_) {
        if (!extra.hwnd) continue;
        const auto existing = std::find_if(nextSources.begin(), nextSources.end(),
            [&](const CaptureSource& c) { return c.hwnd == extra.hwnd; });
        if (existing != nextSources.end()) {
            existing->captureAllowed = existing->captureAllowed || extra.captureAllowed;
        } else {
            nextSources.push_back(extra);
        }
    }

    // Retain cached lastGoodFrame & icon in CaptureService for all tracked StageModel windows (including stage group)
    // so activating a card never erases its texture between StageModel commit and FlightController start.
    // While the strip is visible, keep active non-protected stage windows warm so click launch has a live frame with zero wait.
    for (const CaptureSource& tracked : allModelSources_) {
        if (!tracked.hwnd) continue;
        const auto existing = std::find_if(nextSources.begin(), nextSources.end(),
            [&](const CaptureSource& c) { return c.hwnd == tracked.hwnd; });
        if (existing == nextSources.end()) {
            nextSources.push_back(CaptureSource{ tracked.hwnd, tracked.pid, visible && tracked.captureAllowed });
        }
    }

    if (!sameSources(lastSources_, nextSources)) {
        lastSources_ = nextSources;
        captures_->setSources(lastSources_);
    }
}

void StripOverlay::updateHitTestExStyle() {
    if (!hwnd_) return;
    const GroupId hover = controller_.hoveredGroupId();
    const bool clickable = (static_cast<bool>(cardClickCallback_) || static_cast<bool>(cardPullBeginCallback_)) &&
        controller_.state() != core::StripAnimState::DragShown &&
        controller_.isVisible() && (cardPress_.active || (hover != 0 && !excludedGroups_.contains(hover)));
    const bool wantClickThrough = !clickable;
    if (wantClickThrough == clickThrough_) return;
    const LONG_PTR cur = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    const LONG_PTR next = wantClickThrough ? (cur | WS_EX_TRANSPARENT) : (cur & ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT));
    if (next != cur) {
        SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, next);
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    clickThrough_ = wantClickThrough;
}

void StripOverlay::cancelCardPress(bool fireCancelEnd) {
    if (hwnd_) KillTimer(hwnd_, kTimerCardLongPress);
    if (!cardPress_.active) return;
    const bool wasDrag = cardPress_.dragStarted;
    cardPress_ = PendingCardPress{};
    updateHitTestExStyle();
    if (hwnd_ && GetCapture() == hwnd_) {
        ReleaseCapture();
    }
    if (wasDrag && fireCancelEnd && cardPullEndCallback_) {
        POINT cur{};
        GetCursorPos(&cur);
        cardPullEndCallback_(cur.x, cur.y, true);
    }
}

void StripOverlay::handleLeftButtonDown(int clientX, int clientY) {
    if ((!cardClickCallback_ && !cardPullBeginCallback_) || !controller_.isVisible() || !hwnd_) return;
    POINT pt{ clientX, clientY };
    ClientToScreen(hwnd_, &pt);
    int slotIdx = -1;
    const auto hit = hitTestCardAtScreenPoint(pt.x, pt.y, &slotIdx);
    if (!hit) return;
    std::vector<CardLayerGeometry> layers;
    if (!snapshotGroupCardGeometry(*hit, layers, &slotIdx)) return;

    if (!cardPullBeginCallback_) {
        if (cardClickCallback_) cardClickCallback_(*hit, slotIdx, std::move(layers));
        return;
    }

    cancelCardPress(true);
    cardPress_.active = true;
    cardPress_.dragStarted = false;
    cardPress_.groupId = *hit;
    cardPress_.slotIndex = slotIdx;
    cardPress_.downScreen = pt;
    cardPress_.layers = std::move(layers);
    updateHitTestExStyle();
    SetCapture(hwnd_);
    SetTimer(hwnd_, kTimerCardLongPress, kCardLongPressMs, nullptr);
}

void StripOverlay::handleLeftButtonUp(int clientX, int clientY) {
    if (hwnd_) KillTimer(hwnd_, kTimerCardLongPress);
    if (!cardPress_.active) return;
    PendingCardPress press = std::move(cardPress_);
    cardPress_ = PendingCardPress{};
    updateHitTestExStyle();
    if (hwnd_ && GetCapture() == hwnd_) {
        ReleaseCapture();
    }
    POINT pt{ clientX, clientY };
    ClientToScreen(hwnd_, &pt);
    if (press.dragStarted) {
        if (cardPullEndCallback_) {
            cardPullEndCallback_(pt.x, pt.y, false);
        }
        return;
    }
    const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    if (shiftDown && cardPullBeginCallback_ && cardPullEndCallback_) {
        cardPullBeginCallback_(press.groupId, press.layers, pt.x, pt.y);
        const float stageX = static_cast<float>(monitorRect_.left) +
            static_cast<float>(monitorRect_.right - monitorRect_.left) * 0.5f;
        const int dstX = static_cast<int>(std::lround(stageX));
        if (cardPullMoveCallback_) cardPullMoveCallback_(dstX, pt.y);
        cardPullEndCallback_(dstX, pt.y, false);
        return;
    }
    if (cardClickCallback_) {
        cardClickCallback_(press.groupId, press.slotIndex, std::move(press.layers));
    }
}

void StripOverlay::handleRightButtonUp(int clientX, int clientY) {
    if (!cardContextMenuCallback_ || !controller_.isVisible() || !hwnd_) return;
    POINT pt{ clientX, clientY };
    ClientToScreen(hwnd_, &pt);
    int slotIdx = -1;
    const auto hit = hitTestCardAtScreenPoint(pt.x, pt.y, &slotIdx);
    if (!hit) return;
    cardContextMenuCallback_(*hit, pt.x, pt.y);
}

void StripOverlay::notifyHoverChangeIfNeeded() {
    const GroupId cur = controller_.isVisible() ? controller_.hoveredGroupId() : 0;
    if (cur != lastNotifiedHoverGroup_) {
        lastNotifiedHoverGroup_ = cur;
        if (hoverChangedCallback_) hoverChangedCallback_(cur);
    }
    updateHoverTitlePill();
}

void StripOverlay::updateHoverTitlePill() {
    if (!hwnd_ || !hoverShowTitle_ || !controller_.isVisible() ||
        controller_.state() == core::StripAnimState::DragShown) {
        if (titlePillHwnd_ && IsWindowVisible(titlePillHwnd_)) ShowWindow(titlePillHwnd_, SW_HIDE);
        pillRenderedGroup_ = 0;
        pillRenderedTitle_.clear();
        return;
    }
    const GroupId hov = controller_.hoveredGroupId();
    if (hov == 0) {
        if (titlePillHwnd_ && IsWindowVisible(titlePillHwnd_)) ShowWindow(titlePillHwnd_, SW_HIDE);
        pillRenderedGroup_ = 0;
        pillRenderedTitle_.clear();
        return;
    }
    const auto titIt = groupTitles_.find(hov);
    const std::wstring title = (titIt != groupTitles_.end() && !titIt->second.empty()) ? titIt->second : L"窗口";
    const int pillH = static_cast<int>(std::lround(24.0f * dpiScale_));
    std::wstring display = title.size() > 38 ? (title.substr(0, 36) + L"...") : title;

    // Avoid rebuilding visual states or touching SetWindowPos on high-frequency pointer moves when pill is already settled.
    if (pillRenderedGroup_ == hov && pillRenderedTitle_ == display &&
        pillRenderedW_ > 0 && pillRenderedH_ == pillH &&
        !controller_.isAnimating() && titlePillHwnd_ && IsWindowVisible(titlePillHwnd_)) {
        return;
    }

    // Locate hovered visual card box to anchor pill cleanly beside it.
    RectF cardScreenRect{};
    bool foundBox = false;
    for (const auto& st : controller_.buildVisualStates()) {
        if (st.groupId == hov) {
            cardScreenRect = RectF{
                st.slotBox.left + st.slideX + static_cast<float>(monitorRect_.left),
                st.slotBox.top + static_cast<float>(monitorRect_.top),
                st.slotBox.right + st.slideX + static_cast<float>(monitorRect_.left),
                st.slotBox.bottom + static_cast<float>(monitorRect_.top),
            };
            foundBox = true;
            break;
        }
    }
    if (!foundBox) {
        if (titlePillHwnd_ && IsWindowVisible(titlePillHwnd_)) ShowWindow(titlePillHwnd_, SW_HIDE);
        pillRenderedGroup_ = 0;
        pillRenderedTitle_.clear();
        return;
    }

    if (!titlePillHwnd_) {
        static const wchar_t kPillClass[] = L"StageDeckStripTitlePill";
        WNDCLASSEXW pwc{};
        pwc.cbSize = sizeof(pwc);
        pwc.lpfnWndProc = DefWindowProcW;
        pwc.hInstance = GetModuleHandleW(nullptr);
        pwc.lpszClassName = kPillClass;
        RegisterClassExW(&pwc);
        titlePillHwnd_ = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kPillClass, L"", WS_POPUP,
            0, 0, 1, 1, nullptr, nullptr, pwc.hInstance, nullptr);
        if (!titlePillHwnd_) return;
        SetWindowDisplayAffinity(titlePillHwnd_, WDA_EXCLUDEFROMCAPTURE);
    }

    const int gap = static_cast<int>(std::lround(10.0f * dpiScale_));
    const HWND pillZAfter = (topBarHwnd_ && IsWindow(topBarHwnd_) && IsWindowVisible(topBarHwnd_))
        ? topBarHwnd_ : HWND_TOPMOST;
    if (pillRenderedGroup_ == hov && pillRenderedTitle_ == display && pillRenderedW_ > 0 && pillRenderedH_ == pillH) {
        const int dstX = controller_.config().layout.rightSide
            ? std::max<int>(monitorRect_.left + 8, static_cast<int>(std::lround(cardScreenRect.left)) - gap - pillRenderedW_)
            : std::min<int>(monitorRect_.right - pillRenderedW_ - 8, static_cast<int>(std::lround(cardScreenRect.right)) + gap);
        const int dstY = std::clamp<int>(
            static_cast<int>(std::lround((cardScreenRect.top + cardScreenRect.bottom - pillRenderedH_) * 0.5f)),
            monitorRect_.top + 8, monitorRect_.bottom - pillRenderedH_ - 8);
        if (!IsWindowVisible(titlePillHwnd_) || dstX != pillLastX_ || dstY != pillLastY_) {
            SetWindowPos(titlePillHwnd_, pillZAfter, dstX, dstY, 0, 0,
                SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            pillLastX_ = dstX;
            pillLastY_ = dstY;
        }
        return;
    }

    const int padX = static_cast<int>(std::lround(10.0f * dpiScale_));
    const int fontPx = static_cast<int>(std::lround(12.0f * dpiScale_));
    HDC screenDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(screenDc);
    HFONT font = CreateFontW(-fontPx, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    HGDIOBJ oldFont = SelectObject(memDc, font);
    RECT meas{ 0, 0, static_cast<LONG>(std::lround(260.0f * dpiScale_)), pillH };
    DrawTextW(memDc, display.c_str(), static_cast<int>(display.size()), &meas, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    const int pillW = std::clamp<int>(meas.right + padX * 2, static_cast<int>(std::lround(64.0f * dpiScale_)),
        static_cast<int>(std::lround(280.0f * dpiScale_)));

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = pillW;
    bmi.bmiHeader.biHeight = -pillH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    uint8_t* bits = nullptr;
    HBITMAP dib = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&bits), nullptr, 0);
    if (dib && bits) {
        HGDIOBJ oldBmp = SelectObject(memDc, dib);
        std::memset(bits, 0, static_cast<size_t>(pillW) * pillH * 4);
        const float halfW = static_cast<float>(pillW) * 0.5f;
        const float halfH = static_cast<float>(pillH) * 0.5f;
        const float r = std::min(10.0f * dpiScale_, std::min(halfW, halfH) * 0.85f);
        const float invR = 1.0f / std::max(1.0f, r);
        const float innerX = std::max(0.5f, halfW - r);
        const float innerY = std::max(0.5f, halfH - r);
        for (int py = 0; py < pillH; ++py) {
            const float absY = std::fabs((py + 0.5f) - halfH);
            const float dy = std::max(0.0f, absY - innerY);
            const float nyPow = (dy > 0.0f) ? std::pow(dy * invR, 3.6f) : 0.0f;
            const float topRimBoost = (py < pillH / 2) ? 1.18f : 0.72f;
            const uint8_t bdrR = static_cast<uint8_t>(std::min(255.0f, 145.0f * topRimBoost));
            const uint8_t bdrG = static_cast<uint8_t>(std::min(255.0f, 152.0f * topRimBoost));
            const uint8_t bdrB = static_cast<uint8_t>(std::min(255.0f, 168.0f * topRimBoost));
            uint8_t* rowDst = bits + static_cast<size_t>(py) * pillW * 4;
            for (int px = 0; px < pillW; ++px) {
                const float absX = std::fabs((px + 0.5f) - halfW);
                const float dx = std::max(0.0f, absX - innerX);
                float dist;
                if (dx <= 0.0f || dy <= 0.0f) {
                    dist = std::max(absX - halfW, absY - halfH);
                } else {
                    // Continuous superellipse (Apple Squircle exponent n=3.6) only in corner pixels
                    dist = std::pow(std::pow(dx * invR, 3.6f) + nyPow, 1.0f / 3.6f) * r - r;
                }
                const float cov = std::clamp(0.5f - dist, 0.0f, 1.0f);
                if (cov <= 0.001f) continue;
                const bool border = (dist > -1.25f);
                const uint8_t bgA = static_cast<uint8_t>(std::lround(cov * (border ? 236.0f : 220.0f)));
                const uint8_t colR = border ? bdrR : 28;
                const uint8_t colG = border ? bdrG : 32;
                const uint8_t colB = border ? bdrB : 40;
                uint8_t* dst = rowDst + static_cast<size_t>(px) * 4;
                dst[0] = static_cast<uint8_t>((colB * bgA) / 255);
                dst[1] = static_cast<uint8_t>((colG * bgA) / 255);
                dst[2] = static_cast<uint8_t>((colR * bgA) / 255);
                dst[3] = bgA;
            }
        }
        SetBkMode(memDc, TRANSPARENT);
        SetTextColor(memDc, RGB(248, 250, 252));
        RECT tr{ padX, 0, pillW - padX, pillH };
        DrawTextW(memDc, display.c_str(), static_cast<int>(display.size()), &tr,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        for (int i = 0; i < pillW * pillH; ++i) {
            uint8_t* p = bits + static_cast<size_t>(i) * 4;
            if (p[3] == 0 && (p[0] || p[1] || p[2])) p[3] = 255;
        }
        const int dstX = controller_.config().layout.rightSide
            ? std::max<int>(monitorRect_.left + 8, static_cast<int>(std::lround(cardScreenRect.left)) - gap - pillW)
            : std::min<int>(monitorRect_.right - pillW - 8, static_cast<int>(std::lround(cardScreenRect.right)) + gap);
        const int dstY = std::clamp<int>(
            static_cast<int>(std::lround((cardScreenRect.top + cardScreenRect.bottom - pillH) * 0.5f)),
            monitorRect_.top + 8, monitorRect_.bottom - pillH - 8);
        POINT ptDst{ dstX, dstY };
        SIZE szDst{ pillW, pillH };
        POINT ptSrc{ 0, 0 };
        BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        UpdateLayeredWindow(titlePillHwnd_, screenDc, &ptDst, &szDst, memDc, &ptSrc, 0, &bf, ULW_ALPHA);
        SetWindowPos(titlePillHwnd_, pillZAfter, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        pillRenderedGroup_ = hov;
        pillRenderedTitle_ = std::move(display);
        pillRenderedW_ = pillW;
        pillRenderedH_ = pillH;
        pillLastX_ = dstX;
        pillLastY_ = dstY;
        SelectObject(memDc, oldBmp);
        DeleteObject(dib);
    }
    SelectObject(memDc, oldFont);
    DeleteObject(font);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
}

void StripOverlay::updateTimersAndVisibility() {
    if (!hwnd_) return;
    const bool shouldShow = controller_.isVisible();
    if (shouldShow != overlayShown_) {
        overlayShown_ = shouldShow;
        ShowWindow(hwnd_, overlayShown_ ? SW_SHOWNOACTIVATE : SW_HIDE);
        if (overlayShown_) {
            glass_ui::raiseTopBarAboveOverlay(topBarHwnd_, topBarPopupHwnd_);
        }
        updateCaptureSources();
    }

    bool badgeAnimating = false;
    for (const auto& [gid, anim] : badgeFadeAnims_) {
        if (anim.isActive()) {
            badgeAnimating = true;
            break;
        }
    }

    const bool wantAnim = controller_.isAnimating() || externalAnimating_ || badgeAnimating;
    animTimerActive_ = wantAnim;
    pacer_.setAnimating(wantAnim);
    if (captures_) {
        captures_->setInteractionBusy(wantAnim);
    }

    updateHitTestExStyle();
    publishInput();

    const double now = clockNow();
    const double delayMs = controller_.nextTimerDelayMs(now);
    if (!wantAnim && delayMs >= 0.0) {
        const double targetDeadlineMs = now + delayMs;
        if (!delayTimerActive_ || std::fabs(targetDeadlineMs - armedDelayDeadlineMs_) > 2.0) {
            armedDelayDeadlineMs_ = targetDeadlineMs;
            delayTimerActive_ = true;
            pacer_.armDelay(delayMs);
        }
    } else if (delayTimerActive_) {
        delayTimerActive_ = false;
        armedDelayDeadlineMs_ = 0.0;
        pacer_.cancelDelay();
    }
}

// Called after every change of the controller, so the input thread never decides on anything but a short-lived old state.
void StripOverlay::publishInput() noexcept {
    const auto& cfg = controller_.config();
    const auto state = controller_.state();
    core::StripInputSnapshot s;
    s.monitorLeft = monitorRect_.left;
    s.monitorRight = monitorRect_.right;
    s.monitorTop = monitorRect_.top;
    s.monitorBottom = monitorRect_.bottom;
    s.virtualLeft = virtualRect_.left;
    s.virtualTop = virtualRect_.top;
    s.virtualRight = virtualRect_.right;
    s.virtualBottom = virtualRect_.bottom;
    s.zoneRight = static_cast<int>(std::floor((cfg.layout.stripZoneWidthDip + cfg.layout.stripHysteresisDip) * dpiScale_));
    s.edgeRight = 1; // Section 5.2: 0..1 px.
    s.trackMoves = state != core::StripAnimState::Hidden;
    s.scrollTarget = controller_.targetScroll();
    s.scrollLimit = controller_.maxScroll();
    s.acceptsWheel = state != core::StripAnimState::Hidden && state != core::StripAnimState::SlidingOut && s.scrollLimit > 0;
    s.rightSide = cfg.layout.rightSide;
    s.hotkeyOnly = (cfg.mode == core::StripDisplayMode::HotkeyOnly);
    s.captureDesktopClicks = captureDesktopClicks_;
    inputGate_.publish(s);
}

void StripOverlay::checkInputHook() {
    POINT pt{};
    if (hookWanted_ && GetCursorPos(&pt)) inputHook_.checkAlive(pt, nowMs());
}

void StripOverlay::syncAfterInput() {
    const bool wasVisible = controller_.isVisible();
    controller_.tick(clockNow());
    if (captures_) {
        captures_->setInteractionBusy(controller_.isAnimating() || externalAnimating_ || !badgeFadeAnims_.empty());
    }
    updateCaptureSources();
    updateTimersAndVisibility();
    notifyHoverChangeIfNeeded();
    if (controller_.isVisible() && (!animTimerActive_ || !wasVisible)) {
        redraw(true);
    }
}

void StripOverlay::onPointerMessage() {
    const core::StripPointer p = inputGate_.takePointer(nowMs());
    // The time of the event, not of the message: a pointer that left the edge in time must not reveal the strip only
    // because this thread was busy.
    const double t = std::clamp(p.timeMs, lastControllerMs_, std::max(lastControllerMs_, nowMs()));
    lastControllerMs_ = t;
    const auto prevState = controller_.state();
    const GroupId prevHover = controller_.hoveredGroupId();
    const bool prevAnim = controller_.isAnimating();
    const bool prevDelay = controller_.nextTimerDelayMs(t) >= 0.0;
    controller_.onPointerMove(static_cast<float>(p.x), static_cast<float>(p.y), t);
    if (controller_.state() != prevState || controller_.hoveredGroupId() != prevHover || controller_.isAnimating() != prevAnim ||
        (controller_.nextTimerDelayMs(t) >= 0.0) != prevDelay) {
        syncAfterInput();
    }
    notifyHoverChangeIfNeeded();
}

void StripOverlay::onWheelMessage() {
    const int prevScroll = controller_.targetScroll();
    const int notches = inputGate_.wheelToApply();
    if (notches != 0) controller_.onWheel(notches, clockNow());
    inputGate_.wheelApplied(notches);
    publishInput();
    if (controller_.targetScroll() != prevScroll && scrollChangedCallback_) {
        scrollChangedCallback_(controller_.targetScroll());
    }
    if (notches != 0) syncAfterInput();
}

void StripOverlay::setScrollChangedCallback(std::function<void(int)> cb) {
    scrollChangedCallback_ = std::move(cb);
}

void StripOverlay::setDeviceRecoveredCallback(std::function<void(ID3D11Device*, CaptureService*)> cb) {
    deviceRecoveredCallback_ = std::move(cb);
}

bool StripOverlay::isDeviceLost() const noexcept {
    return !renderer_ || renderer_->isDeviceLost();
}

bool StripOverlay::recoverFromDeviceLost() {
    if (!hwnd_ || !renderer_) return false;
    const double now = nowMs();
    if (now - lastDeviceRecoveryMs_ < 500.0) return false;
    lastDeviceRecoveryMs_ = now;

    SD_LOG_WARN("strip", "D3D11 device lost/reset detected; rebuilding StripRenderer and CaptureService");
    const std::vector<CaptureSource> savedSources = lastSources_;
    // Release CaptureService first so all WGC pools/textures bound to the removed device are freed before recreating.
    captures_.reset();
    lastSources_.clear();

    if (!renderer_->reinitialize(hwnd_)) {
        SD_LOG_ERROR("strip", "StripRenderer reinitialize failed after GPU device loss");
        return false;
    }
    try {
        captures_ = std::make_unique<CaptureService>(renderer_->device(), hwnd_, kMsgCaptureDirty);
    } catch (...) {
        SD_LOG_ERROR("strip", "CaptureService recreate failed after GPU device loss");
        return false;
    }

    updateCaptureSources();
    if (lastSources_.empty() && !savedSources.empty()) {
        lastSources_ = savedSources;
        captures_->setSources(lastSources_);
    }
    captures_->update();
    for (const auto& src : lastSources_) {
        if (src.hwnd && src.captureAllowed && IsWindow(src.hwnd) && !IsIconic(src.hwnd)) {
            captures_->captureSnapshotNow(src.hwnd, src.pid, 20);
        }
    }

    ++deviceRecoveryCount_;
    SD_LOG_INFO("strip", "Recovered StripOverlay GPU pipeline (count=%llu)",
        static_cast<unsigned long long>(deviceRecoveryCount_));
    if (deviceRecoveredCallback_) {
        deviceRecoveredCallback_(renderer_->device(), captures_.get());
    }
    return true;
}

void StripOverlay::setTargetScroll(int target, bool animate) {
    if (!hwnd_) return;
    if (controller_.setTargetScroll(target, clockNow(), animate)) {
        publishInput();
        syncAfterInput();
    }
}

void StripOverlay::onDesktopClickMessage() {
    int sx = 0;
    int sy = 0;
    inputGate_.takeDesktopClick(sx, sy);
    if (desktopClickCallback_) {
        desktopClickCallback_(sx, sy);
    }
}

void StripOverlay::syncFromModel(const core::StageModel& model) {
    if (!hwnd_ || !captures_ || !renderer_) return;
    checkInputHook();

    std::vector<GroupId> nextOrder;
    std::unordered_map<GroupId, StripGroup> nextMap;
    std::unordered_map<GroupId, std::wstring> nextTitles;
    const auto& ordered = model.strip().orderedGroupIds;
    nextOrder.reserve(ordered.size());

    for (GroupId gid : ordered) {
        const Group* grp = model.findGroup(gid);
        if (!grp || grp->windows.empty()) continue;

        const bool isStowed = (!model.stage().groupId || *model.stage().groupId != gid);
        StripGroup sg;
        sg.reserve(grp->windows.size());
        std::wstring topTitle;
        for (WindowId wid : grp->windows) {
            const WindowItem* item = model.findWindow(wid);
            if (!item) continue;
            topTitle = item->title;
            const HWND target = reinterpret_cast<HWND>(static_cast<uintptr_t>(item->hwnd));
            const bool hasCachedSnap = static_cast<bool>(captures_->frame(target));
            const bool allowCapture = !item->flags.protectedContent && !IsIconic(target) &&
                (!isStowed || item->flags.isChromium || !hasCachedSnap);
            StripWindow sw{};
            sw.source = CaptureSource{ target, item->pid, allowCapture };
            sw.width = static_cast<float>(std::max(0, item->originalRect.width()));
            sw.height = static_cast<float>(std::max(0, item->originalRect.height()));
            sg.push_back(sw);
        }
        if (!sg.empty()) {
            nextOrder.push_back(gid);
            nextMap.emplace(gid, std::move(sg));
            nextTitles.emplace(gid, std::move(topTitle));
        }
    }

    std::vector<CaptureSource> nextAllModel;
    const auto allWids = model.allWindowIds();
    nextAllModel.reserve(allWids.size());
    for (WindowId wid : allWids) {
        if (const WindowItem* item = model.findWindow(wid)) {
            const HWND target = reinterpret_cast<HWND>(static_cast<uintptr_t>(item->hwnd));
            const bool isOnStage = model.stage().groupId && model.groupOfWindow(wid) == model.stage().groupId;
            const bool canStageWarm = isOnStage && !item->flags.protectedContent &&
                !IsIconic(target) && IsWindowVisible(target);
            nextAllModel.push_back(CaptureSource{ target, item->pid, canStageWarm });
        }
    }
    allModelSources_ = std::move(nextAllModel);

    const uint32_t prevW = widthPx_;
    const uint32_t prevH = heightPx_;
    const bool layoutChanged = !sameGroupMap(orderedGroupIds_, groupMap_, nextOrder, nextMap);
    orderedGroupIds_ = std::move(nextOrder);
    groupMap_ = std::move(nextMap);
    groupTitles_ = std::move(nextTitles);

    controller_.setGroups(orderedGroupIds_, clockNow());
    if (vramSleep_) {
        captureSourcesDirty_ = true;
        return;
    }
    updateCaptureSources();
    const bool frameUpdated = captures_->update();
    resizeOverlayToFit();
    const bool sizeChanged = (widthPx_ != prevW || heightPx_ != prevH);
    updateTimersAndVisibility();
    notifyHoverChangeIfNeeded();

    if (controller_.isVisible() && (layoutChanged || frameUpdated || sizeChanged)) {
        renderStripFrame();
    }
}

void StripOverlay::onDisplayChanged() {
    if (!hwnd_ || !renderer_) return;
    if (!updateMonitorMetrics()) return;
    const int monW = static_cast<int>(std::max<LONG>(1, monitorRect_.right - monitorRect_.left));
    const int monH = static_cast<int>(std::max<LONG>(1, monitorRect_.bottom - monitorRect_.top));
    controller_.setDisplayMetrics(monH, dpiScale_, monW);
    resizeOverlayToFit();
    if (vramSleep_) return;
    updateCaptureSources();
    updateTimersAndVisibility();
    notifyHoverChangeIfNeeded();
    if (controller_.isVisible()) redraw(true);
}

void StripOverlay::redraw(bool force) {
    if (vramSleep_ || !hwnd_ || !renderer_ || !captures_ || !controller_.isVisible()) return;
    const bool frameUpdated = captures_->update();
    if (!force && !frameUpdated) return;
    renderStripFrame();
}

void StripOverlay::renderStripFrame() {
    if (vramSleep_ || !hwnd_ || !renderer_ || !captures_ || !controller_.isVisible()) return;
    stripExclusionDirty_ = false;
    const auto visualStates = controller_.buildVisualStates();
    std::unordered_map<GroupId, float> badgeOpacities;
    if (!badgeFadeAnims_.empty()) {
        badgeOpacities.reserve(badgeFadeAnims_.size());
        for (const auto& [gid, anim] : badgeFadeAnims_) {
            badgeOpacities.emplace(gid, std::clamp(anim.value(), 0.0f, 1.0f));
        }
    }
    const std::vector<DrawCard> cards =
        buildAnimatedStripCards(groupMap_, visualStates, *captures_, dpiScale_, controller_.config().layout,
            excludedGroups_.empty() ? nullptr : &excludedGroups_,
            badgeOpacities.empty() ? nullptr : &badgeOpacities,
            hideTopBadgeGroups_.empty() ? nullptr : &hideTopBadgeGroups_,
            canvasOriginLocalX());
    // DwmFlush() on the frame pacer thread owns VSync timing; syncInterval=0 avoids double-VSync half-rate blocking.
    if (renderer_->draw(cards, dpiScale_, controller_.config().layout, nullptr, 0)) {
        ++drawCount_;
        const RenderFrameTiming t = renderer_->lastFrameTiming();
        ++perfFrames_;
        totalDrawCpuMs_ += t.drawCpuMs;
        totalPresentWaitMs_ += t.presentWaitMs;
        maxDrawCpuMs_ = std::max(maxDrawCpuMs_, t.drawCpuMs);
        maxPresentWaitMs_ = std::max(maxPresentWaitMs_, t.presentWaitMs);
    } else if (renderer_->isDeviceLost() && recoverFromDeviceLost() && captures_) {
        const std::vector<DrawCard> rebuiltCards =
            buildAnimatedStripCards(groupMap_, visualStates, *captures_, dpiScale_, controller_.config().layout,
                excludedGroups_.empty() ? nullptr : &excludedGroups_,
                badgeOpacities.empty() ? nullptr : &badgeOpacities,
                hideTopBadgeGroups_.empty() ? nullptr : &hideTopBadgeGroups_,
                canvasOriginLocalX());
        if (renderer_->draw(rebuiltCards, dpiScale_, controller_.config().layout, nullptr, 0)) {
            ++drawCount_;
            const RenderFrameTiming t = renderer_->lastFrameTiming();
            ++perfFrames_;
            totalDrawCpuMs_ += t.drawCpuMs;
            totalPresentWaitMs_ += t.presentWaitMs;
            maxDrawCpuMs_ = std::max(maxDrawCpuMs_, t.drawCpuMs);
            maxPresentWaitMs_ = std::max(maxPresentWaitMs_, t.presentWaitMs);
        }
    }
}

StripPerfStats StripOverlay::perfStats() const noexcept {
    StripPerfStats s{};
    s.frames = perfFrames_;
    if (perfFrames_ > 0) {
        s.avgDrawCpuMs = totalDrawCpuMs_ / static_cast<double>(perfFrames_);
        s.avgPresentWaitMs = totalPresentWaitMs_ / static_cast<double>(perfFrames_);
    }
    s.maxDrawCpuMs = maxDrawCpuMs_;
    s.maxPresentWaitMs = maxPresentWaitMs_;
    return s;
}

void StripOverlay::resetPerfStats() noexcept {
    perfFrames_ = 0;
    totalDrawCpuMs_ = 0.0;
    maxDrawCpuMs_ = 0.0;
    totalPresentWaitMs_ = 0.0;
    maxPresentWaitMs_ = 0.0;
}

void StripOverlay::injectTestPointer(float xPx, float yPx) {
    if (!hwnd_) return;
    controller_.onPointerMove(xPx, yPx, clockNow());
    syncAfterInput();
}

void StripOverlay::injectTestWheel(int deltaNotches) {
    if (!hwnd_ || deltaNotches == 0) return;
    controller_.onWheel(deltaNotches, clockNow());
    publishInput();
    syncAfterInput();
}

void StripOverlay::injectTestRevealNow() {
    if (!hwnd_) return;
    controller_.revealNow(clockNow());
    syncAfterInput();
}

LRESULT CALLBACK StripOverlay::wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    auto* self = reinterpret_cast<StripOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) return self->handleMessage(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT StripOverlay::handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case kMsgCaptureDirty: {
        if (vramSleep_) return 0;
        bool sourcesChanged = false;
        const bool frameUpdated = captures_ ? captures_->update(&updatedCaptureHwnds_, &sourcesChanged) : false;
        if (frameUpdated) {
            bool affectsVisibleStrip = sourcesChanged;
            if (!affectsVisibleStrip && controller_.isVisible()) {
                for (HWND hw : updatedCaptureHwnds_) {
                    if (visibleStripHwnds_.contains(hw)) {
                        affectsVisibleStrip = true;
                        break;
                    }
                }
            }
            if (affectsVisibleStrip) {
                captureDirtyPending_ = true;
                if (controller_.isVisible() && !animTimerActive_) {
                    captureDirtyPending_ = false;
                    renderStripFrame();
                }
            }
            if (captureDirtyCallback_) {
                captureDirtyCallback_();
            }
        }
        return 0;
    }
    case kMsgPointer:
        if (vramSleep_) { (void)inputGate_.takePointer(clockNow()); return 0; }
        onPointerMessage();
        return 0;
    case kMsgWheel:
        if (vramSleep_) { const int n = inputGate_.wheelToApply(); inputGate_.wheelApplied(n); return 0; }
        onWheelMessage();
        return 0;
    case kMsgDesktopClick:
        if (vramSleep_) { int sx = 0, sy = 0; inputGate_.takeDesktopClick(sx, sy); return 0; }
        onDesktopClickMessage();
        return 0;
    case kMsgAnimTick: {
        pacer_.acknowledgeAnimTick();
        if (vramSleep_) return 0;
        const double now = clockNow();
        if (perfdiag::enabled()) {
            static double lastTick = 0.0;
            const double t = perfdiag::nowMs();
            if (lastTick > 0.0 && t - lastTick > 12.0 && t - lastTick < 500.0) {
                perfdiag::logLine("strip tick gap %.1fms anim=%d ext=%d", t - lastTick,
                    controller_.isAnimating() ? 1 : 0, externalAnimating_ ? 1 : 0);
            }
            lastTick = t;
        }
        bool badgeChanged = false;
        for (auto it = badgeFadeAnims_.begin(); it != badgeFadeAnims_.end();) {
            badgeChanged = it->second.advance(now) || badgeChanged;
            if (!it->second.isActive() && it->second.value() >= 0.999f) {
                it = badgeFadeAnims_.erase(it);
            } else {
                ++it;
            }
        }
        if (controller_.isAnimating() || externalAnimating_) anim_activity::markFrame();
        const auto prevState = controller_.state();
        const int prevScrollBucket = static_cast<int>(std::floor(controller_.scrollPos()));
        const bool animChanged = controller_.tick(now);
        const bool scrollCrossedSlot = (static_cast<int>(std::floor(controller_.scrollPos())) != prevScrollBucket);
        if (animTickCallback_) {
            animTickCallback_(now, pacer_.dwmFlushCount());
        }
        if (captures_) {
            captures_->setInteractionBusy(controller_.isAnimating() || externalAnimating_ || !badgeFadeAnims_.empty());
        }
        if (captureSourcesDirty_ || controller_.state() != prevState || scrollCrossedSlot) {
            updateCaptureSources();
        }
        updateTimersAndVisibility();
        notifyHoverChangeIfNeeded();
        const bool captureReady = captureDirtyPending_ && controller_.isVisible();
        if ((animChanged || badgeChanged || stripExclusionDirty_ || captureReady) && controller_.isVisible()) {
            captureDirtyPending_ = false;
            renderStripFrame();
        }
        return 0;
    }
    case kMsgDelayTick: {
        pacer_.acknowledgeDelayTick();
        delayTimerActive_ = false;
        armedDelayDeadlineMs_ = 0.0;
        const bool animChanged = controller_.tick(clockNow());
        updateCaptureSources();
        updateTimersAndVisibility();
        notifyHoverChangeIfNeeded();
        if (animChanged && controller_.isVisible()) {
            redraw(true);
        }
        return 0;
    }
    case WM_NCHITTEST: {
        if (cardPress_.active) return HTCLIENT;
        const int sx = static_cast<int>(static_cast<short>(LOWORD(lp)));
        const int sy = static_cast<int>(static_cast<short>(HIWORD(lp)));
        if (!hitTestCardAtScreenPoint(sx, sy).has_value()) {
            return HTTRANSPARENT;
        }
        return HTCLIENT;
    }
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_LBUTTONDOWN:
        handleLeftButtonDown(static_cast<int>(static_cast<short>(LOWORD(lp))),
            static_cast<int>(static_cast<short>(HIWORD(lp))));
        return 0;
    case WM_MOUSEMOVE:
        if (cardPress_.active) {
            POINT pt{
                static_cast<int>(static_cast<short>(LOWORD(lp))),
                static_cast<int>(static_cast<short>(HIWORD(lp)))
            };
            ClientToScreen(hwnd_, &pt);
            if (!cardPress_.dragStarted) {
                const float dx = static_cast<float>(pt.x - cardPress_.downScreen.x);
                const float dy = static_cast<float>(pt.y - cardPress_.downScreen.y);
                const float towardStageSign = controller_.config().layout.rightSide ? -1.0f : 1.0f;
                const float dxTowardStage = dx * towardStageSign;
                const float dist = std::hypot(dx, dy);
                if (dxTowardStage >= 9.0f * dpiScale_ || dist >= 10.0f * dpiScale_) {
                    KillTimer(hwnd_, kTimerCardLongPress);
                    cardPress_.dragStarted = true;
                    if (cardPullBeginCallback_) {
                        cardPullBeginCallback_(cardPress_.groupId, cardPress_.layers, pt.x, pt.y);
                    }
                }
            } else if (cardPullMoveCallback_) {
                cardPullMoveCallback_(pt.x, pt.y);
            }
            return 0;
        }
        break;
    case WM_LBUTTONUP:
        if (cardPress_.active) {
            handleLeftButtonUp(static_cast<int>(static_cast<short>(LOWORD(lp))),
                static_cast<int>(static_cast<short>(HIWORD(lp))));
            return 0;
        }
        break;
    case WM_TIMER:
        if (wp == kTimerCardLongPress) {
            KillTimer(hwnd_, kTimerCardLongPress);
            const int primaryBtnVk = (GetSystemMetrics(SM_SWAPBUTTON) != 0) ? VK_RBUTTON : VK_LBUTTON;
            if (cardPress_.active && !cardPress_.dragStarted && (GetAsyncKeyState(primaryBtnVk) & 0x8000) != 0) {
                POINT pt{};
                if (!GetCursorPos(&pt)) pt = cardPress_.downScreen;
                cardPress_.dragStarted = true;
                if (cardPullBeginCallback_) {
                    cardPullBeginCallback_(cardPress_.groupId, cardPress_.layers, pt.x, pt.y);
                }
            }
            return 0;
        }
        break;
    case WM_CAPTURECHANGED:
        if (cardPress_.active) {
            cancelCardPress(true);
            return 0;
        }
        break;
    case WM_RBUTTONDOWN:
        if (cardPress_.active) {
            cancelCardPress(true);
            return 0;
        }
        break;
    case WM_RBUTTONUP:
        if (cardPress_.active) return 0;
        handleRightButtonUp(static_cast<int>(static_cast<short>(LOWORD(lp))),
            static_cast<int>(static_cast<short>(HIWORD(lp))));
        return 0;
    case WM_DPICHANGED:
        onDisplayChanged();
        return 0;
    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        break;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace stagedeck::visual
