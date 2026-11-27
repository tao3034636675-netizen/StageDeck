#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace stagedeck::motion {

struct MotionSample {
    float value = 0.0f;
    float derivative = 0.0f;
};

struct CubicBezier {
    float x1 = 0.0f;
    float y1 = 0.0f;
    float x2 = 1.0f;
    float y2 = 1.0f;

    float sampleX(float u) const noexcept {
        const float inv = 1.0f - u;
        return 3.0f * inv * inv * u * x1 + 3.0f * inv * u * u * x2 + u * u * u;
    }

    float sampleDX(float u) const noexcept {
        const float inv = 1.0f - u;
        return 3.0f * inv * inv * x1 + 6.0f * inv * u * (x2 - x1) + 3.0f * u * u * (1.0f - x2);
    }

    float sampleY(float u) const noexcept {
        const float inv = 1.0f - u;
        return 3.0f * inv * inv * u * y1 + 3.0f * inv * u * u * y2 + u * u * u;
    }

    float sampleDY(float u) const noexcept {
        const float inv = 1.0f - u;
        return 3.0f * inv * inv * y1 + 6.0f * inv * u * (y2 - y1) + 3.0f * u * u * (1.0f - y2);
    }

    float solveU(float t) const noexcept {
        float u = t;
        for (int i = 0; i < 6; ++i) {
            const float err = sampleX(u) - t;
            if (std::fabs(err) < 1e-6f) break;
            const float dx = sampleDX(u);
            if (std::fabs(dx) < 1e-6f) break;
            u = std::clamp(u - err / dx, 0.0f, 1.0f);
        }

        // Bisection refinement guarantees monotonic convergence even near vertical tangents.
        if (std::fabs(sampleX(u) - t) > 1e-5f) {
            float lo = 0.0f;
            float hi = 1.0f;
            u = t;
            for (int i = 0; i < 16; ++i) {
                const float x = sampleX(u);
                if (std::fabs(x - t) < 1e-6f) break;
                if (x < t) lo = u; else hi = u;
                u = 0.5f * (lo + hi);
            }
        }
        return u;
    }

    float derivativeAt0() const noexcept {
        if (x1 > 1e-4f) return y1 / x1;
        if (y1 <= 1e-4f && x2 > 1e-4f) return y2 / x2;
        return 0.0f;
    }

    float derivativeAt1() const noexcept {
        const float dx = 1.0f - x2;
        if (dx > 1e-4f) return (1.0f - y2) / dx;
        if ((1.0f - y2) <= 1e-4f && (1.0f - x1) > 1e-4f) return (1.0f - y1) / (1.0f - x1);
        return 0.0f;
    }

    // Evaluate y(t) for normalized time t in [0, 1] via Newton-Raphson + bisection fallback.
    float eval(float t) const noexcept {
        t = std::clamp(t, 0.0f, 1.0f);
        if (t <= 0.0f) return 0.0f;
        if (t >= 1.0f) return 1.0f;
        return sampleY(solveU(t));
    }

    // Single-pass value + exact analytic derivative dy/dt = (dy/du) / (dx/du).
    MotionSample evalWithDerivative(float t) const noexcept {
        t = std::clamp(t, 0.0f, 1.0f);
        if (t <= 0.0f) return { 0.0f, derivativeAt0() };
        if (t >= 1.0f) return { 1.0f, derivativeAt1() };
        const float u = solveU(t);
        const float y = sampleY(u);
        const float dx = sampleDX(u);
        float d = 0.0f;
        if (std::fabs(dx) > 1e-6f) {
            d = sampleDY(u) / dx;
        } else {
            constexpr float eps = 1e-4f;
            const float t0 = std::max(0.0f, t - eps);
            const float t1 = std::min(1.0f, t + eps);
            d = (t1 > t0) ? ((eval(t1) - eval(t0)) / (t1 - t0)) : 0.0f;
        }
        return { y, d };
    }
};

struct MotionSpec {
    float durationMs = 0.0f;
    CubicBezier bezier{};
    bool usePowerCurve = false;
    float powerExponent = 1.0f;

    float sample(float t) const noexcept {
        t = std::clamp(t, 0.0f, 1.0f);
        if (usePowerCurve) {
            return std::pow(t, powerExponent);
        }
        return bezier.eval(t);
    }

    MotionSample sampleWithDerivative(float t) const noexcept {
        t = std::clamp(t, 0.0f, 1.0f);
        if (usePowerCurve) {
            if (t <= 0.0f) {
                return { 0.0f, (powerExponent <= 1.0f) ? 1.0f : 0.0f };
            }
            const float val = std::pow(t, powerExponent);
            const float deriv = (t > 1e-6f)
                ? (powerExponent * val / t)
                : (powerExponent * std::pow(t, powerExponent - 1.0f));
            return { val, deriv };
        }
        return bezier.evalWithDerivative(t);
    }

    static constexpr MotionSpec reducedMotionFade(float fadeMs = 120.0f) noexcept {
        return MotionSpec{ fadeMs, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f };
    }
};

// Centralized animation timing and easing tokens (Section 11.4).
struct MotionTokens {
    MotionSpec slideIn    { 640.0f, {0.41f, 0.53f, 0.01f, 0.96f}, false, 1.0f };
    MotionSpec tilt       { 190.0f, {0.30f, 0.80f, 0.52f, 0.86f}, false, 1.0f };
    MotionSpec slideOut   { 183.0f, {0.00f, 0.00f, 1.00f, 1.00f}, true,  1.5f };
    MotionSpec hover      { 210.0f, {0.42f, 0.00f, 0.58f, 1.00f}, false, 1.0f };
    MotionSpec scroll     { 355.0f, {0.49f, 0.37f, 0.02f, 0.99f}, false, 1.0f };
    MotionSpec launch     { 430.0f, {0.10f, 0.30f, 0.35f, 0.98f}, false, 1.0f };
    MotionSpec dragShrink { 350.0f, {0.43f, 0.44f, 0.07f, 0.92f}, false, 1.0f };
    MotionSpec dragExpand { 350.0f, {0.43f, 0.44f, 0.07f, 0.92f}, false, 1.0f };
    MotionSpec newCardFly { 270.0f, {0.00f, 0.00f, 0.58f, 1.00f}, false, 1.0f };
    MotionSpec dragCancel { 250.0f, {0.10f, 0.30f, 0.35f, 0.98f}, false, 1.0f };

    float mergeIconDelayMs        = 33.0f;
    float mergeGhostRemoveDelayMs = 140.0f;
    float edgeTriggerDelayMs      = 80.0f;
    float leaveHoldDelayMs        = 60.0f;
    float reducedMotionFadeMs     = 120.0f;
    float speedMultiplier         = 1.0f;
};

inline constexpr MotionTokens kDefaultMotion{};

} // namespace stagedeck::motion
