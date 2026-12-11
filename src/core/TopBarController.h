#pragma once

#include "common/Types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace stagedeck::core {

enum class TopBarDisplayMode : int {
    AlwaysVisible = 0,
    AutoHide = 1,
    HideOnFullscreen = 2,
};

enum class TopBarHitId : int {
    None = 0,
    SystemMenu = 1,
    ActiveAppName = 2,
    DesktopMenu0 = 3, // 资源管理器
    DesktopMenu1 = 4, // 文件
    DesktopMenu2 = 5, // 查看
    DesktopMenu3 = 6, // 排序方式
    DesktopMenu4 = 7, // 刷新
    DesktopMenu5 = 8, // 窗口
    MediaPrev = 10,
    MediaPlayPause = 11,
    MediaNext = 12,
    StageDeckToggle = 13,
    ImeIndicator = 14,
    NetSpeed = 15,
    ResourceMonitor = 16,
    DisplayMenu = 17,
    PowerMenu = 18,
    VolumeMenu = 19,
    SearchAction = 20,
    ControlCenter = 21,
    ClockCalendar = 22,
    BluetoothMenu = 23,
    WifiMenu = 24,
    TrayOverflowToggle = 25,
};

enum class TopBarPopupKind : int {
    None = 0,
    SystemMenu = 1,
    ImeMenu = 2,
    ResourceMonitor = 3,
    DisplayMenu = 4,
    PowerMenu = 5,
    VolumeMenu = 6,
    ControlCenter = 7,
    Calendar = 8,
    DesktopFilesMenu = 9,
    DesktopViewMenu = 10,
    DesktopSortMenu = 11,
    DesktopWindowsMenu = 12,
    WifiMenu = 13,
    BluetoothMenu = 14,
    ActiveAppMenu = 15,
    TrayOverflowMenu = 16,
    TrayAppMenu = 17,
};

enum class TopBarActionId : int {
    None = 0,
    // Media & direct bar actions
    MediaPrev = 1,
    MediaPlayPause = 2,
    MediaNext = 3,
    ToggleStageDeck = 4,
    DesktopOpenExplorer = 5,
    DesktopRefresh = 6,
    OpenSearch = 7,

    // System menu popup actions
    OpenAboutSystem = 10,
    OpenSystemSettings = 11,
    OpenMicrosoftStore = 12,
    OpenTaskManager = 13,
    LockWorkstation = 14,   // Dangerous: requires 2-step confirm
    SleepSystem = 15,       // Dangerous: requires 2-step confirm
    RestartSystem = 16,     // Dangerous: requires 2-step confirm
    ShutdownSystem = 17,    // Dangerous: requires 2-step confirm
    SignOutUser = 18,       // Dangerous: requires 2-step confirm
    HibernateSystem = 19,   // Dangerous: requires 2-step confirm
    OpenStageDeckSettings = 20,

    // Bluetooth & Wi-Fi popup actions
    BluetoothToggle = 21,
    BluetoothOpenSettings = 22,
    WifiDisconnect = 23,
    WifiConnectIndex = 24,
    WifiOpenSettings = 25,

    // IME popup actions
    ImeToggleLanguage = 30,
    ImeOpenTouchKeyboard = 31,
    ImeOpenTypingSettings = 32,
    ImeOpenEmojiPanel = 33,

    // Resource monitor popup actions
    ResourceOpenTaskManager = 40,

    // Display popup actions
    DisplayOpenSettings = 50,
    DisplayOpenNightLight = 51,
    DisplayOpenProject = 52,
    BrightnessDown10 = 53,
    BrightnessUp10 = 54,
    DisplayOpenColorsSettings = 55,
    BrightnessSetLevel = 56, // Uses actionParam (0..100)

    // Power popup actions
    PowerOpenSettings = 60,

