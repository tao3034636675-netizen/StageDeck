#include "common/MotionTokens.h"
#include "core/FlightController.h"
#include "phase3_anim_analysis.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace stagedeck;
using namespace stagedeck::core;
using namespace stagedeck::animtest;

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char* label, const std::string& detail = {}) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("[FAIL] %s%s%s\n", label, detail.empty() ? "" : " -- ", detail.c_str());
    }
}

FlightWindowSpec makeIncomingSpec(
    WindowId hwnd,
    GroupId gid,
    RectF fromCard,
    RectF toStage,
    bool translucent = false,
    bool ulw = false,
    bool hasShadow = true) {
    FlightWindowSpec s{};
    s.hwnd = hwnd;
    s.groupId = gid;
    s.layerIndex = 0;
    s.layerCount = 1;
    s.isTopOfGroup = true;
    s.isTranslucent = translucent;
    s.isUlw = ulw;
    s.hasDwmShadow = hasShadow && !translucent && !ulw;
    s.activateOnLand = true;
    s.contentOpacity = translucent ? 0.6f : 1.0f;
    s.startRect = fromCard;
    s.destRect = toStage;
    s.startTilt = 0.0f;
    s.destTilt = 0.0f;
    s.startRadius = 16.0f;
    s.destRadius = 12.0f;
    return s;
}

FlightWindowSpec makeOutgoingSpec(
    WindowId hwnd,
    GroupId gid,
    RectF fromStage,
    RectF toCard,
    float destTilt = 0.0f) {
    FlightWindowSpec s{};
    s.hwnd = hwnd;
    s.groupId = gid;
    s.layerIndex = 0;
    s.layerCount = 1;
    s.isTopOfGroup = true;
    s.isTranslucent = false;
    s.isUlw = false;
    s.hasDwmShadow = true;
    s.startRect = fromStage;
    s.destRect = toCard;
    s.startTilt = 0.0f;
    s.destTilt = destTilt;
    s.startRadius = 12.0f;
    s.destRadius = 16.0f;
    return s;
}

CurveAnalysisResult runLaunchCurveSample(const FlightControllerConfig& cfg, double hz) {
    FlightController fc(cfg);
    const RectF card{ 36.0f, 50.5f, 383.0f, 267.5f };
    const RectF stage{ 640.0f, 120.0f, 2240.0f, 1320.0f };
    const auto in = makeIncomingSpec(101, 1, card, stage);
    const auto out = makeOutgoingSpec(102, 2, stage, card);

    fc.startTransition(1, 100.0, { in }, { out });

    std::vector<FrameSample> leftSamples;
    const double dt = 1000.0 / hz;
    for (double t = 50.0; t < 100.0; t += dt) {
        fc.tick(t, 1);
        leftSamples.push_back({ t, card.left });
    }
    uint64_t flush = 2;
    for (double t = 100.0; t <= 700.0; t += dt) {
        fc.tick(t, flush++);
        FlightTrackSnapshot snap{};
        if (fc.snapshotTrack(101, snap)) {
            leftSamples.push_back({ t, snap.rect.left });
        }
    }
    return analyzeCurve(leftSamples, motion::kDefaultMotion.launch, card.left, stage.left, 0.25, hz, 1.0);
}

