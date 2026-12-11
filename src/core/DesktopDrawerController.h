#pragma once

#include "common/LayoutTokens.h"
#include "common/MotionTokens.h"
#include "common/Types.h"
#include "core/Animator.h"
#include "core/ViscousSpring.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace stagedeck::core {

struct DesktopDrawerItem {
    std::wstring id;          // Normalized shell/filesystem key
    std::wstring displayName; // Localized Explorer display name
    std::wstring parsingPath; // Filesystem path or shell::{GUID}
    bool isFolder = false;
    bool isShortcut = false;
    bool isRecycleBin = false;
};

enum class DrawerAnimState : int {
    Hidden = 0,
    Opening = 1,
    Open = 2,
    Closing = 3,
};

enum class DrawerActionId : int {
    None = 0,
    OpenItem = 1,
    OpenDesktopFolder = 2,
    RefreshItems = 3,
    CollapseDrawer = 4,
    RevealFromPill = 5,
};

enum class DrawerButtonHit : int {
    None = 0,
    Grabber = 1,
    OpenFolder = 2,
    Refresh = 3,
    Collapse = 4,
};

struct DrawerConfig {
    bool autoShowOnEmptyStage = true;
    float cornerRadiusDip = 34.0f;     // Large Apple-style continuous corner
    float cornerSmoothRatio = 1.65f;   // Gentle curvature lead-in (~56 DIP run-in)
    float cornerExponent = 3.8f;       // Smooth continuous superellipse exponent
    float bottomMarginDip = 18.0f;
    float sideMarginDip = 56.0f;
    float maxSheetWidthDip = 880.0f;   // Balanced 7-column layout at 1920@150%
    float horizontalPadDip = 28.0f;    // Safely clears corner curvature slope on both sides
    float headerHeightDip = 54.0f;
    float bottomPadDip = 18.0f;
    float tileWidthDip = 100.0f;
    float tileHeightDip = 96.0f;
    float tileGapX = 12.0f;
    float tileGapY = 12.0f;
    int maxVisibleRows = 3;
    float openDurationMs = 360.0f;
    float closeDurationMs = 220.0f;
    float reducedMotionFadeMs = 120.0f;
    bool reducedMotion = false;
    float speedMultiplier = 1.0f;
};

struct DrawerTileVisual {
    int itemIndex = -1;
    RectF tileRectLocal{};
    float hoverScale = 1.0f;
    float hoverAlpha = 0.0f;
    float liftProgress = 0.0f;
    float pressProgress = 0.0f;
    bool hovered = false;
    bool isDragged = false;
    bool isSettling = false;
};

struct DrawerDragEndResult {
    bool wasDragging = false;
    bool committed = false;
    int fromIndex = -1;
    int toIndex = -1;
};

struct DrawerButtonRects {
    RectF grabberPill{};
    RectF titleRect{};
    RectF badgeRect{};
    RectF openFolderBtn{};
    RectF refreshBtn{};
    RectF collapseBtn{};
};

struct DrawerVisualSnapshot {
    DrawerAnimState state = DrawerAnimState::Hidden;
    bool sheetVisible = false;
    bool pillVisible = false;
    bool stageEmptyActive = false;
    bool dismissedManually = false;
    float progress = 0.0f;
    float translateY = 0.0f;
    float scaleX = 1.0f;
    float scaleY = 1.0f;
    float archPx = 0.0f;         // Viscous liquid meniscus dome/drag deformation
    float fluidEnergy = 0.0f;    // Dynamic capillary surface wave magnitude [0..1]
    float phaseTimeSec = 0.0f;
    float opacity = 0.0f;
    float pillOpacity = 0.0f;
    float cornerRadiusPx = 51.0f;
    float dpiScale = 1.0f;
    RectF cardRectScreen{};
    RectF pillRectScreen{};
    RectF gridViewportLocal{};
    DrawerButtonRects buttons{};
    float cursorLocalX = -9999.0f;
    float cursorLocalY = -9999.0f;
    float cursorGlintAlpha = 0.0f;
    float scrollOffsetPx = 0.0f;
    float maxScrollPx = 0.0f;
    int columns = 6;
    int totalRows = 0;
    DrawerButtonHit hoveredButton = DrawerButtonHit::None;
    int hoveredTileIndex = -1;
    bool dragActive = false;
    int dragFromIndex = -1;
    int dragTargetIndex = -1;
    int settlingTileIndex = -1;
    float dragLiftProgress = 0.0f;
    RectF dragPlaceholderRectLocal{};
    std::vector<DrawerTileVisual> tiles;
};

struct DrawerClickResult {
    bool handled = false;
    DrawerActionId action = DrawerActionId::None;
    int itemIndex = -1;
};

// Pure QPC-driven controller + coupled viscous fluid springs + aligned Apple sheet geometry.
class DesktopDrawerController {
public:
    DesktopDrawerController() = default;

    void setConfig(const DrawerConfig& cfg, const RectF& monitorRectPx, const RectF& workAreaPx, float dpiScale);
    const DrawerConfig& config() const noexcept { return cfg_; }

    void setItems(std::vector<DesktopDrawerItem> items);
    const std::vector<DesktopDrawerItem>& items() const noexcept { return items_; }