    // Volume popup actions
    VolumeToggleMute = 70,
    VolumeDown10 = 71,
    VolumeUp10 = 72,
    VolumeSetLevel = 73, // Uses actionParam (0..100)
    VolumeOpenSoundSettings = 74,
    AudioSelectOutputDevice = 75,
    AudioSelectInputDevice = 76,

    // Control Center popup actions
    ControlToggleStageDeck = 80,
    ControlToggleStripAlwaysVisible = 81,
    ControlCycleTopBarMode = 82,
    ControlRescueRestoreAll = 83,
    ControlOpenWifi = 84,
    ControlOpenBluetooth = 85,

    // Calendar popup navigation (handled internally, also reported)
    CalendarPrevMonth = 90,
    CalendarNextMonth = 91,
    CalendarToday = 92,

    // Desktop bar menus
    OpenDesktopFolder = 93,
    OpenDocumentsFolder = 94,
    OpenThisPc = 95,
    OpenRunDialog = 96,
    OpenTaskView = 97,
    MinimizeAllWindows = 98,
    SwitchManagedGroup = 99,

    // Tray bridge items (moved from bottom overflow drawer into top menu bar)
    TrayOpenApp = 100,
    TrayOpenContextMenu = 101,
    TrayOpenFolder = 102,
    TrayToggleTaskbarPromoted = 103,
    TrayHideFromTopBar = 104,
    TrayQuitAppProcess = 105, // Dangerous: 2-step confirm
};

struct TopBarProcessEntry {
    std::wstring name;
    uint32_t pid = 0;
    uint64_t workingSetBytes = 0;
};

struct TopBarManagedGroupEntry {
    uint64_t groupId = 0;
    std::wstring title;
    bool isOnStage = false;
};

struct TopBarWifiNetwork {
    std::wstring ssid;
    int signalPercent = 0;
    bool secured = true;
    bool connected = false;
    std::wstring profileName;
};

struct TopBarBluetoothDevice {
    std::wstring name;
    bool connected = false;
};

struct TopBarAudioDevice {
    std::wstring id;
    std::wstring name;
    bool isDefault = false;
};

struct TopBarTrayApp {
    std::wstring id;
    std::wstring displayName;
    std::wstring tooltip;
    std::wstring exePath;
    uint32_t pid = 0;
    bool isPromotedInTaskbar = false;
};

struct TopBarTrayBox {
    int trayIndex = -1; // >= 0 for trayApps[trayIndex], -1 for overflow chevron toggle
    bool isOverflowToggle = false;
    RectF rect{};
    TopBarTrayApp app{};
    bool active = false;
};

enum class TopBarRowStyle : int {
    Standard = 0,
    SectionHeader = 1,
    BentoWifiTile = 2,
    BentoBluetoothTile = 3,
    BentoStageTile = 4,
    BentoToggleTile = 5,
    CapsuleSliderDisplay = 6,
    CapsuleSliderVolume = 7,
    MediaMiniTile = 8,
    BottomPillButton = 9,
    TrayGridTile = 10,
};

struct TopBarMetrics {
    bool isChineseIme = true;
    double netUpBytesPerSec = 0.0;
    double netDownBytesPerSec = 0.0;
    int cpuPercent = 0;   // 0..100
    int memPercent = 0;   // 0..100
    int ssdPercent = 0;   // 0..100
    bool acOnline = true;
    bool hasBattery = false;
    int batteryPercent = 100;
    int batteryRemainingMinutes = -1;
    int volumePercent = 50; // 0..100
    bool volumeMuted = false;
    bool stagingEnabled = true;
    bool stripAlwaysVisible = false;
    bool mediaPlaying = false;
    std::wstring activeMediaTitle;
    bool hasWifi = false;
    bool wifiConnected = false;
    std::wstring wifiSsid;
    int wifiSignalPercent = 0;
    std::vector<TopBarWifiNetwork> wifiNetworks;
    bool hasBluetooth = false;
    bool bluetoothEnabled = false;
    std::vector<TopBarBluetoothDevice> bluetoothDevices;
    bool hasBrightness = false;
    int brightnessPercent = 100;
    bool hasHibernate = false;
    int year = 2026;
    int month = 11; // 1..12
    int day = 23;   // 1..31
    int dayOfWeek = 1; // 0=Sun..6=Sat
    int hour = 16;
    int minute = 0;
    std::wstring weekdayDateText;
    std::vector<TopBarProcessEntry> topProcesses;
    std::vector<TopBarManagedGroupEntry> managedGroups;
    std::vector<TopBarAudioDevice> audioOutputDevices;
    std::vector<TopBarAudioDevice> audioInputDevices;
    std::vector<TopBarTrayApp> trayApps;
};

