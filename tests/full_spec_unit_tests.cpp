#include "app/PendingHandoff.h"
#include "common/AppSettings.h"
#include "common/MotionTokens.h"
#include "core/AppleSquircle.h"
#include "core/CardLayout.h"
#include "core/DesktopDrawerController.h"
#include "core/DragController.h"
#include "core/FlightController.h"
#include "core/LunarCalendar.h"
#include "core/RightDockController.h"
#include "core/SlotLayout.h"
#include "core/StageModel.h"
#include "core/StripController.h"
#include "core/StripInputGate.h"
#include "core/TopBarController.h"
#include "visual/StripRenderer.h"
#include "window/RescueService.h"
#include "window/WindowTracker.h"

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char* msg) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("[FAIL] %s\n", msg);
    }
}

bool nearEq(float a, float b, float eps = 1.0f) {
    return std::fabs(a - b) <= eps;
}

void testAppSettingsJsonClampingAndHotkeys() {
    std::printf("[Test 1] AppSettings JSON round-trip, clamping & hotkey conflict detection\n");
    using namespace stagedeck::config;

    AppSettings s = AppSettings::defaults();
    s.stripSide = StripSide::Right;
    s.stripMode = stagedeck::core::StripDisplayMode::DesktopOnly;
    s.edgeTriggerDelayMs = 150.0f;
    s.leaveHoldDelayMs = 240.0f;
    s.stripZoneWidthDip = 320.0f;
    s.cardMaxHeightDip = 180.0f;
    s.cardGapDip = 48.0f;
    s.maxVisibleCards = 5;
    s.hoverScale = 1.22f;
    s.tiltAngleDeg = 42.0f;
    s.perspectiveDistanceDip = 2000.0f;
    s.animationSpeed = 1.35f;
    s.upperLayersAlignTop = false;
    s.hoverShowTitle = true;
    s.blurBackgroundCards = true;
    s.hoverFullscreenPreview = true;
    s.clickDesktopToStow = false;
    s.onlyShowListDoNotHide = true;
    s.autoPauseBackgroundMedia = true;
    s.desktopIconsMode = DesktopIconsMode::AlwaysHide;
    s.disableSnapDuringDrag = false;
    s.smoothGapShiftAndInsertAtGap = true;
    s.multiMonitorMode = MultiMonitorMode::PerMonitor;
    s.autoStart = true;
    s.reducedMotionMode = ReducedMotionMode::AlwaysOn;
    s.toggleHotkey = L"Ctrl+Shift+Space";
    s.rescueHotkey = L"Ctrl+Alt+Shift+R";
    s.excludedProcesses = { L"obs64.exe", L"wegame.exe" };
    s.topBarMode = stagedeck::core::TopBarDisplayMode::HideOnFullscreen;
    s.topBarReserveWorkArea = false;
    s.topBarShowLunarCalendar = false;
    s.topBarShowHolidays = true;
    s.lockTopBarIconOrder = true;
    s.topBarHiddenIcons = { L"media", L"search" };

    std::string json;
    check(serializeSettingsJson(s, json), "serializeSettingsJson succeeds");
    check(!json.empty(), "serialized JSON is non-empty");

    AppSettings round{};
    std::string err;
    check(deserializeSettingsJson(json, round, &err), "deserializeSettingsJson succeeds");
    check(round.stripSide == StripSide::Right, "stripSide round-trips");
    check(round.stripMode == stagedeck::core::StripDisplayMode::DesktopOnly, "stripMode round-trips");
    check(nearEq(round.edgeTriggerDelayMs, 150.0f), "edgeTriggerDelayMs round-trips");
    check(round.maxVisibleCards == 5, "maxVisibleCards round-trips");
    check(nearEq(round.hoverScale, 1.22f, 0.01f), "hoverScale round-trips");
    check(round.hoverShowTitle && round.blurBackgroundCards && round.hoverFullscreenPreview, "appearance flags round-trip");
    check(round.onlyShowListDoNotHide && round.autoPauseBackgroundMedia && round.smoothGapShiftAndInsertAtGap, "rule flags round-trip");
    check(round.multiMonitorMode == MultiMonitorMode::PerMonitor && round.autoStart, "multiMonitorMode & autoStart round-trip");
    check(round.excludedProcesses.size() == 2 && round.excludedProcesses[0] == L"obs64.exe", "excludedProcesses round-trip");
    check(!round.isTopBarIconVisible(L"media") && round.isTopBarIconVisible(L"clock"), "hidden icons helper filters correctly");

    const auto layout = round.toLayoutTokens();
    check(layout.rightSide && layout.blurBackgroundCards && nearEq(layout.tiltAngleDeg, 42.0f),
        "toLayoutTokens forwards rightSide, blurBackgroundCards & tiltAngleDeg");

    // Clamping test
    AppSettings extreme = AppSettings::defaults();
    extreme.edgeTriggerDelayMs = 9999.0f;
    extreme.hoverScale = 0.2f;
    extreme.tiltAngleDeg = 120.0f;
    extreme.animationSpeed = 9.0f;
    extreme.clampAll();
    check(nearEq(extreme.edgeTriggerDelayMs, 500.0f) &&
          nearEq(extreme.hoverScale, 1.0f, 0.01f) &&
          nearEq(extreme.tiltAngleDeg, 60.0f) &&
          nearEq(extreme.animationSpeed, 3.0f, 0.01f),
        "clampAll clamps out-of-range values to spec bounds");

    AppSettings broken = AppSettings::defaults();
    check(!deserializeSettingsJson("{ not valid json", broken, &err), "malformed JSON returns false");

    // Hotkey parsing & conflict detection
    unsigned int m1 = 0, v1 = 0;
    check(parseSettingsHotkey(L"Ctrl+Alt+Shift+S", m1, v1) && v1 == 'S', "parses standard hotkey spec");
    check(!parseSettingsHotkey(L"S", m1, v1), "rejects hotkey missing modifiers");
    check(hotkeysConflict(L"Ctrl+Alt+Shift+R", L"shift+alt+ctrl+r"), "detects modifier-order-independent conflict");
    check(!hotkeysConflict(L"Ctrl+Alt+Shift+S", L"Ctrl+Alt+Shift+R"), "distinct keys do not conflict");

    // Temp file save/load without touching AppData
    const auto tmpDir = std::filesystem::temp_directory_path() / L"sd_fullspec_settings_test";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);
    const auto cfgPath = tmpDir / L"settings.json";
    check(saveSettingsToFile(cfgPath.wstring(), round, &err), "saveSettingsToFile writes UTF-8 JSON");
    AppSettings reloaded{};
    check(loadSettingsFromFile(cfgPath.wstring(), reloaded, &err) && reloaded.stripSide == StripSide::Right,
        "loadSettingsFromFile reads back persisted settings");
    std::filesystem::remove_all(tmpDir, ec);
}

void testLunarCalendarAccuracy() {
    std::printf("[Test 2] Chinese Lunar Calendar, leap month, solar terms & holidays\n");
    using namespace stagedeck::core;

    const auto d1901 = computeLunarDayInfo(1901, 2, 19);
    check(d1901.lunarYear == 1901 && d1901.lunarMonth == 1 && d1901.lunarDay == 1 && !d1901.isLeapMonth,
        "1901-02-19 maps to Lunar 1901-01-01");

    const auto d2024 = computeLunarDayInfo(2024, 2, 10);
    check(d2024.lunarYear == 2024 && d2024.lunarMonth == 1 && d2024.lunarDay == 1 &&
          d2024.zodiac == L"龙" && d2024.holiday == L"春节",
        "2024-02-10 maps to Year of Dragon Spring Festival");

    const auto d2025Leap = computeLunarDayInfo(2025, 7, 25);
    check(d2025Leap.lunarYear == 2025 && d2025Leap.lunarMonth == 6 && d2025Leap.lunarDay == 1 &&
          d2025Leap.isLeapMonth && d2025Leap.monthName == L"闰六月",
        "2025-07-25 maps to Leap Month 6 Day 1 (闰六月)");

    const auto d2026NewYear = computeLunarDayInfo(2026, 2, 17);
    check(d2026NewYear.lunarYear == 2026 && d2026NewYear.lunarMonth == 1 && d2026NewYear.lunarDay == 1 &&
          d2026NewYear.zodiac == L"马" && d2026NewYear.holiday == L"春节",
        "2026-02-17 maps to Year of Horse Spring Festival");

    const auto d2026MidAutumn = computeLunarDayInfo(2026, 9, 25);
    check(d2026MidAutumn.lunarMonth == 8 && d2026MidAutumn.lunarDay == 15 && d2026MidAutumn.holiday == L"中秋",
        "2026-09-25 maps to Mid-Autumn Festival");

    const auto d2026National = computeLunarDayInfo(2026, 10, 1);
    check(d2026National.holiday == L"国庆节" && d2026National.isHolidayOrTerm,
        "2026-10-01 detects National Day");
}

