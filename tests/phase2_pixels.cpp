#include "phase2_pixels.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iomanip>
#include <limits>
#include <ostream>

namespace phase2test {
namespace {

using stagedeck::visual::PreviewPixels;

struct Pixel {
    double r;
    double g;
    double b;
};

Pixel rgb(uint32_t color) {
    return { static_cast<double>((color >> 16) & 255), static_cast<double>((color >> 8) & 255),
        static_cast<double>(color & 255) };
}

Pixel sample(const PreviewPixels& pixels, int x, int y) {
    const size_t index = (static_cast<size_t>(y) * pixels.width + static_cast<size_t>(x)) * 4;
    return { static_cast<double>(pixels.bgra[index + 2]), static_cast<double>(pixels.bgra[index + 1]),
        static_cast<double>(pixels.bgra[index]) };
}

bool sameColor(Pixel a, Pixel b) {
    return std::abs(a.r - b.r) <= 3 && std::abs(a.g - b.g) <= 3 && std::abs(a.b - b.b) <= 3;
}

bool valid(const PreviewPixels& pixels, std::ostream& output) {
    const bool result = pixels.width >= 400 && pixels.height == 2160 &&
        pixels.bgra.size() == static_cast<size_t>(pixels.width) * pixels.height * 4;
    if (!result) output << "Invalid reference image: width=" << pixels.width << " height=" << pixels.height
        << " bytes=" << pixels.bgra.size() << " (requires height 2160 and packed BGRA)\n";
    return result;
}

struct Bounds {
    int left = (std::numeric_limits<int>::max)();
    int top = (std::numeric_limits<int>::max)();
    int right = -1;
    int bottom = -1;

