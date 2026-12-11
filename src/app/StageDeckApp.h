#pragma once

#include "common/AppSettings.h"
#include "core/DragController.h"
#include "core/FlightController.h"
#include "core/StageModel.h"
#include "app/PendingHandoff.h"
#include <array>
#include <unordered_map>
#include "window/RescueService.h"
#include "window/SafeCalls.h"
#include "window/WindowMover.h"
#include "window/WindowTracker.h"

#include <windows.h>

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace stagedeck::visual {
struct CardLayerGeometry;
class CaptureService;
class DesktopDrawerOverlay;
class FlightOverlay;
class RightDockOverlay;
class SettingsWindow;
class StripOverlay;
struct TopBarCallbacks;
class TopBarOverlay;
}

namespace stagedeck::app {

enum ExitCode : int {
    kExitOk = 0,
    kExitInternal = 1,
    kExitAlreadyRunning = 2,
    kExitDryRunLeftover = 3,
    kExitHideRefused = 4,
    kExitTrackerFailed = 5,
    kExitWatchdogNotReady = 6,
    kExitJournalDamaged = 20,
    kExitRestoreFailed = 21,
    kExitBadArguments = 64,
};

struct AppOptions {
    bool dryRun = true;
    bool enableStrip = false; // Card strip preview (keeps dryRun=true by default).
    bool stripAlwaysVisible = false; // --strip-mode always (default is auto-hide per Section 5).
    bool enableDesktopBlankStow = false; // Phase 4 design section 1: OFF by default.
    bool reducedMotion = false;
    bool rescueOnly = false; // --rescue / --recover
    bool realWindows = false;
    bool enableWatchdog = true;
    bool enableTray = true;
    bool enableHotkey = true;
    int  runDurationMs = 0; // 0 = run until exit/WM_CLOSE/Ctrl+C.

    std::wstring journalPath;
    std::wstring logPath;
    std::wstring watchdogLogPath;
    std::wstring instanceTag;
    std::wstring readyEventName;
    DWORD waitForExitPid = 0;
    std::wstring hotkeySpecStr = L"Ctrl+Alt+Shift+R";
    std::wstring settingsPath;
    std::vector<DWORD> allowedPids;
    std::vector<HWND> allowedHwnds;
    std::vector<std::wstring> allowedProcessNames;
    std::vector<std::wstring> excludedProcesses;

#ifdef STAGEDECK_TEST_HOOKS
    bool hideAllAllowedTestMode = false;
    int  testShiftAfterStylePx = 0;
    int  testHangAfterHideMs = 0;
    win::CrashInjectionPoint crashPoint = win::CrashInjectionPoint::None;
    bool testAllowOverlayCapture = false;
    bool testDisableMouseHook = false;
    float testDurationScale = 1.0f;
    bool testLinearCurves = false;
    float testTiltAngleDeg = -1.0f;
    bool testFlightLinear = false;
    float testFlightDurationScale = 1.0f;
    bool testFlightDelayOutgoing = false;
    bool testFlightDropVelocity = false;
    bool testFlightKeepShadow = false;
    bool testFlightEarlyDrop = false;
    float testFlightOffsetPx = 0.0f;
    bool testFlightDoubleBlend = false;
    int  testFlightCrashPoint = 0; // 1 = mid_flight, 2 = after_restore_overlay
    bool testIsolatedNoFg = false;
#endif
};

class StageDeckApp {
public:
    explicit StageDeckApp(AppOptions opts);
    ~StageDeckApp();

    StageDeckApp(const StageDeckApp&) = delete;
    StageDeckApp& operator=(const StageDeckApp&) = delete;

    int run();

