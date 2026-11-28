#include "core/RightDockController.h"

#include <algorithm>
#include <cmath>

namespace stagedeck::core {
namespace {

bool ptInRectF(const RectF& r, float x, float y) noexcept {
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

float lerpF(float a, float b, float t) noexcept {
    return a + (b - a) * t;
}

} // namespace

void RightDockController::setConfig(
    const RightDockConfig& cfg,
    const RectF& monitorRectPx,
    const RectF& workAreaPx,
    float dpiScale) {
    const bool reducedChanged = (cfg.reducedMotion != cfg_.reducedMotion);
    cfg_ = cfg;
    monitorRect_ = monitorRectPx;
    workArea_ = workAreaPx;
    dpiScale_ = std::clamp(dpiScale, 0.75f, 4.0f);
    if (!cfg_.enabled) {
        folderState_ = RightFolderAnimState::Hidden;
        folderSpring_.snap(0.0f);
        folderMeniscus_.snap(0.0f);
        folderReducedFade_.snap(0.0f);
        wechatState_ = RightWeChatAnimState::Collapsed;
        wechatWasExpandedBeforeFullscreen_ = false;
        wechatZoomSpring_.snap(0.0f);
        wechatReducedFade_.snap(0.0f);
    } else if (reducedChanged) {
        const bool fShown = (folderState_ == RightFolderAnimState::Open || folderState_ == RightFolderAnimState::Opening);
        const bool wShown = (wechatState_ == RightWeChatAnimState::Expanded || wechatState_ == RightWeChatAnimState::Expanding);
        folderReducedFade_.snap(fShown ? 1.0f : 0.0f);
        folderSpring_.snap(fShown ? 1.0f : 0.0f);
        folderMeniscus_.snap(fShown ? 1.0f : 0.0f);
        wechatReducedFade_.snap(wShown ? 1.0f : 0.0f);
        wechatZoomSpring_.snap(wShown ? 1.0f : 0.0f);
    }
    rebuildGeometry();
}

void RightDockController::setFolderItems(std::vector<DesktopDrawerItem> items) {
    std::wstring prevHoveredId;
    float prevHoverVal = 0.0f;
    if (hoveredTileIndex_ >= 0 && hoveredTileIndex_ < static_cast<int>(items_.size())) {
        prevHoveredId = items_[static_cast<size_t>(hoveredTileIndex_)].id;
        if (hoveredTileIndex_ < static_cast<int>(tileHoverAnims_.size())) {
            prevHoverVal = tileHoverAnims_[static_cast<size_t>(hoveredTileIndex_)].value();
        }
    }
    items_ = std::move(items);
    hoveredTileIndex_ = -1;
    tileHoverAnims_.assign(items_.size(), AnimatedScalar{ 0.0f });
    if (!prevHoveredId.empty()) {
        for (size_t i = 0; i < items_.size(); ++i) {
            if (items_[i].id == prevHoveredId) {
                hoveredTileIndex_ = static_cast<int>(i);
                tileHoverAnims_[i].snap(prevHoverVal);
                break;
            }
        }
    }
    rebuildGeometry();
}

void RightDockController::setPinnedShortcuts(std::vector<RightPinnedShortcut> shortcuts) {
    shortcuts_.clear();
    for (auto& sc : shortcuts) {
        if (sc.exePath.empty()) continue;
        if (sc.id.empty()) {
            sc.id = sc.exePath;
            for (wchar_t& ch : sc.id) {
                if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch + 32);
            }
        }
        bool dup = false;
        for (const auto& existing : shortcuts_) {
            if (existing.id == sc.id) { dup = true; break; }
        }
        if (!dup && shortcuts_.size() < 8) {
            shortcuts_.push_back(std::move(sc));
        }
    }
    hoveredShortcutIndex_ = -1;
    shortcutHoverAnims_.assign(shortcuts_.size(), AnimatedScalar{ 0.0f });
    rebuildGeometry();
}

bool RightDockController::addOrPromoteShortcut(RightPinnedShortcut shortcut) {
    if (shortcut.exePath.empty()) return false;
    if (shortcut.id.empty()) {
        shortcut.id = shortcut.exePath;
        for (wchar_t& ch : shortcut.id) {
            if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch + 32);
        }
    }
    for (size_t i = 0; i < shortcuts_.size(); ++i) {
        if (shortcuts_[i].id == shortcut.id) {
            if (!shortcut.displayName.empty()) shortcuts_[i].displayName = shortcut.displayName;
            shortcuts_[i].exePath = shortcut.exePath;
            rebuildGeometry();
            return true;
        }
    }
    if (shortcuts_.size() >= 8) {
        shortcuts_.erase(shortcuts_.begin());
    }
    shortcuts_.push_back(std::move(shortcut));
    hoveredShortcutIndex_ = -1;
    shortcutHoverAnims_.assign(shortcuts_.size(), AnimatedScalar{ 0.0f });
    rebuildGeometry();
    return true;
}

bool RightDockController::removeShortcutAt(size_t index) {
    if (index >= shortcuts_.size()) return false;
    shortcuts_.erase(shortcuts_.begin() + static_cast<ptrdiff_t>(index));
    hoveredShortcutIndex_ = -1;
    if (hoveredPill_ == RightPillHit::Shortcut) hoveredPill_ = RightPillHit::None;
    shortcutHoverAnims_.assign(shortcuts_.size(), AnimatedScalar{ 0.0f });
    rebuildGeometry();
    return true;
}

void RightDockController::setDragDropHover(bool hovering, double nowMs) {
    if (dragDropHovered_ == hovering) return;
    dragDropHovered_ = hovering;
    dragDropHighlightAnim_.animateTo(
        hovering ? 1.0f : 0.0f, nowMs,
        motion::MotionSpec{ 160.0f, { 0.22f, 1.0f, 0.36f, 1.0f }, false, 1.0f });
    rebuildGeometry();
}

