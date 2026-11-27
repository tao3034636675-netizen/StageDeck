#pragma once

#include "core/CardLayout.h"
#include "core/StripController.h"
#include "visual/CaptureService.h"
#include "visual/StripRenderer.h"

#include <unordered_map>
#include <unordered_set>

namespace stagedeck::visual {

struct StripWindow {
    CaptureSource source;
    float width = 0.0f;
    float height = 0.0f;
};

using StripGroup = std::vector<StripWindow>;
using StripGroups = std::vector<StripGroup>;

inline std::vector<DrawCard> buildStripCards(std::span<const StripGroup> groups,
    const CaptureService& captures, const core::SlotGeometry& geometry, float dpiScale,
    const layout::LayoutTokens& tokens = layout::kDefaultLayout) {
    std::vector<DrawCard> cards;
    for (int index = 0; index < geometry.visibleCount && static_cast<size_t>(index) < groups.size(); ++index) {
        const RectF slot = core::computeSlotBox(geometry, index);
        const StripGroup& group = groups[static_cast<size_t>(index)];
        DrawCard& card = cards.emplace_back();
        const int layerCount = static_cast<int>(group.size());
        for (int layer = 0; layer < layerCount; ++layer) {
            const auto& window = group[static_cast<size_t>(layer)];
            PreviewImage frame = captures.frame(window.source.hwnd);
            PreviewImage icon = captures.icon(window.source.hwnd);
            const float width = frame ? static_cast<float>(frame.width) : window.width;
            const float height = frame ? static_cast<float>(frame.height) : window.height;
            card.layers.push_back({core::computeCardLayer(slot, width, height, layer, layerCount, tokens),
                std::move(frame), icon});
            card.badges.push_back({core::computeBadgeRect(slot, layer, dpiScale, tokens), std::move(icon)});
        }
    }
    return cards;
}

inline std::vector<DrawCard> buildAnimatedStripCards(
    const std::unordered_map<GroupId, StripGroup>& groupMap,
    std::span<const core::StripCardVisualState> visualStates,
    const CaptureService& captures,
    float dpiScale,
    const layout::LayoutTokens& tokens = layout::kDefaultLayout,
    const std::unordered_set<GroupId>* excludedGroups = nullptr,
    const std::unordered_map<GroupId, float>* badgeOpacities = nullptr,
    const std::unordered_set<GroupId>* hideTopBadgeGroups = nullptr,
    float canvasOffsetX = 0.0f) {
    std::vector<DrawCard> cards;
    cards.reserve(visualStates.size());
    for (const auto& st : visualStates) {
        if (excludedGroups && excludedGroups->contains(st.groupId)) continue;
        const auto it = groupMap.find(st.groupId);
        if (it == groupMap.end() || it->second.empty()) continue;
        const StripGroup& group = it->second;
        DrawCard& card = cards.emplace_back();
        card.hoverScale = st.hoverScale;
        card.tilt = st.tilt;
        card.slideX = st.slideX;
        card.opacity = st.opacity;
        card.blurBackground = tokens.blurBackgroundCards && !st.hovered;
        const RectF shiftedSlot{
            st.slotBox.left - canvasOffsetX,
            st.slotBox.top,
            st.slotBox.right - canvasOffsetX,
            st.slotBox.bottom,
        };
        if (badgeOpacities) {
            if (const auto bit = badgeOpacities->find(st.groupId); bit != badgeOpacities->end()) {
                card.badgeOpacity = bit->second;
            }
        }
        const bool hideNewestBadge = hideTopBadgeGroups && hideTopBadgeGroups->contains(st.groupId);
        const int layerCount = static_cast<int>(group.size());
        for (int layer = 0; layer < layerCount; ++layer) {
            const auto& window = group[static_cast<size_t>(layer)];
            PreviewImage frame = captures.frame(window.source.hwnd);
            PreviewImage icon = captures.icon(window.source.hwnd);
            const float width = frame ? static_cast<float>(frame.width) : window.width;
            const float height = frame ? static_cast<float>(frame.height) : window.height;
            card.layers.push_back({core::computeCardLayer(shiftedSlot, width, height, layer, layerCount, tokens),
                std::move(frame), icon});
            if (!(hideNewestBadge && layer + 1 == layerCount)) {
                card.badges.push_back({core::computeBadgeRect(shiftedSlot, layer, dpiScale, tokens), std::move(icon)});
            }
        }
    }
    return cards;
}

} // namespace stagedeck::visual