struct TopBarItemBox {
    TopBarHitId id = TopBarHitId::None;
    RectF rect{};
    std::wstring primaryText;
    std::wstring secondaryText;
    bool active = false;
    bool alertHighlight = false;
};

struct TopBarPopupRow {
    TopBarActionId action = TopBarActionId::None;
    int actionParam = 0;
    RectF rect{};
    std::wstring label;
    std::wstring subtitle;
    std::wstring rightText;
    bool interactive = true;
    bool dangerous = false;
    bool awaitingConfirm = false;
    bool checked = false;
    bool dividerBefore = false;
    TopBarRowStyle style = TopBarRowStyle::Standard;
    int sliderPercent = -1;
};

struct CalendarDayCell {
    int day = 0; // 0 = blank cell, 1..31 = day of month
    bool isToday = false;
    std::wstring lunarLabel;
    bool isHolidayOrTerm = false;
    RectF rect{};
};

struct TopBarPopupLayout {
    TopBarPopupKind kind = TopBarPopupKind::None;
    RectF bounds{}; // Screen coordinates of the popup window
    std::wstring title;
    std::wstring subtitle;
    std::vector<TopBarPopupRow> rows;
    int calYear = 2026;
    int calMonth = 11;
    std::vector<CalendarDayCell> calendarCells;
    RectF volumeSliderRect{};
    int volumeSliderPercent = 50;
    bool hasDisplaySlider = false;
    RectF displaySliderRect{};
    int displaySliderPercent = 100;
    RectF mediaPrevRect{};
    RectF mediaPlayRect{};
    RectF mediaNextRect{};
    int selectedTrayIndex = -1;
};

struct TopBarClickResult {
    bool handled = false;
    bool popupChanged = false;
    bool awaitingConfirmation = false;
    TopBarActionId executedAction = TopBarActionId::None;
    int actionParam = 0;
};

struct TopBarConfig {
    float barHeightDip = 24.0f;       // Section 9.1: 24 DIP = 36 px @ 150% DPI
    float ringCenterDipX = 29.3333f;  // Section 9.2.1: ~44 px @ 150% DPI
    float appNameLeftDipX = 58.0f;    // Section 9.2.2: ~87 px @ 150% DPI
    float rightMarginDip = 12.0f;
    float highUsageThresholdPercent = 85.0f; // Section 9.4: highlight when CPU/MEM/SSD high
    float darkTextLuminanceThreshold = 0.34f; // Section 9.1: per-pixel linear luminance -> dark/light text
    float darkTextHysteresisHalfBand = 0.04f; // Prevents flicker on animated wallpapers near threshold
    TopBarDisplayMode displayMode = TopBarDisplayMode::AlwaysVisible;
    bool fullscreenImmersive = false;
    bool showLunarCalendar = true;
    bool showHolidays = true;
    std::vector<std::wstring> iconOrder;
    std::vector<std::wstring> hiddenIcons;
};

class TopBarController {
public:
    TopBarController();

    void setConfig(const TopBarConfig& cfg, float screenWidthPx, float screenHeightPx, float dpiScale);
    const TopBarConfig& config() const noexcept { return cfg_; }

