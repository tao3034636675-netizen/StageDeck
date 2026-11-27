#pragma once

#include "visual/PreviewImage.h"

#include <array>
#include <cstdint>
#include <iosfwd>

namespace phase2test {

enum GeometryFailure : unsigned {
    Slots = 1,
    CardLeft = 2,
    IconSize = 4,
    IconPitch = 8,
    Layers = 16,
    Aspect = 32,
};

inline constexpr std::array<uint32_t, 7> kSlotColors{
    0x49A6D9, 0xB96BD3, 0x4AC192, 0xD28648, 0x768FEB, 0xD86678, 0x8CBF55
};
inline constexpr std::array<uint32_t, 3> kUpperColors{ 0xDB4443, 0x4BDF56, 0x4D55DF };
inline constexpr std::array<uint32_t, 4> kBadgeColors{ 0xF6C125, 0x12CFD3, 0xF253D7, 0x9AF531 };

// Both measurements use the independent 3840x2160 / 150% reference numbers.
// The input is the renderer's tightly packed premultiplied BGRA readback, never a desktop capture.
unsigned measureGrid(const stagedeck::visual::PreviewPixels& pixels, std::ostream& output);
unsigned measureAspect(const stagedeck::visual::PreviewPixels& pixels, std::ostream& output);

} // namespace phase2test
