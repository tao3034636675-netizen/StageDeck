#include "common/AppSettings.h"
#include "core/DesktopDrawerController.h"
#include "core/StripController.h"
#include "core/TopBarController.h"
#include "visual/CaptureService.h"
#include "visual/DesktopDrawerOverlay.h"
#include "visual/DesktopItemsBridge.h"
#include "visual/LiquidGlassSurface.h"
#include "visual/RightDockOverlay.h"
#include "visual/SettingsWindow.h"
#include "visual/StripRenderer.h"
#include "visual/TopBarOverlay.h"
#include "visual/TopBarRenderer.h"
#include "visual/TrayBridge.h"

#include <commctrl.h>
#include <tlhelp32.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <objbase.h>
#include <string>

namespace {

using namespace stagedeck;
using visual::TopBarOverlay;
using namespace stagedeck::core;
using namespace stagedeck::visual;

int g_passed = 0;
int g_failed = 0;

void check(bool cond, const char* msg) {
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::printf("  [FAIL] %s\n", msg);
    }
}

float centerX(const RectF& r) { return (r.left + r.right) * 0.5f; }
float centerY(const RectF& r) { return (r.top + r.bottom) * 0.5f; }

std::string g_dumpVisualsDir;

bool savePreviewPixelsPng(const PreviewPixels& px, const std::wstring& path) {
    if (px.width == 0 || px.height == 0 || px.bgra.size() < static_cast<size_t>(px.width) * px.height * 4u) {
        return false;
    }
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) || !wic) {
        return false;
    }
    Microsoft::WRL::ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream)) || !stream ||
        FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) {
        return false;
    }
    Microsoft::WRL::ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) || !enc ||
        FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache))) {
        return false;
    }
    Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(enc->CreateNewFrame(&frame, nullptr)) || !frame ||
        FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(px.width, px.height))) {
        return false;
    }
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppPBGRA;
    if (FAILED(frame->SetPixelFormat(&fmt))) return false;
    const UINT stride = px.width * 4u;
    const UINT total = stride * px.height;
    if (FAILED(frame->WritePixels(px.height, stride, total, const_cast<BYTE*>(px.bgra.data()))) ||
        FAILED(frame->Commit()) ||
        FAILED(enc->Commit())) {
        return false;
    }
    return true;
}

void testAppearanceAndWallpaperContrast() {
    std::printf("[Test 1] Bar geometry (36 px @ 150%% DPI), wallpaper contrast & display modes\n");
    TopBarController ctrl;
    TopBarConfig cfg{};
    ctrl.setConfig(cfg, 3840.0f, 2160.0f, 1.5f);

    check(std::fabs(ctrl.barHeightPx() - 36.0f) < 0.01f, "bar height is 36 px at 150% DPI (24 DIP)");
    check(std::fabs(ctrl.screenWidthPx() - 3840.0f) < 0.01f, "bar spans full 3840 px monitor width");

    // Wallpaper luminance contrast (Section 9.1)
    ctrl.setWallpaperSampleColor(225, 230, 238);
    check(ctrl.useDarkForeground(), "bright wallpaper selects dark foreground text");

    ctrl.setWallpaperSampleColor(18, 22, 28);
    check(!ctrl.useDarkForeground(), "dark wallpaper selects white foreground text");

    // Display modes: AlwaysVisible / AutoHide / HideOnFullscreen (Section 9.4)
    ctrl.setDisplayMode(TopBarDisplayMode::AlwaysVisible);
    check(ctrl.isBarVisible(), "AlwaysVisible mode keeps bar visible");

    ctrl.setDisplayMode(TopBarDisplayMode::AutoHide);
    ctrl.onCursorMove(1200.0f, 300.0f);
    check(!ctrl.isBarVisible(), "AutoHide hides bar when cursor is away from top edge");
    ctrl.onCursorMove(1200.0f, 1.0f);
    check(ctrl.isBarVisible(), "AutoHide reveals bar when cursor touches top edge (y <= 3 px)");
    ctrl.onCursorMove(1200.0f, 120.0f);
    check(!ctrl.isBarVisible(), "AutoHide hides bar again when cursor leaves top bar area");

    ctrl.setDisplayMode(TopBarDisplayMode::HideOnFullscreen);
    ctrl.setForegroundContext(false, L"记事本", false);
    check(ctrl.isBarVisible(), "HideOnFullscreen shows bar for normal windowed app");
    const auto calIt = ctrl.rightItems().back();
    ctrl.onMouseClick(centerX(calIt.rect), centerY(calIt.rect));
    check(ctrl.openPopup() == TopBarPopupKind::Calendar, "Calendar popup open before entering fullscreen");
    ctrl.setForegroundContext(false, L"全屏播放器", true);
    check(!ctrl.isBarVisible() && ctrl.openPopup() == TopBarPopupKind::None,
        "HideOnFullscreen hides bar AND closes open popup when active window enters fullscreen");
    ctrl.setForegroundContext(true, L"资源管理器", true);
    check(ctrl.isBarVisible(), "HideOnFullscreen keeps bar visible when desktop is active");

    check(stagedeck::config::AppSettings::defaults().topBarMode == TopBarDisplayMode::HideOnFullscreen,
        "AppSettings defaults topBarMode to HideOnFullscreen for immersive fullscreen experience");
}

void testLeftItemsAndFocusReplacement() {
    std::printf("[Test 2] Left zone ring icon (x~44 px), app name (x~87 px), desktop 6 menus & Section 8.7 hold\n");
    TopBarController ctrl;
    TopBarConfig cfg{};
    ctrl.setConfig(cfg, 3840.0f, 2160.0f, 1.5f);

    // Normal app foreground
    ctrl.setForegroundContext(false, L"记事本", false);
    check(!ctrl.foregroundIsDesktop(), "foreground is normal app");
    check(ctrl.leftItems().size() == 2, "normal app shows ring icon + single app name");
    if (ctrl.leftItems().size() == 2) {
        const auto& ring = ctrl.leftItems()[0];
        const auto& app = ctrl.leftItems()[1];
        check(ring.id == TopBarHitId::SystemMenu, "first left item is SystemMenu ring");
        check(std::fabs(centerX(ring.rect) - 44.0f) <= 1.0f, "ring center X is ~44 px at 150% DPI");
        check(app.id == TopBarHitId::ActiveAppName, "second left item is ActiveAppName");
        check(std::fabs(app.rect.left - 87.0f) <= 1.0f, "app name left X is ~87 px at 150% DPI");
        check(app.primaryText == L"记事本", "app name text matches active app");
    }

    // Immediate replacement to Desktop menus (Section 9.2.3 & 9.2.5)
    ctrl.setForegroundContext(true, L"", false);
    check(ctrl.foregroundIsDesktop(), "foreground switched to desktop");
    check(ctrl.leftItems().size() == 7, "desktop foreground shows ring + 6 Explorer menu items");
    if (ctrl.leftItems().size() == 7) {
        check(ctrl.leftItems()[1].primaryText == L"资源管理器", "desktop menu 0 is 资源管理器");
        check(ctrl.leftItems()[2].primaryText == L"文件",       "desktop menu 1 is 文件");
        check(ctrl.leftItems()[3].primaryText == L"查看",       "desktop menu 2 is 查看");
        check(ctrl.leftItems()[4].primaryText == L"排序方式",   "desktop menu 3 is 排序方式");
        check(ctrl.leftItems()[5].primaryText == L"刷新",       "desktop menu 4 is 刷新");
        check(ctrl.leftItems()[6].primaryText == L"窗口",       "desktop menu 5 is 窗口");
    }

    // Section 8.7: When stage is emptied by stowing last window, hold previous app name until focus changes
    ctrl.setForegroundContext(false, L"Microsoft Edge", false);
    ctrl.onStageEmptiedHoldAppName();
    check(!ctrl.foregroundIsDesktop() && ctrl.activeAppName() == L"Microsoft Edge",
        "onStageEmptiedHoldAppName preserves last app name until focus changes");
}

void testRightItemsOrderingAndFormatting() {
    std::printf("[Test 3] Right zone left-to-right ordering, network speed formatting & resource alert highlight\n");
    TopBarController ctrl;
    TopBarConfig cfg{};
    ctrl.setConfig(cfg, 3840.0f, 2160.0f, 1.5f);

    check(TopBarController::formatByteRate(0.0) == L"0 KB/s", "0 B/s formats as 0 KB/s");
    check(TopBarController::formatByteRate(1536.0) == L"1.5 KB/s", "1536 B/s formats as 1.5 KB/s");
    check(TopBarController::formatByteRate(245760.0) == L"240 KB/s", "240 KB/s formats as integer KB/s");
    check(TopBarController::formatByteRate(2.5 * 1024.0 * 1024.0) == L"2.5 MB/s", "2.5 MB/s auto-scales to MB/s");
    check(TopBarController::formatClockHm(9, 5) == L"9:05", "clock formats single-digit hour and zero-padded minute");
    check(TopBarController::formatClockHm(16, 28) == L"16:28", "clock formats 24-hour time");

    TopBarMetrics m{};
    m.isChineseIme = true;
    m.cpuPercent = 32;
    m.memPercent = 64;
    m.ssdPercent = 50;
    m.hour = 16;
    m.minute = 8;
    ctrl.setMetrics(m);

    const auto& rightDesktop = ctrl.rightItems();
    bool hasPowerOnDesktop = false;
    for (const auto& it : rightDesktop) {
        if (it.id == TopBarHitId::PowerMenu) hasPowerOnDesktop = true;
    }
    check(rightDesktop.size() == 12 && !hasPowerOnDesktop,
        "desktop PC without battery omits PowerMenu plug icon (12 items)");

    m.hasBattery = true;
    m.batteryPercent = 82;
    ctrl.setMetrics(m);
    const auto& right = ctrl.rightItems();
    check(right.size() == 13, "laptop with battery shows all 13 right-zone items including battery");
    bool strictlyOrdered = true;
    bool resAlertBefore = false;
    for (size_t i = 0; i < right.size(); ++i) {
        if (i > 0 && right[i].rect.left < right[i - 1].rect.right) {
            strictlyOrdered = false;
        }
        if (right[i].id == TopBarHitId::ResourceMonitor) {
            resAlertBefore = right[i].alertHighlight;
        }
    }
    check(strictlyOrdered, "all right-zone items are strictly ordered left-to-right without overlap");
    check(!resAlertBefore, "normal resource usage (<85%) does not trigger alert highlight");
    check(right.back().id == TopBarHitId::ClockCalendar && right.back().primaryText == L"16:08",
        "rightmost item is ClockCalendar with H:mm text");
    m.hasBattery = false;

    m.cpuPercent = 91;
    ctrl.setMetrics(m);
    bool resAlertAfter = false;
    for (const auto& item : ctrl.rightItems()) {
        if (item.id == TopBarHitId::ResourceMonitor) resAlertAfter = item.alertHighlight;
    }
    check(resAlertAfter, "high CPU usage (>=85%) triggers resource alert highlight");
}

