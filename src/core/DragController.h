#pragma once

#include "common/LayoutTokens.h"
#include "common/MotionTokens.h"
#include "common/Types.h"
#include "core/Animator.h"
#include "core/FlightController.h"

#include <cstdint>
#include <optional>

namespace stagedeck::core {

enum class DragPhase : uint8_t {
    Idle = 0,
    DraggingOutside,
    DraggingInZone,
    MergingHold,
    FlyingToNewSlot0,
    CancellingToOrigin,
};

enum class DragDropAction : uint8_t {
    None = 0,
    MergeIntoCard,
    InsertNewCardAtSlot0,
    MoveWindowOutside,
    Cancelled,
};

struct DragControllerConfig {
    layout::LayoutTokens layout = layout::kDefaultLayout;
    motion::MotionTokens motion = motion::kDefaultMotion;
    float dpiScale = 1.5f;
    int screenWidthPx = 0;
    int screenHeightPx = 0;
    bool reducedMotion = false;
    bool smoothGapInsert = false;
};

struct DragStartSpec {
    WindowId hwnd = 0;
    GroupId sourceGroupId = 0;
    RectF startWindowRect{};
    float startCornerRadius = 12.0f;
    float grabCursorX = 0.0f;
    float grabCursorY = 0.0f;
    RectF stdCardRect{}; // Standard single-window card size in slot 0 (<= 347x217 at 150% DPI)
    float cardCornerRadius = 16.0f;
    bool isTranslucent = false;
    bool isUlw = false;
    bool hasDwmShadow = true;
    float contentOpacity = 1.0f;
    bool hasColorKey = false;
    uint32_t colorKeyRgb = 0;
};

struct DragDropDecision {
    DragDropAction action = DragDropAction::None;
    WindowId hwnd = 0;
    GroupId targetGroupId = 0;
    RectF finalWindowRect{};
    RectF preDragWindowRect{};
    int targetInsertIndex = 0;
};

struct DragTickEvents {
    bool visualChanged = false;
    bool mergeIconReady = false;
    GroupId mergeTargetGroupId = 0;
    bool mergeGhostFinished = false;
    bool newCardLandedAtSlot0 = false;
    WindowId landedWindowId = 0;
    bool cancelRestoredToOrigin = false;
};

// Pure C++20 Phase 5 drag-shrink / merge / new-card-fly / cancel controller (zero Win32 dependency).
class DragController {
public:
    explicit DragController(DragControllerConfig config = {});

    void setConfig(const DragControllerConfig& config) noexcept;
    const DragControllerConfig& config() const noexcept { return config_; }

    void beginDrag(const DragStartSpec& spec, double nowMs);
    void updateDragMove(
        float cursorX,
        float cursorY,
        std::optional<GroupId> hoveredCardGroup,
        double nowMs);

    DragDropDecision endDrag(
        float cursorX,
        float cursorY,
        std::optional<GroupId> hoveredCardGroup,
        const RectF& slot0CardRect,
        float slot0Tilt,
        double nowMs,
        float slot0SlideX = 0.0f);

    void retargetNewCardSlot0(
        const RectF& slot0CardRect,
        float slot0Tilt,
        float slot0SlideX,
        double nowMs);

    DragDropDecision cancelDrag(double nowMs);
    bool onWindowRemoved(WindowId hwnd) noexcept;
    void clear() noexcept;

    DragTickEvents tick(double nowMs);

    DragPhase phase() const noexcept { return phase_; }
    bool active() const noexcept { return phase_ != DragPhase::Idle; }
    bool isDragging() const noexcept {
        return phase_ == DragPhase::DraggingOutside || phase_ == DragPhase::DraggingInZone;
    }
    bool inStripZone() const noexcept { return inStripZone_; }
    bool everEnteredStripZone() const noexcept { return everEnteredStripZone_; }

    WindowId draggedWindow() const noexcept { return spec_.hwnd; }
    const DragStartSpec& startSpec() const noexcept { return spec_; }
    float anchorRatioX() const noexcept { return anchorU_; }
    float anchorRatioY() const noexcept { return anchorV_; }
    float shrinkProgress() const noexcept { return shrinkAnim_.value(); }
    std::optional<GroupId> hoveredCardGroup() const noexcept { return hoveredCardGroup_; }
    GroupId mergeTargetGroup() const noexcept { return mergeTargetGroup_; }
    bool isMergeIconHidden() const noexcept {
        return phase_ == DragPhase::MergingHold && !mergeIconRevealed_;
    }

    RectF currentDragRect() const noexcept;
    float currentTilt() const noexcept;
    float currentRadius() const noexcept;

    std::optional<FlightRenderItem> buildRenderItem() const noexcept;

    bool inStripZoneEnter(float xPx) const noexcept;
    bool inStripZoneStay(float xPx) const noexcept;
    bool inStripZoneY(float yPx) const noexcept;
    static int computeGapInsertIndex(
        float cursorYLocalPx, float top0Px, float pitchPx, int groupCount, int scrollIndex) noexcept;

private:
    DragControllerConfig config_{};
    DragPhase phase_ = DragPhase::Idle;
    DragStartSpec spec_{};

    float anchorU_ = 0.5f;
    float anchorV_ = 0.05f;
    float cursorX_ = 0.0f;
    float cursorY_ = 0.0f;
    bool inStripZone_ = false;
    bool everEnteredStripZone_ = false;
    std::optional<GroupId> hoveredCardGroup_;

    AnimatedScalar shrinkAnim_{ 0.0f }; // 0.0 = full window size, 1.0 = card size

    // Post-drop / cancel flight scalars
    AnimatedScalar flyLeft_{ 0.0f };
    AnimatedScalar flyTop_{ 0.0f };
    AnimatedScalar flyWidth_{ 0.0f };
    AnimatedScalar flyHeight_{ 0.0f };
    AnimatedScalar flyTilt_{ 0.0f };
    AnimatedScalar flyRadius_{ 0.0f };
    AnimatedScalar flySlideX_{ 0.0f };
    double newCardStartMs_ = 0.0;
    double newCardDurationMs_ = 270.0;
    RectF newCardTargetRect_{};
    float newCardTargetTilt_ = 0.0f;
    float newCardTargetSlideX_ = 0.0f;

    // Merge 3-step timers (0 ms new layer, +33 ms new icon, +140 ms ghost removal)
    GroupId mergeTargetGroup_ = 0;
    double mergeStartMs_ = 0.0;
    double mergeElapsedMs_ = 0.0;
    bool mergeIconRevealed_ = false;
    RectF mergeGhostRect_{};
    float mergeGhostRadius_ = 16.0f;
};

} // namespace stagedeck::core
