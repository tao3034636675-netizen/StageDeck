#include "core/DragController.h"
#include "core/StageModel.h"
#include "core/StripController.h"

#include <cmath>
#include <cstdio>
#include <string>

namespace {

using namespace stagedeck;
using namespace stagedeck::core;

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char* label, const char* detail = nullptr) {
    if (cond) {
        ++g_pass;
        std::printf("[PASS] %s\n", label);
    } else {
        ++g_fail;
        if (detail && detail[0]) {
            std::printf("[FAIL] %s -- %s\n", label, detail);
        } else {
            std::printf("[FAIL] %s\n", label);
        }
    }
}

WindowItem makeWin(WindowId id, int l = 800, int t = 200, int r = 1600, int b = 800) {
    WindowItem w{};
    w.hwnd = id;
    w.pid = 1000 + static_cast<uint32_t>(id);
    w.className = L"SDP5UnitWnd";
    w.originalRect = RectPx{ l, t, r, b };
    return w;
}

DragStartSpec makeDragSpec(WindowId wid, GroupId gid) {
    DragStartSpec s{};
    s.hwnd = wid;
    s.sourceGroupId = gid;
    s.startWindowRect = RectF{ 800.0f, 200.0f, 1600.0f, 800.0f }; // 800x600
    s.startCornerRadius = 12.0f;
    s.grabCursorX = 1000.0f; // 25% across width
    s.grabCursorY = 230.0f;  // 5% down height
    s.stdCardRect = RectF{ 36.0f, 50.5f, 325.3f, 267.5f }; // 289.3x217 (4:3 fitted in 347x217)
    s.cardCornerRadius = 16.0f;
    return s;
}

void testShrinkAnchorAnd20xReversal() {
    std::printf("--- Test 1: dragShrink/dragExpand anchor invariance, DragShown & 20x reversal ---\n");
    DragController dc;
    StripController sc;
    sc.setDisplayMetrics(2160, 1.5f);
    sc.setGroups({ 2, 3, 4 }, 0.0);

    const DragStartSpec spec = makeDragSpec(101, 1);
    dc.beginDrag(spec, 0.0);
    check(std::fabs(dc.anchorRatioX() - 0.25f) < 1e-4f && std::fabs(dc.anchorRatioY() - 0.05f) < 1e-4f,
        "grab anchor ratio (0.25, 0.05) locked from initial cursor grab point");

    // Enter strip zone (x = 200 <= 424.5)
    sc.onDragMove(200.0f, 160.0f, 10.0);
    dc.updateDragMove(200.0f, 160.0f, sc.hoveredGroupId(), 10.0);
    check(sc.state() == StripAnimState::DragShown, "StripController enters DragShown on drag into strip zone");
    check(dc.inStripZone() && dc.phase() == DragPhase::DraggingInZone, "DragController enters DraggingInZone");

    // Advance across 350 ms shrink and verify anchor invariance at every step
    bool anchorInvariant = true;
    for (double t = 20.0; t <= 360.0; t += 10.0) {
        const float cx = 180.0f + static_cast<float>(t) * 0.1f;
        const float cy = 150.0f + static_cast<float>(t) * 0.2f;
        sc.onDragMove(cx, cy, t);
        dc.updateDragMove(cx, cy, sc.hoveredGroupId(), t);
        dc.tick(t);
        const RectF r = dc.currentDragRect();
        const float u = (cx - r.left) / r.width();
        const float v = (cy - r.top) / r.height();
        if (std::fabs(u - dc.anchorRatioX()) > 1e-3f || std::fabs(v - dc.anchorRatioY()) > 1e-3f) {
            anchorInvariant = false;
        }
    }
    check(anchorInvariant, "cursor relative anchor position inside window stays invariant throughout shrink");
    check(std::fabs(dc.shrinkProgress() - 1.0f) < 1e-3f &&
          std::fabs(dc.currentDragRect().width() - spec.stdCardRect.width()) < 0.5f,
        "shrunk window reaches standard card size after 350 ms");

    // 20x repeated entry/exit reversals with C0 continuity and DragShown persistence
    bool c0Ok = true;
    bool dragShownKept = true;
    double t = 400.0;
    for (int i = 0; i < 20; ++i) {
        const float targetX = (i % 2 == 0) ? 520.0f : 180.0f; // alternate outside (520) and inside (180)
        const RectF before = dc.currentDragRect();
        sc.onDragMove(targetX, 200.0f, t);
        dc.updateDragMove(targetX, 200.0f, sc.hoveredGroupId(), t);
        const RectF after = dc.currentDragRect();
        // Width/height must not jump on the reversal frame
        if (std::fabs(after.width() - before.width()) > 0.01f ||
            std::fabs(after.height() - before.height()) > 0.01f) {
            c0Ok = false;
        }
        if (sc.state() != StripAnimState::DragShown) {
            dragShownKept = false;
        }
        for (int step = 0; step < 5; ++step) {
            t += 16.0;
            sc.tick(t);
            dc.tick(t);
        }
    }
    check(c0Ok, "20x strip-zone entry/exit reversals preserve C0 size continuity");
    check(dragShownKept, "StripController remains in DragShown across outside/inside excursions until mouse release");

    sc.onDragEnd(520.0f, 200.0f, t);
    check(sc.state() == StripAnimState::ShownTilted, "StripController transitions DragShown -> ShownTilted on release");
}