void testSystemMenuDangerousConfirmation() {
    std::printf("[Test 4] System menu popup & 2-step confirmation for dangerous actions\n");
    TopBarController ctrl;
    TopBarConfig cfg{};
    ctrl.setConfig(cfg, 3840.0f, 2160.0f, 1.5f);

    const auto& ring = ctrl.leftItems().front();
    auto r1 = ctrl.onMouseClick(centerX(ring.rect), centerY(ring.rect));
    check(r1.handled && ctrl.openPopup() == TopBarPopupKind::SystemMenu, "clicking ring opens SystemMenu popup");

    // Find LockWorkstation row
    RectF lockRect{};
    RectF taskMgrRect{};
    for (const auto& row : ctrl.popupLayout().rows) {
        if (row.action == TopBarActionId::LockWorkstation) lockRect = row.rect;
        if (row.action == TopBarActionId::OpenTaskManager) taskMgrRect = row.rect;
    }
    check(lockRect.width() > 0.0f, "LockWorkstation row exists in SystemMenu");

    // 1st click on dangerous action: must NOT execute, must enter awaitingConfirmation
    auto r2 = ctrl.onMouseClick(centerX(lockRect), centerY(lockRect));
    check(r2.handled && r2.awaitingConfirmation && r2.executedAction == TopBarActionId::None,
        "1st click on dangerous action arms confirmation without executing");
    check(ctrl.pendingConfirmAction() == TopBarActionId::LockWorkstation &&
          ctrl.openPopup() == TopBarPopupKind::SystemMenu,
        "popup stays open with pendingConfirmAction = LockWorkstation");

    // Pressing Esc cancels pending confirmation and closes popup
    check(ctrl.onEscapeKey(), "Esc closes popup and cancels confirmation");
    check(ctrl.openPopup() == TopBarPopupKind::None && ctrl.pendingConfirmAction() == TopBarActionId::None,
        "pendingConfirmAction cleared after Esc");

    // Re-open and test 2 consecutive clicks on LockWorkstation -> executes on 2nd click
    ctrl.onMouseClick(centerX(ring.rect), centerY(ring.rect));
    for (const auto& row : ctrl.popupLayout().rows) {
        if (row.action == TopBarActionId::LockWorkstation) lockRect = row.rect;
    }
    auto r3 = ctrl.onMouseClick(centerX(lockRect), centerY(lockRect));
    check(r3.awaitingConfirmation && r3.executedAction == TopBarActionId::None, "re-opened 1st click arms confirm");
    auto r4 = ctrl.onMouseClick(centerX(lockRect), centerY(lockRect));
    check(r4.executedAction == TopBarActionId::LockWorkstation && ctrl.openPopup() == TopBarPopupKind::None,
        "2nd click on same dangerous item executes action and closes popup");

    // Safe item executes on 1st click immediately
    ctrl.onMouseClick(centerX(ring.rect), centerY(ring.rect));
    for (const auto& row : ctrl.popupLayout().rows) {
        if (row.action == TopBarActionId::OpenTaskManager) taskMgrRect = row.rect;
    }
    auto r5 = ctrl.onMouseClick(centerX(taskMgrRect), centerY(taskMgrRect));
    check(!r5.awaitingConfirmation && r5.executedAction == TopBarActionId::OpenTaskManager,
        "safe item (TaskManager) executes immediately on 1st click");
}

void testAllRightPopupsAndCalendarMonthGrid() {
    std::printf("[Test 5] IME, Resource, Display, Power, Volume, ControlCenter & Calendar popups\n");
    TopBarController ctrl;
    TopBarConfig cfg{};
    ctrl.setConfig(cfg, 3840.0f, 2160.0f, 1.5f);

    TopBarMetrics m{};
    m.year = 2026;
    m.month = 11;
    m.day = 23;
    m.volumePercent = 50;
    ctrl.setMetrics(m);

    const auto findRightItem = [&](TopBarHitId id) -> RectF {
        for (const auto& item : ctrl.rightItems()) {
            if (item.id == id) return item.rect;
        }
        return RectF{};
    };

    // Volume popup & interactive adjustment
    const RectF volBox = findRightItem(TopBarHitId::VolumeMenu);
    ctrl.onMouseClick(centerX(volBox), centerY(volBox));
    check(ctrl.openPopup() == TopBarPopupKind::VolumeMenu, "VolumeMenu popup opens");
    RectF volUpRect{};
    for (const auto& r : ctrl.popupLayout().rows) {
        if (r.action == TopBarActionId::VolumeUp10) volUpRect = r.rect;
    }
    auto rv = ctrl.onMouseClick(centerX(volUpRect), centerY(volUpRect));
    check(rv.executedAction == TopBarActionId::VolumeUp10 && ctrl.openPopup() == TopBarPopupKind::VolumeMenu,
        "clicking VolumeUp10 executes action and keeps volume popup open");

    // Control Center popup
    const RectF ccBox = findRightItem(TopBarHitId::ControlCenter);
    ctrl.onMouseClick(centerX(ccBox), centerY(ccBox));
    check(ctrl.openPopup() == TopBarPopupKind::ControlCenter, "ControlCenter popup opens");

    // Calendar popup & month navigation + leap year check
    check(TopBarController::daysInMonth(2024, 2) == 29, "2024 Feb has 29 days (leap year)");
    check(TopBarController::daysInMonth(2026, 2) == 28, "2026 Feb has 28 days");
    const RectF calBox = findRightItem(TopBarHitId::ClockCalendar);
    ctrl.onMouseClick(centerX(calBox), centerY(calBox));
    check(ctrl.openPopup() == TopBarPopupKind::Calendar, "Calendar popup opens");
    check(ctrl.popupLayout().calendarCells.size() == 42, "Calendar month grid has 42 cells (6x7)");
    int todayCount = 0;
    int dayCount = 0;
    for (const auto& c : ctrl.popupLayout().calendarCells) {
        if (c.day > 0) ++dayCount;
        if (c.isToday) {
            ++todayCount;
            check(c.day == 23, "today cell is day 23");
        }
    }
    check(dayCount == 30 && todayCount == 1, "Nov 2026 has 30 days and 1 today cell");

    // Navigate to next month (Dec 2026) and then Jan 2027
    RectF nextMonRect{};
    for (const auto& r : ctrl.popupLayout().rows) {
        if (r.action == TopBarActionId::CalendarNextMonth) nextMonRect = r.rect;
    }
    ctrl.onMouseClick(centerX(nextMonRect), centerY(nextMonRect));
    check(ctrl.popupLayout().calYear == 2026 && ctrl.popupLayout().calMonth == 12, "Calendar navigated to Dec 2026");
    ctrl.onMouseClick(centerX(nextMonRect), centerY(nextMonRect));
    check(ctrl.popupLayout().calYear == 2027 && ctrl.popupLayout().calMonth == 1, "Calendar wrapped to Jan 2027");

    // Clicking outside closes popup
    ctrl.onMouseClick(500.0f, 500.0f);
    check(ctrl.openPopup() == TopBarPopupKind::None, "clicking outside closes open popup");
}

void testDesktopWindowsPopupVolumeSliderAndWheel() {
    std::printf("[Test 6] Desktop menus, managed windows switcher, volume slider/wheel & popup hover\n");
    TopBarController ctrl;
    TopBarConfig cfg{};
    ctrl.setConfig(cfg, 3840.0f, 2160.0f, 1.5f);
    ctrl.setForegroundContext(true, L"资源管理器", false);

    TopBarMetrics m{};
    m.year = 2026;
    m.month = 11;
    m.day = 23;
    m.volumePercent = 40;
    m.managedGroups = {
        { 11, L"Notepad", true },
        { 22, L"Edge", false },
    };
    ctrl.setMetrics(m);

    const auto findLeftItem = [&](TopBarHitId id) -> RectF {
        for (const auto& item : ctrl.leftItems()) {
            if (item.id == id) return item.rect;
        }
        return RectF{};
    };
    const auto findRightItem = [&](TopBarHitId id) -> RectF {
        for (const auto& item : ctrl.rightItems()) {
            if (item.id == id) return item.rect;
        }
        return RectF{};
    };

    // Desktop "窗口" opens DesktopWindowsMenu and clicking 2nd group returns SwitchManagedGroup(22)
    const RectF winMenuRc = findLeftItem(TopBarHitId::DesktopMenu5);
    ctrl.onMouseClick(centerX(winMenuRc), centerY(winMenuRc));
    check(ctrl.openPopup() == TopBarPopupKind::DesktopWindowsMenu, "DesktopMenu5 opens DesktopWindowsMenu popup");
    check(ctrl.popupLayout().rows.size() >= 3, "DesktopWindowsMenu lists managed groups + rescue");
    ctrl.onCursorMove(centerX(ctrl.popupLayout().rows[1].rect), centerY(ctrl.popupLayout().rows[1].rect));
    check(ctrl.hoveredPopupRow() == 1, "hoveredPopupRow tracks cursor over popup rows");
    const auto swRes = ctrl.onMouseClick(centerX(ctrl.popupLayout().rows[1].rect), centerY(ctrl.popupLayout().rows[1].rect));
    check(swRes.executedAction == TopBarActionId::SwitchManagedGroup && swRes.actionParam == 22,
        "Clicking managed group row emits SwitchManagedGroup(22)");

    // Volume slider drag + wheel
    const RectF volRc = findRightItem(TopBarHitId::VolumeMenu);
    ctrl.onMouseClick(centerX(volRc), centerY(volRc));
    check(ctrl.openPopup() == TopBarPopupKind::VolumeMenu && ctrl.popupLayout().volumeSliderRect.width() > 20.0f,
        "VolumeMenu popup exposes horizontal slider track");
    const auto& sr = ctrl.popupLayout().volumeSliderRect;
    const auto dragRes = ctrl.onVolumeSliderDrag(sr.left + sr.width() * 0.80f);
    check(dragRes.executedAction == TopBarActionId::VolumeSetLevel && dragRes.actionParam == 80,
        "Volume slider drag at 80% sets VolumeSetLevel(80)");
    const auto whRes = ctrl.onWheel(centerX(sr), centerY(sr), 1);
    check(whRes.executedAction == TopBarActionId::VolumeSetLevel && whRes.actionParam == 85,
        "Mouse wheel up inside VolumeMenu steps volume by +5% to 85%");
    // Preserve row 5 == VolumeSetLevel(75) contract
    check(ctrl.popupLayout().rows.size() > 5 &&
          ctrl.popupLayout().rows[5].action == TopBarActionId::VolumeSetLevel &&
          ctrl.popupLayout().rows[5].actionParam == 75,
        "VolumeMenu row 5 remains VolumeSetLevel(75) for Phase 6 verifier compatibility");
}