void testRightSideStripAndModes() {
    std::printf("[Test 3] Right-side geometry, badges, StripInputGate, DesktopOnly & HotkeyOnly modes\n");
    using namespace stagedeck;
    using namespace stagedeck::core;
    using namespace stagedeck::layout;

    LayoutTokens rt = kDefaultLayout;
    rt.rightSide = true;
    const SlotGeometry sg = computeSlotGeometry(2160, 1.5f, 3, rt, 3840);
    check(nearEq(sg.axisPx, 3840.0f - 36.0f), "right-side axisPx sits 36 px from right edge");
    check(nearEq(sg.leftPx, 3840.0f - 36.0f - 347.0f), "right-side leftPx aligns flush left of right axis");

    const RectF slot0 = computeSlotBox(sg, 0);
    const RectF card0 = computeCardLayer(slot0, 1600.0f, 1200.0f, 0, 1, rt);
    check(nearEq(card0.right, slot0.right), "right-side single-window card aligns flush right in slot");

    const RectF badge0 = computeBadgeRect(slot0, 0, 1.5f, rt);
    check(nearEq(badge0.right, 3840.0f - 21.0f), "right-side bottom badge protrudes 15 px right toward screen edge");

    // StripController right-side edge trigger + positive slideX
    StripControllerConfig rcfg{};
    rcfg.mode = StripDisplayMode::AutoHide;
    rcfg.layout = rt;
    StripController ctrl(rcfg);
    ctrl.setDisplayMetrics(2160, 1.5f, 3840);
    ctrl.setGroups({ 10, 20 }, 0.0);
    check(!ctrl.isVisible() && ctrl.slideX() > 100.0f, "right-side hidden strip slides offscreen positive X");

    ctrl.onPointerMove(3839.0f, 500.0f, 10.0);
    ctrl.tick(200.0);
    check(ctrl.isVisible(), "right-side edge pointer reveals strip");

    // StripInputGate right-side trigger check
    StripInputGate gate;
    StripInputSnapshot snap{};
    snap.monitorLeft = 0;
    snap.monitorRight = 3840;
    snap.monitorTop = 0;
    snap.monitorBottom = 2160;
    snap.virtualLeft = 0;
    snap.virtualTop = 0;
    snap.virtualRight = 3840;
    snap.virtualBottom = 2160;
    snap.zoneRight = 431;
    snap.edgeRight = 1;
    snap.rightSide = true;
    snap.trackMoves = false;
    gate.publish(snap);
    check(!gate.onMove(100, 500, 1.0), "right-side gate ignores far-left move while hidden");
    check(gate.onMove(3839, 500, 2.0), "right-side gate wakes on right edge move");
    check(gate.takePointer(2.0).x == 3839, "gate preserves monitor-local coordinate x=3839");

    // DesktopOnly mode
    StripControllerConfig dcfg{};
    dcfg.mode = StripDisplayMode::DesktopOnly;
    StripController dctrl(dcfg);
    dctrl.setDisplayMetrics(2160, 1.5f, 3840);
    dctrl.setGroups({ 1, 2 }, 0.0);
    dctrl.onPointerMove(0.0f, 500.0f, 10.0);
    dctrl.tick(200.0);
    check(!dctrl.isVisible(), "DesktopOnly stays hidden on edge hover while context inactive");
    dctrl.setDesktopVisibleContext(true, 300.0);
    dctrl.tick(1000.0);
    check(dctrl.state() == StripAnimState::ShownFlat && dctrl.isVisible(),
        "DesktopOnly reveals flat when desktop/empty stage becomes active");
    dctrl.setDesktopVisibleContext(false, 1100.0);
    dctrl.tick(1700.0);
    check(dctrl.state() == StripAnimState::Hidden, "DesktopOnly hides cleanly when app enters stage");

    // HotkeyOnly mode
    StripControllerConfig hcfg{};
    hcfg.mode = StripDisplayMode::HotkeyOnly;
    StripController hctrl(hcfg);
    hctrl.setDisplayMetrics(2160, 1.5f, 3840);
    hctrl.setGroups({ 1, 2 }, 0.0);
    hctrl.onPointerMove(0.0f, 500.0f, 10.0);
    hctrl.tick(200.0);
    check(!hctrl.isVisible(), "HotkeyOnly suppresses mouse edge trigger");
    check(hctrl.toggleHotkeyReveal(300.0), "toggleHotkeyReveal reveals strip");
    hctrl.tick(1000.0);
    check(hctrl.state() == StripAnimState::ShownFlat, "HotkeyOnly reaches ShownFlat");
    check(!hctrl.toggleHotkeyReveal(1100.0), "second toggleHotkeyReveal hides strip");
    hctrl.tick(1700.0);
    check(hctrl.state() == StripAnimState::Hidden, "HotkeyOnly hides after toggle off");
}

void testReducedMotionFlightAndGapInsert() {
    std::printf("[Test 4] FlightController & DragController reducedMotion (120 ms) and arbitrary gap insertion\n");
    using namespace stagedeck;
    using namespace stagedeck::core;

    FlightControllerConfig fcfg{};
    fcfg.reducedMotion = true;
    FlightController fc(fcfg);
    FlightWindowSpec inSpec{};
    inSpec.hwnd = 1001;
    inSpec.groupId = 10;
    inSpec.startRect = { 36, 50, 383, 267 };
    inSpec.destRect = { 400, 100, 1600, 1000 };
    inSpec.startTilt = 1.0f;
    inSpec.destTilt = 0.0f;
    fc.startTransition(1, 0.0, { inSpec }, {});
    fc.tick(60.0, 1);
    const auto mid = fc.buildRenderList();
    check(mid.size() == 1 && nearEq(mid[0].tilt, 0.0f, 1e-4f) &&
          nearEq(mid[0].rect.left, 400.0f, 1.0f) && mid[0].opacity > 0.1f && mid[0].opacity < 0.99f,
        "reducedMotion flight fades gently without 3D tilt or screen-crossing travel");
    const auto evDone = fc.tick(130.0, 2);
    check(evDone.incomingReadyToRestore.size() == 1, "reducedMotion flight reaches T1 right around 120 ms");

    // Arbitrary gap index computation & StageModel splitWindowToNewStripAt
    const int idx = DragController::computeGapInsertIndex(500.0f, 100.0f, 300.0f, 4, 0);
    check(idx >= 1 && idx <= 3, "computeGapInsertIndex maps pointer Y to middle slot");

    StageModel model;
    auto mk = [](WindowId id, const wchar_t* title) {
        stagedeck::WindowItem w{};
        w.hwnd = id;
        w.pid = static_cast<uint32_t>(id);
        w.title = title;
        w.originalRect = { 100, 100, 800, 600 };
        return w;
    };
    const auto g1 = model.addWindowAsNewGroup(mk(1, L"A"), true);
    const auto g2 = model.addWindowAsNewGroup(mk(2, L"B"), false, false);
    const auto g3 = model.addWindowAsNewGroup(mk(3, L"C"), false, false);
    (void)g1; (void)g2; (void)g3;
    model.addWindowAsNewGroup(mk(4, L"Stage1"), true);
    const GroupId stageGid = *model.stage().groupId;
    model.mergeWindowIntoGroup(1, stageGid);
    check(model.splitWindowToNewStripAt(4, 2), "splitWindowToNewStripAt inserts into slot index 2");
    check(model.strip().orderedGroupIds.size() >= 3 &&
          model.groupOfWindow(4) == model.strip().orderedGroupIds[2],
        "split window resides at exact gap slot index 2");
    check(model.checkInvariants(), "StageModel invariants intact after gap insertion");
}