void testMergeIntoCardThreeStepTiming() {
    std::printf("--- Test 2: drop on card -> merge into group & 0 / 33 / 140 ms timing ---\n");
    StageModel model;
    const GroupId gStage = *model.addWindowAsNewGroup(makeWin(1), true);
    const GroupId gCardA = *model.addWindowAsNewGroup(makeWin(2), false);
    const GroupId gCardB = *model.addWindowAsNewGroup(makeWin(3), false);

    StripController sc;
    sc.setDisplayMetrics(2160, 1.5f);
    sc.setGroups(model.strip().orderedGroupIds, 0.0);

    DragController dc;
    dc.beginDrag(makeDragSpec(1, gStage), 0.0);

    // Move over Slot 0 card (top0 for 2 cards in 2160px height: listH = 2*217 + 90 = 524, top0 = 818, slot 0 = [818..1035])
    const float slot0CenterY = sc.slotGeometry().top0 + sc.slotGeometry().cardMaxH * 0.5f;
    sc.onDragMove(180.0f, slot0CenterY, 50.0);
    for (double t = 60.0; t <= 300.0; t += 16.0) {
        sc.tick(t);
        dc.updateDragMove(180.0f, slot0CenterY, sc.hoveredGroupId(), t);
        dc.tick(t);
    }
    const GroupId hovered = sc.hoveredGroupId();
    check(hovered == gCardB, "dragging over Slot 0 card hovers top strip group");

    bool enlarged = false;
    for (const auto& vs : sc.buildVisualStates()) {
        if (vs.groupId == gCardB && vs.hoverScale > 1.10f) enlarged = true;
    }
    check(enlarged, "hovered target card enlarges toward 1.14x during drag");

    // Release on hovered card at t = 400 ms
    const auto dec = dc.endDrag(180.0f, slot0CenterY, hovered, dc.startSpec().stdCardRect, 1.0f, 400.0);
    check(dec.action == DragDropAction::MergeIntoCard && dec.targetGroupId == gCardB,
        "endDrag on hovered card selects MergeIntoCard");

    // Frame 0: model merges immediately
    const bool merged = model.mergeWindowIntoGroup(1, dec.targetGroupId);
    check(merged && !model.stage().groupId.has_value(),
        "Frame 0: last stage window merged into target card, stage becomes empty");
    check(model.findGroup(gCardB)->windows.size() == 2 &&
          model.findGroup(gCardB)->windows.back() == 1,
        "Frame 0: merged window sits at top layer of target group");
    check(dc.isMergeIconHidden() && dc.buildRenderItem().has_value(),
        "Frame 0: new badge icon hidden (< 33 ms) while dragged mini ghost remains visible");

    // t = 420 ms (+20 ms < 33 ms): icon still hidden, ghost still visible
    const auto ev20 = dc.tick(420.0);
    check(!ev20.mergeIconReady && dc.isMergeIconHidden() && dc.buildRenderItem().has_value(),
        "+20 ms: icon still waiting for 33 ms threshold");

    // t = 433 ms (+33 ms): icon appears, ghost still present
    const auto ev33 = dc.tick(433.0);
    check(ev33.mergeIconReady && !dc.isMergeIconHidden() && dc.buildRenderItem().has_value(),
        "+33 ms: new badge icon revealed while ghost continues holding until 140 ms");

    // t = 520 ms (+120 ms < 140 ms): ghost still visible
    const auto ev120 = dc.tick(520.0);
    check(!ev120.mergeGhostFinished && dc.buildRenderItem().has_value(),
        "+120 ms: merge ghost still present before 140 ms");

    // t = 540 ms (+140 ms): ghost disappears
    const auto ev140 = dc.tick(540.0);
    check(ev140.mergeGhostFinished && !dc.active() && !dc.buildRenderItem().has_value(),
        "+140 ms: merge ghost removed and DragController returns to Idle");
    check(model.checkInvariants(), "StageModel invariants hold after merge");
    (void)gCardA;
}