void RightDockController::setFullscreenHidden(bool hidden, double nowMs) {
    (void)nowMs;
    if (fullscreenHidden_ == hidden) return;
    fullscreenHidden_ = hidden;
    if (hidden) {
        wechatWasExpandedBeforeFullscreen_ =
            (wechatState_ == RightWeChatAnimState::Expanded || wechatState_ == RightWeChatAnimState::Expanding);
        hoveredPill_ = RightPillHit::None;
        hoveredShortcutIndex_ = -1;
        hoveredFolderBtn_ = DrawerButtonHit::None;
        hoveredTileIndex_ = -1;
        cursorInsideFolder_ = false;
        dragDropHovered_ = false;
        dragDropHighlightAnim_.snap(0.0f);
        wechatPillHoverAnim_.snap(0.0f);
        folderPillHoverAnim_.snap(0.0f);
        cursorGlintAnim_.snap(0.0f);
        toastAnim_.snap(0.0f);
        toastHideAtMs_ = -1.0;
        for (auto& ha : shortcutHoverAnims_) ha.snap(0.0f);
        for (auto& ha : tileHoverAnims_) ha.snap(0.0f);
        folderState_ = RightFolderAnimState::Hidden;
        folderSpring_.snap(0.0f);
        folderMeniscus_.snap(0.0f);
        folderReducedFade_.snap(0.0f);
        wechatState_ = RightWeChatAnimState::Collapsed;
        wechatZoomSpring_.snap(0.0f);
        wechatReducedFade_.snap(0.0f);
    } else if (wechatWasExpandedBeforeFullscreen_) {
        wechatWasExpandedBeforeFullscreen_ = false;
        if (cfg_.enabled) {
            wechatState_ = RightWeChatAnimState::Expanded;
            wechatZoomSpring_.snap(1.0f);
            wechatReducedFade_.snap(1.0f);
        }
    }
}

bool RightDockController::isScreenPointInDropZone(float screenX, float screenY) const noexcept {
    if (!cfg_.enabled || fullscreenHidden_) return false;
    const float d = dpiScale_;
    const float waRight = std::max(workArea_.left + 480.0f, workArea_.right);
    const float leftBound = std::min(pillBarRectScreen_.left - 34.0f * d, waRight - 96.0f * d);
    const float rightBound = std::max(monitorRect_.right, waRight) + 8.0f;
    const float topBound = std::max(workArea_.top + 52.0f * d, pillBarRectScreen_.top - 110.0f * d);
    const float botBound = std::min(workArea_.bottom - 16.0f * d, pillBarRectScreen_.bottom + 150.0f * d);
    return screenX >= leftBound && screenX <= rightBound && screenY >= topBound && screenY <= botBound;
}

void RightDockController::toggleFolder(double nowMs) {
    const bool wantOpen = (folderState_ == RightFolderAnimState::Hidden || folderState_ == RightFolderAnimState::Closing);
    setFolderOpen(wantOpen, nowMs);
}

void RightDockController::setFolderOpen(bool open, double nowMs) {
    if (!cfg_.enabled || fullscreenHidden_) open = false;
    if (open) {
        // Keep the expanded folder and zoomed WeChat mutually clean inside the right dock column
        if (isWeChatExpandedOrAnimating()) {
            startWeChatCollapse(nowMs);
        }
        startFolderOpen(nowMs);
    } else {
        hoveredTileIndex_ = -1;
        hoveredFolderBtn_ = DrawerButtonHit::None;
        cursorInsideFolder_ = false;
        cursorGlintAnim_.animateTo(0.0f, nowMs, motion::MotionSpec{ 130.0f, { 0.40f, 0.0f, 0.20f, 1.0f }, false, 1.0f }, cfg_.speedMultiplier);
        startFolderClose(nowMs);
    }
}

void RightDockController::toggleWeChat(double nowMs) {
    const bool wantOpen = (wechatState_ == RightWeChatAnimState::Collapsed || wechatState_ == RightWeChatAnimState::Collapsing);
    setWeChatOpen(wantOpen, nowMs);
}

void RightDockController::setWeChatOpen(bool open, double nowMs) {
    if (!cfg_.enabled || fullscreenHidden_) open = false;
    if (open) {
        if (isFolderVisibleOrAnimating()) {
            startFolderClose(nowMs);
        }
        startWeChatExpand(nowMs);
    } else {
        startWeChatCollapse(nowMs);
    }
}

void RightDockController::markWeChatLiveWindowReady(bool ready) noexcept {
    wechatLiveReady_ = ready;
}

void RightDockController::syncSpringClock(double nowMs) noexcept {
    if (lastTickMs_ >= 0.0 && nowMs > lastTickMs_) {
        const double dtSec = (nowMs - lastTickMs_) * 0.001;
        if (folderSpring_.active || folderMeniscus_.active || wechatZoomSpring_.active) {
            folderSpring_.advance(dtSec);
            folderMeniscus_.advance(dtSec);
            wechatZoomSpring_.advance(dtSec);
        }
    }
    lastTickMs_ = nowMs;
}

void RightDockController::startFolderOpen(double nowMs) {
    if (folderState_ == RightFolderAnimState::Open || folderState_ == RightFolderAnimState::Opening) return;
    syncSpringClock(nowMs);
    folderState_ = RightFolderAnimState::Opening;
    if (cfg_.reducedMotion) {
        const motion::MotionSpec spec = motion::MotionSpec::reducedMotionFade(120.0f);
        folderReducedFade_.animateTo(1.0f, nowMs, spec, cfg_.speedMultiplier);
        folderSpring_.snap(1.0f);
        folderMeniscus_.snap(1.0f);
    } else {
        const float spd = std::clamp(cfg_.speedMultiplier, 0.25f, 3.0f);
        folderSpring_.animateTo(1.0f, 15.8f * spd, 0.65f);
        folderMeniscus_.animateTo(1.0f, 12.2f * spd, 0.60f);
    }
}

