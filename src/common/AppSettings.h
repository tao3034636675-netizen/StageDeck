#pragma once

#include "common/LayoutTokens.h"
#include "common/MotionTokens.h"
#include "core/RightDockController.h"
#include "core/StripController.h"
#include "core/TopBarController.h"

#include <string>
#include <vector>

namespace stagedeck::config {

enum class StripSide : int {
    Left = 0,
    Right = 1,
};

enum class DesktopIconsMode : int {
    AlwaysHide = 0,
    Auto = 1,
    AlwaysShow = 2,
};

enum class MultiMonitorMode : int {
    PrimaryOnly = 0,
    PerMonitor = 1,
};

enum class ReducedMotionMode : int {
    FollowSystem = 0,
    AlwaysOn = 1,
    AlwaysOff = 2,
};

// Complete StageDeck configuration mirroring Section 10 & Section 9.4 of the specification.
struct AppSettings {
    // General & Strip Trigger
    bool enableStaging = true;
    StripSide stripSide = StripSide::Left;
    core::StripDisplayMode stripMode = core::StripDisplayMode::AutoHide;
    float edgeTriggerDelayMs = 80.0f;    // 0..500
    float leaveHoldDelayMs = 60.0f;      // 0..2000
    float stripZoneWidthDip = 283.333333f; // 160..480

    // Card Layout & Appearance
    float cardMaxHeightDip = 144.666667f; // 80..260
    float cardGapDip = 60.0f;             // 16..120
    int maxVisibleCards = 7;              // 1..12
    float hoverScale = 1.14f;             // 1.00..1.40
    float tiltAngleDeg = 36.0f;           // 0..60
    float perspectiveDistanceDip = 1563.333333f; // 600..4000
    float animationSpeed = 1.0f;          // 0.25..3.0
    bool upperLayersAlignTop = true;
    bool hoverShowTitle = false;
    bool blurBackgroundCards = false;
    bool hoverFullscreenPreview = false;

    // Staging, Dragging & Window Rules
    bool clickDesktopToStow = true;       // Section 1 desktophidewindows=1 & 7.5
    bool onlyShowListDoNotHide = false;
    bool autoPauseBackgroundMedia = false;
    DesktopIconsMode desktopIconsMode = DesktopIconsMode::Auto;
    bool desktopDrawerOnEmptyStage = true;
    std::vector<std::wstring> desktopDrawerItemOrder;
    bool rightQuickDockEnabled = true;
    std::wstring rightQuickFolderName = L"隔空传送";
    std::vector<core::RightPinnedShortcut> rightPinnedShortcuts;
    bool disableSnapDuringDrag = true;    // Section 8.9
    bool smoothGapShiftAndInsertAtGap = false; // Section 8.4 optional enhancement
    MultiMonitorMode multiMonitorMode = MultiMonitorMode::PrimaryOnly;
    bool autoStart = false;
    ReducedMotionMode reducedMotionMode = ReducedMotionMode::FollowSystem;

    std::wstring toggleHotkey = L"Ctrl+Alt+Shift+S";
    std::wstring rescueHotkey = L"Ctrl+Alt+Shift+R";
    std::vector<std::wstring> excludedProcesses;

    // Top Menu Bar
    core::TopBarDisplayMode topBarMode = core::TopBarDisplayMode::HideOnFullscreen;
    bool topBarReserveWorkArea = true; // Section 9.1 / User confirmed default ON
    bool topBarFullscreenImmersive = false;
    bool topBarShowLunarCalendar = true;
    bool topBarShowHolidays = true;
    std::vector<std::wstring> topBarIconOrder = {
        L"media", L"stage", L"ime", L"net", L"resource",
        L"bluetooth", L"wifi", L"display", L"power", L"volume",
        L"search", L"control", L"clock"
    };
    std::vector<std::wstring> topBarHiddenIcons;
    bool lockTopBarIconOrder = false;

    void clampAll() noexcept;
    static AppSettings defaults();
    layout::LayoutTokens toLayoutTokens() const noexcept;
    motion::MotionTokens toMotionTokens() const noexcept;
    bool resolveReducedMotion() const noexcept;
    bool isTopBarIconVisible(const std::wstring& key) const noexcept;
};

bool serializeSettingsJson(const AppSettings& s, std::string& outUtf8);
bool deserializeSettingsJson(const std::string& utf8, AppSettings& out, std::string* outError = nullptr);

std::wstring defaultSettingsFilePath();
bool loadSettingsFromFile(const std::wstring& path, AppSettings& out, std::string* outError = nullptr);
bool saveSettingsToFile(const std::wstring& path, const AppSettings& s, std::string* outError = nullptr);

// Parses "Ctrl+Alt+Shift+S" into modifiers + VK and detects conflicts between toggle & rescue hotkeys.
bool parseSettingsHotkey(const std::wstring& spec, unsigned int& outMods, unsigned int& outVk) noexcept;
bool hotkeysConflict(const std::wstring& hotkeyA, const std::wstring& hotkeyB) noexcept;

} // namespace stagedeck::config