void testGapDropNewCardAtSlot0() {
    std::printf("--- Test 3: drop in gap -> new card at Slot 0, shift down 1, 270 ms newCardFly ---\n");
    StageModel model;
    const GroupId gStage = *model.addWindowAsNewGroup(makeWin(10), true);
    const GroupId gCard1 = *model.addWindowAsNewGroup(makeWin(20), false);
    const GroupId gCard2 = *model.addWindowAsNewGroup(makeWin(30), false);

    StripController sc;
    sc.setDisplayMetrics(2160, 1.5f);
    sc.setGroups(model.strip().orderedGroupIds, 0.0);

    DragController dc;
    dc.beginDrag(makeDragSpec(10, gStage), 0.0);

    // Drag into the 90 px gap between Slot 0 and Slot 1
    const float gapY = sc.slotGeometry().top0 + sc.slotGeometry().cardMaxH + sc.slotGeometry().gap * 0.5f;
    sc.onDragMove(180.0f, gapY, 100.0);
    dc.updateDragMove(180.0f, gapY, sc.hoveredGroupId(), 100.0);
    dc.tick(450.0);
    check(sc.hoveredGroupId() == 0, "cursor in vertical gap between cards hits no card (hoveredGroupId == 0)");

    const RectF slot0Dest{ 36.0f, 50.5f, 325.3f, 267.5f };
    const auto dec = dc.endDrag(180.0f, gapY, std::nullopt, slot0Dest, 1.0f, 450.0);
    check(dec.action == DragDropAction::InsertNewCardAtSlot0,
        "releasing in gap selects InsertNewCardAtSlot0");

    const bool splitOk = model.splitWindowToNewStripTop(10);
    model.setScrollIndex(0);
    check(splitOk && model.strip().orderedGroupIds.size() == 3,
        "new card group inserted into strip, total strip groups = 3");
    const GroupId newTopGid = model.strip().orderedGroupIds[0];
    check(model.findGroup(newTopGid)->windows.size() == 1 &&
          model.findGroup(newTopGid)->windows[0] == 10 &&
          model.strip().orderedGroupIds[1] == gCard2 &&
          model.strip().orderedGroupIds[2] == gCard1,
        "new card sits at Slot 0 and existing cards shifted down by 1 slot");

    // 270 ms newCardFly animation from gap release point to Slot 0 (tilt 0 -> 1)
    check(dc.phase() == DragPhase::FlyingToNewSlot0, "DragController enters FlyingToNewSlot0");
    dc.tick(585.0); // midpoint (+135 ms)
    check(dc.currentTilt() > 0.2f && dc.currentTilt() < 0.99f,
        "newCardFly smoothly interpolates tilt from flat (0) toward tilted (1)");
    const auto evDone = dc.tick(720.0); // +270 ms
    check(evDone.newCardLandedAtSlot0 && !dc.active(),
        "newCardFly lands at Slot 0 after 270 ms and clears active drag");
    check(model.checkInvariants(), "StageModel invariants hold after gap insertion");
}

