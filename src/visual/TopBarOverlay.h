#pragma once

#include "core/TopBarController.h"
#include "core/ViscousSpring.h"
#include "visual/PreviewImage.h"
#include "visual/StripOverlay.h"
#include "visual/TopBarRenderer.h"
#include "visual/TrayBridge.h"

#include <windows.h>

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace stagedeck::visual {

struct TopBarCallbacks {
    std::function<void()> onToggleStaging;
    std::function<bool()> queryStagingEnabled;
    std::function<void()> onToggleStripAlwaysVisible;
    std::function<bool()> queryStripAlwaysVisible;
    std::function<void()> onRescueRestoreAll;
    std::function<std::vector<core::TopBarManagedGroupEntry>()> queryManagedGroups;
    std::function<void(uint64_t groupId)> onSwitchManagedGroup;
    std::function<bool(uint32_t pid, const std::wstring& exePath)> onActivateAppByPidOrExe;
    std::function<void()> onOpenStageDeckSettings;
    std::function<void(core::TopBarDisplayMode)> onDisplayModeCycled;
    std::function<void(HWND)> onForegroundWindowObserved;
    std::function<void(bool useDarkForeground)> onWallpaperThemeChanged;
};

class TopBarOverlay {
public:
    TopBarOverlay();
    ~TopBarOverlay();
    TopBarOverlay(const TopBarOverlay&) = delete;
    TopBarOverlay& operator=(const TopBarOverlay&) = delete;

    bool start(const RECT& monitorRect, float dpiScale, TopBarCallbacks callbacks, bool allowCapture = false);
    void stop();
    void updateMonitorMetrics(const RECT& monitorRect, float dpiScale);

    HWND barHwnd() const noexcept { return barHwnd_; }
    HWND popupHwnd() const noexcept { return popupHwnd_; }

    core::TopBarController& controller() noexcept { return controller_; }
    const core::TopBarController& controller() const noexcept { return controller_; }

    // Called by StageDeckApp when foreground window changes or stage is emptied.
    void onForegroundWindowChanged(HWND fgHwnd);
    void onStageEmptied();
    void refreshNow();
    void setVramSleep(bool sleeping);
    bool detectForegroundFullscreenOnMonitor(HWND fg) const;
    static void pauseMediaIfPlayingAsync();
    static std::wstring resolveFriendlyAppNameFromMeta(
        const std::wstring& exeStemOrig,
        const std::wstring& productName,
        const std::wstring& fileDescription,
        const std::wstring& windowTitle);

    struct PopupOutsideWatchState {
        ULONGLONG openedTickMs = 0;
        ULONGLONG btnReleasedTickMs = 0;
        bool wasEscapeDown = false;
        bool wasBtnDown = false;
        bool sawBtnRelease = true;
    };

    enum class PopupOutsideWatchDecision {
        KeepOpen,
        DismissEscape,
        DismissOutsideClick,
    };

    static void armPopupOutsideWatchState(
        PopupOutsideWatchState& state,
        ULONGLONG nowTickMs,
        bool escapeDownNow,
        bool mouseBtnDownNow) noexcept;

    static PopupOutsideWatchDecision evaluatePopupOutsideWatch(
        PopupOutsideWatchState& state,
        ULONGLONG nowTickMs,
        ULONGLONG lastBarClickTickMs,
        ULONGLONG lastPopupClickTickMs,
        bool draggingSlider,
        bool escapeDownNow,
        bool mouseBtnDownNow,
        bool mouseFastClickLatch,
        bool cursorInSafeRegion,
        bool* outNeedFlushMouseLatch = nullptr) noexcept;

    // Renders current bar into a pixel buffer (for unit/desktop visual verification) and layered window.
    bool renderBar(bool skipIfUnchanged = false);
    bool renderPopup(bool forceSettled = false);
    const PreviewPixels& lastBarBitmap() const noexcept;
    const PreviewPixels& lastPopupBitmap() const noexcept { return lastPopupPixels_; }

    void setTestIsolateExternalActions(bool isolate) noexcept;
    void setReserveWorkArea(bool reserve);
    bool isWorkAreaReserved() const noexcept { return appBarRegistered_; }
    core::TopBarClickResult injectTestClick(float screenXPx, float screenYPx);
    void injectTestCursorMove(float screenXPx, float screenYPx);
    bool injectTestEscape();
    void injectTestForeground(bool isDesktop, const std::wstring& appName, bool isFullscreen = false);
    core::TopBarActionId lastExecutedAction() const noexcept { return lastExecutedAction_; }
    int lastExecutedActionParam() const noexcept { return lastExecutedActionParam_; }
    uint64_t barPaintCount() const noexcept { return barPaintCount_; }
    uint64_t popupPaintCount() const noexcept { return popupPaintCount_; }
    TopBarMediaAnimState currentBarMediaAnim() const noexcept { return buildBarMediaAnimState(); }
    TopBarMediaAnimState currentPopupMediaAnim() const noexcept { return buildPopupMediaAnimState(); }
    TopBarChromeAnimState currentChromeAnim() const noexcept { return buildChromeAnimState(); }
    TopBarPopupAnimState currentPopupUiAnim() const noexcept { return buildPopupUiAnimState(); }
    bool isBarMediaAnimating() const noexcept { return hasActiveBarMediaAnim(); }
    bool isBarAnyAnimating() const noexcept { return hasActiveBarMediaAnim() || hasActiveBarChromeAnim(); }
    void stepMediaAnimForTest(double dtSec);

private:
    static LRESULT CALLBACK barWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK popupWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleBarMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handlePopupMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    struct AsyncMetricsSnapshot {
        bool valid = false;
        bool mediaPlaying = false;
        bool hasHibernate = false;
        bool hasAudio = false;
        int volumePercent = 60;
        bool volumeMuted = false;
        std::vector<core::TopBarAudioDevice> audioOutputDevices;
        std::vector<core::TopBarAudioDevice> audioInputDevices;
        bool hasWifi = false;
        bool wifiConnected = false;
        std::wstring wifiSsid;
        int wifiSignalPercent = 0;
        std::vector<core::TopBarWifiNetwork> wifiNetworks;
        bool hasBluetooth = false;
        bool bluetoothEnabled = true;
        std::vector<core::TopBarBluetoothDevice> bluetoothDevices;
        bool hasBrightness = false;
        int brightnessPercent = 70;
        bool hasNetSpeed = false;
        double netUpBytesPerSec = 0.0;
        double netDownBytesPerSec = 0.0;
        bool hasProcesses = false;
        std::vector<core::TopBarProcessEntry> topProcesses;
        bool hasTrayApps = false;
        std::vector<TrayAppRecord> trayApps;
    };

    void sampleSystemMetrics(bool includeProcesses);
    bool sampleLiveTopStripLuminance(float& outLinearLum);
    bool sampleWallpaperLuminance(bool allowLiveScreen = true, bool useHysteresis = false, bool allowStaticFallback = true);
    void releaseWallpaperSampleSurface();
    void applyForegroundWindowState(HWND fgHwnd, bool hasKnownFullscreen, bool knownFullscreen);
    void startMetricsWorker();
    void stopMetricsWorker();
    void requestMetricsPoll(bool includeProcesses, bool forceHardware);
    void applyAsyncMetricsIfReady();
    void syncAppBarState();
    void unregisterAppBar();
    void executeAction(core::TopBarActionId action, int param);
    void syncWindowVisibilityAndZOrder(bool forceTopmost = false);
    void setPopupLiveBackdropEnabled(bool enable, int popX = 0, int popY = 0, int cw = 0, int ch = 0);
    void onPopupAnimTick(double nowMs);
    void onBarAnimTick(double nowMs);
    void refreshReducedMotionPreference() noexcept;
    void syncMediaHoverTargets();
    void syncMediaPlayingMorph(bool playing, bool instant);
    void onMediaButtonDown(int idx, bool fromPopup);
    void releaseMediaButton(int idx, bool fromPopup);
    bool advanceMediaAnim(double dtSec, double nowMs, bool allowAutoRelease, bool& outBarChanged, bool& outPopChanged);
    bool hasActiveBarMediaAnim() const noexcept;
    bool hasActivePopupMediaAnim() const noexcept;
    TopBarMediaAnimState buildBarMediaAnimState() const noexcept;
    TopBarMediaAnimState buildPopupMediaAnimState() const noexcept;

    void syncBarChromeState(bool instant);
    void syncPopupUiAnimTargets(bool resetLayout);
    void onBarChromeButtonDown(core::TopBarHitId hitId, int trayIdx, const RectF& hitRect);
    void releaseBarChromeButton();
    void onPopupRowButtonDown(int rowIdx, core::TopBarActionId action);
    void releasePopupRowButton();
    bool advanceChromeAndPopupAnim(double dtSec, double nowMs, bool allowAutoRelease, bool& outBarChanged, bool& outPopChanged);
    bool hasActiveBarChromeAnim() const noexcept;
    bool hasActivePopupUiAnim() const noexcept;
    TopBarChromeAnimState buildChromeAnimState() const noexcept;
    TopBarPopupAnimState buildPopupUiAnimState() const noexcept;
    bool findBarTargetRect(core::TopBarHitId hitId, int trayIdx, RectF& outRect) const noexcept;
    int popupPadPx() const noexcept;
    void releaseAudioCache();
    std::wstring computeBarRenderKey() const;
    void armPopupOutsideWatch();
    void logPopupDiag(const char* event, const char* detail = nullptr) const;

    RECT monitorRect_{ 0, 0, 3840, 2160 };
    float dpiScale_ = 1.5f;
    bool allowCapture_ = false;
    bool comInitialized_ = false;
    bool popupExcludeFromCaptureOk_ = false;
    bool popupLiveBackdropOn_ = false;
    TopBarCallbacks callbacks_{};
    core::TopBarController controller_{};
    TopBarRenderer renderer_{};
    TrayBridge trayBridge_{};
    struct MediaButtonPhysics {
        core::ViscousSpring hover{ 0.0f };
        core::ViscousSpring scale{ 1.0f };
        core::ViscousSpring pillScale{ 1.0f };
        core::ViscousSpring kickLead{ 0.0f };
        core::ViscousSpring kickTrail{ 0.0f };
        core::ViscousSpring barShift{ 0.0f };
        core::ViscousSpring barStretch{ 1.0f };
        float pressGlow = 0.0f;
        float rippleAgeSec = 1.0f;
        bool rippleActive = false;
    };

    struct MediaAnimRuntime {
        MediaButtonPhysics barBtns[3]{};
        MediaButtonPhysics popBtns[3]{};
        core::ViscousSpring playMorph{ 0.0f };
        core::ViscousSpring playWaveMix{ 0.0f };
        float playStartPulse = 0.0f;
        float playMorphDir = 1.0f;
        float playingWavePhase = 0.0f;
        float popWaveAccumSec = 0.0f;
        int pressedBarIdx = -1;
        double pressedBarDownMs = 0.0;
        int pressedPopIdx = -1;
        double pressedPopDownMs = 0.0;
        bool initialized = false;
        bool reducedMotion = false;
    };

    struct ChromeAnimRuntime {
        bool initialized = false;

        // Fluid sliding hover pill across non-media TopBar items
        bool hasHoverTarget = false;
        core::TopBarHitId lastHoverId = core::TopBarHitId::None;
        int lastHoverTray = -2;
        core::ViscousSpring hoverLeft{ 0.0f };
        core::ViscousSpring hoverTop{ 0.0f };
        core::ViscousSpring hoverRight{ 0.0f };
        core::ViscousSpring hoverBottom{ 0.0f };
        core::ViscousSpring hoverAlpha{ 0.0f };
        core::ViscousSpring hoverPillScale{ 1.0f };
        core::ViscousSpring hoverLift{ 0.0f };

        // Universal tactile press + ripple
        core::TopBarHitId pressedId = core::TopBarHitId::None;
        int pressedTray = -2;
        bool isPressedHeld = false;
        double pressedDownMs = 0.0;
        core::ViscousSpring pressedScale{ 1.0f };
        float pressGlow = 0.0f;
        RectF rippleRect{};
        float rippleAgeSec = 1.0f;
        bool rippleActive = false;

        // Signature per-icon animations (pqoqubbw/icons + macOS SF Symbols)
        float wifiWaveAgeSec = 1.0f;
        bool wifiWaveActive = false;
        float btPulseAgeSec = 1.0f;
        bool btPulseActive = false;
        core::ViscousSpring sunAngle{ 0.0f };
        core::ViscousSpring sunRayExpand{ 0.0f };
        float volumeWaveAgeSec = 1.0f;
        bool volumeWaveActive = false;
        core::ViscousSpring volumeMuteShake{ 0.0f };
        core::ViscousSpring searchNudge{ 0.0f };
        core::ViscousSpring controlKnobMix{ 0.0f };
        core::ViscousSpring stageActiveMorph{ 1.0f };
        core::ViscousSpring stageHoverSlide{ 0.0f };
        core::ViscousSpring imeFlipScaleX{ 1.0f };
        core::ViscousSpring trayDotsSpread{ 0.0f };
        core::ViscousSpring resourceBars[3]{};

        // Cached previous metrics to detect state flips smoothly
        bool lastStagingEnabled = false;
        bool lastChineseIme = false;
        bool lastVolumeMuted = false;
        int lastVolumePercent = 50;
        int lastBrightnessPercent = 70;
        bool lastBtEnabled = false;
    };

    struct PopupUiAnimRuntime {
        bool initialized = false;
        core::TopBarPopupKind trackedKind = core::TopBarPopupKind::None;

        // Fluid sliding hover row / connectivity row focus pill
        bool hasRowTarget = false;
        core::ViscousSpring rowLeft{ 0.0f };
        core::ViscousSpring rowTop{ 0.0f };
        core::ViscousSpring rowRight{ 0.0f };
        core::ViscousSpring rowBottom{ 0.0f };
        core::ViscousSpring rowAlpha{ 0.0f };

        // Fluid 2D sliding calendar hover squircle
        bool hasCalTarget = false;
        core::ViscousSpring calLeft{ 0.0f };
        core::ViscousSpring calTop{ 0.0f };
        core::ViscousSpring calRight{ 0.0f };
        core::ViscousSpring calBottom{ 0.0f };
        core::ViscousSpring calAlpha{ 0.0f };

        // Tactile press compression + Bento circular badge pop
        int pressedRow = -1;
        bool isRowHeld = false;
        double pressedRowDownMs = 0.0;
        core::ViscousSpring pressedRowScale{ 1.0f };
        float pressedRowGlow = 0.0f;
        int bouncedBadgeRow = -1;
        core::ViscousSpring bouncedBadgeScale{ 1.0f };

        // Smooth viscous sliders
        bool slidersInitialized = false;
        core::ViscousSpring displaySlider{ 0.0f };
        core::ViscousSpring volumeSlider{ 50.0f };
        core::ViscousSpring displaySliderActive{ 0.0f };
        core::ViscousSpring volumeSliderActive{ 0.0f };
    };

    StripFramePacer popupPacer_{};
    StripFramePacer barAnimPacer_{};
    MediaAnimRuntime mediaAnim_{};
    ChromeAnimRuntime chromeAnim_{};
    PopupUiAnimRuntime popupUiAnim_{};
    double lastBarAnimMs_ = 0.0;
    ULONGLONG mediaToggleHoldUntilMs_ = 0;

    HWND barHwnd_ = nullptr;
    HWND popupHwnd_ = nullptr;
    HWND lastWatchedFgHwnd_ = nullptr;
    RECT lastWatchedFgRect_{};
    bool lastWatchedFgZoomed_ = false;
    bool lastWatchedFgRectValid_ = false;
    uint32_t fsWatchTickCount_ = 0;
    std::wstring lastBarRenderKey_;

    bool draggingVolumeSlider_ = false;
    bool draggingDisplaySlider_ = false;
    bool outsideWatchActive_ = false;
    PopupOutsideWatchState outsideWatch_{};
    bool popupGlintDirty_ = false;
    core::TopBarPopupKind lastPopupKind_ = core::TopBarPopupKind::None;
    RECT lastCapturedPopRect_{};
    RECT lastPopWindowRect_{};
    HWND lastPopZAfter_ = nullptr;
    bool lastPopShown_ = false;
    core::ViscousSpring popupOpenSpring_{ 0.0f };
    core::ViscousSpring popupMeniscusSpring_{ 0.0f };
    double lastPopupAnimMs_ = 0.0;
    ULONGLONG lastBarClickTickMs_ = 0;
    ULONGLONG lastPopupClickTickMs_ = 0;
    ULONGLONG volumeWriteHoldUntilMs_ = 0;
    ULONGLONG brightnessWriteHoldUntilMs_ = 0;
    ULONGLONG btWriteHoldUntilMs_ = 0;
    float lastBarMoveX_ = -9999.0f;
    float lastBarMoveY_ = -9999.0f;
    float popupPhaseTimeSec_ = 0.0f;
    float cursorInPopX_ = -9999.0f;
    float cursorInPopY_ = -9999.0f;
    float cursorGlintAlpha_ = 0.0f;

    struct AudioEndpointCache;
    AudioEndpointCache* audioCache_ = nullptr;

    uint64_t prevCpuIdle_ = 0;
    uint64_t prevCpuKernel_ = 0;
    uint64_t prevCpuUser_ = 0;

    std::thread metricsThread_;
    std::mutex metricsMu_;
    std::condition_variable metricsCv_;
    bool metricsStop_ = false;
    bool metricsWake_ = false;
    bool metricsWantProcesses_ = false;
    bool metricsForceHardware_ = false;
    HMONITOR metricsTargetMon_ = nullptr;
    bool hasPendingBrightnessWrite_ = false;
    int pendingBrightnessTarget_ = 70;
    bool hasPendingBtWrite_ = false;
    bool pendingBtTarget_ = false;
    bool hasPendingWifiOp_ = false;
    bool pendingWifiConnect_ = false;
    std::wstring pendingWifiProfile_;
    core::TopBarPopupKind workerPopupKind_ = core::TopBarPopupKind::None;
    std::unordered_set<std::wstring> workerHiddenTrayIds_;
    AsyncMetricsSnapshot pendingSnapshot_{};

    mutable PreviewPixels lastBarPixels_{};
    mutable bool lastBarPixelsDirty_ = false;
    PreviewPixels lastPopupPixels_{};
    uint64_t barPaintCount_ = 0;
    uint64_t popupPaintCount_ = 0;

    core::TopBarActionId lastExecutedAction_ = core::TopBarActionId::None;
    int lastExecutedActionParam_ = 0;
    bool testIsolateExternalActions_ = false;
    bool reserveWorkArea_ = false;
    bool appBarRegistered_ = false;

    HDC wpSampleDc_ = nullptr;
    HBITMAP wpSampleHbm_ = nullptr;
    HGDIOBJ wpSampleOldBm_ = nullptr;
    void* wpSampleBits_ = nullptr;
    int wpSampleW_ = 0;
    int wpSampleH_ = 0;
    ULONGLONG lastWallpaperSampleTickMs_ = 0;
    std::wstring lastWallpaperFilePath_;
    uint64_t lastWallpaperFileMtime_ = 0;
};

} // namespace stagedeck::visual