void testLaunchCurveAndRates() {
    std::printf("--- Test 1: launch 430 ms curve, collinearity, tilt/radius, 60/120/144/240 Hz ---\n");
    const auto& spec = motion::kDefaultMotion.launch;
    check(std::fabs(spec.durationMs - 430.0f) < 1e-3f, "launch duration token is 430 ms");
    check(std::fabs(spec.bezier.x1 - 0.10f) < 1e-4f && std::fabs(spec.bezier.y1 - 0.30f) < 1e-4f &&
        std::fabs(spec.bezier.x2 - 0.35f) < 1e-4f && std::fabs(spec.bezier.y2 - 0.98f) < 1e-4f,
        "launch bezier matches cubic-bezier(0.10, 0.30, 0.35, 0.98)");

    struct ExpectedCp { float p; double expectedMs; };
    const ExpectedCp table[] = {
        { 0.10f, 15.0 }, { 0.25f, 40.0 }, { 0.50f, 96.0 },
        { 0.75f, 181.0 }, { 0.90f, 268.0 }, { 0.95f, 316.0 }, { 0.99f, 383.0 },
    };
    for (const auto& cp : table) {
        const double solved = solveSpecProgressTime(spec, cp.p);
        const double err = std::fabs(solved - cp.expectedMs);
        char buf[96]{};
        std::snprintf(buf, sizeof(buf), "p=%.2f solved=%.2fms expected=%.2fms", cp.p, solved, cp.expectedMs);
        check(err <= 3.0, "launch table checkpoint matches design doc", buf);
    }

    const double rates[] = { 60.0, 120.0, 144.0, 240.0 };
    std::vector<RectF> atMidTime;
    for (double hz : rates) {
        const CurveAnalysisResult res = runLaunchCurveSample(FlightControllerConfig{}, hz);
        char buf[160]{};
        std::snprintf(buf, sizeof(buf), "hz=%.0f dur=%.2fms maxCpErr=%.2fms", hz, res.measuredDurationMs, res.maxAbsCheckpointErrMs);
        check(res.verdict == Verdict::Pass, "launch curve passes 5%-95% fit & checkpoints", buf);

        FlightController fc;
        const RectF card{ 36.0f, 50.5f, 383.0f, 267.5f };
        const RectF stage{ 640.0f, 120.0f, 2240.0f, 1320.0f };
        fc.startTransition(1, 0.0, { makeIncomingSpec(101, 1, card, stage) }, {});
        const double dt = 1000.0 / hz;
        for (double t = dt; t < 150.0; t += dt) fc.tick(t, 1);
        fc.tick(150.0, 100);
        FlightTrackSnapshot snap{};
        fc.snapshotTrack(101, snap);
        atMidTime.push_back(snap.rect);
    }
    for (size_t i = 1; i < atMidTime.size(); ++i) {
        check(std::fabs(atMidTime[i].left - atMidTime[0].left) < 1e-3f &&
            std::fabs(atMidTime[i].top - atMidTime[0].top) < 1e-3f &&
            std::fabs(atMidTime[i].width() - atMidTime[0].width()) < 1e-3f &&
            std::fabs(atMidTime[i].height() - atMidTime[0].height()) < 1e-3f,
            "QPC frame-rate independence across 60/120/144/240 Hz at t=150 ms");
    }

    // Collinearity: all 4 axes share identical normalized progress, tilt rotates smoothly, radius interpolates.
    FlightController fc;
    const RectF card{ 36.0f, 50.5f, 383.0f, 267.5f };
    const RectF stage{ 640.0f, 120.0f, 2240.0f, 1320.0f };
    auto in = makeIncomingSpec(101, 1, card, stage);
    in.startTilt = 1.0f;
    in.destTilt = 0.0f;
    in.startRadius = 16.0f;
    in.destRadius = 12.0f;
    auto out = makeOutgoingSpec(102, 2, stage, card, 1.0f);
    fc.startTransition(1, 0.0, { in }, { out });
    fc.tick(96.0, 2); // ~50% progress
    FlightTrackSnapshot sIn{}, sOut{};
    fc.snapshotTrack(101, sIn);
    fc.snapshotTrack(102, sOut);
    const double pL = (sIn.rect.left - card.left) / (stage.left - card.left);
    const double pT = (sIn.rect.top - card.top) / (stage.top - card.top);
    const double pW = (sIn.rect.width() - card.width()) / (stage.width() - card.width());
    const double pH = (sIn.rect.height() - card.height()) / (stage.height() - card.height());
    const double pTilt = (in.startTilt - sIn.tilt) / (in.startTilt - in.destTilt);
    const double pRad = (in.startRadius - sIn.radius) / (in.startRadius - in.destRadius);
    check(std::fabs(pL - pT) < 1e-4 && std::fabs(pL - pW) < 1e-4 && std::fabs(pL - pH) < 1e-4 &&
        std::fabs(pL - pTilt) < 1e-4 && std::fabs(pL - pRad) < 1e-4,
        "pos/size/tilt/radius share exact progress from rest");
    check(sIn.startTimeMs == sOut.startTimeMs, "incoming and outgoing share exact start timestamp");
    check(sOut.rect.left < stage.left && sIn.rect.left > card.left,
        "first moving frame has both incoming and outgoing moving simultaneously");
}

