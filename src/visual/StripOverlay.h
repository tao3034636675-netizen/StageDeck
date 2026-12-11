#pragma once

#include "common/LayoutTokens.h"
#include "core/StageModel.h"
#include "core/StripController.h"
#include "visual/StripInputHook.h"
#include "visual/StripScene.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace stagedeck::visual {

struct CardLayerGeometry {
    HWND hwnd = nullptr;
    uint32_t pid = 0;
    RectF screenRect{};
    float tilt = 0.0f;
    float slideX = 0.0f;
    float pivotOffsetX = 0.0f;
    float radius = 0.0f;
    float opacity = 1.0f;
};

struct StripPerfStats {
    uint64_t frames = 0;
    double avgDrawCpuMs = 0.0;
    double maxDrawCpuMs = 0.0;
    double avgPresentWaitMs = 0.0;
    double maxPresentWaitMs = 0.0;
};

// Dedicated VSync/delay pacing thread for StripOverlay.
// Sleeps on kernel objects (0 timers, 0 wakeups, 0 redraws) when hidden/idle;
// during active animation waits on DwmFlush() and coalesced-posts kMsgAnimTick without touching
// controller or renderer state and without waiting on the UI thread.
class StripFramePacer {
public:
    StripFramePacer() = default;
    ~StripFramePacer();

    StripFramePacer(const StripFramePacer&) = delete;
    StripFramePacer& operator=(const StripFramePacer&) = delete;

    bool start(HWND target, UINT animMsg, UINT delayMsg);
    void stop();

    void setAnimating(bool active) noexcept;
    void armDelay(double delayMs) noexcept;
    void cancelDelay() noexcept;
    void acknowledgeAnimTick() noexcept { animPosted_.store(false, std::memory_order_release); }
    void acknowledgeDelayTick() noexcept { delayPosted_.store(false, std::memory_order_release); }

    bool isRunning() const noexcept { return thread_.joinable(); }
    DWORD threadId() const noexcept { return threadId_.load(std::memory_order_acquire); }
    uint64_t wakeCount() const noexcept { return wakeCount_.load(std::memory_order_relaxed); }
    uint64_t dwmFlushCount() const noexcept { return dwmFlushCount_.load(std::memory_order_relaxed); }

private:
    void threadMain(HANDLE ready);

    HWND target_ = nullptr;
    UINT animMsg_ = 0;
    UINT delayMsg_ = 0;
    HANDLE wakeEvent_ = nullptr;
    HANDLE delayTimer_ = nullptr;

    std::atomic<bool> stopRequested_{ false };
    std::atomic<bool> animating_{ false };
    std::atomic<bool> animPosted_{ false };
    std::atomic<bool> delayArmed_{ false };
    std::atomic<bool> delayPosted_{ false };
    std::atomic<uint64_t> delayGen_{ 0 };
    std::atomic<uint64_t> wakeCount_{ 0 };
    std::atomic<uint64_t> dwmFlushCount_{ 0 };
    std::atomic<DWORD> threadId_{ 0 };
    std::thread thread_;
};

// Interactive card strip overlay (Phase 2 static rendering + Phase 3 slide-in, 3D tilt, slide-out, hover, scroll).
// Read-only with respect to desktop windows; zero draws and zero active WGC sessions when hidden/idle.
class StripOverlay {
public:
    StripOverlay();
    ~StripOverlay();

    StripOverlay(const StripOverlay&) = delete;
    StripOverlay& operator=(const StripOverlay&) = delete;

    bool start(const core::StripControllerConfig& config = {}, bool enableMouseHook = true,
        bool allowOverlayCaptureForTest = false);
    bool start(const layout::LayoutTokens& tokens) {
        core::StripControllerConfig cfg{};
        cfg.mode = core::StripDisplayMode::AlwaysVisible;
        cfg.layout = tokens;
        return start(cfg, false, false);
    }
    void stop();

    // Synchronizes group list & window metadata from StageModel without mutating any tracked window.
    void syncFromModel(const core::StageModel& model);

    // Recomputes monitor bounds & DPI after display/DPI/work-area changes and redraws if visible.
    void onDisplayChanged();

    bool isRunning() const noexcept { return hwnd_ != nullptr; }
    HWND hwnd() const noexcept { return hwnd_; }
    uint64_t drawCount() const noexcept { return drawCount_; }
    StripPerfStats perfStats() const noexcept;
    void resetPerfStats() noexcept;
    void injectTestPointer(float xPx, float yPx);
    void injectTestWheel(int deltaNotches);
    void injectTestRevealNow();
    const core::StripController& controller() const noexcept { return controller_; }
    // False when the mouse hook was wanted but is not installed: edge reveal and wheel do not work.
    bool inputHealthy() const noexcept { return !hookWanted_ || inputHook_.installed(); }
    const StripInputHook& inputHook() const noexcept { return inputHook_; }
    StripInputHook& inputHookForTest() noexcept { return inputHook_; }
    uint64_t pacerWakeCount() const noexcept { return pacer_.wakeCount(); }
    const StripFramePacer& pacerForTest() const noexcept { return pacer_; }