void testTrayBridgeFilteringAndAppleTopBarTrayLayout() {
    std::printf("[Test 7] TrayBridge system filtering, Apple TopBar tray zone, Bento Control Center & Tray popups\n");
    using stagedeck::visual::TrayBridge;
    using stagedeck::visual::TopBarRenderer;

    // System & StageDeck executables must be excluded from top bar tray migration
    check(TrayBridge::isSystemOrExcludedTrayExe(L"c:\\windows\\system32\\securityhealthsystray.exe", L"securityhealthsystray.exe", L"Windows 安全中心"),
        "filters out Windows Security tray app");
    check(TrayBridge::isSystemOrExcludedTrayExe(L"c:\\windows\\explorer.exe", L"explorer.exe", L"蓝牙设备"),
        "filters out explorer system tray icons");
    check(TrayBridge::isSystemOrExcludedTrayExe(L"c:\\windows\\systemapps\\monotificationux.exe", L"monotificationux.exe", L""),
        "filters out SystemApps executables");
    check(TrayBridge::isSystemOrExcludedTrayExe(L"c:\\tools\\stagedeck.exe", L"stagedeck.exe", L"StageDeck"),
        "filters out StageDeck itself");
    check(TrayBridge::isSystemOrExcludedTrayExe(L"c:\\windows\\system32\\windowspowershell\\v1.0\\powershell.exe", L"powershell.exe", L""),
        "filters out bare PowerShell without tray tooltip");

    // Third-party tray utilities must be preserved
    static constexpr const wchar_t* kExpectedApps[] = {
        L"claude.exe", L"chatgpt.exe", L"weixin.exe", L"steam.exe", L"clash-verge.exe",
        L"translucenttb.exe", L"hipstray.exe", L"womicclient.exe", L"antigravity.exe",
        L"radeonsoftware.exe", L"tailscale-ipn.exe"
    };
    for (const wchar_t* exe : kExpectedApps) {
        const std::wstring path = std::wstring(L"c:\\apps\\") + exe;
        check(!TrayBridge::isSystemOrExcludedTrayExe(path, exe, exe), "keeps third-party background tray app");
    }
    check(!TrayBridge::isSystemOrExcludedTrayExe(L"c:\\ps\\powershell.exe", L"powershell.exe", L"AI Usage"),
        "keeps PowerShell-hosted tray widget when tooltip is present");

    TopBarController ctrl;
    TopBarConfig cfg{};
    ctrl.setConfig(cfg, 3840.0f, 2160.0f, 1.5f);

    TopBarMetrics m{};
    m.hour = 16;
    m.minute = 8;
    m.weekdayDateText = L"11月27日 周五";
    m.hasBrightness = true;
    m.brightnessPercent = 70;
    m.volumePercent = 45;
    m.hasWifi = true;
    m.wifiConnected = true;
    m.hasBluetooth = true;
    m.bluetoothEnabled = true;

    const wchar_t* names[] = { L"Claude", L"ChatGPT", L"WeChat", L"Steam", L"Clash Verge", L"TranslucentTB", L"Huorong", L"WO Mic" };
    for (int i = 0; i < 8; ++i) {
        TopBarTrayApp ta{};
        ta.id = names[i];
        ta.displayName = names[i];
        ta.tooltip = names[i];
        ta.exePath = std::wstring(L"C:\\Apps\\") + names[i] + L".exe";
        ta.pid = static_cast<uint32_t>(1000 + i);
        m.trayApps.push_back(std::move(ta));
    }
    ctrl.setMetrics(m);

    // Apple clock preserves HH:mm in primaryText and places date/weekday in secondaryText
    const auto& clockItem = ctrl.rightItems().back();
    check(clockItem.id == TopBarHitId::ClockCalendar &&
          clockItem.primaryText == L"16:08" &&
          clockItem.secondaryText == L"11月27日 周五",
        "Apple clock preserves HH:mm primaryText and adds weekdayDateText in secondaryText");

    // Tray items sit cleanly to the left of rightItems without colliding with leftItems or rightItems
    check(!ctrl.trayItems().empty() && ctrl.trayItems().back().isOverflowToggle &&
          ctrl.trayItems().back().trayIndex == -1,
        "trayItems ends with TrayOverflowToggle (-1) right next to divider");
    bool trayOrderedAndNoOverlap = true;
    const float minRightLeft = ctrl.rightItems().front().rect.left;
    const float maxLeftRight = ctrl.leftItems().back().rect.right;
    TopBarTrayBox firstAppBox{};
    for (size_t i = 0; i < ctrl.trayItems().size(); ++i) {
        const auto& tb = ctrl.trayItems()[i];
        if (tb.trayIndex == 0) firstAppBox = tb;
        if (tb.rect.left < maxLeftRight || tb.rect.right > minRightLeft) trayOrderedAndNoOverlap = false;
        if (i > 0 && tb.rect.left < ctrl.trayItems()[i - 1].rect.right - 0.5f) trayOrderedAndNoOverlap = false;
    }
    check(trayOrderedAndNoOverlap, "all top-bar tray items sit cleanly between left and right zones without overlap");

    // Left-click tray app 0 -> TrayOpenApp(0); Right-click -> TrayOpenContextMenu(0)
    check(!firstAppBox.isOverflowToggle && firstAppBox.rect.width() > 1.0f && firstAppBox.trayIndex == 0,
        "visible tray box maps cleanly to trayApps[0]");
    check(ctrl.hitTestTrayIndex(centerX(firstAppBox.rect), centerY(firstAppBox.rect)) == 0,
        "hitTestTrayIndex returns trayIndex 0");
    const auto openRes = ctrl.onMouseClick(centerX(firstAppBox.rect), centerY(firstAppBox.rect));
    check(openRes.executedAction == TopBarActionId::TrayOpenApp && openRes.actionParam == 0,
        "left-clicking top-bar tray app emits TrayOpenApp(0)");

    const auto rClickRes = ctrl.onRightMouseClick(centerX(firstAppBox.rect), centerY(firstAppBox.rect));
    check(rClickRes.executedAction == TopBarActionId::TrayOpenContextMenu && rClickRes.actionParam == 0,
        "right-clicking top-bar tray app emits TrayOpenContextMenu(0)");

    ctrl.openTrayAppContextMenu(0, centerX(firstAppBox.rect));
    check(ctrl.openPopup() == TopBarPopupKind::TrayAppMenu && ctrl.popupLayout().selectedTrayIndex == 0,
        "TrayAppMenu opens cleanly with selectedTrayIndex = 0");
    RectF quitRow{};
    for (const auto& r : ctrl.popupLayout().rows) {
        if (r.action == TopBarActionId::TrayQuitAppProcess) quitRow = r.rect;
    }
    check(quitRow.width() > 10.0f, "TrayAppMenu exposes TrayQuitAppProcess action");
    const auto q1 = ctrl.onMouseClick(centerX(quitRow), centerY(quitRow));
    check(q1.awaitingConfirmation && q1.executedAction == TopBarActionId::None,
        "TrayQuitAppProcess arms 2-step dangerous confirmation on 1st click");
    const auto q2 = ctrl.onMouseClick(centerX(quitRow), centerY(quitRow));
    check(q2.executedAction == TopBarActionId::TrayQuitAppProcess && q2.actionParam == 0,
        "TrayQuitAppProcess executes on 2nd confirmation click");

    // Overflow toggle opens iOS tray grid popup listing all 8 apps
    const auto& toggleBox = ctrl.trayItems().back();
    ctrl.onMouseClick(centerX(toggleBox.rect), centerY(toggleBox.rect));
    check(ctrl.openPopup() == TopBarPopupKind::TrayOverflowMenu &&
          ctrl.popupLayout().rows.size() == 8,
        "TrayOverflowToggle opens TrayOverflowMenu grid containing all 8 tray apps");
    if (!ctrl.popupLayout().rows.empty()) {
        const auto gridRightClick = ctrl.onRightMouseClick(
            centerX(ctrl.popupLayout().rows[0].rect), centerY(ctrl.popupLayout().rows[0].rect));
        check(gridRightClick.executedAction == TopBarActionId::TrayOpenContextMenu &&
              gridRightClick.actionParam == 0,
            "right-clicking tile in TrayOverflowMenu emits TrayOpenContextMenu(0)");
    }

    // Bento Control Center slider & media checks
    RectF ccRc{};
    for (const auto& it : ctrl.rightItems()) {
        if (it.id == TopBarHitId::ControlCenter) ccRc = it.rect;
    }
    ctrl.onMouseClick(centerX(ccRc), centerY(ccRc));
    check(ctrl.openPopup() == TopBarPopupKind::ControlCenter &&
          ctrl.popupLayout().volumeSliderRect.width() > 80.0f &&
          ctrl.popupLayout().displaySliderRect.width() > 80.0f &&
          ctrl.popupLayout().mediaPlayRect.width() > 10.0f,
        "ControlCenter builds iOS Bento grid with Display/Sound capsule sliders and Media controls");
    const auto brRes = ctrl.onDisplaySliderDrag(
        ctrl.popupLayout().displaySliderRect.left + ctrl.popupLayout().displaySliderRect.width() * 0.5f);
    check(brRes.executedAction == TopBarActionId::BrightnessSetLevel && brRes.actionParam == 50,
        "onDisplaySliderDrag emits BrightnessSetLevel(50)");

    TopBarRenderer renderer;
    check(renderer.initialize(), "Direct2D/DirectWrite/WIC TopBarRenderer initializes cleanly");

    // Verify top bar renders with 100% transparent backdrop (alpha == 0 at corners) while icons stay opaque
    HWND probeHw = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, L"STATIC", L"", WS_POPUP,
        -32000, -32000, 64, 64, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (probeHw) {
        const bool barAcrylicAfterAttach = renderer.attachWindowSurface(probeHw, 3840, 36, false, true);
        check(!barAcrylicAfterAttach && !renderer.isAcrylicActive(probeHw),
            "attachWindowSurface(isPopup=false) keeps bar on pure transparent layered mode (zero acrylic backdrop strip)");
    }
    stagedeck::visual::PreviewPixels barPx{};
    if (probeHw && renderer.renderBar(probeHw, ctrl, {}, &barPx)) {
        const bool cornerTransparent = !barPx.bgra.empty() && barPx.bgra[3] == 0;
        const size_t botRowIdx = (static_cast<size_t>(barPx.height - 1) * barPx.width) * 4u;
        const bool bottomTransparent = (botRowIdx + 3 < barPx.bgra.size()) && barPx.bgra[botRowIdx + 3] == 0;
        bool midGapTransparent = true;
        if (barPx.width > 1200 && barPx.height > 10) {
            for (uint32_t y = 0; y < barPx.height; ++y) {
                const size_t idx = (static_cast<size_t>(y) * barPx.width + 1000u) * 4u;
                if (barPx.bgra[idx + 3] != 0) { midGapTransparent = false; break; }
            }
        }
        check(cornerTransparent && bottomTransparent && midGapTransparent,
            "transparent TopBar renders with alpha==0 background across corners, unused middle span, and bottom edge");
        renderer.detachWindowSurface(probeHw);
    }
    if (probeHw) DestroyWindow(probeHw);
    renderer.shutdown();
}

int runLiveTrayAndAcrylicProbe() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    stagedeck::visual::TrayBridge tray;
    tray.refresh(false);
    std::printf("=== Live TrayBridge Probe: %zu apps ===\n", tray.apps().size());
    for (const auto& a : tray.apps()) {
        const uint32_t iw = a.icon ? a.icon->width : 0;
        const uint32_t ih = a.icon ? a.icon->height : 0;
        auto toUtf8 = [](const std::wstring& ws) -> std::string {
            if (ws.empty()) return {};
            const int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
            std::string out(static_cast<size_t>(std::max(0, n)), '\0');
            if (n > 0) WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), out.data(), n, nullptr, nullptr);
            return out;
        };
        std::printf("  pid=%u exe=%s icon=%ux%u name=%s tip=%s\n",
            a.pid, toUtf8(a.exeNameLower).c_str(), iw, ih,
            toUtf8(a.displayName).c_str(), toUtf8(a.tooltip).c_str());
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"StageDeckProbeHidden";
    RegisterClassExW(&wc);
    HWND hw = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
        L"StageDeckProbeHidden", L"", WS_POPUP, -32000, -32000, 1920, 36, nullptr, nullptr, wc.hInstance, nullptr);
    HWND pop = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
        L"StageDeckProbeHidden", L"", WS_POPUP, -32000, -32000, 320, 240, hw, nullptr, wc.hInstance, nullptr);

    stagedeck::visual::TopBarRenderer renderer;
    const bool initOk = renderer.initialize();
    const bool barAcrylic = hw && renderer.attachWindowSurface(hw, 1920, 36, false, true);
    const bool popAcrylic = pop && renderer.attachWindowSurface(pop, 320, 240, true, true);

    TopBarController ctrl;
    ctrl.setConfig(TopBarConfig{}, 1920.0f, 1080.0f, 1.0f);
    TopBarMetrics m{};
    m.hour = 16;
    m.minute = 8;
    m.weekdayDateText = L"11月27日 周五";
    for (const auto& a : tray.apps()) {
        TopBarTrayApp ta{};
        ta.id = a.id;
        ta.displayName = a.displayName;
        ta.tooltip = a.tooltip;
        ta.exePath = a.exePath;
        ta.pid = a.pid;
        m.trayApps.push_back(std::move(ta));
    }
    ctrl.setMetrics(m);
    const bool renderBarOk = hw && renderer.renderBar(hw, ctrl, tray.apps());
    RectF ccRc{};
    for (const auto& it : ctrl.rightItems()) {
        if (it.id == TopBarHitId::ControlCenter) ccRc = it.rect;
    }
    ctrl.onMouseClick(centerX(ccRc), centerY(ccRc));
    const bool renderPopOk = pop && renderer.renderPopup(pop, ctrl, tray.apps(), 0);

    std::printf("  TopBarRenderer init=%d barAcrylic=%d popAcrylic=%d renderBar=%d renderPop=%d\n",
        initOk ? 1 : 0, barAcrylic ? 1 : 0, popAcrylic ? 1 : 0, renderBarOk ? 1 : 0, renderPopOk ? 1 : 0);

    if (pop) renderer.detachWindowSurface(pop);
    if (hw) renderer.detachWindowSurface(hw);
    renderer.shutdown();
    if (pop) DestroyWindow(pop);
    if (hw) DestroyWindow(hw);

    // Also probe live DesktopItemsBridge enumeration (read-only) & DesktopDrawerOverlay initialization
    DesktopItemsBridge dBridge;
    dBridge.refresh();
    std::printf("=== Live DesktopItemsBridge Probe: %zu items ===\n", dBridge.records().size());
    for (size_t i = 0; i < std::min<size_t>(dBridge.records().size(), 6); ++i) {
        const auto& r = dBridge.records()[i];
        std::printf("  [%zu] icon=%ux%u folder=%d bin=%d path=%ls\n",
            i,
            r.icon ? r.icon->width : 0u,
            r.icon ? r.icon->height : 0u,
            r.item.isFolder ? 1 : 0,
            r.item.isRecycleBin ? 1 : 0,
            r.item.displayName.c_str());
    }

    CoUninitialize();
    return (initOk && renderBarOk && renderPopOk) ? 0 : 1;
}