void testRenderOrderAndSameFrameFirstFrame() {
    std::printf("--- Test 2: render Z-order (incoming above outgoing, bottom->top) ---\n");
    FlightController fc;
    FlightWindowSpec out0 = makeOutgoingSpec(201, 10, { 400, 100, 1400, 900 }, { 36, 50, 383, 267 });
    out0.layerIndex = 0; out0.layerCount = 2; out0.isTopOfGroup = false;
    FlightWindowSpec out1 = makeOutgoingSpec(202, 10, { 450, 140, 1450, 940 }, { 53, 60, 366, 250 });
    out1.layerIndex = 1; out1.layerCount = 2; out1.isTopOfGroup = true;
    FlightWindowSpec in0 = makeIncomingSpec(301, 20, { 36, 357, 383, 574 }, { 500, 120, 1500, 920 });
    in0.layerIndex = 0; in0.layerCount = 2; in0.isTopOfGroup = false;
    FlightWindowSpec in1 = makeIncomingSpec(302, 20, { 53, 367, 366, 557 }, { 550, 160, 1550, 960 });
    in1.layerIndex = 1; in1.layerCount = 2; in1.isTopOfGroup = true;

    fc.startTransition(5, 100.0, { in1, in0 }, { out1, out0 }); // deliberately shuffled input order
    const auto list = fc.buildRenderList();
    check(list.size() == 4, "4 layers in render list");
    if (list.size() == 4) {
        check(list[0].hwnd == 201 && list[1].hwnd == 202 && list[2].hwnd == 301 && list[3].hwnd == 302,
            "strict draw order: outgoing bottom->top then incoming bottom->top");
    }
    fc.tick(106.25, 1);
    FlightTrackSnapshot sIn{}, sOut{};
    fc.snapshotTrack(301, sIn);
    fc.snapshotTrack(201, sOut);
    check(sIn.rect.left > 36.01f && sOut.rect.left < 399.99f,
        "incoming and outgoing begin moving on the same first frame");
}