void testTopBarHardwareAndLunarFeatures() {
    std::printf("[Test 5] TopBarController Wi-Fi/Bluetooth/Hibernate/AudioDevices/Lunar/IconReorder\n");
    using namespace stagedeck;
    using namespace stagedeck::core;

    TopBarController ctrl;
    TopBarConfig cfg{};
    cfg.showLunarCalendar = true;
    cfg.showHolidays = true;
    ctrl.setConfig(cfg, 3840.0f, 2160.0f, 1.5f);

    TopBarMetrics m{};
    m.year = 2026;
    m.month = 2;
    m.day = 17;
    m.hasWifi = true;
    m.wifiConnected = true;
    m.wifiSsid = L"StudioWiFi";
    m.wifiSignalPercent = 88;
    m.wifiNetworks = {
        { L"StudioWiFi", 88, true, true },
        { L"Guest5G", 60, true, false },
    };
    m.hasBluetooth = true;
    m.bluetoothEnabled = true;
    m.bluetoothDevices = { { L"AirPods Pro", true } };
    m.hasBrightness = true;
    m.brightnessPercent = 70;
    m.hasHibernate = true;
    m.audioOutputDevices = { { L"dev1", L"Speakers", true }, { L"dev2", L"Headphones", false } };
    m.audioInputDevices = { { L"mic1", L"Studio Mic", true } };
    ctrl.setMetrics(m);

    check(ctrl.rightItems().size() == 14, "desktop rightItems grows to 14 (omitting PowerMenu without battery) when Wi-Fi & Bluetooth present");

    m.hasBattery = true;
    m.batteryPercent = 90;
    ctrl.setMetrics(m);
    check(ctrl.rightItems().size() == 15, "laptop rightItems grows to 15 when battery, Wi-Fi & Bluetooth present");

    const auto findRight = [&](TopBarHitId id) -> RectF {
        for (const auto& it : ctrl.rightItems()) {
            if (it.id == id) return it.rect;
        }
        return {};
    };
    const RectF wifiRc = findRight(TopBarHitId::WifiMenu);
    const RectF btRc = findRight(TopBarHitId::BluetoothMenu);
    check(wifiRc.width() > 0 && btRc.width() > 0, "WifiMenu & BluetoothMenu placed in right zone");

    ctrl.onMouseClick((wifiRc.left + wifiRc.right) * 0.5f, (wifiRc.top + wifiRc.bottom) * 0.5f);
    check(ctrl.openPopup() == TopBarPopupKind::WifiMenu && ctrl.popupLayout().rows.size() >= 3,
        "WifiMenu popup opens with connected SSID & available networks");

    ctrl.onMouseClick((btRc.left + btRc.right) * 0.5f, (btRc.top + btRc.bottom) * 0.5f);
    check(ctrl.openPopup() == TopBarPopupKind::BluetoothMenu && ctrl.popupLayout().rows.size() >= 2,
        "BluetoothMenu popup opens with radio toggle & paired devices");

    // Check SystemMenu keeps row 4 LockWorkstation while adding HibernateSystem & OpenStageDeckSettings
    const RectF sysRc = ctrl.leftItems().front().rect;
    ctrl.onMouseClick((sysRc.left + sysRc.right) * 0.5f, (sysRc.top + sysRc.bottom) * 0.5f);
    check(ctrl.popupLayout().rows.size() > 6 &&
          ctrl.popupLayout().rows[4].action == TopBarActionId::LockWorkstation,
        "SystemMenu preserves row 4 == LockWorkstation even with Hibernate present");
    bool hasHib = false, hasStSettings = false;
    for (const auto& r : ctrl.popupLayout().rows) {
        if (r.action == TopBarActionId::HibernateSystem) hasHib = true;
        if (r.action == TopBarActionId::OpenStageDeckSettings) hasStSettings = true;
    }
    check(hasHib && hasStSettings, "SystemMenu includes HibernateSystem and OpenStageDeckSettings");

    // Check Calendar Lunar cells
    const RectF calRc = findRight(TopBarHitId::ClockCalendar);
    ctrl.onMouseClick((calRc.left + calRc.right) * 0.5f, (calRc.top + calRc.bottom) * 0.5f);
    check(!ctrl.popupLayout().subtitle.empty() && ctrl.popupLayout().subtitle.find(L"马") != std::wstring::npos,
        "Calendar popup subtitle displays Lunar GanZhi/zodiac year");
    bool foundSpringFestivalCell = false;
    for (const auto& cell : ctrl.popupLayout().calendarCells) {
        if (cell.day == 17 && cell.lunarLabel == L"春节" && cell.isHolidayOrTerm) {
            foundSpringFestivalCell = true;
        }
    }
    check(foundSpringFestivalCell, "Feb 17 2026 cell highlights 春节 lunar label");

    // Hide icons & custom order
    cfg.hiddenIcons = { L"media", L"search", L"wifi" };
    cfg.iconOrder = { L"clock", L"control", L"stage" };
    ctrl.setConfig(cfg, 3840.0f, 2160.0f, 1.5f);
    check(ctrl.rightItems().size() == 3 &&
          ctrl.rightItems()[0].id == TopBarHitId::ClockCalendar &&
          ctrl.rightItems()[1].id == TopBarHitId::ControlCenter &&
          ctrl.rightItems()[2].id == TopBarHitId::StageDeckToggle,
        "hiddenIcons & iconOrder control visible right-bar sequence strictly");
}

void testTransparentBadgeRenderParams() {
    std::printf("[Test 6] Transparent icon badge render parameters (zero background plate/border, subtle shadow)\n");
    using namespace stagedeck;

    auto tokens = config::AppSettings::defaults().toLayoutTokens();
    check(nearEq(tokens.iconBorderWidthDip, 0.0f, 1e-4f), "default LayoutTokens sets iconBorderWidthDip == 0");
    check(tokens.iconShadowOpacity > 0.0f && tokens.iconShadowOpacity <= 0.25f,
        "default LayoutTokens iconShadowOpacity is subtle (0 < opacity <= 0.25)");
    check(tokens.iconShadowSpreadDip >= 2.0f && tokens.iconShadowSpreadDip <= 4.0f,
        "default LayoutTokens iconShadowSpreadDip stays in 2..4 DIP");

    const auto p150 = visual::computeBadgeRenderParams(1.5f, tokens);
    check(nearEq(p150.backgroundOpacity, 0.0f, 1e-4f) && nearEq(p150.borderWidthPx, 0.0f, 1e-4f),
        "computeBadgeRenderParams@150% produces 0 background opacity and 0 border width");
    check(p150.shadowAlpha > 0.0f && p150.shadowAlpha <= 0.25f &&
          p150.shadowSpreadPx >= 3.0f && p150.shadowSpreadPx <= 6.0f,
        "computeBadgeRenderParams@150% keeps subtle alpha-silhouette shadow");

    tokens.placeholderBackgroundOpacity = 0.65f;
    const auto pForcedTransparent = visual::computeBadgeRenderParams(1.0f, tokens);
    check(nearEq(pForcedTransparent.backgroundOpacity, 0.0f, 1e-4f) &&
          nearEq(pForcedTransparent.borderWidthPx, 0.0f, 1e-4f),
        "badge background plate stays fully transparent even when placeholderBackgroundOpacity > 0");
}