void RightDockController::startFolderClose(double nowMs) {
    if (folderState_ == RightFolderAnimState::Hidden || folderState_ == RightFolderAnimState::Closing) return;
    syncSpringClock(nowMs);
    folderState_ = RightFolderAnimState::Closing;
    if (cfg_.reducedMotion) {
        const motion::MotionSpec spec = motion::MotionSpec::reducedMotionFade(120.0f);
        folderReducedFade_.animateTo(0.0f, nowMs, spec, cfg_.speedMultiplier);
        folderSpring_.snap(0.0f);
        folderMeniscus_.snap(0.0f);
    } else {
        const float spd = std::clamp(cfg_.speedMultiplier, 0.25f, 3.0f);
        folderSpring_.animateTo(0.0f, 18.8f * spd, 0.88f);
        folderMeniscus_.animateTo(0.0f, 14.2f * spd, 0.80f);
    }
}

void RightDockController::startWeChatExpand(double nowMs) {
    if (wechatState_ == RightWeChatAnimState::Expanded || wechatState_ == RightWeChatAnimState::Expanding) return;
    syncSpringClock(nowMs);
    wechatState_ = RightWeChatAnimState::Expanding;
    if (cfg_.reducedMotion) {
        const motion::MotionSpec spec = motion::MotionSpec::reducedMotionFade(120.0f);
        wechatReducedFade_.animateTo(1.0f, nowMs, spec, cfg_.speedMultiplier);
        wechatZoomSpring_.snap(1.0f);
    } else {
        const float spd = std::clamp(cfg_.speedMultiplier, 0.25f, 3.0f);
        wechatZoomSpring_.animateTo(1.0f, 16.5f * spd, 0.72f);
    }
}

void RightDockController::startWeChatCollapse(double nowMs) {
    if (wechatState_ == RightWeChatAnimState::Collapsed || wechatState_ == RightWeChatAnimState::Collapsing) return;
    syncSpringClock(nowMs);
    wechatState_ = RightWeChatAnimState::Collapsing;
    if (cfg_.reducedMotion) {
        const motion::MotionSpec spec = motion::MotionSpec::reducedMotionFade(120.0f);
        wechatReducedFade_.animateTo(0.0f, nowMs, spec, cfg_.speedMultiplier);
        wechatZoomSpring_.snap(0.0f);
    } else {
        const float spd = std::clamp(cfg_.speedMultiplier, 0.25f, 3.0f);
        wechatZoomSpring_.animateTo(0.0f, 19.0f * spd, 0.86f);
    }
}

bool RightDockController::tick(double nowMs) {
    if (lastTickMs_ < 0.0) lastTickMs_ = nowMs;
    const double dtSec = std::max(0.0, (nowMs - lastTickMs_) * 0.001);
    lastTickMs_ = nowMs;
    elapsedSec_ += std::min(dtSec, 0.1);

    bool changed = false;
    if (cfg_.reducedMotion) {
        changed = folderReducedFade_.advance(nowMs) || changed;
        changed = wechatReducedFade_.advance(nowMs) || changed;
    } else {
        changed = folderSpring_.advance(dtSec) || changed;
        changed = folderMeniscus_.advance(dtSec) || changed;
        changed = wechatZoomSpring_.advance(dtSec) || changed;
    }

    changed = wechatPillHoverAnim_.advance(nowMs) || changed;
    changed = folderPillHoverAnim_.advance(nowMs) || changed;
    const bool dropWasVisible = dragDropHighlightAnim_.value() > 1e-3f;
    changed = dragDropHighlightAnim_.advance(nowMs) || changed;
    if (!dragDropHovered_ && dropWasVisible && dragDropHighlightAnim_.value() <= 1e-3f) {
        rebuildGeometry();
        changed = true;
    }
    for (auto& ha : shortcutHoverAnims_) {
        changed = ha.advance(nowMs) || changed;
    }
    changed = scrollAnim_.advance(nowMs) || changed;
    changed = cursorGlintAnim_.advance(nowMs) || changed;
    changed = toastAnim_.advance(nowMs) || changed;
    if (toastHideAtMs_ > 0.0 && nowMs >= toastHideAtMs_) {
        toastHideAtMs_ = -1.0;
        toastAnim_.animateTo(0.0f, nowMs, motion::MotionSpec{ 240.0f, { 0.40f, 0.0f, 0.20f, 1.0f }, false, 1.0f });
        changed = true;
    }
    for (auto& ha : tileHoverAnims_) {
        changed = ha.advance(nowMs) || changed;
    }

    const bool folderActive = cfg_.reducedMotion
        ? folderReducedFade_.isActive()
        : (folderSpring_.active || folderMeniscus_.active);
    if (folderState_ == RightFolderAnimState::Opening && !folderActive) {
        folderState_ = RightFolderAnimState::Open;
        changed = true;
    } else if (folderState_ == RightFolderAnimState::Closing && !folderActive) {
        folderState_ = RightFolderAnimState::Hidden;
        changed = true;
    }

    const bool wechatActive = cfg_.reducedMotion
        ? wechatReducedFade_.isActive()
        : wechatZoomSpring_.active;
    if (wechatState_ == RightWeChatAnimState::Expanding && !wechatActive) {
        wechatState_ = RightWeChatAnimState::Expanded;
        changed = true;
    } else if (wechatState_ == RightWeChatAnimState::Collapsing && !wechatActive) {
        wechatState_ = RightWeChatAnimState::Collapsed;
        changed = true;
    }

    return changed;
}