void testContinuityInterruptAndReversal() {
    std::printf("--- Test 3: C0/C1 continuity on mid-flight interruption & reversal ---\n");
    const double interruptTimes[] = { 30.0, 150.0, 380.0 };
    const RectF slotA{ 36.0f, 50.5f, 383.0f, 267.5f };
    const RectF slotB{ 36.0f, 357.5f, 383.0f, 574.5f };
    const RectF stageRect{ 640.0f, 120.0f, 2240.0f, 1320.0f };

    for (double tInt : interruptTimes) {
        FlightController fc;
        auto aIn = makeIncomingSpec(101, 1, slotA, stageRect);
        auto bOut = makeOutgoingSpec(102, 2, stageRect, slotA);
        fc.startTransition(1, 0.0, { aIn }, { bOut });

        for (double t = 6.25; t <= tInt; t += 6.25) {
            fc.tick(t, 1);
        }
        fc.tick(tInt, 1);
        FlightTrackSnapshot beforeA{}, beforeB{};
        fc.snapshotTrack(101, beforeA);
        fc.snapshotTrack(102, beforeB);

        // Reverse: click C -> A reverses to Outgoing back to slotB!
        // Meanwhile B stops going to slotA or user clicks B directly back to stage!
        auto bRev = makeIncomingSpec(102, 2, slotA, stageRect); // startRect ignored while active!
        auto aRev = makeOutgoingSpec(101, 1, stageRect, slotA); // reverses A back to slotA!
        fc.startTransition(2, tInt, { bRev }, { aRev });

        FlightTrackSnapshot afterA{}, afterB{};
        fc.snapshotTrack(101, afterA);
        fc.snapshotTrack(102, afterB);

        const float dPosA = std::max({
            std::fabs(afterA.rect.left - beforeA.rect.left),
            std::fabs(afterA.rect.top - beforeA.rect.top),
            std::fabs(afterA.rect.width() - beforeA.rect.width()),
            std::fabs(afterA.rect.height() - beforeA.rect.height())
        });
        const float dVelA = std::max({
            std::fabs(afterA.vx - beforeA.vx),
            std::fabs(afterA.vy - beforeA.vy),
            std::fabs(afterA.vw - beforeA.vw),
            std::fabs(afterA.vh - beforeA.vh)
        });
        const float dPosB = std::fabs(afterB.rect.left - beforeB.rect.left);
        const float dVelB = std::fabs(afterB.vx - beforeB.vx);

        char buf[160]{};
        std::snprintf(buf, sizeof(buf), "tInt=%.0f dPosA=%.6f dVelA=%.6f dPosB=%.6f dVelB=%.6f",
            tInt, dPosA, dVelA, dPosB, dVelB);
        check(dPosA <= 0.001f && dPosB <= 0.001f, "C0 position continuity <= 0.001 px at reversal join", buf);
        check(dVelA <= 0.001f && dVelB <= 0.001f, "C1 velocity continuity <= 0.001 px/s at reversal join", buf);

        // Ensure A hands back cleanly at slotA and B reaches stageRect with zero velocity after 430 ms
        bool aLanded = false;
        FlightTrackSnapshot nearEndA{};
        for (double t = tInt + 10.0; t < tInt + 430.0; t += 10.0) {
            fc.tick(t, 2);
            fc.snapshotTrack(101, nearEndA);
        }
        check(std::fabs(nearEndA.rect.left - slotA.left) <= 2.0f,
            "reversed outgoing A converges smoothly onto slotA before landing");
        const auto evLand = fc.tick(tInt + 430.0, 2);
        for (const auto& lg : evLand.outgoingLanded) {
            if (lg.groupId == 1) aLanded = true;
        }
        FlightTrackSnapshot endB{};
        fc.snapshotTrack(102, endB);
        check(aLanded && !fc.isWindowTracked(101),
            "reversed outgoing A lands at slotA and hands back to strip cleanly");
        check(std::fabs(endB.rect.left - stageRect.left) <= 0.001f && std::fabs(endB.vx) <= 0.001f,
            "reversed incoming B lands cleanly at stage with zero velocity");
    }

    // 10 rapid clicks in 0.5 s + stale callback rejection + single visible source
    {
        FlightController fc;
        const RectF cards[4] = {
            { 36.0f, 50.5f, 383.0f, 267.5f },
            { 36.0f, 357.5f, 383.0f, 574.5f },
            { 36.0f, 664.5f, 383.0f, 881.5f },
            { 36.0f, 971.5f, 383.0f, 1188.5f },
        };
        WindowId curStage = 400;
        std::vector<WindowId> slots{ 401, 402, 403, 404 };
        for (int click = 0; click < 10; ++click) {
            const double t = click * 50.0;
            const size_t idx = static_cast<size_t>(click % 4);
            const WindowId nextIn = slots[idx];
            const WindowId nextOut = curStage;
            slots[idx] = nextOut;
            curStage = nextIn;
            const auto inSpec = makeIncomingSpec(nextIn, nextIn, cards[idx], stageRect);
            const auto outSpec = makeOutgoingSpec(nextOut, nextOut, stageRect, cards[idx]);
            fc.startTransition(static_cast<uint64_t>(click + 1), t, { inSpec }, { outSpec });
            fc.tick(t + 16.0, static_cast<uint64_t>(click + 1));

            // Render list must never list the same hwnd twice!
            const auto items = fc.buildRenderList();
            std::set<WindowId> seen;
            bool dup = false;
            for (const auto& item : items) {
                if (!seen.insert(item.hwnd).second) dup = true;
            }
            check(!dup, "single-source invariant: each hwnd appears at most once during rapid clicks");
        }
        // Stale transaction markIncomingRestored must be ignored!
        check(!fc.markIncomingRestored(curStage, 3, 100), "stale transaction markIncomingRestored rejected");
        const auto curIncoming = fc.trackedWindowsForRole(FlightRole::Incoming);
        check(curIncoming.size() == 1 && curIncoming[0] == curStage,
            "10th click owns final Incoming track");

        // Advance to landing
        for (double t = 500.0; t <= 1100.0; t += 16.0) {
            fc.tick(t, 50);
        }
        FlightTrackSnapshot endStage{};
        check(fc.snapshotTrack(curStage, endStage) &&
            std::fabs(endStage.rect.left - stageRect.left) <= 0.001f,
            "final 10th target settles cleanly at stageRect");
    }
}

