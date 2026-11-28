#pragma once

#include "common/Types.h"
#include "core/Animator.h"
#include "core/DesktopDrawerController.h"
#include "core/ViscousSpring.h"

#include <string>
#include <vector>

namespace stagedeck::core {

enum class RightPillHit : int {
    None = 0,
    WeChat = 1,
    Folder = 2,
    Shortcut = 3,
};

struct RightPinnedShortcut {
    std::wstring id;          // Normalized lowercase exe path
    std::wstring displayName; // Friendly display label
    std::wstring exePath;     // Executable launch path
};

struct RightPillClickResult {
    RightPillHit hit = RightPillHit::None;
    int shortcutIndex = -1;
};

enum class RightFolderAnimState : int {
    Hidden = 0,
    Opening = 1,
    Open = 2,
    Closing = 3,
};

enum class RightWeChatAnimState : int {
    Collapsed = 0,
    Expanding = 1,
    Expanded = 2,
    Collapsing = 3,
};

enum class RightFolderAction : int {
    None = 0,
    CopyItem = 1,
    OpenItem = 2,
    OpenExplorer = 3,
    Refresh = 4,
    Collapse = 5,
};

struct RightDockConfig {
    bool enabled = true;
    std::wstring folderTitle = L"隔空传送";
    float rightEdgeMarginDip = 12.0f;
    float pillWidthDip = 62.0f;
    float pillHeightDip = 148.0f;
    float pillCornerRadiusDip = 26.0f;
    float panelGapDip = 10.0f;

    float folderWidthDip = 356.0f;
    float folderCornerRadiusDip = 34.0f;
    float folderSmoothRatio = 1.65f;
    float folderExponent = 3.8f;
    float folderPadDip = 20.0f;
    float folderHeaderDip = 52.0f;
    float tileWidthDip = 98.0f;
    float tileHeightDip = 98.0f;
    float tileGapX = 10.0f;
    float tileGapY = 12.0f;

    float wechatMinWidthDip = 360.0f;
    float wechatMaxWidthDip = 460.0f;
    float wechatWidthFraction = 0.34f;
    bool reducedMotion = false;
    float speedMultiplier = 1.0f;
};

struct RightFolderButtonRects {
    RectF grabberPill{};
    RectF titleRect{};
    RectF badgeRect{};
    RectF openFolderBtn{};
    RectF refreshBtn{};
    RectF collapseBtn{};
};

struct RightDockSnapshot {
    // Persistent vertical floating dock on the right screen margin (live transparent)
    RectF pillBarRectScreen{};
    RectF wechatBtnLocal{};
    RectF folderBtnLocal{};
    std::vector<RightPinnedShortcut> shortcuts;
    std::vector<RectF> shortcutBtnsLocal;
    std::vector<float> shortcutBtnHovers;
    RectF dropSlotRectLocal{};
    RightPillHit hoveredPill = RightPillHit::None;
    int hoveredShortcutIndex = -1;
    float wechatBtnHover = 0.0f;
    float folderBtnHover = 0.0f;
    bool dragDropHovered = false;
    float dragDropHighlightAlpha = 0.0f;
    bool wechatRunning = false;
    bool wechatHoveredPreview = false;
    bool fullscreenHidden = false;

    // Right-edge Liquid Glass folder sheet (matches bottom drawer optical glass + lateral viscous bulge)
    RightFolderAnimState folderState = RightFolderAnimState::Hidden;
    bool folderVisible = false;
    float folderProgress = 0.0f;
    float folderTranslateX = 0.0f;   // Slides in cleanly from right edge (+ = rightward off-edge)
    float folderScaleX = 1.0f;
    float folderScaleY = 1.0f;
    float folderArchPx = 0.0f;       // Viscous fluid meniscus bow leftward while opening
    float folderFluidEnergy = 0.0f;
    float folderOpacity = 0.0f;
    float folderCornerRadPx = 51.0f;
    RectF folderRectScreen{};
    RectF folderViewportLocal{};
    RightFolderButtonRects folderButtons{};
    DrawerButtonHit hoveredFolderBtn = DrawerButtonHit::None;
    int hoveredTileIndex = -1;
    float scrollOffsetPx = 0.0f;
    float maxScrollPx = 0.0f;
    int columns = 3;
    int totalRows = 1;
    float cursorLocalX = -9999.0f;
    float cursorLocalY = -9999.0f;
    float cursorGlintAlpha = 0.0f;
    float toastAlpha = 0.0f;
    std::wstring toastText;
    std::vector<DrawerTileVisual> tiles;