    // Phase 4 flight & click integration helpers (leave StripFramePacer untouched).
    ID3D11Device* d3dDevice() const noexcept;
    CaptureService* captureService() noexcept { return captures_.get(); }
    const CaptureService* captureService() const noexcept { return captures_.get(); }
    bool isDeviceLost() const noexcept;
    bool recoverFromDeviceLost();
    uint64_t deviceRecoveryCount() const noexcept { return deviceRecoveryCount_; }
    void setDeviceRecoveredCallback(std::function<void(ID3D11Device*, CaptureService*)> cb);
    void checkInputHook();
    RECT monitorRect() const noexcept { return monitorRect_; }
    float dpiScale() const noexcept { return dpiScale_; }
    double currentClockMs() noexcept { return clockNow(); }
    uint64_t dwmFlushCount() const noexcept { return pacer_.dwmFlushCount(); }

    void setExternalAnimating(bool active);
    void setAnimTickCallback(std::function<void(double nowMs, uint64_t dwmFlushCount)> cb);
    void setCaptureDirtyCallback(std::function<void()> cb);
    void setCardClickCallback(
        std::function<void(GroupId groupId, int slotIndex, std::vector<CardLayerGeometry> startLayers)> cb);
    void setCardPullCallbacks(
        std::function<void(GroupId groupId, std::vector<CardLayerGeometry> startLayers, int screenX, int screenY)> onBegin,
        std::function<void(int screenX, int screenY)> onMove,
        std::function<void(int screenX, int screenY, bool cancelled)> onEnd);
    void setDesktopClickCallback(std::function<void(int screenX, int screenY)> cb);
    void setCaptureDesktopClicks(bool enable);
    void setCardContextMenuCallback(std::function<void(GroupId groupId, int screenX, int screenY)> cb);
    void setHoverChangedCallback(std::function<void(GroupId hoveredGroupId)> cb);
    void setScrollChangedCallback(std::function<void(int targetScroll)> cb);
    void setTargetScroll(int target, bool animate = true);
    void setHoverShowTitle(bool enable);
    void setControllerConfig(const core::StripControllerConfig& config);
    void setDesktopVisibleContext(bool desktopOrEmptyStage);
    void setFullscreenHidden(bool hidden);
    void setVramSleep(bool sleeping);
    bool isVramSleeping() const noexcept { return vramSleep_; }
    bool toggleHotkeyReveal();
    void setTargetMonitor(HMONITOR mon) noexcept { targetMonitor_ = mon; }
    void setExcludedGroups(std::unordered_set<GroupId> groups);
    void setHideTopBadgeGroups(std::unordered_set<GroupId> groups);
    void setExtraCaptureSources(std::vector<CaptureSource> sources);
    void triggerBadgeFadeIn(GroupId groupId);
    void forceRedrawNow();
    void setDisplayMode(core::StripDisplayMode mode) {
        auto cfg = controller_.config();
        cfg.mode = mode;
        setControllerConfig(cfg);
    }
    void notifyDragMove(float screenX, float screenY, double nowMs);
    void notifyDragEnd(float screenX, float screenY, double nowMs);
    void notifyStripPullPointer(int screenX, int screenY);
    void releaseCardPressWithoutCallback();
    void setTopBarWindows(HWND barHwnd, HWND popupHwnd) noexcept {
        topBarHwnd_ = barHwnd;
        topBarPopupHwnd_ = popupHwnd;
    }

    bool snapshotGroupCardGeometry(
        GroupId groupId,
        std::vector<CardLayerGeometry>& outLayers,
        int* outSlotIndex = nullptr) const;
    bool computeSlotCardGeometry(
        const std::vector<CaptureSource>& groupWindows,
        int visibleSlotIndex,
        std::vector<CardLayerGeometry>& outLayers,
        float targetTilt,
        float targetSlideX) const;
    std::optional<GroupId> hitTestCardAtScreenPoint(
        int screenX,
        int screenY,
        int* outSlotIndex = nullptr) const;
    bool injectTestClickGroup(GroupId groupId);

private:
    static constexpr UINT kMsgCaptureDirty = WM_APP + 50;
    static constexpr UINT kMsgPointer      = WM_APP + 51;
    static constexpr UINT kMsgWheel        = WM_APP + 52;
    static constexpr UINT kMsgAnimTick     = WM_APP + 53;
    static constexpr UINT kMsgDelayTick    = WM_APP + 54;
    static constexpr UINT kMsgDesktopClick = WM_APP + 55;
    static constexpr UINT_PTR kTimerCardLongPress = 101;
    static constexpr UINT kCardLongPressMs = 200;

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    double nowMs() const noexcept;
    double clockNow() noexcept;
    void onPointerMessage();
    void onWheelMessage();
    void onDesktopClickMessage();
    void syncAfterInput();
    void publishInput() noexcept;
    bool updateMonitorMetrics();
    bool resizeOverlayToFit();
    void updateCaptureSources();
    void updateTimersAndVisibility();
    void updateHitTestExStyle();
    void handleLeftButtonDown(int clientX, int clientY);
    void handleLeftButtonUp(int clientX, int clientY);
    void cancelCardPress(bool fireCancelEnd);
    void handleRightButtonUp(int clientX, int clientY);
    void notifyHoverChangeIfNeeded();
    void updateHoverTitlePill();
    float canvasOriginLocalX() const noexcept;
    void redraw(bool force);
    void renderStripFrame();