bool RightDockController::isPillAnimating() const noexcept {
    if (wechatPillHoverAnim_.isActive() || folderPillHoverAnim_.isActive() || dragDropHighlightAnim_.isActive()) {
        return true;
    }
    for (const auto& ha : shortcutHoverAnims_) {
        if (ha.isActive()) return true;
    }
    return false;
}

bool RightDockController::isAnimating() const noexcept {
    const bool folderBody = cfg_.reducedMotion
        ? folderReducedFade_.isActive()
        : (folderSpring_.active || folderMeniscus_.active);
    const bool wechatBody = cfg_.reducedMotion
        ? wechatReducedFade_.isActive()
        : wechatZoomSpring_.active;
    if (folderBody || wechatBody || isPillAnimating() ||
        scrollAnim_.isActive() || cursorGlintAnim_.isActive() || toastAnim_.isActive()) {
        return true;
    }
    for (const auto& ha : tileHoverAnims_) {
        if (ha.isActive()) return true;
    }
    return false;
}

double RightDockController::nextTimerDelayMs(double nowMs) const noexcept {
    if (toastHideAtMs_ > 0.0) {
        return std::max(0.0, toastHideAtMs_ - nowMs);
    }
    return -1.0;
}

bool RightDockController::isFolderVisibleOrAnimating() const noexcept {
    if (folderState_ != RightFolderAnimState::Hidden) return true;
    return cfg_.reducedMotion ? (folderReducedFade_.value() > 1e-3f) : (folderSpring_.value > 1e-3f);
}

bool RightDockController::isWeChatExpandedOrAnimating() const noexcept {
    if (wechatState_ != RightWeChatAnimState::Collapsed) return true;
    return cfg_.reducedMotion ? (wechatReducedFade_.value() > 1e-3f) : (wechatZoomSpring_.value > 1e-3f);
}

bool RightDockController::isAnyExpandedOrAnimating() const noexcept {
    return isFolderVisibleOrAnimating() || isWeChatExpandedOrAnimating();
}