    void setDisplayMode(TopBarDisplayMode mode);
    TopBarDisplayMode displayMode() const noexcept { return cfg_.displayMode; }

    // Section 9.1: Wallpaper luminance automatic black/white text selection.
    static float computeRelativeLuminance(uint8_t r, uint8_t g, uint8_t b) noexcept;
    static float computeLinearLuminanceFromBgraStrip(
        const uint8_t* bgra,
        int width,
        int height,
        int strideBytes) noexcept;
    static void resolveWallpaperFallbackRgb(
        bool hasSolidBgColor,
        uint32_t solidBgColorRef,
        bool wallpaperEmpty,
        uint32_t sysColorDesktopRef,
        bool hasDwmColorization,
        uint32_t dwmColorizationArgb,
        uint8_t& outR,
        uint8_t& outG,
        uint8_t& outB) noexcept;
    void setWallpaperSampleColor(uint8_t r, uint8_t g, uint8_t b);
    bool setWallpaperLuminance(float linearLuminance, bool useHysteresis = true);
    bool useDarkForeground() const noexcept { return useDarkForeground_; }

    // Section 9.2 & 8.7: Focus change immediately replaces left text without animation.
    void setForegroundContext(bool isDesktop, std::wstring appName, bool isFullscreen = false);
    // Section 8.7: When the last stage window is stowed, hold the previous app name until focus changes.
    void onStageEmptiedHoldAppName();

    bool foregroundIsDesktop() const noexcept { return fgIsDesktop_; }
    const std::wstring& activeAppName() const noexcept { return activeAppName_; }
    bool foregroundIsFullscreen() const noexcept { return fgIsFullscreen_; }

    // Live metrics update + formatted string helpers.
    void setMetrics(const TopBarMetrics& m);
    const TopBarMetrics& metrics() const noexcept { return metrics_; }

    static std::wstring formatByteRate(double bytesPerSec);
    static std::wstring formatClockHm(int hour, int minute);
    static int daysInMonth(int year, int month) noexcept;
    // Returns 0=Monday .. 6=Sunday for the 1st of (year, month)
    static int firstWeekdayMondayFirst(int year, int month) noexcept;
    static bool isDangerousAction(TopBarActionId action) noexcept;

    // Visibility & cursor interaction (for AutoHide, macOS glide-switch, and hover)
    void onCursorMove(float xPx, float yPx, bool allowGlideSwitch = false);
    void clearHover() noexcept { hoveredBarItem_ = TopBarHitId::None; hoveredTrayIndex_ = -2; hoveredPopupRow_ = -1; hoveredMediaBtn_ = -1; hoveredCalendarCell_ = -1; }
    bool isBarVisible() const noexcept;
    float barHeightPx() const noexcept { return barHeightPx_; }
    float screenWidthPx() const noexcept { return screenWidthPx_; }
    float dpiScale() const noexcept { return dpiScale_; }
    TopBarHitId hoveredBarItem() const noexcept { return hoveredBarItem_; }
    int hoveredTrayIndex() const noexcept { return hoveredTrayIndex_; }
    int hoveredPopupRow() const noexcept { return hoveredPopupRow_; }
    int hoveredMediaBtn() const noexcept { return hoveredMediaBtn_; }
    int hoveredCalendarCell() const noexcept { return hoveredCalendarCell_; }
    float popupAnchorCenterX() const noexcept { return popupAnchorCenterX_; }
    static TopBarPopupKind popupKindForBarHit(TopBarHitId id) noexcept;