void testSolidBlackDesktopWallpaperFallback() {
    std::printf("[Test 8] Solid pure-black desktop keeps white foreground text\n");
    uint8_t r = 255, g = 255, b = 255;
    TopBarController::resolveWallpaperFallbackRgb(
        true, 0x00000000u,
        true, 0x00000000u,
        true, 0xFF8090A0u,
        r, g, b);
    check(r == 0 && g == 0 && b == 0,
        "IDesktopWallpaper pure black solid background is preserved instead of replaced by bright default");

    uint8_t sr = 255, sg = 255, sb = 255;
    TopBarController::resolveWallpaperFallbackRgb(
        false, 0u,
        true, 0x00000000u,
        true, 0xFF8090A0u,
        sr, sg, sb);
    check(sr == 0 && sg == 0 && sb == 0,
        "empty wallpaper path honors COLOR_DESKTOP=0 (solid black)");

    TopBarController ctrl;
    ctrl.setWallpaperSampleColor(r, g, b);
    check(!ctrl.useDarkForeground(),
        "pure black desktop selects white top-bar foreground text");

    uint8_t dr = 0, dg = 0, db = 0;
    TopBarController::resolveWallpaperFallbackRgb(
        false, 0u,
        false, 0u,
        false, 0u,
        dr, dg, db);
    check(dr == 220 && dg == 225 && db == 232,
        "non-empty missing wallpaper with zero DWM falls back to light slate default");
}

void testDesktopDrawerOverlaySquirclePixels() {
    std::printf("[Test 9] DesktopItemsBridge natural sort & DesktopDrawerOverlay Apple Squircle pixels\n");
    check(DesktopItemsBridge::naturalLess(L"01_资料", L"02_工程") &&
          DesktopItemsBridge::naturalLess(L"02_工程", L"10_归档"),
        "naturalLess orders numbered desktop folders logically");

    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    {
        DesktopDrawerOverlay drawer;
        RECT mon{ 0, 0, 1280, 720 };
        RECT wa{ 0, 0, 1280, 680 };
        const bool started = drawer.start(mon, wa, 1.5f, {}, true);
        check(started, "DesktopDrawerOverlay initializes cleanly");

        std::vector<DesktopBridgeRecord> recs;
        for (int i = 0; i < 6; ++i) {
            DesktopBridgeRecord rec{};
            rec.item.id = L"desktop_" + std::to_wstring(i);
            rec.item.displayName = L"项目_" + std::to_wstring(i + 1);
            rec.item.parsingPath = L"C:\\Desktop\\Item_" + std::to_wstring(i + 1);
            auto ico = std::make_shared<PreviewPixels>();
            ico->width = 48;
            ico->height = 48;
            ico->bgra.resize(48u * 48u * 4u, 0);
            for (size_t k = 0; k + 3 < ico->bgra.size(); k += 4) {
                ico->bgra[k + 0] = 240;
                ico->bgra[k + 1] = 160;
                ico->bgra[k + 2] = 60;
                ico->bgra[k + 3] = 255;
            }
            rec.icon = ico;
            recs.push_back(std::move(rec));
        }
        drawer.setTestExternalItems(std::move(recs));
        drawer.setStageEmptyContext(true);

        PreviewPixels sheetPx{};
        check(drawer.isGpuLiquidGlassActive(),
            "DesktopDrawerOverlay initializes D3D11 + DirectComposition Liquid Glass shader pipeline");
        check(drawer.renderSheetToPixelsForTest(sheetPx) && sheetPx.width > 400 && sheetPx.height > 150,
            "DesktopDrawerOverlay renders Apple Liquid Glass Squircle card to pixel buffer");

        // Card rests at padX=54 (36*1.5), topBouncePad=78 (52*1.5) inside rendered Liquid Glass surface
        const int padX = static_cast<int>(std::lround(36.0f * 1.5f));
        const int padTop = static_cast<int>(std::lround(52.0f * 1.5f));
        const int cardW = static_cast<int>(std::lround(drawer.controller().cardRectScreen().width()));
        const int cardH = static_cast<int>(std::lround(drawer.controller().cardRectScreen().height()));

        auto alphaAt = [&](int x, int y) -> uint8_t {
            if (x < 0 || y < 0 || x >= static_cast<int>(sheetPx.width) || y >= static_cast<int>(sheetPx.height)) return 0;
            const size_t idx = (static_cast<size_t>(y) * sheetPx.width + static_cast<size_t>(x)) * 4u + 3u;
            return sheetPx.bgra[idx];
        };
        auto lumaAt = [&](int x, int y) -> int {
            if (x < 0 || y < 0 || x >= static_cast<int>(sheetPx.width) || y >= static_cast<int>(sheetPx.height)) return 0;
            const size_t idx = (static_cast<size_t>(y) * sheetPx.width + static_cast<size_t>(x)) * 4u;
            return static_cast<int>(sheetPx.bgra[idx]) + static_cast<int>(sheetPx.bgra[idx + 1]) + static_cast<int>(sheetPx.bgra[idx + 2]);
        };

        const uint8_t centerA = alphaAt(padX + cardW / 2, padTop + cardH / 2);
        const uint8_t farOutsideCornerA = alphaAt(padX + 2, padTop + 2);
        const uint8_t deepInsideSquircleA = alphaAt(padX + 28, padTop + 28);
        const int topRimLuma = lumaAt(padX + cardW / 2, padTop + 1);
        const int exteriorShadowLuma = lumaAt(padX + cardW / 2, padTop - 6);
        check(centerA >= 200, "Drawer center card alpha is well populated");
        check(farOutsideCornerA < 60 && deepInsideSquircleA >= 180,
            "Apple Squircle rounds top-left corner softly while filling body cleanly");
        check(topRimLuma > exteriorShadowLuma + 80,
            "Liquid Glass top bevel rim renders crisp bright specular highlight above exterior shadow");

        drawer.stop();
    }
    if (SUCCEEDED(comHr)) CoUninitialize();
}

void testRightDockOverlayLiquidGlassAndFolderBridge() {
    std::printf("[Test 10] RightDockOverlay Liquid Glass pixels & DesktopItemsBridge custom folder newest-first sort\n");
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // 1. Verify DesktopItemsBridge custom directory newest-first + excluded names
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path tmpDir = fs::temp_directory_path(ec) / L"StageDeckAirDropBridgeTest";
        fs::remove_all(tmpDir, ec);
        fs::create_directories(tmpDir, ec);

        const fs::path oldFile = tmpDir / L"old_shot.txt";
        const fs::path newFile = tmpDir / L"new_shot.txt";
        { std::ofstream f1(oldFile); f1 << "old"; }
        { std::ofstream f2(newFile); f2 << "new"; }
        const auto nowTp = fs::file_time_type::clock::now();
        fs::last_write_time(oldFile, nowTp - std::chrono::minutes(10), ec);
        fs::last_write_time(newFile, nowTp, ec);

        DesktopItemsBridge customBridge;
        customBridge.setCustomDirectory(tmpDir.wstring(), true);
        customBridge.refresh();
        check(customBridge.records().size() == 2 &&
              customBridge.records()[0].item.displayName.find(L"new_shot") != std::wstring::npos,
            "DesktopItemsBridge custom folder places newest item first");

        customBridge.setExcludedNames({ L"new_shot.txt", L"new_shot" });
        customBridge.refresh();
        check(customBridge.records().size() == 1 &&
              customBridge.records()[0].item.displayName.find(L"old_shot") != std::wstring::npos,
            "DesktopItemsBridge excludedNames filters out isolated item cleanly");

        fs::remove_all(tmpDir, ec);
    }

    // 2. Verify RightDockOverlay GPU Liquid Glass folder sheet rendering & Squircle pixels
    {
        RightDockOverlay dock;
        dock.setTestIsolateExternalActions(true);
        RECT mon{ 0, 0, 1920, 1080 };
        RECT wa{ 0, 0, 1920, 1032 };
        check(dock.start(mon, wa, 1.5f, {}, true), "RightDockOverlay initializes cleanly");

        std::vector<DesktopBridgeRecord> recs;
        for (int i = 0; i < 6; ++i) {
            DesktopBridgeRecord rec{};
            rec.item.id = L"air_" + std::to_wstring(i);
            rec.item.displayName = L"素材_" + std::to_wstring(i + 1);
            rec.item.parsingPath = L"C:\\Desktop\\隔空传送\\IMG_" + std::to_wstring(i + 1) + L".png";
            auto ico = std::make_shared<PreviewPixels>();
            ico->width = 48;
            ico->height = 48;
            ico->bgra.resize(48u * 48u * 4u, 255);
            rec.icon = ico;
            recs.push_back(std::move(rec));
        }
        dock.setTestExternalFolderItems(std::move(recs));
        dock.controller().setFolderOpen(true, 100.0);

        check(dock.isGpuLiquidGlassActive(),
            "RightDockOverlay initializes D3D11 + DirectComposition Liquid Glass pipelines");

        PreviewPixels px{};
        check(dock.renderFolderSheetToPixelsForTest(px) && px.width > 300 && px.height > 300,
            "RightDockOverlay renders Liquid Glass folder sheet to GPU pixel buffer");

        const int padLeft = static_cast<int>(std::lround(40.0f * 1.5f));
        const int padTop = static_cast<int>(std::lround(24.0f * 1.5f));
        const int cardW = static_cast<int>(std::lround(dock.controller().folderRectScreen().width()));
        const int cardH = static_cast<int>(std::lround(dock.controller().folderRectScreen().height()));

        auto alphaAt = [&](int x, int y) -> uint8_t {
            if (x < 0 || y < 0 || x >= static_cast<int>(px.width) || y >= static_cast<int>(px.height)) return 0;
            return px.bgra[(static_cast<size_t>(y) * px.width + static_cast<size_t>(x)) * 4u + 3u];
        };
        auto lumaAt = [&](int x, int y) -> int {
            if (x < 0 || y < 0 || x >= static_cast<int>(px.width) || y >= static_cast<int>(px.height)) return 0;
            const size_t i = (static_cast<size_t>(y) * px.width + static_cast<size_t>(x)) * 4u;
            return static_cast<int>(px.bgra[i]) + static_cast<int>(px.bgra[i + 1]) + static_cast<int>(px.bgra[i + 2]);
        };

        const uint8_t centerA = alphaAt(padLeft + cardW / 2, padTop + cardH / 2);
        const uint8_t cornerOutA = alphaAt(padLeft + 2, padTop + 2);
        const uint8_t cornerInA = alphaAt(padLeft + 28, padTop + 28);
        const int topRimLuma = lumaAt(padLeft + cardW / 2, padTop + 1);
        const int extShadowLuma = lumaAt(padLeft + cardW / 2, padTop - 6);
        check(centerA >= 200, "Right folder Liquid Glass center alpha is well populated");
        check(cornerOutA < 60 && cornerInA >= 180,
            "Right folder Apple Squircle rounds corners smoothly without kinks");
        check(topRimLuma > extShadowLuma + 80,
            "Right folder Liquid Glass top specular rim shines brightly above exterior shadow");

        dock.stop();
    }
    if (SUCCEEDED(comHr)) CoUninitialize();
}