    // kMsgTest* are only handled in STAGEDECK_TEST_HOOKS builds; see docs/phase1_contract.md section 6.
    static constexpr UINT kMsgTrayIcon        = WM_APP + 10;
    static constexpr UINT kMsgTestHideAllowed = WM_APP + 12;
    static constexpr UINT kMsgTestRestoreAll  = WM_APP + 13;
    static constexpr UINT kMsgTestCycle       = WM_APP + 14;
    static constexpr UINT kMsgTestQuery       = WM_APP + 15;
    static constexpr UINT kMsgTestStripPointer   = WM_APP + 22;
    static constexpr UINT kMsgTestStripWheel     = WM_APP + 23;
    static constexpr UINT kMsgTestStripReveal    = WM_APP + 24;
    static constexpr UINT kMsgTestStripResetPerf = WM_APP + 25;
    static constexpr UINT kMsgTestStripQuery     = WM_APP + 26;
    static constexpr UINT kMsgTestPendingBegin = WM_APP + 27;
    static constexpr UINT kMsgTestPendingAction = WM_APP + 28;
    static constexpr UINT kMsgTestPendingQuery = WM_APP + 29;
    static constexpr UINT kMsgTestClickGroup = WM_APP + 31;
    static constexpr UINT kMsgTestStowStage = WM_APP + 32;
    static constexpr UINT kMsgTestFlightQuery = WM_APP + 33;
    static constexpr UINT kMsgTestDragBegin = WM_APP + 34;
    static constexpr UINT kMsgTestDragMove  = WM_APP + 35;
    static constexpr UINT kMsgTestDragEnd   = WM_APP + 36;
    static constexpr UINT kMsgTestDragQuery = WM_APP + 37;
    static constexpr UINT kMsgTestTopBarClick  = WM_APP + 39;
    static constexpr UINT kMsgTestTopBarMove   = WM_APP + 40;
    static constexpr UINT kMsgTestTopBarAction = WM_APP + 41;
    static constexpr UINT kMsgTestTopBarQuery  = WM_APP + 44;
    static constexpr UINT kMsgTestStripPull    = WM_APP + 45;
    static constexpr UINT kMsgVramSleep        = WM_APP + 100; // 0x8064: Game-mode GPU/VRAM sleep (no exit, windows/groups intact)
    static constexpr UINT kMsgVramWake         = WM_APP + 101; // 0x8065: Game-mode GPU/VRAM wake
    static constexpr UINT kMsgVramQuery        = WM_APP + 102; // 0x8066: Returns 1 if VRAM sleeping, 0 otherwise
    static constexpr UINT kIdmRescue          = 1001;
    static constexpr UINT kIdmToggleStaging   = 1002;
    static constexpr UINT kIdmExit            = 1003;
    static constexpr UINT kIdmToggleStripMode = 1004;
    static constexpr UINT kIdmCycleTopBarMode = 1005;
    static constexpr UINT kIdmOpenSettings    = 1006;
    static constexpr UINT kIdmRestartElevated = 1007;
    static constexpr int  kHotkeyToggleStrip  = 0x5344;

private:
    enum class WatchdogPhase {
        Disabled,       // --no-watchdog
        EvictingOld,    // Another watchdog still holds the mutex; takeover requested.
        Starting,       // Spawned, waiting for its ready event.
        Ready,          // Only this phase allows hiding.
        LostAtEndSession,
        Unavailable,    // Everything was restored, staging is paused.
    };

    // While one is alive the mover is changing windows; sent messages that re-enter us must not touch its tables.
    struct BusyGuard {
        StageDeckApp& app;
        explicit BusyGuard(StageDeckApp& a) : app(a) { ++app.busy_; }
        ~BusyGuard() { if (--app.busy_ == 0) app.afterBusy(); }
        BusyGuard(const BusyGuard&) = delete;
        BusyGuard& operator=(const BusyGuard&) = delete;
    };

    static constexpr UINT kMsgDeferredRescue = WM_APP + 20;
    static constexpr UINT kMsgDeferredRestore = WM_APP + 21;
    static constexpr UINT_PTR kTimerDisplay = 1;
    static constexpr UINT_PTR kTimerMenuPoll = 2;
    static constexpr UINT_PTR kTimerRestoreRetry = 3;
    static constexpr UINT_PTR kTimerStowVerify = 4;

    static LRESULT CALLBACK mainWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    int  runRescueOnly();
    int  startUp();
    void messageLoop();
    bool checkHideAuthorization(win::WindowTrackerConfig& tcfg, int& exitCode);
    bool dryRunLeftoverCheck();
    void signalReadyEvent();