void testStripPullToStageMergeModel() {
    std::printf("[Test 7] Strip card pull-right onto occupied stage merges windows onto same stage\n");
    using namespace stagedeck;
    using namespace stagedeck::core;

    StageModel m;
    WindowItem wAnti{};
    wAnti.hwnd = 1001;
    wAnti.pid = 10;
    wAnti.title = L"Antigravity";
    WindowItem wChrome{};
    wChrome.hwnd = 2001;
    wChrome.pid = 20;
    wChrome.title = L"Google Chrome";

    const auto gidStage = m.addWindowAsNewGroup(wAnti, true, true);
    const auto gidStrip = m.addWindowAsNewGroup(wChrome, false, true);
    check(gidStage.has_value() && gidStrip.has_value(), "both stage and strip groups exist");
    check(m.stage().groupId == gidStage && m.strip().orderedGroupIds.size() == 1,
        "Antigravity on stage, Google Chrome on strip");

    // Drag-pulling Chrome from strip onto occupied Antigravity stage merges Chrome into stage group
    check(m.mergeWindowIntoGroup(2001, *gidStage), "mergeWindowIntoGroup moves Chrome into active stage");
    check(m.stage().groupId == gidStage && m.strip().orderedGroupIds.empty(),
        "stage keeps Antigravity group and strip card disappears once pulled onto stage");
    const Group* sg = m.findGroup(*gidStage);
    check(sg != nullptr && sg->windows.size() == 2 && sg->windows[0] == 1001 && sg->windows[1] == 2001,
        "active stage holds Antigravity (bottom) and pulled Chrome (top)");
    check(m.checkInvariants(), "StageModel invariants hold after strip-to-stage pull merge");
}

void testAppleSquircleAndDesktopDrawerController() {
    std::printf("[Test 8] Apple continuous Squircle curvature & DesktopDrawerController choreography\n");
    using namespace stagedeck;
    using namespace stagedeck::core;

    // 1. Settings round-trip for desktopDrawerOnEmptyStage
    {
        config::AppSettings s = config::AppSettings::defaults();
        check(s.desktopDrawerOnEmptyStage == true, "desktopDrawerOnEmptyStage defaults true");
        s.desktopDrawerOnEmptyStage = false;
        std::string json;
        config::AppSettings rt{};
        check(config::serializeSettingsJson(s, json) && config::deserializeSettingsJson(json, rt),
            "desktopDrawerOnEmptyStage round-trips through JSON");
        check(rt.desktopDrawerOnEmptyStage == false, "desktopDrawerOnEmptyStage persists false");
    }

    // 2. Apple Continuous-Curvature Squircle G2/G3 smoothness vs sudden circular bend
    {
        const RectF box{ 0.0f, 0.0f, 800.0f, 400.0f };
        const float r = 32.0f;
        const auto pts = buildAppleSquircleContour(box, r, 1.65f, 3.8f, 16);
        check(pts.size() == 4u * 33u, "Squircle contour emits expected symmetric vertex count");

        // Compare top-left corner curve curvature progression from straight edge (s=0) into 45 deg peak (s=0.5)
        const auto pEdge = sampleAppleSquircleCornerNormalized(0.0f, 3.8f);
        const auto pStart1 = sampleAppleSquircleCornerNormalized(0.03f, 3.8f);
        const auto pStart2 = sampleAppleSquircleCornerNormalized(0.06f, 3.8f);
        const auto pMid0 = sampleAppleSquircleCornerNormalized(0.45f, 3.8f);
        const auto pMid1 = sampleAppleSquircleCornerNormalized(0.50f, 3.8f);
        const auto pMid2 = sampleAppleSquircleCornerNormalized(0.55f, 3.8f);

        const float kJoin = computeMengerCurvature(pEdge, pStart1, pStart2);
        const float kApex = computeMengerCurvature(pMid0, pMid1, pMid2);
        check(kJoin < 0.05f && kApex > 1.2f && kJoin * 25.0f < kApex,
            "Apple Squircle starts with near-zero curvature at join and rises gradually to 45 deg apex");

        bool allInside = true;
        for (const auto& pt : pts) {
            if (pt.x < box.left - 1e-3f || pt.x > box.right + 1e-3f ||
                pt.y < box.top - 1e-3f || pt.y > box.bottom + 1e-3f) {
                allInside = false;
                break;
            }
        }
        check(allInside, "All Squircle boundary points remain strictly within card bounds");
    }

    // 3. DesktopDrawerController auto-popup, hide on app, dismiss -> pill, reveal & wheel scroll
    {
        DesktopDrawerController dc;
        DrawerConfig cfg{};
        cfg.autoShowOnEmptyStage = true;
        cfg.cornerRadiusDip = 32.0f;
        dc.setConfig(cfg, RectF{ 0, 0, 1920, 1080 }, RectF{ 0, 0, 1920, 1032 }, 1.5f);

        std::vector<DesktopDrawerItem> items;
        for (int i = 0; i < 24; ++i) {
            DesktopDrawerItem it{};
            it.id = L"item_" + std::to_wstring(i);
            it.displayName = L"Item " + std::to_wstring(i);
            it.parsingPath = L"C:\\Desktop\\Item" + std::to_wstring(i);
            items.push_back(std::move(it));
        }
        dc.setItems(std::move(items));

        // Enters empty desktop (no foreground popup) -> auto slides up with viscous fluid stretch & meniscus dome
        dc.onStageEmptyChanged(true, 0.0);
        auto snap0 = dc.buildSnapshot();
        check(snap0.state == DrawerAnimState::Opening && snap0.sheetVisible && snap0.translateY > 60.0f,
            "Empty stage opens bottom drawer smoothly from below");
        check(snap0.columns >= 5 && snap0.maxScrollPx > 10.0f,
            "24 desktop items lay out multi-column scrollable grid");

        float peakArch = 0.0f;
        float peakEnergy = 0.0f;
        float peakScaleY = 1.0f;
        float peakProgress = 0.0f;
        for (double t = 16.0; t <= 1200.0; t += 16.0) {
            dc.tick(t);
            const auto s = dc.buildSnapshot();
            peakArch = std::max(peakArch, s.archPx);
            peakEnergy = std::max(peakEnergy, s.fluidEnergy);
            peakScaleY = std::max(peakScaleY, s.scaleY);
            peakProgress = std::max(peakProgress, s.progress);
        }
        check(peakArch > 2.0f && peakEnergy > 0.15f && peakScaleY > 1.01f && peakProgress > 1.01f,
            "Viscous fluid springs produce organic meniscus dome, elastic stretch, and soft spring overshoot");

        auto snapOpen = dc.buildSnapshot();
        check(snapOpen.state == DrawerAnimState::Open && std::fabs(snapOpen.translateY) < 0.25f &&
              std::fabs(snapOpen.opacity - 1.0f) < 1e-4f && std::fabs(snapOpen.archPx) < 0.05f &&
              snapOpen.fluidEnergy < 0.01f && std::fabs(snapOpen.scaleX - 1.0f) < 1e-3f &&
              std::fabs(snapOpen.scaleY - 1.0f) < 1e-3f,
            "Drawer settles completely to calm rest after viscous spring settle");

        // Header alignment & clearance past top-right continuous Squircle curve
        const auto& b = snapOpen.buttons;
        auto cy = [](const RectF& r) { return 0.5f * (r.top + r.bottom); };
        const float titleCy = cy(b.titleRect);
        const float maxBtnH = std::max({ b.openFolderBtn.height(), b.refreshBtn.height(), b.collapseBtn.height() });
        const float minBtnH = std::min({ b.openFolderBtn.height(), b.refreshBtn.height(), b.collapseBtn.height() });
        const float maxBtnW = std::max({ b.openFolderBtn.width(), b.refreshBtn.width(), b.collapseBtn.width() });
        const float minBtnW = std::min({ b.openFolderBtn.width(), b.refreshBtn.width(), b.collapseBtn.width() });
        check(std::fabs(cy(b.badgeRect) - titleCy) <= 1.0f &&
              std::fabs(cy(b.openFolderBtn) - titleCy) <= 0.6f &&
              std::fabs(cy(b.refreshBtn) - titleCy) <= 0.6f &&
              std::fabs(cy(b.collapseBtn) - titleCy) <= 0.6f &&
              (maxBtnH - minBtnH) < 0.5f && (maxBtnW - minBtnW) < 0.5f &&
              std::fabs(b.collapseBtn.width() - b.collapseBtn.height()) < 0.5f &&
              b.openFolderBtn.left > b.badgeRect.right + 10.0f &&
              b.refreshBtn.left > b.openFolderBtn.right + 4.0f &&
              b.collapseBtn.left > b.refreshBtn.right + 4.0f &&
              b.collapseBtn.right <= snapOpen.cardRectScreen.width() - 28.0f,
            "Header title, count badge, and 3 circular controls align on one clean row clear of right corner curve");

        // Wheel scroll works
        check(dc.onWheel(-2.0f, 1210.0), "Mouse wheel scrolls overflowed desktop grid");
        for (double t = 1226.0; t <= 1460.0; t += 16.0) dc.tick(t);
        check(dc.buildSnapshot().scrollOffsetPx > 10.0f, "Scroll offset advances smoothly");

        // User dismisses manually while staying on empty desktop -> collapses & shows bottom pill
        dc.dismissManually(1500.0);
        for (double t = 1516.0; t <= 2400.0; t += 16.0) dc.tick(t);
        auto snapDismissed = dc.buildSnapshot();
        check(snapDismissed.state == DrawerAnimState::Hidden && snapDismissed.pillVisible &&
              snapDismissed.pillOpacity > 0.9f,
            "Manual dismiss hides sheet and reveals bottom Apple pill");

        // Clicking reveal reopens drawer and hides pill
        dc.revealFromBottom(2420.0);
        for (double t = 2436.0; t <= 3650.0; t += 16.0) dc.tick(t);
        check(dc.buildSnapshot().state == DrawerAnimState::Open && !dc.buildSnapshot().pillVisible,
            "Reveal from bottom restores open sheet and hides pill");

        // App window arrives -> closes sheet & forgets prior manual dismissal
        dc.dismissManually(3700.0);
        dc.onStageEmptyChanged(false, 3720.0);
        for (double t = 3736.0; t <= 4650.0; t += 16.0) dc.tick(t);
        auto snapApp = dc.buildSnapshot();
        check(snapApp.state == DrawerAnimState::Hidden && !snapApp.pillVisible && !snapApp.dismissedManually,
            "Foreground app hides both drawer and pill and resets session dismissal");

        // Returning to empty desktop auto-pops drawer again
        dc.onStageEmptyChanged(true, 4700.0);
        check(dc.buildSnapshot().state == DrawerAnimState::Opening,
            "Returning to empty stage auto-pops drawer again");

        // Reduced motion mode suppresses fluid dome/stretch deformation cleanly
        DrawerConfig rmCfg = cfg;
        rmCfg.reducedMotion = true;
        DesktopDrawerController rmDc;
        rmDc.setConfig(rmCfg, RectF{ 0, 0, 1920, 1080 }, RectF{ 0, 0, 1920, 1032 }, 1.5f);
        rmDc.onStageEmptyChanged(true, 0.0);
        rmDc.tick(60.0);
        const auto rmMid = rmDc.buildSnapshot();
        check(rmMid.opacity > 0.1f && rmMid.opacity < 0.99f &&
              std::fabs(rmMid.archPx) < 1e-4f && std::fabs(rmMid.scaleX - 1.0f) < 1e-4f &&
              std::fabs(rmMid.scaleY - 1.0f) < 1e-4f && std::fabs(rmMid.fluidEnergy) < 1e-4f,
            "Reduced motion fades drawer cleanly without viscous deformation");
    }
}