void testReversalRightEdgePassesVerifyAnalyzer() {
    std::printf("--- Test 3b: controller right-edge reversal passes the verify continuity analyzer (150/160 Hz, 60 Hz) ---\n");
    ContinuityParams p{};
    p.maxSpeedPerSec = 9500.0;
    p.posJumpTol = 28.0;
    p.maxAccelPerSec2 = 95000.0;
    p.velNoisePerSec = 1500.0;
    p.maxSignFlipJumpPerSec = 3200.0;
    p.allowSignFlip = true;
    const RectF slot{ 36.0f, 50.5f, 340.0f, 267.5f };
    const RectF stage{ 860.0f, 220.0f, 1660.0f, 770.0f };
    const double rates[] = { 150.0, 160.0, 60.0 };
    const double joins[] = { 150.0, 250.0 };
    for (double hz : rates) {
        for (double joinMs : joins) {
            FlightController fc;
            fc.startTransition(1, 0.0, { makeIncomingSpec(101, 1, slot, stage) }, { makeOutgoingSpec(102, 2, stage, slot) });
            const double dt = 1000.0 / hz;
            std::vector<FrameSample> xs;
            bool reversed = false;
            for (double t = 0.0; t <= joinMs + 520.0; t += dt) {
                if (!reversed && t >= joinMs) {
                    fc.startTransition(2, t, { makeIncomingSpec(102, 2, slot, stage) }, { makeOutgoingSpec(101, 1, stage, slot) });
                    reversed = true;
                }
                fc.tick(t, 1);
                FlightTrackSnapshot s{};
                if (fc.snapshotTrack(101, s)) xs.push_back({ t, static_cast<double>(s.rect.right) });
            }
            const double actualJoin = std::ceil(joinMs / dt) * dt;
            const auto r = analyzeContinuity(xs, actualJoin, p);
            char buf[220]{};
            std::snprintf(buf, sizeof(buf), "hz=%.0f join=%.0f verdict=%s reason=%s maxStep=%.1f maxVelDelta=%.0f maxAccel=%.0f",
                hz, joinMs, verdictStr(r.verdict), r.reason.c_str(), r.maxStepValueDelta, r.maxVelDeltaPerSec, r.maxObservedAccelPerSec2);
            std::printf("  %s\n", buf);
            check(r.verdict == Verdict::Pass, "reversal right-edge passes verify continuity analyzer", buf);
        }
    }
}