    bool createMainWindow();
    bool installTrayIcon();
    void removeTrayIcon();
    void showTrayContextMenu();
    void notifyUser(const wchar_t* text);

    // Watchdog life cycle; every step is non-blocking so rescue and foreground handling stay responsive.
    bool waitForWatchdog(bool serviceRescue);
    void startWatchdog();
    void launchOrEvict();
    bool handOverToWatchdog();
    bool budgetExhausted();
    bool watchdogAlive() const;
    void spawnWatchdog();
    void stepWatchdog();
    void onWatchdogLost(DWORD exitCode, const char* when);
    void onWatchdogUnavailable(const char* why);
    void terminateWatchdogChild();
    void closeWatchdogHandles();
    DWORD watchdogWaitMs() const;
    bool canHide() const;
    bool rescuePending() const;

    enum class HandoffEnd : int { None = 0, Cancelled = 1, Timeout = 2, Identity = 3, Error = 4,
        ExternalForeground = 5, Complete = 6 };
    struct RawForeground {
        HWND hwnd = nullptr;
        DWORD eventTick = 0;
        uint64_t transaction = 0;
    };
    static constexpr UINT kMsgPendingForeground = WM_APP + 30;
    static constexpr UINT kMsgDragHookEvent     = WM_APP + 38;
    static void CALLBACK pendingForegroundProc(HWINEVENTHOOK hook, DWORD event, HWND hwnd,
        LONG object, LONG child, DWORD thread, DWORD tick);
    static void CALLBACK moveSizeEventProc(HWINEVENTHOOK hook, DWORD event, HWND hwnd,
        LONG object, LONG child, DWORD thread, DWORD tick);
    bool registerPendingHandoff(HWND target, uint64_t transaction);
    bool beginPendingHandoff(HWND target, uint64_t transaction);
    void clearPendingHandoff();
    void endPendingHandoff(HandoffEnd reason);
    void servicePendingHandoff();
    bool deferPendingForeground(HWND target);
    DWORD pendingHandoffWaitMs() const;

    struct CachedVisualInfo {
        RectF extRect{};
        float cornerRadius = 0.0f;
        bool hasDwmShadow = false;
        bool isMaximized = false;
        bool isUlw = false;
        bool hasLwa = false;
        uint8_t lwaAlpha = 255;
        bool hasColorKey = false;
        uint32_t colorKeyRgb = 0;
    };
    struct ChromiumWakeWatch {
        uint64_t baselineSeq = 0;
        int64_t clickQpc = 0;
        int64_t fgQpc = 0;
        bool logged = false;
    };

    void refreshCachedVisualInfo(HWND hw, const WindowItem* item = nullptr);
    CachedVisualInfo resolveVisualInfo(HWND hw, bool allowRefresh = true) const;
    static void resolveFlightTranslucentParams(
        const CachedVisualInfo& vis,
        const visual::CaptureService* captures,
        HWND hw,
        float& outContentOpacity,
        bool& outEffColorKey) noexcept;
    RectF visibleExtRectForWindow(HWND hw, const CachedVisualInfo& info) const;
    std::vector<core::FlightWindowSpec> buildOutgoingFlightSpecs(
        GroupId groupId,
        const std::vector<GroupId>& orderedAfterCommit,
        int scrollIndexAfterCommit,
        bool stripVisibleNow);
    bool hideGroupForFlight(GroupId groupId, std::vector<HWND>& outHiddenHere);
    void onCardClicked(GroupId targetGroupId, int slotIndex, std::vector<visual::CardLayerGeometry> startLayers);
    bool onStowStageRequested();
    void onFlightTick(double nowMs, uint64_t dwmFlushCount);
    void onFlightCaptureDirty();
    void cancelActiveFlight(const char* why, int reasonCode = 1);
    void syncFlightOverlayAndCaptures();
    void seedStartupSnapshots();
    bool isPrematurelyExposed(HWND hw) const;
    bool hasExternalDragOrResize(HWND hw) const;
    void checkChromiumWakeFrames(const char* sourceTag);