void testSplitFromMultiWindowStageGroupAndOutsideDrop() {
    std::printf("--- Test 4: split from multi-window stage group & outside drop ---\n");
    StageModel model;
    const GroupId gStage = *model.addWindowAsNewGroup(makeWin(101), true);
    const GroupId gW2    = *model.addWindowAsNewGroup(makeWin(102), false);
    const GroupId gW3    = *model.addWindowAsNewGroup(makeWin(103), false);
    const GroupId gStrip = *model.addWindowAsNewGroup(makeWin(201), false);
    model.mergeWindowIntoGroup(102, gStage);
    model.mergeWindowIntoGroup(103, gStage);
    check(model.findGroup(gStage)->windows.size() == 3, "stage group has 3 windows [101, 102, 103]");
    (void)gW2;
    (void)gW3;

    // 1. Drag window 103 from stage group to strip gap -> splits 103 to Slot 0, [101, 102] stay on stage
    DragController dc;
    dc.beginDrag(makeDragSpec(103, gStage), 0.0);
    dc.updateDragMove(180.0f, 300.0f, std::nullopt, 50.0);
    const auto dec1 = dc.endDrag(180.0f, 300.0f, std::nullopt, dc.startSpec().stdCardRect, 1.0f, 400.0);
    check(dec1.action == DragDropAction::InsertNewCardAtSlot0, "dragging 103 to gap selects InsertNewCardAtSlot0");
    model.splitWindowToNewStripTop(103);
    check(model.stage().groupId == gStage && model.findGroup(gStage)->windows.size() == 2,
        "remaining 2 windows [101, 102] stay in original stage group after splitting 103");

    // 2. Drag window 102 onto strip card gStrip -> merges 102 into gStrip, [101] stays on stage
    dc.beginDrag(makeDragSpec(102, gStage), 800.0);
    dc.updateDragMove(180.0f, 200.0f, gStrip, 850.0);
    const auto dec2 = dc.endDrag(180.0f, 200.0f, gStrip, dc.startSpec().stdCardRect, 1.0f, 1200.0);
    check(dec2.action == DragDropAction::MergeIntoCard && dec2.targetGroupId == gStrip,
        "dragging 102 onto strip card selects MergeIntoCard");
    model.mergeWindowIntoGroup(102, gStrip);
    check(model.stage().groupId == gStage && model.findGroup(gStage)->windows.size() == 1 &&
          model.findGroup(gStrip)->windows.size() == 2,
        "window 102 merged into target strip card while window 101 stays on stage");

    // 3. Drag window 101 into strip zone, then back outside (x = 950, y = 310) and release -> normal move
    dc.beginDrag(makeDragSpec(101, gStage), 1500.0);
    dc.updateDragMove(180.0f, 220.0f, std::nullopt, 1550.0);
    dc.updateDragMove(950.0f, 310.0f, std::nullopt, 1700.0);
    const auto dec3 = dc.endDrag(950.0f, 310.0f, std::nullopt, dc.startSpec().stdCardRect, 1.0f, 1900.0);
    check(dec3.action == DragDropAction::MoveWindowOutside && !dc.active(),
        "releasing outside strip zone selects MoveWindowOutside and finishes immediately");
    check(std::fabs(dec3.finalWindowRect.left - 750.0f) < 1.0f &&
          std::fabs(dec3.finalWindowRect.top - 280.0f) < 1.0f,
        "outside drop computes anchor-locked new window position");
    check(model.stage().groupId == gStage && model. checkInvariants(),
        "outside drop does not stow stage window and preserves invariants");
}

void testCancelAndMidDragWindowClose() {
    std::printf("--- Test 5: Esc/capture-lost cancel (250 ms) & mid-drag window close ---\n");
    DragController dc;
    const DragStartSpec spec = makeDragSpec(501, 1);
    dc.beginDrag(spec, 0.0);
    dc.updateDragMove(160.0f, 400.0f, std::nullopt, 50.0);
    dc.tick(400.0);

    // Press Esc / cancel at t = 400 ms
    const auto dec = dc.cancelDrag(400.0);
    check(dec.action == DragDropAction::Cancelled && dc.phase() == DragPhase::CancellingToOrigin,
        "cancelDrag enters CancellingToOrigin");
    dc.tick(525.0); // midpoint (+125 ms of 250 ms)
    const RectF mid = dc.currentDragRect();
    check(mid.left > 200.0f && mid.left < spec.startWindowRect.left,
        "cancel flight smoothly interpolates back toward pre-drag origin");
    const auto evDone = dc.tick(650.0); // +250 ms
    check(evDone.cancelRestoredToOrigin && !dc.active(),
        "cancel flight finishes at +250 ms and signals cancelRestoredToOrigin");

    // Mid-drag window destruction/close
    dc.beginDrag(spec, 1000.0);
    dc.updateDragMove(160.0f, 400.0f, std::nullopt, 1050.0);
    check(!dc.onWindowRemoved(999) && dc.active(), "removing unrelated window leaves active drag intact");
    check(dc.onWindowRemoved(501) && !dc.active(), "closing dragged window mid-drag immediately clears DragController");
}