void testTailHandoffTwoFlushesAndTranslucent() {
    std::printf("--- Test 4: tail handoff 2-DwmFlush, T1 shadow suppression, translucent 0-double-blend ---\n");
    const RectF card{ 36.0f, 50.5f, 383.0f, 267.5f };
    const RectF stage{ 640.0f, 120.0f, 2240.0f, 1320.0f };

    // Opaque window handoff
    {
        FlightController fc;
        fc.startTransition(1, 0.0, { makeIncomingSpec(501, 51, card, stage, false, false, true) },
            { makeOutgoingSpec(502, 52, stage, card) });

        auto evMid = fc.tick(200.0, 10);
        check(evMid.incomingReadyToRestore.empty() && evMid.outgoingLanded.empty() && evMid.handoffReadyToDrop.empty(),
            "no handoff before 430 ms");

        auto evLand = fc.tick(430.0, 20);
        check(evLand.outgoingLanded.size() == 1 && evLand.outgoingLanded[0].groupId == 52,
            "outgoing group hands back on landing");
        check(evLand.incomingReadyToRestore.size() == 1 && evLand.incomingReadyToRestore[0].hwnd == 501,
            "incoming requests restore on landing");

        // markIncomingRestored at flush 20 -> T1 sets shadowSuppressed = true
        check(fc.markIncomingRestored(501, 1, 20), "markIncomingRestored accepted");
        FlightTrackSnapshot t1Snap{};
        fc.snapshotTrack(501, t1Snap);
        check(t1Snap.stage == FlightTrackStage::WaitingHandoffFlushes && t1Snap.shadowSuppressed && !t1Snap.omitQuadAtT1,
            "opaque T1 suppresses custom shadow while keeping interior cover quad");

        // Flush +0 and +1: MUST NOT drop yet!
        check(fc.tick(431.0, 20).handoffReadyToDrop.empty(), "does not drop at flush +0");
        check(fc.tick(438.0, 21).handoffReadyToDrop.empty(), "does not drop at flush +1");
        check(fc.isWindowTracked(501), "overlay still covering at flush +1");

        // Flush +2: drops cleanly!
        auto evDrop = fc.tick(445.0, 22);
        check(evDrop.handoffReadyToDrop.size() == 1 && evDrop.handoffReadyToDrop[0].hwnd == 501,
            "drops overlay exactly after 2 DwmFlush boundaries");
        check(!fc.active(), "controller becomes idle after final handoff drop");
    }

    // Translucent (LWA / ULW) handoff: MUST omit quad at T1 so real window never double-blends
    for (const bool isUlw : { false, true }) {
        FlightController fc;
        fc.startTransition(7, 0.0, { makeIncomingSpec(601, 61, card, stage, true, isUlw, false) }, {});
        auto evLand = fc.tick(430.0, 50);
        check(evLand.incomingReadyToRestore.size() == 1 && evLand.incomingReadyToRestore[0].isTranslucent,
            "translucent/ULW flagged in handoff request");
        check(fc.markIncomingRestored(601, 7, 50), "translucent restore marked");
        FlightTrackSnapshot snap{};
        fc.snapshotTrack(601, snap);
        check(snap.omitQuadAtT1, "translucent/ULW omits flight quad at T1 for zero double-blend");
        check(fc.buildRenderList().empty(), "render list omits translucent quad after T1 atomic swap");
        check(fc.tick(438.0, 51).handoffReadyToDrop.empty(), "translucent still tracks flush +1 before clearing");
        auto evDrop = fc.tick(445.0, 52);
        check(evDrop.handoffReadyToDrop.size() == 1, "translucent handoff completes at flush +2");
    }
}

void testStowAndAnomalies() {
    std::printf("--- Test 5: stow to slot, anomaly removal, cancel ---\n");
    FlightController fc;
    const RectF stage{ 640.0f, 120.0f, 2240.0f, 1320.0f };
    const RectF slot0{ 36.0f, 50.5f, 383.0f, 267.5f };

    fc.startStow(9, 0.0, { makeOutgoingSpec(701, 71, stage, slot0, 1.0f) });
    check(fc.active() && fc.isGroupTracked(71), "stow tracks stage group back to strip");
    auto evMid = fc.tick(200.0, 10);
    check(evMid.outgoingLanded.empty() && evMid.incomingReadyToRestore.empty(), "stow mid-flight keeps flying");
    auto evEnd = fc.tick(430.0, 20);
    check(evEnd.outgoingLanded.size() == 1 && evEnd.outgoingLanded[0].groupId == 71 && !fc.active(),
        "stow lands at strip slot and clears active flight");

    // Window closes mid-flight -> removed cleanly, no ghost tracks
    fc.startTransition(10, 0.0, { makeIncomingSpec(801, 81, slot0, stage) }, { makeOutgoingSpec(802, 82, stage, slot0) });
    fc.tick(100.0, 21);
    check(fc.removeWindow(801), "remove closing window mid-flight");
    check(!fc.isWindowTracked(801) && fc.isWindowTracked(802), "only closed window removed");
    fc.cancelTransaction(10);
    check(!fc.active(), "cancelTransaction clears all tracks of cancelled transaction");
}

