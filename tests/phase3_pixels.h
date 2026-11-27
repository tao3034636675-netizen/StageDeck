#pragma once

#include "visual/PreviewImage.h"

#include <array>
#include <cstdint>
#include <iosfwd>

namespace phase3test {

enum Phase3Failure : unsigned {
    TiltCorners   = 1,
    TiltWidth303  = 2,
    FlatBadges    = 4,
    HoverScale    = 8,
    HoverFlatIcon = 16,
    ScrollShift   = 32,
    ScrollFade    = 64,
};

inline constexpr std::array<uint32_t, 7> kSlotColors{
    0x49A6D9, 0xB96BD3, 0x4AC192, 0xD28648, 0x768FEB, 0xD86678, 0x8CBF55
};
inline constexpr uint32_t kExtraSlotColor = 0xE69F3C;
inline constexpr uint32_t kBadgeColor     = 0xF6C125;

// Independent Section 4.2 shared-camera 3D perspective verification at 3840x2160 / 150%:
// - Slots 0, 1, 3, 6 (width 347) and Slot 2 (width 303) subpixel line-fit corner error <= 2.0 px.
// - All icon badges remain flat, unscaled (58+-1 px) at left 21+-1 px.
unsigned measureTiltedGrid(const stagedeck::visual::PreviewPixels& pixels, std::ostream& output);

// Verifies hover scaling (Slot 1 at 1.14x around its own center, Slot 0 unscaled, badges flat & unscaled).
unsigned measureHoverFrame(const stagedeck::visual::PreviewPixels& pixels, std::ostream& output);

// Verifies mid-scroll (scrollPos = 0.5 on 8 groups): exact 153.5 px vertical shift + 50% edge fade on top/bottom cards & badges.
unsigned measureMidScrollFrame(const stagedeck::visual::PreviewPixels& pixels, std::ostream& output);

} // namespace phase3test
