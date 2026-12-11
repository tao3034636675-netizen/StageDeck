#include "core/DesktopDrawerController.h"

#include <algorithm>
#include <cmath>

namespace stagedeck::core {
namespace {

bool pointInRect(const RectF& r, float x, float y) noexcept {
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

template <typename T>
void moveElement(std::vector<T>& v, int fromIdx, int toIdx) {
    if (fromIdx == toIdx || fromIdx < 0 || toIdx < 0 ||
        fromIdx >= static_cast<int>(v.size()) || toIdx >= static_cast<int>(v.size())) {
        return;
    }
    if (fromIdx < toIdx) {
        std::rotate(v.begin() + fromIdx, v.begin() + fromIdx + 1, v.begin() + toIdx + 1);
    } else {
        std::rotate(v.begin() + toIdx, v.begin() + fromIdx, v.begin() + fromIdx + 1);
    }
}

} // namespace

void DesktopDrawerController::setConfig(
    const DrawerConfig& cfg,
    const RectF& monitorRectPx,
    const RectF& workAreaPx,
    float dpiScale) {
    const bool reducedChanged = (cfg.reducedMotion != cfg_.reducedMotion);
    cfg_ = cfg;
    monitorRect_ = monitorRectPx;
    workArea_ = workAreaPx;
    dpiScale_ = std::clamp(dpiScale, 0.75f, 4.0f);
    if (!cfg_.autoShowOnEmptyStage) {
        state_ = DrawerAnimState::Hidden;
        openSpring_.snap(0.0f);
        meniscusSpring_.snap(0.0f);
        reducedFadeAnim_.snap(0.0f);
        pillAnim_.snap(0.0f);
    } else if (reducedChanged) {
        const bool shown = (state_ == DrawerAnimState::Open || state_ == DrawerAnimState::Opening);
        if (cfg_.reducedMotion) {
            reducedFadeAnim_.snap(shown ? 1.0f : 0.0f);
            openSpring_.snap(shown ? 1.0f : 0.0f);
            meniscusSpring_.snap(shown ? 1.0f : 0.0f);
        } else {
            openSpring_.snap(shown ? 1.0f : 0.0f);
            meniscusSpring_.snap(shown ? 1.0f : 0.0f);
        }
    }
    rebuildGeometry();
}

void DesktopDrawerController::setItems(std::vector<DesktopDrawerItem> items) {
    std::wstring prevHoveredId;
    float prevHoverVal = 0.0f;
    if (hoveredTileIndex_ >= 0 && hoveredTileIndex_ < static_cast<int>(items_.size())) {
        prevHoveredId = items_[static_cast<size_t>(hoveredTileIndex_)].id;
        if (hoveredTileIndex_ < static_cast<int>(hoverAnims_.size())) {
            prevHoverVal = hoverAnims_[static_cast<size_t>(hoveredTileIndex_)].value();
        }
    }
    items_ = std::move(items);
    dragActive_ = false;
    dragFromIndex_ = -1;
    dragTargetIndex_ = -1;
    settlingTileIndex_ = -1;
    pressedTileIndex_ = -1;
    dragLiftAnim_.snap(0.0f);
    pressAnim_.snap(0.0f);
    hoveredTileIndex_ = -1;
    hoverAnims_.assign(items_.size(), AnimatedScalar{ 0.0f });
    tilePosX_.assign(items_.size(), AnimatedScalar{ 0.0f });
    tilePosY_.assign(items_.size(), AnimatedScalar{ 0.0f });
    if (!prevHoveredId.empty()) {
        for (size_t i = 0; i < items_.size(); ++i) {
            if (items_[i].id == prevHoveredId) {
                hoveredTileIndex_ = static_cast<int>(i);
                hoverAnims_[i].snap(prevHoverVal);
                break;
            }
        }
    }
    rebuildGeometry();
    snapAllTilePositionsToHome();
}

void DesktopDrawerController::onStageEmptyChanged(bool emptyDesktopNoForegroundPopup, double nowMs) {
    if (!cfg_.autoShowOnEmptyStage) {
        emptyDesktopNoForegroundPopup = false;
    }

    if (emptyDesktopNoForegroundPopup) {
        const bool newlyEnteredEmpty = !stageEmptyActive_;
        stageEmptyActive_ = true;
        if (newlyEnteredEmpty) {
            dismissedInCurrentEmpty_ = false;
        }
        if (fullscreenHidden_) {
            state_ = DrawerAnimState::Hidden;
            openSpring_.snap(0.0f);
            meniscusSpring_.snap(0.0f);
            reducedFadeAnim_.snap(0.0f);
            pillAnim_.snap(0.0f);
            return;
        }
        if (!dismissedInCurrentEmpty_) {
            startOpen(nowMs);
            pillAnim_.animateTo(0.0f, nowMs, motion::MotionSpec{ 150.0f, { 0.40f, 0.0f, 0.20f, 1.0f }, false, 1.0f }, cfg_.speedMultiplier);
        } else if (state_ == DrawerAnimState::Hidden) {
            pillAnim_.animateTo(1.0f, nowMs, motion::MotionSpec{ 220.0f, { 0.22f, 1.0f, 0.36f, 1.0f }, false, 1.0f }, cfg_.speedMultiplier);
        }
    } else {
        stageEmptyActive_ = false;
        dismissedInCurrentEmpty_ = false;
        if (dragActive_ || settlingTileIndex_ >= 0 || pressedTileIndex_ >= 0) {
            dragActive_ = false;
            dragFromIndex_ = -1;
            dragTargetIndex_ = -1;
            settlingTileIndex_ = -1;
            pressedTileIndex_ = -1;
            dragLiftAnim_.snap(0.0f);
            pressAnim_.snap(0.0f);
            snapAllTilePositionsToHome();
        }
        startClose(nowMs);
        pillAnim_.animateTo(0.0f, nowMs, motion::MotionSpec{ 120.0f, { 0.40f, 0.0f, 0.20f, 1.0f }, false, 1.0f }, cfg_.speedMultiplier);
    }
}

void DesktopDrawerController::dismissManually(double nowMs) {
    if (state_ == DrawerAnimState::Hidden && dismissedInCurrentEmpty_) return;
    dismissedInCurrentEmpty_ = true;
    if (dragActive_ || settlingTileIndex_ >= 0 || pressedTileIndex_ >= 0) {
        dragActive_ = false;
        dragFromIndex_ = -1;
        dragTargetIndex_ = -1;
        settlingTileIndex_ = -1;
        pressedTileIndex_ = -1;
        dragLiftAnim_.snap(0.0f);
        pressAnim_.snap(0.0f);
        snapAllTilePositionsToHome();
    }
    hoveredTileIndex_ = -1;
    hoveredButton_ = DrawerButtonHit::None;
    cursorInside_ = false;
    cursorGlintAnim_.animateTo(0.0f, nowMs, motion::MotionSpec{ 140.0f, { 0.40f, 0.0f, 0.20f, 1.0f }, false, 1.0f });
    startClose(nowMs);
    if (!fullscreenHidden_ && stageEmptyActive_ && cfg_.autoShowOnEmptyStage) {
        pillAnim_.animateTo(1.0f, nowMs, motion::MotionSpec{ 240.0f, { 0.22f, 1.0f, 0.36f, 1.0f }, false, 1.0f }, cfg_.speedMultiplier);
    }
}

void DesktopDrawerController::setFullscreenHidden(bool hidden, double nowMs) {
    if (fullscreenHidden_ == hidden) return;
    fullscreenHidden_ = hidden;
    if (hidden) {
        state_ = DrawerAnimState::Hidden;
        openSpring_.snap(0.0f);
        meniscusSpring_.snap(0.0f);
        reducedFadeAnim_.snap(0.0f);
        pillAnim_.snap(0.0f);
        dragActive_ = false;
        dragFromIndex_ = -1;
        dragTargetIndex_ = -1;
        settlingTileIndex_ = -1;
        pressedTileIndex_ = -1;
        dragLiftAnim_.snap(0.0f);
        pressAnim_.snap(0.0f);
        snapAllTilePositionsToHome();
        hoveredTileIndex_ = -1;
        hoveredButton_ = DrawerButtonHit::None;
    } else if (stageEmptyActive_ && cfg_.autoShowOnEmptyStage) {
        if (!dismissedInCurrentEmpty_) {
            startOpen(nowMs);
            pillAnim_.animateTo(0.0f, nowMs, motion::MotionSpec{ 150.0f, { 0.40f, 0.0f, 0.20f, 1.0f }, false, 1.0f }, cfg_.speedMultiplier);
        } else if (state_ == DrawerAnimState::Hidden) {
            pillAnim_.animateTo(1.0f, nowMs, motion::MotionSpec{ 220.0f, { 0.22f, 1.0f, 0.36f, 1.0f }, false, 1.0f }, cfg_.speedMultiplier);
        }
    }
}

void DesktopDrawerController::revealFromBottom(double nowMs) {
    if (fullscreenHidden_ || !cfg_.autoShowOnEmptyStage || !stageEmptyActive_) return;
    dismissedInCurrentEmpty_ = false;
    startOpen(nowMs);
    pillAnim_.animateTo(0.0f, nowMs, motion::MotionSpec{ 150.0f, { 0.40f, 0.0f, 0.20f, 1.0f }, false, 1.0f }, cfg_.speedMultiplier);
}

void DesktopDrawerController::syncSpringClock(double nowMs) noexcept {
    if (lastTickMs_ >= 0.0 && nowMs > lastTickMs_) {
        const double dtSec = (nowMs - lastTickMs_) * 0.001;
        if (openSpring_.active || meniscusSpring_.active) {
            openSpring_.advance(dtSec);
            meniscusSpring_.advance(dtSec);
        }
    }
    lastTickMs_ = nowMs;
}

void DesktopDrawerController::startOpen(double nowMs) {
    if (state_ == DrawerAnimState::Open || state_ == DrawerAnimState::Opening) return;
    syncSpringClock(nowMs);
    state_ = DrawerAnimState::Opening;
    if (cfg_.reducedMotion) {
        const motion::MotionSpec spec = motion::MotionSpec::reducedMotionFade(cfg_.reducedMotionFadeMs);
        reducedFadeAnim_.animateTo(1.0f, nowMs, spec, cfg_.speedMultiplier);
        openSpring_.snap(1.0f);
        meniscusSpring_.snap(1.0f);
    } else {
        const float spd = std::clamp(cfg_.speedMultiplier, 0.25f, 3.0f);
        // Slightly underdamped primary spring + lagged meniscus spring create creamy water-like viscosity
        openSpring_.animateTo(1.0f, 15.6f * spd, 0.65f);
        meniscusSpring_.animateTo(1.0f, 12.2f * spd, 0.60f);
    }
}

void DesktopDrawerController::startClose(double nowMs) {
    if (state_ == DrawerAnimState::Hidden || state_ == DrawerAnimState::Closing) return;
    syncSpringClock(nowMs);
    state_ = DrawerAnimState::Closing;
    if (cfg_.reducedMotion) {
        const motion::MotionSpec spec = motion::MotionSpec::reducedMotionFade(cfg_.reducedMotionFadeMs);
        reducedFadeAnim_.animateTo(0.0f, nowMs, spec, cfg_.speedMultiplier);
        openSpring_.snap(0.0f);
        meniscusSpring_.snap(0.0f);
    } else {
        const float spd = std::clamp(cfg_.speedMultiplier, 0.25f, 3.0f);
        openSpring_.animateTo(0.0f, 18.5f * spd, 0.88f);
        meniscusSpring_.animateTo(0.0f, 13.8f * spd, 0.80f);
    }
}

bool DesktopDrawerController::tick(double nowMs) {
    if (lastTickMs_ < 0.0) lastTickMs_ = nowMs;
    const double dtSec = std::max(0.0, (nowMs - lastTickMs_) * 0.001);
    lastTickMs_ = nowMs;
    elapsedSec_ += std::min(dtSec, 0.1);

    bool changed = false;
    if (cfg_.reducedMotion) {
        changed = reducedFadeAnim_.advance(nowMs) || changed;
    } else {
        changed = openSpring_.advance(dtSec) || changed;
        changed = meniscusSpring_.advance(dtSec) || changed;
    }
    changed = pillAnim_.advance(nowMs) || changed;
    changed = scrollAnim_.advance(nowMs) || changed;
    changed = cursorGlintAnim_.advance(nowMs) || changed;
    changed = pressAnim_.advance(nowMs) || changed;
    changed = dragLiftAnim_.advance(nowMs) || changed;

    for (auto& ha : hoverAnims_) {
        changed = ha.advance(nowMs) || changed;
    }
    for (auto& tx : tilePosX_) {
        changed = tx.advance(nowMs) || changed;
    }
    for (auto& ty : tilePosY_) {
        changed = ty.advance(nowMs) || changed;
    }

    // Smooth edge auto-scroll when dragging a tile near the top/bottom viewport edge of a scrollable grid.
    if (dragActive_ && maxScrollPx_ > 1.0f && dtSec > 0.0) {
        const float edgeBand = 28.0f * dpiScale_;
        float scrollVel = 0.0f;
        if (dragCursorY_ < gridViewportLocal_.top + edgeBand && scrollTargetPx_ > 0.0f) {
            const float factor = std::clamp((gridViewportLocal_.top + edgeBand - dragCursorY_) / edgeBand, 0.15f, 1.5f);
            scrollVel = -320.0f * dpiScale_ * factor;
        } else if (dragCursorY_ > gridViewportLocal_.bottom - edgeBand && scrollTargetPx_ < maxScrollPx_) {
            const float factor = std::clamp((dragCursorY_ - (gridViewportLocal_.bottom - edgeBand)) / edgeBand, 0.15f, 1.5f);
            scrollVel = 320.0f * dpiScale_ * factor;
        }
        if (scrollVel != 0.0f) {
            const float nextScroll = std::clamp(
                scrollTargetPx_ + scrollVel * static_cast<float>(std::min(dtSec, 0.05)),
                0.0f, maxScrollPx_);
            if (std::fabs(nextScroll - scrollTargetPx_) > 0.05f) {
                scrollTargetPx_ = nextScroll;
                scrollAnim_.snap(scrollTargetPx_);
                recomputeDragTarget(nowMs);
                changed = true;
            }
        }
    }

    if (!dragActive_ && settlingTileIndex_ >= 0) {
        const bool xAct = (settlingTileIndex_ < static_cast<int>(tilePosX_.size())) &&
            tilePosX_[static_cast<size_t>(settlingTileIndex_)].isActive();
        const bool yAct = (settlingTileIndex_ < static_cast<int>(tilePosY_.size())) &&
            tilePosY_[static_cast<size_t>(settlingTileIndex_)].isActive();
        if (!dragLiftAnim_.isActive() && !xAct && !yAct) {
            settlingTileIndex_ = -1;
            changed = true;
        }
    }

    const bool bodyStillActive = cfg_.reducedMotion
        ? reducedFadeAnim_.isActive()
        : (openSpring_.active || meniscusSpring_.active);

    if (state_ == DrawerAnimState::Opening && !bodyStillActive) {
        state_ = DrawerAnimState::Open;
        changed = true;
    } else if (state_ == DrawerAnimState::Closing && !bodyStillActive) {
        state_ = DrawerAnimState::Hidden;
        changed = true;
    }

    return changed;
}

bool DesktopDrawerController::isTileMotionActive() const noexcept {
    if (pressAnim_.isActive() || dragLiftAnim_.isActive() || settlingTileIndex_ >= 0) {
        return true;
    }
    for (const auto& tx : tilePosX_) {
        if (tx.isActive()) return true;
    }
    for (const auto& ty : tilePosY_) {
        if (ty.isActive()) return true;
    }
    if (dragActive_ && maxScrollPx_ > 1.0f) {
        const float edgeBand = 28.0f * dpiScale_;
        if ((dragCursorY_ < gridViewportLocal_.top + edgeBand && scrollTargetPx_ > 0.0f) ||
            (dragCursorY_ > gridViewportLocal_.bottom - edgeBand && scrollTargetPx_ < maxScrollPx_)) {
            return true;
        }
    }
    return false;
}

bool DesktopDrawerController::isAnimating() const noexcept {
    const bool bodyActive = cfg_.reducedMotion
        ? reducedFadeAnim_.isActive()
        : (openSpring_.active || meniscusSpring_.active);
    if (bodyActive || pillAnim_.isActive() || scrollAnim_.isActive() || cursorGlintAnim_.isActive() ||
        isTileMotionActive()) {
        return true;
    }
    for (const auto& ha : hoverAnims_) {
        if (ha.isActive()) return true;
    }
    return false;
}

bool DesktopDrawerController::isExpandedOrAnimating() const noexcept {
    if (state_ != DrawerAnimState::Hidden) return true;
    return cfg_.reducedMotion ? (reducedFadeAnim_.value() > 1e-3f) : (openSpring_.value > 1e-3f);
}

bool DesktopDrawerController::isPillShown() const noexcept {
    return stageEmptyActive_ && dismissedInCurrentEmpty_ && !isExpandedOrAnimating() && pillAnim_.value() > 1e-3f;
}

void DesktopDrawerController::rebuildGeometry() {
    const float d = dpiScale_;
    const float waLeft = workArea_.left;
    const float waTop = workArea_.top;
    const float waRight = std::max(workArea_.left + 360.0f, workArea_.right);
    const float waBottom = std::max(workArea_.top + 260.0f, workArea_.bottom);
    const float waW = waRight - waLeft;
    const float waH = waBottom - waTop;

    const float sidePad = cfg_.sideMarginDip * d;
    const float hPad = cfg_.horizontalPadDip * d;
    const float headerH = cfg_.headerHeightDip * d;
    const float botPad = cfg_.bottomPadDip * d;
    const float tileW = cfg_.tileWidthDip * d;
    const float tileH = cfg_.tileHeightDip * d;
    const float gapX = cfg_.tileGapX * d;
    const float gapY = cfg_.tileGapY * d;

    const float maxAllowedW = std::clamp(waW - 2.0f * sidePad, 380.0f * d, cfg_.maxSheetWidthDip * d);
    const float maxGridInnerW = std::max(tileW, maxAllowedW - 2.0f * hPad);
    const int maxColsFit = std::clamp(
        static_cast<int>(std::floor((maxGridInnerW + gapX) / (tileW + gapX))),
        4, 8);

    const int nItems = static_cast<int>(items_.size());
    columns_ = (nItems > 0 && nItems < maxColsFit)
        ? std::max(std::min(maxColsFit, 4), nItems)
        : maxColsFit;
    totalRows_ = (nItems > 0) ? ((nItems + columns_ - 1) / columns_) : 1;

    const float cardW = 2.0f * hPad + static_cast<float>(columns_) * tileW +
        static_cast<float>(std::max(0, columns_ - 1)) * gapX;
    const int maxVisRows = std::clamp(cfg_.maxVisibleRows, 1, 5);
    const int visRows = std::min(totalRows_, maxVisRows);

    float viewportH = static_cast<float>(visRows) * tileH +
        static_cast<float>(std::max(0, visRows - 1)) * gapY;
    const float maxSheetH = std::max(headerH + botPad + tileH, waH * 0.56f);
    float cardH = headerH + viewportH + botPad;
    if (cardH > maxSheetH) {
        cardH = maxSheetH;
        viewportH = std::max(tileH, cardH - headerH - botPad);
    }

    const float contentH = static_cast<float>(totalRows_) * tileH +
        static_cast<float>(std::max(0, totalRows_ - 1)) * gapY;
    maxScrollPx_ = std::max(0.0f, contentH - viewportH);
    scrollTargetPx_ = std::clamp(scrollTargetPx_, 0.0f, maxScrollPx_);
    if (!scrollAnim_.isActive()) {
        scrollAnim_.snap(std::clamp(scrollAnim_.value(), 0.0f, maxScrollPx_));
    }

    const float cardL = std::round(waLeft + (waW - cardW) * 0.5f);
    const float cardB = std::round(waBottom - cfg_.bottomMarginDip * d);
    const float cardT = std::round(cardB - cardH);
    cardRectScreen_ = RectF{ cardL, cardT, cardL + cardW, cardB };

    gridViewportLocal_ = RectF{ hPad, headerH, cardW - hPad, headerH + viewportH };

    // Symmetrical Apple Sheet Header Alignment:
    // Grabber pill sits neatly at top center (y = 8 DIP);
    // Title, Count Pill, and 3 circular action controls share exact vertical row centerline (32.5 DIP)
    // and inset cleanly clear of the 34 DIP continuous corner slopes.
    const float grabW = 40.0f * d;
    const float grabH = 4.2f * d;
    const float grabX = (cardW - grabW) * 0.5f;
    const float grabY = 8.0f * d;
    buttons_.grabberPill = RectF{ grabX - 16.0f * d, 0.0f, grabX + grabW + 16.0f * d, grabY + grabH + 8.0f * d };

    const float rowCenterY = std::round(32.5f * d);
    const float titleH = 26.0f * d;
    const float leftInset = hPad + 2.0f * d;
    buttons_.titleRect = RectF{
        leftInset,
        rowCenterY - titleH * 0.5f,
        leftInset + 64.0f * d,
        rowCenterY + titleH * 0.5f,
    };

    const float badgeW = 58.0f * d;
    const float badgeH = 22.0f * d;
    const float badgeL = buttons_.titleRect.right + 8.0f * d;
    buttons_.badgeRect = RectF{
        badgeL,
        rowCenterY - badgeH * 0.5f,
        badgeL + badgeW,
        rowCenterY + badgeH * 0.5f,
    };

    const float btnSz = 28.0f * d;
    const float btnGap = 9.0f * d;
    const float btnTop = std::round(rowCenterY - btnSz * 0.5f);
    const float rightInset = cardW - hPad - 2.0f * d;
    float rx = rightInset;
    buttons_.collapseBtn = RectF{ rx - btnSz, btnTop, rx, btnTop + btnSz };
    rx -= (btnSz + btnGap);
    buttons_.refreshBtn = RectF{ rx - btnSz, btnTop, rx, btnTop + btnSz };
    rx -= (btnSz + btnGap);
    buttons_.openFolderBtn = RectF{ rx - btnSz, btnTop, rx, btnTop + btnSz };

    const float pillW = std::round(162.0f * d);
    const float pillH = std::round(32.0f * d);
    const float pillL = std::round(waLeft + (waW - pillW) * 0.5f);
    const float pillB = std::round(waBottom - 10.0f * d);
    pillRectScreen_ = RectF{ pillL, pillB - pillH, pillL + pillW, pillB };

    if (!dragActive_ && settlingTileIndex_ < 0) {
        snapAllTilePositionsToHome();
    }
}

std::pair<float, float> DesktopDrawerController::slotContentPos(int slotIdx) const noexcept {
    const float d = dpiScale_;
    const float pitchX = (cfg_.tileWidthDip + cfg_.tileGapX) * d;
    const float pitchY = (cfg_.tileHeightDip + cfg_.tileGapY) * d;
    const int cols = std::max(1, columns_);
    const int safeIdx = std::max(0, slotIdx);
    const int col = safeIdx % cols;
    const int row = safeIdx / cols;
    return { static_cast<float>(col) * pitchX, static_cast<float>(row) * pitchY };
}

int DesktopDrawerController::visualSlotForItem(int itemIdx, int dragFromIdx, int dragTargetIdx) noexcept {
    if (dragFromIdx < 0 || dragTargetIdx < 0 || dragFromIdx == dragTargetIdx || itemIdx == dragFromIdx) {
        return itemIdx;
    }
    if (dragTargetIdx > dragFromIdx) {
        if (itemIdx > dragFromIdx && itemIdx <= dragTargetIdx) return itemIdx - 1;
    } else {
        if (itemIdx >= dragTargetIdx && itemIdx < dragFromIdx) return itemIdx + 1;
    }
    return itemIdx;
}

void DesktopDrawerController::snapAllTilePositionsToHome() {
    if (tilePosX_.size() != items_.size()) tilePosX_.assign(items_.size(), AnimatedScalar{ 0.0f });
    if (tilePosY_.size() != items_.size()) tilePosY_.assign(items_.size(), AnimatedScalar{ 0.0f });
    for (int i = 0; i < static_cast<int>(items_.size()); ++i) {
        const auto [x, y] = slotContentPos(i);
        tilePosX_[static_cast<size_t>(i)].snap(x);
        tilePosY_[static_cast<size_t>(i)].snap(y);
    }
}

RectF DesktopDrawerController::computeDraggedTileRectLocal() const noexcept {
    const float d = dpiScale_;
    const float tileW = cfg_.tileWidthDip * d;
    const float tileH = cfg_.tileHeightDip * d;
    const float padClamp = 6.0f * d;
    const float maxL = std::max(padClamp, cardRectScreen_.width() - tileW - padClamp);
    const float minT = std::max(padClamp, gridViewportLocal_.top - 10.0f * d);
    const float maxT = std::max(minT, cardRectScreen_.height() - tileH - padClamp);
    const float left = std::clamp(dragCursorX_ - dragGrabOffsetX_, padClamp, maxL);
    const float top = std::clamp(dragCursorY_ - dragGrabOffsetY_, minT, maxT);
    return RectF{ left, top, left + tileW, top + tileH };
}

void DesktopDrawerController::animateTilesToVisualSlots(double nowMs) {
    const motion::MotionSpec reflowSpec{ 185.0f, { 0.22f, 1.0f, 0.36f, 1.0f }, false, 1.0f };
    const int n = static_cast<int>(items_.size());
    if (tilePosX_.size() != items_.size() || tilePosY_.size() != items_.size()) {
        snapAllTilePositionsToHome();
    }
    for (int i = 0; i < n; ++i) {
        if (dragActive_ && i == dragFromIndex_) continue;
        const int slot = dragActive_ ? visualSlotForItem(i, dragFromIndex_, dragTargetIndex_) : i;
        const auto [tx, ty] = slotContentPos(slot);
        auto& ax = tilePosX_[static_cast<size_t>(i)];
        auto& ay = tilePosY_[static_cast<size_t>(i)];
        if (cfg_.reducedMotion) {
            ax.snap(tx);
            ay.snap(ty);
        } else {
            if (std::fabs(ax.target() - tx) > 0.25f || (!ax.isActive() && std::fabs(ax.value() - tx) > 0.25f)) {
                ax.animateTo(tx, nowMs, reflowSpec, cfg_.speedMultiplier, -1.0f, true);
            }
            if (std::fabs(ay.target() - ty) > 0.25f || (!ay.isActive() && std::fabs(ay.value() - ty) > 0.25f)) {
                ay.animateTo(ty, nowMs, reflowSpec, cfg_.speedMultiplier, -1.0f, true);
            }
        }
    }
}

void DesktopDrawerController::recomputeDragTarget(double nowMs) {
    if (!dragActive_ || items_.empty() || columns_ <= 0) return;
    const float d = dpiScale_;
    const float pitchX = std::max(1.0f, (cfg_.tileWidthDip + cfg_.tileGapX) * d);
    const float pitchY = std::max(1.0f, (cfg_.tileHeightDip + cfg_.tileGapY) * d);
    const RectF dragRc = computeDraggedTileRectLocal();
    const float cx = (dragRc.left + dragRc.right) * 0.5f - gridViewportLocal_.left;
    const float cy = (dragRc.top + dragRc.bottom) * 0.5f - gridViewportLocal_.top + scrollAnim_.value();

    const int col = std::clamp(static_cast<int>(std::floor(cx / pitchX)), 0, columns_ - 1);
    const int row = std::clamp(static_cast<int>(std::floor(cy / pitchY)), 0, std::max(0, totalRows_ - 1));
    const int nextTarget = std::clamp(row * columns_ + col, 0, static_cast<int>(items_.size()) - 1);
    if (nextTarget != dragTargetIndex_) {
        dragTargetIndex_ = nextTarget;
        animateTilesToVisualSlots(nowMs);
    }
}

int DesktopDrawerController::hitTestTileAtLocal(float localX, float localY) const noexcept {
    if (hitTestButtonLocal(localX, localY) != DrawerButtonHit::None) return -1;
    return hitTestTileLocal(localX, localY);
}

void DesktopDrawerController::setPressedTile(int itemIndex, double nowMs) {
    if (dragActive_) return;
    const int valid = (itemIndex >= 0 && itemIndex < static_cast<int>(items_.size())) ? itemIndex : -1;
    if (valid == pressedTileIndex_) return;
    pressedTileIndex_ = valid;
    if (cfg_.reducedMotion) {
        pressAnim_.snap(valid >= 0 ? 1.0f : 0.0f);
    } else {
        const motion::MotionSpec pressSpec{ 90.0f, { 0.22f, 1.0f, 0.36f, 1.0f }, false, 1.0f };
        pressAnim_.animateTo(valid >= 0 ? 1.0f : 0.0f, nowMs, pressSpec, cfg_.speedMultiplier, -1.0f, true);
    }
}

bool DesktopDrawerController::beginTileDrag(int itemIndex, float localX, float localY, double nowMs) {
    if (itemIndex < 0 || itemIndex >= static_cast<int>(items_.size())) return false;
    if (tilePosX_.size() != items_.size() || tilePosY_.size() != items_.size()) {
        snapAllTilePositionsToHome();
    }

    const float d = dpiScale_;
    const float tileW = cfg_.tileWidthDip * d;
    const float tileH = cfg_.tileHeightDip * d;
    const float tileLeft = gridViewportLocal_.left + tilePosX_[static_cast<size_t>(itemIndex)].value();
    const float tileTop = gridViewportLocal_.top + tilePosY_[static_cast<size_t>(itemIndex)].value() - scrollAnim_.value();

    dragActive_ = true;
    dragFromIndex_ = itemIndex;
    dragTargetIndex_ = itemIndex;
    settlingTileIndex_ = -1;
    pressedTileIndex_ = -1;
    pressAnim_.snap(0.0f);

    dragGrabOffsetX_ = std::clamp(localX - tileLeft, 0.0f, tileW);
    dragGrabOffsetY_ = std::clamp(localY - tileTop, 0.0f, tileH);
    dragCursorX_ = localX;
    dragCursorY_ = localY;
    cursorLocalX_ = localX;
    cursorLocalY_ = localY;

    hoveredButton_ = DrawerButtonHit::None;
    hoveredTileIndex_ = -1;
    const motion::MotionSpec hoverOut{ 120.0f, { 0.40f, 0.0f, 0.20f, 1.0f }, false, 1.0f };
    for (auto& ha : hoverAnims_) {
        ha.animateTo(0.0f, nowMs, hoverOut, cfg_.speedMultiplier);
    }

    if (cfg_.reducedMotion) {
        dragLiftAnim_.snap(1.0f);
    } else {
        const motion::MotionSpec liftSpec{ 140.0f, { 0.20f, 0.90f, 0.30f, 1.0f }, false, 1.0f };
        dragLiftAnim_.animateTo(1.0f, nowMs, liftSpec, cfg_.speedMultiplier, -1.0f, true);
    }
    recomputeDragTarget(nowMs);
    return true;
}

bool DesktopDrawerController::updateTileDragLocal(float localX, float localY, double nowMs) {
    if (!dragActive_) return false;
    dragCursorX_ = localX;
    dragCursorY_ = localY;
    cursorLocalX_ = localX;
    cursorLocalY_ = localY;
    const bool insideCard = pointInRect(RectF{ 0.0f, 0.0f, cardRectScreen_.width(), cardRectScreen_.height() }, localX, localY);
    if (insideCard != cursorInside_) {
        cursorInside_ = insideCard;
        cursorGlintAnim_.animateTo(insideCard ? 1.0f : 0.0f, nowMs,
            motion::MotionSpec{ 180.0f, { 0.22f, 1.0f, 0.36f, 1.0f }, false, 1.0f });
    }
    recomputeDragTarget(nowMs);
    return true;
}

DrawerDragEndResult DesktopDrawerController::endTileDrag(double nowMs, bool cancelled) {
    if (!dragActive_) return DrawerDragEndResult{};

    const int n = static_cast<int>(items_.size());
    const int fromIdx = dragFromIndex_;
    const int toIdx = cancelled ? fromIdx : dragTargetIndex_;
    const RectF dragRc = computeDraggedTileRectLocal();
    const float startContentX = dragRc.left - gridViewportLocal_.left;
    const float startContentY = dragRc.top - gridViewportLocal_.top + scrollAnim_.value();

    dragActive_ = false;
    dragFromIndex_ = -1;
    dragTargetIndex_ = -1;

    const bool committed = (!cancelled && fromIdx >= 0 && toIdx >= 0 && fromIdx != toIdx && fromIdx < n && toIdx < n);
    if (committed) {
        moveElement(items_, fromIdx, toIdx);
        moveElement(hoverAnims_, fromIdx, toIdx);
        moveElement(tilePosX_, fromIdx, toIdx);
        moveElement(tilePosY_, fromIdx, toIdx);
    }

    const int finalIdx = committed ? toIdx : fromIdx;
    if (finalIdx >= 0 && finalIdx < n) {
        tilePosX_[static_cast<size_t>(finalIdx)].snap(startContentX);
        tilePosY_[static_cast<size_t>(finalIdx)].snap(startContentY);
        settlingTileIndex_ = finalIdx;
    } else {
        settlingTileIndex_ = -1;
    }

    if (cfg_.reducedMotion) {
        snapAllTilePositionsToHome();
        dragLiftAnim_.snap(0.0f);
        settlingTileIndex_ = -1;
    } else {
        const motion::MotionSpec settleSpec{ 165.0f, { 0.22f, 1.0f, 0.36f, 1.0f }, false, 1.0f };
        for (int i = 0; i < n; ++i) {
            const auto [tx, ty] = slotContentPos(i);
            tilePosX_[static_cast<size_t>(i)].animateTo(tx, nowMs, settleSpec, cfg_.speedMultiplier, -1.0f, true);
            tilePosY_[static_cast<size_t>(i)].animateTo(ty, nowMs, settleSpec, cfg_.speedMultiplier, -1.0f, true);
        }
        dragLiftAnim_.animateTo(0.0f, nowMs, settleSpec, cfg_.speedMultiplier, -1.0f, true);
    }

    return DrawerDragEndResult{ true, committed, fromIdx, finalIdx };
}

DrawerButtonHit DesktopDrawerController::hitTestButtonLocal(float lx, float ly) const noexcept {
    if (pointInRect(buttons_.collapseBtn, lx, ly)) return DrawerButtonHit::Collapse;
    if (pointInRect(buttons_.refreshBtn, lx, ly)) return DrawerButtonHit::Refresh;
    if (pointInRect(buttons_.openFolderBtn, lx, ly)) return DrawerButtonHit::OpenFolder;
    if (pointInRect(buttons_.grabberPill, lx, ly)) return DrawerButtonHit::Grabber;
    return DrawerButtonHit::None;
}

int DesktopDrawerController::hitTestTileLocal(float lx, float ly) const noexcept {
    if (!pointInRect(gridViewportLocal_, lx, ly) || items_.empty()) return -1;
    const float d = dpiScale_;
    const float tileW = cfg_.tileWidthDip * d;
    const float tileH = cfg_.tileHeightDip * d;
    const float gapX = cfg_.tileGapX * d;
    const float gapY = cfg_.tileGapY * d;
    const float scrollY = scrollAnim_.value();

    const float gx = lx - gridViewportLocal_.left;
    const float gy = (ly - gridViewportLocal_.top) + scrollY;
    if (gx < 0.0f || gy < 0.0f) return -1;

    const float pitchX = tileW + gapX;
    const float pitchY = tileH + gapY;
    const int col = static_cast<int>(std::floor(gx / pitchX));
    const int row = static_cast<int>(std::floor(gy / pitchY));
    if (col < 0 || col >= columns_ || row < 0 || row >= totalRows_) return -1;

    const float inCellX = gx - static_cast<float>(col) * pitchX;
    const float inCellY = gy - static_cast<float>(row) * pitchY;
    if (inCellX > tileW || inCellY > tileH) return -1;

    const int idx = row * columns_ + col;
    return (idx >= 0 && idx < static_cast<int>(items_.size())) ? idx : -1;
}

void DesktopDrawerController::onCursorMoveLocal(float localX, float localY, double nowMs) {
    cursorLocalX_ = localX;
    cursorLocalY_ = localY;
    const bool insideCard = pointInRect(RectF{ 0.0f, 0.0f, cardRectScreen_.width(), cardRectScreen_.height() }, localX, localY);
    if (insideCard != cursorInside_) {
        cursorInside_ = insideCard;
        cursorGlintAnim_.animateTo(insideCard ? 1.0f : 0.0f, nowMs,
            motion::MotionSpec{ 180.0f, { 0.22f, 1.0f, 0.36f, 1.0f }, false, 1.0f });
    }

    hoveredButton_ = hitTestButtonLocal(localX, localY);
    const int newTile = (hoveredButton_ == DrawerButtonHit::None) ? hitTestTileLocal(localX, localY) : -1;
    if (newTile != hoveredTileIndex_) {
        const motion::MotionSpec hoverIn{ 140.0f, { 0.22f, 1.0f, 0.36f, 1.0f }, false, 1.0f };
        const motion::MotionSpec hoverOut{ 165.0f, { 0.40f, 0.0f, 0.20f, 1.0f }, false, 1.0f };
        if (hoveredTileIndex_ >= 0 && hoveredTileIndex_ < static_cast<int>(hoverAnims_.size())) {
            hoverAnims_[static_cast<size_t>(hoveredTileIndex_)].animateTo(0.0f, nowMs, hoverOut, cfg_.speedMultiplier);
        }
        hoveredTileIndex_ = newTile;
        if (hoveredTileIndex_ >= 0 && hoveredTileIndex_ < static_cast<int>(hoverAnims_.size())) {
            hoverAnims_[static_cast<size_t>(hoveredTileIndex_)].animateTo(1.0f, nowMs, hoverIn, cfg_.speedMultiplier);
        }
    }
}

void DesktopDrawerController::clearHover(double nowMs) {
    cursorInside_ = false;
    cursorGlintAnim_.animateTo(0.0f, nowMs,
        motion::MotionSpec{ 180.0f, { 0.40f, 0.0f, 0.20f, 1.0f }, false, 1.0f });
    hoveredButton_ = DrawerButtonHit::None;
    if (hoveredTileIndex_ >= 0 && hoveredTileIndex_ < static_cast<int>(hoverAnims_.size())) {
        const motion::MotionSpec hoverOut{ 165.0f, { 0.40f, 0.0f, 0.20f, 1.0f }, false, 1.0f };
        hoverAnims_[static_cast<size_t>(hoveredTileIndex_)].animateTo(0.0f, nowMs, hoverOut, cfg_.speedMultiplier);
    }
    hoveredTileIndex_ = -1;
}

DrawerClickResult DesktopDrawerController::onMouseClickLocal(float localX, float localY, double nowMs) {
    onCursorMoveLocal(localX, localY, nowMs);
    if (hoveredButton_ == DrawerButtonHit::Collapse || hoveredButton_ == DrawerButtonHit::Grabber) {
        dismissManually(nowMs);
        return DrawerClickResult{ true, DrawerActionId::CollapseDrawer, -1 };
    }
    if (hoveredButton_ == DrawerButtonHit::Refresh) {
        return DrawerClickResult{ true, DrawerActionId::RefreshItems, -1 };
    }
    if (hoveredButton_ == DrawerButtonHit::OpenFolder) {
        return DrawerClickResult{ true, DrawerActionId::OpenDesktopFolder, -1 };
    }
    if (hoveredTileIndex_ >= 0 && hoveredTileIndex_ < static_cast<int>(items_.size())) {
        return DrawerClickResult{ true, DrawerActionId::OpenItem, hoveredTileIndex_ };
    }
    return DrawerClickResult{
        pointInRect(RectF{ 0.0f, 0.0f, cardRectScreen_.width(), cardRectScreen_.height() }, localX, localY),
        DrawerActionId::None, -1 };
}

bool DesktopDrawerController::onWheel(float deltaNotches, double nowMs) {
    if (maxScrollPx_ <= 0.5f || std::fabs(deltaNotches) < 1e-4f) return false;
    const float stepPx = (cfg_.tileHeightDip + cfg_.tileGapY) * dpiScale_ * 0.65f;
    const float nextTarget = std::clamp(scrollTargetPx_ - deltaNotches * stepPx, 0.0f, maxScrollPx_);
    if (std::fabs(nextTarget - scrollTargetPx_) < 0.25f) return false;
    scrollTargetPx_ = nextTarget;
    // Gentle ease-out over ~320ms: the old 180ms / (0.22,1.0) curve moved ~60px in the first frame and stopped
    // dead between wheel notches, which read as stutter. A longer glide lets consecutive notches chain smoothly.
    const motion::MotionSpec scrollSpec{ 320.0f, { 0.25f, 0.55f, 0.30f, 1.0f }, false, 1.0f };
    scrollAnim_.animateTo(scrollTargetPx_, nowMs, scrollSpec, cfg_.speedMultiplier, -1.0f, scrollAnim_.isActive());
    return true;
}

DrawerVisualSnapshot DesktopDrawerController::buildSnapshot() const {
    DrawerVisualSnapshot snap{};
    snap.state = state_;
    snap.stageEmptyActive = stageEmptyActive_;
    snap.dismissedManually = dismissedInCurrentEmpty_;
    snap.dpiScale = dpiScale_;
    snap.cardRectScreen = cardRectScreen_;
    snap.pillRectScreen = pillRectScreen_;
    snap.gridViewportLocal = gridViewportLocal_;
    snap.buttons = buttons_;
    snap.cursorLocalX = cursorLocalX_;
    snap.cursorLocalY = cursorLocalY_;
    snap.cursorGlintAlpha = std::clamp(cursorGlintAnim_.value(), 0.0f, 1.0f);
    snap.scrollOffsetPx = scrollAnim_.value();
    snap.maxScrollPx = maxScrollPx_;
    snap.columns = columns_;
    snap.totalRows = totalRows_;
    snap.hoveredButton = hoveredButton_;
    snap.hoveredTileIndex = hoveredTileIndex_;
    snap.dragActive = dragActive_;
    snap.dragFromIndex = dragFromIndex_;
    snap.dragTargetIndex = dragTargetIndex_;
    snap.settlingTileIndex = settlingTileIndex_;
    snap.dragLiftProgress = std::clamp(dragLiftAnim_.value(), 0.0f, 1.0f);
    snap.cornerRadiusPx = cfg_.cornerRadiusDip * dpiScale_;
    snap.phaseTimeSec = static_cast<float>(elapsedSec_);

    if (cfg_.reducedMotion) {
        const float p = std::clamp(reducedFadeAnim_.value(), 0.0f, 1.0f);
        snap.progress = p;
        snap.translateY = 0.0f;
        snap.scaleX = 1.0f;
        snap.scaleY = 1.0f;
        snap.archPx = 0.0f;
        snap.fluidEnergy = 0.0f;
        snap.opacity = p;
    } else {
        const float p = openSpring_.value;
        const float pm = meniscusSpring_.value;
        const float lag = p - pm; // Positive when surging up, negative on liquid squash/recoil!
        const float travelPx = std::max(96.0f, cardRectScreen_.height() * 0.62f + 42.0f * dpiScale_);

        snap.progress = p;
        snap.translateY = (1.0f - p) * travelPx;
        // Volume-conserving liquid elasticity + viscous meniscus dome
        snap.scaleY = std::clamp(0.88f + 0.12f * p + lag * 0.22f, 0.84f, 1.09f);
        snap.scaleX = std::clamp(0.93f + 0.07f * p - lag * 0.11f, 0.88f, 1.05f);
        snap.archPx = std::clamp(lag * 56.0f * dpiScale_, -16.0f * dpiScale_, 26.0f * dpiScale_);
        snap.fluidEnergy = std::clamp(
            std::fabs(openSpring_.velocity) * 0.16f + std::fabs(lag) * 2.2f,
            0.0f, 1.0f);
        snap.opacity = std::clamp(p / 0.42f, 0.0f, 1.0f);
    }

    if (fullscreenHidden_) {
        snap.sheetVisible = false;
        snap.pillVisible = false;
        snap.opacity = 0.0f;
        snap.pillOpacity = 0.0f;
        return snap;
    }

    snap.sheetVisible = (state_ != DrawerAnimState::Hidden) || (snap.opacity > 1e-3f);
    snap.pillVisible = isPillShown();
    snap.pillOpacity = std::clamp(pillAnim_.value(), 0.0f, 1.0f);

    const float d = dpiScale_;
    const float tileW = cfg_.tileWidthDip * d;
    const float tileH = cfg_.tileHeightDip * d;
    const float gapX = cfg_.tileGapX * d;
    const float gapY = cfg_.tileGapY * d;
    const float pitchY = std::max(1.0f, tileH + gapY);
    const int nItems = static_cast<int>(items_.size());
    if (dragActive_ && dragTargetIndex_ >= 0 && dragTargetIndex_ < nItems) {
        const auto [px, py] = slotContentPos(dragTargetIndex_);
        const float pl = gridViewportLocal_.left + px;
        const float pt = gridViewportLocal_.top + py - snap.scrollOffsetPx;
        snap.dragPlaceholderRectLocal = RectF{ pl, pt, pl + tileW, pt + tileH };
    }
    if (nItems > 0 && columns_ > 0) {
        const float padVis = 8.0f * d;
        const bool useAnimatedPos = dragActive_ || settlingTileIndex_ >= 0 || isTileMotionActive();
        const float pressVal = std::clamp(pressAnim_.value(), 0.0f, 1.0f);

        auto buildTileVisual = [&](int i, bool isDragged, bool isSettling) -> DrawerTileVisual {
            RectF rc{};
            if (isDragged) {
                rc = computeDraggedTileRectLocal();
            } else if (useAnimatedPos && i < static_cast<int>(tilePosX_.size()) && i < static_cast<int>(tilePosY_.size())) {
                const float left = gridViewportLocal_.left + tilePosX_[static_cast<size_t>(i)].value();
                const float top = gridViewportLocal_.top + tilePosY_[static_cast<size_t>(i)].value() - snap.scrollOffsetPx;
                rc = RectF{ left, top, left + tileW, top + tileH };
            } else {
                const int row = i / columns_;
                const int col = i % columns_;
                const float left = gridViewportLocal_.left + static_cast<float>(col) * (tileW + gapX);
                const float top = gridViewportLocal_.top + static_cast<float>(row) * pitchY - snap.scrollOffsetPx;
                rc = RectF{ left, top, left + tileW, top + tileH };
            }
            const float hVal = (!dragActive_ && i < static_cast<int>(hoverAnims_.size()))
                ? std::clamp(hoverAnims_[static_cast<size_t>(i)].value(), 0.0f, 1.0f)
                : 0.0f;
            const float lift = (isDragged || isSettling) ? snap.dragLiftProgress : 0.0f;
            const float pVal = (!dragActive_ && i == pressedTileIndex_) ? pressVal : 0.0f;
            float scale = 1.0f;
            if (!cfg_.reducedMotion) {
                scale = (1.0f + 0.08f * hVal + 0.12f * lift) * (1.0f - 0.05f * pVal);
            }
            DrawerTileVisual tv{};
            tv.itemIndex = i;
            tv.tileRectLocal = rc;
            tv.hoverAlpha = isDragged ? 0.0f : hVal;
            tv.hoverScale = scale;
            tv.liftProgress = lift;
            tv.pressProgress = pVal;
            tv.hovered = (!dragActive_ && i == hoveredTileIndex_);
            tv.isDragged = isDragged;
            tv.isSettling = isSettling;
            return tv;
        };

        if (!useAnimatedPos) {
            const int firstRow = std::max(0, static_cast<int>(std::floor((snap.scrollOffsetPx - padVis - tileH) / pitchY)));
            const int lastRow = std::min(totalRows_ - 1,
                static_cast<int>(std::floor((snap.scrollOffsetPx + gridViewportLocal_.height() + padVis) / pitchY)));
            const int firstIdx = std::max(0, firstRow * columns_);
            const int lastIdx = std::min(nItems - 1, (lastRow + 1) * columns_ - 1);
            if (lastIdx >= firstIdx) {
                snap.tiles.reserve(static_cast<size_t>(lastIdx - firstIdx + 1));
                for (int i = firstIdx; i <= lastIdx; ++i) {
                    const DrawerTileVisual tv = buildTileVisual(i, false, false);
                    if (tv.tileRectLocal.bottom < gridViewportLocal_.top - padVis ||
                        tv.tileRectLocal.top > gridViewportLocal_.bottom + padVis) {
                        continue;
                    }
                    snap.tiles.push_back(tv);
                }
            }
        } else {
            const int topIndex = dragActive_ ? dragFromIndex_ : settlingTileIndex_;
            snap.tiles.reserve(static_cast<size_t>(nItems));
            for (int i = 0; i < nItems; ++i) {
                if (i == topIndex) continue;
                const DrawerTileVisual tv = buildTileVisual(i, false, false);
                if (tv.tileRectLocal.bottom < gridViewportLocal_.top - padVis ||
                    tv.tileRectLocal.top > gridViewportLocal_.bottom + padVis) {
                    continue;
                }
                snap.tiles.push_back(tv);
            }
            if (topIndex >= 0 && topIndex < nItems) {
                snap.tiles.push_back(buildTileVisual(topIndex, dragActive_, !dragActive_ && topIndex == settlingTileIndex_));
            }
        }
    }
    return snap;
}

} // namespace stagedeck::core
