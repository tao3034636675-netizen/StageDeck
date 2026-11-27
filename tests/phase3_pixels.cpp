#include "phase3_pixels.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <ostream>
#include <vector>

namespace phase3test {
namespace {

using stagedeck::visual::PreviewPixels;

constexpr double kPi = 3.14159265358979323846;

struct Pixel {
    double r;
    double g;
    double b;
    double a;
};

struct Pt {
    double x = 0.0;
    double y = 0.0;
};

Pixel rgb(uint32_t hex) {
    return {
        static_cast<double>((hex >> 16) & 255),
        static_cast<double>((hex >> 8) & 255),
        static_cast<double>(hex & 255),
        255.0
    };
}

Pixel sample(const PreviewPixels& px, int x, int y) {
    const size_t i = (static_cast<size_t>(y) * px.width + static_cast<size_t>(x)) * 4;
    return {
        static_cast<double>(px.bgra[i + 2]),
        static_cast<double>(px.bgra[i + 1]),
        static_cast<double>(px.bgra[i + 0]),
        static_cast<double>(px.bgra[i + 3])
    };
}

bool sameRgb(Pixel a, Pixel b, double tol = 4.0) {
    return a.a >= 245.0 &&
           std::abs(a.r - b.r) <= tol &&
           std::abs(a.g - b.g) <= tol &&
           std::abs(a.b - b.b) <= tol;
}

bool validCanvas(const PreviewPixels& px, std::ostream& out) {
    const bool ok = px.width >= 440 && px.height == 2160 &&
        px.bgra.size() == static_cast<size_t>(px.width) * px.height * 4;
    if (!ok) {
        out << "Invalid canvas: " << px.width << "x" << px.height << " bytes=" << px.bgra.size() << "\n";
    }
    return ok;
}

// Independent Section 4.2 camera projection (3840x2160 / 150%: axisX=36, midY=1080, theta=36 deg, d=2345).
Pt expectedTiltCorner(double flatX, double flatY) {
    constexpr double axisX = 36.0;
    constexpr double midY = 1080.0;
    constexpr double d = 2345.0;
    const double rad = 36.0 * (kPi / 180.0);
    const double s = flatX - axisX;
    const double f = d / (d + s * std::sin(rad));
    return { axisX + s * std::cos(rad) * f, midY + (flatY - midY) * f };
}

double dist(Pt a, Pt b) {
    return std::hypot(a.x - b.x, a.y - b.y);
}

// Fits dependent = slope * independent + intercept via ordinary least squares.
bool fitLine(const std::vector<Pt>& samples, double& slope, double& intercept) {
    if (samples.size() < 6) return false;
    double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
    for (const auto& p : samples) {
        sx += p.x;
        sy += p.y;
        sxx += p.x * p.x;
        sxy += p.x * p.y;
    }
    const double n = static_cast<double>(samples.size());
    const double denom = n * sxx - sx * sx;
    if (std::abs(denom) < 1e-9) return false;
    slope = (n * sxy - sx * sy) / denom;
    intercept = (sy - slope * sx) / n;
    return true;
}

// Intersects vertical-ish line x = ax*y + bx with horizontal-ish line y = my*x + cy.
Pt intersectVH(double ax, double bx, double my, double cy) {
    const double denom = 1.0 - ax * my;
    if (std::abs(denom) < 1e-9) return { 0.0, 0.0 };
    const double y = (my * bx + cy) / denom;
    const double x = ax * y + bx;
    return { x, y };
}

double subpixelEdge1D(const PreviewPixels& px, int seed, int fixedCoord, Pixel fill, bool horizontal, bool trailing) {
    const int extent = horizontal ? static_cast<int>(px.width) : static_cast<int>(px.height);
    const int outward = trailing ? 1 : -1;
    const int extIdx = std::clamp(seed + outward * 4, 0, extent - 1);
    const Pixel exterior = horizontal ? sample(px, extIdx, fixedCoord) : sample(px, fixedCoord, extIdx);
    const Pixel vec{ fill.r - exterior.r, fill.g - exterior.g, fill.b - exterior.b, 0.0 };
    const double norm = vec.r * vec.r + vec.g * vec.g + vec.b * vec.b;
    const double fallback = static_cast<double>(seed + (trailing ? 1 : 0));
    if (norm < 100.0) return fallback;
    for (int off = 0; off <= 3; ++off) {
        const int idx = seed + outward * off;
        if (idx < 0 || idx >= extent) break;
        const Pixel cur = horizontal ? sample(px, idx, fixedCoord) : sample(px, fixedCoord, idx);
        const double cov = ((cur.r - exterior.r) * vec.r + (cur.g - exterior.g) * vec.g +
            (cur.b - exterior.b) * vec.b) / norm;
        if (cov > 0.02 && cov < 0.98) {
            return trailing ? (static_cast<double>(idx) + cov) : (static_cast<double>(idx + 1) - cov);
        }
    }
    return fallback;
}

struct QuadResult {
    bool ok = false;
    Pt tl{}, tr{}, bl{}, br{};
    double maxErr = 999.0;
};

QuadResult measureTiltedCard(
    const PreviewPixels& px, uint32_t colorHex, int searchMinY, int searchMaxY,
    double flatLeft, double flatTop, double flatWidth, double flatHeight,
    const char* label, std::ostream& out) {
    QuadResult res{};
    const Pixel target = rgb(colorHex);
    const int y0 = std::max(0, searchMinY);
    const int y1 = std::min(static_cast<int>(px.height), searchMaxY);

    int minX = px.width, maxX = -1, minY = px.height, maxY = -1;
    for (int y = y0; y < y1; ++y) {
        for (int x = 0; x < static_cast<int>(px.width); ++x) {
            if (!sameRgb(sample(px, x, y), target)) continue;
            minX = std::min(minX, x);
            maxX = std::max(maxX, x);
            minY = std::min(minY, y);
            maxY = std::max(maxY, y);
        }
    }
    if (maxX <= minX + 40 || maxY <= minY + 60) {
        out << label << ": missing fill\n";
        return res;
    }

    // Left edge samples: locate actual vertical span of the left edge (x near minX),
    // then stay below top rounded corner (+24) and above the 58 px bottom-left badge (-68).
    std::vector<Pt> leftPts, rightPts, topPts, botPts;
    int leftMinY = px.height, leftMaxY = -1;
    for (int y = y0; y < y1; ++y) {
        for (int x = minX; x <= std::min(maxX, minX + 6); ++x) {
            if (sameRgb(sample(px, x, y), target)) {
                leftMinY = std::min(leftMinY, y);
                leftMaxY = std::max(leftMaxY, y);
                break;
            }
        }
    }
    for (int y = leftMinY + 24; y <= leftMaxY - 68; ++y) {
        for (int x = minX; x <= std::min(maxX, minX + 10); ++x) {
            if (sameRgb(sample(px, x, y), target)) {
                const double ex = subpixelEdge1D(px, x, y, target, true, false);
                leftPts.push_back({ static_cast<double>(y) + 0.5, ex });
                break;
            }
        }
    }
    // Right edge samples: away from top/bottom rounded corners on the foreshortened right side.
    int rightMinY = px.height, rightMaxY = -1;
    for (int y = y0; y < y1; ++y) {
        for (int x = maxX; x >= std::max(minX, maxX - 10); --x) {
            if (sameRgb(sample(px, x, y), target)) {
                rightMinY = std::min(rightMinY, y);
                rightMaxY = std::max(rightMaxY, y);
                break;
            }
        }
    }
    for (int y = rightMinY + 24; y <= rightMaxY - 24; ++y) {
        for (int x = maxX; x >= std::max(minX, maxX - 20); --x) {
            if (sameRgb(sample(px, x, y), target)) {
                const double ex = subpixelEdge1D(px, x, y, target, true, true);
                rightPts.push_back({ static_cast<double>(y) + 0.5, ex });
                break;
            }
        }
    }
    // Top slanted edge: x in [minX + 35, maxX - 35] avoids both rounded corners.
    for (int x = minX + 35; x <= maxX - 35; ++x) {
        for (int y = y0; y < y1; ++y) {
            if (sameRgb(sample(px, x, y), target)) {
                const double ey = subpixelEdge1D(px, y, x, target, false, false);
                topPts.push_back({ static_cast<double>(x) + 0.5, ey });
                break;
            }
        }
    }
    // Bottom slanted edge: x in [minX + 85, maxX - 35] avoids the bottom-left 58 px badge and right corner.
    for (int x = minX + 85; x <= maxX - 35; ++x) {
        for (int y = y1 - 1; y >= y0; --y) {
            if (sameRgb(sample(px, x, y), target)) {
                const double ey = subpixelEdge1D(px, y, x, target, false, true);
                botPts.push_back({ static_cast<double>(x) + 0.5, ey });
                break;
            }
        }
    }

    double aL = 0, bL = 0, aR = 0, bR = 0, mT = 0, cT = 0, mB = 0, cB = 0;
    if (!fitLine(leftPts, aL, bL) || !fitLine(rightPts, aR, bR) ||
        !fitLine(topPts, mT, cT) || !fitLine(botPts, mB, cB)) {
        out << label << ": insufficient edge samples (L=" << leftPts.size() << " R=" << rightPts.size()
            << " T=" << topPts.size() << " B=" << botPts.size() << ")\n";
        return res;
    }

    res.tl = intersectVH(aL, bL, mT, cT);
    res.tr = intersectVH(aR, bR, mT, cT);
    res.bl = intersectVH(aL, bL, mB, cB);
    res.br = intersectVH(aR, bR, mB, cB);

    const Pt expTL = expectedTiltCorner(flatLeft, flatTop);
    const Pt expTR = expectedTiltCorner(flatLeft + flatWidth, flatTop);
    const Pt expBL = expectedTiltCorner(flatLeft, flatTop + flatHeight);
    const Pt expBR = expectedTiltCorner(flatLeft + flatWidth, flatTop + flatHeight);

    const double eTL = dist(res.tl, expTL);
    const double eTR = dist(res.tr, expTR);
    const double eBL = dist(res.bl, expBL);
    const double eBR = dist(res.br, expBR);
    res.maxErr = std::max({ eTL, eTR, eBL, eBR });
    res.ok = true;

    const double leftH = res.bl.y - res.tl.y;
    const double rightH = res.br.y - res.tr.y;
    const double hRatio = (leftH > 1.0) ? (rightH / leftH) : 0.0;
    out << label << " TL=(" << res.tl.x << "," << res.tl.y << ") TR=(" << res.tr.x << "," << res.tr.y
        << ") BL=(" << res.bl.x << "," << res.bl.y << ") BR=(" << res.br.x << "," << res.br.y << ")\n"
        << "  expected TL=(" << expTL.x << "," << expTL.y << ") TR=(" << expTR.x << "," << expTR.y
        << ") BL=(" << expBL.x << "," << expBL.y << ") BR=(" << expBR.x << "," << expBR.y << ")\n"
        << "  cornerErrs=(" << eTL << "," << eTR << "," << eBL << "," << eBR << ") maxErr=" << res.maxErr
        << " rightH/leftH=" << hRatio << "\n";
    return res;
}

bool checkFlatBadge(const PreviewPixels& px, double expectedBottom, const char* label, std::ostream& out) {
    const Pixel target = rgb(kBadgeColor);
    const int y0 = std::max(0, static_cast<int>(expectedBottom) - 75);
    const int y1 = std::min(static_cast<int>(px.height), static_cast<int>(expectedBottom) + 15);

    int minX = px.width, maxX = -1, minY = px.height, maxY = -1;
    for (int y = y0; y < y1; ++y) {
        for (int x = 0; x < 120; ++x) {
            if (!sameRgb(sample(px, x, y), target)) continue;
            minX = std::min(minX, x);
            maxX = std::max(maxX, x + 1);
            minY = std::min(minY, y);
            maxY = std::max(maxY, y + 1);
        }
    }
    if (maxX <= minX || maxY <= minY) {
        out << label << " badge missing\n";
        return false;
    }
    // Badges render borderless transparent icons centered in their exact 58x58 DIP slot.
    const double left = static_cast<double>(minX);
    const double right = static_cast<double>(maxX);
    const double top = static_cast<double>(minY);
    const double bottom = static_cast<double>(maxY);
    const double w = right - left;
    const double h = bottom - top;

    // Also confirm badge top edge is horizontal (flat, not tilted): leftmost & rightmost top fill y match within 1 px.
    int topLeftY = px.height, topRightY = px.height;
    const int sampleXLeft = minX + 12;
    const int sampleXRight = maxX - 13;
    for (int y = y0; y < y1; ++y) {
        if (topLeftY == static_cast<int>(px.height) && sameRgb(sample(px, sampleXLeft, y), target)) topLeftY = y;
        if (topRightY == static_cast<int>(px.height) && sameRgb(sample(px, sampleXRight, y), target)) topRightY = y;
    }
    const bool flat = std::abs(topLeftY - topRightY) <= 1;
    const bool ok = flat &&
        std::abs(left - 21.0) <= 1.0 &&
        std::abs(w - 58.0) <= 1.0 &&
        std::abs(h - 58.0) <= 1.0 &&
        std::abs(bottom - expectedBottom) <= 1.0;
    out << label << " badge outer x=[" << left << "," << right << ") y=[" << top << "," << bottom
        << ") size=" << w << "x" << h << " topSlopeDeltaY=" << (topRightY - topLeftY) << "\n";
    return ok;
}

} // namespace

unsigned measureTiltedGrid(const PreviewPixels& pixels, std::ostream& output) {
    if (!validCanvas(pixels, output)) return TiltCorners | TiltWidth303 | FlatBadges;
    output << std::fixed << std::setprecision(3);
    output << "Method: subpixel coverage edge sampling + OLS line fitting on 4 straight edges (away from 16 px corners & badge) intersected to 4 corners, compared to Section 4.2 model (theta=36 deg, d=2345, axisX=36, midY=1080).\n";

    unsigned failures = 0;
    // Slots 0, 1, 3, 6: full width 347x217.
    for (int slot : { 0, 1, 3, 6 }) {
        const double top = 50.5 + 307.0 * static_cast<double>(slot);
        const double bottom = top + 217.0;
        char lbl[48]{};
        std::snprintf(lbl, sizeof(lbl), "Tilted Slot %d (w=347)", slot);
        const QuadResult q = measureTiltedCard(
            pixels, kSlotColors[static_cast<size_t>(slot)],
            static_cast<int>(top) - 90, static_cast<int>(bottom) + 90,
            36.0, top, 347.0, 217.0, lbl, output);
        if (!q.ok || q.maxErr > 2.0) failures |= TiltCorners;
        if (!checkFlatBadge(pixels, bottom, lbl, output)) failures |= FlatBadges;
    }

    // Slot 2: width 303x217 card (checks Section 4.2 second reference width: rightX=264, heightRatio=0.929).
    {
        const double top = 50.5 + 307.0 * 2.0;
        const double bottom = top + 217.0;
        const QuadResult q = measureTiltedCard(
            pixels, kSlotColors[2],
            static_cast<int>(top) - 40, static_cast<int>(bottom) + 60,
            36.0, top, 303.0, 217.0, "Tilted Slot 2 (w=303)", output);
        if (!q.ok || q.maxErr > 2.0) failures |= TiltWidth303;
        if (!checkFlatBadge(pixels, bottom, "Tilted Slot 2 (w=303)", output)) failures |= FlatBadges;
    }

    output << "Tilted grid failure mask=" << failures << "\n";
    return failures;
}

unsigned measureHoverFrame(const PreviewPixels& pixels, std::ostream& output) {
    if (!validCanvas(pixels, output)) return HoverScale | HoverFlatIcon;
    output << std::fixed << std::setprecision(3);
    unsigned failures = 0;

    // Slot 1 hovered at 1.14x around (209.5, 466.0) -> expected x=[11.71, 407.29), y=[342.31, 589.69), size=395.58x247.38.
    const Pixel target = rgb(kSlotColors[1]);
    int minX = pixels.width, maxX = -1, minY = pixels.height, maxY = -1;
    for (int y = 320; y < 620; ++y) {
        for (int x = 0; x < static_cast<int>(pixels.width); ++x) {
            if (!sameRgb(sample(pixels, x, y), target)) continue;
            minX = std::min(minX, x);
            maxX = std::max(maxX, x);
            minY = std::min(minY, y);
            maxY = std::max(maxY, y);
        }
    }
    if (maxX <= minX || maxY <= minY) {
        output << "Hovered Slot 1 fill missing\n";
        return HoverScale | HoverFlatIcon;
    }

    const int midY = (minY + maxY) / 2;
    const int midX = (minX + maxX) / 2;
    int leftSeed = minX, rightSeed = maxX, topSeed = minY, botSeed = maxY;
    for (int x = minX; x <= maxX; ++x) if (sameRgb(sample(pixels, x, midY), target)) { leftSeed = x; break; }
    for (int x = maxX; x >= minX; --x) if (sameRgb(sample(pixels, x, midY), target)) { rightSeed = x; break; }
    for (int y = minY; y <= maxY; ++y) if (sameRgb(sample(pixels, midX, y), target)) { topSeed = y; break; }
    for (int y = maxY; y >= minY; --y) if (sameRgb(sample(pixels, midX, y), target)) { botSeed = y; break; }

    const double left = subpixelEdge1D(pixels, leftSeed, midY, target, true, false);
    const double right = subpixelEdge1D(pixels, rightSeed, midY, target, true, true);
    const double top = subpixelEdge1D(pixels, topSeed, midX, target, false, false);
    const double bottom = subpixelEdge1D(pixels, botSeed, midX, target, false, true);
    const double w = right - left;
    const double h = bottom - top;
    const double cx = (left + right) * 0.5;
    const double cy = (top + bottom) * 0.5;

    output << "Hovered Slot 1 measured x=[" << left << "," << right << ") y=[" << top << "," << bottom
        << ") size=" << w << "x" << h << " center=(" << cx << "," << cy << ") expected=395.580x247.380 center=(209.500,466.000)\n";
    if (std::abs(w - 395.58) > 1.5 || std::abs(h - 247.38) > 1.5 ||
        std::abs(cx - 209.5) > 1.0 || std::abs(cy - 466.0) > 1.0) {
        failures |= HoverScale;
    }

    // Slot 1 icon badge MUST stay flat, unscaled (58+-1 px) at original slot bottom 574.5!
    if (!checkFlatBadge(pixels, 574.5, "Hovered Slot 1 (badge must NOT scale)", output)) {
        failures |= HoverFlatIcon;
    }

    output << "Hover failure mask=" << failures << "\n";
    return failures;
}

unsigned measureMidScrollFrame(const PreviewPixels& pixels, std::ostream& output) {
    if (!validCanvas(pixels, output)) return ScrollShift | ScrollFade;
    output << std::fixed << std::setprecision(3);
    unsigned failures = 0;

    // 8 groups at scrollPos = 0.5:
    // - Group 1 (kSlotColors[1], relSlot=0.5): opacity=1.0, expected y=[204.0, 421.0).
    const Pixel g1 = rgb(kSlotColors[1]);
    int minY = pixels.height, maxY = -1;
    for (int y = 160; y < 460; ++y) {
        if (sameRgb(sample(pixels, 200, y), g1)) {
            minY = std::min(minY, y);
            maxY = std::max(maxY, y);
        }
    }
    if (maxY <= minY) {
        output << "Mid-scroll Group 1 missing\n";
        return ScrollShift | ScrollFade;
    }
    const double top1 = subpixelEdge1D(pixels, minY, 200, g1, false, false);
    const double bot1 = subpixelEdge1D(pixels, maxY, 200, g1, false, true);
    output << "Mid-scroll Group 1 (relSlot=0.5) y=[" << top1 << "," << bot1 << ") expected=[204.000,421.000)\n";
    if (std::abs(top1 - 204.0) > 1.5 || std::abs(bot1 - 421.0) > 1.5) {
        failures |= ScrollShift;
    }

    // - Group 0 (relSlot=-0.5, y=[-103, 114)): interior at (200, 40) & protruding left wing of badge at (28, 85)
    //   (outside card x>=36 so pure badge alpha is measured directly) should have alpha ~ 127.5 (50% fade-out).
    // - Group 7 (relSlot=6.5, y=[2046, 2263)): interior at (200, 2100) should have alpha ~ 127.5 (50% fade-in).
    const Pixel topCardPx = sample(pixels, 200, 40);
    const Pixel topBadgePx = sample(pixels, 28, 85);
    const Pixel botCardPx = sample(pixels, 200, 2100);
    output << "Mid-scroll fade alphas: topCardA=" << topCardPx.a << " topBadgeA=" << topBadgePx.a
        << " bottomCardA=" << botCardPx.a << " (expected ~127.5 +- 12)\n";
    if (std::abs(topCardPx.a - 127.5) > 12.0 ||
        std::abs(topBadgePx.a - 127.5) > 12.0 ||
        std::abs(botCardPx.a - 127.5) > 12.0) {
        failures |= ScrollFade;
    }

    output << "Mid-scroll failure mask=" << failures << "\n";
    return failures;
}

} // namespace phase3test
