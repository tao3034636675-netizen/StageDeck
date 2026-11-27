#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace stagedeck::layout {

// All layout constants are stored in DIP (96 DPI baseline).
// At 150% scaling (3840x2160, AppliedDPI = 144), 1 DIP = 1.5 physical px.
struct LayoutTokens {
    // Card strip geometry (Section 3.1, 3.2)
    float cardMaxHeightDip       = 144.666667f; // 217 px @ 150%
    float cardAspectMax          = 1.6f;        // cardMaxW = 1.6 * cardMaxH = 231.47 DIP (347 px)
    float cardGapDip             = 60.0f;       // 90 px @ 150%
    int   maxVisibleCards        = 7;
    float cardLeftDip            = 24.0f;       // 36 px @ 150%
    float cardCornerRadiusDip    = 10.666667f;  // 16 px @ 150%

    // Shadow softness (Section 3.2)
    float cardShadowSpreadDip    = 8.0f;        // ~12 px @ 150%
    float cardShadowOffsetYDip   = 2.0f;        // slightly heavier at bottom
    float cardShadowOpacity      = 0.16f;
    float placeholderBackgroundOpacity = 0.88f;

    // Application icon badge (Section 3.3, updated per user request: transparent background, zero border, faint shadow)
    float iconSizeDip            = 38.666667f;  // 58 px @ 150%
    float iconFirstLeftDip       = 14.0f;       // 21 px @ 150% (15 px left of card edge)
    float iconStepDip            = 28.666667f;  // 43 px @ 150% (15 px overlap)
    float iconCornerRadiusDip    = 10.0f;       // 15 px @ 150%
    float iconBorderWidthDip     = 0.0f;        // 0 px: transparent icon badge with no border
    float iconShadowOpacity      = 0.20f;       // subtle contour drop shadow <= 0.25 for readability on light cards
    float iconShadowSpreadDip    = 3.0f;        // 2..4 DIP soft shadow spread

    // Multi-window group stacking (Section 3.4)
    float layerScaleStep         = 0.10f;       // 1 - 0.1 * k
    float layerScaleMin          = 0.50f;       // clamp for k >= 6 to avoid negative/zero size
    bool  upperLayersAlignTop    = true;        // [Inferred] configurable; k=0 bottom-aligned

    // 3D perspective tilt (Section 4.2)
    float tiltAngleDeg           = 36.0f;
    float perspectiveDistanceDip = 1563.333333f; // 2345 px @ 150%

    // Hover & hit zone (Section 5.4, 6)
    float hoverScale             = 1.14f;
    float stripZoneWidthDip      = 283.333333f; // 425 px @ 150%
    float stripHysteresisDip     = 4.0f;        // 6 px @ 150%

    // Top menu bar (Section 9.1)
    float menuBarHeightDip       = 24.0f;       // 36 px @ 150%

    // Window eligibility minimum size (Section 2.3)
    float minWindowWidthDip      = 80.0f;
    float minWindowHeightDip     = 60.0f;

    // Appearance & edge placement options (Section 10)
    bool  rightSide              = false;
    bool  blurBackgroundCards    = false;

    constexpr float cardMaxWidthDip() const noexcept {
        return cardMaxHeightDip * cardAspectMax;
    }

    constexpr float slotPitchDip() const noexcept {
        return cardMaxHeightDip + cardGapDip;
    }
};

inline constexpr LayoutTokens kDefaultLayout{};

// Compute perspective-projected point using the shared camera model (Section 4.2).
// Pivot axis is x = axisX; vanishing point is (axisX, screenHeightPx * 0.5).
struct Point2F {
    float x = 0.0f;
    float y = 0.0f;
};

inline Point2F projectTiltPoint(
    float sFromAxisPx,
    float yPx,
    float axisXPx,
    float screenMidYPx,
    float angleRad,
    float perspectiveDistPx) noexcept {
    const float sinT = std::sin(angleRad);
    const float cosT = std::cos(angleRad);
    const float denom = std::max(1.0f, perspectiveDistPx + sFromAxisPx * sinT);
    const float f = perspectiveDistPx / denom;
    return Point2F{
        axisXPx + sFromAxisPx * cosT * f,
        screenMidYPx + (yPx - screenMidYPx) * f,
    };
}

} // namespace stagedeck::layout
