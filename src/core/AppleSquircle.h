#pragma once

#include "common/LayoutTokens.h"
#include "common/Types.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace stagedeck::core {

// Generates a clockwise closed contour for an Apple-style continuous-curvature squircle.
// Instead of joining straight edges directly to circular arcs (which creates a curvature jump),
// each corner eases smoothly over run-in p = radius * smoothRatio using a superellipse profile
// (1 - X)^n + (1 - Y)^n = 1 where kappa(0) = 0 and dkappa/ds(0) = 0 for n > 2.
inline std::vector<layout::Point2F> buildAppleSquircleContour(
    const RectF& rect,
    float radiusPx,
    float smoothRatio = 1.65f,
    float exponent = 3.8f,
    int halfCornerSteps = 12) {
    std::vector<layout::Point2F> pts;
    if (!std::isfinite(rect.left) || !std::isfinite(rect.top) ||
        !std::isfinite(rect.right) || !std::isfinite(rect.bottom)) {
        return pts;
    }
    const float w = rect.width();
    const float h = rect.height();
    if (w <= 0.5f || h <= 0.5f) return pts;

    const float safeRadius = std::isfinite(radiusPx) ? std::max(0.0f, radiusPx) : 0.0f;
    const float safeSmooth = std::isfinite(smoothRatio) ? std::max(1.0f, smoothRatio) : 1.65f;
    const float safeExp = std::isfinite(exponent) ? exponent : 3.8f;

    const float maxP = std::min(w, h) * 0.48f;
    const float p = std::clamp(safeRadius * safeSmooth, 0.0f, maxP);
    if (p <= 0.25f) {
        return {
            { rect.left, rect.top },
            { rect.right, rect.top },
            { rect.right, rect.bottom },
            { rect.left, rect.bottom },
        };
    }

    const int steps = std::clamp(halfCornerSteps, 4, 32);
    const float n = std::clamp(safeExp, 2.2f, 6.0f);
    const float invN = 1.0f / n;
    const float c = std::pow(0.5f, invN); // 2^(-1/n) diagonal split point

    // Exploit 8-fold superellipse symmetry: compute one eighth-corner once and mirror across all 4 corners.
    std::array<float, 33> halfU{};
    std::array<float, 33> halfV{};
    halfU[0] = 0.0f;
    halfV[0] = 1.0f;
    for (int i = 1; i < steps; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(steps);
        const float Y = c * t;
        const float X = std::pow(std::max(0.0f, 1.0f - std::pow(Y, n)), invN);
        halfU[static_cast<size_t>(i)] = 1.0f - X;
        halfV[static_cast<size_t>(i)] = 1.0f - Y;
    }
    halfU[static_cast<size_t>(steps)] = 1.0f - c;
    halfV[static_cast<size_t>(steps)] = 1.0f - c;

    pts.reserve(static_cast<size_t>(4 * (2 * steps + 1)));

    auto emitCorner = [&](float cx, float cy, float ux, float uy, float vx, float vy) {
        const float uxp = ux * p;
        const float uyp = uy * p;
        const float vxp = vx * p;
        const float vyp = vy * p;
        // First half: straight entry along edge (u=0, v=1) smoothly bending to 45 deg diagonal (1-c, 1-c)
        for (int i = 0; i <= steps; ++i) {
            const float u = halfU[static_cast<size_t>(i)];
            const float v = halfV[static_cast<size_t>(i)];
            pts.push_back(layout::Point2F{ cx + u * uxp + v * vxp, cy + u * uyp + v * vyp });
        }
        // Second half: exact mirror (u', v') = (v, u) from diagonal out to exit tangent (u=1, v=0)
        for (int i = steps - 1; i >= 0; --i) {
            const float u = halfV[static_cast<size_t>(i)];
            const float v = halfU[static_cast<size_t>(i)];
            pts.push_back(layout::Point2F{ cx + u * uxp + v * vxp, cy + u * uyp + v * vyp });
        }
    };

    // Clockwise perimeter starting along Top-Left entry (left, top + p)
    emitCorner(rect.left,  rect.top,     1.0f,  0.0f,  0.0f,  1.0f); // TL
    emitCorner(rect.right, rect.top,     0.0f,  1.0f, -1.0f,  0.0f); // TR
    emitCorner(rect.right, rect.bottom, -1.0f,  0.0f,  0.0f, -1.0f); // BR
    emitCorner(rect.left,  rect.bottom,  0.0f, -1.0f,  1.0f,  0.0f); // BL
    return pts;
}

// Samples one point in a normalized unit corner Quadrant [0, 1]^2 where
// s = 0 is the entry tangent (x=0, y=1) and s = 1 is the exit tangent (x=1, y=0).
inline layout::Point2F sampleAppleSquircleCornerNormalized(
    float s,
    float exponent = 3.8f) noexcept {
    s = std::clamp(s, 0.0f, 1.0f);
    const float n = std::clamp(exponent, 2.2f, 6.0f);
    const float invN = 1.0f / n;
    const float c = std::pow(0.5f, invN);
    if (s <= 0.5f) {
        const float t = s * 2.0f;
        const float Y = c * t;
        const float X = std::pow(std::max(0.0f, 1.0f - std::pow(Y, n)), invN);
        return { 1.0f - X, 1.0f - Y };
    }
    const float t = (s - 0.5f) * 2.0f;
    const float X = c * (1.0f - t);
    const float Y = std::pow(std::max(0.0f, 1.0f - std::pow(X, n)), invN);
    return { 1.0f - X, 1.0f - Y };
}

// Discrete Menger curvature through 3 ordered points (1 / circumradius).
inline float computeMengerCurvature(
    const layout::Point2F& a,
    const layout::Point2F& b,
    const layout::Point2F& c) noexcept {
    const float abx = b.x - a.x;
    const float aby = b.y - a.y;
    const float bcx = c.x - b.x;
    const float bcy = c.y - b.y;
    const float acx = c.x - a.x;
    const float acy = c.y - a.y;
    const float lenAb = std::hypot(abx, aby);
    const float lenBc = std::hypot(bcx, bcy);
    const float lenAc = std::hypot(acx, acy);
    const float denom = lenAb * lenBc * lenAc;
    if (denom <= 1e-8f) return 0.0f;
    const float cross = std::fabs(abx * acy - aby * acx);
    return (2.0f * cross) / denom;
}

} // namespace stagedeck::core