void testDragRetargetNewCardAndMergeFade() {
    std::printf("--- Test 6: retargetNewCardSlot0 follows strip slideX and MergingHold fades ghost ---\n");
    DragController dc;
    const DragStartSpec spec = makeDragSpec(701, 5);
    dc.beginDrag(spec, 0.0);
    dc.updateDragMove(180.0f, 500.0f, std::nullopt, 100.0);
    const RectF slot0A{ 36.0f, 50.5f, 383.0f, 267.5f };
    dc.endDrag(180.0f, 500.0f, std::nullopt, slot0A, 1.0f, 100.0, 0.0f);
    dc.tick(190.0);
    const RectF slot0B{ 36.0f, 50.5f, 383.0f, 267.5f };
    dc.retargetNewCardSlot0(slot0B, 1.0f, -90.0f, 190.0);
    const auto mid = dc.tick(300.0);
    (void)mid;
    const auto renderMid = dc.buildRenderItem();
    check(renderMid.has_value() && renderMid->slideX < -10.0f,
        "retargetNewCardSlot0 smoothly animates slideX toward updated strip position");
    const auto done = dc.tick(380.0);
    check(done.newCardLandedAtSlot0 && !dc.active(), "retargeted new card lands cleanly");

    // MergingHold smoothly fades opacity between +33 ms and +140 ms
    dc.beginDrag(spec, 500.0);
    dc.updateDragMove(180.0f, 150.0f, GroupId{ 9 }, 600.0);
    dc.endDrag(180.0f, 150.0f, GroupId{ 9 }, slot0A, 1.0f, 600.0);
    dc.tick(615.0);
    const auto opBeforeIcon = dc.buildRenderItem();
    dc.tick(690.0);
    const auto opFading = dc.buildRenderItem();
    check(opBeforeIcon.has_value() && opFading.has_value() &&
          opBeforeIcon->opacity > 0.99f && opFading->opacity < 0.7f && opFading->opacity > 0.05f,
        "MergingHold holds 1.0 opacity until +33ms then fades smoothly toward +140ms");
}

void testDragShrinkBezierExactCheckpoints() {
    std::printf("--- Test 7: 8.1 dragShrink curve (50pct at 92ms, 90pct at 197ms, 350ms) & 160Hz cursor-anchor lock ---\n");
    DragController dc;
    DragStartSpec spec{};
    spec.hwnd = 777;
    spec.sourceGroupId = 10;
    spec.startWindowRect = RectF{ 500.0f, 120.0f, 1940.0f, 1020.0f }; // 1440 x 900
    spec.stdCardRect = RectF{ 36.0f, 50.5f, 383.0f, 267.5f };        // 347 x 217
    spec.grabCursorX = 500.0f + 1440.0f * 0.20f; // 788
    spec.grabCursorY = 120.0f + 900.0f * 0.05f;  // 165

    dc.beginDrag(spec, 0.0);
    dc.updateDragMove(200.0f, 400.0f, std::nullopt, 0.0);

    bool anchorLockedAllTicks = true;
    bool monotonic = true;
    float prevProg = -1.0f;
    float prog92 = -1.0f;
    float prog197 = -1.0f;
    for (int step = 1; step <= 56; ++step) {
        const double t = static_cast<double>(step) * 6.25;
        const float cx = 200.0f + static_cast<float>(step) * 0.8f;
        const float cy = 400.0f + static_cast<float>(step) * 0.4f;
        dc.updateDragMove(cx, cy, std::nullopt, t);
        dc.tick(t);
        const float p = dc.shrinkProgress();
        if (p + 1e-4f < prevProg) monotonic = false;
        prevProg = p;
        const RectF r = dc.currentDragRect();
        const float ax = r.left + r.width() * 0.20f;
        const float ay = r.top + r.height() * 0.05f;
        if (std::fabs(ax - cx) > 0.5f || std::fabs(ay - cy) > 0.5f) {
            anchorLockedAllTicks = false;
        }
    }
    check(monotonic, "dragShrink progress increases monotonically across 160Hz ticks from rest");
    check(anchorLockedAllTicks, "cursor grab anchor stays within 0.5 px across 160Hz drag steps");

    // Exact 92 ms and 197 ms checkpoints from rest
    DragController exactDc;
    exactDc.beginDrag(spec, 0.0);
    exactDc.updateDragMove(200.0f, 400.0f, std::nullopt, 0.0);
    exactDc.tick(92.0);
    prog92 = exactDc.shrinkProgress();
    exactDc.tick(197.0);
    prog197 = exactDc.shrinkProgress();
    exactDc.tick(350.0);
    const float prog350 = exactDc.shrinkProgress();
    check(prog92 >= 0.47f && prog92 <= 0.53f, "8.1 dragShrink reaches 50% (+/-3%) at 92 ms");
    check(prog197 >= 0.87f && prog197 <= 0.93f, "8.1 dragShrink reaches 90% (+/-3%) at 197 ms");
    check(prog350 >= 0.999f, "8.1 dragShrink completes cleanly by 350 ms");
}

} // namespace

int main() {
    testShrinkAnchorAnd20xReversal();
    testMergeIntoCardThreeStepTiming();
    testGapDropNewCardAtSlot0();
    testSplitFromMultiWindowStageGroupAndOutsideDrop();
    testCancelAndMidDragWindowClose();
    testDragRetargetNewCardAndMergeFade();
    testDragShrinkBezierExactCheckpoints();
    std::printf("\nphase5 drag unit tests PASS=%d FAIL=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
