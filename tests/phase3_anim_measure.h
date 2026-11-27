#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace stagedeck::animtest {

struct Rgb {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    uint8_t a = 0;
    bool valid = false;
};

inline bool isBrightPixel(uint8_t r, uint8_t g, uint8_t b) noexcept {
    return (static_cast<int>(r) + static_cast<int>(g) + static_cast<int>(b)) >= 40;
}

inline int l1Rgb(const Rgb& a, const Rgb& b) noexcept {
    return std::abs(static_cast<int>(a.r) - static_cast<int>(b.r)) +
           std::abs(static_cast<int>(a.g) - static_cast<int>(b.g)) +
           std::abs(static_cast<int>(a.b) - static_cast<int>(b.b));
}

inline bool matchRgb(uint8_t r, uint8_t g, uint8_t b, const Rgb& target, int tol = 24) noexcept {
    if (!target.valid) return false;
    return std::abs(static_cast<int>(r) - static_cast<int>(target.r)) +
           std::abs(static_cast<int>(g) - static_cast<int>(target.g)) +
           std::abs(static_cast<int>(b) - static_cast<int>(target.b)) <= tol;
}

inline Rgb samplePixelAt(const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t stride,
    int x, int y, uint8_t minAlpha = 180) noexcept {
    if (!bgra || x < 0 || y < 0 || static_cast<uint32_t>(x) >= w || static_cast<uint32_t>(y) >= h) return {};
    const uint8_t* p = bgra + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4;
    if (p[3] < minAlpha || !isBrightPixel(p[2], p[1], p[0])) return {};
    return Rgb{ p[2], p[1], p[0], p[3], true };
}

// Measures card right edge across [yCenter-4 .. yCenter+4].
// Accepts card interior pixels down to alpha >= 180 (covering both opaque live frames alpha=255
// and placeholder cards alpha=224, while excluding pure soft shadow whose RGB is 0 and alpha <= 64).
// fallbackRgb is only used near screen-entry (xHit < 16) when no interior pixel lies inside the card.
inline double measureRightEdgeBand(
    const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t stride,
    int yCenter, const Rgb& fallbackRgb, uint8_t& outMaxLeftAlpha) noexcept {
    outMaxLeftAlpha = 0;
    if (!bgra || w < 16 || yCenter < 4 || static_cast<uint32_t>(yCenter + 4) >= h) return -27.734;

    double sumRight = 0.0;
    int validRows = 0;
    for (int dy = -4; dy <= 4; ++dy) {
        const int y = yCenter + dy;
        const uint8_t* row = bgra + static_cast<size_t>(y) * stride;
        for (int x = 0; x < 32 && static_cast<uint32_t>(x) < w; ++x) {
            outMaxLeftAlpha = std::max(outMaxLeftAlpha, row[x * 4 + 3]);
        }
        int xHit = -1;
        const int xScanMax = static_cast<int>(std::min<uint32_t>(w - 1, 460));
        for (int x = xScanMax; x >= 0; --x) {
            const uint8_t* p = row + static_cast<size_t>(x) * 4;
            if (isBrightPixel(p[2], p[1], p[0])) {
                xHit = x;
                break;
            }
        }
        if (xHit < 0) continue;

        int rS = 0, gS = 0, bS = 0;
        const int xRef = xHit - 12;
        if (xRef >= 4) {
            const uint8_t* pr = row + static_cast<size_t>(xRef) * 4;
            if (pr[3] >= 180 && isBrightPixel(pr[2], pr[1], pr[0])) {
                rS = pr[2]; gS = pr[1]; bS = pr[0];
            }
        }
        if (rS + gS + bS < 40 && fallbackRgb.valid) {
            rS = fallbackRgb.r; gS = fallbackRgb.g; bS = fallbackRgb.b;
        }
        const double sumSolid = static_cast<double>(rS + gS + bS);
        if (sumSolid < 40.0) continue;

        const int xStart = std::max(0, xHit - 8);
        const int xEnd = std::min(static_cast<int>(w) - 1, xHit + 4);
        double covSum = 0.0;
        for (int x = xStart; x <= xEnd; ++x) {
            const uint8_t* p = row + static_cast<size_t>(x) * 4;
            const double sumPx = static_cast<double>(p[2] + p[1] + p[0]);
            covSum += std::clamp(sumPx / sumSolid, 0.0, 1.0);
        }
        sumRight += static_cast<double>(xStart) + covSum;
        ++validRows;
    }

    if (validRows > 0) {
        return sumRight / static_cast<double>(validRows);
    }

    // No bright card pixels visible: infer sub-0 edge from pure shadow alpha at x = 0 if present.
    const uint8_t a0 = bgra[static_cast<size_t>(yCenter) * stride + 3];
    if (a0 > 0) {
        const double norm = std::clamp((static_cast<double>(a0) / 255.0) / 0.22, 0.0, 1.0);
        return -21.0 * (1.0 - std::sqrt(norm));
    }
    return -27.734;
}