    // Phase 5 window-drag (shrink, stow, merge, new card at slot 0, split, cancel)
    bool beginWindowDrag(HWND target, float grabX, float grabY, bool simulatedByTest);
    bool updateWindowDragMove(float screenX, float screenY, bool syncOverlay = true);
    bool endWindowDrag(float screenX, float screenY);
    bool cancelWindowDrag();
    void abortActiveDragCleanup(bool restoreWindow);
    void finalizePendingDragTail();
    void stowDraggedWindowAtPreDragRect(HWND hw, WindowId wid);
    void transferForegroundAfterStow(HWND stowedHwnd);
    void restartWatchdogForHotkeyChange();
    void onMoveSizeHookMessage(WPARAM wp, LPARAM lp);

    // Strip card long-press / rightward drag into current stage (add group to active stage)
    struct StripPullLayer {
        WindowId hwnd = 0;
        RectF startCardRect{};
        RectF destStageRect{};
        float startRadius = 16.0f;
        float destRadius = 12.0f;
        float startTilt = 1.0f;
        float startSlideX = 0.0f;
        float startPivotOffsetX = 0.0f;
        float contentOpacity = 1.0f;
        bool hasColorKey = false;
        uint32_t colorKeyRgb = 0;
        bool hasDwmShadow = true;
        bool isTranslucent = false;
        bool isUlw = false;
        bool isMaximized = false;
    };
    struct StripPullState {
        enum class Phase : uint8_t { Idle = 0, Dragging, ReturningToStrip };
        Phase phase = Phase::Idle;
        GroupId groupId = 0;
        float cursorX = 0.0f;
        float cursorY = 0.0f;
        float grabAnchorU = 0.5f;
        float grabAnchorV = 0.5f;
        core::AnimatedScalar expandAnim{ 0.0f };
        core::AnimatedScalar mergeHoverAnim{ 0.0f };
        core::AnimatedScalar returnAnim{ 0.0f };
        double returnDurationMs = 190.0;
        RectF returnStartTopRect{};
        float returnStartRadius = 16.0f;
        float returnStartTilt = 0.0f;
        bool insideStripZone = true;
        GroupId mergeTargetGroupId = 0;
        std::vector<StripPullLayer> layers;
    };
    visual::StripOverlay* stripOverlayForStripZone(int screenX, int screenY) const noexcept;
    bool isCursorInsideStripZone(int screenX, int screenY) const noexcept;
    GroupId resolveStripCardMergeTarget(int screenX, int screenY, GroupId draggedGroupId) const;
    void updateStripPullMergeTarget(double nowMs);
    RectF computePulledTopRectAt(float cursorX, float cursorY, float expandProgress, float mergeHoverProgress = 0.0f) const noexcept;
    std::vector<core::FlightRenderItem> buildStripPullRenderItems() const;
    bool beginStripCardPull(GroupId groupId, std::vector<visual::CardLayerGeometry> startLayers, int screenX, int screenY);
    bool updateStripCardPullMove(int screenX, int screenY);
    bool endStripCardPull(int screenX, int screenY, bool cancelled);
    void clearStripPullState();

#ifdef STAGEDECK_TEST_HOOKS
    LRESULT testClickGroup(WPARAM wp, LPARAM lp);
    LRESULT testFlightQuery(int key, LPARAM lp) const;
    LRESULT testDragQuery(int key, LPARAM lp) const;
    LRESULT testTopBarQuery(int key, LPARAM lp) const;
#endif