void RightDockController::rebuildGeometry() {
    const float d = dpiScale_;
    const float waLeft = workArea_.left;
    const float waTop = workArea_.top;
    const float waRight = std::max(waLeft + 480.0f, workArea_.right);
    const float waBottom = std::max(waTop + 320.0f, workArea_.bottom);
    const float waW = waRight - waLeft;
    const float waH = waBottom - waTop;

    // 1. Always-on Floating Right Dock column holding WeChat + AirDrop Folder + Pinned Shortcuts
    const float pillW = std::round(cfg_.pillWidthDip * d);
    const float btnPadX = 8.0f * d;
    const float btnSz = pillW - 2.0f * btnPadX; // ~46 DIP square Squircle tile
    const float btnGap = 12.0f * d;
    const float sectionGap = 18.0f * d;
    const float vPad = 14.0f * d;
    const bool showDropSlot = dragDropHovered_ || (dragDropHighlightAnim_.value() > 0.02f);

    const float topSafeMargin = std::round(38.0f * d);
    const float marginV = std::round(18.0f * d);
    const float maxDockH = std::max(180.0f * d, waH - topSafeMargin - marginV);
    const float baseH = 2.0f * btnSz + btnGap + 2.0f * vPad;
    const size_t maxFitShortcuts = static_cast<size_t>(std::max(0,
        static_cast<int>(std::floor((maxDockH - baseH - sectionGap - (showDropSlot ? (btnSz + btnGap) : 0.0f)) / (btnSz + btnGap)))));
    const size_t nShortcuts = std::min(shortcuts_.size(), maxFitShortcuts);

    float groupH = 2.0f * btnSz + btnGap;
    if (nShortcuts > 0 || showDropSlot) {
        groupH += sectionGap;
        if (nShortcuts > 0) {
            groupH += static_cast<float>(nShortcuts) * btnSz + static_cast<float>(nShortcuts - 1) * btnGap;
        }
        if (showDropSlot) {
            if (nShortcuts > 0) groupH += btnGap;
            groupH += btnSz;
        }
    }
    const float pillH = std::max(std::round(cfg_.pillHeightDip * d), std::round(groupH + 2.0f * vPad));
    const float pillR = std::round(waRight - cfg_.rightEdgeMarginDip * d);
    const float pillL = pillR - pillW;
    const float pillT = std::clamp(std::round(waTop + (waH - pillH) * 0.50f),
        waTop + topSafeMargin, std::max(waTop + topSafeMargin, waBottom - pillH - marginV));
    pillBarRectScreen_ = RectF{ pillL, pillT, pillR, pillT + pillH };

    const float topBtnY = std::round((pillH - groupH) * 0.5f);
    wechatBtnLocal_ = RectF{ btnPadX, topBtnY, btnPadX + btnSz, topBtnY + btnSz };
    folderBtnLocal_ = RectF{ btnPadX, topBtnY + btnSz + btnGap, btnPadX + btnSz, topBtnY + 2.0f * btnSz + btnGap };

    shortcutBtnsLocal_.clear();
    dropSlotRectLocal_ = RectF{};
    float curY = folderBtnLocal_.bottom + sectionGap;
    for (size_t i = 0; i < nShortcuts; ++i) {
        shortcutBtnsLocal_.push_back(RectF{ btnPadX, curY, btnPadX + btnSz, curY + btnSz });
        curY += btnSz + btnGap;
    }
    if (showDropSlot) {
        dropSlotRectLocal_ = RectF{ btnPadX, curY, btnPadX + btnSz, curY + btnSz };
    }

    // 2. Expanded Right-Edge AirDrop Folder Liquid Glass Sheet (compact right column, clears center Agent & TopBar)
    const float panelRight = pillL - std::round(cfg_.panelGapDip * d);
    const float sheetW = std::clamp(std::round(cfg_.folderWidthDip * d), 240.0f * d, std::max(260.0f * d, waW * 0.34f));
    const float maxPanelH = std::max(260.0f * d, waH - topSafeMargin - marginV);
    const float sheetH = std::clamp(std::round(std::min(560.0f * d, maxPanelH)), 260.0f * d, maxPanelH);
    const float sheetT = std::clamp(std::round(waTop + (waH - sheetH) * 0.52f),
        waTop + topSafeMargin, std::max(waTop + topSafeMargin, waBottom - sheetH - marginV));
    const float sheetL = panelRight - sheetW;
    folderRectScreen_ = RectF{ sheetL, sheetT, panelRight, sheetT + sheetH };

    const float pad = cfg_.folderPadDip * d;
    const float hdrH = cfg_.folderHeaderDip * d;
    const float botPad = 16.0f * d;
    folderViewportLocal_ = RectF{ pad, hdrH, sheetW - pad, sheetH - botPad };

    const float innerW = std::max(60.0f * d, folderViewportLocal_.width());
    const float tileW = cfg_.tileWidthDip * d;
    const float tileH = cfg_.tileHeightDip * d;
    const float gapX = cfg_.tileGapX * d;
    const float gapY = cfg_.tileGapY * d;
    columns_ = std::clamp(static_cast<int>(std::floor((innerW + gapX) / (tileW + gapX))), 2, 4);
    const int nItems = static_cast<int>(items_.size());
    totalRows_ = (nItems > 0) ? ((nItems + columns_ - 1) / columns_) : 1;

    const float contentH = static_cast<float>(totalRows_) * tileH +
        static_cast<float>(std::max(0, totalRows_ - 1)) * gapY;
    maxScrollPx_ = std::max(0.0f, contentH - folderViewportLocal_.height());
    scrollTargetPx_ = std::clamp(scrollTargetPx_, 0.0f, maxScrollPx_);
    if (!scrollAnim_.isActive()) {
        scrollAnim_.snap(std::clamp(scrollAnim_.value(), 0.0f, maxScrollPx_));
    }

    // Symmetrical Sheet Header aligned on rowCenterY = 29.0 DIP, inset clear of 34 DIP continuous corners
    const float rowCenterY = std::round(29.0f * d);
    const float leftInset = pad + 4.0f * d;
    folderButtons_.grabberPill = RectF{ (sheetW - 36.0f * d) * 0.5f, 4.0f * d, (sheetW + 36.0f * d) * 0.5f, 12.0f * d };
    folderButtons_.titleRect = RectF{ leftInset, rowCenterY - 12.5f * d, leftInset + 72.0f * d, rowCenterY + 12.5f * d };
    folderButtons_.badgeRect = RectF{ folderButtons_.titleRect.right + 6.0f * d, rowCenterY - 10.5f * d,
        folderButtons_.titleRect.right + 52.0f * d, rowCenterY + 10.5f * d };

    const float bSz = 26.0f * d;
    const float bGap = 8.0f * d;
    const float bTop = std::round(rowCenterY - bSz * 0.5f);
    float rx = sheetW - pad - 4.0f * d;
    folderButtons_.collapseBtn = RectF{ rx - bSz, bTop, rx, bTop + bSz };
    rx -= (bSz + bGap);
    folderButtons_.refreshBtn = RectF{ rx - bSz, bTop, rx, bTop + bSz };
    rx -= (bSz + bGap);
    folderButtons_.openFolderBtn = RectF{ rx - bSz, bTop, rx, bTop + bSz };

    // 3. WeChat Right-Edge Dock Column + Zoom Origin Rect
    const float wcCx = pillL + 0.5f * (wechatBtnLocal_.left + wechatBtnLocal_.right);
    const float wcCy = pillT + 0.5f * (wechatBtnLocal_.top + wechatBtnLocal_.bottom);
    const float wcStartW = 54.0f * d;
    const float wcStartH = 54.0f * d;
    wechatStartRectScreen_ = RectF{
        wcCx - wcStartW * 0.5f, wcCy - wcStartH * 0.5f,
        wcCx + wcStartW * 0.5f, wcCy + wcStartH * 0.5f,
    };

    const float wcW = std::clamp(std::round(waW * cfg_.wechatWidthFraction),
        cfg_.wechatMinWidthDip * d,
        std::min(cfg_.wechatMaxWidthDip * d, std::max(cfg_.wechatMinWidthDip * d, panelRight - waLeft - 240.0f * d)));
    const float wcMaxH = std::max(380.0f * d, waH - topSafeMargin - marginV);
    const float wcH = std::clamp(std::round(std::min(680.0f * d, wcMaxH)), 320.0f * d, wcMaxH);
    const float wcT = std::clamp(std::round(waTop + (waH - wcH) * 0.52f),
        waTop + topSafeMargin, std::max(waTop + topSafeMargin, waBottom - wcH - marginV));
    wechatDockRectScreen_ = RectF{ panelRight - wcW, wcT, panelRight, wcT + wcH };
}

RightPillClickResult RightDockController::hitTestPillLocal(float lx, float ly) const noexcept {
    if (ptInRectF(wechatBtnLocal_, lx, ly)) return { RightPillHit::WeChat, -1 };
    if (ptInRectF(folderBtnLocal_, lx, ly)) return { RightPillHit::Folder, -1 };
    for (size_t i = 0; i < shortcutBtnsLocal_.size(); ++i) {
        if (ptInRectF(shortcutBtnsLocal_[i], lx, ly)) {
            return { RightPillHit::Shortcut, static_cast<int>(i) };
        }
    }
    return { RightPillHit::None, -1 };
}

