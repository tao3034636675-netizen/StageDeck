#pragma once

#include "core/SlotLayout.h"

namespace stagedeck::core {

inline RectF computeCardLayer(
    const RectF& slot, float sourceWidth, float sourceHeight, int fromBottom, int layerCount,
    const layout::LayoutTokens& tokens = layout::kDefaultLayout) noexcept {
    if (layerCount == 1) {
        RectF r = fitSingleCardInSlot(slot, sourceWidth, sourceHeight);
        if (tokens.rightSide) {
            const float dx = slot.right - r.right;
            r.left += dx;
            r.right += dx;
        }
        return r;
    }

    const float scale = groupLayerScale(fromBottom, tokens);
    const float insetX = slot.width() * (1.0f - scale) * 0.5f;
    const float insetY = slot.height() * (1.0f - scale) * 0.5f;
    const RectF box{slot.left + insetX, slot.top + insetY, slot.right - insetX, slot.bottom - insetY};
    RectF result = fitSingleCardInSlot(box, sourceWidth, sourceHeight);
    const float dx = (box.width() - result.width()) * 0.5f;
    result.left += dx;
    result.right += dx;
    if (fromBottom > 0 && tokens.upperLayersAlignTop) {
        const float height = result.height();
        result.top = box.top;
        result.bottom = box.top + height;
    }
    return result;
}

inline RectF computeBadgeRect(
    const RectF& slot, int fromBottom, float dpiScale,
    const layout::LayoutTokens& tokens = layout::kDefaultLayout) noexcept {
    const float size = tokens.iconSizeDip * dpiScale;
    if (tokens.rightSide) {
        const float edgeRight = slot.right + std::round(tokens.cardLeftDip * dpiScale);
        const float right = edgeRight - (tokens.iconFirstLeftDip + tokens.iconStepDip * static_cast<float>(fromBottom)) * dpiScale;
        return {right - size, slot.bottom - size, right, slot.bottom};
    }
    const float left = (tokens.iconFirstLeftDip + tokens.iconStepDip * static_cast<float>(fromBottom)) * dpiScale;
    return {left, slot.bottom - size, left + size, slot.bottom};
}

} // namespace stagedeck::core
