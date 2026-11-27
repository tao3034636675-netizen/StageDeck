#pragma once

#include <algorithm>
#include <cmath>

namespace stagedeck::core {

// Second-order damped spring integrator sub-stepped to <= 2 ms for framerate-independent fluid viscosity.
struct ViscousSpring {
    float value = 0.0f;
    float velocity = 0.0f;
    float target = 0.0f;
    float omega = 14.5f;
    float zeta = 0.66f;
    bool active = false;

    void snap(float v) noexcept {
        value = v;
        target = v;
        velocity = 0.0f;
        active = false;
    }

    void animateTo(float newTarget, float newOmega, float newZeta) noexcept {
        if (!std::isfinite(newTarget) || !std::isfinite(newOmega) || !std::isfinite(newZeta)) return;
        target = newTarget;
        omega = std::clamp(newOmega, 4.0f, 45.0f);
        zeta = std::clamp(newZeta, 0.35f, 1.50f);
        if (std::fabs(target - value) > 1e-4f || std::fabs(velocity) > 1e-3f) {
            active = true;
        }
    }

    bool advance(double dtSec) noexcept {
        if (!active) return false;
        dtSec = std::clamp(dtSec, 0.0, 0.05);
        if (dtSec <= 1e-6) return false;

        const int steps = std::max(1, static_cast<int>(std::ceil(dtSec / 0.002)));
        const float h = static_cast<float>(dtSec / static_cast<double>(steps));
        const float w2 = omega * omega;
        const float c = 2.0f * zeta * omega;
        for (int i = 0; i < steps; ++i) {
            const float acc = -w2 * (value - target) - c * velocity;
            velocity += acc * h;
            value += velocity * h;
        }
        if (std::fabs(value - target) < 8e-4f && std::fabs(velocity) < 7.5e-3f) {
            snap(target);
        }
        return true;
    }
};

} // namespace stagedeck::core