    void removeEmptyJournalDirectory() const;
    void loadAndApplyStartupSettings();
    void applyRuntimeSettings(const config::AppSettings& next, bool persistToDisk);
    void openSettingsDialog();
    void syncAutoStartShortcut(bool enabled);
    visual::TopBarCallbacks buildTopBarCallbacks(bool isPrimary = true);
    void applyTopBarSettingsToOverlay(visual::TopBarOverlay& tb, const RECT& monRect, float dpiScale);
    void syncSecondaryMonitorHosts();
    void stopSecondaryMonitorHosts();
    void onDesktopBlankClicked(int screenX, int screenY);
    void registerToggleHotkey();
    void unregisterToggleHotkey();
    void syncStripDesktopContext();
    void syncDesktopDrawerVisibility();
    void syncFullscreenSuppression();
    void enterVramSleep();
    void exitVramSleep();
    bool pinWindowToRightDockShortcut(HWND hw);
    bool activateOrLaunchRightShortcut(const core::RightPinnedShortcut& sc);
    void persistRightPinnedShortcuts(std::vector<core::RightPinnedShortcut> shortcuts);
    void persistDesktopDrawerItemOrder(std::vector<std::wstring> orderedIds);
    std::vector<std::wstring> buildEffectiveExcludedProcesses() const;
    void applyDesktopIconsVisibility(bool forceRestore = false);
    void autoPauseBackgroundMediaIfEnabled();
    void onStripCardContextMenu(GroupId groupId, int screenX, int screenY);
    void serviceKernelObjects();
    void serviceRescueEvent();
    void drainTracker();
    void afterBusy();
    void finishShutdown(bool sessionEnd);
    bool restoreForEndSession();
    bool retryBeforeExit();
    void rememberUnrestored();
    void pruneRetry();
    bool restoreEverything(const char* why);
    bool tryStartupRecovery();
    void showStartupNotices();
    void syncStrip();
    void refreshStowedMarks();
    void scheduleRestoreRetry();
    void onRestoreRetryTimer();
    void scheduleStowVerifyBurst();
    void onStowVerifyTimer();
    void reconcileExposedStowedWindows();
    void onDisplayTimer();
    bool activateManagedAppByPidOrExe(uint32_t pid, const std::wstring& exePath);

    void onTrackerEvent(const win::TrackerEvent& ev);
    void onForegroundChanged(const win::TrackerEvent& ev);
    void onRescueTriggered(win::RescueTriggerSource src);
    void onEndSession(bool ending);
    void toggleStaging();
    void restoreOne(HWND hw);
    int  hideWindows(bool everything);
    bool stagingPaused() const;
    bool hideAllMode() const;
#ifdef STAGEDECK_TEST_HOOKS
    LRESULT testCycle(int count);
    LRESULT testQuery(int key) const;
    LRESULT testStripQuery(int key) const;
#endif

    AppOptions opts_{};
    core::StageModel model_{};
    win::WindowTracker tracker_{};
    win::WindowMover mover_{};

    HWND hwnd_ = nullptr;
    HICON trayIcon_ = nullptr;
    UINT msgTaskbarCreated_ = 0;

    HANDLE singleInstanceMutex_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    HANDLE rescueEvent_ = nullptr;
    HANDLE watchdogReadyEvent_ = nullptr;
    HANDLE watchdogProcess_ = nullptr;
    uint64_t selfStart_ = 0;
    std::wstring stopEventName_;
    std::wstring rescueEventName_;
    std::wstring readyEventNameInternal_;

    WatchdogPhase phase_ = WatchdogPhase::Disabled;
    ULONGLONG phaseDeadline_ = 0;
    ULONGLONG evictDeadline_ = 0; // One budget for all waiting on an older watchdog, however often it is retried.
    std::deque<ULONGLONG> respawnTimes_;

