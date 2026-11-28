#pragma once

#include "common/LayoutTokens.h"
#include "common/MotionTokens.h"
#include "common/Types.h"
#include "core/Animator.h"
#include "core/SlotLayout.h"

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace stagedeck::core {

enum class StripDisplayMode : uint8_t {
    AutoHide = 0,     // Default: edge reveal, leave tilt -> hold -> slide out (Section 5)
    AlwaysVisible,    // Always shown flat on left edge
    DesktopOnly,      // Reserved for Stage 7 settings
    HotkeyOnly,       // Reserved for Stage 7 settings
};

enum class StripAnimState : uint8_t {
    Hidden = 0,
    SlidingIn,
    ShownFlat,
    Tilting,
    ShownTilted,
    SlidingOut,
    DragShown,
};

struct StripControllerConfig {
    StripDisplayMode mode = StripDisplayMode::AutoHide;
    bool reducedMotion = false;
    layout::LayoutTokens layout = layout::kDefaultLayout;
    motion::MotionTokens motion = motion::kDefaultMotion;
};

struct StripCardVisualState {
    GroupId groupId = 0;
    int groupIndex = 0;
    float relativeSlot = 0.0f; // groupIndex - scrollPos (can be fractional or slightly outside [0, visibleCount-1])
    RectF slotBox{};           // Unscaled, unslid slot box in physical pixels
    float hoverScale = 1.0f;   // 1.0 .. 1.14
    float tilt = 0.0f;         // 0.0 (flat) .. 1.0 (36 deg shared-camera tilt)
    float slideX = 0.0f;       // Horizontal offset in physical pixels (<= 0 during slide)
    float opacity = 1.0f;      // [0, 1], includes scroll-edge fade and reduced-motion fade
    bool hovered = false;
};

// Pure C++20 Phase 3 strip state machine & animation controller (zero Win32 dependency).
// Handles edge reveal, two-stage leave (tilt -> hold -> slide out), mid-flight reversal,
// independent per-card hover scaling, scroll accumulation, scroll-edge fading, and hover-lock.
class StripController {
public:
    explicit StripController(StripControllerConfig config = {});

    void setConfig(const StripControllerConfig& config, double nowMs);
    const StripControllerConfig& config() const noexcept { return config_; }

    void setDisplayMetrics(int screenHeightPx, float dpiScale, int screenWidthPx = 0);
    void setGroups(const std::vector<GroupId>& orderedGroupIds, double nowMs);

    // Pointer coordinates are relative to the primary monitor's top-left (physical pixels).
    void onPointerMove(float xPx, float yPx, double nowMs);
    // Positive deltaNotches scrolls downward (reveals later groups); negative scrolls upward.
    bool onWheel(int deltaNotches, double nowMs);
    bool setTargetScroll(int target, double nowMs, bool animate = true);

    // Advances animations and pending edge/hold timers to nowMs. Returns true if visual state changed.
    bool tick(double nowMs);

    // Direct state/reveal helpers (useful for DesktopOnly, HotkeyOnly mode, or deterministic tests).
    void revealNow(double nowMs);
    void forceHidden();
    void setDesktopVisibleContext(bool desktopOrEmptyStage, double nowMs);
    void setFullscreenHidden(bool hidden, double nowMs);
    bool isFullscreenHidden() const noexcept { return fullscreenHidden_; }
    bool toggleHotkeyReveal(double nowMs);

    // Phase 5 window-drag hooks (Section 5.1, 6, 8.1, 8.2):
    void onDragEnterStripZone(float xPx, float yPx, double nowMs);
    void onDragMove(float xPx, float yPx, double nowMs);
    void onDragEnd(float xPx, float yPx, double nowMs);

    StripAnimState state() const noexcept { return state_; }
    bool isVisible() const noexcept;
    bool isAnimating() const noexcept;
    // Returns remaining milliseconds until a pending delay timer fires, or -1.0 if none.
    double nextTimerDelayMs(double nowMs) const noexcept;

    float slideX() const noexcept { return slideXAnim_.value(); }
    float tilt() const noexcept { return tiltAnim_.value(); }
    float scrollPos() const noexcept { return scrollAnim_.value(); }
    int targetScroll() const noexcept { return targetScroll_; }
    int maxScroll() const noexcept;
    GroupId hoveredGroupId() const noexcept { return hoveredGroupId_; }
    bool isHoverLockedByScroll() const noexcept { return hoverLockedByScroll_; }
    float stripOpacity() const noexcept { return fadeAnim_.value(); }
    const SlotGeometry& slotGeometry() const noexcept { return geometry_; }

    float flatSlideDistancePx() const noexcept;
    float tiltedSlideDistancePx() const noexcept;

    // Builds the current frame's visible card states (including edge-fading neighbor cards during scroll).
    // Returned in back-to-front draw order (hovered/scaled cards drawn above adjacent cards).
    std::vector<StripCardVisualState> buildVisualStates() const;

private:
    void recomputeGeometry(bool snapScroll = true);
    void updateHoverFromCursor(double nowMs);
    void clearHover(double nowMs);
    void startSlidingIn(double nowMs);
    void reverseToShownFlat(double nowMs);
    void enterTilting(double nowMs);
    void startSlidingOutFlat(double nowMs);
    bool isRightSide() const noexcept { return config_.layout.rightSide && screenWidthPx_ > 0; }
    float signedSlideSign() const noexcept { return isRightSide() ? 1.0f : -1.0f; }
    float edgeDistancePx(float xPx) const noexcept;
    bool inStripZoneEnter(float xPx) const noexcept;
    bool inStripZoneStay(float xPx) const noexcept;
    bool atLeftEdge(float xPx) const noexcept;

    StripControllerConfig config_{};
    int screenWidthPx_ = 0;
    int screenHeightPx_ = 2160;
    float dpiScale_ = 1.5f;
    SlotGeometry geometry_{};
    bool desktopContextActive_ = false;
    bool fullscreenHidden_ = false;
    bool hotkeyRevealed_ = false;

    std::vector<GroupId> groups_;
    StripAnimState state_ = StripAnimState::Hidden;

    AnimatedScalar slideXAnim_{ 0.0f };
    AnimatedScalar tiltAnim_{ 0.0f };
    AnimatedScalar scrollAnim_{ 0.0f };
    AnimatedScalar fadeAnim_{ 0.0f };
    std::unordered_map<GroupId, AnimatedScalar> hoverAnims_;

    int targetScroll_ = 0;
    GroupId hoveredGroupId_ = 0;
    bool hoverLockedByScroll_ = false;

    float cursorX_ = 1000.0f;
    float cursorY_ = 1000.0f;
    bool hasCursor_ = false;

    bool edgeTimerActive_ = false;
    double edgeTriggerAtMs_ = 0.0;
    bool leaveHoldActive_ = false;
    double leaveHoldUntilMs_ = 0.0;
};

} // namespace stagedeck::core