void testAppNameResolutionAndTopBarLiquidGlassPopups() {
    std::printf("[Test 11] Full app name resolution (Antigravity), glide-switching & TopBar Liquid Glass popup pixels\n");

    // 1. Friendly app name resolution prevents "A..." truncation on Electron / IDE titles
    const std::wstring agFromBrokenTitle = TopBarOverlay::resolveFriendlyAppNameFromMeta(
        L"Antigravity", L"Antigravity", L"Antigravity IDE", L"StageDeck Session - A...");
    check(agFromBrokenTitle == L"Antigravity",
        "Antigravity resolves cleanly to full name even with truncated trailing title suffix");

    const std::wstring unknownWithBrokenSuffix = TopBarOverlay::resolveFriendlyAppNameFromMeta(
        L"customtool", L"Custom Tool", L"", L"Workspace - A...");
    check(unknownWithBrokenSuffix == L"Custom Tool",
        "Unknown app rejects broken 'A...' title suffix in favor of clean ProductName");

    const std::wstring wechatName = TopBarOverlay::resolveFriendlyAppNameFromMeta(
        L"Weixin", L"Weixin", L"Weixin", L"微信");
    check(wechatName == L"微信", "Weixin maps cleanly to Chinese label 微信");

    // 2. Full width allocation for ActiveAppName & ActiveAppMenu + macOS menu glide-switching + display wheel
    TopBarController ctrl;
    TopBarConfig cfg{};
    ctrl.setConfig(cfg, 2560.0f, 1440.0f, 1.5f);
    ctrl.setForegroundContext(false, L"Antigravity", false);

    RectF sysRc{};
    RectF appRc{};
    RectF ccRc{};
    for (const auto& it : ctrl.leftItems()) {
        if (it.id == TopBarHitId::SystemMenu) sysRc = it.rect;
        if (it.id == TopBarHitId::ActiveAppName) appRc = it.rect;
    }
    for (const auto& it : ctrl.rightItems()) {
        if (it.id == TopBarHitId::ControlCenter) ccRc = it.rect;
    }
    check(appRc.width() >= 180.0f,
        "ActiveAppName allocates generous width so 'Antigravity' renders without ellipsis");

    ctrl.onMouseClick(centerX(sysRc), centerY(sysRc));
    check(ctrl.openPopup() == TopBarPopupKind::SystemMenu, "SystemMenu opens on click");
    ctrl.onCursorMove(centerX(appRc), centerY(appRc), true);
    check(ctrl.openPopup() == TopBarPopupKind::ActiveAppMenu &&
          ctrl.popupLayout().title == L"Antigravity" &&
          ctrl.popupLayout().bounds.width() >= 250.0f * 1.5f,
        "macOS glide-switching smoothly opens ActiveAppMenu with full 'Antigravity' title");

    // ControlCenter display wheel adjustment
    TopBarMetrics m = ctrl.metrics();
    m.hasBrightness = true;
    m.brightnessPercent = 55;
    ctrl.setMetrics(m);
    ctrl.onMouseClick(centerX(ccRc), centerY(ccRc));
    check(ctrl.openPopup() == TopBarPopupKind::ControlCenter && ctrl.popupLayout().hasDisplaySlider,
        "ControlCenter opens with display slider");
    const auto& dispSl = ctrl.popupLayout().displaySliderRect;
    const auto wRes = ctrl.onWheel(centerX(dispSl), centerY(dispSl), 2);
    check(wRes.handled && wRes.executedAction == TopBarActionId::BrightnessSetLevel &&
          ctrl.metrics().brightnessPercent == 65,
        "Mousewheel over ControlCenter display slider adjusts brightness smoothly");

    // 3. TopBarOverlay GPU Liquid Glass Control Center Squircle pixels (top bar stays transparent)
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    {
        TopBarOverlay ov;
        RECT mon{ 0, 0, 1920, 1080 };
        check(ov.start(mon, 1.5f, {}, true), "TopBarOverlay initializes cleanly");
        check((GetWindowLongPtrW(ov.popupHwnd(), GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) != 0,
            "TopBarOverlay popup HWND is created with WS_EX_NOREDIRECTIONBITMAP for visible DComp Liquid Glass");
        ov.setTestIsolateExternalActions(true);
        ov.injectTestForeground(false, L"Antigravity", false);

        RectF ovRingRc{};
        RectF ovCcRc{};
        for (const auto& it : ov.controller().leftItems()) {
            if (it.id == TopBarHitId::SystemMenu) ovRingRc = it.rect;
        }
        for (const auto& it : ov.controller().rightItems()) {
            if (it.id == TopBarHitId::ControlCenter) ovCcRc = it.rect;
        }

        const LPARAM lpRingTop = MAKELPARAM(static_cast<int>(centerX(ovRingRc)), 1);
        const LPARAM lpRingMid = MAKELPARAM(static_cast<int>(centerX(ovRingRc)), static_cast<int>(centerY(ovRingRc)));
        const LPARAM lpCcMid = MAKELPARAM(static_cast<int>(centerX(ovCcRc)), static_cast<int>(centerY(ovCcRc)));
        check(SendMessageW(ov.barHwnd(), WM_NCHITTEST, 0, lpRingTop) == HTCLIENT &&
              SendMessageW(ov.barHwnd(), WM_NCHITTEST, 0, lpRingMid) == HTCLIENT &&
              SendMessageW(ov.barHwnd(), WM_NCHITTEST, 0, lpCcMid) == HTCLIENT,
            "Real Win32 WM_NCHITTEST hits SystemMenu (including y=1 top edge) and ControlCenter");

        SendMessageW(ov.barHwnd(), WM_LBUTTONDOWN, MK_LBUTTON, lpRingMid);
        check(ov.controller().openPopup() == TopBarPopupKind::SystemMenu && IsWindowVisible(ov.popupHwnd()),
            "Real Win32 WM_LBUTTONDOWN on top-left circle visibly opens SystemMenu");

        const auto& popBounds = ov.controller().popupLayout().bounds;
        const LPARAM lpShadowHalo = MAKELPARAM(static_cast<int>(popBounds.left) + 12, static_cast<int>(popBounds.top) - 6);
        const LPARAM lpInsidePop = MAKELPARAM(static_cast<int>(centerX(popBounds)), static_cast<int>(centerY(popBounds)));
        check(SendMessageW(ov.popupHwnd(), WM_NCHITTEST, 0, lpShadowHalo) == HTTRANSPARENT &&
              SendMessageW(ov.popupHwnd(), WM_NCHITTEST, 0, lpInsidePop) == HTCLIENT,
            "Popup outer shadow margin passes clicks through (HTTRANSPARENT) while body accepts clicks");

        SendMessageW(ov.barHwnd(), WM_LBUTTONDOWN, MK_LBUTTON, lpCcMid);
        check(ov.controller().openPopup() == TopBarPopupKind::ControlCenter && IsWindowVisible(ov.popupHwnd()),
            "Real Win32 WM_LBUTTONDOWN on ControlCenter switches popup cleanly");

        const auto& px = ov.lastPopupBitmap();
        check(px.width > 200 && px.height > 200,
            "TopBarOverlay ControlCenter Liquid Glass renders non-empty bitmap");

        const int pad = 33; // round(22 * 1.5) when GPU Liquid Glass active
        const int bodyW = static_cast<int>(std::lround(ov.controller().popupLayout().bounds.width()));
        const int bodyH = static_cast<int>(std::lround(ov.controller().popupLayout().bounds.height()));
        if (static_cast<int>(px.width) >= bodyW + 40 && static_cast<int>(px.height) >= bodyH + 40) {
            auto alphaAt = [&](int x, int y) -> uint8_t {
                if (x < 0 || y < 0 || x >= static_cast<int>(px.width) || y >= static_cast<int>(px.height)) return 0;
                return px.bgra[(static_cast<size_t>(y) * px.width + static_cast<size_t>(x)) * 4u + 3u];
            };
            const uint8_t centerA = alphaAt(pad + bodyW / 2, pad + bodyH / 2);
            const uint8_t cornerOutA = alphaAt(pad + 1, pad + 1);
            const uint8_t cornerInA = alphaAt(pad + 26, pad + 26);
            check(centerA >= 200, "ControlCenter Liquid Glass center alpha is well populated");
            check(cornerOutA < 75 && cornerInA >= 180,
                "ControlCenter Apple Squircle rounds 22 DIP corners smoothly without sharp clipping");

            int brightUiPx = 0;
            int blueTilePx = 0;
            for (int y = pad + 18; y < pad + bodyH - 18; ++y) {
                for (int x = pad + 18; x < pad + bodyW - 18; ++x) {
                    const size_t i = (static_cast<size_t>(y) * px.width + static_cast<size_t>(x)) * 4u;
                    const uint8_t b = px.bgra[i + 0];
                    const uint8_t g = px.bgra[i + 1];
                    const uint8_t r = px.bgra[i + 2];
                    if (r >= 210 && g >= 210 && b >= 210) ++brightUiPx;
                    if (b >= 195 && g >= 95 && r <= 70) ++blueTilePx;
                }
            }
            check(brightUiPx >= 800, "ControlCenter renders crisp white Bento UI text & slider tracks on Liquid Glass");
            check(blueTilePx >= 400, "ControlCenter renders vibrant accent blue Bento toggles on Liquid Glass");
        }
        ov.stop();
    }
    if (SUCCEEDED(comHr)) CoUninitialize();
}

void testBarHitCoverageLivePresentAndZOrderRegression() {
    std::printf("[Test 12] Regression: full bar hit alpha, live Present, Z-order & visual PNG verification\n");
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    {
        // 1. Live mode (testIsolateExternalActions == false) advances fluid springs and increments popupPaintCount
        TopBarOverlay ov;
        RECT mon{ 0, 0, 1920, 1080 };
        check(ov.start(mon, 1.5f, {}, true), "Live-mode TopBarOverlay starts cleanly");
        TopBarMetrics m = ov.controller().metrics();
        m.hasBattery = false; // Desktop PC: no power/battery icon
        m.hasWifi = true;
        m.wifiConnected = true;
        m.wifiSsid = L"Studio5G";
        m.hasBluetooth = true;
        m.bluetoothEnabled = true;
        m.stagingEnabled = true;
        m.volumePercent = 32;
        m.year = 2026;
        m.month = 11;
        m.day = 27;
        m.hour = 16;
        m.minute = 28;
        m.weekdayDateText = L"11月27日 周五";
        ov.controller().setMetrics(m);
        ov.injectTestForeground(false, L"Antigravity", false);

        bool hasPowerIcon = false;
        RectF ringRc{}, ccRc{};
        for (const auto& it : ov.controller().leftItems()) {
            if (it.id == TopBarHitId::SystemMenu) ringRc = it.rect;
        }
        for (const auto& it : ov.controller().rightItems()) {
            if (it.id == TopBarHitId::PowerMenu) hasPowerIcon = true;
            if (it.id == TopBarHitId::ControlCenter) ccRc = it.rect;
        }
        check(!hasPowerIcon, "Desktop PC without battery omits PowerMenu icon from top bar");

        // Activate SystemMenu and hover ControlCenter, then verify ZERO alpha==0 holes inside item rect
        const LPARAM lpRingMid = MAKELPARAM(static_cast<int>(centerX(ringRc)), static_cast<int>(centerY(ringRc)));
        SendMessageW(ov.barHwnd(), WM_LBUTTONDOWN, MK_LBUTTON, lpRingMid);
        check(ov.controller().openPopup() == TopBarPopupKind::SystemMenu && ov.popupPaintCount() >= 1,
            "Live mode opens SystemMenu and presents frame via DComp");
        ov.renderBar(false);
        const auto& barPx = ov.lastBarBitmap();
        check(barPx.width == 1920 && barPx.height >= 36, "TopBar bitmap rendered at full resolution");
        auto barAlphaAt = [&](int x, int y) -> uint8_t {
            if (x < 0 || y < 0 || x >= static_cast<int>(barPx.width) || y >= static_cast<int>(barPx.height)) return 0;
            return barPx.bgra[(static_cast<size_t>(y) * barPx.width + static_cast<size_t>(x)) * 4u + 3u];
        };
        const int rx0 = static_cast<int>(ringRc.left) + 1;
        const int rx1 = static_cast<int>(ringRc.right) - 2;
        const int rym = static_cast<int>(centerY(ringRc));
        check(barAlphaAt(rx0, 0) > 0 && barAlphaAt(rx0, 1) > 0 && barAlphaAt(rx1, 1) > 0 &&
              barAlphaAt(rx0, rym) > 0 && barAlphaAt(rx0, static_cast<int>(barPx.height) - 1) > 0,
            "Active SystemMenu bar item maintains non-zero hit alpha across corners and y=0..bottom");

        // Verify raiseTopBarAboveOverlay keeps barHwnd STRICTLY above popupHwnd above another topmost overlay
        HWND dummyOverlay = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            L"STATIC", L"DummyOverlay", WS_POPUP | WS_VISIBLE,
            0, 0, 200, 200, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (dummyOverlay) {
            SetWindowPos(dummyOverlay, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            glass_ui::raiseTopBarAboveOverlay(ov.barHwnd(), ov.popupHwnd());
            check(glass_ui::isWindowStrictlyAbove(ov.barHwnd(), ov.popupHwnd()) &&
                  glass_ui::isWindowStrictlyAbove(ov.popupHwnd(), dummyOverlay),
                "raiseTopBarAboveOverlay enforces barHwnd > popupHwnd > other topmost overlays");
            DestroyWindow(dummyOverlay);
        }

        // Open ControlCenter in live mode (non-isolated) and verify popupPaintCount increments without snapSettled freeze
        const uint64_t paintsBeforeCc = ov.popupPaintCount();
        const LPARAM lpCcMid = MAKELPARAM(static_cast<int>(centerX(ccRc)), static_cast<int>(centerY(ccRc)));
        SendMessageW(ov.barHwnd(), WM_LBUTTONDOWN, MK_LBUTTON, lpCcMid);
        check(ov.controller().openPopup() == TopBarPopupKind::ControlCenter &&
              ov.popupPaintCount() > paintsBeforeCc &&
              IsWindowVisible(ov.popupHwnd()),
            "Live mode ControlCenter click opens, presents SwapChain, and keeps popup visible");

        if (!g_dumpVisualsDir.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(g_dumpVisualsDir, ec);
            const std::filesystem::path dir(g_dumpVisualsDir);

            // Bar bitmap (composite over dark sky gradient so transparent bar symbols show cleanly)
            PreviewPixels barComposite = ov.lastBarBitmap();
            for (uint32_t y = 0; y < barComposite.height; ++y) {
                for (uint32_t x = 0; x < barComposite.width; ++x) {
                    const size_t i = (static_cast<size_t>(y) * barComposite.width + x) * 4u;
                    const float a = static_cast<float>(barComposite.bgra[i + 3]) / 255.0f;
                    const uint8_t bgB = 42, bgG = 28, bgR = 22;
                    barComposite.bgra[i + 0] = static_cast<uint8_t>(std::min(255.0f, barComposite.bgra[i + 0] + bgB * (1.0f - a)));
                    barComposite.bgra[i + 1] = static_cast<uint8_t>(std::min(255.0f, barComposite.bgra[i + 1] + bgG * (1.0f - a)));
                    barComposite.bgra[i + 2] = static_cast<uint8_t>(std::min(255.0f, barComposite.bgra[i + 2] + bgR * (1.0f - a)));
                    barComposite.bgra[i + 3] = 255;
                }
            }
            savePreviewPixelsPng(barComposite, (dir / "topbar_antigravity.png").wstring());

            ov.setTestIsolateExternalActions(true);
            ov.renderPopup(true);
            savePreviewPixelsPng(ov.lastPopupBitmap(), (dir / "control_center_glass.png").wstring());

            SendMessageW(ov.barHwnd(), WM_LBUTTONDOWN, MK_LBUTTON, lpRingMid);
            ov.renderPopup(true);
            savePreviewPixelsPng(ov.lastPopupBitmap(), (dir / "system_menu_glass.png").wstring());

            RectF appRc{};
            for (const auto& it : ov.controller().leftItems()) {
                if (it.id == TopBarHitId::ActiveAppName) appRc = it.rect;
            }
            const LPARAM lpAppMid = MAKELPARAM(static_cast<int>(centerX(appRc)), static_cast<int>(centerY(appRc)));
            SendMessageW(ov.barHwnd(), WM_LBUTTONDOWN, MK_LBUTTON, lpAppMid);
            ov.renderPopup(true);
            savePreviewPixelsPng(ov.lastPopupBitmap(), (dir / "active_app_glass.png").wstring());
        }
        ov.stop();
    }
    if (SUCCEEDED(comHr)) CoUninitialize();
}

void testRightDockTransparentPillPinnedShortcutsAndFullscreenHide() {
    std::printf("[Test 13] RightDock live transparency, drag-to-pin shortcuts, JSON roundtrip & fullscreen auto-hide\n");
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // 1. Verify pinned shortcuts dedup, drop-zone hit box, and AppSettings JSON serialization round-trip
    {
        RightDockController rc;
        RightDockConfig cfg{};
        cfg.enabled = true;
        rc.setConfig(cfg, RectF{ 0, 0, 1920, 1080 }, RectF{ 0, 0, 1920, 1032 }, 1.5f);
        const float baseH = rc.pillBarRectScreen().height();

        RightPinnedShortcut sc1{};
        sc1.displayName = L"Antigravity";
        sc1.exePath = L"C:\\Program Files\\Antigravity\\Antigravity.exe";
        check(rc.addOrPromoteShortcut(sc1), "First pinned shortcut added to RightDock");

        RightPinnedShortcut sc2{};
        sc2.displayName = L"Notepad";
        sc2.exePath = L"C:\\Windows\\System32\\notepad.exe";
        check(rc.addOrPromoteShortcut(sc2), "Second pinned shortcut added to RightDock");
        check(rc.pinnedShortcuts().size() == 2 && rc.pillBarRectScreen().height() > baseH + 40.0f,
            "RightDock pill height expands smoothly to accommodate pinned shortcuts");

        // Dedup case-insensitively on exePath
        RightPinnedShortcut sc1Dup{};
        sc1Dup.displayName = L"Antigravity IDE";
        sc1Dup.exePath = L"c:\\program files\\antigravity\\antigravity.exe";
        check(rc.addOrPromoteShortcut(sc1Dup) && rc.pinnedShortcuts().size() == 2 &&
              rc.pinnedShortcuts()[0].displayName == L"Antigravity IDE",
            "Duplicate exePath updates metadata without duplicating right-dock shortcut");

        const auto snap = rc.buildSnapshot();
        check(snap.shortcuts.size() == 2 && snap.shortcutBtnsLocal.size() == 2,
            "Snapshot publishes pinned shortcut slot geometry");
        const LPARAM midSc0X = static_cast<LPARAM>(centerX(snap.shortcutBtnsLocal[0]));
        const LPARAM midSc0Y = static_cast<LPARAM>(centerY(snap.shortcutBtnsLocal[0]));
        const auto clickRes = rc.onPillClickDetailLocal(static_cast<float>(midSc0X), static_cast<float>(midSc0Y), 100.0);
        check(clickRes.hit == RightPillHit::Shortcut && clickRes.shortcutIndex == 0,
            "Clicking shortcut button returns exact RightPillHit::Shortcut + index");

        check(rc.isScreenPointInDropZone(1880.0f, snap.pillBarRectScreen.top + 10.0f) &&
              !rc.isScreenPointInDropZone(600.0f, 500.0f),
            "Right-edge drop zone accepts drag coordinates near pill and rejects screen center");

        check(rc.removeShortcutAt(0) && rc.pinnedShortcuts().size() == 1,
            "removeShortcutAt removes pinned shortcut cleanly");

        // JSON persistence round-trip
        stagedeck::config::AppSettings s{};
        s.rightPinnedShortcuts = rc.pinnedShortcuts();
        std::string json;
        std::string err;
        stagedeck::config::AppSettings parsed{};
        check(stagedeck::config::serializeSettingsJson(s, json) &&
              stagedeck::config::deserializeSettingsJson(json, parsed, &err) &&
              parsed.rightPinnedShortcuts.size() == 1 &&
              parsed.rightPinnedShortcuts[0].exePath == L"C:\\Windows\\System32\\notepad.exe",
            "AppSettings JSON serializes and deserializes rightPinnedShortcuts losslessly");
    }

    // 2. Verify RightDockOverlay pill renders live-transparent (zero cloudy frosted glass card) + pinned shortcuts
    {
        RightDockOverlay dock;
        dock.setTestIsolateExternalActions(true);
        RECT mon{ 0, 0, 1920, 1080 };
        RECT wa{ 0, 0, 1920, 1032 };
        check(dock.start(mon, wa, 1.5f, {}, true), "RightDockOverlay initializes for transparent pill pixel test");

        std::vector<RightPinnedShortcut> pinned;
        pinned.push_back(RightPinnedShortcut{
            L"c:\\windows\\explorer.exe", L"文件资源管理器", L"C:\\Windows\\explorer.exe" });
        pinned.push_back(RightPinnedShortcut{
            L"c:\\windows\\system32\\notepad.exe", L"记事本", L"C:\\Windows\\System32\\notepad.exe" });
        dock.controller().setPinnedShortcuts(pinned);
        dock.controller().setDragDropHover(true, 100.0);
        for (int i = 1; i <= 12; ++i) {
            dock.controller().tick(100.0 + i * 16.0);
        }

        const auto snap = dock.controller().buildSnapshot();
        PreviewPixels pillPx{};
        check(dock.renderPillToPixelsForTest(pillPx) && pillPx.width > 40 && pillPx.height > 180,
            "RightDockOverlay renders transparent pill bitmap with pinned shortcuts & drop slot");

        auto alphaAt = [&](int x, int y) -> uint8_t {
            if (x < 0 || y < 0 || x >= static_cast<int>(pillPx.width) || y >= static_cast<int>(pillPx.height)) return 255;
            return pillPx.bgra[(static_cast<size_t>(y) * pillPx.width + static_cast<size_t>(x)) * 4u + 3u];
        };
        // Corner/margin pixels & vertical gap between WeChat and Folder MUST have alpha == 0 (pure live transparency!)
        const int pad = static_cast<int>(std::lround(16.0f * 1.5f));
        const int gapY = pad + static_cast<int>(std::lround((snap.wechatBtnLocal.bottom + snap.folderBtnLocal.top) * 0.5f));
        const int midX = static_cast<int>(pillPx.width / 2);
        const int wcMidY = pad + static_cast<int>(centerY(snap.wechatBtnLocal));
        check(alphaAt(2, 2) == 0 && alphaAt(midX, 2) == 0 && alphaAt(midX, gapY) == 0 &&
              alphaAt(static_cast<int>(pillPx.width) - 3, wcMidY) == 0,
            "RightDock pill background & inter-icon gaps have alpha == 0 (no cloudy static Liquid Glass card)");
        check(alphaAt(midX, wcMidY) >= 160,
            "RightDock pill floating icons render with crisp solid alpha over transparent backdrop");

        if (!g_dumpVisualsDir.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(g_dumpVisualsDir, ec);
            const std::filesystem::path dir(g_dumpVisualsDir);
            PreviewPixels comp = pillPx;
            for (uint32_t y = 0; y < comp.height; ++y) {
                const float t = static_cast<float>(y) / static_cast<float>((std::max)(1u, comp.height - 1));
                for (uint32_t x = 0; x < comp.width; ++x) {
                    const size_t i = (static_cast<size_t>(y) * comp.width + x) * 4u;
                    const float a = static_cast<float>(comp.bgra[i + 3]) / 255.0f;
                    // Simulate vibrant autumn-leaf Wallpaper Engine motion backdrop behind transparent pill
                    const float bgR = 165.0f * (1.0f - t) + 38.0f * t + 18.0f * std::sin(x * 0.12f + y * 0.04f);
                    const float bgG = 48.0f * (1.0f - t) + 74.0f * t + 10.0f * std::cos(y * 0.08f);
                    const float bgB = 34.0f * (1.0f - t) + 96.0f * t;
                    comp.bgra[i + 0] = static_cast<uint8_t>((std::clamp)(comp.bgra[i + 0] + bgB * (1.0f - a), 0.0f, 255.0f));
                    comp.bgra[i + 1] = static_cast<uint8_t>((std::clamp)(comp.bgra[i + 1] + bgG * (1.0f - a), 0.0f, 255.0f));
                    comp.bgra[i + 2] = static_cast<uint8_t>((std::clamp)(comp.bgra[i + 2] + bgR * (1.0f - a), 0.0f, 255.0f));
                    comp.bgra[i + 3] = 255;
                }
            }
            savePreviewPixelsPng(comp, (dir / "right_dock_transparent_pill.png").wstring());
        }
        dock.stop();
    }

    // 3. Fullscreen video / app auto-hide suppresses StripController (even AlwaysVisible), DesktopDrawerController, and RightDockController
    {
        StripController sc;
        StripControllerConfig scCfg{};
        scCfg.mode = StripDisplayMode::AlwaysVisible;
        sc.setConfig(scCfg, 100.0);
        sc.setDisplayMetrics(1080, 1.5f, 1920);
        sc.setGroups({ 1, 2 }, 120.0);
        for (int i = 0; i < 40; ++i) sc.tick(130.0 + i * 16.0);
        check(sc.isVisible(), "StripController AlwaysVisible is visible before fullscreen");
        sc.setFullscreenHidden(true, 900.0);
        check(!sc.isVisible() && sc.state() == StripAnimState::Hidden,
            "StripController AlwaysVisible hides completely during fullscreen");
        sc.setFullscreenHidden(false, 1200.0);
        check(sc.isVisible(), "StripController AlwaysVisible restores automatically after exiting fullscreen");

        DesktopDrawerController dc;
        DrawerConfig dcCfg{};
        dcCfg.autoShowOnEmptyStage = true;
        dc.setConfig(dcCfg, RectF{ 0, 0, 1920, 1080 }, RectF{ 0, 0, 1920, 1032 }, 1.5f);
        dc.onStageEmptyChanged(true, 100.0);
        for (int i = 0; i < 40; ++i) dc.tick(110.0 + i * 16.0);
        check(dc.buildSnapshot().sheetVisible, "DesktopDrawer visible on empty desktop before fullscreen");
        dc.setFullscreenHidden(true, 900.0);
        const auto dSnapFs = dc.buildSnapshot();
        check(!dSnapFs.sheetVisible && !dSnapFs.pillVisible,
            "DesktopDrawer hides both sheet and bottom pill during fullscreen");
        dc.setFullscreenHidden(false, 1200.0);
        for (int i = 0; i < 40; ++i) dc.tick(1210.0 + i * 16.0);
        check(dc.buildSnapshot().sheetVisible, "DesktopDrawer restores cleanly after exiting fullscreen");

        RightDockController rc;
        RightDockConfig rcCfg{};
        rcCfg.enabled = true;
        rc.setConfig(rcCfg, RectF{ 0, 0, 1920, 1080 }, RectF{ 0, 0, 1920, 1032 }, 1.5f);
        rc.setFolderOpen(true, 100.0);
        rc.setFullscreenHidden(true, 200.0);
        check(rc.buildSnapshot().fullscreenHidden && !rc.isFolderVisibleOrAnimating(),
            "RightDockController marks fullscreenHidden and collapses overlays during fullscreen");
        rc.setFullscreenHidden(false, 400.0);
        check(!rc.buildSnapshot().fullscreenHidden, "RightDockController clears fullscreenHidden after exit");
    }

    if (SUCCEEDED(comHr)) CoUninitialize();
}

int countCurrentProcessThreads() noexcept {
    const DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return -1;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    int cnt = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID == pid) ++cnt;
    }
    CloseHandle(snap);
    return cnt;
}