    bool userPaused_ = false;
    win::StartupRecoveryBlock startupRecoveryBlock_ = win::StartupRecoveryBlock::None;
    bool startupRecoveryNoticeShown_ = false;
    bool stripInputNoticeShown_ = false;
    bool startupDamageSeen_ = false; // Pauses once; a later retry must not undo the user's confirmation.
    bool startupDamageNoticeShown_ = false;
    bool sessionEnding_ = false;
    bool started_ = false;       // Startup (including the first hide) is complete.
    bool shuttingDown_ = false;
    bool endSessionPending_ = false;
    bool trayAdded_ = false;
    bool menuOpen_ = false;
    int  busy_ = 0;
    int  exitCode_ = kExitOk;
    int  lastRestoreFailed_ = 0;
    bool retryActive_ = false;
    ULONGLONG retryStart_ = 0;
    int stowVerifyRemaining_ = 0;
    ULONGLONG runDeadline_ = 0;
    PendingHandoff pendingHandoff_;
#ifdef STAGEDECK_TEST_HOOKS
    bool testPendingIdentityMismatch_ = false;
#endif
    HWINEVENTHOOK pendingForegroundHook_ = nullptr;
    std::array<RawForeground, 32> pendingForegroundEvents_{};
    size_t pendingForegroundCount_ = 0;
    bool pendingForegroundOverflow_ = false;
    HandoffEnd lastHandoffEnd_ = HandoffEnd::None;
    uint64_t nextHandoffTransaction_ = 0;
    HWND fgAtHide_ = nullptr;             // Hide-all test mode may hide the window that is already in the foreground.
    std::unordered_set<HWND> retryHwnds_; // Windows that could not be restored yet; retried until the mover lets go.
    std::unique_ptr<visual::StripOverlay> stripOverlay_;
    std::unique_ptr<visual::FlightOverlay> flightOverlay_;
    std::unique_ptr<visual::TopBarOverlay> topBarOverlay_;
    std::unique_ptr<visual::DesktopDrawerOverlay> desktopDrawer_;
    std::unique_ptr<visual::RightDockOverlay> rightDock_;
    std::unique_ptr<visual::SettingsWindow> settingsWindow_;
    struct SecondaryMonitorHost {
        HMONITOR hMon = nullptr;
        RECT rcMonitor{};
        float dpiScale = 1.0f;
        std::unique_ptr<visual::StripOverlay> stripOverlay;
        std::unique_ptr<visual::TopBarOverlay> topBarOverlay;
    };
    std::vector<std::unique_ptr<SecondaryMonitorHost>> secondaryHosts_;
    core::FlightController flightController_;
    core::DragController dragController_;
    StripPullState stripPull_{};
    std::unordered_map<WindowId, RectPx> pendingPulledRawRects_;
    HWINEVENTHOOK moveSizeHook_ = nullptr;
    HWND dragWindowHwnd_ = nullptr;
    RectPx dragStartRawRect_{};
    bool dragWasMaximized_ = false;
    bool dragSimulatedByTest_ = false;
    bool dragHiddenByUs_ = false;
    bool dragOsMoveCancelled_ = false;
    bool dragEscSawDuringMove_ = false;
    float dragGrabX_ = 0.0f;
    float dragGrabY_ = 0.0f;
    bool dragMovedPastThreshold_ = false;
    int dragTargetVisSlot_ = 0;
    GroupId dragNewSlot0GroupId_ = 0;
    int lastDragOutcome_ = 0; // 1=Merged, 2=NewCardSlot0, 3=DroppedOutside, 4=Cancelled
    std::vector<win::safe::MonitorRects> cachedMonitors_;
    int64_t lastIdentityCheckQpc_ = 0;
    bool resumeHideAfterWatchdogReady_ = false;
    std::unordered_map<HWND, CachedVisualInfo> cachedVisualInfo_;
    std::unordered_map<HWND, ChromiumWakeWatch> chromiumWatches_;
    uint64_t activeIncomingTx_ = 0;
    bool activeIncomingHasPending_ = false;
    uint64_t lastHandoffCompletedTx_ = 0;
    int lastFlightCancelReason_ = 0;
    int64_t lastChromiumNewFrameLatencyMs_ = -1;
    int64_t lastChromiumFgToNewFrameMs_ = -1;
    bool testMidFlightCrashArmed_ = false;
    bool testAfterRestoreCrashArmed_ = false;
    bool stripDirty_ = false;
    bool vramSleepMode_ = false;
    bool toggleHotkeyRegistered_ = false;
    bool desktopIconsOriginalSaved_ = false;
    bool desktopIconsOriginallyVisible_ = true;
    std::unordered_set<DWORD> elevatedHintedPids_;
    DWORD lastExternalElevatedPid_ = 0;
    ULONGLONG lastExternalElevatedTick_ = 0;
    config::AppSettings settings_{ config::AppSettings::defaults() };

    void relaunchElevated();
    void maybeNotifyElevatedWindowBlocked(HWND hw, DWORD fallbackPid = 0);
};

} // namespace stagedeck::app
