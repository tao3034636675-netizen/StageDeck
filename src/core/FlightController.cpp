#include "core/FlightController.h"

#include <algorithm>
#include <cmath>

namespace stagedeck::core {

FlightController::FlightController(FlightControllerConfig config)
    : config_(config) {}

void FlightController::setConfig(const FlightControllerConfig& config) {
    config_ = config;
}

motion::MotionSpec FlightController::effectiveSpec() const noexcept {
    motion::MotionSpec s = config_.launchSpec;
    if (config_.reducedMotion) {
        s = motion::MotionSpec{
            motion::kDefaultMotion.reducedMotionFadeMs,
            { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f
        };
    }
    if (config_.faults.linearCurve) {
        s.bezier = { 0.0f, 0.0f, 1.0f, 1.0f };
        s.usePowerCurve = false;
        s.powerExponent = 1.0f;
    }
    if (std::isfinite(config_.faults.durationScale) && config_.faults.durationScale > 0.01f) {
        s.durationMs *= config_.faults.durationScale;
    }
    return s;
}

void FlightController::upsertTrack(
    const FlightWindowSpec& spec,
    FlightRole role,
    uint64_t transactionId,
    double startMs,
    double advanceNowMs) {
    auto it = std::find_if(tracks_.begin(), tracks_.end(), [&](const Track& t) {
        return t.spec.hwnd == spec.hwnd;
    });

    const motion::MotionSpec curve = effectiveSpec();
    const float speedMult = config_.speedMultiplier;
    const float clampedSpeed = std::clamp(speedMult, 0.25f, 3.0f);
    const double effDurMs = static_cast<double>(curve.durationMs / clampedSpeed);

    RectF targetRect = spec.destRect;
    if (role == FlightRole::Incoming && std::fabs(config_.faults.landingOffsetPx) > 1e-5f) {
        targetRect.left += config_.faults.landingOffsetPx;
        targetRect.right += config_.faults.landingOffsetPx;
    }
    const float targetW = std::max(1.0f, targetRect.width());
    const float targetH = std::max(1.0f, targetRect.height());
    const float targetProg = (role == FlightRole::Incoming) ? 1.0f : 0.0f;

    const RectF initStartRect = config_.reducedMotion ? targetRect : spec.startRect;
    const float initStartW = std::max(1.0f, initStartRect.width());
    const float initStartH = std::max(1.0f, initStartRect.height());
    const float effStartTilt = config_.reducedMotion ? 0.0f : spec.startTilt;
    const float effDestTilt = config_.reducedMotion ? 0.0f : spec.destTilt;

    if (it == tracks_.end()) {
        tracks_.push_back(Track{});
        it = std::prev(tracks_.end());
        it->spec = spec;
        it->spec.destRect = targetRect;
        it->role = role;
        it->stage = FlightTrackStage::Flying;
        it->transactionId = transactionId;
        it->startTimeMs = startMs;
        it->durationMs = effDurMs;
        it->hasStartedMotion = (advanceNowMs >= startMs);
        it->restoreRequested = false;
        it->shadowSuppressed = false;
        it->omitQuadAtT1 = false;
        it->handoffStartFlush = 0;

        it->left.snap(initStartRect.left);
        it->top.snap(initStartRect.top);
        it->width.snap(initStartW);
        it->height.snap(initStartH);
        it->tilt.snap(effStartTilt);
        it->radius.snap(spec.startRadius);
        it->slideX.snap(config_.reducedMotion ? 0.0f : spec.startSlideX);
        it->pivotOffsetX.snap(config_.reducedMotion ? 0.0f : spec.startPivotOffsetX);
        it->progress.snap(role == FlightRole::Incoming ? 0.0f : 1.0f);

        it->left.animateTo(targetRect.left, startMs, curve, speedMult);
        it->top.animateTo(targetRect.top, startMs, curve, speedMult);
        it->width.animateTo(targetW, startMs, curve, speedMult);
        it->height.animateTo(targetH, startMs, curve, speedMult);
        it->tilt.animateTo(effDestTilt, startMs, curve, speedMult);
        it->radius.animateTo(spec.destRadius, startMs, curve, speedMult);
        it->slideX.animateTo(config_.reducedMotion ? 0.0f : spec.destSlideX, startMs, curve, speedMult);
        it->pivotOffsetX.animateTo(config_.reducedMotion ? 0.0f : spec.destPivotOffsetX, startMs, curve, speedMult);
        it->progress.animateTo(targetProg, startMs, curve, speedMult);
        return;
    }

    // Existing track: advance to exact join time so value & velocity are current.
    it->left.advance(advanceNowMs);
    it->top.advance(advanceNowMs);
    it->width.advance(advanceNowMs);
    it->height.advance(advanceNowMs);
    it->tilt.advance(advanceNowMs);
    it->radius.advance(advanceNowMs);
    it->slideX.advance(advanceNowMs);
    it->pivotOffsetX.advance(advanceNowMs);
    it->progress.advance(advanceNowMs);

    if (config_.faults.dropVelocityOnRetarget) {
        it->left.snap(it->left.value());
        it->top.snap(it->top.value());
        it->width.snap(it->width.value());
        it->height.snap(it->height.value());
        it->tilt.snap(it->tilt.value());
        it->radius.snap(it->radius.value());
        it->slideX.snap(it->slideX.value());
        it->pivotOffsetX.snap(it->pivotOffsetX.value());
        it->progress.snap(it->progress.value());
    }

    it->spec = spec;
    it->spec.destRect = targetRect;
    it->role = role;
    it->stage = FlightTrackStage::Flying;
    it->transactionId = transactionId;
    it->startTimeMs = startMs;
    it->durationMs = effDurMs;
    it->hasStartedMotion = (advanceNowMs >= startMs);
    it->restoreRequested = false;
    it->shadowSuppressed = false;
    it->omitQuadAtT1 = false;
    it->handoffStartFlush = 0;

    const bool preserveVel = !config_.faults.dropVelocityOnRetarget;
    if (config_.reducedMotion) {
        it->left.snap(targetRect.left);
        it->top.snap(targetRect.top);
        it->width.snap(targetW);
        it->height.snap(targetH);
        it->tilt.snap(0.0f);
        it->slideX.snap(0.0f);
        it->pivotOffsetX.snap(0.0f);
        it->radius.animateTo(spec.destRadius, startMs, curve, speedMult, -1.0f, preserveVel);
        it->progress.animateTo(targetProg, startMs, curve, speedMult, -1.0f, preserveVel);
    } else {
        it->left.animateTo(targetRect.left, startMs, curve, speedMult, -1.0f, preserveVel);
        it->top.animateTo(targetRect.top, startMs, curve, speedMult, -1.0f, preserveVel);
        it->width.animateTo(targetW, startMs, curve, speedMult, -1.0f, preserveVel);
        it->height.animateTo(targetH, startMs, curve, speedMult, -1.0f, preserveVel);
        it->tilt.animateTo(effDestTilt, startMs, curve, speedMult, -1.0f, preserveVel);
        it->radius.animateTo(spec.destRadius, startMs, curve, speedMult, -1.0f, preserveVel);
        it->slideX.animateTo(spec.destSlideX, startMs, curve, speedMult, -1.0f, preserveVel);
        it->pivotOffsetX.animateTo(spec.destPivotOffsetX, startMs, curve, speedMult, -1.0f, preserveVel);
        it->progress.animateTo(targetProg, startMs, curve, speedMult, -1.0f, preserveVel);
    }
}

void FlightController::startTransition(
    uint64_t transactionId,
    double nowMs,
    const std::vector<FlightWindowSpec>& incoming,
    const std::vector<FlightWindowSpec>& outgoing) {
    latestTransactionId_ = transactionId;

    // Any previous Incoming track not listed in the new incoming or outgoing set was an incomplete/superseded
    // incoming handoff that was cancelled before completion; drop it only if not re-routed. Any existing Outgoing
    // track belonging to another strip card continues smoothly to its strip slot unless re-targeted here.
    auto listedInNew = [&](WindowId hw) noexcept {
        for (const auto& s : incoming) if (s.hwnd == hw) return true;
        for (const auto& s : outgoing) if (s.hwnd == hw) return true;
        return false;
    };

    tracks_.erase(std::remove_if(tracks_.begin(), tracks_.end(), [&](const Track& t) noexcept {
        return t.role == FlightRole::Incoming && !listedInNew(t.spec.hwnd);
    }), tracks_.end());

    const double outStartMs = config_.faults.delayOutgoingOneFrame ? (nowMs + 16.7) : nowMs;
    for (const auto& s : outgoing) {
        upsertTrack(s, FlightRole::Outgoing, transactionId, outStartMs, nowMs);
    }
    for (const auto& s : incoming) {
        upsertTrack(s, FlightRole::Incoming, transactionId, nowMs, nowMs);
    }
}

void FlightController::startStow(
    uint64_t transactionId,
    double nowMs,
    const std::vector<FlightWindowSpec>& stowing) {
    latestTransactionId_ = transactionId;
    auto listedInStow = [&](WindowId hw) noexcept {
        for (const auto& s : stowing) if (s.hwnd == hw) return true;
        return false;
    };
    tracks_.erase(std::remove_if(tracks_.begin(), tracks_.end(), [&](const Track& t) noexcept {
        return t.role == FlightRole::Incoming && !listedInStow(t.spec.hwnd);
    }), tracks_.end());

    for (const auto& s : stowing) {
        upsertTrack(s, FlightRole::Stowing, transactionId, nowMs, nowMs);
    }
}

void FlightController::retargetGroup(
    GroupId groupId,
    uint64_t transactionId,
    double nowMs,
    FlightRole newRole,
    const std::vector<FlightWindowSpec>& specs) {
    for (const auto& s : specs) {
        if (s.groupId != groupId) continue;
        if (isWindowTracked(s.hwnd)) {
            upsertTrack(s, newRole, transactionId, nowMs, nowMs);
        }
    }
    auto inGroupSpecs = [&](WindowId hw) noexcept {
        for (const auto& s : specs) {
            if (s.groupId == groupId && s.hwnd == hw) return true;
        }
        return false;
    };
    tracks_.erase(std::remove_if(tracks_.begin(), tracks_.end(), [&](const Track& t) noexcept {
        return t.spec.groupId == groupId && !inGroupSpecs(t.spec.hwnd);
    }), tracks_.end());
}

void FlightController::retargetOutgoingStripMotion(
    double nowMs,
    float stripTilt,
    float stripSlideX,
    bool stripVisible) {
    if (config_.reducedMotion) return;
    const float targetTilt = stripVisible ? std::clamp(stripTilt, 0.0f, 1.0f) : 1.0f;
    const float targetSlideX = stripSlideX;
    const motion::MotionSpec curve = effectiveSpec();
    const float speedMult = config_.speedMultiplier;
    const float clampedSpeed = std::clamp(speedMult, 0.25f, 3.0f);
    for (auto& t : tracks_) {
        if (t.role != FlightRole::Outgoing && t.role != FlightRole::Stowing) continue;
        if (t.stage != FlightTrackStage::Flying) continue;
        if (std::fabs(t.spec.destTilt - targetTilt) <= 1e-3f &&
            std::fabs(t.spec.destSlideX - targetSlideX) <= 0.5f) {
            continue;
        }
        const double remMs = (t.startTimeMs + t.durationMs) - nowMs;
        if (remMs <= 8.0) continue; // Do not push landing past deadline when nearly settled.
        t.tilt.advance(nowMs);
        t.slideX.advance(nowMs);
        const float rawRemMs = static_cast<float>(remMs * static_cast<double>(clampedSpeed));
        t.spec.destTilt = targetTilt;
        t.spec.destSlideX = targetSlideX;
        t.tilt.animateTo(targetTilt, nowMs, curve, speedMult, rawRemMs, t.tilt.isActive());
        t.slideX.animateTo(targetSlideX, nowMs, curve, speedMult, rawRemMs, t.slideX.isActive());
    }
}

FlightTickEvents FlightController::tick(double nowMs, uint64_t currentDwmFlushCount) {
    FlightTickEvents ev{};
    if (tracks_.empty()) return ev;

    auto isTrackMoving = [&](const Track& t) noexcept {
        return t.left.isActive() || t.top.isActive() || t.width.isActive() || t.height.isActive() ||
            t.tilt.isActive() || t.radius.isActive() || t.slideX.isActive() ||
            t.pivotOffsetX.isActive() || t.progress.isActive() || (nowMs < t.startTimeMs);
    };

    // Step 1: advance all animated properties to nowMs without per-frame map allocations.
    bool anyOutgoingSettled = false;
    for (auto& t : tracks_) {
        bool c = false;
        c = t.left.advance(nowMs) || c;
        c = t.top.advance(nowMs) || c;
        c = t.width.advance(nowMs) || c;
        c = t.height.advance(nowMs) || c;
        c = t.tilt.advance(nowMs) || c;
        c = t.radius.advance(nowMs) || c;
        c = t.slideX.advance(nowMs) || c;
        c = t.pivotOffsetX.advance(nowMs) || c;
        c = t.progress.advance(nowMs) || c;
        if (c) ev.visualChanged = true;

        if ((t.role == FlightRole::Outgoing || t.role == FlightRole::Stowing) && !isTrackMoving(t)) {
            anyOutgoingSettled = true;
        }
    }

    // Step 2: outgoing/stowing groups whose tracks all settled hand back to StripOverlay on this same tick.
    if (anyOutgoingSettled) {
        auto outgoingGroupHasMovingTrack = [&](GroupId gid) noexcept {
            for (const auto& tr : tracks_) {
                if ((tr.role == FlightRole::Outgoing || tr.role == FlightRole::Stowing) &&
                    tr.spec.groupId == gid && isTrackMoving(tr)) {
                    return true;
                }
            }
            return false;
        };

        for (auto it = tracks_.begin(); it != tracks_.end();) {
            if ((it->role == FlightRole::Outgoing || it->role == FlightRole::Stowing) &&
                !outgoingGroupHasMovingTrack(it->spec.groupId)) {
                FlightLandedGroup* entry = nullptr;
                for (auto& lg : ev.outgoingLanded) {
                    if (lg.groupId == it->spec.groupId) {
                        entry = &lg;
                        break;
                    }
                }
                if (!entry) {
                    ev.outgoingLanded.push_back(FlightLandedGroup{});
                    entry = &ev.outgoingLanded.back();
                    entry->groupId = it->spec.groupId;
                    entry->role = it->role;
                    entry->transactionId = it->transactionId;
                }
                entry->hwnds.push_back(it->spec.hwnd);
                ev.visualChanged = true;
                it = tracks_.erase(it);
            } else {
                ++it;
            }
        }
        if (ev.outgoingLanded.size() > 1) {
            std::sort(ev.outgoingLanded.begin(), ev.outgoingLanded.end(),
                [](const FlightLandedGroup& a, const FlightLandedGroup& b) noexcept {
                    return a.groupId < b.groupId;
                });
        }
    }

    // Step 3: handle incoming landings and 2-DwmFlush handoff completion.
    const uint64_t requiredFlushes = config_.faults.earlyDropBeforeTwoFlushes ? 1ULL : 2ULL;
    for (auto it = tracks_.begin(); it != tracks_.end();) {
        if (it->role != FlightRole::Incoming) {
            ++it;
            continue;
        }
        const bool moving =
            it->left.isActive() || it->top.isActive() || it->width.isActive() || it->height.isActive() ||
            it->tilt.isActive() || it->radius.isActive() || it->slideX.isActive() ||
            it->pivotOffsetX.isActive() || it->progress.isActive() || (nowMs < it->startTimeMs);

        if (it->stage == FlightTrackStage::Flying && !moving) {
            if (it->transactionId != latestTransactionId_) {
                // Superseded incoming track that was never restored: prune so it cannot pin isAnimating() forever.
                ev.visualChanged = true;
                it = tracks_.erase(it);
                continue;
            }
            if (!it->restoreRequested) {
                it->restoreRequested = true;
                ev.incomingReadyToRestore.push_back(FlightHandoffRequest{
                    it->spec.hwnd, it->spec.groupId, it->transactionId,
                    it->spec.isTranslucent, it->spec.isUlw, it->spec.activateOnLand
                });
            }
            ++it;
            continue;
        }

        if (it->stage == FlightTrackStage::WaitingHandoffFlushes &&
            currentDwmFlushCount >= it->handoffStartFlush &&
            (currentDwmFlushCount - it->handoffStartFlush) >= requiredFlushes) {
            ev.handoffReadyToDrop.push_back(FlightHandoffRequest{
                it->spec.hwnd, it->spec.groupId, it->transactionId,
                it->spec.isTranslucent, it->spec.isUlw, it->spec.activateOnLand
            });
            ev.visualChanged = true;
            it = tracks_.erase(it);
            continue;
        }
        ++it;
    }

    return ev;
}

bool FlightController::markIncomingRestored(WindowId hwnd, uint64_t transactionId, uint64_t currentDwmFlushCount) {
    for (auto& t : tracks_) {
        if (t.spec.hwnd != hwnd) continue;
        if (t.role != FlightRole::Incoming || t.transactionId != transactionId) return false;
        t.stage = FlightTrackStage::WaitingHandoffFlushes;
        t.handoffStartFlush = currentDwmFlushCount;
        if (t.spec.isTranslucent || t.spec.isUlw) {
            t.omitQuadAtT1 = !config_.faults.doubleBlendTranslucentAtT1;
            t.shadowSuppressed = true;
        } else {
            t.shadowSuppressed = !config_.faults.keepShadowAtT1;
        }
        return true;
    }
    return false;
}

bool FlightController::removeWindow(WindowId hwnd) {
    const auto old = tracks_.size();
    tracks_.erase(std::remove_if(tracks_.begin(), tracks_.end(), [&](const Track& t) {
        return t.spec.hwnd == hwnd;
    }), tracks_.end());
    return tracks_.size() != old;
}

bool FlightController::removeGroup(GroupId groupId) {
    const auto old = tracks_.size();
    tracks_.erase(std::remove_if(tracks_.begin(), tracks_.end(), [&](const Track& t) {
        return t.spec.groupId == groupId;
    }), tracks_.end());
    return tracks_.size() != old;
}

void FlightController::cancelTransaction(uint64_t transactionId) {
    tracks_.erase(std::remove_if(tracks_.begin(), tracks_.end(), [&](const Track& t) {
        return t.transactionId == transactionId;
    }), tracks_.end());
}

void FlightController::clear() {
    tracks_.clear();
}

bool FlightController::isAnimating() const noexcept {
    return !tracks_.empty();
}

bool FlightController::isWindowTracked(WindowId hwnd) const noexcept {
    return std::any_of(tracks_.begin(), tracks_.end(), [&](const Track& t) { return t.spec.hwnd == hwnd; });
}

bool FlightController::isWindowWaitingHandoff(WindowId hwnd) const noexcept {
    return std::any_of(tracks_.begin(), tracks_.end(), [&](const Track& t) {
        return t.spec.hwnd == hwnd && t.stage == FlightTrackStage::WaitingHandoffFlushes;
    });
}

bool FlightController::isGroupTracked(GroupId groupId) const noexcept {
    return std::any_of(tracks_.begin(), tracks_.end(), [&](const Track& t) { return t.spec.groupId == groupId; });
}

std::vector<FlightRenderItem> FlightController::buildRenderList() const {
    std::vector<FlightRenderItem> out;
    out.reserve(tracks_.size());
    for (const auto& t : tracks_) {
        if (t.omitQuadAtT1) continue;
        FlightRenderItem item{};
        item.hwnd = t.spec.hwnd;
        item.groupId = t.spec.groupId;
        item.layerIndex = t.spec.layerIndex;
        item.layerCount = t.spec.layerCount;
        item.role = t.role;
        item.stage = t.stage;
        item.transactionId = t.transactionId;
        const float l = t.left.value();
        const float tp = t.top.value();
        const float w = std::max(1.0f, t.width.value());
        const float h = std::max(1.0f, t.height.value());
        item.rect = { l, tp, l + w, tp + h };
        item.tilt = config_.reducedMotion ? 0.0f : std::clamp(t.tilt.value(), 0.0f, 1.0f);
        item.radius = std::max(0.0f, t.radius.value());
        item.slideX = config_.reducedMotion ? 0.0f : t.slideX.value();
        item.pivotOffsetX = config_.reducedMotion ? 0.0f : t.pivotOffsetX.value();
        item.opacity = config_.reducedMotion ? std::clamp(t.progress.value(), 0.0f, 1.0f) : 1.0f;
        item.contentOpacity = std::clamp(t.spec.contentOpacity, 0.0f, 1.0f);
        item.hasColorKey = t.spec.hasColorKey;
        item.colorKeyRgb = t.spec.colorKeyRgb;
        item.hasDwmShadow = t.spec.hasDwmShadow;
        item.activateOnLand = t.spec.activateOnLand;
        item.shadowSuppressed = t.shadowSuppressed || !t.spec.hasDwmShadow;
        if (t.role == FlightRole::Incoming && !item.shadowSuppressed) {
            const float p = std::clamp(t.progress.value(), 0.0f, 1.0f);
            item.shadowRamp = std::clamp((p - 0.5f) * 2.0f, 0.0f, 1.0f);
        } else {
            item.shadowRamp = 0.0f;
        }
        out.push_back(item);
    }

    // Section 3: incoming flies above outgoing; within each group, bottom layer -> top layer.
    std::stable_sort(out.begin(), out.end(), [](const FlightRenderItem& a, const FlightRenderItem& b) {
        const int rankA = (a.role == FlightRole::Incoming) ? 1 : 0;
        const int rankB = (b.role == FlightRole::Incoming) ? 1 : 0;
        if (rankA != rankB) return rankA < rankB;
        if (a.groupId != b.groupId) return a.groupId < b.groupId;
        if (a.layerIndex != b.layerIndex) return a.layerIndex < b.layerIndex;
        return a.hwnd < b.hwnd;
    });
    return out;
}

bool FlightController::snapshotTrack(WindowId hwnd, FlightTrackSnapshot& out) const noexcept {
    for (const auto& t : tracks_) {
        if (t.spec.hwnd != hwnd) continue;
        out.hwnd = t.spec.hwnd;
        out.groupId = t.spec.groupId;
        out.role = t.role;
        out.stage = t.stage;
        out.transactionId = t.transactionId;
        const float l = t.left.value();
        const float tp = t.top.value();
        const float w = std::max(1.0f, t.width.value());
        const float h = std::max(1.0f, t.height.value());
        out.rect = { l, tp, l + w, tp + h };
        out.vx = t.left.velocity();
        out.vy = t.top.velocity();
        out.vw = t.width.velocity();
        out.vh = t.height.velocity();
        out.tilt = t.tilt.value();
        out.vtilt = t.tilt.velocity();
        out.radius = t.radius.value();
        out.vradius = t.radius.velocity();
        out.shadowSuppressed = t.shadowSuppressed;
        out.omitQuadAtT1 = t.omitQuadAtT1;
        out.startTimeMs = t.startTimeMs;
        out.durationMs = t.durationMs;
        return true;
    }
    return false;
}

std::vector<WindowId> FlightController::trackedWindowsForRole(FlightRole role) const {
    std::vector<WindowId> out;
    for (const auto& t : tracks_) {
        if (t.role == role) out.push_back(t.spec.hwnd);
    }
    return out;
}

} // namespace stagedeck::core