    bool found() const { return right > left && bottom > top; }
};

Bounds findColor(const PreviewPixels& pixels, uint32_t color, int fromY, int toY) {
    Bounds bounds;
    const Pixel target = rgb(color);
    for (int y = (std::max)(0, fromY); y < (std::min)(static_cast<int>(pixels.height), toY); ++y) {
        for (int x = 0; x < static_cast<int>(pixels.width); ++x) {
            if (!sameColor(sample(pixels, x, y), target)) continue;
            bounds.left = (std::min)(bounds.left, x);
            bounds.top = (std::min)(bounds.top, y);
            bounds.right = (std::max)(bounds.right, x + 1);
            bounds.bottom = (std::max)(bounds.bottom, y + 1);
        }
    }
    return bounds;
}

// At a straight antialiased edge, a pixel covers [i,i+1). Recover its coverage by
// projecting the observed RGB onto the vector from the exterior color to the fill.
// The exterior sample includes the actual lower layer, so stacked colors are not
// mistaken for transparency. Fully covered pixels define the integer fallback.
double refineEdge(const PreviewPixels& pixels, const Bounds& bounds, Pixel fill, bool horizontal, bool trailing) {
    const int seed = horizontal ? (trailing ? bounds.right - 1 : bounds.left)
        : (trailing ? bounds.bottom - 1 : bounds.top);
    const int low = horizontal ? bounds.top : bounds.left;
    const int high = horizontal ? bounds.bottom : bounds.right;
    const int midpoint = low + (high - low) / 2;
    int cross = -1;
    int nearest = (std::numeric_limits<int>::max)();
    for (int index = low; index < high; ++index) {
        const Pixel current = horizontal ? sample(pixels, seed, index) : sample(pixels, index, seed);
        if (sameColor(current, fill) && std::abs(index - midpoint) < nearest) {
            cross = index;
            nearest = std::abs(index - midpoint);
        }
    }
    const double integerEdge = static_cast<double>(seed + (trailing ? 1 : 0));
    if (cross < 0) return integerEdge;
    const int extent = horizontal ? static_cast<int>(pixels.width) : static_cast<int>(pixels.height);
    const int outward = trailing ? 1 : -1;
    const int exteriorIndex = std::clamp(seed + outward * 4, 0, extent - 1);
    const Pixel exterior = horizontal ? sample(pixels, exteriorIndex, cross) : sample(pixels, cross, exteriorIndex);
    const Pixel vector{ fill.r - exterior.r, fill.g - exterior.g, fill.b - exterior.b };
    const double norm = vector.r * vector.r + vector.g * vector.g + vector.b * vector.b;
    if (norm < 100) return integerEdge;
    for (int offset = 0; offset <= 3; ++offset) {
        const int index = seed + outward * offset;
        if (index < 0 || index >= extent) break;
        const Pixel current = horizontal ? sample(pixels, index, cross) : sample(pixels, cross, index);
        const double coverage = ((current.r - exterior.r) * vector.r + (current.g - exterior.g) * vector.g +
            (current.b - exterior.b) * vector.b) / norm;
        if (coverage > 0.015 && coverage < 0.985) {
            return trailing ? static_cast<double>(index) + coverage : static_cast<double>(index + 1) - coverage;
        }
    }
    return integerEdge;
}

struct Measured {
    Bounds raw;
    double left = 0;
    double top = 0;
    double right = 0;
    double bottom = 0;
    double width() const { return right - left; }
    double height() const { return bottom - top; }
};

Measured measureColor(const PreviewPixels& pixels, uint32_t color, int fromY, int toY, std::ostream& output,
    const char* name, bool badge = false) {
    Measured result;
    result.raw = findColor(pixels, color, fromY, toY);
    output << name << " RGB=0x" << std::hex << color << std::dec;
    if (!result.raw.found()) {
        output << " missing color\n";
        return result;
    }
    const Pixel fill = rgb(color);
    result.left = refineEdge(pixels, result.raw, fill, true, false);
    result.top = refineEdge(pixels, result.raw, fill, false, false);
    result.right = refineEdge(pixels, result.raw, fill, true, true);
    result.bottom = refineEdge(pixels, result.raw, fill, false, true);
    if (badge) {
        // Badges render borderless transparent icons centered in their exact 58x58 DIP slot.
    }
    output << " raw x=[" << result.raw.left << ',' << result.raw.right << ") y=[" << result.raw.top << ','
        << result.raw.bottom << ") outer x=[" << result.left << ',' << result.right << ") y=[" << result.top << ','
        << result.bottom << ") size=" << result.width() << 'x' << result.height() << '\n';
    return result;
}

bool withinTolerance(double actual, double expected, double tolerance) {
    return std::isfinite(actual) && std::abs(actual - expected) <= tolerance;
}

} // namespace

unsigned measureGrid(const PreviewPixels& pixels, std::ostream& output) {
    if (!valid(pixels, output)) return Slots | CardLeft | IconSize | IconPitch | Layers;
    output << std::fixed << std::setprecision(3);
    output << "Method: RGB fill bounds, [start,end) pixel intervals, coverage interpolation for card edges; "
        "badge outer bounds add the known 1 px inset border. Reference is independent of product layout.\n";
    unsigned failures = 0;
    std::array<Measured, 7> cards;
    std::array<Measured, 4> badges;
    for (size_t slot = 0; slot < cards.size(); ++slot) {
        const double top = 50.5 + 307.0 * static_cast<double>(slot);
        const double bottom = top + 217;
        output << "Slot " << slot << " expected top=" << top << " bottom=" << bottom << '\n';
        cards[slot] = measureColor(pixels, kSlotColors[slot], static_cast<int>(top) - 30,
            static_cast<int>(bottom) + 30, output, "  card");
        const auto& card = cards[slot];
        if (!card.raw.found() || !withinTolerance(card.top, top, 2) || !withinTolerance(card.bottom, bottom, 2)) failures |= Slots;
        if (!card.raw.found() || !withinTolerance(card.left, 36, 1)) failures |= CardLeft;
        const auto first = measureColor(pixels, kBadgeColors[0], static_cast<int>(bottom) - 80,
            static_cast<int>(bottom) + 10, output, "  badge 0", true);
        if (!first.raw.found() || !withinTolerance(first.height(), 58, 1) || !withinTolerance(first.bottom, bottom, 1) ||
            !withinTolerance(first.left, 21, 1)) failures |= IconSize;
        if (slot == 3) badges[0] = first;
        else if (!withinTolerance(first.width(), 58, 1)) failures |= IconSize;
    }
    const double stackTop = 50.5 + 307.0 * 3;
    std::array<Measured, 4> layers;
    layers[0] = cards[3];
    constexpr std::array<double, 4> ratios{ 1, 0.9, 0.8, 0.7 };
    for (size_t index = 1; index < layers.size(); ++index) {
        layers[index] = measureColor(pixels, kUpperColors[index - 1], static_cast<int>(stackTop) - 30,
            static_cast<int>(stackTop + 247), output, "  upper layer");
        const double ratio = layers[index].width() / layers[0].width();
        output << "  layer " << index << " width=" << layers[index].width() << " ratio=" << ratio
            << " expected=" << ratios[index] << " relativeError=" << std::abs(ratio / ratios[index] - 1) << '\n';
        if (!layers[index].raw.found() || !withinTolerance(ratio / ratios[index], 1, 0.02)) failures |= Layers;
        badges[index] = measureColor(pixels, kBadgeColors[index], static_cast<int>(stackTop + 137),
            static_cast<int>(stackTop + 227), output, "  stack badge", true);
        if (!badges[index].raw.found() || !withinTolerance(badges[index].height(), 58, 1)) failures |= IconSize;
        const double pitch = badges[index].left - badges[index - 1].left;
        output << "  badge " << index << " pitch=" << pitch << " expected=43\n";
        if (!withinTolerance(pitch, 43, 1)) failures |= IconPitch;
    }
    if (!withinTolerance(badges[3].width(), 58, 1)) failures |= IconSize;
    output << "Grid failure mask=" << failures << '\n';
    return failures;
}

unsigned measureAspect(const PreviewPixels& pixels, std::ostream& output) {
    if (!valid(pixels, output)) return Aspect;
    output << std::fixed << std::setprecision(3);
    constexpr std::array<double, 2> slotTop{ 818, 1125 };
    constexpr std::array<double, 2> expectedWidth{ 347, 93 };
    constexpr std::array<double, 2> expectedHeight{ 173.5, 217 };
    constexpr std::array<double, 2> sourceRatio{ 2, 3.0 / 7.0 };
    unsigned failures = 0;
    for (size_t index = 0; index < 2; ++index) {
        const double bottom = slotTop[index] + 217;
        const auto card = measureColor(pixels, kSlotColors[index], static_cast<int>(slotTop[index]) - 20,
            static_cast<int>(bottom) + 20, output, "Aspect card");
        const double ratio = card.width() / card.height();
        output << "  expected left=36 bottom=" << bottom << " width=" << expectedWidth[index]
            << " height=" << expectedHeight[index] << " aspect=" << sourceRatio[index]
            << " measuredAspect=" << ratio << '\n';
        if (!card.raw.found() || !withinTolerance(card.left, 36, 1) || !withinTolerance(card.bottom, bottom, 2) ||
            !withinTolerance(card.width(), expectedWidth[index], 1) || !withinTolerance(card.height(), expectedHeight[index], 1) ||
            !withinTolerance(ratio / sourceRatio[index], 1, 0.01)) failures |= Aspect;
    }
    output << "Aspect failure mask=" << failures << '\n';
    return failures;
}

} // namespace phase2test