    core::StripController controller_;
    bool winrtInitialized_ = false;
    bool overlayShown_ = false;
    bool animTimerActive_ = false;
    bool delayTimerActive_ = false;
    double armedDelayDeadlineMs_ = 0.0;
    bool hookWanted_ = false;
    double lastControllerMs_ = 0.0; // The controller's time never goes back, although input events carry their own time.

    HWND hwnd_ = nullptr;
    HMONITOR targetMonitor_ = nullptr;
    HWND topBarHwnd_ = nullptr;
    HWND topBarPopupHwnd_ = nullptr;
    core::StripInputGate inputGate_;
    StripInputHook inputHook_;
    StripFramePacer pacer_;
    RECT monitorRect_{};
    RECT virtualRect_{};
    float dpiScale_ = 1.0f;
    uint32_t widthPx_ = 0;
    uint32_t heightPx_ = 0;
    double qpcFreqMs_ = 1.0;

    std::unique_ptr<StripRenderer> renderer_;
    std::unique_ptr<CaptureService> captures_;

    std::vector<GroupId> orderedGroupIds_;
    std::unordered_map<GroupId, StripGroup> groupMap_;
    std::unordered_map<GroupId, std::wstring> groupTitles_;
    std::vector<CaptureSource> allModelSources_;
    std::vector<CaptureSource> lastSources_;
    std::unordered_set<GroupId> excludedGroups_;
    std::unordered_set<GroupId> hideTopBadgeGroups_;
    std::vector<CaptureSource> extraCaptureSources_;
    std::unordered_set<HWND> visibleStripHwnds_;
    std::vector<HWND> updatedCaptureHwnds_;
    std::unordered_map<GroupId, core::AnimatedScalar> badgeFadeAnims_;
    bool externalAnimating_ = false;
    bool clickThrough_ = true;
    bool stripExclusionDirty_ = false;
    bool captureSourcesDirty_ = true;
    bool captureDirtyPending_ = false;
    bool captureDesktopClicks_ = false;
    bool hoverShowTitle_ = false;
    bool vramSleep_ = false;
    GroupId lastNotifiedHoverGroup_ = 0;
    GroupId pillRenderedGroup_ = 0;
    std::wstring pillRenderedTitle_;
    int pillRenderedW_ = 0;
    int pillRenderedH_ = 0;
    int pillLastX_ = 0;
    int pillLastY_ = 0;
    HWND titlePillHwnd_ = nullptr;
    std::function<void(double nowMs, uint64_t dwmFlushCount)> animTickCallback_;
    std::function<void()> captureDirtyCallback_;
    std::function<void(GroupId, int, std::vector<CardLayerGeometry>)> cardClickCallback_;
    std::function<void(GroupId, std::vector<CardLayerGeometry>, int, int)> cardPullBeginCallback_;
    std::function<void(int, int)> cardPullMoveCallback_;
    std::function<void(int, int, bool)> cardPullEndCallback_;
    std::function<void(int, int)> desktopClickCallback_;
    std::function<void(GroupId, int, int)> cardContextMenuCallback_;
    std::function<void(GroupId)> hoverChangedCallback_;
    std::function<void(int)> scrollChangedCallback_;
    std::function<void(ID3D11Device*, CaptureService*)> deviceRecoveredCallback_;
    double lastDeviceRecoveryMs_ = -1e9;
    uint64_t deviceRecoveryCount_ = 0;

    struct PendingCardPress {
        bool active = false;
        bool dragStarted = false;
        GroupId groupId = 0;
        int slotIndex = -1;
        POINT downScreen{};
        std::vector<CardLayerGeometry> layers;
    } cardPress_{};
    uint64_t drawCount_ = 0;
    uint64_t perfFrames_ = 0;
    double totalDrawCpuMs_ = 0.0;
    double maxDrawCpuMs_ = 0.0;
    double totalPresentWaitMs_ = 0.0;
    double maxPresentWaitMs_ = 0.0;
};

} // namespace stagedeck::visual