// Measures outer horizontal width of the card across [yCenter-4 .. yCenter+4].
// Always samples interior card RGB directly inside the card boundaries (accepting alpha >= 180)
// so a centered badge/icon inside a placeholder card never biases card edge coverage.
inline double measureWidthBand(
    const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t stride,
    int yCenter, const Rgb& fallbackCardRgb) noexcept {
    if (!bgra || w < 64 || yCenter < 4 || static_cast<uint32_t>(yCenter + 4) >= h) return 0.0;

    double sumWidth = 0.0;
    int validRows = 0;
    for (int dy = -4; dy <= 4; ++dy) {
        const uint8_t* row = bgra + static_cast<size_t>(yCenter + dy) * stride;
        int xL = -1;
        for (int x = 0; x < 120 && static_cast<uint32_t>(x) < w; ++x) {
            const uint8_t* p = row + static_cast<size_t>(x) * 4;
            if (isBrightPixel(p[2], p[1], p[0])) { xL = x; break; }
        }
        int xR = -1;
        for (int x = static_cast<int>(std::min<uint32_t>(w - 1, 460)); x >= 120; --x) {
            const uint8_t* p = row + static_cast<size_t>(x) * 4;
            if (isBrightPixel(p[2], p[1], p[0])) { xR = x; break; }
        }
        if (xL < 0 || xR <= xL + 40) continue;

        double sumLeftRef = 0.0;
        {
            const int xRefL = std::min(xR - 12, xL + 16);
            const uint8_t* pl = row + static_cast<size_t>(xRefL) * 4;
            if (pl[3] >= 180 && isBrightPixel(pl[2], pl[1], pl[0])) {
                sumLeftRef = static_cast<double>(pl[2] + pl[1] + pl[0]);
            } else if (fallbackCardRgb.valid) {
                sumLeftRef = static_cast<double>(fallbackCardRgb.r + fallbackCardRgb.g + fallbackCardRgb.b);
            }
        }
        double sumRightRef = 0.0;
        {
            const int xRefR = std::max(xL + 12, xR - 16);
            const uint8_t* pr = row + static_cast<size_t>(xRefR) * 4;
            if (pr[3] >= 180 && isBrightPixel(pr[2], pr[1], pr[0])) {
                sumRightRef = static_cast<double>(pr[2] + pr[1] + pr[0]);
            } else if (fallbackCardRgb.valid) {
                sumRightRef = static_cast<double>(fallbackCardRgb.r + fallbackCardRgb.g + fallbackCardRgb.b);
            }
        }
        if (sumLeftRef < 40.0 || sumRightRef < 40.0) continue;

        const int lStart = std::max(0, xL - 4);
        const int lEnd = std::min(static_cast<int>(w) - 1, xL + 8);
        double covL = 0.0;
        for (int x = lStart; x <= lEnd; ++x) {
            const uint8_t* p = row + static_cast<size_t>(x) * 4;
            covL += std::clamp(static_cast<double>(p[2] + p[1] + p[0]) / sumLeftRef, 0.0, 1.0);
        }
        const double leftEdge = static_cast<double>(lEnd + 1) - covL;

        const int rStart = std::max(0, xR - 8);
        const int rEnd = std::min(static_cast<int>(w) - 1, xR + 4);
        double covR = 0.0;
        for (int x = rStart; x <= rEnd; ++x) {
            const uint8_t* p = row + static_cast<size_t>(x) * 4;
            covR += std::clamp(static_cast<double>(p[2] + p[1] + p[0]) / sumRightRef, 0.0, 1.0);
        }
        const double rightEdge = static_cast<double>(rStart) + covR;
        sumWidth += (rightEdge - leftEdge);
        ++validRows;
    }
    return (validRows > 0) ? (sumWidth / static_cast<double>(validRows)) : 0.0;
}

// Measures the vertical top edge of a uniquely colored card/icon across columns [xMin .. xMax]
// using vector projection onto (fill - exterior) so placeholder gray exteriors (~22,25,29)
// and transparent/dark exteriors both give zero-bias subpixel edge positions.
inline bool measureSlotTopY(
    const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t stride,
    const Rgb& slotRgb, int xMin, int xMax, double& outTopY) noexcept {
    if (!bgra || !slotRgb.valid || h < 200 || xMin < 0 || xMax >= static_cast<int>(w) || xMin > xMax) return false;

    double sumTop = 0.0;
    int validCols = 0;
    for (int x = xMin; x <= xMax; ++x) {
        int yHit = -1;
        for (uint32_t y = 20; y + 20 < h; ++y) {
            const uint8_t* p = bgra + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4;
            if (p[3] >= 220 && matchRgb(p[2], p[1], p[0], slotRgb, 24)) {
                const uint8_t* pBelow = bgra + static_cast<size_t>(y + 8) * stride + static_cast<size_t>(x) * 4;
                if (pBelow[3] >= 220 && matchRgb(pBelow[2], pBelow[1], pBelow[0], slotRgb, 24)) {
                    yHit = static_cast<int>(y);
                    break;
                }
            }
        }
        if (yHit < 6) continue;

        const uint8_t* pExt = bgra + static_cast<size_t>(yHit - 4) * stride + static_cast<size_t>(x) * 4;
        const uint8_t* pInt = bgra + static_cast<size_t>(yHit + 4) * stride + static_cast<size_t>(x) * 4;
        const double er = pExt[2], eg = pExt[1], eb = pExt[0];
        const double fr = pInt[2], fg = pInt[1], fb = pInt[0];
        const double vr = fr - er, vg = fg - eg, vb = fb - eb;
        const double norm = vr * vr + vg * vg + vb * vb;
        if (norm < 100.0) continue;

        const int yStart = std::max(0, yHit - 6);
        const int yEnd = std::min(static_cast<int>(h) - 1, yHit + 6);
        double cov = 0.0;
        for (int y = yStart; y <= yEnd; ++y) {
            const uint8_t* p = bgra + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4;
            const double proj = ((p[2] - er) * vr + (p[1] - eg) * vg + (p[0] - eb) * vb) / norm;
            cov += std::clamp(proj, 0.0, 1.0);
        }
        sumTop += static_cast<double>(yEnd + 1) - cov;
        ++validCols;
    }
    if (validCols <= 0) return false;
    outTopY = sumTop / static_cast<double>(validCols);
    return true;
}

} // namespace stagedeck::animtest
