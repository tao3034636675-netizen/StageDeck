#pragma once

#include "common/LayoutTokens.h"
#include "common/Types.h"

#include <algorithm>
#include <cmath>

namespace stagedeck::core {

// Pure C++20 Section 3.1 / 3.2 / 3.4 card-strip geometry calculations in physical pixels.
struct SlotGeometry {
    int   visibleCount = 0;
    float cardMaxW     = 0.0f;
    float cardMaxH     = 0.0f;
    float gap          = 0.0f;
    float pitch        = 0.0f;
    float listH        = 0.0f;
    float top0         = 0.0f;
    float leftPx       = 0.0f;
    float axisPx       = 0.0f;
};

// Computes how many cards fit on screen (never compressing cards, per Section 3.1) and vertical centering.
inline SlotGeometry computeSlotGeometry(
    int screenHeightPx,
    float dpiScale,
    int groupCount,
    const layout::LayoutTokens& tokens = layout::kDefaultLayout,
    int screenWidthPx = 0) noexcept {
    SlotGeometry g{};
    const float safeDpi = (std::isfinite(dpiScale) && dpiScale > 0.25f) ? dpiScale : 1.0f;
    g.cardMaxH = std::round(tokens.cardMaxHeightDip * safeDpi);
    g.cardMaxW = std::round(tokens.cardMaxWidthDip() * safeDpi);
    g.gap      = std::round(tokens.cardGapDip * safeDpi);
    g.pitch    = g.cardMaxH + g.gap;
    const float edgeInsetPx = std::round(tokens.cardLeftDip * safeDpi);
    if (tokens.rightSide && screenWidthPx > 0) {
        g.axisPx = static_cast<float>(screenWidthPx) - edgeInsetPx;
        g.leftPx = g.axisPx - g.cardMaxW;
    } else {
        g.axisPx = edgeInsetPx;
        g.leftPx = edgeInsetPx;
    }

    // Section 3.1: If the screen cannot fit maxVisibleCards, reduce visible count rather than shrinking cards.
    int maxFitting = 1;
    if (g.pitch > 0.5f && screenHeightPx > static_cast<int>(g.cardMaxH)) {
        maxFitting = 1 + static_cast<int>(std::floor((static_cast<float>(screenHeightPx) - g.cardMaxH) / g.pitch));
    }
    const int cappedMax = std::clamp(tokens.maxVisibleCards, 1, maxFitting);
    g.visibleCount = std::clamp(groupCount, 0, cappedMax);

    if (g.visibleCount <= 0) return g;
    g.listH = static_cast<float>(g.visibleCount) * g.cardMaxH + static_cast<float>(g.visibleCount - 1) * g.gap;
    g.top0  = (static_cast<float>(screenHeightPx) - g.listH) * 0.5f;
    return g;
}

inline RectF computeSlotBox(const SlotGeometry& g, int slotIndex) noexcept {
    const float top = g.top0 + g.pitch * static_cast<float>(slotIndex);
    return RectF{ g.leftPx, top, g.leftPx + g.cardMaxW, top + g.cardMaxH };
}

// Section 3.2 single-window card fitting: aspect-preserved, left-aligned, bottom-aligned inside slot.
inline RectF fitSingleCardInSlot(const RectF& slotBox, float winW, float winH) noexcept {
    if (winW <= 0.0f || winH <= 0.0f) return slotBox;
    const float maxW = slotBox.width();
    const float maxH = slotBox.height();
    const float scale = std::min(maxW / winW, maxH / winH);
    const float w = winW * scale;
    const float h = winH * scale;
    return RectF{ slotBox.left, slotBox.bottom - h, slotBox.left + w, slotBox.bottom };
}

// Section 3.4 multi-window layer box scaling (bottom=0 -> top=k).
inline float groupLayerScale(int layerIndexFromBottom, const layout::LayoutTokens& tokens = layout::kDefaultLayout) noexcept {
    if (layerIndexFromBottom <= 0) return 1.0f;
    if (layerIndexFromBottom >= 6) return tokens.layerScaleMin;
    return std::max(tokens.layerScaleMin, 1.0f - tokens.layerScaleStep * static_cast<float>(layerIndexFromBottom));
}

} // namespace stagedeck::core