void testCounterexamplesFailAsExpected() {
    std::printf("--- Test 6: built-in counterexample verification ---\n");
    {
        FlightControllerConfig bad{};
        bad.faults.linearCurve = true;
        const auto res = runLaunchCurveSample(bad, 160.0);
        check(res.verdict == Verdict::Fail, "CEX1: linear curve rejected by analyzeCurve");
    }
    {
        FlightControllerConfig bad{};
        bad.faults.durationScale = 1.20f;
        const auto res = runLaunchCurveSample(bad, 160.0);
        check(res.verdict == Verdict::Fail, "CEX2: +20% duration rejected by analyzeCurve");
    }
    {
        FlightControllerConfig bad{};
        bad.faults.delayOutgoingOneFrame = true;
        FlightController fc(bad);
        const RectF card{ 36.0f, 50.5f, 383.0f, 267.5f };
        const RectF stage{ 640.0f, 120.0f, 2240.0f, 1320.0f };
        fc.startTransition(1, 0.0, { makeIncomingSpec(101, 1, card, stage) }, { makeOutgoingSpec(102, 2, stage, card) });
        fc.tick(6.25, 1);
        FlightTrackSnapshot sOut{};
        fc.snapshotTrack(102, sOut);
        check(std::fabs(sOut.rect.left - stage.left) < 1e-4f, "CEX3: delayed outgoing stays frozen on first frame");
    }
    {
        FlightControllerConfig bad{};
        bad.faults.dropVelocityOnRetarget = true;
        FlightController fc(bad);
        const RectF card{ 36.0f, 50.5f, 383.0f, 267.5f };
        const RectF stage{ 640.0f, 120.0f, 2240.0f, 1320.0f };
        fc.startTransition(1, 0.0, { makeIncomingSpec(101, 1, card, stage) }, {});
        fc.tick(100.0, 1);
        FlightTrackSnapshot b{};
        fc.snapshotTrack(101, b);
        fc.startTransition(2, 100.0, {}, { makeOutgoingSpec(101, 1, stage, card) });
        FlightTrackSnapshot a{};
        fc.snapshotTrack(101, a);
        check(std::fabs(a.vx - b.vx) > 100.0f, "CEX4: dropped velocity creates >100 px/s discontinuity");
    }
    {
        FlightControllerConfig bad{};
        bad.faults.keepShadowAtT1 = true;
        FlightController fc(bad);
        const RectF card{ 36.0f, 50.5f, 383.0f, 267.5f };
        const RectF stage{ 640.0f, 120.0f, 2240.0f, 1320.0f };
        fc.startTransition(1, 0.0, { makeIncomingSpec(101, 1, card, stage) }, {});
        fc.tick(430.0, 10);
        fc.markIncomingRestored(101, 1, 10);
        FlightTrackSnapshot s{};
        fc.snapshotTrack(101, s);
        check(!s.shadowSuppressed, "CEX5: kept custom shadow at T1 flagged cleanly");
    }
    {
        FlightControllerConfig bad{};
        bad.faults.earlyDropBeforeTwoFlushes = true;
        FlightController fc(bad);
        const RectF card{ 36.0f, 50.5f, 383.0f, 267.5f };
        const RectF stage{ 640.0f, 120.0f, 2240.0f, 1320.0f };
        fc.startTransition(1, 0.0, { makeIncomingSpec(101, 1, card, stage) }, {});
        fc.tick(430.0, 10);
        fc.markIncomingRestored(101, 1, 10);
        check(!fc.tick(438.0, 11).handoffReadyToDrop.empty(), "CEX6: early drop at flush +1 detected");
    }
    {
        FlightControllerConfig bad{};
        bad.faults.landingOffsetPx = 2.0f;
        FlightController fc(bad);
        const RectF card{ 36.0f, 50.5f, 383.0f, 267.5f };
        const RectF stage{ 640.0f, 120.0f, 2240.0f, 1320.0f };
        fc.startTransition(1, 0.0, { makeIncomingSpec(101, 1, card, stage) }, {});
        fc.tick(430.0, 10);
        FlightTrackSnapshot s{};
        fc.snapshotTrack(101, s);
        check(std::fabs(s.rect.left - stage.left) >= 1.99f, "CEX7: 2 px landing offset detected");
    }
    {
        FlightControllerConfig bad{};
        bad.faults.doubleBlendTranslucentAtT1 = true;
        FlightController fc(bad);
        const RectF card{ 36.0f, 50.5f, 383.0f, 267.5f };
        const RectF stage{ 640.0f, 120.0f, 2240.0f, 1320.0f };
        fc.startTransition(1, 0.0, { makeIncomingSpec(101, 1, card, stage, true, false, false) }, {});
        fc.tick(430.0, 10);
        fc.markIncomingRestored(101, 1, 10);
        check(!fc.buildRenderList().empty(), "CEX8: double-blended translucent quad at T1 detected");
    }
}

