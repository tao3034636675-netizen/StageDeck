#include "core/StripController.h"

#include <algorithm>
#include <cmath>

namespace stagedeck::core {

namespace {

constexpr float kPi = 3.14159265358979323846f;

} // namespace

StripController::StripController(StripControllerConfig config)
    : config_(config) {
    recomputeGeometry();
    if (config_.mode == StripDisplayMode::AlwaysVisible) {
        state_ = StripAnimState::ShownFlat;
        slideXAnim_.snap(0.0f);
        tiltAnim_.snap(0.0f);
        fadeAnim_.snap(1.0f);
    } else {
        state_ = StripAnimState::Hidden;
        slideXAnim_.snap(signedSlideSign() * flatSlideDistancePx());
        tiltAnim_.snap(0.0f);
        fadeAnim_.snap(0.0f);
    }
}

void StripController::setConfig(const StripControllerConfig& config, double nowMs) {
    const bool modeChanged = (config.mode != config_.mode);
    const bool reducedChanged = (config.reducedMotion != config_.reducedMotion);
    const bool sideChanged = (config.layout.rightSide != config_.layout.rightSide);
    config_ = config;
    recomputeGeometry();

    if (modeChanged || sideChanged) {
        if (fullscreenHidden_) {
            forceHidden();
        } else if (config_.mode == StripDisplayMode::AlwaysVisible) {
            edgeTimerActive_ = false;
            leaveHoldActive_ = false;
            state_ = StripAnimState::ShownFlat;
            slideXAnim_.snap(0.0f);
            tiltAnim_.snap(0.0f);
            fadeAnim_.snap(1.0f);
        } else if (config_.mode == StripDisplayMode::DesktopOnly) {
            if (desktopContextActive_) {
                if (state_ == StripAnimState::Hidden || state_ == StripAnimState::SlidingOut) {
                    startSlidingIn(nowMs);
                } else {
                    reverseToShownFlat(nowMs);
                }
            } else {
                startSlidingOutFlat(nowMs);
            }
        } else if (config_.mode == StripDisplayMode::HotkeyOnly) {
            hotkeyRevealed_ = false;
            startSlidingOutFlat(nowMs);
        } else if (config_.mode == StripDisplayMode::AutoHide) {
            if (state_ == StripAnimState::ShownFlat) {
                if (hasCursor_ && !inStripZoneStay(cursorX_)) {
                    enterTilting(nowMs);
                }
            } else if (state_ == StripAnimState::Hidden && !config_.reducedMotion) {
                slideXAnim_.snap(signedSlideSign() * flatSlideDistancePx());
            }
        }
    }
    if (reducedChanged && config_.reducedMotion) {
        tiltAnim_.snap(0.0f);
        slideXAnim_.snap(0.0f);
        if (state_ == StripAnimState::Tilting ||
            state_ == StripAnimState::ShownTilted ||
            state_ == StripAnimState::SlidingOut) {
            edgeTimerActive_ = false;
            leaveHoldActive_ = false;
            state_ = StripAnimState::Hidden;
            hoverAnims_.clear();
            hoveredGroupId_ = 0;
            hoverLockedByScroll_ = false;
            fadeAnim_.snap(0.0f);
        } else {
            fadeAnim_.snap(state_ == StripAnimState::Hidden ? 0.0f : 1.0f);
        }
    }
}

void StripController::setDisplayMetrics(int screenHeightPx, float dpiScale, int screenWidthPx) {
    screenWidthPx_ = std::max(0, screenWidthPx);
    screenHeightPx_ = std::max(1, screenHeightPx);
    dpiScale_ = (std::isfinite(dpiScale) && dpiScale > 0.0f) ? dpiScale : 1.0f;
    recomputeGeometry();
    if (state_ == StripAnimState::Hidden && !config_.reducedMotion) {
        slideXAnim_.snap(signedSlideSign() * flatSlideDistancePx());
    }
}

void StripController::recomputeGeometry(bool snapScroll) {
    geometry_ = computeSlotGeometry(
        screenHeightPx_, dpiScale_, static_cast<int>(groups_.size()), config_.layout, screenWidthPx_);
    if (snapScroll) {
        const int limit = maxScroll();
        if (targetScroll_ > limit) {
            targetScroll_ = limit;
            scrollAnim_.snap(static_cast<float>(targetScroll_));
        }
    }
}

int StripController::maxScroll() const noexcept {
    if (geometry_.visibleCount <= 0) return 0;
    return std::max(0, static_cast<int>(groups_.size()) - geometry_.visibleCount);
}

float StripController::flatSlideDistancePx() const noexcept {
    const float shadowPad = std::ceil(
        (config_.layout.cardShadowSpreadDip + std::abs(config_.layout.cardShadowOffsetYDip)) * dpiScale_);
    const float edgeInsetPx = std::round(config_.layout.cardLeftDip * dpiScale_);
    return edgeInsetPx + geometry_.cardMaxW + shadowPad;
}

float StripController::tiltedSlideDistancePx() const noexcept {
    const float shadowPad = std::ceil(
        (config_.layout.cardShadowSpreadDip + std::abs(config_.layout.cardShadowOffsetYDip)) * dpiScale_);
    const float edgeInsetPx = std::round(config_.layout.cardLeftDip * dpiScale_);
    const float angleRad = config_.layout.tiltAngleDeg * (kPi / 180.0f);
    const float distPx = config_.layout.perspectiveDistanceDip * dpiScale_;
    const float midY = static_cast<float>(screenHeightPx_) * 0.5f;
    const auto pt = layout::projectTiltPoint(geometry_.cardMaxW, midY, edgeInsetPx, midY, angleRad, distPx);
    return std::ceil(pt.x + shadowPad);
}

void StripController::setGroups(const std::vector<GroupId>& orderedGroupIds, double nowMs) {
    const int prevMax = maxScroll();
    groups_ = orderedGroupIds;
    auto hasGroup = [&](GroupId gid) noexcept {
        return std::find(groups_.begin(), groups_.end(), gid) != groups_.end();
    };

    for (auto it = hoverAnims_.begin(); it != hoverAnims_.end();) {
        if (!hasGroup(it->first)) {
            it = hoverAnims_.erase(it);
        } else {
            ++it;
        }
    }
    if (hoveredGroupId_ != 0 && !hasGroup(hoveredGroupId_)) {
        hoveredGroupId_ = 0;
        hoverLockedByScroll_ = false;
    }

    recomputeGeometry(false);
    const int nextMax = maxScroll();
    if (targetScroll_ > nextMax) {
        targetScroll_ = nextMax;
        scrollAnim_.animateTo(static_cast<float>(targetScroll_), nowMs, config_.motion.scroll, config_.motion.speedMultiplier, -1.0f, scrollAnim_.isActive());
    } else if (prevMax > 0 && nextMax == 0) {
        targetScroll_ = 0;
        scrollAnim_.snap(0.0f);
    }

    if ((state_ == StripAnimState::SlidingIn ||
         state_ == StripAnimState::ShownFlat ||
         state_ == StripAnimState::DragShown) &&
        !hoverLockedByScroll_ && hasCursor_) {
        updateHoverFromCursor(nowMs);
    }
}

float StripController::edgeDistancePx(float xPx) const noexcept {
    if (!std::isfinite(xPx) || xPx >= 29999.0f) return 1e9f;
    if (isRightSide()) {
        if (xPx >= static_cast<float>(screenWidthPx_)) return 1e9f;
        return static_cast<float>(screenWidthPx_ - 1) - xPx;
    }
    if (xPx < 0.0f) return 1e9f;
    return xPx;
}

bool StripController::inStripZoneEnter(float xPx) const noexcept {
    return edgeDistancePx(xPx) <= config_.layout.stripZoneWidthDip * dpiScale_;
}

bool StripController::inStripZoneStay(float xPx) const noexcept {
    return edgeDistancePx(xPx) <= (config_.layout.stripZoneWidthDip + config_.layout.stripHysteresisDip) * dpiScale_;
}

bool StripController::atLeftEdge(float xPx) const noexcept {
    // Section 5.2: active screen edge 0..1 px.
    return edgeDistancePx(xPx) <= 1.0f;
}

void StripController::startSlidingIn(double nowMs) {
    edgeTimerActive_ = false;
    leaveHoldActive_ = false;
    if (config_.reducedMotion) {
        state_ = StripAnimState::SlidingIn;
        slideXAnim_.snap(0.0f);
        tiltAnim_.snap(0.0f);
        const motion::MotionSpec fadeSpec{ config_.motion.reducedMotionFadeMs, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f };
        fadeAnim_.animateTo(1.0f, nowMs, fadeSpec, config_.motion.speedMultiplier);
        return;
    }
    state_ = StripAnimState::SlidingIn;
    tiltAnim_.snap(0.0f);
    fadeAnim_.snap(1.0f);
    slideXAnim_.snap(signedSlideSign() * flatSlideDistancePx());
    slideXAnim_.animateTo(0.0f, nowMs, config_.motion.slideIn, config_.motion.speedMultiplier);
}

void StripController::reverseToShownFlat(double nowMs) {
    edgeTimerActive_ = false;
    leaveHoldActive_ = false;
    if (config_.reducedMotion) {
        state_ = StripAnimState::SlidingIn;
        slideXAnim_.snap(0.0f);
        tiltAnim_.snap(0.0f);
        const motion::MotionSpec fadeSpec{ config_.motion.reducedMotionFadeMs, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f };
        fadeAnim_.animateTo(1.0f, nowMs, fadeSpec, config_.motion.speedMultiplier);
        return;
    }

    const bool needsSlide = std::fabs(slideXAnim_.value()) > 0.5f || slideXAnim_.isActive();
    state_ = needsSlide ? StripAnimState::SlidingIn : StripAnimState::ShownFlat;
    fadeAnim_.snap(1.0f);
    // Preserve C1 velocity from rest on tilt return (avoid cubic-bezier's 2.67 initial slope kick) and,
    // when reversing out of SlidingOut, stretch tilt recovery across half of slideIn so composite X turns once smoothly.
    const float tiltReturnDurMs = needsSlide
        ? std::max(config_.motion.tilt.durationMs, config_.motion.slideIn.durationMs * 0.5f)
        : -1.0f;
    tiltAnim_.animateTo(0.0f, nowMs, config_.motion.tilt, config_.motion.speedMultiplier, tiltReturnDurMs, true);
    if (needsSlide) {
        slideXAnim_.animateTo(0.0f, nowMs, config_.motion.slideIn, config_.motion.speedMultiplier, -1.0f, true);
    } else {
        slideXAnim_.snap(0.0f);
    }
}

void StripController::enterTilting(double nowMs) {
    edgeTimerActive_ = false;
    leaveHoldActive_ = false;
    clearHover(nowMs);

    if (config_.reducedMotion) {
        state_ = StripAnimState::SlidingOut;
        const motion::MotionSpec fadeSpec{ config_.motion.reducedMotionFadeMs, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f };
        fadeAnim_.animateTo(0.0f, nowMs, fadeSpec, config_.motion.speedMultiplier);
        return;
    }

    state_ = StripAnimState::Tilting;
    tiltAnim_.animateTo(1.0f, nowMs, config_.motion.tilt, config_.motion.speedMultiplier);
}

void StripController::clearHover(double nowMs) {
    hoverLockedByScroll_ = false;
    hoveredGroupId_ = 0;
    for (auto& [gid, anim] : hoverAnims_) {
        anim.animateTo(1.0f, nowMs, config_.motion.hover, config_.motion.speedMultiplier, -1.0f, anim.isActive());
    }
}

void StripController::updateHoverFromCursor(double nowMs) {
    if (state_ != StripAnimState::SlidingIn &&
        state_ != StripAnimState::ShownFlat &&
        state_ != StripAnimState::DragShown) {
        clearHover(nowMs);
        return;
    }
    if (state_ == StripAnimState::DragShown && !inStripZoneStay(cursorX_)) {
        clearHover(nowMs);
        return;
    }
    if (!hasCursor_ || groups_.empty() || geometry_.visibleCount <= 0) {
        clearHover(nowMs);
        return;
    }

    // Hit test against the current visual slot boxes (shifted by slideX and scrollPos).
    GroupId hitGroup = 0;
    const float curSlideX = slideXAnim_.value();
    const float curScroll = scrollAnim_.value();
    const int firstIdx = std::max(0, static_cast<int>(std::floor(curScroll)));
    const int lastIdx = std::min(static_cast<int>(groups_.size()) - 1,
        static_cast<int>(std::ceil(curScroll)) + geometry_.visibleCount - 1);

    for (int idx = firstIdx; idx <= lastIdx; ++idx) {
        const float relSlot = static_cast<float>(idx) - curScroll;
        const float overshoot = (relSlot < 0.0f) ? -relSlot : std::max(0.0f, relSlot - static_cast<float>(geometry_.visibleCount - 1));
        if (overshoot > 0.75f) continue;

        const float top = geometry_.top0 + geometry_.pitch * relSlot;
        const float effSlideX = (state_ == StripAnimState::DragShown) ? 0.0f : curSlideX;
        const float left = geometry_.leftPx + effSlideX;
        const float right = left + geometry_.cardMaxW;
        const float bottom = top + geometry_.cardMaxH;
        if (cursorX_ >= left && cursorX_ <= right && cursorY_ >= top && cursorY_ <= bottom) {
            hitGroup = groups_[static_cast<size_t>(idx)];
            break;
        }
    }

    if (hitGroup == hoveredGroupId_) return;
    hoveredGroupId_ = hitGroup;

    // Each card animates independently: newly hovered expands while previously hovered shrinks smoothly.
    if (hoveredGroupId_ != 0) {
        auto [it, inserted] = hoverAnims_.try_emplace(hoveredGroupId_, AnimatedScalar(1.0f));
        it->second.animateTo(config_.layout.hoverScale, nowMs, config_.motion.hover, config_.motion.speedMultiplier, -1.0f, it->second.isActive());
    }
    for (auto& [gid, anim] : hoverAnims_) {
        if (gid != hoveredGroupId_) {
            anim.animateTo(1.0f, nowMs, config_.motion.hover, config_.motion.speedMultiplier, -1.0f, anim.isActive());
        }
    }
}

void StripController::onPointerMove(float xPx, float yPx, double nowMs) {
    tick(nowMs);

    const bool moved = !hasCursor_ || std::fabs(xPx - cursorX_) > 0.5f || std::fabs(yPx - cursorY_) > 0.5f;
    cursorX_ = xPx;
    cursorY_ = yPx;
    hasCursor_ = true;

    if (fullscreenHidden_) {
        edgeTimerActive_ = false;
        return;
    }

    // Section 5.5: hover lock during scroll is released as soon as the mouse moves again.
    if (moved && hoverLockedByScroll_) {
        hoverLockedByScroll_ = false;
    }

    if (state_ == StripAnimState::DragShown) {
        if (!hoverLockedByScroll_) updateHoverFromCursor(nowMs);
        return;
    }

    if (config_.mode == StripDisplayMode::AlwaysVisible) {
        if (!hoverLockedByScroll_) updateHoverFromCursor(nowMs);
        return;
    }

    if (config_.mode != StripDisplayMode::AutoHide) {
        if (state_ == StripAnimState::SlidingIn || state_ == StripAnimState::ShownFlat) {
            if (!hoverLockedByScroll_) updateHoverFromCursor(nowMs);
        }
        return;
    }

    switch (state_) {
    case StripAnimState::Hidden:
        if (atLeftEdge(xPx)) {
            if (!edgeTimerActive_) {
                edgeTimerActive_ = true;
                edgeTriggerAtMs_ = nowMs + static_cast<double>(config_.motion.edgeTriggerDelayMs);
            }
            if (nowMs >= edgeTriggerAtMs_) {
                startSlidingIn(nowMs);
                updateHoverFromCursor(nowMs);
            }
        } else {
            edgeTimerActive_ = false;
        }
        break;

    case StripAnimState::SlidingIn:
    case StripAnimState::ShownFlat:
        if (!inStripZoneStay(xPx)) {
            enterTilting(nowMs);
        } else if (!hoverLockedByScroll_) {
            updateHoverFromCursor(nowMs);
        }
        break;

    case StripAnimState::Tilting:
    case StripAnimState::ShownTilted:
    case StripAnimState::SlidingOut:
        if (inStripZoneEnter(xPx)) {
            reverseToShownFlat(nowMs);
            updateHoverFromCursor(nowMs);
        }
        break;

    case StripAnimState::DragShown:
        if (!hoverLockedByScroll_) updateHoverFromCursor(nowMs);
        break;
    }
}

bool StripController::onWheel(int deltaNotches, double nowMs) {
    if (deltaNotches == 0) return false;
    tick(nowMs);

    if (state_ == StripAnimState::Hidden || state_ == StripAnimState::SlidingOut) {
        return false;
    }
    if (hasCursor_ && !inStripZoneStay(cursorX_)) {
        return false;
    }
    const int limit = maxScroll();
    if (limit <= 0) return false;

    const int nextTarget = std::clamp(targetScroll_ + deltaNotches, 0, limit);
    if (nextTarget == targetScroll_) return false;

    // Section 5.5: lock current hover scale onto its original card while scrolling until mouse moves again.
    if (hoveredGroupId_ != 0) {
        hoverLockedByScroll_ = true;
    }

    targetScroll_ = nextTarget;
    scrollAnim_.animateTo(
        static_cast<float>(targetScroll_),
        nowMs,
        config_.motion.scroll,
        config_.motion.speedMultiplier,
        -1.0f,
        scrollAnim_.isActive());
    return true;
}

bool StripController::setTargetScroll(int target, double nowMs, bool animate) {
    const int limit = maxScroll();
    const int clamped = std::clamp(target, 0, limit);
    if (clamped == targetScroll_ && !scrollAnim_.isActive()) return false;
    targetScroll_ = clamped;
    if (!animate || config_.reducedMotion) {
        scrollAnim_.snap(static_cast<float>(targetScroll_));
    } else {
        scrollAnim_.animateTo(
            static_cast<float>(targetScroll_),
            nowMs,
            config_.motion.scroll,
            config_.motion.speedMultiplier,
            -1.0f,
            scrollAnim_.isActive());
    }
    return true;
}

void StripController::startSlidingOutFlat(double nowMs) {
    edgeTimerActive_ = false;
    leaveHoldActive_ = false;
    clearHover(nowMs);
    if (state_ == StripAnimState::Hidden) return;
    if (config_.reducedMotion) {
        state_ = StripAnimState::SlidingOut;
        const motion::MotionSpec fadeSpec{ config_.motion.reducedMotionFadeMs, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f };
        fadeAnim_.animateTo(0.0f, nowMs, fadeSpec, config_.motion.speedMultiplier);
        return;
    }
    state_ = StripAnimState::SlidingOut;
    slideXAnim_.animateTo(signedSlideSign() * flatSlideDistancePx(), nowMs, config_.motion.slideOut, config_.motion.speedMultiplier, -1.0f, true);
}

void StripController::setDesktopVisibleContext(bool desktopOrEmptyStage, double nowMs) {
    desktopContextActive_ = desktopOrEmptyStage;
    if (fullscreenHidden_) return;
    if (config_.mode != StripDisplayMode::DesktopOnly) return;
    tick(nowMs);
    if (desktopOrEmptyStage) {
        if (state_ == StripAnimState::Hidden || state_ == StripAnimState::SlidingOut) {
            startSlidingIn(nowMs);
        } else if (state_ == StripAnimState::Tilting || state_ == StripAnimState::ShownTilted) {
            reverseToShownFlat(nowMs);
        }
    } else {
        startSlidingOutFlat(nowMs);
    }
}

void StripController::setFullscreenHidden(bool hidden, double nowMs) {
    if (fullscreenHidden_ == hidden) return;
    fullscreenHidden_ = hidden;
    if (hidden) {
        forceHidden();
        return;
    }
    if (config_.mode == StripDisplayMode::AlwaysVisible) {
        edgeTimerActive_ = false;
        leaveHoldActive_ = false;
        state_ = StripAnimState::ShownFlat;
        slideXAnim_.snap(0.0f);
        tiltAnim_.snap(0.0f);
        fadeAnim_.snap(1.0f);
    } else if (config_.mode == StripDisplayMode::DesktopOnly && desktopContextActive_) {
        startSlidingIn(nowMs);
    }
}

bool StripController::toggleHotkeyReveal(double nowMs) {
    if (fullscreenHidden_) return false;
    tick(nowMs);
    const bool currentlyShown = (state_ != StripAnimState::Hidden && state_ != StripAnimState::SlidingOut);
    if (currentlyShown) {
        hotkeyRevealed_ = false;
        startSlidingOutFlat(nowMs);
        return false;
    }
    hotkeyRevealed_ = true;
    startSlidingIn(nowMs);
    return true;
}

void StripController::revealNow(double nowMs) {
    if (fullscreenHidden_) return;
    tick(nowMs);
    if (state_ == StripAnimState::Hidden) {
        startSlidingIn(nowMs);
    } else if (state_ == StripAnimState::Tilting || state_ == StripAnimState::ShownTilted || state_ == StripAnimState::SlidingOut) {
        reverseToShownFlat(nowMs);
    }
}

void StripController::forceHidden() {
    edgeTimerActive_ = false;
    leaveHoldActive_ = false;
    hoverLockedByScroll_ = false;
    hotkeyRevealed_ = false;
    hoveredGroupId_ = 0;
    hoverAnims_.clear();
    state_ = StripAnimState::Hidden;
    tiltAnim_.snap(0.0f);
    fadeAnim_.snap(0.0f);
    slideXAnim_.snap(config_.reducedMotion ? 0.0f : (signedSlideSign() * flatSlideDistancePx()));
}

void StripController::onDragEnterStripZone(float xPx, float yPx, double nowMs) {
    tick(nowMs);
    cursorX_ = xPx;
    cursorY_ = yPx;
    hasCursor_ = true;
    edgeTimerActive_ = false;
    leaveHoldActive_ = false;
    hoverLockedByScroll_ = false;

    const bool wasHidden = (state_ == StripAnimState::Hidden);
    state_ = StripAnimState::DragShown;
    if (config_.reducedMotion) {
        slideXAnim_.snap(0.0f);
        tiltAnim_.snap(0.0f);
        const motion::MotionSpec fadeSpec{ config_.motion.reducedMotionFadeMs, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f };
        fadeAnim_.animateTo(1.0f, nowMs, fadeSpec, config_.motion.speedMultiplier);
    } else {
        fadeAnim_.snap(1.0f);
        if (wasHidden) {
            tiltAnim_.snap(1.0f);
            slideXAnim_.snap(signedSlideSign() * tiltedSlideDistancePx());
        } else {
            tiltAnim_.animateTo(1.0f, nowMs, config_.motion.tilt, config_.motion.speedMultiplier, -1.0f, true);
        }
        slideXAnim_.animateTo(0.0f, nowMs, config_.motion.slideIn, config_.motion.speedMultiplier, -1.0f, !wasHidden);
    }
    updateHoverFromCursor(nowMs);
}

void StripController::onDragMove(float xPx, float yPx, double nowMs) {
    tick(nowMs);
    cursorX_ = xPx;
    cursorY_ = yPx;
    hasCursor_ = true;
    hoverLockedByScroll_ = false;

    if (state_ != StripAnimState::DragShown) {
        if (inStripZoneEnter(xPx)) {
            onDragEnterStripZone(xPx, yPx, nowMs);
        }
        return;
    }
    updateHoverFromCursor(nowMs);
}

void StripController::onDragEnd(float xPx, float yPx, double nowMs) {
    tick(nowMs);
    cursorX_ = xPx;
    cursorY_ = yPx;
    hasCursor_ = true;
    clearHover(nowMs);

    if (state_ != StripAnimState::DragShown) return;

    if (config_.mode == StripDisplayMode::AlwaysVisible ||
        (config_.mode == StripDisplayMode::DesktopOnly && desktopContextActive_)) {
        reverseToShownFlat(nowMs);
        if (inStripZoneStay(xPx)) updateHoverFromCursor(nowMs);
        return;
    }
    if (config_.reducedMotion) {
        state_ = StripAnimState::SlidingOut;
        const motion::MotionSpec fadeSpec{ config_.motion.reducedMotionFadeMs, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f };
        fadeAnim_.animateTo(0.0f, nowMs, fadeSpec, config_.motion.speedMultiplier);
        return;
    }
    if (tiltAnim_.isActive()) {
        state_ = StripAnimState::Tilting;
        leaveHoldActive_ = false;
    } else {
        state_ = StripAnimState::ShownTilted;
        leaveHoldActive_ = true;
        leaveHoldUntilMs_ = nowMs + static_cast<double>(config_.motion.leaveHoldDelayMs);
    }
}

bool StripController::tick(double nowMs) {
    bool changed = false;

    if (state_ == StripAnimState::Hidden && edgeTimerActive_ && nowMs >= edgeTriggerAtMs_) {
        startSlidingIn(nowMs);
        if (hasCursor_ && inStripZoneStay(cursorX_)) {
            updateHoverFromCursor(nowMs);
        }
        changed = true;
    }

    changed = slideXAnim_.advance(nowMs) || changed;
    changed = tiltAnim_.advance(nowMs) || changed;
    changed = scrollAnim_.advance(nowMs) || changed;
    changed = fadeAnim_.advance(nowMs) || changed;

    for (auto it = hoverAnims_.begin(); it != hoverAnims_.end();) {
        const bool activeChanged = it->second.advance(nowMs);
        changed = activeChanged || changed;
        if (!it->second.isActive() && std::fabs(it->second.value() - 1.0f) < 1e-4f && it->first != hoveredGroupId_) {
            it = hoverAnims_.erase(it);
        } else {
            ++it;
        }
    }

    // Re-check hover while sliding in or drag-shown if pointer is inside strip zone and not scroll-locked.
    if ((state_ == StripAnimState::SlidingIn || state_ == StripAnimState::DragShown) &&
        hasCursor_ && inStripZoneStay(cursorX_) && !hoverLockedByScroll_) {
        updateHoverFromCursor(nowMs);
    }

    // State transitions driven by animation completions & hold timer.
    switch (state_) {
    case StripAnimState::SlidingIn:
        if (config_.reducedMotion) {
            if (!fadeAnim_.isActive()) {
                state_ = StripAnimState::ShownFlat;
                changed = true;
            }
        } else if (!slideXAnim_.isActive() && !tiltAnim_.isActive()) {
            state_ = StripAnimState::ShownFlat;
            changed = true;
        }
        break;

    case StripAnimState::Tilting:
        if (!tiltAnim_.isActive()) {
            state_ = StripAnimState::ShownTilted;
            leaveHoldActive_ = true;
            leaveHoldUntilMs_ = nowMs + static_cast<double>(config_.motion.leaveHoldDelayMs);
            changed = true;
            if (config_.motion.leaveHoldDelayMs <= 0.0f) {
                leaveHoldActive_ = false;
                state_ = StripAnimState::SlidingOut;
                slideXAnim_.animateTo(signedSlideSign() * tiltedSlideDistancePx(), nowMs, config_.motion.slideOut, config_.motion.speedMultiplier);
            }
        }
        break;

    case StripAnimState::ShownTilted:
        if (leaveHoldActive_ && nowMs >= leaveHoldUntilMs_) {
            leaveHoldActive_ = false;
            state_ = StripAnimState::SlidingOut;
            slideXAnim_.animateTo(signedSlideSign() * tiltedSlideDistancePx(), nowMs, config_.motion.slideOut, config_.motion.speedMultiplier);
            changed = true;
        }
        break;

    case StripAnimState::SlidingOut:
        if (config_.reducedMotion) {
            if (!fadeAnim_.isActive()) {
                state_ = StripAnimState::Hidden;
                hoverAnims_.clear();
                hoveredGroupId_ = 0;
                hoverLockedByScroll_ = false;
                changed = true;
            }
        } else if (!slideXAnim_.isActive()) {
            state_ = StripAnimState::Hidden;
            tiltAnim_.snap(0.0f);
            fadeAnim_.snap(0.0f);
            slideXAnim_.snap(signedSlideSign() * flatSlideDistancePx());
            hoverAnims_.clear();
            hoveredGroupId_ = 0;
            hoverLockedByScroll_ = false;
            changed = true;
        }
        break;

    case StripAnimState::Hidden:
    case StripAnimState::ShownFlat:
    case StripAnimState::DragShown:
        break;
    }

    return changed;
}

bool StripController::isVisible() const noexcept {
    if (state_ == StripAnimState::Hidden) return false;
    return fadeAnim_.value() > 1e-3f;
}

bool StripController::isAnimating() const noexcept {
    if (slideXAnim_.isActive() || tiltAnim_.isActive() || scrollAnim_.isActive() || fadeAnim_.isActive()) {
        return true;
    }
    for (const auto& [gid, anim] : hoverAnims_) {
        if (anim.isActive()) return true;
    }
    return false;
}

double StripController::nextTimerDelayMs(double nowMs) const noexcept {
    if (state_ == StripAnimState::Hidden && edgeTimerActive_) {
        return std::max(0.0, edgeTriggerAtMs_ - nowMs);
    }
    if (state_ == StripAnimState::ShownTilted && leaveHoldActive_) {
        return std::max(0.0, leaveHoldUntilMs_ - nowMs);
    }
    return -1.0;
}

std::vector<StripCardVisualState> StripController::buildVisualStates() const {
    std::vector<StripCardVisualState> out;
    if (!isVisible() || groups_.empty() || geometry_.visibleCount <= 0) return out;

    const float curScroll = scrollAnim_.value();
    const float curSlideX = config_.reducedMotion ? 0.0f : slideXAnim_.value();
    const float curTilt = config_.reducedMotion ? 0.0f : std::clamp(tiltAnim_.value(), 0.0f, 1.0f);
    const float baseAlpha = std::clamp(fadeAnim_.value(), 0.0f, 1.0f);

    // Include one neighbor above and one below so cards fade smoothly while crossing the first/last slot.
    const int firstIdx = std::max(0, static_cast<int>(std::floor(curScroll)) - 1);
    const int lastIdx = std::min(static_cast<int>(groups_.size()) - 1,
        static_cast<int>(std::ceil(curScroll)) + geometry_.visibleCount);

    out.reserve(static_cast<size_t>(std::max(0, lastIdx - firstIdx + 1)));
    for (int idx = firstIdx; idx <= lastIdx; ++idx) {
        const float relSlot = static_cast<float>(idx) - curScroll;
        float edgeAlpha = 1.0f;
        if (relSlot < 0.0f) {
            edgeAlpha = std::clamp(1.0f + relSlot, 0.0f, 1.0f);
        } else if (relSlot > static_cast<float>(geometry_.visibleCount - 1)) {
            edgeAlpha = std::clamp(1.0f - (relSlot - static_cast<float>(geometry_.visibleCount - 1)), 0.0f, 1.0f);
        }
        const float alpha = edgeAlpha * baseAlpha;
        if (alpha <= 1e-3f) continue;

        const GroupId gid = groups_[static_cast<size_t>(idx)];
        float hScale = 1.0f;
        if (const auto it = hoverAnims_.find(gid); it != hoverAnims_.end()) {
            hScale = std::max(1.0f, it->second.value());
        }

        const float top = geometry_.top0 + geometry_.pitch * relSlot;
        StripCardVisualState st{};
        st.groupId = gid;
        st.groupIndex = idx;
        st.relativeSlot = relSlot;
        st.slotBox = RectF{ geometry_.leftPx, top, geometry_.leftPx + geometry_.cardMaxW, top + geometry_.cardMaxH };
        st.hoverScale = hScale;
        st.tilt = curTilt;
        st.slideX = curSlideX;
        st.opacity = alpha;
        st.hovered = (gid == hoveredGroupId_);
        out.push_back(st);
    }

    // Section 6: hovered/enlarged cards sit above adjacent cards (strict weak ordering via quantized scale).
    std::stable_sort(out.begin(), out.end(), [](const StripCardVisualState& a, const StripCardVisualState& b) noexcept {
        const int qa = static_cast<int>(std::lround(a.hoverScale * 10000.0f));
        const int qb = static_cast<int>(std::lround(b.hoverScale * 10000.0f));
        if (qa != qb) return qa < qb;
        return a.groupIndex < b.groupIndex;
    });
    return out;
}

} // namespace stagedeck::core