DrawerButtonHit RightDockController::hitTestFolderButtonLocal(float lx, float ly) const noexcept {
    if (ptInRectF(folderButtons_.collapseBtn, lx, ly)) return DrawerButtonHit::Collapse;
    if (ptInRectF(folderButtons_.refreshBtn, lx, ly)) return DrawerButtonHit::Refresh;
    if (ptInRectF(folderButtons_.openFolderBtn, lx, ly)) return DrawerButtonHit::OpenFolder;
    return DrawerButtonHit::None;
}

float RightDockController::folderGridStartX() const noexcept {
    const float d = dpiScale_;
    const float tileW = cfg_.tileWidthDip * d;
    const float gapX = cfg_.tileGapX * d;
    const float gridW = static_cast<float>(columns_) * tileW +
        static_cast<float>(std::max(0, columns_ - 1)) * gapX;
    return folderViewportLocal_.left + std::max(0.0f, (folderViewportLocal_.width() - gridW) * 0.5f);
}

int RightDockController::hitTestFolderTileLocal(float lx, float ly) const noexcept {
    if (!ptInRectF(folderViewportLocal_, lx, ly) || items_.empty()) return -1;
    const float d = dpiScale_;
    const float tileW = cfg_.tileWidthDip * d;
    const float tileH = cfg_.tileHeightDip * d;
    const float gapX = cfg_.tileGapX * d;
    const float gapY = cfg_.tileGapY * d;
    const float pitchX = tileW + gapX;
    const float pitchY = tileH + gapY;
    if (pitchX <= 0.5f || pitchY <= 0.5f) return -1;

    const float gx = lx - folderGridStartX();
    const float gy = (ly - folderViewportLocal_.top) + scrollAnim_.value();
    if (gx < 0.0f || gy < 0.0f) return -1;

    const int col = static_cast<int>(std::floor(gx / pitchX));
    const int row = static_cast<int>(std::floor(gy / pitchY));
    if (col < 0 || col >= columns_ || row < 0 || row >= totalRows_) return -1;

    const float cellX = gx - static_cast<float>(col) * pitchX;
    const float cellY = gy - static_cast<float>(row) * pitchY;
    if (cellX > tileW || cellY > tileH) return -1;

    const int idx = row * columns_ + col;
    return (idx >= 0 && idx < static_cast<int>(items_.size())) ? idx : -1;
}

void RightDockController::onPillHoverLocal(float lx, float ly, double nowMs) {
    const RightPillClickResult next = hitTestPillLocal(lx, ly);
    if (next.hit == hoveredPill_ && next.shortcutIndex == hoveredShortcutIndex_) return;
    hoveredPill_ = next.hit;
    hoveredShortcutIndex_ = next.shortcutIndex;
    const motion::MotionSpec hoverSpec{ 180.0f, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f };
    wechatPillHoverAnim_.animateTo(next.hit == RightPillHit::WeChat ? 1.0f : 0.0f, nowMs, hoverSpec);
    folderPillHoverAnim_.animateTo(next.hit == RightPillHit::Folder ? 1.0f : 0.0f, nowMs, hoverSpec);
    for (size_t i = 0; i < shortcutHoverAnims_.size(); ++i) {
        const float tgt = (next.hit == RightPillHit::Shortcut && next.shortcutIndex == static_cast<int>(i)) ? 1.0f : 0.0f;
        shortcutHoverAnims_[i].animateTo(tgt, nowMs, hoverSpec);
    }
}

void RightDockController::clearPillHover(double nowMs) {
    if (hoveredPill_ == RightPillHit::None && hoveredShortcutIndex_ < 0) return;
    hoveredPill_ = RightPillHit::None;
    hoveredShortcutIndex_ = -1;
    const motion::MotionSpec hoverSpec{ 180.0f, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f };
    wechatPillHoverAnim_.animateTo(0.0f, nowMs, hoverSpec);
    folderPillHoverAnim_.animateTo(0.0f, nowMs, hoverSpec);
    for (auto& ha : shortcutHoverAnims_) ha.animateTo(0.0f, nowMs, hoverSpec);
}

RightPillHit RightDockController::onPillClickLocal(float lx, float ly, double nowMs) {
    return onPillClickDetailLocal(lx, ly, nowMs).hit;
}

RightPillClickResult RightDockController::onPillClickDetailLocal(float lx, float ly, double nowMs) {
    const RightPillClickResult res = hitTestPillLocal(lx, ly);
    if (res.hit == RightPillHit::WeChat) {
        toggleWeChat(nowMs);
    } else if (res.hit == RightPillHit::Folder) {
        toggleFolder(nowMs);
    }
    return res;
}

void RightDockController::onFolderHoverLocal(float lx, float ly, double nowMs) {
    cursorLocalX_ = lx;
    cursorLocalY_ = ly;
    if (!cursorInsideFolder_) {
        cursorInsideFolder_ = true;
        cursorGlintAnim_.animateTo(1.0f, nowMs, motion::MotionSpec{ 160.0f, { 0.25f, 0.8f, 0.4f, 1.0f }, false, 1.0f });
    }
    hoveredFolderBtn_ = hitTestFolderButtonLocal(lx, ly);
    const int nextTile = (hoveredFolderBtn_ == DrawerButtonHit::None) ? hitTestFolderTileLocal(lx, ly) : -1;
    if (nextTile != hoveredTileIndex_) {
        const motion::MotionSpec hSpec{ 180.0f, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f };
        if (hoveredTileIndex_ >= 0 && hoveredTileIndex_ < static_cast<int>(tileHoverAnims_.size())) {
            tileHoverAnims_[static_cast<size_t>(hoveredTileIndex_)].animateTo(0.0f, nowMs, hSpec);
        }
        hoveredTileIndex_ = nextTile;
        if (hoveredTileIndex_ >= 0 && hoveredTileIndex_ < static_cast<int>(tileHoverAnims_.size())) {
            tileHoverAnims_[static_cast<size_t>(hoveredTileIndex_)].animateTo(1.0f, nowMs, hSpec);
        }
    }
}