void testRightDockControllerAndSettings() {
    std::printf("[Test 9] RightDockController Liquid Glass lateral folder, WeChat zoom & non-covering layout\n");
    using namespace stagedeck;
    using namespace stagedeck::core;

    // 1. Settings round-trip for rightQuickDockEnabled & rightQuickFolderName
    {
        auto s = config::AppSettings::defaults();
        check(s.rightQuickDockEnabled == true && s.rightQuickFolderName == L"隔空传送",
            "rightQuickDock defaults to enabled for 隔空传送");
        s.rightQuickDockEnabled = false;
        s.rightQuickFolderName = L"AirDrop素材";
        std::string json;
        config::AppSettings rt{};
        check(config::serializeSettingsJson(s, json) && config::deserializeSettingsJson(json, rt),
            "RightDock settings round-trip cleanly");
        check(!rt.rightQuickDockEnabled && rt.rightQuickFolderName == L"AirDrop素材",
            "RightDock settings values persist across JSON round-trip");
    }

    // 2. RightDock pill bar, horizontal Liquid Glass folder drawer & WeChat zoom scale
    {
        RightDockController dock;
        RightDockConfig cfg{};
        dock.setConfig(cfg, RectF{ 0, 0, 2560, 1440 }, RectF{ 0, 0, 2560, 1392 }, 1.5f);

        std::vector<DesktopDrawerItem> items;
        for (int i = 0; i < 18; ++i) {
            DesktopDrawerItem it{};
            it.id = L"img_" + std::to_wstring(i);
            it.displayName = L"IMG_" + std::to_wstring(i);
            it.parsingPath = L"C:\\Desktop\\隔空传送\\IMG_" + std::to_wstring(i) + L".png";
            items.push_back(std::move(it));
        }
        dock.setFolderItems(std::move(items));
        dock.setWeChatRunning(true);

        const auto initSnap = dock.buildSnapshot();
        check(initSnap.pillBarRectScreen.right <= 2560.0f && initSnap.pillBarRectScreen.left >= 2400.0f,
            "Right dock pill stays compact on extreme right margin");
        check(!initSnap.folderVisible && initSnap.wechatState == RightWeChatAnimState::Collapsed,
            "Right folder and WeChat start collapsed beside pill bar");

        // Click folder pill -> glides in horizontally from right with lateral meniscus arch & stretch
        const float fCx = 0.5f * (initSnap.folderBtnLocal.left + initSnap.folderBtnLocal.right);
        const float fCy = 0.5f * (initSnap.folderBtnLocal.top + initSnap.folderBtnLocal.bottom);
        check(dock.onPillClickLocal(fCx, fCy, 0.0) == RightPillHit::Folder,
            "Clicking folder pill toggles AirDrop folder drawer");

        float peakArch = 0.0f;
        float peakScaleX = 1.0f;
        float peakProgress = 0.0f;
        for (double t = 16.0; t <= 1200.0; t += 16.0) {
            dock.tick(t);
            const auto s = dock.buildSnapshot();
            peakArch = std::max(peakArch, s.folderArchPx);
            peakScaleX = std::max(peakScaleX, s.folderScaleX);
            peakProgress = std::max(peakProgress, s.folderProgress);
        }
        check(peakArch > 2.0f && peakScaleX > 1.01f && peakProgress > 1.01f,
            "Right folder drawer displays horizontal liquid meniscus dome & viscous stretch");

        const auto openSnap = dock.buildSnapshot();
        check(openSnap.folderState == RightFolderAnimState::Open &&
              std::fabs(openSnap.folderTranslateX) < 0.25f &&
              std::fabs(openSnap.folderArchPx) < 0.05f &&
              openSnap.folderRectScreen.left >= 1800.0f &&
              openSnap.folderRectScreen.right <= openSnap.pillBarRectScreen.left - 8.0f,
            "Open right folder drawer settles cleanly on right column leaving center Agent uncovered");

        // Aligned folder sheet header buttons clear of right corner curve
        const auto& fb = openSnap.folderButtons;
        auto cyF = [](const RectF& r) { return 0.5f * (r.top + r.bottom); };
        check(std::fabs(cyF(fb.titleRect) - cyF(fb.collapseBtn)) <= 1.0f &&
              std::fabs(cyF(fb.refreshBtn) - cyF(fb.openFolderBtn)) <= 0.5f &&
              fb.collapseBtn.right <= openSnap.folderRectScreen.width() - 20.0f,
            "Right folder header title & circular buttons align symmetrically inside corners");

        // Wheel scroll + single-click CopyItem + toast
        check(dock.onFolderWheel(-2.0f, 1210.0), "Mouse wheel scrolls AirDrop grid");
        for (double t = 1226.0; t <= 1450.0; t += 16.0) dock.tick(t);
        check(dock.buildSnapshot().scrollOffsetPx > 8.0f, "AirDrop scroll advances smoothly");

        dock.triggerCopyToast(L"✓ 已复制", 1460.0);
        dock.tick(1620.0);
        check(dock.buildSnapshot().toastAlpha > 0.5f, "Copy feedback toast fades cleanly in");

        // Click WeChat pill -> auto-closes folder and smoothly zoom-scales WeChat from pill to right dock column
        const float wCx = 0.5f * (initSnap.wechatBtnLocal.left + initSnap.wechatBtnLocal.right);
        const float wCy = 0.5f * (initSnap.wechatBtnLocal.top + initSnap.wechatBtnLocal.bottom);
        check(dock.onPillClickLocal(wCx, wCy, 1700.0) == RightPillHit::WeChat,
            "Clicking WeChat pill starts zoom-scale expand on right edge");
        dock.tick(1800.0);
        const auto midZoom = dock.buildSnapshot();
        check(midZoom.wechatState == RightWeChatAnimState::Expanding &&
              midZoom.wechatZoomLayerVisible &&
              midZoom.wechatCurrentRectScreen.width() > midZoom.wechatStartRectScreen.width() &&
              midZoom.wechatCurrentRectScreen.left >= 1500.0f,
            "WeChat zoom animation scales smoothly from pill anchor toward right dock column");

        dock.markWeChatLiveWindowReady(true);
        for (double t = 1816.0; t <= 2800.0; t += 16.0) dock.tick(t);
        const auto fullWc = dock.buildSnapshot();
        check(fullWc.wechatState == RightWeChatAnimState::Expanded &&
              fullWc.wechatWindowShouldShow &&
              !fullWc.wechatZoomLayerVisible &&
              fullWc.folderState == RightFolderAnimState::Hidden &&
              fullWc.wechatDockRectScreen.left >= 1500.0f &&
              fullWc.wechatDockRectScreen.right <= fullWc.pillBarRectScreen.left - 8.0f,
            "Expanded WeChat docks strictly on right edge beside center Agent with folder auto-collapsed");

        // Click WeChat pill again -> zooms smoothly back into dock pill
        dock.onPillClickLocal(wCx, wCy, 2900.0);
        for (double t = 2916.0; t <= 3700.0; t += 16.0) dock.tick(t);
        check(dock.buildSnapshot().wechatState == RightWeChatAnimState::Collapsed,
            "Second WeChat click scales cleanly back to Collapsed");
    }
}