void testOutgoingStripTrackingContinuity() {
    std::printf("--- Test 7: outgoing flight smoothly tracks live strip slide/tilt ---\n");
    FlightController fc;
    const RectF card{ 36.0f, 50.5f, 383.0f, 267.5f };
    const RectF stage{ 640.0f, 120.0f, 2240.0f, 1320.0f };
    FlightWindowSpec outSpec = makeOutgoingSpec(301, 31, stage, card);
    outSpec.destTilt = 0.0f;
    outSpec.destSlideX = 0.0f;
    fc.startTransition(1, 0.0, {}, { outSpec });
    fc.tick(180.0, 1);

    FlightTrackSnapshot before{};
    fc.snapshotTrack(301, before);
    fc.retargetOutgoingStripMotion(180.0, 1.0f, -120.0f, true);
    FlightTrackSnapshot immediate{};
    fc.snapshotTrack(301, immediate);
    check(std::fabs(immediate.tilt - before.tilt) < 1e-4f,
        "retargetOutgoingStripMotion preserves C0 tilt continuity");

    const auto evEnd = fc.tick(435.0, 10);
    check(evEnd.outgoingLanded.size() == 1 && evEnd.outgoingLanded[0].groupId == 31 && !fc.active(),
        "retargeted outgoing settles at updated strip state without extending deadline");
}

void testReducedMotionRetargetAndAnimatorFiniteGuard() {
    std::printf("--- Test 8: reducedMotion mid-flight retarget & Animator NaN guard ---\n");
    FlightControllerConfig cfg{};
    cfg.reducedMotion = true;
    FlightController fc(cfg);
    const RectF card{ 36.0f, 50.5f, 383.0f, 267.5f };
    const RectF stage{ 640.0f, 120.0f, 2240.0f, 1320.0f };
    FlightWindowSpec s1 = makeIncomingSpec(401, 41, card, stage);
    s1.destTilt = 1.0f;
    s1.destSlideX = -88.0f;
    s1.destPivotOffsetX = 42.0f;
    fc.startTransition(1, 0.0, { s1 }, {});
    fc.tick(60.0, 1);

    FlightWindowSpec s2 = makeOutgoingSpec(401, 41, stage, card);
    s2.destTilt = 1.0f;
    s2.destSlideX = -96.0f;
    s2.destPivotOffsetX = 36.0f;
    fc.startTransition(2, 60.0, {}, { s2 });
    fc.tick(120.0, 2);

    FlightTrackSnapshot snap{};
    fc.snapshotTrack(401, snap);
    check(std::fabs(snap.tilt) < 1e-5f,
        "reducedMotion retarget suppresses target tilt even during mid-flight reversal");
    const auto rList = fc.buildRenderList();
    check(rList.size() == 1 && std::fabs(rList[0].slideX) < 1e-5f && std::fabs(rList[0].pivotOffsetX) < 1e-5f,
        "reducedMotion retarget suppresses target slideX and pivotOffsetX");

    AnimatedScalar sc(25.0f);
    sc.animateTo(std::numeric_limits<float>::quiet_NaN(), 100.0, motion::MotionSpec{ 200.0f, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f });
    sc.animateTo(std::numeric_limits<float>::infinity(), 100.0, motion::MotionSpec{ 200.0f, { 0.42f, 0.0f, 0.58f, 1.0f }, false, 1.0f });
    check(!sc.isActive() && std::fabs(sc.value() - 25.0f) < 1e-5f,
        "AnimatedScalar ignores NaN/Inf targets cleanly");
}

} // namespace

int main() {
    testLaunchCurveAndRates();
    testRenderOrderAndSameFrameFirstFrame();
    testContinuityInterruptAndReversal();
    testReversalRightEdgePassesVerifyAnalyzer();
    testTailHandoffTwoFlushesAndTranslucent();
    testStowAndAnomalies();
    testCounterexamplesFailAsExpected();
    testOutgoingStripTrackingContinuity();
    testReducedMotionRetargetAndAnimatorFiniteGuard();
    std::printf("\nphase4 flight unit tests PASS=%d FAIL=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
