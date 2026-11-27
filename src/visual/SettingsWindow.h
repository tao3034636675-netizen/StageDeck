#pragma once

#include "common/AppSettings.h"

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

namespace stagedeck::visual {

struct SettingsCallbacks {
    std::function<void(const config::AppSettings&)> onApplySettings;
    std::function<std::vector<std::wstring>()> queryRunningProcesses;
};

// Native DPI-aware Win32 Settings UI window covering Section 10 of StageDeck specification.
// Live-applies changes immediately via onApplySettings; supports JSON import/export and defaults reset.
class SettingsWindow {
public:
    SettingsWindow() = default;
    ~SettingsWindow();

    SettingsWindow(const SettingsWindow&) = delete;
    SettingsWindow& operator=(const SettingsWindow&) = delete;

    void show(const config::AppSettings& current, SettingsCallbacks callbacks);
    void close();
    bool isOpen() const noexcept { return hwnd_ != nullptr && IsWindow(hwnd_); }
    HWND hwnd() const noexcept { return hwnd_; }
    void syncExternalSettings(const config::AppSettings& current);

private:
    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    void createControls();
    void cleanupResources();
    void populateFromSettings();
    void switchTab(int tabIndex);
    void readBackAndNotify(bool applyImmediate);
    void updateSliderReadouts();
    void updateHotkeyConflictBanner();
    void refreshTopBarList();
    void refreshExcludedList();

    HWND hwnd_ = nullptr;
    HFONT fontUi_ = nullptr;
    HFONT fontBold_ = nullptr;
    float dpiScale_ = 1.0f;

    config::AppSettings settings_{ config::AppSettings::defaults() };
    SettingsCallbacks callbacks_{};
    bool populating_ = false;
    bool sliderDirty_ = false;
    int activeTab_ = 0;

    HWND tabCtrl_ = nullptr;
    std::vector<HWND> tabCtrls_[5];

    // Tab 0 controls: General & Trigger
    HWND chkStaging_ = nullptr;
    HWND cmbStripSide_ = nullptr;
    HWND cmbStripMode_ = nullptr;
    HWND sldEdgeDelay_ = nullptr, lblEdgeDelay_ = nullptr;
    HWND sldLeaveHold_ = nullptr, lblLeaveHold_ = nullptr;
    HWND sldZoneW_ = nullptr, lblZoneW_ = nullptr;
    HWND cmbMultiMon_ = nullptr;
    HWND chkAutoStart_ = nullptr;

    // Tab 1 controls: Appearance & Motion
    HWND sldCardH_ = nullptr, lblCardH_ = nullptr;
    HWND sldCardGap_ = nullptr, lblCardGap_ = nullptr;
    HWND sldMaxCards_ = nullptr, lblMaxCards_ = nullptr;
    HWND sldHoverScale_ = nullptr, lblHoverScale_ = nullptr;
    HWND sldTiltAngle_ = nullptr, lblTiltAngle_ = nullptr;
    HWND sldPerspDist_ = nullptr, lblPerspDist_ = nullptr;
    HWND sldSpeed_ = nullptr, lblSpeed_ = nullptr;
    HWND chkAlignTop_ = nullptr;
    HWND chkHoverTitle_ = nullptr;
    HWND chkBlurBg_ = nullptr;
    HWND chkHoverPreview_ = nullptr;
    HWND cmbReducedMotion_ = nullptr;

    // Tab 2 controls: Window Rules & Hotkeys
    HWND chkClickDesktop_ = nullptr;
    HWND chkOnlyList_ = nullptr;
    HWND chkPauseMedia_ = nullptr;
    HWND chkDisableSnap_ = nullptr;
    HWND chkSmoothGap_ = nullptr;
    HWND cmbDesktopIcons_ = nullptr;
    HWND chkDesktopDrawer_ = nullptr;
    HWND chkRightDock_ = nullptr;
    HWND edtToggleHk_ = nullptr;
    HWND edtRescueHk_ = nullptr;
    HWND lblHkWarn_ = nullptr;
    HWND lstExclude_ = nullptr;
    HWND edtExclude_ = nullptr;
    HWND btnExAdd_ = nullptr, btnExPick_ = nullptr, btnExDel_ = nullptr;

    // Tab 3 controls: Top Menu Bar
    HWND cmbTopBarMode_ = nullptr;
    HWND chkReserveWorkArea_ = nullptr;
    HWND chkFullscreenImmersive_ = nullptr;
    HWND chkShowLunar_ = nullptr;
    HWND chkShowHoliday_ = nullptr;
    HWND chkLockOrder_ = nullptr;
    HWND lstTopBarIcons_ = nullptr;
    HWND btnTbToggle_ = nullptr, btnTbUp_ = nullptr, btnTbDown_ = nullptr;

    // Tab 4 controls: Backup & Reset
    HWND btnExportJson_ = nullptr;
    HWND btnImportJson_ = nullptr;
    HWND btnResetDefaults_ = nullptr;
    HWND lblBackupStatus_ = nullptr;

    // Footer buttons
    HWND btnApply_ = nullptr;
    HWND btnClose_ = nullptr;
};

} // namespace stagedeck::visual