void testResourceLeakAndSharedGpuRegression() {
    std::printf("[Test 14] Shared LiquidGlass GPU device, TopBar/Capture churn leak & GSMTC stop regression\n");
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    auto makeDummyHwnd = [](bool layered, int w, int h) -> HWND {
        const DWORD ex = layered ? (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED)
                                 : (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP);
        return CreateWindowExW(ex, L"STATIC", L"SD_LeakTestDummy", WS_POPUP,
            -2000, -2000, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    };

    // 1. Multiple LiquidGlassSurface instances must share ONE GPU D3D11 device (no 4x AMD driver thread bloat)
    HWND w1 = makeDummyHwnd(false, 200, 120);
    HWND w2 = makeDummyHwnd(false, 200, 120);
    HWND w3 = makeDummyHwnd(false, 200, 120);
    HWND w4 = makeDummyHwnd(false, 200, 120);
    {
        LiquidGlassSurface g1, g2, g3, g4;
        check(g1.init(w1), "LiquidGlassSurface g1 initialized");
        const int thrAfterG1 = countCurrentProcessThreads();
        check(g2.init(w2) && g3.init(w3) && g4.init(w4), "LiquidGlassSurface g2..g4 initialized");
        const int thrAfterG4 = countCurrentProcessThreads();
        if (g1.hasGpuPipeline()) {
            check(g1.d3dDevice() != nullptr &&
                  g1.d3dDevice() == g2.d3dDevice() &&
                  g2.d3dDevice() == g3.d3dDevice() &&
                  g3.d3dDevice() == g4.d3dDevice(),
                "All 4 LiquidGlassSurface instances share a single ID3D11Device");
            check(thrAfterG1 > 0 && thrAfterG4 >= thrAfterG1 && (thrAfterG4 - thrAfterG1) <= 1,
                "Adding LiquidGlassSurface g2..g4 spawns <= 1 additional thread");
        }
        g4.shutdown();
        g3.shutdown();
        g2.shutdown();
        g1.shutdown();
    }
    for (HWND hw : { w1, w2, w3, w4 }) {
        if (hw) DestroyWindow(hw);
    }

    // 2. TopBarRenderer attach/render/detach churn regression (20 cycles)
    {
        TopBarController ctrl;
        TopBarConfig cfg{};
        ctrl.setConfig(cfg, 1280.0f, 720.0f, 1.0f);
        TopBarMetrics m{};
        m.hasWifi = true;
        m.wifiConnected = true;
        m.wifiSsid = L"LeakTestNet";
        m.hasBluetooth = true;
        m.bluetoothEnabled = true;
        ctrl.setMetrics(m);

        HWND barHw = makeDummyHwnd(true, 1280, 24);
        HWND popHw = makeDummyHwnd(false, 360, 420);
        TopBarRenderer ren;
        check(ren.initialize(), "TopBarRenderer initializes without creating unused D3D11 device");

        // Warm-up 1 cycle
        ren.attachWindowSurface(barHw, 1280, 24, false, true);
        ren.attachWindowSurface(popHw, 360, 420, true, true);
        ctrl.onMouseClick(1240.0f, 12.0f);
        PreviewPixels barPx, popPx;
        ren.renderBar(barHw, ctrl, {}, &barPx);
        ren.capturePopupBackdrop(popHw, 0, 0, 360, 420, true);
        ren.renderPopup(popHw, ctrl, {}, 12, &popPx);
        ren.detachWindowSurface(popHw);

        HANDLE self = GetCurrentProcess();
        DWORD hnd0 = 0;
        GetProcessHandleCount(self, &hnd0);
        const DWORD gdi0 = GetGuiResources(self, GR_GDIOBJECTS);
        const DWORD usr0 = GetGuiResources(self, GR_USEROBJECTS);
        const int thr0 = countCurrentProcessThreads();

        for (int i = 0; i < 20; ++i) {
            const int cw = (i % 2 == 0) ? 360 : 400;
            const int ch = (i % 2 == 0) ? 420 : 460;
            ren.attachWindowSurface(popHw, cw, ch, true, true);
            ren.capturePopupBackdrop(popHw, 0, 0, cw, ch, true);
            ren.renderPopup(popHw, ctrl, {}, 12, &popPx);
            ren.renderBar(barHw, ctrl, {}, &barPx);
            ren.detachWindowSurface(popHw);
        }

        DWORD hnd1 = 0;
        GetProcessHandleCount(self, &hnd1);
        const DWORD gdi1 = GetGuiResources(self, GR_GDIOBJECTS);
        const DWORD usr1 = GetGuiResources(self, GR_USEROBJECTS);
        const int thr1 = countCurrentProcessThreads();
        std::printf("  Renderer churn 20x delta: Thr=%d Hnd=%lld GDI=%lld USER=%lld\n",
            thr1 - thr0,
            static_cast<long long>(hnd1) - static_cast<long long>(hnd0),
            static_cast<long long>(gdi1) - static_cast<long long>(gdi0),
            static_cast<long long>(usr1) - static_cast<long long>(usr0));
        check(thr1 - thr0 <= 2, "TopBarRenderer churn leaks <= 2 threads");
        check(static_cast<long long>(gdi1) - static_cast<long long>(gdi0) <= 2, "TopBarRenderer churn leaks <= 2 GDI objects");
        check(static_cast<long long>(usr1) - static_cast<long long>(usr0) <= 2, "TopBarRenderer churn leaks <= 2 USER objects");
        check(static_cast<long long>(hnd1) - static_cast<long long>(hnd0) <= 64, "TopBarRenderer churn handles stay bounded");

        ren.shutdown();
        if (popHw) DestroyWindow(popHw);
        if (barHw) DestroyWindow(barHw);
    }

    // 3. TopBarOverlay GSMTC thread boundedness & non-blocking stop under stalled RPC
    {
        TopBarOverlay ov;
        RECT mon{ 0, 0, 1280, 720 };
        check(ov.start(mon, 1.0f, {}, true), "TopBarOverlay starts cleanly for GSMTC boundedness test");
        ov.setReserveWorkArea(false);
        const int thrBefore = countCurrentProcessThreads();
        for (int i = 0; i < 20; ++i) {
            ov.pauseMediaIfPlayingAsync();
        }
        Sleep(150);
        const int thrAfter = countCurrentProcessThreads();
        const auto tStop0 = std::chrono::steady_clock::now();
        ov.stop();
        const double stopMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - tStop0).count();
        std::printf("  TopBarOverlay GSMTC 20x trigger: Thr delta=%d stop=%.1fms\n",
            thrAfter - thrBefore, stopMs);
        check(thrAfter - thrBefore <= 3, "Repeated GSMTC calls do not spawn detached threads");
        check(stopMs < 3000.0, "TopBarOverlay::stop() never hangs on stalled NPSMSvc GSMTC RPC");
    }

    // 4. CaptureService source churn & PrintWindow/trim regression
    {
        HWND dummyGlass = makeDummyHwnd(false, 200, 120);
        HWND targetWin = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC",
            L"SD_CapTarget", WS_POPUP | WS_VISIBLE, -2000, -2000, 320, 200,
            nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        LiquidGlassSurface capDev;
        if (capDev.init(dummyGlass) && capDev.d3dDevice() && targetWin) {
            CaptureService cap(capDev.d3dDevice(), dummyGlass, WM_APP + 190);
            HANDLE self = GetCurrentProcess();
            const DWORD gdi0 = GetGuiResources(self, GR_GDIOBJECTS);
            const DWORD usr0 = GetGuiResources(self, GR_USEROBJECTS);
            const int thr0 = countCurrentProcessThreads();
            const DWORD selfPid = GetCurrentProcessId();

            for (int i = 0; i < 15; ++i) {
                const CaptureSource sOn[1]{ CaptureSource{ targetWin, selfPid, false } };
                cap.setSources(sOn);
                cap.captureSnapshotNow(targetWin, selfPid, 40);
                cap.update();
                cap.clear();
            }

            const DWORD gdi1 = GetGuiResources(self, GR_GDIOBJECTS);
            const DWORD usr1 = GetGuiResources(self, GR_USEROBJECTS);
            const int thr1 = countCurrentProcessThreads();
            std::printf("  CaptureService churn 15x delta: Thr=%d GDI=%lld USER=%lld\n",
                thr1 - thr0,
                static_cast<long long>(gdi1) - static_cast<long long>(gdi0),
                static_cast<long long>(usr1) - static_cast<long long>(usr0));
            check(thr1 - thr0 <= 4, "CaptureService churn leaks <= 4 threads");
            check(static_cast<long long>(gdi1) - static_cast<long long>(gdi0) <= 4, "CaptureService churn leaks <= 4 GDI objects");
            check(static_cast<long long>(usr1) - static_cast<long long>(usr0) <= 4, "CaptureService churn leaks <= 4 USER objects");
        }
        if (targetWin) DestroyWindow(targetWin);
        capDev.shutdown();
        if (dummyGlass) DestroyWindow(dummyGlass);
    }

    if (SUCCEEDED(comHr)) CoUninitialize();
}

