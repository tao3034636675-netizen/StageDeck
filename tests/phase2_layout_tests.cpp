#include "core/CardLayout.h"

#include <cmath>
#include <cstdio>

using namespace stagedeck;
using namespace stagedeck::core;

namespace {
int failures = 0;
int checks = 0;

void near(float actual, float expected, const char* label, float tolerance = 0.02f) {
    ++checks;
    if (std::abs(actual - expected) <= tolerance) return;
    ++failures;
    std::printf("FAIL %s: %.3f expected %.3f\n", label, actual, expected);
}
}

int main() {
    const auto geometry = computeSlotGeometry(2160, 1.5f, 10);
    near(static_cast<float>(geometry.visibleCount), 7, "slot cap");
    for (int i = 0; i < 7; ++i) {
        const auto slot = computeSlotBox(geometry, i);
        near(slot.top, 50.5f + 307.0f * static_cast<float>(i), "slot top");
        near(slot.bottom, 267.5f + 307.0f * static_cast<float>(i), "slot bottom");
    }
    near(static_cast<float>(computeSlotGeometry(1080, 1.5f, 10).visibleCount), 3, "small display capacity");
    near(computeSlotGeometry(1080, 1.0f, 7).leftPx, 24, "100% card left");
    near(computeSlotGeometry(2160, 1.5f, 2).top0, 818, "two cards centered");
    near(static_cast<float>(computeSlotGeometry(2160, 1.5f, 0).visibleCount), 0, "empty strip");

    const auto slot = computeSlotBox(geometry, 3);
    const auto wide = computeCardLayer(slot, 880, 440, 0, 1);
    near(wide.left, 36, "wide card left");
    near(wide.width(), 347, "wide card width");
    near(wide.height(), 173.5f, "wide card height");
    near(wide.bottom, 1188.5f, "wide card bottom");
    const auto tall = computeCardLayer(slot, 360, 840, 0, 1);
    near(tall.left, 36, "tall card left");
    near(tall.width(), 93, "tall card width");
    near(tall.height(), 217, "tall card height");

    const float expectedWidths[]{347, 312.3f, 277.6f, 242.9f, 208.2f, 173.5f, 173.5f};
    for (int i = 0; i < 7; ++i) {
        const auto layer = computeCardLayer(slot, 347, 217, i, 7);
        near(layer.width(), expectedWidths[i], "layer width");
        near((layer.left + layer.right) * 0.5f, 209.5f, "layer horizontal center");
        const auto icon = computeBadgeRect(slot, i, 1.5f);
        near(icon.left, 21.0f + 43.0f * static_cast<float>(i), "badge left");
        near(icon.width(), 58, "badge width");
        near(icon.height(), 58, "badge height");
        near(icon.bottom, 1188.5f, "badge bottom");
    }
    const auto upperWide = computeCardLayer(slot, 880, 440, 1, 3);
    near(upperWide.top, 982.35f, "upper layer top alignment");
    layout::LayoutTokens bottomAligned;
    bottomAligned.upperLayersAlignTop = false;
    const auto upperBottom = computeCardLayer(slot, 880, 440, 1, 3, bottomAligned);
    near(upperBottom.bottom, 1177.65f, "upper layer alternate bottom alignment");
    near(computeBadgeRect(slot, 1, 1.0f).left, 42.6667f, "100% badge pitch");

    std::printf("phase2 layout PASS=%d FAIL=%d\n", checks - failures, failures);
    return failures ? 1 : 0;
}