void testOptimizationRegressions() {
    std::printf("[Test 10] Optimization & correctness regressions (lunar, multi-mon, docks, topbar, json, motion, rescue)\n");
    using namespace stagedeck::core;
    using namespace stagedeck::config;
    using namespace stagedeck::motion;
    using namespace stagedeck::win;
    using stagedeck::RectF;

    // 1. Leap-year post-leap lunar date accuracy (2025 has leap 6th month; 2025-10-06 is Mid-Autumn Festival)
    {
        const auto midAutumn2025 = computeLunarDayInfo(2025, 10, 6);
        check(midAutumn2025.lunarYear == 2025 &&
              midAutumn2025.lunarMonth == 8 &&
              midAutumn2025.lunarDay == 15 &&
              !midAutumn2025.isLeapMonth &&
              midAutumn2025.holiday == L"中秋",
            "2025-10-06 (post-leap-month year) resolves cleanly to non-leap lunar 8/15 Mid-Autumn");

        const auto leap6Mid = computeLunarDayInfo(2025, 8, 10);
        check(leap6Mid.lunarYear == 2025 && leap6Mid.lunarMonth == 6 && leap6Mid.isLeapMonth,
            "2025-08-10 resolves inside leap 6th lunar month");
    }

    // 2. Right-side multi-monitor kOutside=30000 guard in StripController & DragController
    {
        StripControllerConfig scfg{};
        scfg.mode = StripDisplayMode::AutoHide;
        scfg.layout.rightSide = true;
        StripController strip(scfg);
        strip.setDisplayMetrics(2160, 1.5f, 3840);
        strip.setGroups({ 1, 2, 3 }, 0.0);
        strip.onPointerMove(30000.0f, 500.0f, 10.0);
        for (double t = 20.0; t <= 500.0; t += 20.0) strip.tick(t);
        check(strip.state() == StripAnimState::Hidden && strip.hoveredGroupId() == 0,
            "Right-side StripController ignores off-monitor pointer x=30000");

        DragControllerConfig dcfg{};
        dcfg.layout.rightSide = true;
        dcfg.screenWidthPx = 3840;
        dcfg.dpiScale = 1.5f;
        DragController drag(dcfg);
        check(!drag.inStripZoneEnter(30000.0f) && !drag.inStripZoneStay(30000.0f) && drag.inStripZoneEnter(3830.0f),
            "Right-side DragController rejects x=30000 and accepts x=3830 inside strip zone");
    }

    // 3. RightDockController centered tile hit-test, toast delay scheduling & zero idle-pause jump
    {
        RightDockController dock;
        RightDockConfig cfg{};
        dock.setConfig(cfg, RectF{ 0.0f, 0.0f, 3840.0f, 2160.0f }, RectF{ 0.0f, 0.0f, 3840.0f, 2088.0f }, 1.5f);
        std::vector<DesktopDrawerItem> items;
        for (int i = 0; i < 6; ++i) {
            DesktopDrawerItem it{};
            it.id = L"item_" + std::to_wstring(i);
            it.displayName = L"File " + std::to_wstring(i);
            it.parsingPath = L"C:\\Temp\\f" + std::to_wstring(i) + L".txt";
            items.push_back(std::move(it));
        }
        dock.setFolderItems(std::move(items));

        // Open after long idle pause -> frame-0 must NOT jump 50ms ahead
        dock.toggleFolder(20000.0);
        dock.tick(20000.0);
        check(dock.buildSnapshot().folderProgress < 0.05f,
            "RightDockController open after idle pause has zero initial time jump");

        for (double t = 20016.0; t <= 21200.0; t += 16.0) dock.tick(t);
        const auto openSnap = dock.buildSnapshot();
        check(openSnap.folderState == RightFolderAnimState::Open && !openSnap.tiles.empty(),
            "RightDockController settles open with folder tiles");

        // Centered tile 0 hit-test matches visual tile rect
        const RectF& t0 = openSnap.tiles[0].tileRectLocal;
        const float cx0 = 0.5f * (t0.left + t0.right);
        const float cy0 = 0.5f * (t0.top + t0.bottom);
        dock.onFolderHoverLocal(cx0, cy0, 21250.0);
        const auto clickRes = dock.onFolderClickLocal(cx0, cy0, false, 21260.0);
        check(dock.hoveredTileIndex() == 0 &&
              clickRes.handled &&
              clickRes.action == RightFolderAction::CopyItem &&
              clickRes.itemIndex == 0,
            "RightDockController centered grid hit-test aligns with tile visual rect");

        // Copy toast uses nextTimerDelayMs during static hold instead of busy 120Hz polling
        dock.triggerCopyToast(L"Copied", 22000.0);
        for (double t = 22016.0; t <= 22300.0; t += 16.0) dock.tick(t);
        const double holdDelay = dock.nextTimerDelayMs(22400.0);
        check(!dock.isAnimating() && holdDelay > 100.0 && dock.buildSnapshot().toastAlpha > 0.95f,
            "RightDockController copy toast sleeps during static hold and reports wake delay");

        const double wakeT = 22400.0 + holdDelay + 10.0;
        dock.tick(wakeT);
        for (double t = wakeT + 16.0; t <= wakeT + 500.0; t += 16.0) dock.tick(t);
        check(dock.buildSnapshot().toastAlpha <= 0.01f && dock.nextTimerDelayMs(wakeT + 600.0) < 0.0,
            "RightDockController copy toast fades cleanly to zero after hold wake");
    }

    // 4. DesktopDrawerController zero initial time jump after long idle pause
    {
        DesktopDrawerController drawer;
        DrawerConfig dcfg{};
        drawer.setConfig(dcfg, RectF{ 0.0f, 0.0f, 3840.0f, 2160.0f }, RectF{ 0.0f, 0.0f, 3840.0f, 2088.0f }, 1.5f);
        drawer.onStageEmptyChanged(true, 100.0);
        for (double t = 116.0; t <= 1200.0; t += 16.0) drawer.tick(t);
        drawer.dismissManually(1300.0);
        for (double t = 1316.0; t <= 2000.0; t += 16.0) drawer.tick(t);
        drawer.revealFromBottom(30000.0);
        drawer.tick(30000.0);
        check(drawer.buildSnapshot().progress < 0.05f,
            "DesktopDrawerController reveal after idle pause has zero initial time jump");
    }

    // 5. TopBarController dangerous tray quit, AutoHide negative-Y guard, and stable tray menu identity
    {
        check(TopBarController::isDangerousAction(TopBarActionId::TrayQuitAppProcess),
            "TopBarController marks TrayQuitAppProcess as dangerous (2-step confirm)");

        TopBarController tb;
        TopBarConfig tcfg{};
        tcfg.displayMode = TopBarDisplayMode::AutoHide;
        tb.setConfig(tcfg, 3840.0f, 2160.0f, 1.5f);
        tb.onCursorMove(500.0f, -10.0f);
        check(!tb.isBarVisible(), "TopBar AutoHide rejects negative Y from monitor above");
        tb.onCursorMove(500.0f, 2.0f);
        check(tb.isBarVisible(), "TopBar AutoHide reveals when pointer enters top edge (y in [0, 3])");

        tcfg.displayMode = TopBarDisplayMode::AlwaysVisible;
        tb.setConfig(tcfg, 3840.0f, 2160.0f, 1.5f);
        TopBarMetrics m{};
        m.trayApps = {
            TopBarTrayApp{ L"app_a", L"AppA", L"AppA", L"C:\\a.exe", 1001, false },
            TopBarTrayApp{ L"app_b", L"AppB", L"AppB", L"C:\\b.exe", 1002, false },
        };
        tb.setMetrics(m);
        tb.openTrayAppContextMenu(1, 3000.0f);
        check(tb.openPopup() == TopBarPopupKind::TrayAppMenu && tb.popupLayout().selectedTrayIndex == 1,
            "TopBar TrayAppMenu opens on index 1 (AppB)");

        m.trayApps.insert(m.trayApps.begin(), TopBarTrayApp{ L"app_x", L"AppX", L"AppX", L"C:\\x.exe", 1000, false });
        tb.setMetrics(m);
        check(tb.openPopup() == TopBarPopupKind::TrayAppMenu &&
              tb.popupLayout().selectedTrayIndex == 2 &&
              tb.popupLayout().title == L"AppB",
            "TopBar TrayAppMenu preserves AppB identity when tray list shifts");
    }

    // 6. AppSettings UTF-16 surrogate pair JSON round-trip & NaN/Inf clamping
    {
        AppSettings s = AppSettings::defaults();
        s.excludedProcesses = { L"\xD83D\xDE80 Rocket" };
        s.hoverScale = std::numeric_limits<float>::quiet_NaN();
        s.animationSpeed = std::numeric_limits<float>::infinity();
        s.clampAll();
        check(std::isfinite(s.hoverScale) && s.hoverScale >= 1.0f &&
              std::isfinite(s.animationSpeed) && s.animationSpeed >= 0.5f,
            "AppSettings::clampAll sanitizes NaN and Inf floats back to finite bounds");

        std::string json;
        std::string err;
        check(serializeSettingsJson(s, json), "serializeSettingsJson encodes UTF-16 surrogate pair");
        AppSettings loaded{};
        check(deserializeSettingsJson(json, loaded, &err) &&
              loaded.excludedProcesses.size() == 1 &&
              loaded.excludedProcesses[0] == L"\xD83D\xDE80 Rocket",
            "AppSettings round-trips UTF-16 surrogate pair (emoji) losslessly");
    }

    // 7. MotionSpec::sampleWithDerivative analytic derivative matches finite difference
    {
        const MotionSpec specs[] = { kDefaultMotion.slideIn, kDefaultMotion.launch, kDefaultMotion.slideOut };
        const float ts[] = { 0.15f, 0.45f, 0.75f };
        bool allAccurate = true;
        for (const auto& sp : specs) {
            for (float t : ts) {
                const auto sample = sp.sampleWithDerivative(t);
                const float val = sp.sample(t);
                constexpr float h = 1e-3f;
                const float fd = (sp.sample(t + h) - sp.sample(t - h)) / (2.0f * h);
                if (std::fabs(sample.value - val) > 1e-5f || std::fabs(sample.derivative - fd) > 5e-3f) {
                    allAccurate = false;
                }
            }
        }
        check(allAccurate, "MotionSpec::sampleWithDerivative matches sample() and central finite difference");
    }

    // 8. RescueService hotkey parsing strict F1..F24 validation & VK_PAUSE formatting
    {
        HotkeySpec spec{};
        check(!parseHotkeySpec(L"Ctrl+Alt+F1x", spec) &&
              !parseHotkeySpec(L"Ctrl+Alt+F0", spec) &&
              !parseHotkeySpec(L"Ctrl+Alt+F25", spec),
            "parseHotkeySpec rejects malformed/out-of-range function keys");
        check(parseHotkeySpec(L"Ctrl+Alt+Pause", spec) &&
              spec.vk == VK_PAUSE &&
              formatHotkeySpec(spec) == L"Ctrl+Alt+Pause",
            "parseHotkeySpec and formatHotkeySpec round-trip Ctrl+Alt+Pause");
    }

    // 9. AppSettings strips UTF-8 BOM cleanly (Notepad / PowerShell saved settings.json)
    {
        AppSettings s = AppSettings::defaults();
        s.maxVisibleCards = 5;
        std::string json;
        check(serializeSettingsJson(s, json), "serializeSettingsJson succeeds before BOM test");
        const std::string withBom = std::string("\xEF\xBB\xBF") + json;
        AppSettings loaded{};
        std::string err;
        check(deserializeSettingsJson(withBom, loaded, &err) && loaded.maxVisibleCards == 5,
            "deserializeSettingsJson strips UTF-8 BOM cleanly");
    }

    // 10. DragController vertical Y-bounds check prevents multi-monitor stacked false strip-zone entry
    {
        DragController dc;
        DragControllerConfig dcfg{};
        dcfg.screenWidthPx = 1920;
        dcfg.screenHeightPx = 1080;
        dcfg.dpiScale = 1.0f;
        dcfg.layout.stripZoneWidthDip = 320.0f;
        dc.setConfig(dcfg);
        DragStartSpec spec{};
        spec.hwnd = 100;
        spec.sourceGroupId = 1;
        spec.startWindowRect = RectF{ 500.0f, 200.0f, 1300.0f, 800.0f };
        spec.grabCursorX = 900.0f;
        spec.grabCursorY = 500.0f;
        spec.stdCardRect = RectF{ 24.0f, 120.0f, 240.0f, 260.0f };
        dc.beginDrag(spec, 80.0);
        dc.updateDragMove(120.0f, -150.0f, std::nullopt, 100.0);
        check(dc.phase() == DragPhase::DraggingOutside,
            "DragController rejects negative Y (monitor stacked above) from entering strip zone");
        dc.updateDragMove(120.0f, 1250.0f, std::nullopt, 120.0);
        check(dc.phase() == DragPhase::DraggingOutside,
            "DragController rejects Y >= screenHeightPx (monitor stacked below) from entering strip zone");
        dc.updateDragMove(120.0f, 190.0f, stagedeck::GroupId{ 2 }, 140.0);
        check(dc.phase() == DragPhase::DraggingInZone && dc.inStripZone(),
            "DragController enters DraggingInZone when pointer is within vertical monitor bounds");
        dc.cancelDrag(160.0);
    }

    // 11. StripController DesktopOnly onDragEnd, setTargetScroll, and reducedMotion toggle during Tilted
    {
        StripController sc;
        StripControllerConfig scfg{};
        scfg.mode = StripDisplayMode::DesktopOnly;
        sc.setConfig(scfg, 0.0);
        sc.setDisplayMetrics(1080, 1.0f, 1920);
        sc.setGroups({ 1, 2, 3, 4, 5, 6, 7, 8 }, 10.0);
        sc.setDesktopVisibleContext(true, 20.0);
        for (int i = 0; i < 40; ++i) sc.tick(30.0 + i * 16.0);
        check(sc.isVisible(), "StripController DesktopOnly visible on empty desktop");
        sc.onDragEnterStripZone(120.0f, 300.0f, 700.0);
        sc.onDragEnd(900.0f, 300.0f, 800.0);
        check(sc.isVisible() && sc.state() != StripAnimState::Hidden && sc.state() != StripAnimState::SlidingOut,
            "StripController DesktopOnly keeps strip visible on onDragEnd while desktop context is active");

        sc.setTargetScroll(3, 850.0, false);
        check(sc.targetScroll() == 3, "StripController::setTargetScroll updates target scroll immediately");

        scfg.mode = StripDisplayMode::AutoHide;
        scfg.motion.leaveHoldDelayMs = 500.0f;
        scfg.reducedMotion = false;
        sc.setConfig(scfg, 900.0);
        sc.onPointerMove(1.0f, 300.0f, 910.0);
        for (int i = 0; i < 40; ++i) sc.tick(920.0 + i * 16.0);
        sc.onPointerMove(900.0f, 300.0f, 1600.0);
        for (int i = 0; i < 10; ++i) sc.tick(1610.0 + i * 16.0);
        scfg.reducedMotion = true;
        sc.setConfig(scfg, 1800.0);
        check(sc.state() == StripAnimState::Hidden,
            "StripController collapses cleanly to Hidden when reducedMotion is enabled during Tilting/ShownTilted");
    }

    // 12. PendingHandoff custom timeoutSec supports slow animationSpeed without premature 1s expiry
    {
        stagedeck::app::PendingHandoff ph;
        stagedeck::win::WindowJournalEntry e{};
        e.hwnd = 0x1234;
        e.pid = 42;
        e.threadId = 43;
        e.processCreateTime = 1000;
        e.className = L"TestWnd";
        const int64_t freq = 1000;
        check(ph.begin(e, 7, 10000, freq, 50, 2.5), "PendingHandoff accepts 2.5s timeoutSec");
        check(!ph.expired(11500), "PendingHandoff stays active at 1.5s when timeoutSec=2.5s");
        check(ph.expired(12500), "PendingHandoff expires cleanly at 2.5s");
    }

    // 13. FlightController prunes superseded Incoming transactions so isAnimating does not pin true
    {
        FlightController fc;
        FlightWindowSpec p1{};
        p1.hwnd = 10;
        p1.groupId = 1;
        p1.startRect = RectF{ 20.0f, 100.0f, 220.0f, 240.0f };
        p1.destRect = RectF{ 400.0f, 100.0f, 1200.0f, 800.0f };
        fc.startTransition(1, 100.0, { p1 }, {});
        FlightWindowSpec p2 = p1;
        p2.hwnd = 20;
        p2.groupId = 2;
        fc.startTransition(2, 160.0, { p2 }, {});
        uint64_t flush = 1;
        for (double t = 176.0; t <= 900.0; t += 16.0) {
            const auto ev = fc.tick(t, ++flush);
            for (const auto& landed : ev.incomingReadyToRestore) {
                fc.markIncomingRestored(landed.hwnd, landed.transactionId, flush);
            }
        }
        check(!fc.isAnimating(), "FlightController prunes superseded Incoming transaction and clears isAnimating()");
    }

    // 14. RightDockController restores WeChat Expanded state after fullscreen exit & read-only hitTestFolderTileLocal
    {
        RightDockController dock;
        RightDockConfig cfg{};
        cfg.enabled = true;
        dock.setConfig(cfg, RectF{ 0, 0, 1920, 1080 }, RectF{ 0, 0, 1920, 1032 }, 1.5f);
        dock.markWeChatLiveWindowReady(true);
        dock.setWeChatOpen(true, 100.0);
        for (double t = 116.0; t <= 900.0; t += 16.0) dock.tick(t);
        check(dock.buildSnapshot().wechatState == RightWeChatAnimState::Expanded,
            "RightDockController WeChat reaches Expanded before fullscreen");
        dock.setFullscreenHidden(true, 1000.0);
        check(dock.buildSnapshot().wechatState == RightWeChatAnimState::Collapsed,
            "RightDockController collapses WeChat during fullscreen");
        dock.setFullscreenHidden(false, 1500.0);
        check(dock.buildSnapshot().wechatState == RightWeChatAnimState::Expanded,
            "RightDockController restores WeChat Expanded state after fullscreen exit");

        std::vector<DesktopDrawerItem> items(2);
        items[0].id = L"a"; items[0].displayName = L"a.png";
        items[1].id = L"b"; items[1].displayName = L"b.png";
        dock.setFolderItems(items);
        dock.setFolderOpen(true, 1600.0);
        for (double t = 1616.0; t <= 2800.0; t += 16.0) dock.tick(t);
        const auto sOpen = dock.buildSnapshot();
        const RectF& r0 = sOpen.tiles[0].tileRectLocal;
        const int hit0 = dock.hitTestFolderTileLocal(0.5f * (r0.left + r0.right), 0.5f * (r0.top + r0.bottom));
        check(hit0 == 0 && dock.buildSnapshot().folderState == RightFolderAnimState::Open,
            "RightDockController::hitTestFolderTileLocal is read-only and hits tile 0 cleanly");
    }

    // 15. TopBarController narrow-screen left/right clamping & small-screen popup height clamping
    {
        TopBarController tb;
        TopBarConfig cfg{};
        tb.setConfig(cfg, 800.0f, 600.0f, 1.5f);
        tb.setForegroundContext(false, L"VeryLongApplicationNameThatMustNotOverlapRightIcons", false);
        check(!tb.leftItems().empty() && !tb.rightItems().empty() &&
              tb.leftItems().back().rect.right <= tb.rightItems().front().rect.left,
            "TopBarController clamps ActiveAppName so left items never collide with right items on narrow screens");

        TopBarMetrics m = tb.metrics();
        for (int i = 0; i < 4; ++i) {
            m.audioOutputDevices.push_back(TopBarAudioDevice{ L"o" + std::to_wstring(i), L"Out " + std::to_wstring(i), i == 0 });
            m.audioInputDevices.push_back(TopBarAudioDevice{ L"i" + std::to_wstring(i), L"In " + std::to_wstring(i), i == 0 });
        }
        tb.setMetrics(m);
        for (const auto& it : tb.rightItems()) {
            if (it.id == TopBarHitId::VolumeMenu) {
                tb.onMouseClick(0.5f * (it.rect.left + it.rect.right), 0.5f * (it.rect.top + it.rect.bottom));
                break;
            }
        }
        check(tb.openPopup() == TopBarPopupKind::VolumeMenu && tb.popupLayout().bounds.bottom <= 600.0f,
            "TopBarController clamps tall VolumeMenu popup cleanly within 600px screen height");
    }

    // 16. WindowTracker relative privilege comparison (allows Admin StageDeck to stage Admin game launchers)
    {
        using stagedeck::win::WindowTracker;
        check(!WindowTracker::isPrivilegeBlocked(false, SECURITY_MANDATORY_MEDIUM_RID, false, SECURITY_MANDATORY_MEDIUM_RID),
            "Standard StageDeck allows standard Medium windows");
        check(WindowTracker::isPrivilegeBlocked(true, SECURITY_MANDATORY_HIGH_RID, false, SECURITY_MANDATORY_MEDIUM_RID),
            "Standard StageDeck safely blocks High/Admin windows (UIPI)");
        check(!WindowTracker::isPrivilegeBlocked(false, SECURITY_MANDATORY_MEDIUM_RID, true, SECURITY_MANDATORY_HIGH_RID),
            "Elevated StageDeck allows standard Medium windows");
        check(!WindowTracker::isPrivilegeBlocked(true, SECURITY_MANDATORY_HIGH_RID, true, SECURITY_MANDATORY_HIGH_RID),
            "Elevated StageDeck allows High/Admin windows (e.g., game launchers & Task Manager)");
        check(WindowTracker::isPrivilegeBlocked(true, SECURITY_MANDATORY_SYSTEM_RID, true, SECURITY_MANDATORY_HIGH_RID),
            "Elevated StageDeck still blocks strictly higher SYSTEM windows");
    }
}

} // namespace

int main() {
    std::printf("=== StageDeck Full Spec Parity Unit Tests ===\n");
    testAppSettingsJsonClampingAndHotkeys();
    testLunarCalendarAccuracy();
    testRightSideStripAndModes();
    testReducedMotionFlightAndGapInsert();
    testTopBarHardwareAndLunarFeatures();
    testTransparentBadgeRenderParams();
    testStripPullToStageMergeModel();
    testAppleSquircleAndDesktopDrawerController();
    testRightDockControllerAndSettings();
    testOptimizationRegressions();
    std::printf("=== SUMMARY: PASS=%d FAIL=%d ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