    void onStageEmptyChanged(bool emptyDesktopNoPopup, double nowMs);
    void setFullscreenHidden(bool hidden, double nowMs);
    bool isFullscreenHidden() const noexcept { return fullscreenHidden_; }
    void dismissManually(double nowMs);
    void revealFromBottom(double nowMs);

    bool tick(double nowMs);
    bool isAnimating() const noexcept;

    bool isExpandedOrAnimating() const noexcept;
    bool isPillShown() const noexcept;

    void onCursorMoveLocal(float localX, float localY, double nowMs);
    void clearHover(double nowMs);
    DrawerClickResult onMouseClickLocal(float localX, float localY, double nowMs);
    bool onWheel(float deltaNotches, double nowMs);

    // iOS-style long-press / drag tile reordering inside the desktop drawer grid.
    int hitTestTileAtLocal(float localX, float localY) const noexcept;
    void setPressedTile(int itemIndex, double nowMs);
    bool beginTileDrag(int itemIndex, float localX, float localY, double nowMs);
    bool updateTileDragLocal(float localX, float localY, double nowMs);
    DrawerDragEndResult endTileDrag(double nowMs, bool cancelled = false);
    bool isTileDragging() const noexcept { return dragActive_; }
    bool isTileMotionActive() const noexcept;
    int dragTargetIndex() const noexcept { return dragTargetIndex_; }

    DrawerVisualSnapshot buildSnapshot() const;

    RectF cardRectScreen() const noexcept { return cardRectScreen_; }
    RectF pillRectScreen() const noexcept { return pillRectScreen_; }
    bool dismissedInCurrentEmpty() const noexcept { return dismissedInCurrentEmpty_; }
    bool stageEmptyActive() const noexcept { return stageEmptyActive_; }
    int hoveredTileIndex() const noexcept { return hoveredTileIndex_; }
    DrawerButtonHit hoveredButton() const noexcept { return hoveredButton_; }
    bool isPillAnimating() const noexcept { return pillAnim_.isActive(); }

private:
    void rebuildGeometry();
    void syncSpringClock(double nowMs) noexcept;
    void startOpen(double nowMs);
    void startClose(double nowMs);
    DrawerButtonHit hitTestButtonLocal(float lx, float ly) const noexcept;
    int hitTestTileLocal(float lx, float ly) const noexcept;
    std::pair<float, float> slotContentPos(int slotIdx) const noexcept;
    static int visualSlotForItem(int itemIdx, int dragFromIdx, int dragTargetIdx) noexcept;
    RectF computeDraggedTileRectLocal() const noexcept;
    void recomputeDragTarget(double nowMs);
    void animateTilesToVisualSlots(double nowMs);
    void snapAllTilePositionsToHome();

    DrawerConfig cfg_{};
    RectF monitorRect_{ 0.0f, 0.0f, 1920.0f, 1080.0f };
    RectF workArea_{ 0.0f, 0.0f, 1920.0f, 1040.0f };
    float dpiScale_ = 1.0f;

    std::vector<DesktopDrawerItem> items_;

    DrawerAnimState state_ = DrawerAnimState::Hidden;
    bool fullscreenHidden_ = false;
    bool stageEmptyActive_ = false;
    bool dismissedInCurrentEmpty_ = false;
    double lastTickMs_ = -1.0;
    double elapsedSec_ = 0.0;

    // Coupled fluid springs create liquid meniscus lag and viscous stretch/squash elasticity
    ViscousSpring openSpring_{};
    ViscousSpring meniscusSpring_{};
    AnimatedScalar reducedFadeAnim_{ 0.0f };
    AnimatedScalar pillAnim_{ 0.0f };
    AnimatedScalar scrollAnim_{ 0.0f };
    AnimatedScalar cursorGlintAnim_{ 0.0f };
    float scrollTargetPx_ = 0.0f;

    float cursorLocalX_ = -9999.0f;
    float cursorLocalY_ = -9999.0f;
    bool cursorInside_ = false;

    RectF cardRectScreen_{};
    RectF pillRectScreen_{};
    RectF gridViewportLocal_{};
    DrawerButtonRects buttons_{};
    int columns_ = 6;
    int totalRows_ = 0;
    float maxScrollPx_ = 0.0f;

    DrawerButtonHit hoveredButton_ = DrawerButtonHit::None;
    int hoveredTileIndex_ = -1;
    std::vector<AnimatedScalar> hoverAnims_;
    std::vector<AnimatedScalar> tilePosX_;
    std::vector<AnimatedScalar> tilePosY_;

    int pressedTileIndex_ = -1;
    AnimatedScalar pressAnim_{ 0.0f };

    bool dragActive_ = false;
    int dragFromIndex_ = -1;
    int dragTargetIndex_ = -1;
    int settlingTileIndex_ = -1;
    float dragGrabOffsetX_ = 0.0f;
    float dragGrabOffsetY_ = 0.0f;
    float dragCursorX_ = 0.0f;
    float dragCursorY_ = 0.0f;
    AnimatedScalar dragLiftAnim_{ 0.0f };
};

} // namespace stagedeck::core
