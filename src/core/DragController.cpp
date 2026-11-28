#include "core/DragController.h"

#include <algorithm>
#include <cmath>

namespace stagedeck::core {

DragController::DragController(DragControllerConfig config)
    : config_(config) {}

void DragController::setConfig(const DragControllerConfig& config) noexcept {
    config_ = config;
}

bool DragController::inStripZoneEnter(float xPx) const noexcept {
    if (!std::isfinite(xPx) || xPx >= 29999.0f || xPx < -16.0f) return false;
    if (config_.layout.rightSide && config_.screenWidthPx > 0) {
        if (xPx >= static_cast<float>(config_.screenWidthPx) + 16.0f) return false;
        const float dist = static_cast<float>(config_.screenWidthPx - 1) - xPx;
        return dist <= config_.layout.stripZoneWidthDip * config_.dpiScale;
    }
    return xPx <= config_.layout.stripZoneWidthDip * config_.dpiScale;
}

bool DragController::inStripZoneStay(float xPx) const noexcept {
    if (!std::isfinite(xPx) || xPx >= 29999.0f || xPx < -16.0f) return false;
    if (config_.layout.rightSide && config_.screenWidthPx > 0) {
        if (xPx >= static_cast<float>(config_.screenWidthPx) + 16.0f) return false;
        const float dist = static_cast<float>(config_.screenWidthPx - 1) - xPx;
        return dist <= (config_.layout.stripZoneWidthDip + config_.layout.stripHysteresisDip) * config_.dpiScale;
    }
    return xPx <= (config_.layout.stripZoneWidthDip + config_.layout.stripHysteresisDip) * config_.dpiScale;
}

bool DragController::inStripZoneY(float yPx) const noexcept {
    if (!std::isfinite(yPx)) return false;
    if (config_.screenHeightPx <= 0) return true;
    return yPx >= -16.0f && yPx <= static_cast<float>(config_.screenHeightPx) + 16.0f;
}

int DragController::computeGapInsertIndex(
    float cursorYLocalPx, float top0Px, float pitchPx, int groupCount, int scrollIndex) noexcept {
    if (groupCount <= 0 || pitchPx <= 1.0f) return 0;
    const float rel = (cursorYLocalPx - top0Px) / pitchPx + 0.5f;
    const int visSlot = std::max(0, static_cast<int>(std::floor(rel)));
    return std::clamp(scrollIndex + visSlot, 0, groupCount);
}

void DragController::beginDrag(const DragStartSpec& spec, double nowMs) {
    (void)nowMs;
    clear();
    spec_ = spec;
    const float w = std::max(1.0f, spec.startWindowRect.width());
    const float h = std::max(1.0f, spec.startWindowRect.height());
    anchorU_ = std::clamp((spec.grabCursorX - spec.startWindowRect.left) / w, 0.02f, 0.98f);
    anchorV_ = std::clamp((spec.grabCursorY - spec.startWindowRect.top) / h, 0.01f, 0.98f);
    cursorX_ = spec.grabCursorX;
    cursorY_ = spec.grabCursorY;
    inStripZone_ = false;
    everEnteredStripZone_ = false;
    hoveredCardGroup_.reset();
    shrinkAnim_.snap(0.0f);
    phase_ = DragPhase::DraggingOutside;
}

void DragController::updateDragMove(
    float cursorX,
    float cursorY,
    std::optional<GroupId> hoveredCardGroup,
    double nowMs) {
    if (!isDragging()) return;
    shrinkAnim_.advance(nowMs);
    cursorX_ = cursorX;
    cursorY_ = cursorY;

    if (!inStripZone_) {
        if (inStripZoneEnter(cursorX) && inStripZoneY(cursorY)) {
            inStripZone_ = true;
            everEnteredStripZone_ = true;
            phase_ = DragPhase::DraggingInZone;
            const motion::MotionSpec sp = config_.reducedMotion
                ? motion::MotionSpec{ config_.motion.reducedMotionFadeMs, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f }
                : config_.motion.dragShrink;
            shrinkAnim_.animateTo(1.0f, nowMs, sp, config_.motion.speedMultiplier, -1.0f, shrinkAnim_.isActive());
        }
    } else {
        if (!inStripZoneStay(cursorX) || !inStripZoneY(cursorY)) {
            inStripZone_ = false;
            phase_ = DragPhase::DraggingOutside;
            const motion::MotionSpec sp = config_.reducedMotion
                ? motion::MotionSpec{ config_.motion.reducedMotionFadeMs, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f }
                : config_.motion.dragExpand;
            shrinkAnim_.animateTo(0.0f, nowMs, sp, config_.motion.speedMultiplier, -1.0f, shrinkAnim_.isActive());
        }
    }

    if (inStripZone_) {
        hoveredCardGroup_ = hoveredCardGroup;
    } else {
        hoveredCardGroup_.reset();
    }
}

RectF DragController::currentDragRect() const noexcept {
    if (phase_ == DragPhase::MergingHold) {
        return mergeGhostRect_;
    }
    if (phase_ == DragPhase::FlyingToNewSlot0 || phase_ == DragPhase::CancellingToOrigin) {
        const float l = flyLeft_.value();
        const float t = flyTop_.value();
        const float w = std::max(1.0f, flyWidth_.value());
        const float h = std::max(1.0f, flyHeight_.value());
        return RectF{ l, t, l + w, t + h };
    }
    const float s = std::clamp(shrinkAnim_.value(), 0.0f, 1.0f);
    const float w0 = std::max(1.0f, spec_.startWindowRect.width());
    const float h0 = std::max(1.0f, spec_.startWindowRect.height());
    const float w1 = std::max(1.0f, spec_.stdCardRect.width());
    const float h1 = std::max(1.0f, spec_.stdCardRect.height());
    const float curW = w0 + (w1 - w0) * s;
    const float curH = h0 + (h1 - h0) * s;
    const float left = cursorX_ - anchorU_ * curW;
    const float top = cursorY_ - anchorV_ * curH;
    return RectF{ left, top, left + curW, top + curH };
}

float DragController::currentTilt() const noexcept {
    if (phase_ == DragPhase::FlyingToNewSlot0 || phase_ == DragPhase::CancellingToOrigin) {
        return std::clamp(flyTilt_.value(), 0.0f, 1.0f);
    }
    return 0.0f;
}

float DragController::currentRadius() const noexcept {
    if (phase_ == DragPhase::MergingHold) {
        return mergeGhostRadius_;
    }
    if (phase_ == DragPhase::FlyingToNewSlot0 || phase_ == DragPhase::CancellingToOrigin) {
        return flyRadius_.value();
    }
    const float s = std::clamp(shrinkAnim_.value(), 0.0f, 1.0f);
    return spec_.startCornerRadius + (spec_.cardCornerRadius - spec_.startCornerRadius) * s;
}

DragDropDecision DragController::endDrag(
    float cursorX,
    float cursorY,
    std::optional<GroupId> hoveredCardGroup,
    const RectF& slot0CardRect,
    float slot0Tilt,
    double nowMs,
    float slot0SlideX) {
    DragDropDecision dec{};
    if (!isDragging()) return dec;

    updateDragMove(cursorX, cursorY, hoveredCardGroup, nowMs);
    dec.hwnd = spec_.hwnd;
    dec.preDragWindowRect = spec_.startWindowRect;

    const RectF curRect = currentDragRect();
    const float curRad = currentRadius();

    if (inStripZone_) {
        if (hoveredCardGroup_.has_value() && *hoveredCardGroup_ != 0) {
            // Section 8.3: drop on a card -> merge into group (0 ms layer, +33 ms icon, +140 ms ghost disappears).
            dec.action = DragDropAction::MergeIntoCard;
            dec.targetGroupId = *hoveredCardGroup_;
            phase_ = DragPhase::MergingHold;
            mergeTargetGroup_ = *hoveredCardGroup_;
            mergeStartMs_ = nowMs;
            mergeElapsedMs_ = 0.0;
            mergeIconRevealed_ = false;
            mergeGhostRect_ = curRect;
            mergeGhostRadius_ = curRad;
            return dec;
        }

        // Section 8.4: drop in a gap -> new group at slot 0, mini window flies to slot 0 over 270 ms (flat -> tilted).
        dec.action = DragDropAction::InsertNewCardAtSlot0;
        phase_ = DragPhase::FlyingToNewSlot0;
        const RectF dst = (slot0CardRect.width() > 0.0f && slot0CardRect.height() > 0.0f)
            ? slot0CardRect
            : spec_.stdCardRect;
        flyLeft_.snap(curRect.left);
        flyTop_.snap(curRect.top);
        flyWidth_.snap(std::max(1.0f, curRect.width()));
        flyHeight_.snap(std::max(1.0f, curRect.height()));
        flyTilt_.snap(0.0f);
        flyRadius_.snap(curRad);
        flySlideX_.snap(0.0f);

        const motion::MotionSpec curve = config_.reducedMotion
            ? motion::MotionSpec{ config_.motion.reducedMotionFadeMs, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f }
            : config_.motion.newCardFly;
        const float mult = config_.motion.speedMultiplier;
        const float clampedMult = std::clamp(mult, 0.25f, 3.0f);
        const float targetTilt = config_.reducedMotion ? 0.0f : std::clamp(slot0Tilt, 0.0f, 1.0f);
        const float targetSlideX = config_.reducedMotion ? 0.0f : slot0SlideX;
        newCardStartMs_ = nowMs;
        newCardDurationMs_ = static_cast<double>(curve.durationMs / clampedMult);
        newCardTargetRect_ = dst;
        newCardTargetTilt_ = targetTilt;
        newCardTargetSlideX_ = targetSlideX;

        flyLeft_.animateTo(dst.left, nowMs, curve, mult);
        flyTop_.animateTo(dst.top, nowMs, curve, mult);
        flyWidth_.animateTo(std::max(1.0f, dst.width()), nowMs, curve, mult);
        flyHeight_.animateTo(std::max(1.0f, dst.height()), nowMs, curve, mult);
        flyTilt_.animateTo(targetTilt, nowMs, curve, mult);
        flyRadius_.animateTo(spec_.cardCornerRadius, nowMs, curve, mult);
        flySlideX_.animateTo(targetSlideX, nowMs, curve, mult);
        return dec;
    }

    // Section 8.5: dropped outside strip zone -> normal window move, update originalRect, do not stow.
    dec.action = DragDropAction::MoveWindowOutside;
    const float w0 = std::max(1.0f, spec_.startWindowRect.width());
    const float h0 = std::max(1.0f, spec_.startWindowRect.height());
    const float finalLeft = cursorX_ - anchorU_ * w0;
    const float finalTop = cursorY_ - anchorV_ * h0;
    dec.finalWindowRect = RectF{ finalLeft, finalTop, finalLeft + w0, finalTop + h0 };
    clear();
    return dec;
}

DragDropDecision DragController::cancelDrag(double nowMs) {
    DragDropDecision dec{};
    if (!isDragging()) return dec;
    shrinkAnim_.advance(nowMs);
    dec.action = DragDropAction::Cancelled;
    dec.hwnd = spec_.hwnd;
    dec.preDragWindowRect = spec_.startWindowRect;
    dec.finalWindowRect = spec_.startWindowRect;

    const RectF curRect = currentDragRect();
    const float curRad = currentRadius();

    phase_ = DragPhase::CancellingToOrigin;
    inStripZone_ = false;
    hoveredCardGroup_.reset();

    flyLeft_.snap(curRect.left);
    flyTop_.snap(curRect.top);
    flyWidth_.snap(std::max(1.0f, curRect.width()));
    flyHeight_.snap(std::max(1.0f, curRect.height()));
    flyTilt_.snap(0.0f);
    flyRadius_.snap(curRad);
    flySlideX_.snap(0.0f);

    const motion::MotionSpec curve = config_.reducedMotion
        ? motion::MotionSpec{ config_.motion.reducedMotionFadeMs, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f }
        : config_.motion.dragCancel;
    const float mult = config_.motion.speedMultiplier;
    flyLeft_.animateTo(spec_.startWindowRect.left, nowMs, curve, mult);
    flyTop_.animateTo(spec_.startWindowRect.top, nowMs, curve, mult);
    flyWidth_.animateTo(std::max(1.0f, spec_.startWindowRect.width()), nowMs, curve, mult);
    flyHeight_.animateTo(std::max(1.0f, spec_.startWindowRect.height()), nowMs, curve, mult);
    flyTilt_.animateTo(0.0f, nowMs, curve, mult);
    flyRadius_.animateTo(spec_.startCornerRadius, nowMs, curve, mult);
    return dec;
}

bool DragController::onWindowRemoved(WindowId hwnd) noexcept {
    if (phase_ == DragPhase::Idle || spec_.hwnd != hwnd) return false;
    clear();
    return true;
}

void DragController::clear() noexcept {
    phase_ = DragPhase::Idle;
    spec_ = {};
    inStripZone_ = false;
    everEnteredStripZone_ = false;
    hoveredCardGroup_.reset();
    shrinkAnim_.snap(0.0f);
    flyLeft_.snap(0.0f);
    flyTop_.snap(0.0f);
    flyWidth_.snap(0.0f);
    flyHeight_.snap(0.0f);
    flyTilt_.snap(0.0f);
    flyRadius_.snap(0.0f);
    flySlideX_.snap(0.0f);
    newCardStartMs_ = 0.0;
    mergeTargetGroup_ = 0;
    mergeStartMs_ = 0.0;
    mergeElapsedMs_ = 0.0;
    mergeIconRevealed_ = false;
}

void DragController::retargetNewCardSlot0(
    const RectF& slot0CardRect,
    float slot0Tilt,
    float slot0SlideX,
    double nowMs) {
    if (phase_ != DragPhase::FlyingToNewSlot0) return;
    if (slot0CardRect.width() <= 0.0f || slot0CardRect.height() <= 0.0f) return;
    const float nextTilt = config_.reducedMotion ? 0.0f : std::clamp(slot0Tilt, 0.0f, 1.0f);
    const float nextSlideX = config_.reducedMotion ? 0.0f : slot0SlideX;
    if (std::fabs(slot0CardRect.left - newCardTargetRect_.left) <= 0.5f &&
        std::fabs(slot0CardRect.top - newCardTargetRect_.top) <= 0.5f &&
        std::fabs(slot0CardRect.width() - newCardTargetRect_.width()) <= 0.5f &&
        std::fabs(slot0CardRect.height() - newCardTargetRect_.height()) <= 0.5f &&
        std::fabs(nextTilt - newCardTargetTilt_) <= 1e-3f &&
        std::fabs(nextSlideX - newCardTargetSlideX_) <= 0.5f) {
        return;
    }
    const double remMs = (newCardStartMs_ + newCardDurationMs_) - nowMs;
    if (remMs <= 8.0) return;
    const motion::MotionSpec curve = config_.reducedMotion
        ? motion::MotionSpec::reducedMotionFade(config_.motion.reducedMotionFadeMs)
        : config_.motion.newCardFly;
    const float mult = config_.motion.speedMultiplier;
    const float clampedMult = std::clamp(mult, 0.25f, 3.0f);
    const float rawRemMs = static_cast<float>(remMs * static_cast<double>(clampedMult));
    newCardTargetRect_ = slot0CardRect;
    newCardTargetTilt_ = nextTilt;
    newCardTargetSlideX_ = nextSlideX;
    flyLeft_.animateTo(slot0CardRect.left, nowMs, curve, mult, rawRemMs, flyLeft_.isActive());
    flyTop_.animateTo(slot0CardRect.top, nowMs, curve, mult, rawRemMs, flyTop_.isActive());
    flyWidth_.animateTo(std::max(1.0f, slot0CardRect.width()), nowMs, curve, mult, rawRemMs, flyWidth_.isActive());
    flyHeight_.animateTo(std::max(1.0f, slot0CardRect.height()), nowMs, curve, mult, rawRemMs, flyHeight_.isActive());
    flyTilt_.animateTo(nextTilt, nowMs, curve, mult, rawRemMs, flyTilt_.isActive());
    flySlideX_.animateTo(nextSlideX, nowMs, curve, mult, rawRemMs, flySlideX_.isActive());
}

DragTickEvents DragController::tick(double nowMs) {
    DragTickEvents ev{};
    if (phase_ == DragPhase::Idle) return ev;

    if (isDragging()) {
        ev.visualChanged = shrinkAnim_.advance(nowMs);
        return ev;
    }

    if (phase_ == DragPhase::MergingHold) {
        const double elapsed = std::max(0.0, nowMs - mergeStartMs_);
        const double iconDelay = static_cast<double>(config_.motion.mergeIconDelayMs /
            std::clamp(config_.motion.speedMultiplier, 0.25f, 3.0f));
        const double ghostDelay = static_cast<double>(config_.motion.mergeGhostRemoveDelayMs /
            std::clamp(config_.motion.speedMultiplier, 0.25f, 3.0f));
        if (std::fabs(elapsed - mergeElapsedMs_) > 0.1) {
            mergeElapsedMs_ = elapsed;
            ev.visualChanged = true;
        }

        if (!mergeIconRevealed_ && elapsed >= iconDelay - 1e-4) {
            mergeIconRevealed_ = true;
            ev.mergeIconReady = true;
            ev.mergeTargetGroupId = mergeTargetGroup_;
            ev.visualChanged = true;
        }
        if (elapsed >= ghostDelay - 1e-4) {
            ev.mergeGhostFinished = true;
            ev.mergeTargetGroupId = mergeTargetGroup_;
            ev.landedWindowId = spec_.hwnd;
            ev.visualChanged = true;
            clear();
        }
        return ev;
    }

    if (phase_ == DragPhase::FlyingToNewSlot0 || phase_ == DragPhase::CancellingToOrigin) {
        bool c = false;
        c = flyLeft_.advance(nowMs) || c;
        c = flyTop_.advance(nowMs) || c;
        c = flyWidth_.advance(nowMs) || c;
        c = flyHeight_.advance(nowMs) || c;
        c = flyTilt_.advance(nowMs) || c;
        c = flyRadius_.advance(nowMs) || c;
        c = flySlideX_.advance(nowMs) || c;
        if (c) ev.visualChanged = true;

        const bool moving =
            flyLeft_.isActive() || flyTop_.isActive() ||
            flyWidth_.isActive() || flyHeight_.isActive() ||
            flyTilt_.isActive() || flyRadius_.isActive() ||
            flySlideX_.isActive();
        if (!moving) {
            ev.landedWindowId = spec_.hwnd;
            ev.visualChanged = true;
            if (phase_ == DragPhase::FlyingToNewSlot0) {
                ev.newCardLandedAtSlot0 = true;
            } else {
                ev.cancelRestoredToOrigin = true;
            }
            clear();
        }
        return ev;
    }

    return ev;
}

std::optional<FlightRenderItem> DragController::buildRenderItem() const noexcept {
    if (phase_ == DragPhase::Idle) return std::nullopt;
    // When dragging outside strip zone and already at full size without having entered strip zone,
    // the real OS window is visible unless we are shrinking/expanding after a strip zone visit.
    if (phase_ == DragPhase::DraggingOutside && !everEnteredStripZone_ &&
        shrinkAnim_.value() <= 1e-4f && !shrinkAnim_.isActive()) {
        return std::nullopt;
    }

    FlightRenderItem item{};
    item.hwnd = spec_.hwnd;
    item.groupId = spec_.sourceGroupId;
    item.layerIndex = 0;
    item.layerCount = 1;
    item.role = FlightRole::Outgoing;
    item.stage = FlightTrackStage::Flying;
    item.rect = currentDragRect();
    item.tilt = currentTilt();
    item.radius = currentRadius();
    item.slideX = (phase_ == DragPhase::FlyingToNewSlot0) ? flySlideX_.value() : 0.0f;
    item.pivotOffsetX = 0.0f;
    if (phase_ == DragPhase::MergingHold) {
        const float mult = std::clamp(config_.motion.speedMultiplier, 0.25f, 3.0f);
        const double iconDelay = static_cast<double>(config_.motion.mergeIconDelayMs) / mult;
        const double ghostDelay = static_cast<double>(config_.motion.mergeGhostRemoveDelayMs) / mult;
        if (mergeElapsedMs_ > iconDelay && ghostDelay > iconDelay) {
            const float u = std::clamp(
                static_cast<float>((mergeElapsedMs_ - iconDelay) / (ghostDelay - iconDelay)), 0.0f, 1.0f);
            const float smooth = u * u * (3.0f - 2.0f * u);
            item.opacity = 1.0f - smooth;
        } else {
            item.opacity = 1.0f;
        }
    } else {
        item.opacity = 1.0f;
    }
    item.contentOpacity = spec_.contentOpacity;
    item.hasColorKey = spec_.hasColorKey;
    item.colorKeyRgb = spec_.colorKeyRgb;
    item.hasDwmShadow = spec_.hasDwmShadow;
    item.activateOnLand = false;
    item.shadowSuppressed = false;
    if (phase_ == DragPhase::MergingHold || phase_ == DragPhase::FlyingToNewSlot0) {
        item.shadowRamp = 0.0f;
    } else if (phase_ == DragPhase::CancellingToOrigin) {
        item.shadowRamp = 0.5f;
    } else {
        item.shadowRamp = 1.0f - std::clamp(shrinkAnim_.value(), 0.0f, 1.0f);
    }
    return item;
}

} // namespace stagedeck::core
