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
    bool detectForegroundFullscreenOnMonitor(HWND fg) const;
    static void pauseMediaIfPlayingAsync();
    static std::wstring resolveFriendlyAppNameFromMeta(
        const std::wstring& exeStemOrig,
        const std::wstring& productName,
        const std::wstring& fileDescription,
        const std::wstring& windowTitle);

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
    void sampleWallpaperLuminance();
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
    int popupPadPx() const noexcept;
    void releaseAudioCache();
    std::wstring computeBarRenderKey() const;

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
    StripFramePacer popupPacer_{};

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
    bool wasOutsideBtnDown_ = false;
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
};

} // namespace stagedeck::visual
