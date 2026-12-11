#include "core/TopBarController.h"
#include "core/LunarCalendar.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>

namespace stagedeck::core {
namespace {

bool rectContains(const RectF& r, float x, float y) noexcept {
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

float textEstimatedWidthPx(const std::wstring& s, float dpiScale) noexcept {
    float units = 0.0f;
    for (wchar_t ch : s) {
        if (ch > 0x7F) {
            units += 14.8f;
        } else if ((ch >= L'A' && ch <= L'Z') || ch == L'm' || ch == L'w' || ch == L'_') {
            units += 11.0f;
        } else if (ch == L'i' || ch == L'l' || ch == L'I' || ch == L't' || ch == L'f' || ch == L'r' || ch == L' ' || ch == L'.' || ch == L'-') {
            units += 7.2f;
        } else {
            units += 9.8f;
        }
    }
    return std::max(18.0f, units) * dpiScale;
}

std::wstring formatMemBytesMb(uint64_t bytes) {
    const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
    wchar_t buf[64]{};
    if (mb >= 1024.0) {
        std::swprintf(buf, std::size(buf), L"%.1f GB", mb / 1024.0);
    } else {
        std::swprintf(buf, std::size(buf), L"%.0f MB", std::max(1.0, mb));
    }
    return buf;
}

} // namespace

TopBarController::TopBarController() {
    rebuildBarLayout();
}

void TopBarController::setConfig(const TopBarConfig& cfg, float screenWidthPx, float screenHeightPx, float dpiScale) {
    cfg_ = cfg;
    screenWidthPx_ = std::max(640.0f, screenWidthPx);
    screenHeightPx_ = std::max(480.0f, screenHeightPx);
    dpiScale_ = std::max(0.5f, dpiScale);
    barHeightPx_ = std::round(cfg_.barHeightDip * dpiScale_);
    rebuildBarLayout();
    if (openPopup_ != TopBarPopupKind::None) {
        rebuildPopupLayout();
    }
}

void TopBarController::setDisplayMode(TopBarDisplayMode mode) {
    cfg_.displayMode = mode;
    if (mode == TopBarDisplayMode::AlwaysVisible) {
        autoHideRevealed_ = true;
    } else if (mode == TopBarDisplayMode::AutoHide) {
        autoHideRevealed_ = false;
    } else if (mode == TopBarDisplayMode::HideOnFullscreen && fgIsFullscreen_ && openPopup_ != TopBarPopupKind::None) {
        closePopup();
        return;
    }
    if (openPopup_ == TopBarPopupKind::ControlCenter) {
        rebuildPopupLayout();
    }
}

float TopBarController::computeRelativeLuminance(uint8_t r, uint8_t g, uint8_t b) noexcept {
    const auto toLinear = [](uint8_t c) noexcept -> float {
        const float v = static_cast<float>(c) / 255.0f;
        return (v <= 0.04045f) ? (v / 12.92f) : std::pow((v + 0.055f) / 1.055f, 2.4f);
    };
    return 0.2126f * toLinear(r) + 0.7152f * toLinear(g) + 0.0722f * toLinear(b);
}

float TopBarController::computeLinearLuminanceFromBgraStrip(
    const uint8_t* bgra,
    int width,
    int height,
    int strideBytes) noexcept {
    if (!bgra || width <= 0 || height <= 0 || strideBytes < width * 4) return 0.0f;
    // Compute true per-pixel linear luminance (avoiding Jensen's inequality from averaging sRGB first)
    // and weight the left (0..32%) and right (62..100%) TopBar text/icon regions higher than the empty center.
    const int stepX = std::max(1, width / 96);
    const int stepY = std::max(1, height / 6);
    const int leftZoneEnd = (width * 32) / 100;
    const int rightZoneStart = (width * 62) / 100;
    double weightedSum = 0.0;
    double weightTotal = 0.0;
    for (int y = 0; y < height; y += stepY) {
        const uint8_t* row = bgra + static_cast<size_t>(y) * static_cast<size_t>(strideBytes);
        for (int x = 0; x < width; x += stepX) {
            const size_t off = static_cast<size_t>(x) * 4u;
            const double w = (x <= leftZoneEnd || x >= rightZoneStart) ? 1.5 : 1.0;
            const double lum = static_cast<double>(computeRelativeLuminance(row[off + 2], row[off + 1], row[off + 0]));
            weightedSum += lum * w;
            weightTotal += w;
        }
    }
    return (weightTotal > 0.0) ? static_cast<float>(weightedSum / weightTotal) : 0.0f;
}

void TopBarController::resolveWallpaperFallbackRgb(
    bool hasSolidBgColor,
    uint32_t solidBgColorRef,
    bool wallpaperEmpty,
    uint32_t sysColorDesktopRef,
    bool hasDwmColorization,
    uint32_t dwmColorizationArgb,
    uint8_t& outR,
    uint8_t& outG,
    uint8_t& outB) noexcept {
    auto unpackColorRef = [](uint32_t cr, uint8_t& r, uint8_t& g, uint8_t& b) noexcept {
        r = static_cast<uint8_t>(cr & 0xFFu);
        g = static_cast<uint8_t>((cr >> 8) & 0xFFu);
        b = static_cast<uint8_t>((cr >> 16) & 0xFFu);
    };
    if (hasSolidBgColor) {
        unpackColorRef(solidBgColorRef, outR, outG, outB);
        return;
    }
    if (wallpaperEmpty || sysColorDesktopRef != 0) {
        unpackColorRef(sysColorDesktopRef, outR, outG, outB);
        return;
    }
    if (hasDwmColorization) {
        const uint8_t r = static_cast<uint8_t>((dwmColorizationArgb >> 16) & 0xFFu);
        const uint8_t g = static_cast<uint8_t>((dwmColorizationArgb >> 8) & 0xFFu);
        const uint8_t b = static_cast<uint8_t>(dwmColorizationArgb & 0xFFu);
        if (r + g + b > 0) {
            outR = static_cast<uint8_t>(std::min<int>(255, static_cast<int>(r) + 60));
            outG = static_cast<uint8_t>(std::min<int>(255, static_cast<int>(g) + 60));
            outB = static_cast<uint8_t>(std::min<int>(255, static_cast<int>(b) + 60));
            return;
        }
    }
    outR = 220;
    outG = 225;
    outB = 232;
}

void TopBarController::setWallpaperSampleColor(uint8_t r, uint8_t g, uint8_t b) {
    setWallpaperLuminance(computeRelativeLuminance(r, g, b), false);
}

bool TopBarController::setWallpaperLuminance(float linearLuminance, bool useHysteresis) {
    const bool prev = useDarkForeground_;
    const float lum = std::clamp(linearLuminance, 0.0f, 1.0f);
    const float th = std::clamp(cfg_.darkTextLuminanceThreshold, 0.10f, 0.85f);
    if (!useHysteresis) {
        useDarkForeground_ = (lum >= th);
    } else {
        const float hb = std::clamp(cfg_.darkTextHysteresisHalfBand, 0.0f, 0.15f);
        if (useDarkForeground_) {
            if (lum <= th - hb) useDarkForeground_ = false;
        } else {
            if (lum >= th + hb) useDarkForeground_ = true;
        }
    }
    return useDarkForeground_ != prev;
}

void TopBarController::setForegroundContext(bool isDesktop, std::wstring appName, bool isFullscreen) {
    fgIsDesktop_ = isDesktop;
    fgIsFullscreen_ = !isDesktop && isFullscreen;
    if (cfg_.displayMode == TopBarDisplayMode::HideOnFullscreen && fgIsFullscreen_ && openPopup_ != TopBarPopupKind::None) {
        closePopup();
    }
    if (!isDesktop) {
        activeAppName_ = appName.empty() ? L"应用程序" : std::move(appName);
    } else if (activeAppName_.empty()) {
        activeAppName_ = L"资源管理器";
    }
    rebuildBarLayout();
}

void TopBarController::onStageEmptiedHoldAppName() {
    // Section 8.7: When the last stage window is stowed, the top bar may keep showing the previous app name
    // until focus explicitly changes to desktop or another window.
    fgIsDesktop_ = false;
    fgIsFullscreen_ = false;
    if (activeAppName_.empty()) {
        activeAppName_ = L"StageDeck";
    }
    rebuildBarLayout();
}

void TopBarController::setMetrics(const TopBarMetrics& m) {
    const bool firstClockSync = (openPopup_ != TopBarPopupKind::Calendar);
    const bool prevHasHibernate = metrics_.hasHibernate;
    const bool prevStaging = metrics_.stagingEnabled;
    const int prevYear = metrics_.year;
    const int prevMonth = metrics_.month;
    const int prevDay = metrics_.day;

    metrics_ = m;
    metrics_.cpuPercent = std::clamp(metrics_.cpuPercent, 0, 100);
    metrics_.memPercent = std::clamp(metrics_.memPercent, 0, 100);
    metrics_.ssdPercent = std::clamp(metrics_.ssdPercent, 0, 100);
    metrics_.volumePercent = std::clamp(metrics_.volumePercent, 0, 100);
    metrics_.batteryPercent = std::clamp(metrics_.batteryPercent, 0, 100);
    metrics_.brightnessPercent = std::clamp(metrics_.brightnessPercent, 0, 100);
    metrics_.wifiSignalPercent = std::clamp(metrics_.wifiSignalPercent, 0, 100);
    if (firstClockSync) {
        calendarViewYear_ = std::clamp(metrics_.year, 1901, 2100);
        calendarViewMonth_ = std::clamp(metrics_.month, 1, 12);
    }

    // Re-resolve TrayAppMenu selection by stable identity so a refreshed tray list never kills the wrong process.
    if (openPopup_ == TopBarPopupKind::TrayAppMenu && selectedTrayIndex_ >= 0) {
        int resolved = -1;
        for (size_t i = 0; i < metrics_.trayApps.size(); ++i) {
            const auto& t = metrics_.trayApps[i];
            if (!selectedTrayAppId_.empty() && t.id == selectedTrayAppId_ &&
                (selectedTrayPid_ == 0 || t.pid == selectedTrayPid_)) {
                resolved = static_cast<int>(i);
                break;
            }
        }
        if (resolved < 0) {
            closePopup();
            return;
        }
        if (resolved != selectedTrayIndex_) {
            selectedTrayIndex_ = resolved;
            pendingConfirmAction_ = TopBarActionId::None;
        }
    }

    rebuildBarLayout();
    if (openPopup_ != TopBarPopupKind::None) {
        bool needPopupRebuild = true;
        switch (openPopup_) {
        case TopBarPopupKind::SystemMenu:
            needPopupRebuild = (metrics_.hasHibernate != prevHasHibernate);
            break;
        case TopBarPopupKind::DesktopFilesMenu:
        case TopBarPopupKind::DesktopSortMenu:
            needPopupRebuild = false;
            break;
        case TopBarPopupKind::ActiveAppMenu:
            needPopupRebuild = (metrics_.stagingEnabled != prevStaging);
            break;
        case TopBarPopupKind::Calendar:
            needPopupRebuild = (metrics_.year != prevYear || metrics_.month != prevMonth || metrics_.day != prevDay);
            break;
        default:
            needPopupRebuild = true;
            break;
        }
        if (needPopupRebuild) {
            rebuildPopupLayout();
        }
    }
}

std::wstring TopBarController::formatByteRate(double bytesPerSec) {
    const double safeBytes = std::max(0.0, bytesPerSec);
    const double kb = safeBytes / 1024.0;
    wchar_t buf[64]{};
    if (kb >= 1024.0) {
        std::swprintf(buf, std::size(buf), L"%.1f MB/s", kb / 1024.0);
    } else if (kb >= 10.0) {
        std::swprintf(buf, std::size(buf), L"%.0f KB/s", kb);
    } else if (kb >= 0.1) {
        std::swprintf(buf, std::size(buf), L"%.1f KB/s", kb);
    } else {
        std::swprintf(buf, std::size(buf), L"0 KB/s");
    }
    return buf;
}

std::wstring TopBarController::formatClockHm(int hour, int minute) {
    const int h = std::clamp(hour, 0, 23);
    const int m = std::clamp(minute, 0, 59);
    wchar_t buf[32]{};
    std::swprintf(buf, std::size(buf), L"%d:%02d", h, m);
    return buf;
}

int TopBarController::daysInMonth(int year, int month) noexcept {
    const int m = std::clamp(month, 1, 12);
    static constexpr int kDays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m != 2) return kDays[m - 1];
    const bool leap = ((year % 4 == 0) && (year % 100 != 0)) || (year % 400 == 0);
    return leap ? 29 : 28;
}

int TopBarController::firstWeekdayMondayFirst(int year, int month) noexcept {
    int y = year;
    const int m = std::clamp(month, 1, 12);
    static constexpr int t[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (m < 3) y -= 1;
    // Sakamoto: 0 = Sunday .. 6 = Saturday for day 1 (safe for any year sign)
    const int sunFirst = ((y + y / 4 - y / 100 + y / 400 + t[m - 1] + 1) % 7 + 7) % 7;
    // Convert to Monday-first: 0 = Monday .. 6 = Sunday
    return (sunFirst + 6) % 7;
}

bool TopBarController::isDangerousAction(TopBarActionId action) noexcept {
    switch (action) {
    case TopBarActionId::LockWorkstation:
    case TopBarActionId::SleepSystem:
    case TopBarActionId::RestartSystem:
    case TopBarActionId::ShutdownSystem:
    case TopBarActionId::SignOutUser:
    case TopBarActionId::HibernateSystem:
    case TopBarActionId::TrayQuitAppProcess:
        return true;
    default:
        return false;
    }
}

TopBarPopupKind TopBarController::popupKindForBarHit(TopBarHitId id) noexcept {
    switch (id) {
    case TopBarHitId::SystemMenu:       return TopBarPopupKind::SystemMenu;
    case TopBarHitId::ActiveAppName:    return TopBarPopupKind::ActiveAppMenu;
    case TopBarHitId::DesktopMenu1:     return TopBarPopupKind::DesktopFilesMenu;
    case TopBarHitId::DesktopMenu2:     return TopBarPopupKind::DesktopViewMenu;
    case TopBarHitId::DesktopMenu3:     return TopBarPopupKind::DesktopSortMenu;
    case TopBarHitId::DesktopMenu5:     return TopBarPopupKind::DesktopWindowsMenu;
    case TopBarHitId::ImeIndicator:     return TopBarPopupKind::ImeMenu;
    case TopBarHitId::NetSpeed:
    case TopBarHitId::ResourceMonitor:  return TopBarPopupKind::ResourceMonitor;
    case TopBarHitId::BluetoothMenu:    return TopBarPopupKind::BluetoothMenu;
    case TopBarHitId::WifiMenu:         return TopBarPopupKind::WifiMenu;
    case TopBarHitId::DisplayMenu:      return TopBarPopupKind::DisplayMenu;
    case TopBarHitId::PowerMenu:        return TopBarPopupKind::PowerMenu;
    case TopBarHitId::VolumeMenu:       return TopBarPopupKind::VolumeMenu;
    case TopBarHitId::ControlCenter:    return TopBarPopupKind::ControlCenter;
    case TopBarHitId::ClockCalendar:    return TopBarPopupKind::Calendar;
    case TopBarHitId::TrayOverflowToggle: return TopBarPopupKind::TrayOverflowMenu;
    default:                            return TopBarPopupKind::None;
    }
}

void TopBarController::onCursorMove(float xPx, float yPx, bool allowGlideSwitch) {
    if (cfg_.displayMode == TopBarDisplayMode::AutoHide) {
        const float triggerEdge = std::max(2.0f, std::round(2.0f * dpiScale_));
        const bool inHorizontalSpan = (xPx >= 0.0f && xPx < screenWidthPx_);
        if (inHorizontalSpan && yPx >= 0.0f && yPx <= triggerEdge) {
            autoHideRevealed_ = true;
        } else if (openPopup_ == TopBarPopupKind::None &&
            (!inHorizontalSpan || yPx < 0.0f || yPx > barHeightPx_ + 10.0f * dpiScale_)) {
            autoHideRevealed_ = false;
        }
    }
    hoveredBarItem_ = isBarVisible() ? hitTestBar(xPx, yPx) : TopBarHitId::None;
    hoveredTrayIndex_ = isBarVisible() ? hitTestTrayIndex(xPx, yPx) : -2;

    if (allowGlideSwitch && openPopup_ != TopBarPopupKind::None && isBarVisible() &&
        yPx >= 0.0f && yPx < barHeightPx_ && hoveredBarItem_ != TopBarHitId::None) {
        const TopBarPopupKind targetKind = popupKindForBarHit(hoveredBarItem_);
        if (targetKind != TopBarPopupKind::None && targetKind != openPopup_) {
            openOrTogglePopup(targetKind, itemAnchorCenterX(hoveredBarItem_));
        }
    }

    hoveredPopupRow_ = -1;
    hoveredMediaBtn_ = -1;
    hoveredCalendarCell_ = -1;
    if (openPopup_ != TopBarPopupKind::None && rectContains(popupLayout_.bounds, xPx, yPx)) {
        if (openPopup_ == TopBarPopupKind::ControlCenter) {
            if (rectContains(popupLayout_.mediaPrevRect, xPx, yPx)) hoveredMediaBtn_ = 0;
            else if (rectContains(popupLayout_.mediaPlayRect, xPx, yPx)) hoveredMediaBtn_ = 1;
            else if (rectContains(popupLayout_.mediaNextRect, xPx, yPx)) hoveredMediaBtn_ = 2;
        }
        if (hoveredMediaBtn_ < 0) {
            for (size_t i = 0; i < popupLayout_.rows.size(); ++i) {
                const auto& row = popupLayout_.rows[i];
                if (row.interactive && rectContains(row.rect, xPx, yPx)) {
                    hoveredPopupRow_ = static_cast<int>(i);
                    break;
                }
            }
        }
        if (openPopup_ == TopBarPopupKind::Calendar && hoveredPopupRow_ < 0) {
            for (size_t ci = 0; ci < popupLayout_.calendarCells.size(); ++ci) {
                if (popupLayout_.calendarCells[ci].day > 0 &&
                    rectContains(popupLayout_.calendarCells[ci].rect, xPx, yPx)) {
                    hoveredCalendarCell_ = static_cast<int>(ci);
                    break;
                }
            }
        }
    }
}

bool TopBarController::isBarVisible() const noexcept {
    if (openPopup_ != TopBarPopupKind::None) return true;
    switch (cfg_.displayMode) {
    case TopBarDisplayMode::AlwaysVisible:
        return true;
    case TopBarDisplayMode::AutoHide:
        return autoHideRevealed_;
    case TopBarDisplayMode::HideOnFullscreen:
        return !fgIsFullscreen_;
    }
    return true;
}

TopBarHitId TopBarController::hitTestBar(float xPx, float yPx) const noexcept {
    if (yPx < 0.0f || yPx >= barHeightPx_ || xPx < 0.0f || xPx >= screenWidthPx_) {
        return TopBarHitId::None;
    }
    for (const auto& item : leftItems_) {
        if (rectContains(item.rect, xPx, yPx)) return item.id;
    }
    for (const auto& item : rightItems_) {
        if (rectContains(item.rect, xPx, yPx)) return item.id;
    }
    for (const auto& t : trayItems_) {
        if (rectContains(t.rect, xPx, yPx)) {
            if (t.isOverflowToggle) return TopBarHitId::TrayOverflowToggle;
            break;
        }
    }
    return TopBarHitId::None;
}

int TopBarController::hitTestTrayIndex(float xPx, float yPx) const noexcept {
    if (yPx < 0.0f || yPx >= barHeightPx_ || xPx < 0.0f || xPx >= screenWidthPx_) {
        return -2;
    }
    for (const auto& t : trayItems_) {
        if (rectContains(t.rect, xPx, yPx)) {
            return t.isOverflowToggle ? -1 : t.trayIndex;
        }
    }
    return -2;
}

void TopBarController::setTrayExpanded(bool expanded) {
    if (trayExpanded_ == expanded) return;
    trayExpanded_ = expanded;
    rebuildBarLayout();
}

void TopBarController::closePopup() {
    openPopup_ = TopBarPopupKind::None;
    pendingConfirmAction_ = TopBarActionId::None;
    hoveredPopupRow_ = -1;
    hoveredMediaBtn_ = -1;
    hoveredCalendarCell_ = -1;
    selectedTrayIndex_ = -1;
    selectedTrayAppId_.clear();
    selectedTrayPid_ = 0;
    popupLayout_ = TopBarPopupLayout{};
    ++popupLayoutRevision_;
    rebuildBarLayout();
}

bool TopBarController::onEscapeKey() {
    if (openPopup_ == TopBarPopupKind::None) return false;
    closePopup();
    return true;
}

float TopBarController::itemAnchorCenterX(TopBarHitId id) const noexcept {
    for (const auto& item : leftItems_) {
        if (item.id == id) return (item.rect.left + item.rect.right) * 0.5f;
    }
    for (const auto& item : rightItems_) {
        if (item.id == id) return (item.rect.left + item.rect.right) * 0.5f;
    }
    for (const auto& t : trayItems_) {
        if (t.isOverflowToggle && id == TopBarHitId::TrayOverflowToggle) {
            return (t.rect.left + t.rect.right) * 0.5f;
        }
    }
    return 60.0f * dpiScale_;
}

float TopBarController::trayAnchorCenterX(int trayIndex) const noexcept {
    for (const auto& t : trayItems_) {
        if (!t.isOverflowToggle && t.trayIndex == trayIndex) {
            return (t.rect.left + t.rect.right) * 0.5f;
        }
    }
    return screenWidthPx_ * 0.72f;
}

void TopBarController::openTrayAppContextMenu(int trayIndex, float anchorCenterX) {
    if (trayIndex < 0 || static_cast<size_t>(trayIndex) >= metrics_.trayApps.size()) return;
    pendingConfirmAction_ = TopBarActionId::None;
    hoveredPopupRow_ = -1;
    selectedTrayIndex_ = trayIndex;
    selectedTrayAppId_ = metrics_.trayApps[static_cast<size_t>(trayIndex)].id;
    selectedTrayPid_ = metrics_.trayApps[static_cast<size_t>(trayIndex)].pid;
    openPopup_ = TopBarPopupKind::TrayAppMenu;
    popupAnchorCenterX_ = anchorCenterX;
    rebuildBarLayout();
    rebuildPopupLayout();
}

void TopBarController::openOrTogglePopup(TopBarPopupKind kind, float anchorCenterX) {
    pendingConfirmAction_ = TopBarActionId::None;
    hoveredPopupRow_ = -1;
    hoveredMediaBtn_ = -1;
    hoveredCalendarCell_ = -1;
    selectedTrayIndex_ = -1;
    selectedTrayAppId_.clear();
    selectedTrayPid_ = 0;
    if (openPopup_ == kind) {
        closePopup();
        return;
    }
    openPopup_ = kind;
    popupAnchorCenterX_ = anchorCenterX;
    if (kind == TopBarPopupKind::Calendar) {
        calendarViewYear_ = std::clamp(metrics_.year, 1901, 2100);
        calendarViewMonth_ = std::clamp(metrics_.month, 1, 12);
    }
    rebuildBarLayout();
    rebuildPopupLayout();
}

TopBarClickResult TopBarController::onMouseClick(float screenXPx, float screenYPx) {
    TopBarClickResult res{};

    // 1. Check if click is inside an open popup first.
    if (openPopup_ != TopBarPopupKind::None && rectContains(popupLayout_.bounds, screenXPx, screenYPx)) {
        res.handled = true;
        if ((openPopup_ == TopBarPopupKind::VolumeMenu || openPopup_ == TopBarPopupKind::ControlCenter) &&
            popupLayout_.volumeSliderRect.width() > 4.0f) {
            RectF grabRect = popupLayout_.volumeSliderRect;
            const float padY = std::round(7.0f * dpiScale_);
            grabRect.top -= padY;
            grabRect.bottom += padY;
            if (rectContains(grabRect, screenXPx, screenYPx)) {
                return onVolumeSliderDrag(screenXPx);
            }
        }
        if (openPopup_ == TopBarPopupKind::ControlCenter &&
            popupLayout_.hasDisplaySlider && popupLayout_.displaySliderRect.width() > 4.0f) {
            RectF grabRect = popupLayout_.displaySliderRect;
            const float padY = std::round(7.0f * dpiScale_);
            grabRect.top -= padY;
            grabRect.bottom += padY;
            if (rectContains(grabRect, screenXPx, screenYPx)) {
                return onDisplaySliderDrag(screenXPx);
            }
        }
        if (openPopup_ == TopBarPopupKind::ControlCenter) {
            if (rectContains(popupLayout_.mediaPrevRect, screenXPx, screenYPx)) {
                res.executedAction = TopBarActionId::MediaPrev;
                return res;
            }
            if (rectContains(popupLayout_.mediaPlayRect, screenXPx, screenYPx)) {
                res.executedAction = TopBarActionId::MediaPlayPause;
                return res;
            }
            if (rectContains(popupLayout_.mediaNextRect, screenXPx, screenYPx)) {
                res.executedAction = TopBarActionId::MediaNext;
                return res;
            }
        }
        for (const auto& row : popupLayout_.rows) {
            if (!row.interactive || !rectContains(row.rect, screenXPx, screenYPx)) continue;

            if (row.action == TopBarActionId::ControlOpenWifi) {
                res.popupChanged = true;
                openPopup_ = TopBarPopupKind::WifiMenu;
                pendingConfirmAction_ = TopBarActionId::None;
                hoveredPopupRow_ = -1;
                rebuildBarLayout();
                rebuildPopupLayout();
                return res;
            }
            if (row.action == TopBarActionId::ControlOpenBluetooth) {
                res.popupChanged = true;
                openPopup_ = TopBarPopupKind::BluetoothMenu;
                pendingConfirmAction_ = TopBarActionId::None;
                hoveredPopupRow_ = -1;
                rebuildBarLayout();
                rebuildPopupLayout();
                return res;
            }

            if (row.action == TopBarActionId::CalendarPrevMonth) {
                if (--calendarViewMonth_ < 1) {
                    if (calendarViewYear_ > 1901) {
                        calendarViewMonth_ = 12;
                        --calendarViewYear_;
                    } else {
                        calendarViewMonth_ = 1;
                    }
                }
                res.executedAction = row.action;
                res.popupChanged = true;
                rebuildPopupLayout();
                return res;
            }
            if (row.action == TopBarActionId::CalendarNextMonth) {
                if (++calendarViewMonth_ > 12) {
                    if (calendarViewYear_ < 2100) {
                        calendarViewMonth_ = 1;
                        ++calendarViewYear_;
                    } else {
                        calendarViewMonth_ = 12;
                    }
                }
                res.executedAction = row.action;
                res.popupChanged = true;
                rebuildPopupLayout();
                return res;
            }
            if (row.action == TopBarActionId::CalendarToday) {
                calendarViewYear_ = std::clamp(metrics_.year, 1901, 2100);
                calendarViewMonth_ = std::clamp(metrics_.month, 1, 12);
                res.executedAction = row.action;
                res.popupChanged = true;
                rebuildPopupLayout();
                return res;
            }

            if (row.dangerous) {
                if (pendingConfirmAction_ != row.action) {
                    pendingConfirmAction_ = row.action;
                    res.awaitingConfirmation = true;
                    res.popupChanged = true;
                    rebuildPopupLayout();
                    return res;
                }
                // Second click on the same dangerous action -> confirmed!
                res.executedAction = row.action;
                res.actionParam = row.actionParam;
                res.popupChanged = true;
                closePopup();
                return res;
            }

            // Non-dangerous popup action: reset any pending confirm and execute.
            pendingConfirmAction_ = TopBarActionId::None;
            res.executedAction = row.action;
            res.actionParam = row.actionParam;
            res.popupChanged = true;

            // Keep volume/control center popups open for interactive adjustments; close launcher popups.
            const bool keepOpen =
                (row.action == TopBarActionId::VolumeToggleMute) ||
                (row.action == TopBarActionId::VolumeDown10) ||
                (row.action == TopBarActionId::VolumeUp10) ||
                (row.action == TopBarActionId::VolumeSetLevel) ||
                (row.action == TopBarActionId::AudioSelectOutputDevice) ||
                (row.action == TopBarActionId::AudioSelectInputDevice) ||
                (row.action == TopBarActionId::BrightnessDown10) ||
                (row.action == TopBarActionId::BrightnessUp10) ||
                (row.action == TopBarActionId::BrightnessSetLevel) ||
                (row.action == TopBarActionId::BluetoothToggle) ||
                (row.action == TopBarActionId::ControlToggleStageDeck) ||
                (row.action == TopBarActionId::ControlToggleStripAlwaysVisible) ||
                (row.action == TopBarActionId::ControlCycleTopBarMode) ||
                (row.action == TopBarActionId::ImeToggleLanguage);
            if (keepOpen) {
                rebuildPopupLayout();
            } else {
                closePopup();
            }
            return res;
        }
        return res;
    }

    // 2. Check if click is on the top bar itself.
    if (isBarVisible()) {
        const int trayHit = hitTestTrayIndex(screenXPx, screenYPx);
        if (trayHit == -1) {
            res.handled = true;
            res.popupChanged = true;
            openOrTogglePopup(TopBarPopupKind::TrayOverflowMenu, itemAnchorCenterX(TopBarHitId::TrayOverflowToggle));
            return res;
        }
        if (trayHit >= 0) {
            res.handled = true;
            closePopup();
            res.executedAction = TopBarActionId::TrayOpenApp;
            res.actionParam = trayHit;
            return res;
        }

        const TopBarHitId hit = hitTestBar(screenXPx, screenYPx);
        if (hit != TopBarHitId::None) {
            res.handled = true;
            const float anchorX = itemAnchorCenterX(hit);
            switch (hit) {
            case TopBarHitId::SystemMenu:
                res.popupChanged = true;
                openOrTogglePopup(TopBarPopupKind::SystemMenu, anchorX);
                return res;
            case TopBarHitId::DesktopMenu0:
                closePopup();
                res.executedAction = TopBarActionId::DesktopOpenExplorer;
                return res;
            case TopBarHitId::DesktopMenu1:
                res.popupChanged = true;
                openOrTogglePopup(TopBarPopupKind::DesktopFilesMenu, anchorX);
                return res;
            case TopBarHitId::DesktopMenu2:
                res.popupChanged = true;
                openOrTogglePopup(TopBarPopupKind::DesktopViewMenu, anchorX);
                return res;
            case TopBarHitId::DesktopMenu3:
                res.popupChanged = true;
                openOrTogglePopup(TopBarPopupKind::DesktopSortMenu, anchorX);
                return res;
            case TopBarHitId::DesktopMenu4:
                closePopup();
                res.executedAction = TopBarActionId::DesktopRefresh;
                return res;
            case TopBarHitId::DesktopMenu5:
                res.popupChanged = true;
                openOrTogglePopup(TopBarPopupKind::DesktopWindowsMenu, anchorX);
                return res;
            case TopBarHitId::MediaPrev:
                closePopup();
                res.executedAction = TopBarActionId::MediaPrev;
                return res;
            case TopBarHitId::MediaPlayPause:
                closePopup();
                res.executedAction = TopBarActionId::MediaPlayPause;
                return res;
            case TopBarHitId::MediaNext:
                closePopup();
                res.executedAction = TopBarActionId::MediaNext;
                return res;
            case TopBarHitId::StageDeckToggle:
                closePopup();
                res.executedAction = TopBarActionId::ToggleStageDeck;
                return res;
            case TopBarHitId::ImeIndicator:
                res.popupChanged = true;
                openOrTogglePopup(TopBarPopupKind::ImeMenu, anchorX);
                return res;
            case TopBarHitId::NetSpeed:
            case TopBarHitId::ResourceMonitor:
                res.popupChanged = true;
                openOrTogglePopup(TopBarPopupKind::ResourceMonitor, anchorX);
                return res;
            case TopBarHitId::DisplayMenu:
                res.popupChanged = true;
                openOrTogglePopup(TopBarPopupKind::DisplayMenu, anchorX);
                return res;
            case TopBarHitId::PowerMenu:
                res.popupChanged = true;
                openOrTogglePopup(TopBarPopupKind::PowerMenu, anchorX);
                return res;
            case TopBarHitId::VolumeMenu:
                res.popupChanged = true;
                openOrTogglePopup(TopBarPopupKind::VolumeMenu, anchorX);
                return res;
            case TopBarHitId::SearchAction:
                closePopup();
                res.executedAction = TopBarActionId::OpenSearch;
                return res;
            case TopBarHitId::ControlCenter:
                res.popupChanged = true;
                openOrTogglePopup(TopBarPopupKind::ControlCenter, anchorX);
                return res;
            case TopBarHitId::ClockCalendar:
                res.popupChanged = true;
                openOrTogglePopup(TopBarPopupKind::Calendar, anchorX);
                return res;
            case TopBarHitId::BluetoothMenu:
                res.popupChanged = true;
                openOrTogglePopup(TopBarPopupKind::BluetoothMenu, anchorX);
                return res;
            case TopBarHitId::WifiMenu:
                res.popupChanged = true;
                openOrTogglePopup(TopBarPopupKind::WifiMenu, anchorX);
                return res;
            case TopBarHitId::ActiveAppName:
                res.popupChanged = true;
                openOrTogglePopup(TopBarPopupKind::ActiveAppMenu, anchorX);
                return res;
            case TopBarHitId::TrayOverflowToggle:
                res.popupChanged = true;
                openOrTogglePopup(TopBarPopupKind::TrayOverflowMenu, anchorX);
                return res;
            case TopBarHitId::None:
                if (openPopup_ != TopBarPopupKind::None) {
                    res.popupChanged = true;
                    closePopup();
                }
                return res;
            }
        }
    }

    // 3. Click outside both popup and bar: close any open popup.
    if (openPopup_ != TopBarPopupKind::None) {
        res.handled = true;
        res.popupChanged = true;
        closePopup();
    }
    return res;
}

TopBarClickResult TopBarController::onRightMouseClick(float screenXPx, float screenYPx) {
    TopBarClickResult res{};
    if (openPopup_ == TopBarPopupKind::TrayOverflowMenu && rectContains(popupLayout_.bounds, screenXPx, screenYPx)) {
        for (const auto& row : popupLayout_.rows) {
            if (row.interactive && rectContains(row.rect, screenXPx, screenYPx) &&
                row.action == TopBarActionId::TrayOpenApp) {
                res.handled = true;
                res.executedAction = TopBarActionId::TrayOpenContextMenu;
                res.actionParam = row.actionParam;
                return res;
            }
        }
    }
    if (isBarVisible()) {
        const int trayHit = hitTestTrayIndex(screenXPx, screenYPx);
        if (trayHit >= 0) {
            res.handled = true;
            res.executedAction = TopBarActionId::TrayOpenContextMenu;
            res.actionParam = trayHit;
            return res;
        }
    }
    return res;
}

TopBarClickResult TopBarController::onVolumeSliderDrag(float screenXPx) {
    TopBarClickResult res{};
    if ((openPopup_ != TopBarPopupKind::VolumeMenu && openPopup_ != TopBarPopupKind::ControlCenter) ||
        popupLayout_.volumeSliderRect.width() <= 4.0f) {
        return res;
    }
    res.handled = true;
    const float frac = std::clamp(
        (screenXPx - popupLayout_.volumeSliderRect.left) / popupLayout_.volumeSliderRect.width(),
        0.0f, 1.0f);
    const int pct = std::clamp(static_cast<int>(std::lround(frac * 100.0f)), 0, 100);
    if (pct == metrics_.volumePercent && !metrics_.volumeMuted) {
        return res;
    }
    res.popupChanged = true;
    metrics_.volumePercent = pct;
    metrics_.volumeMuted = false;
    res.executedAction = TopBarActionId::VolumeSetLevel;
    res.actionParam = pct;
    rebuildBarLayout();
    rebuildPopupLayout();
    return res;
}

TopBarClickResult TopBarController::onDisplaySliderDrag(float screenXPx) {
    TopBarClickResult res{};
    if (openPopup_ != TopBarPopupKind::ControlCenter || !popupLayout_.hasDisplaySlider ||
        popupLayout_.displaySliderRect.width() <= 4.0f) {
        return res;
    }
    res.handled = true;
    const float frac = std::clamp(
        (screenXPx - popupLayout_.displaySliderRect.left) / popupLayout_.displaySliderRect.width(),
        0.0f, 1.0f);
    const int pct = std::clamp(static_cast<int>(std::lround(frac * 100.0f)), 0, 100);
    if (pct == metrics_.brightnessPercent) {
        return res;
    }
    res.popupChanged = true;
    metrics_.brightnessPercent = pct;
    res.executedAction = TopBarActionId::BrightnessSetLevel;
    res.actionParam = pct;
    rebuildPopupLayout();
    return res;
}

TopBarClickResult TopBarController::onWheel(float screenXPx, float screenYPx, int deltaNotches) {
    TopBarClickResult res{};
    if (deltaNotches == 0) return res;
    const int safeDelta = std::clamp(deltaNotches, -20, 20);
    const bool overVolPopup = (openPopup_ == TopBarPopupKind::VolumeMenu) &&
        rectContains(popupLayout_.bounds, screenXPx, screenYPx);
    const bool overVolSliderInCc = (openPopup_ == TopBarPopupKind::ControlCenter) &&
        popupLayout_.volumeSliderRect.width() > 4.0f &&
        screenXPx >= popupLayout_.volumeSliderRect.left && screenXPx < popupLayout_.volumeSliderRect.right &&
        screenYPx >= popupLayout_.volumeSliderRect.top - 18.0f * dpiScale_ &&
        screenYPx < popupLayout_.volumeSliderRect.bottom + 8.0f * dpiScale_;
    const bool overVolBar = isBarVisible() && (hitTestBar(screenXPx, screenYPx) == TopBarHitId::VolumeMenu);
    if (overVolPopup || overVolSliderInCc || overVolBar) {
        res.handled = true;
        const int nextPct = std::clamp(metrics_.volumePercent + safeDelta * 5, 0, 100);
        if (nextPct == metrics_.volumePercent && (!metrics_.volumeMuted || safeDelta < 0)) {
            return res;
        }
        res.popupChanged = (openPopup_ == TopBarPopupKind::VolumeMenu || openPopup_ == TopBarPopupKind::ControlCenter);
        metrics_.volumePercent = nextPct;
        metrics_.volumeMuted = false;
        res.executedAction = TopBarActionId::VolumeSetLevel;
        res.actionParam = nextPct;
        rebuildBarLayout();
        if (res.popupChanged) rebuildPopupLayout();
        return res;
    }
    const bool overDispSliderInCc = (openPopup_ == TopBarPopupKind::ControlCenter) &&
        popupLayout_.hasDisplaySlider && popupLayout_.displaySliderRect.width() > 4.0f &&
        screenXPx >= popupLayout_.displaySliderRect.left && screenXPx < popupLayout_.displaySliderRect.right &&
        screenYPx >= popupLayout_.displaySliderRect.top - 18.0f * dpiScale_ &&
        screenYPx < popupLayout_.displaySliderRect.bottom + 8.0f * dpiScale_;
    const bool overDispBar = metrics_.hasBrightness && isBarVisible() && (hitTestBar(screenXPx, screenYPx) == TopBarHitId::DisplayMenu);
    if (overDispSliderInCc || overDispBar) {
        res.handled = true;
        const int nextPct = std::clamp(metrics_.brightnessPercent + safeDelta * 5, 0, 100);
        if (nextPct == metrics_.brightnessPercent) {
            return res;
        }
        res.popupChanged = (openPopup_ == TopBarPopupKind::ControlCenter);
        metrics_.brightnessPercent = nextPct;
        res.executedAction = TopBarActionId::BrightnessSetLevel;
        res.actionParam = nextPct;
        if (res.popupChanged) rebuildPopupLayout();
        return res;
    }
    if (openPopup_ == TopBarPopupKind::Calendar && rectContains(popupLayout_.bounds, screenXPx, screenYPx)) {
        res.handled = true;
        res.popupChanged = true;
        if (safeDelta > 0) {
            if (--calendarViewMonth_ < 1) {
                if (calendarViewYear_ > 1901) { calendarViewMonth_ = 12; --calendarViewYear_; }
                else { calendarViewMonth_ = 1; }
            }
            res.executedAction = TopBarActionId::CalendarPrevMonth;
        } else {
            if (++calendarViewMonth_ > 12) {
                if (calendarViewYear_ < 2100) { calendarViewMonth_ = 1; ++calendarViewYear_; }
                else { calendarViewMonth_ = 12; }
            }
            res.executedAction = TopBarActionId::CalendarNextMonth;
        }
        rebuildPopupLayout();
        return res;
    }
    return res;
}

void TopBarController::rebuildBarLayout() {
    leftItems_.clear();
    rightItems_.clear();
    trayItems_.clear();
    traySeparatorX_ = -1.0f;

    const float h = barHeightPx_;
    const float ringCenterX = std::round(cfg_.ringCenterDipX * dpiScale_); // ~44 px @ 150% DPI
    const float ringHalfW = std::round(15.0f * dpiScale_);
    leftItems_.push_back(TopBarItemBox{
        TopBarHitId::SystemMenu,
        RectF{ std::max(0.0f, ringCenterX - ringHalfW), 0.0f, ringCenterX + ringHalfW, h },
        L"",
        L"",
        openPopup_ == TopBarPopupKind::SystemMenu,
        false,
    });

    float curLeftX = std::round(cfg_.appNameLeftDipX * dpiScale_); // ~87 px @ 150% DPI
    const float itemPadX = std::round(10.0f * dpiScale_);

    if (fgIsDesktop_) {
        // Section 9.2.3: 前台为桌面时依次显示：资源管理器、文件、查看、排序方式、刷新、窗口
        static constexpr std::pair<TopBarHitId, const wchar_t*> kDesktopMenus[6] = {
            { TopBarHitId::DesktopMenu0, L"资源管理器" },
            { TopBarHitId::DesktopMenu1, L"文件" },
            { TopBarHitId::DesktopMenu2, L"查看" },
            { TopBarHitId::DesktopMenu3, L"排序方式" },
            { TopBarHitId::DesktopMenu4, L"刷新" },
            { TopBarHitId::DesktopMenu5, L"窗口" },
        };
        for (size_t i = 0; i < 6; ++i) {
            const std::wstring label = kDesktopMenus[i].second;
            const float w = textEstimatedWidthPx(label, dpiScale_) + itemPadX * 1.4f;
            const TopBarPopupKind menuPop = popupKindForBarHit(kDesktopMenus[i].first);
            leftItems_.push_back(TopBarItemBox{
                kDesktopMenus[i].first,
                RectF{ curLeftX, 0.0f, curLeftX + w, h },
                label,
                L"",
                (i == 0) || (menuPop != TopBarPopupKind::None && openPopup_ == menuPop),
                false,
            });
            curLeftX += w + std::round(4.0f * dpiScale_);
        }
    } else {
        // Section 9.2.4: 前台为普通应用且取不到菜单时，显示完整应用名（避免误截断为首字母+省略号）
        const float maxAppW = std::max(160.0f * dpiScale_, std::min(360.0f * dpiScale_, screenWidthPx_ * 0.30f));
        const float w = std::clamp(textEstimatedWidthPx(activeAppName_, dpiScale_) + itemPadX * 3.0f,
            std::round(64.0f * dpiScale_), maxAppW);
        leftItems_.push_back(TopBarItemBox{
            TopBarHitId::ActiveAppName,
            RectF{ curLeftX, 0.0f, curLeftX + w, h },
            activeAppName_,
            L"",
            true,
            false,
        });
    }

    // Section 9.3 & 9.4: Right side items follow configured order & visibility; hardware-absent items are skipped.
    struct RightSpec {
        TopBarHitId id;
        float widthDip;
        std::wstring primary;
        std::wstring secondary;
        bool active;
        bool alert;
    };

    const std::wstring clockStr = formatClockHm(metrics_.hour, metrics_.minute);
    const std::wstring upStr = L"↑ " + formatByteRate(metrics_.netUpBytesPerSec);
    const std::wstring downStr = L"↓ " + formatByteRate(metrics_.netDownBytesPerSec);
    const bool highRes =
        static_cast<float>(metrics_.cpuPercent) >= cfg_.highUsageThresholdPercent ||
        static_cast<float>(metrics_.memPercent) >= cfg_.highUsageThresholdPercent ||
        static_cast<float>(metrics_.ssdPercent) >= cfg_.highUsageThresholdPercent;

    wchar_t resPrimary[64]{};
    std::swprintf(resPrimary, std::size(resPrimary), L"CPU %d%%", metrics_.cpuPercent);

    wchar_t pwrText[32]{};
    if (metrics_.hasBattery) {
        std::swprintf(pwrText, std::size(pwrText), L"%d%%", metrics_.batteryPercent);
    }

    wchar_t volText[32]{};
    if (metrics_.volumeMuted || metrics_.volumePercent == 0) {
        std::swprintf(volText, std::size(volText), L"0%%");
    } else {
        std::swprintf(volText, std::size(volText), L"%d%%", metrics_.volumePercent);
    }

    const float clockWidthDip = metrics_.weekdayDateText.empty()
        ? 50.0f
        : std::clamp(textEstimatedWidthPx(metrics_.weekdayDateText + L"  " + clockStr, 1.0f) + 18.0f, 96.0f, 168.0f);

    const auto isHiddenKey = [&](const std::wstring& key) -> bool {
        for (const auto& h : cfg_.hiddenIcons) {
            if (h == key) return true;
        }
        return false;
    };

    static const std::vector<std::wstring> kDefaultOrder = {
        L"media", L"stage", L"ime", L"net", L"resource",
        L"bluetooth", L"wifi", L"display", L"power", L"volume",
        L"search", L"control", L"clock"
    };
    const std::vector<std::wstring>& order = cfg_.iconOrder.empty() ? kDefaultOrder : cfg_.iconOrder;

    std::vector<RightSpec> specs;
    specs.reserve(16);
    for (const auto& key : order) {
        if (isHiddenKey(key)) continue;
        if (key == L"media") {
            specs.push_back({ TopBarHitId::MediaPrev,      20.0f, L"⏮", L"", false, false });
            specs.push_back({ TopBarHitId::MediaPlayPause, 22.0f, metrics_.mediaPlaying ? L"⏸" : L"▶", L"", metrics_.mediaPlaying, false });
            specs.push_back({ TopBarHitId::MediaNext,      20.0f, L"⏭", L"", false, false });
        } else if (key == L"stage") {
            specs.push_back({ TopBarHitId::StageDeckToggle, 28.0f, L"▦", L"", metrics_.stagingEnabled, false });
        } else if (key == L"ime") {
            specs.push_back({ TopBarHitId::ImeIndicator, 25.0f, metrics_.isChineseIme ? L"中" : L"A", L"", openPopup_ == TopBarPopupKind::ImeMenu, false });
        } else if (key == L"net") {
            specs.push_back({ TopBarHitId::NetSpeed, 66.0f, upStr, downStr, false, false });
        } else if (key == L"resource") {
            specs.push_back({ TopBarHitId::ResourceMonitor, highRes ? 48.0f : 31.0f, resPrimary, L"", openPopup_ == TopBarPopupKind::ResourceMonitor, highRes });
        } else if (key == L"bluetooth") {
            if (metrics_.hasBluetooth) {
                specs.push_back({ TopBarHitId::BluetoothMenu, 25.0f, L"ᛒ", L"", openPopup_ == TopBarPopupKind::BluetoothMenu || metrics_.bluetoothEnabled, false });
            }
        } else if (key == L"wifi") {
            if (metrics_.hasWifi) {
                specs.push_back({ TopBarHitId::WifiMenu, 27.0f, L"📶", L"", openPopup_ == TopBarPopupKind::WifiMenu || metrics_.wifiConnected, false });
            }
        } else if (key == L"display") {
            specs.push_back({ TopBarHitId::DisplayMenu, 25.0f, L"☀", L"", openPopup_ == TopBarPopupKind::DisplayMenu, false });
        } else if (key == L"power") {
            if (metrics_.hasBattery) {
                specs.push_back({ TopBarHitId::PowerMenu, 48.0f, pwrText, L"", openPopup_ == TopBarPopupKind::PowerMenu, false });
            }
        } else if (key == L"volume") {
            specs.push_back({ TopBarHitId::VolumeMenu, 27.0f, volText, L"", openPopup_ == TopBarPopupKind::VolumeMenu, false });
        } else if (key == L"search") {
            specs.push_back({ TopBarHitId::SearchAction, 26.0f, L"🔍", L"", false, false });
        } else if (key == L"control") {
            specs.push_back({ TopBarHitId::ControlCenter, 29.0f, L"🎛", L"", openPopup_ == TopBarPopupKind::ControlCenter, false });
        } else if (key == L"clock") {
            specs.push_back({ TopBarHitId::ClockCalendar, clockWidthDip, clockStr, metrics_.weekdayDateText, openPopup_ == TopBarPopupKind::Calendar, false });
        }
    }

    const float gapPx = std::round(3.5f * dpiScale_);
    float totalRightW = 0.0f;
    for (size_t i = 0; i < specs.size(); ++i) {
        totalRightW += std::round(specs[i].widthDip * dpiScale_);
        if (i + 1 < specs.size()) totalRightW += gapPx;
    }

    float curRightX = screenWidthPx_ - std::round(cfg_.rightMarginDip * dpiScale_) - totalRightW;
    const float rightBlockStartX = curRightX;
    for (const auto& s : specs) {
        const float w = std::round(s.widthDip * dpiScale_);
        rightItems_.push_back(TopBarItemBox{
            s.id,
            RectF{ curRightX, 0.0f, curRightX + w, h },
            s.primary,
            s.secondary,
            s.active,
            s.alert,
        });
        curRightX += w + gapPx;
    }

    // Clamp left items (ActiveAppName or trailing desktop menus) so they never overlap rightItems_ on narrow screens.
    const float maxLeftRight = rightBlockStartX - std::round(16.0f * dpiScale_);
    if (!leftItems_.empty() && leftItems_.back().rect.right > maxLeftRight) {
        if (!fgIsDesktop_ && leftItems_.back().id == TopBarHitId::ActiveAppName) {
            const float minAppRight = leftItems_.back().rect.left + std::round(48.0f * dpiScale_);
            leftItems_.back().rect.right = std::max(minAppRight, maxLeftRight);
        } else {
            while (leftItems_.size() > 2 && leftItems_.back().rect.right > maxLeftRight) {
                leftItems_.pop_back();
            }
            if (leftItems_.size() > 1 && leftItems_.back().rect.right > maxLeftRight) {
                const float minItemRight = leftItems_.back().rect.left + std::round(36.0f * dpiScale_);
                leftItems_.back().rect.right = std::max(minItemRight, maxLeftRight);
            }
        }
    }

    // Build macOS-style menu bar tray area cleanly to the left of rightItems_ without colliding with leftItems_.
    if (!metrics_.trayApps.empty()) {
        const float leftGuard = (leftItems_.empty() ? 0.0f : leftItems_.back().rect.right) + std::round(24.0f * dpiScale_);
        traySeparatorX_ = rightBlockStartX - std::round(8.0f * dpiScale_);
        const float toggleW = std::round(24.0f * dpiScale_);
        const float trayGap = std::round(3.5f * dpiScale_);
        const float iconSlotW = std::round(26.0f * dpiScale_);
        float edgeRight = traySeparatorX_ - std::round(7.0f * dpiScale_);

        if (edgeRight - toggleW >= leftGuard) {
            const float toggleLeft = edgeRight - toggleW;
            TopBarTrayBox toggleBox{};
            toggleBox.trayIndex = -1;
            toggleBox.isOverflowToggle = true;
            toggleBox.rect = RectF{ toggleLeft, 0.0f, edgeRight, h };
            toggleBox.active = (openPopup_ == TopBarPopupKind::TrayOverflowMenu);
            edgeRight = toggleLeft - trayGap;

            std::vector<TopBarTrayBox> placed;
            if (trayExpanded_) {
                const size_t maxInline = 14;
                for (size_t i = 0; i < metrics_.trayApps.size() && placed.size() < maxInline; ++i) {
                    if (edgeRight - iconSlotW < leftGuard) break;
                    TopBarTrayBox tb{};
                    tb.trayIndex = static_cast<int>(i);
                    tb.isOverflowToggle = false;
                    tb.rect = RectF{ edgeRight - iconSlotW, 0.0f, edgeRight, h };
                    tb.app = metrics_.trayApps[i];
                    tb.active = (openPopup_ == TopBarPopupKind::TrayAppMenu && selectedTrayIndex_ == tb.trayIndex);
                    placed.push_back(std::move(tb));
                    edgeRight -= (iconSlotW + trayGap);
                }
            }
            // Store left-to-right for predictable visual order + chevron toggle on the right end of tray zone.
            std::reverse(placed.begin(), placed.end());
            for (auto& p : placed) trayItems_.push_back(std::move(p));
            trayItems_.push_back(std::move(toggleBox));
        }
    }
}

void TopBarController::rebuildPopupLayout() {
    popupLayout_ = TopBarPopupLayout{};
    ++popupLayoutRevision_;
    if (openPopup_ == TopBarPopupKind::None) return;

    popupLayout_.kind = openPopup_;
    const float popTop = barHeightPx_ + std::round(4.0f * dpiScale_);
    const float padX = std::round(12.0f * dpiScale_);
    const float rowH = std::round(28.0f * dpiScale_);
    const float headerH = std::round(30.0f * dpiScale_);

    auto addRow = [&](TopBarActionId act, const std::wstring& label, const std::wstring& rightText = L"",
                      bool interactive = true, bool dangerous = false, bool checked = false, int param = 0,
                      bool dividerBefore = false, TopBarRowStyle style = TopBarRowStyle::Standard,
                      const std::wstring& subtitle = L"") {
        TopBarPopupRow r{};
        r.action = act;
        r.actionParam = param;
        r.interactive = interactive;
        r.dangerous = dangerous;
        r.awaitingConfirm = (dangerous && pendingConfirmAction_ == act);
        r.checked = checked;
        r.dividerBefore = dividerBefore;
        r.style = style;
        r.subtitle = subtitle;
        r.label = r.awaitingConfirm ? (L"⚠ 再次点击确认：" + label) : label;
        r.rightText = rightText;
        popupLayout_.rows.push_back(std::move(r));
    };

    float popW = std::round(236.0f * dpiScale_);

    switch (openPopup_) {
    case TopBarPopupKind::SystemMenu:
        popupLayout_.title = L"系统菜单";
        addRow(TopBarActionId::OpenAboutSystem,     L"关于本机");
        addRow(TopBarActionId::OpenSystemSettings,  L"系统设置...",     L"", true, false, false, 0, true);
        addRow(TopBarActionId::OpenMicrosoftStore,  L"应用商店");
        addRow(TopBarActionId::OpenTaskManager,     L"任务管理器...",   L"", true, false, false, 0, true);
        addRow(TopBarActionId::LockWorkstation,     L"锁定屏幕",        L"", true, true,  false, 0, true);
        addRow(TopBarActionId::SleepSystem,         L"睡眠",            L"", true, true);
        if (metrics_.hasHibernate) {
            addRow(TopBarActionId::HibernateSystem, L"休眠",            L"", true, true);
        }
        addRow(TopBarActionId::RestartSystem,       L"重新启动...",     L"", true, true,  false, 0, true);
        addRow(TopBarActionId::ShutdownSystem,      L"关机...",         L"", true, true);
        addRow(TopBarActionId::SignOutUser,         L"注销当前用户...", L"", true, true,  false, 0, true);
        addRow(TopBarActionId::OpenStageDeckSettings, L"StageDeck 偏好设置...", L"", true, false, false, 0, true);
        break;

    case TopBarPopupKind::ImeMenu:
        popupLayout_.title = L"输入法与键盘";
        addRow(TopBarActionId::ImeToggleLanguage,
            metrics_.isChineseIme ? L"当前状态：中文（点击切英）" : L"当前状态：英文（点击切中）",
            metrics_.isChineseIme ? L"中" : L"英", true, false, true);
        addRow(TopBarActionId::ImeOpenEmojiPanel,     L"表情与符号面板 (Win+.)");
        addRow(TopBarActionId::ImeOpenTouchKeyboard,  L"打开屏幕键盘");
        addRow(TopBarActionId::ImeOpenTypingSettings, L"语言与键盘设置...");
        break;

    case TopBarPopupKind::ResourceMonitor: {
        popW = std::round(280.0f * dpiScale_);
        popupLayout_.title = L"系统资源与进程";
        wchar_t summary[96]{};
        std::swprintf(summary, std::size(summary), L"CPU %d%%   内存 %d%%   系统盘 %d%%",
            metrics_.cpuPercent, metrics_.memPercent, metrics_.ssdPercent);
        addRow(TopBarActionId::None, summary, L"", false);
        const std::wstring netSummary = L"上行 " + formatByteRate(metrics_.netUpBytesPerSec) +
            L"   下行 " + formatByteRate(metrics_.netDownBytesPerSec);
        addRow(TopBarActionId::None, netSummary, L"", false);
        const size_t maxProcs = std::min<size_t>(6, metrics_.topProcesses.size());
        for (size_t i = 0; i < maxProcs; ++i) {
            const auto& p = metrics_.topProcesses[i];
            addRow(TopBarActionId::None, p.name, formatMemBytesMb(p.workingSetBytes), false);
        }
        addRow(TopBarActionId::ResourceOpenTaskManager, L"打开任务管理器...");
        break;
    }

    case TopBarPopupKind::DisplayMenu:
        popupLayout_.title = L"显示器与外观";
        addRow(TopBarActionId::None,
            useDarkForeground_ ? L"壁纸对比文字：深色（自动）" : L"壁纸对比文字：浅色（自动）",
            L"", false);
        if (metrics_.hasBrightness) {
            wchar_t brt[32]{};
            std::swprintf(brt, std::size(brt), L"%d%%", metrics_.brightnessPercent);
            addRow(TopBarActionId::None, L"当前屏幕亮度", brt, false);
            addRow(TopBarActionId::BrightnessDown10, L"调暗亮度 -10%", L"☀-");
            addRow(TopBarActionId::BrightnessUp10,   L"调亮亮度 +10%", L"☀+");
        }
        addRow(TopBarActionId::DisplayOpenNightLight, L"夜间模式设置...");
        addRow(TopBarActionId::DisplayOpenColorsSettings, L"深色 / 浅色外观设置...");
        addRow(TopBarActionId::DisplayOpenProject,    L"多屏投影模式...");
        addRow(TopBarActionId::DisplayOpenSettings,   L"显示器设置...");
        break;

    case TopBarPopupKind::PowerMenu: {
        popupLayout_.title = L"电源与电池";
        const std::wstring acLine = metrics_.acOnline ? L"电源状态：已接通交流电源" : L"电源状态：使用电池供电";
        addRow(TopBarActionId::None, acLine, L"", false);
        if (metrics_.hasBattery) {
            wchar_t batLine[64]{};
            if (metrics_.batteryRemainingMinutes > 0) {
                std::swprintf(batLine, std::size(batLine), L"电量 %d%%（约剩 %d 分钟）",
                    metrics_.batteryPercent, metrics_.batteryRemainingMinutes);
            } else {
                std::swprintf(batLine, std::size(batLine), L"电量 %d%%", metrics_.batteryPercent);
            }
            addRow(TopBarActionId::None, batLine, L"", false);
        }
        addRow(TopBarActionId::PowerOpenSettings, L"电源与睡眠设置...");
        break;
    }

    case TopBarPopupKind::VolumeMenu: {
        popupLayout_.title = L"音量与音频设备";
        wchar_t volState[64]{};
        std::swprintf(volState, std::size(volState), L"主音量：%d%%%s",
            metrics_.volumePercent, metrics_.volumeMuted ? L"（已静音）" : L"");
        addRow(TopBarActionId::VolumeToggleMute,
            metrics_.volumeMuted ? L"取消静音" : L"静音切换",
            volState, true, false, !metrics_.volumeMuted);
        addRow(TopBarActionId::VolumeDown10,     L"音量 -10%", L"－");
        addRow(TopBarActionId::VolumeUp10,       L"音量 +10%", L"＋");
        addRow(TopBarActionId::VolumeSetLevel,   L"设为 25%",  L"25%",  true, false, metrics_.volumePercent == 25, 25);
        addRow(TopBarActionId::VolumeSetLevel,   L"设为 50%",  L"50%",  true, false, metrics_.volumePercent == 50, 50);
        addRow(TopBarActionId::VolumeSetLevel,   L"设为 75%",  L"75%",  true, false, metrics_.volumePercent == 75, 75);
        addRow(TopBarActionId::VolumeSetLevel,   L"设为 100%", L"100%", true, false, metrics_.volumePercent == 100, 100);
        addRow(TopBarActionId::VolumeOpenSoundSettings, L"声音设备设置...");
        for (size_t di = 0; di < metrics_.audioOutputDevices.size() && di < 4; ++di) {
            const auto& dev = metrics_.audioOutputDevices[di];
            addRow(TopBarActionId::AudioSelectOutputDevice,
                L"输出：" + dev.name, dev.isDefault ? L"● 当前" : L"",
                true, false, dev.isDefault, static_cast<int>(di));
        }
        for (size_t di = 0; di < metrics_.audioInputDevices.size() && di < 3; ++di) {
            const auto& dev = metrics_.audioInputDevices[di];
            addRow(TopBarActionId::AudioSelectInputDevice,
                L"输入：" + dev.name, dev.isDefault ? L"● 当前" : L"",
                true, false, dev.isDefault, static_cast<int>(di));
        }
        break;
    }

    case TopBarPopupKind::ControlCenter: {
        popW = std::round(316.0f * dpiScale_);
        popupLayout_.title = L"控制中心";
        const std::wstring wifiSub = !metrics_.hasWifi ? L"未启用" :
            (metrics_.wifiConnected ? (metrics_.wifiSsid.empty() ? L"已连接" : metrics_.wifiSsid) : L"未连接");
        const std::wstring btSub = !metrics_.hasBluetooth ? L"未支持" :
            (metrics_.bluetoothEnabled ? L"已开启" : L"已关闭");
        const std::wstring stageSub = metrics_.stagingEnabled ? L"已开启" : L"已暂停";
        const std::wstring stripSub = metrics_.stripAlwaysVisible ? L"始终显示" : L"自动隐藏";
        const wchar_t* modeName = L"始终显示";
        if (cfg_.displayMode == TopBarDisplayMode::AutoHide) modeName = L"自动隐藏";
        else if (cfg_.displayMode == TopBarDisplayMode::HideOnFullscreen) modeName = L"全屏隐藏";

        addRow(TopBarActionId::ControlOpenWifi, L"Wi-Fi", L"", true, false,
            metrics_.hasWifi && metrics_.wifiConnected, 0, false, TopBarRowStyle::BentoWifiTile, wifiSub);
        addRow(TopBarActionId::BluetoothToggle, L"蓝牙", L"", true, false,
            metrics_.hasBluetooth && metrics_.bluetoothEnabled, 0, false, TopBarRowStyle::BentoBluetoothTile, btSub);
        addRow(TopBarActionId::ControlToggleStageDeck, L"台前调度", L"", true, false,
            metrics_.stagingEnabled, 0, false, TopBarRowStyle::BentoStageTile, stageSub);
        addRow(TopBarActionId::ControlToggleStripAlwaysVisible, L"卡片列", L"", true, false,
            metrics_.stripAlwaysVisible, 0, false, TopBarRowStyle::BentoToggleTile, stripSub);
        addRow(TopBarActionId::ControlCycleTopBarMode, L"顶部状态栏", L"", true, false,
            true, 0, false, TopBarRowStyle::BentoToggleTile, modeName);

        addRow(TopBarActionId::OpenStageDeckSettings, L"偏好设置", L"", true, false,
            false, 0, false, TopBarRowStyle::BottomPillButton);
        addRow(TopBarActionId::ControlRescueRestoreAll, L"救援全部", L"", true, false,
            false, 0, false, TopBarRowStyle::BottomPillButton);
        break;
    }

    case TopBarPopupKind::Calendar: {
        popW = std::round(284.0f * dpiScale_);
        wchar_t calTitle[64]{};
        std::swprintf(calTitle, std::size(calTitle), L"%04d 年 %02d 月", calendarViewYear_, calendarViewMonth_);
        popupLayout_.title = calTitle;
        const bool cacheHit = calCacheValid_ &&
            calCacheViewYear_ == calendarViewYear_ &&
            calCacheViewMonth_ == calendarViewMonth_ &&
            calCacheTodayY_ == metrics_.year &&
            calCacheTodayM_ == metrics_.month &&
            calCacheTodayD_ == metrics_.day &&
            calCacheShowLunar_ == cfg_.showLunarCalendar &&
            calCacheShowHolidays_ == cfg_.showHolidays;
        if (cacheHit) {
            popupLayout_.subtitle = calCacheSubtitle_;
        } else if (cfg_.showLunarCalendar) {
            const auto todayLun = computeLunarDayInfo(metrics_.year, metrics_.month, metrics_.day);
            if (!todayLun.ganZhiYear.empty()) {
                popupLayout_.subtitle = todayLun.ganZhiYear + L"(" + todayLun.zodiac + L")年 · " +
                    todayLun.monthName + todayLun.dayName;
            }
        }
        popupLayout_.calYear = calendarViewYear_;
        popupLayout_.calMonth = calendarViewMonth_;
        addRow(TopBarActionId::CalendarPrevMonth, L"◀ 上个月");
        addRow(TopBarActionId::CalendarToday,     L"回到今天");
        addRow(TopBarActionId::CalendarNextMonth, L"下个月 ▶");
        break;
    }

    case TopBarPopupKind::WifiMenu: {
        popW = std::round(268.0f * dpiScale_);
        popupLayout_.title = L"Wi-Fi 无线网络";
        if (metrics_.wifiConnected) {
            wchar_t sig[32]{};
            std::swprintf(sig, std::size(sig), L"信号 %d%%", metrics_.wifiSignalPercent);
            addRow(TopBarActionId::None, L"已连接：" + metrics_.wifiSsid, sig, false, false, true);
            addRow(TopBarActionId::WifiDisconnect, L"断开当前网络", L"断开");
        } else {
            addRow(TopBarActionId::None, L"未连接到无线网络", L"", false);
        }
        for (size_t ni = 0; ni < metrics_.wifiNetworks.size() && ni < 6; ++ni) {
            const auto& net = metrics_.wifiNetworks[ni];
            if (net.connected) continue;
            wchar_t sig[32]{};
            std::swprintf(sig, std::size(sig), L"%d%%%s", net.signalPercent, net.secured ? L" 🔒" : L"");
            addRow(TopBarActionId::WifiConnectIndex, net.ssid, sig, true, false, false, static_cast<int>(ni));
        }
        addRow(TopBarActionId::WifiOpenSettings, L"网络和 Internet 设置...");
        break;
    }

    case TopBarPopupKind::BluetoothMenu: {
        popW = std::round(256.0f * dpiScale_);
        popupLayout_.title = L"蓝牙设备";
        addRow(TopBarActionId::BluetoothToggle,
            metrics_.bluetoothEnabled ? L"蓝牙已开启" : L"蓝牙已关闭",
            metrics_.bluetoothEnabled ? L"开启" : L"关闭",
            true, false, metrics_.bluetoothEnabled);
        for (size_t bi = 0; bi < metrics_.bluetoothDevices.size() && bi < 6; ++bi) {
            const auto& dev = metrics_.bluetoothDevices[bi];
            addRow(TopBarActionId::None, dev.name, dev.connected ? L"已连接" : L"已配对",
                false, false, dev.connected);
        }
        addRow(TopBarActionId::BluetoothOpenSettings, L"蓝牙和其他设备设置...");
        break;
    }

    case TopBarPopupKind::ActiveAppMenu: {
        popupLayout_.title = activeAppName_.empty() ? L"当前应用" : activeAppName_;
        popW = std::clamp(
            std::round(textEstimatedWidthPx(popupLayout_.title, dpiScale_) + 64.0f * dpiScale_),
            std::round(252.0f * dpiScale_),
            std::round(360.0f * dpiScale_));
        addRow(TopBarActionId::ToggleStageDeck,
            metrics_.stagingEnabled ? L"暂停台前调度" : L"启用台前调度",
            metrics_.stagingEnabled ? L"运行中" : L"已暂停");
        addRow(TopBarActionId::OpenTaskManager, L"打开任务管理器...");
        addRow(TopBarActionId::OpenStageDeckSettings, L"StageDeck 偏好设置...");
        break;
    }

    case TopBarPopupKind::DesktopFilesMenu:
        popupLayout_.title = L"文件";
        addRow(TopBarActionId::DesktopOpenExplorer, L"打开资源管理器", L"Win+E");
        addRow(TopBarActionId::OpenDesktopFolder,   L"桌面文件夹");
        addRow(TopBarActionId::OpenDocumentsFolder, L"文档文件夹");
        addRow(TopBarActionId::OpenThisPc,          L"此电脑");
        addRow(TopBarActionId::OpenRunDialog,       L"运行命令...");
        break;

    case TopBarPopupKind::DesktopViewMenu:
        popupLayout_.title = L"查看与布局";
        addRow(TopBarActionId::ControlToggleStageDeck,
            L"台前调度",
            metrics_.stagingEnabled ? L"已开启" : L"已暂停",
            true, false, metrics_.stagingEnabled);
        addRow(TopBarActionId::ControlToggleStripAlwaysVisible,
            L"左侧卡片列",
            metrics_.stripAlwaysVisible ? L"始终显示" : L"自动隐藏",
            true, false, metrics_.stripAlwaysVisible);
        addRow(TopBarActionId::OpenTaskView,       L"系统任务视图");
        addRow(TopBarActionId::DisplayOpenSettings, L"显示与缩放设置...");
        break;

    case TopBarPopupKind::DesktopSortMenu:
        popupLayout_.title = L"桌面整理";
        addRow(TopBarActionId::DesktopRefresh,     L"刷新桌面图标缓存");
        addRow(TopBarActionId::OpenDesktopFolder,  L"在资源管理器中排序桌面");
        addRow(TopBarActionId::MinimizeAllWindows, L"最小化全部窗口显示桌面");
        break;

    case TopBarPopupKind::DesktopWindowsMenu: {
        popW = std::round(268.0f * dpiScale_);
        popupLayout_.title = L"已纳管窗口组";
        if (metrics_.managedGroups.empty()) {
            addRow(TopBarActionId::None, L"暂无已纳管窗口", L"", false);
        } else {
            const size_t limit = std::min<size_t>(10, metrics_.managedGroups.size());
            for (size_t i = 0; i < limit; ++i) {
                const auto& g = metrics_.managedGroups[i];
                addRow(
                    TopBarActionId::SwitchManagedGroup,
                    g.title.empty() ? L"窗口组" : g.title,
                    g.isOnStage ? L"当前舞台" : L"切换",
                    true,
                    false,
                    g.isOnStage,
                    static_cast<int>(g.groupId));
            }
        }
        addRow(TopBarActionId::ControlRescueRestoreAll, L"恢复所有隐藏窗口", L"救援");
        break;
    }

    case TopBarPopupKind::TrayOverflowMenu: {
        const int cols = (metrics_.trayApps.size() > 20) ? 5 : 4;
        popW = std::round(((cols == 5) ? 388.0f : 324.0f) * dpiScale_);
        popupLayout_.title = L"菜单栏后台应用";
        wchar_t cntStr[32]{};
        std::swprintf(cntStr, std::size(cntStr), L"%zu 项", metrics_.trayApps.size());
        popupLayout_.subtitle = cntStr;
        if (metrics_.trayApps.empty()) {
            addRow(TopBarActionId::None, L"暂无已运行的第三方托盘应用", L"", false);
        } else {
            const size_t maxTiles = 35;
            for (size_t i = 0; i < metrics_.trayApps.size() && i < maxTiles; ++i) {
                const auto& t = metrics_.trayApps[i];
                addRow(TopBarActionId::TrayOpenApp, t.displayName, L"", true, false, false,
                    static_cast<int>(i), false, TopBarRowStyle::TrayGridTile, t.tooltip);
            }
        }
        break;
    }

    case TopBarPopupKind::TrayAppMenu: {
        popW = std::round(244.0f * dpiScale_);
        if (selectedTrayIndex_ >= 0 && static_cast<size_t>(selectedTrayIndex_) < metrics_.trayApps.size()) {
            const auto& t = metrics_.trayApps[static_cast<size_t>(selectedTrayIndex_)];
            popupLayout_.selectedTrayIndex = selectedTrayIndex_;
            popupLayout_.title = t.displayName;
            popupLayout_.subtitle = t.isPromotedInTaskbar ? L"已在任务栏外露" : L"收起在顶栏";
            addRow(TopBarActionId::TrayOpenApp, L"显示 / 激活窗口", L"", true, false, false, selectedTrayIndex_);
            addRow(TopBarActionId::TrayOpenFolder, L"打开程序位置", L"", true, false, false, selectedTrayIndex_);
            addRow(TopBarActionId::TrayToggleTaskbarPromoted,
                t.isPromotedInTaskbar ? L"从系统任务栏收起" : L"在系统任务栏同时显示",
                L"", true, false, t.isPromotedInTaskbar, selectedTrayIndex_, true);
            addRow(TopBarActionId::TrayHideFromTopBar, L"从顶部状态栏隐藏此图标", L"", true, false, false, selectedTrayIndex_);
            addRow(TopBarActionId::TrayQuitAppProcess, L"结束后台应用", L"", true, true, false, selectedTrayIndex_, true);
        } else {
            popupLayout_.title = L"应用选项";
        }
        break;
    }

    case TopBarPopupKind::None:
        break;
    }

    float popLeft = std::round(popupAnchorCenterX_ - popW * 0.5f);
    const float minLeft = std::round(8.0f * dpiScale_);
    const float maxLeft = std::max(minLeft, screenWidthPx_ - popW - std::round(8.0f * dpiScale_));
    popLeft = std::clamp(popLeft, minLeft, maxLeft);
    const float maxPopH = std::max(std::round(160.0f * dpiScale_), screenHeightPx_ - popTop - std::round(12.0f * dpiScale_));

    if (openPopup_ == TopBarPopupKind::ControlCenter) {
        const float naturalH = std::round(332.0f * dpiScale_);
        const float vScale = (naturalH > maxPopH && naturalH > 1.0f) ? std::clamp(maxPopH / naturalH, 0.72f, 1.0f) : 1.0f;
        const float pad = std::round(12.0f * dpiScale_ * vScale);
        const float gap = std::round(8.0f * dpiScale_ * vScale);
        const float colW = (popW - pad * 2.0f - gap) * 0.5f;
        const float bentoTop = popTop + pad;
        const float connH = std::round(36.0f * dpiScale_ * vScale);
        // rows[0..2]: Wi-Fi, Bluetooth, StageDeck inside top-left 3-row Bento card
        for (int i = 0; i < 3 && i < static_cast<int>(popupLayout_.rows.size()); ++i) {
            const float y0 = bentoTop + static_cast<float>(i) * connH;
            popupLayout_.rows[static_cast<size_t>(i)].rect = RectF{
                popLeft + pad, y0, popLeft + pad + colW, y0 + connH
            };
        }
        // rows[3..4]: Strip & TopBar mode tiles on top-right column
        const float tileH = std::round((connH * 3.0f - gap) * 0.5f);
        if (popupLayout_.rows.size() > 3) {
            popupLayout_.rows[3].rect = RectF{
                popLeft + pad + colW + gap, bentoTop, popLeft + popW - pad, bentoTop + tileH
            };
        }
        if (popupLayout_.rows.size() > 4) {
            popupLayout_.rows[4].rect = RectF{
                popLeft + pad + colW + gap, bentoTop + tileH + gap, popLeft + popW - pad, bentoTop + tileH * 2.0f + gap
            };
        }
        float curY = bentoTop + connH * 3.0f + gap;
        // Display capsule slider card
        const float sliderCardH = std::round(54.0f * dpiScale_ * vScale);
        const float sliderTopOff = std::round(22.0f * dpiScale_ * vScale);
        const float sliderBotOff = std::round(44.0f * dpiScale_ * vScale);
        popupLayout_.hasDisplaySlider = metrics_.hasBrightness;
        popupLayout_.displaySliderPercent = metrics_.brightnessPercent;
        popupLayout_.displaySliderRect = RectF{
            popLeft + pad + std::round(10.0f * dpiScale_),
            curY + sliderTopOff,
            popLeft + popW - pad - std::round(10.0f * dpiScale_),
            curY + sliderBotOff,
        };
        curY += sliderCardH + gap;

        // Sound capsule slider card
        popupLayout_.volumeSliderPercent = metrics_.volumeMuted ? 0 : metrics_.volumePercent;
        popupLayout_.volumeSliderRect = RectF{
            popLeft + pad + std::round(10.0f * dpiScale_),
            curY + sliderTopOff,
            popLeft + popW - pad - std::round(10.0f * dpiScale_),
            curY + sliderBotOff,
        };
        curY += sliderCardH + gap;

        // Media compact card
        const float mediaCardH = std::round(44.0f * dpiScale_ * vScale);
        const float btnW = std::round(26.0f * dpiScale_);
        const float btnH = std::round(26.0f * dpiScale_ * vScale);
        const float btnY = curY + (mediaCardH - btnH) * 0.5f;
        const float btnRight = popLeft + popW - pad - std::round(10.0f * dpiScale_);
        popupLayout_.mediaNextRect = RectF{ btnRight - btnW, btnY, btnRight, btnY + btnH };
        popupLayout_.mediaPlayRect = RectF{ btnRight - btnW * 2.0f - std::round(4.0f * dpiScale_), btnY, btnRight - btnW - std::round(4.0f * dpiScale_), btnY + btnH };
        popupLayout_.mediaPrevRect = RectF{ btnRight - btnW * 3.0f - std::round(8.0f * dpiScale_), btnY, btnRight - btnW * 2.0f - std::round(8.0f * dpiScale_), btnY + btnH };
        curY += mediaCardH + gap;

        // Bottom pill buttons (rows[5..6])
        const float pillH = std::round(34.0f * dpiScale_ * vScale);
        if (popupLayout_.rows.size() > 5) {
            popupLayout_.rows[5].rect = RectF{ popLeft + pad, curY, popLeft + pad + colW, curY + pillH };
        }
        if (popupLayout_.rows.size() > 6) {
            popupLayout_.rows[6].rect = RectF{ popLeft + pad + colW + gap, curY, popLeft + popW - pad, curY + pillH };
        }
        curY += pillH + pad;
        popupLayout_.bounds = RectF{ popLeft, popTop, popLeft + popW, std::min(curY, popTop + maxPopH) };
        return;
    }

    if (openPopup_ == TopBarPopupKind::TrayOverflowMenu && !popupLayout_.rows.empty() &&
        popupLayout_.rows.front().style == TopBarRowStyle::TrayGridTile) {
        const float pad = std::round(12.0f * dpiScale_);
        const float gap = std::round(6.0f * dpiScale_);
        const int cols = (metrics_.trayApps.size() > 20) ? 5 : 4;
        const float cellW = (popW - pad * 2.0f - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
        const float gridTop = popTop + headerH + std::round(4.0f * dpiScale_);
        const float availGridH = std::max(std::round(64.0f * dpiScale_), maxPopH - (headerH + std::round(4.0f * dpiScale_) + pad));
        float cellH = std::round(64.0f * dpiScale_);
        int numItems = static_cast<int>(popupLayout_.rows.size());
        int numRows = (numItems + cols - 1) / cols;
        if (numRows > 0 && static_cast<float>(numRows) * cellH + static_cast<float>(std::max(0, numRows - 1)) * gap > availGridH) {
            const float compactCellH = std::floor((availGridH - static_cast<float>(std::max(0, numRows - 1)) * gap) / static_cast<float>(numRows));
            cellH = std::max(std::round(48.0f * dpiScale_), std::min(cellH, compactCellH));
            const int maxFitRows = std::max(1, static_cast<int>(std::floor((availGridH + gap) / (cellH + gap))));
            if (numRows > maxFitRows) {
                numRows = maxFitRows;
                numItems = std::min(numItems, numRows * cols);
                popupLayout_.rows.resize(static_cast<size_t>(numItems));
            }
        }
        for (int i = 0; i < numItems; ++i) {
            const int r = i / cols;
            const int c = i % cols;
            const float x0 = popLeft + pad + static_cast<float>(c) * (cellW + gap);
            const float y0 = gridTop + static_cast<float>(r) * (cellH + gap);
            popupLayout_.rows[static_cast<size_t>(i)].rect = RectF{ x0, y0, x0 + cellW, y0 + cellH };
        }
        const float popH = std::min(maxPopH, headerH + std::round(4.0f * dpiScale_) +
            static_cast<float>(numRows) * cellH + static_cast<float>(std::max(0, numRows - 1)) * gap + pad);
        popupLayout_.bounds = RectF{ popLeft, popTop, popLeft + popW, popTop + popH };
        return;
    }

    const float sliderBandH = (openPopup_ == TopBarPopupKind::VolumeMenu)
        ? std::round(34.0f * dpiScale_)
        : 0.0f;
    const bool showLunarOrHol = cfg_.showLunarCalendar || cfg_.showHolidays;
    float calCellH = std::round((showLunarOrHol ? 31.0f : 22.0f) * dpiScale_);
    const float calHdrH = std::round(24.0f * dpiScale_);
    float calGridH = (openPopup_ == TopBarPopupKind::Calendar)
        ? (calHdrH + calCellH * 6.0f + std::round(18.0f * dpiScale_))
        : 0.0f;
    float effRowH = rowH;
    const float bottomPad = std::round(12.0f * dpiScale_);
    float popH = headerH + sliderBandH + static_cast<float>(popupLayout_.rows.size()) * effRowH + calGridH + bottomPad;
    if (popH > maxPopH) {
        if (openPopup_ == TopBarPopupKind::Calendar) {
            const float availCal = std::max(std::round(120.0f * dpiScale_), maxPopH - (headerH + bottomPad + static_cast<float>(popupLayout_.rows.size()) * std::round(22.0f * dpiScale_)));
            effRowH = std::min(effRowH, std::round(22.0f * dpiScale_));
            calCellH = std::max(std::round(18.0f * dpiScale_), std::floor((availCal - calHdrH - std::round(8.0f * dpiScale_)) / 6.0f));
            calGridH = calHdrH + calCellH * 6.0f + std::round(8.0f * dpiScale_);
            popH = std::min(maxPopH, headerH + static_cast<float>(popupLayout_.rows.size()) * effRowH + calGridH + bottomPad);
        } else if (!popupLayout_.rows.empty()) {
            const float availRowsH = std::max(std::round(60.0f * dpiScale_), maxPopH - (headerH + sliderBandH + bottomPad));
            const float minRowH = std::round(20.0f * dpiScale_);
            effRowH = std::clamp(std::floor(availRowsH / static_cast<float>(popupLayout_.rows.size())), minRowH, rowH);
            const size_t maxFitRows = std::max<size_t>(1, static_cast<size_t>(std::floor(availRowsH / effRowH)));
            if (popupLayout_.rows.size() > maxFitRows) {
                popupLayout_.rows.resize(maxFitRows);
            }
            popH = std::min(maxPopH, headerH + sliderBandH + static_cast<float>(popupLayout_.rows.size()) * effRowH + bottomPad);
        }
    }

    popupLayout_.bounds = RectF{ popLeft, popTop, popLeft + popW, popTop + popH };

    float curY = popTop + headerH;
    if (openPopup_ == TopBarPopupKind::VolumeMenu) {
        const float sliderH = std::round(24.0f * dpiScale_);
        const float sliderY = curY + std::round(4.0f * dpiScale_);
        popupLayout_.volumeSliderRect = RectF{
            popLeft + padX, sliderY,
            popLeft + popW - padX, sliderY + sliderH
        };
        popupLayout_.volumeSliderPercent = metrics_.volumeMuted ? 0 : metrics_.volumePercent;
        curY += sliderBandH;
    }
    for (auto& r : popupLayout_.rows) {
        r.rect = RectF{ popLeft + padX * 0.5f, curY, popLeft + popW - padX * 0.5f, curY + effRowH };
        curY += effRowH;
    }

    if (openPopup_ == TopBarPopupKind::Calendar) {
        const float gridTop = curY + calHdrH; // Leave header for weekday row
        const float cellW = (popW - padX * 2.0f) / 7.0f;
        const float cellH = calCellH;

        const bool cacheHit = calCacheValid_ &&
            calCacheViewYear_ == calendarViewYear_ &&
            calCacheViewMonth_ == calendarViewMonth_ &&
            calCacheTodayY_ == metrics_.year &&
            calCacheTodayM_ == metrics_.month &&
            calCacheTodayD_ == metrics_.day &&
            calCacheShowLunar_ == cfg_.showLunarCalendar &&
            calCacheShowHolidays_ == cfg_.showHolidays &&
            calCacheCells_.size() == 42;

        if (!cacheHit) {
            const int firstWday = firstWeekdayMondayFirst(calendarViewYear_, calendarViewMonth_);
            const int totalDays = daysInMonth(calendarViewYear_, calendarViewMonth_);
            calCacheCells_.assign(42, CalendarDayCell{});
            for (int idx = 0; idx < 42; ++idx) {
                const int dayNum = idx - firstWday + 1;
                CalendarDayCell cell{};
                if (dayNum >= 1 && dayNum <= totalDays) {
                    cell.day = dayNum;
                    cell.isToday = (calendarViewYear_ == metrics_.year &&
                                    calendarViewMonth_ == metrics_.month &&
                                    dayNum == metrics_.day);
                    if (showLunarOrHol) {
                        const auto li = computeLunarDayInfo(calendarViewYear_, calendarViewMonth_, dayNum);
                        if (cfg_.showHolidays && !li.holiday.empty()) {
                            cell.lunarLabel = li.holiday;
                            cell.isHolidayOrTerm = true;
                        } else if (cfg_.showHolidays && !li.solarTerm.empty()) {
                            cell.lunarLabel = li.solarTerm;
                            cell.isHolidayOrTerm = true;
                        } else if (cfg_.showLunarCalendar) {
                            cell.lunarLabel = (li.lunarDay == 1) ? li.monthName : li.dayName;
                        }
                    }
                }
                calCacheCells_[static_cast<size_t>(idx)] = std::move(cell);
            }
            calCacheValid_ = true;
            calCacheViewYear_ = calendarViewYear_;
            calCacheViewMonth_ = calendarViewMonth_;
            calCacheTodayY_ = metrics_.year;
            calCacheTodayM_ = metrics_.month;
            calCacheTodayD_ = metrics_.day;
            calCacheShowLunar_ = cfg_.showLunarCalendar;
            calCacheShowHolidays_ = cfg_.showHolidays;
            calCacheSubtitle_ = popupLayout_.subtitle;
        }

        popupLayout_.calendarCells = calCacheCells_;
        for (int idx = 0; idx < 42; ++idx) {
            const int row = idx / 7;
            const int col = idx % 7;
            popupLayout_.calendarCells[static_cast<size_t>(idx)].rect = RectF{
                popLeft + padX + static_cast<float>(col) * cellW,
                gridTop + static_cast<float>(row) * cellH,
                popLeft + padX + static_cast<float>(col + 1) * cellW,
                gridTop + static_cast<float>(row + 1) * cellH,
            };
        }
    }
}

} // namespace stagedeck::core