    // Layout items on the 36 px bar
    const std::vector<TopBarItemBox>& leftItems() const noexcept { return leftItems_; }
    const std::vector<TopBarItemBox>& rightItems() const noexcept { return rightItems_; }
    const std::vector<TopBarTrayBox>& trayItems() const noexcept { return trayItems_; }
    bool hasTraySeparator() const noexcept { return !trayItems_.empty() && !rightItems_.empty(); }
    float traySeparatorX() const noexcept { return traySeparatorX_; }
    TopBarHitId hitTestBar(float xPx, float yPx) const noexcept;
    // Returns >= 0 for trayApps[idx], -1 for TrayOverflowToggle, -2 if no hit.
    int hitTestTrayIndex(float xPx, float yPx) const noexcept;
    bool trayExpanded() const noexcept { return trayExpanded_; }
    void setTrayExpanded(bool expanded);

    // Popup management & click handling
    TopBarPopupKind openPopup() const noexcept { return openPopup_; }
    const TopBarPopupLayout& popupLayout() const noexcept { return popupLayout_; }
    uint64_t popupLayoutRevision() const noexcept { return popupLayoutRevision_; }
    TopBarActionId pendingConfirmAction() const noexcept { return pendingConfirmAction_; }

    void closePopup();
    bool onEscapeKey();
    TopBarClickResult onMouseClick(float screenXPx, float screenYPx);
    TopBarClickResult onRightMouseClick(float screenXPx, float screenYPx);
    TopBarClickResult onVolumeSliderDrag(float screenXPx);
    TopBarClickResult onDisplaySliderDrag(float screenXPx);
    TopBarClickResult onWheel(float screenXPx, float screenYPx, int deltaNotches);
    void openTrayAppContextMenu(int trayIndex, float anchorCenterX);
    float trayAnchorCenterX(int trayIndex) const noexcept;

private:
    void rebuildBarLayout();
    void rebuildPopupLayout();
    void openOrTogglePopup(TopBarPopupKind kind, float anchorCenterX);
    float itemAnchorCenterX(TopBarHitId id) const noexcept;

    TopBarConfig cfg_{};
    float screenWidthPx_ = 3840.0f;
    float screenHeightPx_ = 2160.0f;
    float dpiScale_ = 1.5f;
    float barHeightPx_ = 36.0f;

    bool useDarkForeground_ = true; // Recording default: dark text (#141414) on bright/medium wallpaper
    bool fgIsDesktop_ = false;
    bool fgIsFullscreen_ = false;
    std::wstring activeAppName_ = L"StageDeck";

    bool autoHideRevealed_ = false;
    TopBarHitId hoveredBarItem_ = TopBarHitId::None;
    int hoveredTrayIndex_ = -2;
    int hoveredPopupRow_ = -1;
    int hoveredMediaBtn_ = -1;
    int hoveredCalendarCell_ = -1;
    bool trayExpanded_ = true;
    float traySeparatorX_ = -1.0f;
    int selectedTrayIndex_ = -1;
    std::wstring selectedTrayAppId_;
    uint32_t selectedTrayPid_ = 0;

    // Cached calendar lunar grid so 1 Hz metrics updates do not recompute 31 lunar dates/sec.
    bool calCacheValid_ = false;
    int calCacheViewYear_ = 0;
    int calCacheViewMonth_ = 0;
    int calCacheTodayY_ = 0;
    int calCacheTodayM_ = 0;
    int calCacheTodayD_ = 0;
    bool calCacheShowLunar_ = false;
    bool calCacheShowHolidays_ = false;
    std::wstring calCacheSubtitle_;
    std::vector<CalendarDayCell> calCacheCells_;

    uint64_t popupLayoutRevision_ = 0;

    TopBarMetrics metrics_{};
    std::vector<TopBarItemBox> leftItems_;
    std::vector<TopBarItemBox> rightItems_;
    std::vector<TopBarTrayBox> trayItems_;

    TopBarPopupKind openPopup_ = TopBarPopupKind::None;
    float popupAnchorCenterX_ = 0.0f;
    TopBarActionId pendingConfirmAction_ = TopBarActionId::None;
    int calendarViewYear_ = 2026;
    int calendarViewMonth_ = 11;
    TopBarPopupLayout popupLayout_{};
};

} // namespace stagedeck::core
