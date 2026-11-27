#pragma once

#include "common/MotionTokens.h"

#include <algorithm>
#include <cmath>

namespace stagedeck::core {

inline float sampleSpecDerivative0(const motion::MotionSpec& spec) noexcept {
    if (spec.usePowerCurve) {
        return (spec.powerExponent <= 1.0f) ? 1.0f : 0.0f;
    }
    return spec.bezier.derivativeAt0();
}

inline float sampleSpecDerivative(const motion::MotionSpec& spec, float t) noexcept {
    return spec.sampleWithDerivative(t).derivative;
}

// QPC-time driven scalar animation supporting exact MotionSpec curves from rest
// and C1 (position + velocity) continuous retargeting/reversal on mid-flight interruption.
class AnimatedScalar {
public:
    explicit AnimatedScalar(float initial = 0.0f) noexcept
        : value_(initial), startValue_(initial), targetValue_(initial) {}

    void snap(float v) noexcept {
        value_ = v;
        startValue_ = v;
        targetValue_ = v;
        velocity_ = 0.0f;
        startVelocity_ = 0.0f;
        active_ = false;
        useHermiteBlend_ = false;
    }

    void animateTo(
        float newTarget,
        double nowMs,
        const motion::MotionSpec& spec,
        float speedMultiplier = 1.0f,
        float overrideDurationMs = -1.0f,
        bool preserveCurrentVelocity = false) noexcept {
        if (!std::isfinite(newTarget) || !std::isfinite(nowMs) || !std::isfinite(speedMultiplier)) {
            return;
        }
        if (active_) {
            advance(nowMs);
        }
        if (active_ && std::fabs(newTarget - targetValue_) < 1e-5f) {
            return;
        }
        if (!active_ && std::fabs(newTarget - value_) < 1e-5f) {
            snap(newTarget);
            return;
        }

        const float clampedSpeed = std::clamp(speedMultiplier, 0.25f, 3.0f);
        const float rawDur = (overrideDurationMs >= 0.0f) ? overrideDurationMs : spec.durationMs;
        const float effDur = rawDur / clampedSpeed;
        if (effDur <= 1e-3f) {
            snap(newTarget);
            return;
        }

        const bool wasMoving = active_ && std::fabs(velocity_) > 1e-4f;
        startValue_ = value_;
        targetValue_ = newTarget;
        startVelocity_ = wasMoving ? velocity_ : 0.0f;
        // When preserveCurrentVelocity is requested (even from rest, velocity=0), the Hermite blend enforces
        // C1 slope continuity at t=0+ rather than jumping to the curve's non-zero initial derivative.
        useHermiteBlend_ = wasMoving || preserveCurrentVelocity;
        startTimeMs_ = nowMs;
        durationMs_ = effDur;
        spec_ = spec;
        active_ = true;
    }

    // Returns true if the animation was active and updated on this step.
    bool advance(double nowMs) noexcept {
        if (!active_) return false;
        const double elapsed = nowMs - startTimeMs_;
        if (elapsed <= 0.0) {
            value_ = startValue_;
            velocity_ = startVelocity_;
            return true;
        }
        if (elapsed >= static_cast<double>(durationMs_)) {
            value_ = targetValue_;
            velocity_ = 0.0f;
            active_ = false;
            useHermiteBlend_ = false;
            return true;
        }

        const float t = static_cast<float>(elapsed / static_cast<double>(durationMs_));
        const float durSec = durationMs_ * 0.001f;
        const float delta = targetValue_ - startValue_;
        const motion::MotionSample sample = spec_.sampleWithDerivative(t);
        const float p = sample.value;
        const float dpdt = sample.derivative;

        if (!useHermiteBlend_) {
            value_ = startValue_ + delta * p;
            velocity_ = (delta * dpdt) / durSec;
        } else {
            // Exact C1 blend: matches startValue_ and startVelocity_ at t=0, lands at targetValue_ at t=1.
            const float b0 = delta * sampleSpecDerivative0(spec_);
            const float coeff = startVelocity_ * durSec - b0;
            const float inv = 1.0f - t;
            const float h = t * inv * inv;
            const float dhdt = inv * (1.0f - 3.0f * t);
            value_ = startValue_ + delta * p + coeff * h;
            velocity_ = (delta * dpdt + coeff * dhdt) / durSec;
        }
        return true;
    }

    float value() const noexcept { return value_; }
    float velocity() const noexcept { return velocity_; }
    float target() const noexcept { return targetValue_; }
    bool isActive() const noexcept { return active_; }

private:
    float value_ = 0.0f;
    float velocity_ = 0.0f;
    float startValue_ = 0.0f;
    float targetValue_ = 0.0f;
    float startVelocity_ = 0.0f;
    double startTimeMs_ = 0.0;
    float durationMs_ = 0.0f;
    motion::MotionSpec spec_{};
    bool active_ = false;
    bool useHermiteBlend_ = false;
};

} // namespace stagedeck::core