void RightDockController::clearFolderHover(double nowMs) {
    cursorInsideFolder_ = false;
    cursorGlintAnim_.animateTo(0.0f, nowMs, motion::MotionSpec{ 180.0f, { 0.40f, 0.0f, 0.20f, 1.0f }, false, 1.0f });
    hoveredFolderBtn_ = DrawerButtonHit::None;
    if (hoveredTileIndex_ >= 0 && hoveredTileIndex_ < static_cast<int>(tileHoverAnims_.size())) {
        const motion::MotionSpec hSpec{ 180.0f, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f };
        tileHoverAnims_[static_cast<size_t>(hoveredTileIndex_)].animateTo(0.0f, nowMs, hSpec);
    }
    hoveredTileIndex_ = -1;
}

RightFolderClickResult RightDockController::onFolderClickLocal(
    float lx, float ly, bool doubleClick, double nowMs) {
    RightFolderClickResult out{};
    const DrawerButtonHit btn = hitTestFolderButtonLocal(lx, ly);
    if (btn == DrawerButtonHit::Collapse) {
        setFolderOpen(false, nowMs);
        out.handled = true;
        out.action = RightFolderAction::Collapse;
        return out;
    }
    if (btn == DrawerButtonHit::Refresh) {
        out.handled = true;
        out.action = RightFolderAction::Refresh;
        return out;
    }
    if (btn == DrawerButtonHit::OpenFolder) {
        out.handled = true;
        out.action = RightFolderAction::OpenExplorer;
        return out;
    }
    const int idx = hitTestFolderTileLocal(lx, ly);
    if (idx >= 0) {
        out.handled = true;
        out.itemIndex = idx;
        out.action = doubleClick ? RightFolderAction::OpenItem : RightFolderAction::CopyItem;
        return out;
    }
    return out;
}

bool RightDockController::onFolderWheel(float deltaNotches, double nowMs) {
    if (maxScrollPx_ <= 0.5f || std::fabs(deltaNotches) < 1e-4f) return false;
    const float stepPx = (cfg_.tileHeightDip + cfg_.tileGapY) * dpiScale_ * 0.78f;
    const float nextTarget = std::clamp(scrollTargetPx_ - deltaNotches * stepPx, 0.0f, maxScrollPx_);
    if (std::fabs(nextTarget - scrollTargetPx_) < 0.25f) return false;
    scrollTargetPx_ = nextTarget;
    scrollAnim_.animateTo(scrollTargetPx_, nowMs,
        motion::MotionSpec{ 210.0f, { 0.22f, 1.0f, 0.36f, 1.0f }, false, 1.0f },
        cfg_.speedMultiplier, -1.0f, scrollAnim_.isActive());
    return true;
}

void RightDockController::triggerCopyToast(std::wstring text, double nowMs) {
    toastText_ = std::move(text);
    toastHideAtMs_ = nowMs + 1450.0;
    toastAnim_.animateTo(1.0f, nowMs, motion::MotionSpec{ 160.0f, { 0.22f, 1.0f, 0.36f, 1.0f }, false, 1.0f });
}