    // Right-edge WeChat zoom animation (smooth scale-up from right dock pill into docked column)
    RightWeChatAnimState wechatState = RightWeChatAnimState::Collapsed;
    bool wechatZoomLayerVisible = false;
    bool wechatWindowShouldShow = false;
    float wechatZoomProgress = 0.0f; // [0..1+] elastic scale from collapsed pill to right dock rect
    float wechatOpacity = 0.0f;
    RectF wechatStartRectScreen{};
    RectF wechatDockRectScreen{};
    RectF wechatCurrentRectScreen{};

    float phaseTimeSec = 0.0f;
    float dpiScale = 1.0f;
};

struct RightFolderClickResult {
    bool handled = false;
    RightFolderAction action = RightFolderAction::None;
    int itemIndex = -1;
};

// Pure QPC-driven controller for the right-edge "WeChat + AirDrop Folder" Liquid Glass quick dock.
// Keeps both controls independently anchored on the right edge without covering or stowing the center Agent window.
class RightDockController {
public:
    RightDockController() = default;

    void setConfig(const RightDockConfig& cfg, const RectF& monitorRectPx, const RectF& workAreaPx, float dpiScale);
    const RightDockConfig& config() const noexcept { return cfg_; }

    void setFolderItems(std::vector<DesktopDrawerItem> items);
    const std::vector<DesktopDrawerItem>& folderItems() const noexcept { return items_; }
    void setWeChatRunning(bool running) noexcept { wechatRunning_ = running; }

    void setPinnedShortcuts(std::vector<RightPinnedShortcut> shortcuts);
    const std::vector<RightPinnedShortcut>& pinnedShortcuts() const noexcept { return shortcuts_; }
    bool addOrPromoteShortcut(RightPinnedShortcut shortcut);
    bool removeShortcutAt(size_t index);
    void setDragDropHover(bool hovering, double nowMs);
    void setFullscreenHidden(bool hidden, double nowMs);
    bool isFullscreenHidden() const noexcept { return fullscreenHidden_; }
    bool isScreenPointInDropZone(float screenX, float screenY) const noexcept;

    void toggleFolder(double nowMs);
    void setFolderOpen(bool open, double nowMs);

    void toggleWeChat(double nowMs);
    void setWeChatOpen(bool open, double nowMs);
    void markWeChatLiveWindowReady(bool ready) noexcept;

    bool tick(double nowMs);
    bool isAnimating() const noexcept;
    double nextTimerDelayMs(double nowMs) const noexcept;
    bool isPillAnimating() const noexcept;
    bool isFolderVisibleOrAnimating() const noexcept;
    bool isWeChatExpandedOrAnimating() const noexcept;
    bool isAnyExpandedOrAnimating() const noexcept;
    bool wechatRunning() const noexcept { return wechatRunning_; }
    RightPillHit hoveredPill() const noexcept { return hoveredPill_; }
    int hoveredShortcutIndex() const noexcept { return hoveredShortcutIndex_; }
    int hoveredTileIndex() const noexcept { return hoveredTileIndex_; }
    DrawerButtonHit hoveredFolderButton() const noexcept { return hoveredFolderBtn_; }

    // Pill bar pointer interaction
    void onPillHoverLocal(float lx, float ly, double nowMs);
    void clearPillHover(double nowMs);
    RightPillHit onPillClickLocal(float lx, float ly, double nowMs);
    RightPillClickResult onPillClickDetailLocal(float lx, float ly, double nowMs);