void testRealTimeWgcLiveBackdropAndOpenCloseLeakRegression() {
    std::printf("[Test 15] Real-time WGC GPU live backdrop, shared monitor session & open/close leak regression\n");
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    auto makeExcludedGlassHwnd = [](int x, int y, int w, int h) -> HWND {
        HWND hw = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            L"STATIC", L"SD_LiveGlassTest", WS_POPUP,
            x, y, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (hw) SetWindowDisplayAffinity(hw, WDA_EXCLUDEFROMCAPTURE);
        return hw;
    };

    HWND wA = makeExcludedGlassHwnd(120, 120, 320, 220);
    HWND wB = makeExcludedGlassHwnd(500, 120, 320, 220);
    LiquidGlassSurface gA, gB;

    if (gA.init(wA) && gB.init(wB) && gA.hasGpuPipeline() && gB.hasGpuPipeline()) {
        check(gA.ensureSwapChainSize(320, 220) && gB.ensureSwapChainSize(320, 220),
            "Live backdrop test surfaces initialize DirectComposition swapchains");

        constexpr UINT kMsgLiveA = WM_APP + 210;
        constexpr UINT kMsgLiveB = WM_APP + 211;
        gA.setLiveBackdropActive(true, wA, kMsgLiveA, 120, 120, 320, 220);
        check(gA.isLiveBackdropActive(), "Surface A activates real-time WGC monitor backdrop");

        const int thrWithA = countCurrentProcessThreads();
        gB.setLiveBackdropActive(true, wB, kMsgLiveB, 500, 120, 320, 220);
        check(gB.isLiveBackdropActive(), "Surface B joins shared WGC monitor backdrop");
        const int thrWithAB = countCurrentProcessThreads();
        check(thrWithAB - thrWithA <= 1,
            "Second concurrent LiquidGlassSurface shares the same HMONITOR WGC session (<=1 extra thread)");

        LiquidGlassFrameParams params{};
        params.anchorX = 160.0f;
        params.anchorY = 110.0f;
        params.cardWidth = 280.0f;
        params.cardHeight = 180.0f;
        params.cornerRadiusPx = 22.0f;
        params.smoothRatio = 1.60f;
        params.squircleExp = 3.8f;
        params.opacity = 1.0f;
        params.meniscusAxis = GlassMeniscusAxis::BottomDome;
        params.darkTheme = true;
        params.dpiScale = 1.0f;

        uint64_t notifyA = 0;
        uint64_t notifyB = 0;
        const auto tStart = std::chrono::steady_clock::now();
        while (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tStart).count() < 650.0) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.hwnd == wA && msg.message == kMsgLiveA) {
                    ++notifyA;
                    if (gA.consumeLiveBackdropFrame()) {
                        gA.render(params);
                    }
                    continue;
                }
                if (msg.hwnd == wB && msg.message == kMsgLiveB) {
                    ++notifyB;
                    if (gB.consumeLiveBackdropFrame()) {
                        gB.render(params);
                    }
                    continue;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (gA.liveBackdropFrameCount() >= 3 && gB.liveBackdropFrameCount() >= 3) {
                break;
            }
            Sleep(5);
        }
        // Final poll in case frame arrived right before loop exit
        gA.consumeLiveBackdropFrame();
        gB.consumeLiveBackdropFrame();

        std::printf("  Live WGC glass backdrop (650ms window): A_frames=%llu (notifies=%llu) B_frames=%llu (notifies=%llu)\n",
            static_cast<unsigned long long>(gA.liveBackdropFrameCount()),
            static_cast<unsigned long long>(notifyA),
            static_cast<unsigned long long>(gB.liveBackdropFrameCount()),
            static_cast<unsigned long long>(notifyB));
        check(gA.liveBackdropFrameCount() >= 1 && gB.liveBackdropFrameCount() >= 1,
            "Both shared LiquidGlassSurface instances receive live GPU monitor frames via WGC");

        PreviewPixels pxLive{};
        check(gA.render(params, &pxLive, true) && pxLive.width == 320 && pxLive.height == 220,
            "LiquidGlassSurface renders refracted Squircle pixels directly from live GPU backdrop texture");
        const uint8_t centerA = pxLive.bgra[(110u * 320u + 160u) * 4u + 3u];
        const uint8_t cornerOutA = pxLive.bgra[(2u * 320u + 2u) * 4u + 3u];
        check(centerA >= 200 && cornerOutA < 75,
            "Live GPU backdrop preserves Apple Squircle SDF coverage and smooth exterior alpha");

        // Edge-overhang test: popup overhanging monitor left/top edge (-16, -16) must clamp UV to valid captured subrect
        gA.setLiveBackdropActive(true, wA, kMsgLiveA, -16, -16, 320, 220);
        const auto tEdge = std::chrono::steady_clock::now();
        while (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tEdge).count() < 160.0) {
            if (gA.consumeLiveBackdropFrame()) break;
            Sleep(5);
        }
        PreviewPixels pxEdge{};
        check(gA.render(params, &pxEdge, true) && pxEdge.width == 320 && pxEdge.height == 220,
            "Edge-overhang live WGC backdrop renders cleanly without UV out-of-bounds crash or empty buffer");

        // Tear down both subscribers -> 0 active WGC sessions
        gA.setLiveBackdropActive(false, nullptr, 0, 0, 0, 0, 0);
        gB.setLiveBackdropActive(false, nullptr, 0, 0, 0, 0, 0);
        check(!gA.isLiveBackdropActive() && !gB.isLiveBackdropActive(),
            "Deactivating live backdrop cleanly releases both subscribers");

        // 10-cycle open/close churn regression
        HANDLE self = GetCurrentProcess();
        Sleep(80);
        DWORD hnd0 = 0;
        GetProcessHandleCount(self, &hnd0);
        const DWORD gdi0 = GetGuiResources(self, GR_GDIOBJECTS);
        const DWORD usr0 = GetGuiResources(self, GR_USEROBJECTS);
        const int thr0 = countCurrentProcessThreads();

        for (int i = 0; i < 10; ++i) {
            gA.setLiveBackdropActive(true, wA, kMsgLiveA, 120 + (i % 3) * 16, 120, 320, 220);
            const auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() < 80.0) {
                MSG msg{};
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    if (msg.hwnd == wA && msg.message == kMsgLiveA) {
                        if (gA.consumeLiveBackdropFrame()) gA.render(params);
                        continue;
                    }
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
                if (gA.consumeLiveBackdropFrame()) break;
                Sleep(4);
            }
            gA.setLiveBackdropActive(false, nullptr, 0, 0, 0, 0, 0);
        }
        Sleep(100);
        DWORD hnd1 = 0;
        GetProcessHandleCount(self, &hnd1);
        const DWORD gdi1 = GetGuiResources(self, GR_GDIOBJECTS);
        const DWORD usr1 = GetGuiResources(self, GR_USEROBJECTS);
        const int thr1 = countCurrentProcessThreads();
        std::printf("  Live WGC open/close 10x delta: Thr=%d Hnd=%lld GDI=%lld USER=%lld\n",
            thr1 - thr0,
            static_cast<long long>(hnd1) - static_cast<long long>(hnd0),
            static_cast<long long>(gdi1) - static_cast<long long>(gdi0),
            static_cast<long long>(usr1) - static_cast<long long>(usr0));
        check(thr1 - thr0 <= 3, "Live WGC 10x open/close churn leaks <= 3 threads");
        check(static_cast<long long>(gdi1) - static_cast<long long>(gdi0) <= 4, "Live WGC 10x open/close leaks <= 4 GDI objects");
        check(static_cast<long long>(usr1) - static_cast<long long>(usr0) <= 4, "Live WGC 10x open/close leaks <= 4 USER objects");
        check(static_cast<long long>(hnd1) - static_cast<long long>(hnd0) <= 64, "Live WGC 10x open/close handles stay bounded");
    }

    gB.shutdown();
    gA.shutdown();
    if (wB) DestroyWindow(wB);
    if (wA) DestroyWindow(wA);

    // Verify StripRenderer and LiquidGlassSurface share a single process-wide ID3D11Device,
    // and SettingsWindow populates its real 5-tab child controls inside WM_CREATE (no blank window).
    {
        WNDCLASSEXW swc{};
        swc.cbSize = sizeof(swc);
        swc.lpfnWndProc = DefWindowProcW;
        swc.hInstance = GetModuleHandleW(nullptr);
        swc.lpszClassName = L"StageDeckSharedDevCheck";
        RegisterClassExW(&swc);
        HWND dummyA = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW, swc.lpszClassName, L"",
            WS_POPUP, 0, 0, 128, 128, nullptr, nullptr, swc.hInstance, nullptr);
        HWND dummyB = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW, swc.lpszClassName, L"",
            WS_POPUP, 0, 0, 128, 128, nullptr, nullptr, swc.hInstance, nullptr);
        StripRenderer sr;
        LiquidGlassSurface lg;
        const bool srOk = dummyA && sr.initialize(dummyA);
        const bool lgOk = dummyB && lg.init(dummyB);
        check(srOk && lgOk && sr.device() != nullptr && sr.device() == lg.d3dDevice(),
            "StripRenderer and LiquidGlassSurface share the exact same ID3D11Device instance");
        lg.shutdown();
        if (dummyB) DestroyWindow(dummyB);
        if (dummyA) DestroyWindow(dummyA);

        SettingsWindow sw;
        sw.show(stagedeck::config::AppSettings::defaults(), {});
        HWND tabHw = sw.isOpen() ? FindWindowExW(sw.hwnd(), nullptr, WC_TABCONTROLW, nullptr) : nullptr;
        const int tabCount = tabHw ? static_cast<int>(SendMessageW(tabHw, TCM_GETITEMCOUNT, 0, 0)) : 0;
        int childCount = 0;
        if (sw.isOpen()) {
            EnumChildWindows(sw.hwnd(), [](HWND, LPARAM lp) -> BOOL {
                ++(*reinterpret_cast<int*>(lp));
                return TRUE;
            }, reinterpret_cast<LPARAM>(&childCount));
        }
        check(sw.isOpen() && tabHw != nullptr && tabCount == 5 && childCount >= 60,
            "SettingsWindow populates real 5-tab Win32 child controls on open (never blank)");
        sw.close();
    }

    if (SUCCEEDED(comHr)) CoUninitialize();
}

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--probe-live-tray") == 0) {
            return runLiveTrayAndAcrylicProbe();
        }
        if (std::strcmp(argv[i], "--dump-visuals") == 0 && i + 1 < argc) {
            g_dumpVisualsDir = argv[++i];
        }
    }
    std::printf("=== StageDeck Phase 6 TopBarController Unit Tests ===\n");
    testAppearanceAndWallpaperContrast();
    testLeftItemsAndFocusReplacement();
    testRightItemsOrderingAndFormatting();
    testSystemMenuDangerousConfirmation();
    testAllRightPopupsAndCalendarMonthGrid();
    testDesktopWindowsPopupVolumeSliderAndWheel();
    testTrayBridgeFilteringAndAppleTopBarTrayLayout();
    testSolidBlackDesktopWallpaperFallback();
    testDesktopDrawerOverlaySquirclePixels();
    testRightDockOverlayLiquidGlassAndFolderBridge();
    testAppNameResolutionAndTopBarLiquidGlassPopups();
    testBarHitCoverageLivePresentAndZOrderRegression();
    testRightDockTransparentPillPinnedShortcutsAndFullscreenHide();
    testResourceLeakAndSharedGpuRegression();
    testRealTimeWgcLiveBackdropAndOpenCloseLeakRegression();
    std::printf("=== SUMMARY: PASS=%d FAIL=%d ===\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