RightDockSnapshot RightDockController::buildSnapshot() const {
    RightDockSnapshot snap{};
    snap.pillBarRectScreen = pillBarRectScreen_;
    snap.wechatBtnLocal = wechatBtnLocal_;
    snap.folderBtnLocal = folderBtnLocal_;
    snap.shortcutBtnsLocal = shortcutBtnsLocal_;
    for (size_t i = 0; i < shortcutBtnsLocal_.size() && i < shortcuts_.size(); ++i) {
        snap.shortcuts.push_back(shortcuts_[i]);
        const float h = (i < shortcutHoverAnims_.size()) ? std::clamp(shortcutHoverAnims_[i].value(), 0.0f, 1.0f) : 0.0f;
        snap.shortcutBtnHovers.push_back(h);
    }
    snap.dropSlotRectLocal = dropSlotRectLocal_;
    snap.hoveredPill = hoveredPill_;
    snap.hoveredShortcutIndex = hoveredShortcutIndex_;
    snap.wechatBtnHover = std::clamp(wechatPillHoverAnim_.value(), 0.0f, 1.0f);
    snap.folderBtnHover = std::clamp(folderPillHoverAnim_.value(), 0.0f, 1.0f);
    snap.dragDropHovered = dragDropHovered_;
    snap.dragDropHighlightAlpha = std::clamp(dragDropHighlightAnim_.value(), 0.0f, 1.0f);
    snap.wechatRunning = wechatRunning_;
    snap.wechatHoveredPreview = (hoveredPill_ == RightPillHit::WeChat) &&
        (wechatState_ == RightWeChatAnimState::Collapsed);
    snap.fullscreenHidden = fullscreenHidden_;
    snap.phaseTimeSec = static_cast<float>(elapsedSec_);
    snap.dpiScale = dpiScale_;

    // Folder Liquid Glass state & lateral meniscus deformation
    snap.folderState = folderState_;
    snap.folderRectScreen = folderRectScreen_;
    snap.folderViewportLocal = folderViewportLocal_;
    snap.folderButtons = folderButtons_;
    snap.hoveredFolderBtn = hoveredFolderBtn_;
    snap.hoveredTileIndex = hoveredTileIndex_;
    snap.scrollOffsetPx = scrollAnim_.value();
    snap.maxScrollPx = maxScrollPx_;
    snap.columns = columns_;
    snap.totalRows = totalRows_;
    snap.folderCornerRadPx = cfg_.folderCornerRadiusDip * dpiScale_;
    snap.cursorLocalX = cursorLocalX_;
    snap.cursorLocalY = cursorLocalY_;
    snap.cursorGlintAlpha = std::clamp(cursorGlintAnim_.value(), 0.0f, 1.0f);
    snap.toastAlpha = std::clamp(toastAnim_.value(), 0.0f, 1.0f);
    snap.toastText = toastText_;

    if (cfg_.reducedMotion) {
        const float p = std::clamp(folderReducedFade_.value(), 0.0f, 1.0f);
        snap.folderProgress = p;
        snap.folderTranslateX = 0.0f;
        snap.folderScaleX = 1.0f;
        snap.folderScaleY = 1.0f;
        snap.folderArchPx = 0.0f;
        snap.folderFluidEnergy = 0.0f;
        snap.folderOpacity = p;
    } else {
        const float p = folderSpring_.value;
        const float pm = folderMeniscus_.value;
        const float lag = p - pm;
        const float travelPx = folderRectScreen_.width() + 42.0f * dpiScale_;
        snap.folderProgress = p;
        snap.folderTranslateX = (1.0f - p) * travelPx;
        // Volume-conserving horizontal stretch anchored at right edge + viscous leftward meniscus arch
        snap.folderScaleX = std::clamp(0.88f + 0.12f * p + lag * 0.22f, 0.84f, 1.09f);
        snap.folderScaleY = std::clamp(0.93f + 0.07f * p - lag * 0.10f, 0.88f, 1.05f);
        snap.folderArchPx = std::clamp(lag * 50.0f * dpiScale_, -16.0f * dpiScale_, 24.0f * dpiScale_);
        snap.folderFluidEnergy = std::clamp(
            std::fabs(folderSpring_.velocity) * 0.16f + std::fabs(lag) * 2.2f, 0.0f, 1.0f);
        snap.folderOpacity = std::clamp(p / 0.42f, 0.0f, 1.0f);
    }
    snap.folderVisible = !fullscreenHidden_ && ((folderState_ != RightFolderAnimState::Hidden) || (snap.folderOpacity > 1e-3f));

    const float d = dpiScale_;
    const float tileW = cfg_.tileWidthDip * d;
    const float tileH = cfg_.tileHeightDip * d;
    const float gapX = cfg_.tileGapX * d;
    const float gapY = cfg_.tileGapY * d;
    const float pitchY = std::max(1.0f, tileH + gapY);
    const float startX = folderGridStartX();

    const int nItems = static_cast<int>(items_.size());
    if (nItems > 0 && columns_ > 0) {
        const float padVis = 10.0f * d;
        const int firstRow = std::max(0, static_cast<int>(std::floor((snap.scrollOffsetPx - padVis - tileH) / pitchY)));
        const int lastRow = std::min(totalRows_ - 1,
            static_cast<int>(std::floor((snap.scrollOffsetPx + folderViewportLocal_.height() + padVis) / pitchY)));
        const int firstIdx = std::max(0, firstRow * columns_);
        const int lastIdx = std::min(nItems - 1, (lastRow + 1) * columns_ - 1);
        if (lastIdx >= firstIdx) {
            snap.tiles.reserve(static_cast<size_t>(lastIdx - firstIdx + 1));
            for (int i = firstIdx; i <= lastIdx; ++i) {
                const int row = i / columns_;
                const int col = i % columns_;
                const float left = startX + static_cast<float>(col) * (tileW + gapX);
                const float top = folderViewportLocal_.top + static_cast<float>(row) * pitchY - snap.scrollOffsetPx;
                if (top + tileH < folderViewportLocal_.top - padVis || top > folderViewportLocal_.bottom + padVis) {
                    continue;
                }
                const float hVal = (i < static_cast<int>(tileHoverAnims_.size()))
                    ? std::clamp(tileHoverAnims_[static_cast<size_t>(i)].value(), 0.0f, 1.0f)
                    : 0.0f;
                DrawerTileVisual tv{};
                tv.itemIndex = i;
                tv.tileRectLocal = RectF{ left, top, left + tileW, top + tileH };
                tv.hoverAlpha = hVal;
                tv.hoverScale = cfg_.reducedMotion ? 1.0f : (1.0f + 0.07f * hVal);
                tv.hovered = (i == hoveredTileIndex_);
                snap.tiles.push_back(tv);
            }
        }
    }

    // WeChat Zoom state (0.14x pill anchor -> 1.00x right-docked WeChat window)
    snap.wechatState = wechatState_;
    snap.wechatStartRectScreen = wechatStartRectScreen_;
    snap.wechatDockRectScreen = wechatDockRectScreen_;
    if (cfg_.reducedMotion) {
        const float zp = std::clamp(wechatReducedFade_.value(), 0.0f, 1.0f);
        snap.wechatZoomProgress = zp;
        snap.wechatOpacity = zp;
        snap.wechatCurrentRectScreen = wechatDockRectScreen_;
    } else {
        const float zp = wechatZoomSpring_.value;
        snap.wechatZoomProgress = zp;
        snap.wechatOpacity = std::clamp(zp / 0.25f, 0.0f, 1.0f);
        snap.wechatCurrentRectScreen = RectF{
            lerpF(wechatStartRectScreen_.left,   wechatDockRectScreen_.left,   zp),
            lerpF(wechatStartRectScreen_.top,    wechatDockRectScreen_.top,    zp),
            lerpF(wechatStartRectScreen_.right,  wechatDockRectScreen_.right,  zp),
            lerpF(wechatStartRectScreen_.bottom, wechatDockRectScreen_.bottom, zp),
        };
    }
    snap.wechatWindowShouldShow = !fullscreenHidden_ && (wechatState_ == RightWeChatAnimState::Expanded) && wechatLiveReady_;
    snap.wechatZoomLayerVisible = !fullscreenHidden_ && !snap.wechatWindowShouldShow &&
        ((wechatState_ != RightWeChatAnimState::Collapsed) || (snap.wechatOpacity > 1e-3f));

    return snap;
}

} // namespace stagedeck::core