    // Folder sheet pointer interaction
    void onFolderHoverLocal(float lx, float ly, double nowMs);
    void clearFolderHover(double nowMs);
    int hitTestFolderTileLocal(float lx, float ly) const noexcept;
    RightFolderClickResult onFolderClickLocal(float lx, float ly, bool doubleClick, double nowMs);
    bool onFolderWheel(float deltaNotches, double nowMs);
    void triggerCopyToast(std::wstring text, double nowMs);

    RightDockSnapshot buildSnapshot() const;

    RectF pillBarRectScreen() const noexcept { return pillBarRectScreen_; }
    RectF folderRectScreen() const noexcept { return folderRectScreen_; }
    RectF wechatDockRectScreen() const noexcept { return wechatDockRectScreen_; }

private:
    void rebuildGeometry();
    void syncSpringClock(double nowMs) noexcept;
    float folderGridStartX() const noexcept;
    void startFolderOpen(double nowMs);
    void startFolderClose(double nowMs);
    void startWeChatExpand(double nowMs);
    void startWeChatCollapse(double nowMs);

    RightPillClickResult hitTestPillLocal(float lx, float ly) const noexcept;
    DrawerButtonHit hitTestFolderButtonLocal(float lx, float ly) const noexcept;

    RightDockConfig cfg_{};
    RectF monitorRect_{ 0.0f, 0.0f, 1920.0f, 1080.0f };
    RectF workArea_{ 0.0f, 0.0f, 1920.0f, 1040.0f };
    float dpiScale_ = 1.0f;

    std::vector<DesktopDrawerItem> items_;
    std::vector<RightPinnedShortcut> shortcuts_;
    bool wechatRunning_ = false;
    bool wechatLiveReady_ = false;
    bool wechatWasExpandedBeforeFullscreen_ = false;
    bool fullscreenHidden_ = false;
    bool dragDropHovered_ = false;

    RightFolderAnimState folderState_ = RightFolderAnimState::Hidden;
    ViscousSpring folderSpring_{};
    ViscousSpring folderMeniscus_{};
    AnimatedScalar folderReducedFade_{ 0.0f };

    RightWeChatAnimState wechatState_ = RightWeChatAnimState::Collapsed;
    ViscousSpring wechatZoomSpring_{};
    AnimatedScalar wechatReducedFade_{ 0.0f };

    AnimatedScalar wechatPillHoverAnim_{ 0.0f };
    AnimatedScalar folderPillHoverAnim_{ 0.0f };
    AnimatedScalar dragDropHighlightAnim_{ 0.0f };
    std::vector<AnimatedScalar> shortcutHoverAnims_;
    AnimatedScalar scrollAnim_{ 0.0f };
    AnimatedScalar cursorGlintAnim_{ 0.0f };
    AnimatedScalar toastAnim_{ 0.0f };
    double toastHideAtMs_ = -1.0;
    std::wstring toastText_;

    double lastTickMs_ = -1.0;
    double elapsedSec_ = 0.0;
    float scrollTargetPx_ = 0.0f;
    float cursorLocalX_ = -9999.0f;
    float cursorLocalY_ = -9999.0f;
    bool cursorInsideFolder_ = false;

    RectF pillBarRectScreen_{};
    RectF wechatBtnLocal_{};
    RectF folderBtnLocal_{};
    std::vector<RectF> shortcutBtnsLocal_;
    RectF dropSlotRectLocal_{};
    RectF folderRectScreen_{};
    RectF folderViewportLocal_{};
    RightFolderButtonRects folderButtons_{};
    RectF wechatStartRectScreen_{};
    RectF wechatDockRectScreen_{};

    int columns_ = 3;
    int totalRows_ = 1;
    float maxScrollPx_ = 0.0f;
    RightPillHit hoveredPill_ = RightPillHit::None;
    int hoveredShortcutIndex_ = -1;
    DrawerButtonHit hoveredFolderBtn_ = DrawerButtonHit::None;
    int hoveredTileIndex_ = -1;
    std::vector<AnimatedScalar> tileHoverAnims_;
};

} // namespace stagedeck::core
