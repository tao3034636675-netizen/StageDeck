#include "common/MotionTokens.h"
#include "core/StripController.h"
#include "phase3_anim_analysis.h"
#include "phase3_anim_measure.h"
#include "phase3_video_writer.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace stagedeck;
using namespace stagedeck::core;
using namespace stagedeck::animtest;

int g_pass = 0;
int g_fail = 0;

void expect(bool ok, const char* name, const std::string& detail = {}) {
    if (ok) ++g_pass;
    else ++g_fail;
    std::printf("[%s] %s%s%s\n", ok ? "PASS" : "FAIL", name, detail.empty() ? "" : " -- ", detail.c_str());
}

std::vector<FrameSample> generateSpecSamples(
    const motion::MotionSpec& spec,
    double startValue,
    double endValue,
    double stepMs,
    double preIdleMs = 20.0,
    double postSettleMs = 40.0) {
    std::vector<FrameSample> out;
    double t = 0.0;
    while (t < preIdleMs) {
        out.push_back({ t, startValue });
        t += stepMs;
    }
    const double t0 = preIdleMs;
    while (t <= t0 + spec.durationMs + postSettleMs) {
        const double u = std::clamp((t - t0) / static_cast<double>(spec.durationMs), 0.0, 1.0);
        const double p = static_cast<double>(spec.sample(static_cast<float>(u)));
        out.push_back({ t, startValue + (endValue - startValue) * p });
        t += stepMs;
    }
    return out;
}

void testValidCurvesAndIntervals() {
    const motion::MotionTokens tok = motion::kDefaultMotion;

    // 1. Valid 60 Hz & 160 Hz curves for slideIn, tilt, slideOut, hover, scroll.
    for (double hz : { 60.0, 160.0 }) {
        const double step = 1000.0 / hz;
        const auto sSlideIn = generateSpecSamples(tok.slideIn, -27.0, 383.0, step);
        const auto rSlideIn = analyzeCurve(sSlideIn, tok.slideIn, -27.0, 383.0, 0.25, hz);
        expect(rSlideIn.verdict == Verdict::Pass,
            hz == 60.0 ? "slideIn 60Hz curve passes" : "slideIn 160Hz curve passes",
            "durErr=" + std::to_string(rSlideIn.durationErrorPct) + "% maxCpErr=" + std::to_string(rSlideIn.maxAbsCheckpointErrMs) + "ms");

        const auto sHover = generateSpecSamples(tok.hover, 347.0, 395.58, step);
        const auto rHover = analyzeCurve(sHover, tok.hover, 347.0, 395.58, 0.03, hz);
        expect(rHover.verdict == Verdict::Pass,
            hz == 60.0 ? "hover 60Hz curve passes" : "hover 160Hz curve passes",
            rHover.reason + " durErr=" + std::to_string(rHover.durationErrorPct) + "% maxCpErr=" + std::to_string(rHover.maxAbsCheckpointErrMs) + "ms");

        const auto sScroll = generateSpecSamples(tok.scroll, 50.5, -256.5, step);
        const auto rScroll = analyzeCurve(sScroll, tok.scroll, 50.5, -256.5, 0.05, hz);
        expect(rScroll.verdict == Verdict::Pass,
            hz == 60.0 ? "scroll 60Hz curve passes" : "scroll 160Hz curve passes",
            rScroll.reason + " durErr=" + std::to_string(rScroll.durationErrorPct) + "% maxCpErr=" + std::to_string(rScroll.maxAbsCheckpointErrMs) + "ms");

        // Segmented leave: tilt (190) + hold (60) + slideOut (183) = 433 ms
        const auto sTilt = generateSpecSamples(tok.tilt, 383.0, 294.266, step, 20.0, 20.0);
        const auto sOut = generateSpecSamples(tok.slideOut, 294.266, -27.0, step, 20.0, 40.0);
        const double tiltEnd = 20.0 + tok.tilt.durationMs;
        std::vector<FrameSample> sOutShifted;
        for (const auto& s : sOut) {
            sOutShifted.push_back({ tiltEnd + tok.leaveHoldDelayMs - 20.0 + s.timestampMs, s.value });
        }
        const auto rLeave = analyzeLeaveSegmented(
            sTilt, 383.0, 294.266, tok.tilt, tok.leaveHoldDelayMs,
            sOutShifted, 294.266, -27.0, tok.slideOut, 0.20, 0.25, hz);
        expect(rLeave.verdict == Verdict::Pass,
            hz == 60.0 ? "leave segmented (190+60+183=433) 60Hz passes" : "leave segmented (190+60+183=433) 160Hz passes",
            "tilt=" + std::to_string(rLeave.tilt.measuredDurationMs) +
            " hold=" + std::to_string(rLeave.holdMeasuredMs) +
            " slideOut=" + std::to_string(rLeave.slideOut.measuredDurationMs) +
            " total=" + std::to_string(rLeave.totalMeasuredMs));
    }

    // 2. Five-run aggregation picks worst run.
    std::vector<CurveAnalysisResult> fiveRuns;
    std::vector<IntervalStats> fiveIntervals;
    for (int i = 0; i < 5; ++i) {
        const auto s = generateSpecSamples(tok.slideIn, -27.0, 383.0, 16.0);
        auto c = analyzeCurve(s, tok.slideIn, -27.0, 383.0, 0.25, 60.0);
        std::vector<double> ts;
        for (const auto& x : s) ts.push_back(x.timestampMs);
        auto iv = analyzeFrameIntervals(ts, 60.0);
        if (i == 3) {
            c.maxAbsCheckpointErrMs = 11.4;
            c.durationErrorPct = 3.2;
            iv.maxIntervalMs = 16.5;
        }
        fiveRuns.push_back(c);
        fiveIntervals.push_back(iv);
    }
    const FiveRunSummary agg = aggregateFiveRuns(fiveRuns, fiveIntervals);
    expect(agg.verdict == Verdict::Pass &&
        std::fabs(agg.worstMaxCheckpointErrMs - 11.4) < 1e-6 &&
        std::fabs(agg.worstAbsDurationErrPct - 3.2) < 1e-6 &&
        std::fabs(agg.worstMaxIntervalMs - 16.5) < 1e-6,
        "aggregateFiveRuns reports worst across 5 runs");
}

void testRealControllerContinuity() {
    // Drive real StripController for mid-flight reversal (slideOut -> slideIn) and mid-flight scroll retarget.
    for (double hz : { 60.0, 160.0 }) {
        const double step = 1000.0 / hz;
        StripControllerConfig cfg{};
        cfg.mode = StripDisplayMode::AutoHide;
        StripController ctrl(cfg);
        ctrl.setDisplayMetrics(2160, 1.5f);
        ctrl.setGroups({ 1, 2, 3, 4, 5, 6, 7, 8, 9 }, 0.0);
        ctrl.revealNow(0.0);
        ctrl.tick(700.0);
        ctrl.onPointerMove(200.0f, 466.0f, 700.0);
        ctrl.tick(950.0);

        constexpr double kTiltMaxRad = 36.0 * (3.14159265358979323846 / 180.0);
        auto projectRightX = [&](const StripController& c) {
            const auto& g = c.slotGeometry();
            const double rad = static_cast<double>(c.tilt()) * kTiltMaxRad;
            const double w = static_cast<double>(g.cardMaxW);
            const double f = 2345.0 / (2345.0 + w * std::sin(rad));
            return static_cast<double>(g.leftPx) + static_cast<double>(c.slideX()) + w * std::cos(rad) * f;
        };

        // Leave to reach SlidingOut, then reverse back inside unhovered zone (checking BOTH left & projected right edge!).
        ctrl.onPointerMove(600.0f, 466.0f, 1000.0);
        double t = 1000.0;
        std::vector<FrameSample> revLeftSamples;
        std::vector<FrameSample> revRightSamples;
        bool reversed = false;
        double revAtMs = 0.0;
        while (t <= 2100.0) {
            ctrl.tick(t);
            if (!reversed && ctrl.state() == StripAnimState::SlidingOut && ctrl.slideX() < -80.0f) {
                ctrl.onPointerMove(200.0f, 10.0f, t);
                reversed = true;
                revAtMs = t;
            }
            if (ctrl.state() == StripAnimState::SlidingOut || reversed) {
                revLeftSamples.push_back({ t, static_cast<double>(ctrl.slotGeometry().leftPx) + static_cast<double>(ctrl.slideX()) });
                revRightSamples.push_back({ t, projectRightX(ctrl) });
            }
            if (reversed && !ctrl.isAnimating()) break;
            t += step;
        }
        ContinuityParams revParams{};
        revParams.allowSignFlip = true;
        const ContinuityAnalysisResult revLeftRes = analyzeContinuity(revLeftSamples, revAtMs, revParams);
        const ContinuityAnalysisResult revRightRes = analyzeContinuity(revRightSamples, revAtMs, revParams);
        expect(reversed && revLeftRes.verdict == Verdict::Pass,
            hz == 60.0 ? "StripController SlidingOut mid-reversal left-edge 60Hz passes C0/C1 continuity"
                       : "StripController SlidingOut mid-reversal left-edge 160Hz passes C0/C1 continuity",
            revLeftRes.reason + " rev=" + std::to_string(reversed ? 1 : 0) + " n=" + std::to_string(revLeftSamples.size()) +
            " maxStep=" + std::to_string(revLeftRes.maxStepValueDelta) + " maxAccel=" + std::to_string(revLeftRes.maxObservedAccelPerSec2));
        expect(reversed && revRightRes.verdict == Verdict::Pass,
            hz == 60.0 ? "StripController SlidingOut mid-reversal right-edge 60Hz passes C0/C1 continuity"
                       : "StripController SlidingOut mid-reversal right-edge 160Hz passes C0/C1 continuity",
            std::string(failKindStr(revRightRes.failKind)) + ": " + revRightRes.reason +
            " maxStep=" + std::to_string(revRightRes.maxStepValueDelta) +
            " maxFlip=" + std::to_string(revRightRes.maxSignFlipJumpPerSec) +
            " maxAccel=" + std::to_string(revRightRes.maxObservedAccelPerSec2));

        // Reversal during ShownTilted 60ms hold (tilt=1 -> ShownFlat)
        StripController holdCtrl(cfg);
        holdCtrl.setDisplayMetrics(2160, 1.5f);
        holdCtrl.setGroups({ 1, 2, 3, 4, 5, 6, 7, 8, 9 }, 0.0);
        holdCtrl.revealNow(0.0);
        holdCtrl.tick(700.0);
        holdCtrl.onPointerMove(900.0f, 1080.0f, 800.0); // enter Tilting (190ms -> ShownTilted at 990ms..1050ms)
        std::vector<FrameSample> holdRevSamples;
        bool holdRev = false;
        double holdRevAtMs = 1020.0;
        for (double ts = 960.0; ts <= 1450.0; ts += step) {
            holdCtrl.tick(ts);
            if (!holdRev && ts >= 1020.0) {
                holdCtrl.onPointerMove(200.0f, 10.0f, ts);
                holdRev = true;
                holdRevAtMs = ts;
            }
            holdRevSamples.push_back({ ts, projectRightX(holdCtrl) });
            if (holdRev && !holdCtrl.isAnimating()) break;
        }
        const ContinuityAnalysisResult holdRevRes = analyzeContinuity(holdRevSamples, holdRevAtMs, revParams);
        expect(holdRev && holdRevRes.verdict == Verdict::Pass,
            hz == 60.0 ? "StripController ShownTilted hold-reversal right-edge 60Hz passes C0/C1 continuity"
                       : "StripController ShownTilted hold-reversal right-edge 160Hz passes C0/C1 continuity",
            std::string(failKindStr(holdRevRes.failKind)) + ": " + holdRevRes.reason +
            " maxStep=" + std::to_string(holdRevRes.maxStepValueDelta) +
            " maxAccel=" + std::to_string(holdRevRes.maxObservedAccelPerSec2));

        // Mid-flight scroll retarget (+1 then +1 at +110ms)
        ctrl.revealNow(2200.0);
        ctrl.tick(2900.0);
        ctrl.onPointerMove(200.0f, 466.0f, 2900.0);
        ctrl.onWheel(1, 3000.0);
        std::vector<FrameSample> scrSamples;
        bool retargeted = false;
        double retAtMs = 3110.0;
        for (double ts = 2980.0; ts <= 3600.0; ts += step) {
            if (!retargeted && ts >= 3110.0) {
                ctrl.onWheel(1, ts);
                retAtMs = ts;
                retargeted = true;
            }
            ctrl.tick(ts);
            scrSamples.push_back({ ts, static_cast<double>(ctrl.scrollPos()) * 307.0 });
        }
        ContinuityParams scrParams{};
        scrParams.allowSignFlip = false;
        // Hermite C1 retarget on bezier(0.49,0.37,0.02,0.99) gently overshoots by a few px near the tail before settling,
        // and the steep scroll curve naturally peaks around ~87,000 px/s^2 (~5000 px/s); bound below discontinuous jumps.
        scrParams.maxSpeedPerSec = 6500.0;
        scrParams.maxAccelPerSec2 = 110000.0;
        scrParams.retargetBackstepTol = 12.0;
        const ContinuityAnalysisResult scrRes = analyzeContinuity(scrSamples, retAtMs, scrParams);
        expect(retargeted && scrRes.verdict == Verdict::Pass,
            hz == 60.0 ? "StripController scroll mid-retarget 60Hz passes C0/C1 continuity" : "StripController scroll mid-retarget 160Hz passes C0/C1 continuity",
            scrRes.reason + " maxStep=" + std::to_string(scrRes.maxStepValueDelta) + " maxAccel=" + std::to_string(scrRes.maxObservedAccelPerSec2));

        // Mid-tilt reversal (Tilting -> reverseToShownFlat at ~85ms, projected right edge X)
        StripController tiltCtrl(cfg);
        tiltCtrl.setDisplayMetrics(2160, 1.5f);
        tiltCtrl.setGroups({ 1, 2, 3, 4, 5, 6, 7, 8, 9 }, 0.0);
        tiltCtrl.revealNow(0.0);
        tiltCtrl.tick(700.0);
        tiltCtrl.onPointerMove(200.0f, 10.0f, 700.0);
        tiltCtrl.tick(750.0);
        tiltCtrl.onPointerMove(900.0f, 1080.0f, 800.0); // enterTilting
        std::vector<FrameSample> tiltRevSamples;
        bool tiltReversed = false;
        double tiltRevAtMs = 885.0;
        for (double ts = 800.0; ts <= 1150.0; ts += step) {
            tiltCtrl.tick(ts);
            if (!tiltReversed && ts >= 885.0) {
                tiltCtrl.onPointerMove(200.0f, 10.0f, ts);
                tiltReversed = true;
                tiltRevAtMs = ts;
            }
            tiltRevSamples.push_back({ ts, projectRightX(tiltCtrl) });
            if (tiltReversed && !tiltCtrl.isAnimating()) break;
        }
        ContinuityParams tiltRevParams{};
        tiltRevParams.allowSignFlip = true;
        const ContinuityAnalysisResult tiltRevRes = analyzeContinuity(tiltRevSamples, tiltRevAtMs, tiltRevParams);
        expect(tiltReversed && tiltRevRes.verdict == Verdict::Pass,
            hz == 60.0 ? "StripController mid-tilt reversal 60Hz passes C0/C1 continuity" : "StripController mid-tilt reversal 160Hz passes C0/C1 continuity",
            tiltRevRes.reason + " maxStep=" + std::to_string(tiltRevRes.maxStepValueDelta) + " maxAccel=" + std::to_string(tiltRevRes.maxObservedAccelPerSec2));
    }
}

void testFromDataAndLeaveSegmented() {
    const motion::MotionTokens tok = motion::kDefaultMotion;
    for (double hz : { 60.0, 160.0 }) {
        const double step = 1000.0 / hz;

        // Data-driven slideIn with one stale pre-reset WGC frame before snapping to -27.734
        auto sSlideIn = generateSpecSamples(tok.slideIn, -27.734, 383.0, step);
        sSlideIn.insert(sSlideIn.begin(), FrameSample{ -step, 11.47 });
        const auto rIn = analyzeCurveFromData(sSlideIn, tok.slideIn, +1.0, 200.0, 0.25, hz);
        expect(rIn.verdict == Verdict::Pass &&
            std::fabs(rIn.measuredStartValue - (-27.734)) < 0.25 &&
            std::fabs(rIn.measuredEndValue - 383.0) < 0.25,
            hz == 60.0 ? "analyzeCurveFromData slideIn 60Hz (with leading stale frame) passes" : "analyzeCurveFromData slideIn 160Hz (with leading stale frame) passes",
            "durErr=" + std::to_string(rIn.durationErrorPct) + "% maxCpErr=" + std::to_string(rIn.maxAbsCheckpointErrMs) + "ms");

        // Data-driven hover (flat-tangent ease-in/out)
        const auto sHover = generateSpecSamples(tok.hover, 347.0, 395.58, step);
        const auto rHov = analyzeCurveFromData(sHover, tok.hover, +1.0, 35.0, 0.20, hz);
        expect(rHov.verdict == Verdict::Pass,
            hz == 60.0 ? "analyzeCurveFromData hover 60Hz passes" : "analyzeCurveFromData hover 160Hz passes",
            "durErr=" + std::to_string(rHov.durationErrorPct) + "% maxCpErr=" + std::to_string(rHov.maxAbsCheckpointErrMs) + "ms");

        // Data-driven segmented leave: tilt (190) + hold (60) + slideOut (183) = 433 ms
        const auto sTilt = generateSpecSamples(tok.tilt, 383.0, 294.266, step, 20.0, 20.0);
        const auto sOutRaw = generateSpecSamples(tok.slideOut, 294.266, -27.734, step, 20.0, 30.0);
        const double tiltEndExp = 20.0 + static_cast<double>(tok.tilt.durationMs);
        const double outShift = tiltEndExp + static_cast<double>(tok.leaveHoldDelayMs) - 20.0;
        std::vector<FrameSample> sOutShifted;
        for (const auto& s : sOutRaw) {
            sOutShifted.push_back({ outShift + s.timestampMs, s.value });
        }
        const auto rLeave = analyzeLeaveSegmentedFromData(
            sTilt, tok.tilt, tok.leaveHoldDelayMs,
            sOutShifted, tok.slideOut, 322.0, 0.40, 0.50, hz, 0.91);
        expect(rLeave.verdict == Verdict::Pass,
            hz == 60.0 ? "analyzeLeaveSegmentedFromData 60Hz (190+60+183=433) passes" : "analyzeLeaveSegmentedFromData 160Hz (190+60+183=433) passes",
            rLeave.reason + " tilt=" + std::to_string(rLeave.tilt.measuredDurationMs) +
            " hold=" + std::to_string(rLeave.holdMeasuredMs) +
            " out=" + std::to_string(rLeave.slideOut.measuredDurationMs));
    }

    // Counterexamples via analyzeCurveFromData / analyzeLeaveSegmentedFromData with exact FailKind
    {
        motion::MotionSpec badDur = tok.slideIn;
        badDur.durationMs *= 1.10f;
        const auto sBadDur = generateSpecSamples(badDur, -27.734, 383.0, 1000.0 / 160.0);
        const auto rBadDur = analyzeCurveFromData(sBadDur, tok.slideIn, +1.0, 200.0, 0.25, 160.0);
        expect(rBadDur.verdict == Verdict::Fail && rBadDur.failKind == FailKind::DurationOutOfRange,
            "Counterexample (fromData): slideIn +10% MUST fail with DurationOutOfRange",
            std::string(failKindStr(rBadDur.failKind)) + ": " + rBadDur.reason);

        motion::MotionSpec badLin{ 640.0f, { 0.0f, 0.0f, 1.0f, 1.0f }, false, 1.0f };
        const auto sLin = generateSpecSamples(badLin, -27.734, 383.0, 1000.0 / 160.0);
        const auto rLin = analyzeCurveFromData(sLin, tok.slideIn, +1.0, 200.0, 0.25, 160.0);
        expect(rLin.verdict == Verdict::Fail && rLin.failKind == FailKind::CheckpointOutOfRange &&
            std::fabs(rLin.durationErrorPct) <= 5.0,
            "Counterexample (fromData): linear curve MUST fail with CheckpointOutOfRange",
            std::string(failKindStr(rLin.failKind)) + " maxCpErr=" + std::to_string(rLin.maxAbsCheckpointErrMs) + "ms");

        const auto sShort = generateSpecSamples(tok.hover, 347.0, 355.0, 1000.0 / 60.0);
        const auto rShort = analyzeCurveFromData(sShort, tok.hover, +1.0, 35.0, 0.20, 60.0);
        expect(rShort.verdict == Verdict::Fail && rShort.failKind == FailKind::TargetNotReached,
            "Counterexample (fromData): travel < minSpan MUST fail with TargetNotReached",
            failKindStr(rShort.failKind));

        const auto sTilt = generateSpecSamples(tok.tilt, 383.0, 294.266, 1000.0 / 60.0, 20.0, 20.0);
        const auto sOutRaw = generateSpecSamples(tok.slideOut, 294.266, -27.734, 1000.0 / 60.0, 20.0, 30.0);
        const double badHoldShift = (20.0 + static_cast<double>(tok.tilt.durationMs)) + 110.0 - 20.0;
        std::vector<FrameSample> sOutBadHold;
        for (const auto& s : sOutRaw) sOutBadHold.push_back({ badHoldShift + s.timestampMs, s.value });
        const auto rBadHold = analyzeLeaveSegmentedFromData(
            sTilt, tok.tilt, tok.leaveHoldDelayMs, sOutBadHold, tok.slideOut, 322.0, 0.40, 0.50, 60.0, 0.91);
        expect(rBadHold.verdict == Verdict::Fail && rBadHold.failKind == FailKind::HoldOutOfRange,
            "Counterexample (fromData): 110ms hold MUST fail with HoldOutOfRange",
            std::string(failKindStr(rBadHold.failKind)) + " hold=" + std::to_string(rBadHold.holdMeasuredMs));
    }
}

void testRequiredFailureCounterexamples() {
    const motion::MotionTokens tok = motion::kDefaultMotion;

    // 1a. Duration wrong by +10% (704 ms instead of 640 ms) and -10% (576 ms), plus hover +10% (231 ms)
    {
        motion::MotionSpec bad = tok.slideIn;
        bad.durationMs *= 1.10f;
        const auto s = generateSpecSamples(bad, -27.0, 383.0, 1000.0 / 60.0);
        const auto r = analyzeCurve(s, tok.slideIn, -27.0, 383.0, 0.25, 60.0);
        expect(r.verdict == Verdict::Fail && r.failKind == FailKind::DurationOutOfRange,
            "Counterexample: slideIn duration +10% (60Hz) MUST fail with DurationOutOfRange",
            std::string(failKindStr(r.failKind)) + ": " + r.reason);
    }
    {
        motion::MotionSpec bad = tok.hover;
        bad.durationMs *= 1.10f;
        const auto s = generateSpecSamples(bad, 347.0, 395.58, 1000.0 / 60.0);
        const auto r = analyzeCurve(s, tok.hover, 347.0, 395.58, 0.03, 60.0);
        expect(r.verdict == Verdict::Fail && r.failKind == FailKind::DurationOutOfRange,
            "Counterexample: hover duration +10% (60Hz) MUST fail with DurationOutOfRange",
            std::string(failKindStr(r.failKind)) + ": " + r.reason);
    }

    // 1b. Duration wrong by -10% (576 ms instead of 640 ms)
    {
        motion::MotionSpec bad = tok.slideIn;
        bad.durationMs *= 0.90f;
        const auto s = generateSpecSamples(bad, -27.0, 383.0, 1000.0 / 60.0);
        const auto r = analyzeCurve(s, tok.slideIn, -27.0, 383.0, 0.25, 60.0);
        expect(r.verdict == Verdict::Fail && r.failKind == FailKind::DurationOutOfRange,
            "Counterexample: slideIn duration -10% (60Hz) MUST fail with DurationOutOfRange",
            std::string(failKindStr(r.failKind)) + ": " + r.reason);
    }

    // 1c. slideOut truncated at screen-exit (p >= 0.91): valid passes, +10% fails with DurationOutOfRange
    {
        auto sValid = generateSpecSamples(tok.slideOut, 294.266, -27.734, 1000.0 / 60.0, 26.0, 0.0);
        while (!sValid.empty() && sValid.back().value < -12.0) sValid.pop_back();
        const auto rValid = analyzeCurve(sValid, tok.slideOut, 294.266, -27.734, 0.25, 60.0, 0.91);
        expect(rValid.verdict == Verdict::Pass, "slideOut offscreen-exit (p>=0.91, 60Hz) passes",
            rValid.reason + " dur=" + std::to_string(rValid.measuredDurationMs));

        motion::MotionSpec badOut = tok.slideOut;
        badOut.durationMs *= 1.10f;
        auto sBad = generateSpecSamples(badOut, 294.266, -27.734, 1000.0 / 60.0, 26.0, 0.0);
        while (!sBad.empty() && sBad.back().value < -12.0) sBad.pop_back();
        const auto rBad = analyzeCurve(sBad, tok.slideOut, 294.266, -27.734, 0.25, 60.0, 0.91);
        expect(rBad.verdict == Verdict::Fail && rBad.failKind == FailKind::DurationOutOfRange,
            "Counterexample: slideOut offscreen-exit +10% MUST fail with DurationOutOfRange",
            std::string(failKindStr(rBad.failKind)) + ": " + rBad.reason);
    }

    // 2. Curve wrong (linear instead of slideIn bezier, same 640 ms duration!)
    {
        motion::MotionSpec bad{ 640.0f, { 0.0f, 0.0f, 1.0f, 1.0f }, false, 1.0f };
        const auto s = generateSpecSamples(bad, -27.0, 383.0, 1000.0 / 160.0);
        const auto r = analyzeCurve(s, tok.slideIn, -27.0, 383.0, 0.25, 160.0);
        expect(r.verdict == Verdict::Fail && r.failKind == FailKind::CheckpointOutOfRange &&
            std::fabs(r.durationErrorPct) <= 5.0,
            "Counterexample: linear curve MUST fail with CheckpointOutOfRange",
            std::string(failKindStr(r.failKind)) + " maxCpErr=" + std::to_string(r.maxAbsCheckpointErrMs) + "ms (" + r.reason + ")");
    }

    // 3. Tilt angle wrong (30 deg instead of 36 deg)
    {
        const double angle30 = 30.0 * (3.14159265358979323846 / 180.0);
        const double wrongRightX = 36.0 + 347.0 * std::cos(angle30) * (2345.0 / (2345.0 + 347.0 * std::sin(angle30)));
        const auto r = analyzeTiltedGeometryFromRightX(wrongRightX, 347.0, 36.0, 2345.0, 36.0, 2.0);
        expect(r.verdict == Verdict::Fail && r.failKind == FailKind::GeometryOutOfRange,
            "Counterexample: tilt angle 30 deg MUST fail with GeometryOutOfRange",
            std::string(failKindStr(r.failKind)) + " errPx=" + std::to_string(r.errorPx) + " impliedDeg=" + std::to_string(r.impliedAngleDeg));
    }

    // 4a. Dropped 1 frame in 60 Hz stream (60 intervals, one missing frame -> 33.33 ms gap)
    {
        std::vector<double> ts;
        for (int i = 0; i <= 60; ++i) {
            if (i == 30) continue; // drop 1 frame!
            ts.push_back(static_cast<double>(i) * (1000.0 / 60.0));
        }
        const auto r = analyzeFrameIntervals(ts, 60.0, 1.0);
        expect(r.verdict == Verdict::Fail && r.droppedFrames >= 1,
            "Counterexample: dropped 1 frame at 60Hz MUST fail",
            "dropped=" + std::to_string(r.droppedFrames) + " maxInterval=" + std::to_string(r.maxIntervalMs));
    }

    // 4b. Dropped 1 frame in 160 Hz stream
    {
        std::vector<double> ts;
        for (int i = 0; i <= 60; ++i) {
            if (i == 25) continue;
            ts.push_back(static_cast<double>(i) * (1000.0 / 160.0));
        }
        const auto r = analyzeFrameIntervals(ts, 160.0, 1.0);
        expect(r.verdict == Verdict::Fail && r.droppedFrames >= 1,
            "Counterexample: dropped 1 frame at 160Hz MUST fail",
            "dropped=" + std::to_string(r.droppedFrames) + " maxInterval=" + std::to_string(r.maxIntervalMs));
    }

    // 5. Instantaneous velocity reversal jump at transition
    {
        std::vector<FrameSample> bad;
        for (int i = 0; i <= 20; ++i) {
            const double t = static_cast<double>(i) * 16.0;
            const double x = (i <= 10) ? (-30.0 * i) : (-300.0 + 30.0 * (i - 10));
            bad.push_back({ t, x });
        }
        const auto r = analyzeContinuity(bad, 160.0, ContinuityParams{});
        expect(r.verdict == Verdict::Fail && r.failKind == FailKind::ContinuityC1,
            "Counterexample: mid-reversal velocity jump MUST fail with ContinuityC1",
            std::string(failKindStr(r.failKind)) + ": " + r.reason);
    }

    // 6a. Mid-retarget backward jump
    {
        std::vector<FrameSample> bad;
        for (int i = 0; i <= 20; ++i) {
            const double t = static_cast<double>(i) * 16.0;
            const double val = (i <= 8) ? (i * 20.0) : (i == 9 ? 10.0 : 10.0 + (i - 9) * 50.0);
            bad.push_back({ t, val });
        }
        ContinuityParams p{};
        p.allowSignFlip = false;
        p.maxSpeedPerSec = 6500.0;
        p.maxAccelPerSec2 = 110000.0;
        const auto r = analyzeContinuity(bad, 130.0, p);
        expect(r.verdict == Verdict::Fail && r.failKind == FailKind::ContinuityC0,
            "Counterexample: mid-retarget backward jump MUST fail with ContinuityC0",
            std::string(failKindStr(r.failKind)) + ": " + r.reason);
    }

    // 6b. Mid-retarget sudden same-sign velocity jump (+600 px/s -> +3500 px/s in 1 frame at transition)
    {
        std::vector<FrameSample> bad;
        double val = 0.0;
        for (int i = 0; i <= 20; ++i) {
            const double t = static_cast<double>(i) * 16.0;
            if (i > 0) val += (i <= 8) ? 9.6 : 56.0; // 600 px/s -> 3500 px/s instant step (accel ~ 181,250 px/s^2)
            bad.push_back({ t, val });
        }
        ContinuityParams p{};
        p.allowSignFlip = false;
        p.maxSpeedPerSec = 6500.0;
        p.maxAccelPerSec2 = 110000.0;
        const auto r = analyzeContinuity(bad, 130.0, p);
        expect(r.verdict == Verdict::Fail && r.failKind == FailKind::ContinuityC1,
            "Counterexample: mid-retarget velocity jump MUST fail with ContinuityC1",
            std::string(failKindStr(r.failKind)) + ": " + r.reason);
    }

    // 7. Insufficient data & non-monotonic timestamps
    {
        const auto rEmpty = analyzeCurve({}, tok.slideIn, -27.0, 383.0);
        const auto rThree = analyzeCurve({ {0, -27}, {16, 0}, {32, 100} }, tok.slideIn, -27.0, 383.0);
        const auto rNoEnd = analyzeCurve({ {0, -27}, {16, -27}, {32, 0}, {48, 80}, {64, 140}, {80, 180} }, tok.slideIn, -27.0, 383.0);
        const auto rBadTs = analyzeFrameIntervals({ 0.0, 16.0, 16.0, 32.0, 48.0 }, 60.0);
        const auto rBadCont = analyzeContinuity({ {0, 0}, {16, 10}, {32, 20} }, 16.0);
        expect(rEmpty.verdict == Verdict::Fail && rEmpty.failKind == FailKind::InsufficientSamples &&
            rThree.verdict == Verdict::Fail && rThree.failKind == FailKind::InsufficientSamples &&
            rNoEnd.verdict == Verdict::Fail && rNoEnd.failKind == FailKind::TargetNotReached &&
            rBadTs.verdict == Verdict::Fail &&
            rBadCont.verdict == Verdict::Fail && rBadCont.failKind == FailKind::InsufficientSamples,
            "Counterexample: insufficient data & non-monotonic timestamps MUST fail with expected FailKind");
    }

    // 8. Low capture frame rate (30 fps perfect curve) MUST be Unverified (never Pass via interpolation!)
    {
        const auto s30 = generateSpecSamples(tok.slideIn, -27.0, 383.0, 1000.0 / 30.0);
        const auto r30 = analyzeCurve(s30, tok.slideIn, -27.0, 383.0, 0.25, 60.0);
        std::vector<double> ts30;
        for (const auto& x : s30) ts30.push_back(x.timestampMs);
        const auto iv30 = analyzeFrameIntervals(ts30, 60.0);
        expect(r30.verdict == Verdict::Unverified && r30.failKind == FailKind::LowCaptureFps && iv30.verdict == Verdict::Unverified,
            "Counterexample: 30 fps capture MUST return Unverified (no interpolation)",
            r30.reason);
    }

    // 9. Zero-redraw idle rests before lastIdle or after firstSettled MUST NOT poison active cadence,
    //    while dropping a frame inside the active motion window IS caught in activeIntervals.
    {
        const double step = 1000.0 / 60.0;
        std::vector<FrameSample> sWithIdle;
        sWithIdle.push_back({ 0.0, -27.0 });
        const double t0 = 400.0;
        sWithIdle.push_back({ t0, -27.0 }); // fresh idle baseline right before motion starts
        for (double t = t0 + step; t <= t0 + tok.slideIn.durationMs + step; t += step) {
            const double u = std::clamp((t - t0) / static_cast<double>(tok.slideIn.durationMs), 0.0, 1.0);
            const double p = static_cast<double>(tok.slideIn.sample(static_cast<float>(u)));
            sWithIdle.push_back({ t, -27.0 + (383.0 - (-27.0)) * p });
        }
        sWithIdle.push_back({ 1500.0, 383.0 }); // long static post-settle frame

        const auto rIdle = analyzeCurve(sWithIdle, tok.slideIn, -27.0, 383.0, 0.25, 60.0);
        expect(rIdle.verdict == Verdict::Pass &&
            rIdle.activeIntervals.droppedFrames == 0 &&
            rIdle.activeIntervals.effectiveFps >= 59.8 &&
            !rIdle.activeTimestampsMs.empty(),
            "Zero-redraw idle pre/post tails do not poison active curve cadence",
            "fps=" + std::to_string(rIdle.activeIntervals.effectiveFps) +
            " maxIv=" + std::to_string(rIdle.activeIntervals.maxIntervalMs) +
            " drops=" + std::to_string(rIdle.activeIntervals.droppedFrames));

        std::vector<FrameSample> sDropActive = sWithIdle;
        // Erase one active frame near the middle of slideIn (~t=700ms)
        const size_t midIdx = sDropActive.size() / 2;
        sDropActive.erase(sDropActive.begin() + static_cast<ptrdiff_t>(midIdx));
        const auto rDrop = analyzeCurve(sDropActive, tok.slideIn, -27.0, 383.0, 0.25, 60.0);
        expect(rDrop.activeIntervals.droppedFrames >= 1 && rDrop.activeIntervals.maxIntervalMs > 28.0,
            "Counterexample: dropped frame inside active window detected in activeIntervals",
            "drops=" + std::to_string(rDrop.activeIntervals.droppedFrames) +
            " maxIv=" + std::to_string(rDrop.activeIntervals.maxIntervalMs));
    }

    // 10. Non-first interval > 16.7 ms classification at 160 Hz (only first interval index 0 may exceed 16.7 ms)
    {
        std::vector<double> tsFirstOnly{ 0.0, 18.75 };
        for (int i = 1; i <= 20; ++i) tsFirstOnly.push_back(18.75 + static_cast<double>(i) * 6.25);
        const IntervalStats ivFirst = analyzeFrameIntervals(tsFirstOnly, 60.0, 1.0);
        expect(ivFirst.intervalsOver16_7ms == 1 && ivFirst.nonFirstIntervalsOver16_7ms == 0 &&
            ivFirst.over16_7Entries.size() == 1 && ivFirst.over16_7Entries[0].isFirst &&
            ivFirst.over16_7Entries[0].intervalIndex == 0,
            "160Hz interval >16.7ms only on intervalIdx=0 sets nonFirstIntervalsOver16_7ms=0");

        std::vector<double> tsNonFirst;
        double cur = 0.0;
        for (int i = 0; i <= 20; ++i) {
            tsNonFirst.push_back(cur);
            cur += (i == 10) ? 18.75 : 6.25;
        }
        const IntervalStats ivBad = analyzeFrameIntervals(tsNonFirst, 60.0, 1.0);
        expect(ivBad.intervalsOver16_7ms == 1 && ivBad.nonFirstIntervalsOver16_7ms == 1 &&
            ivBad.over16_7Entries.size() == 1 && !ivBad.over16_7Entries[0].isFirst &&
            ivBad.over16_7Entries[0].intervalIndex == 10,
            "Counterexample: >16.7ms on non-first intervalIdx=10 sets nonFirstIntervalsOver16_7ms=1");
    }
}

bool loadBgraBmp(const std::filesystem::path& path, uint32_t& outW, uint32_t& outH, std::vector<uint8_t>& outBgra) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    uint8_t hdr[54]{};
    f.read(reinterpret_cast<char*>(hdr), 54);
    if (!f || hdr[0] != 'B' || hdr[1] != 'M') return false;
    uint32_t dataOff = 0;
    int32_t w = 0, hSigned = 0;
    uint16_t bpp = 0;
    std::memcpy(&dataOff, hdr + 10, 4);
    std::memcpy(&w, hdr + 18, 4);
    std::memcpy(&hSigned, hdr + 22, 4);
    std::memcpy(&bpp, hdr + 28, 2);
    if (w <= 0 || hSigned == 0 || bpp != 32 || dataOff < 54) return false;
    outW = static_cast<uint32_t>(w);
    outH = static_cast<uint32_t>(hSigned < 0 ? -hSigned : hSigned);
    const size_t rowBytes = static_cast<size_t>(outW) * 4;
    outBgra.resize(rowBytes * outH);
    f.seekg(static_cast<std::streamoff>(dataOff), std::ios::beg);
    if (!f) return false;
    if (hSigned < 0) {
        f.read(reinterpret_cast<char*>(outBgra.data()), static_cast<std::streamsize>(outBgra.size()));
    } else {
        for (uint32_t y = 0; y < outH; ++y) {
            uint8_t* dst = outBgra.data() + static_cast<size_t>(outH - 1 - y) * rowBytes;
            f.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(rowBytes));
        }
    }
    return static_cast<bool>(f);
}

std::filesystem::path findRepoRootFromExe() {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    std::filesystem::path dir = std::filesystem::path(buf).parent_path();
    for (int i = 0; i < 6 && !dir.empty(); ++i) {
        if (std::filesystem::exists(dir / L"evidence" / L"phase4_gate" / L"step2_desktop_20261123_090940")) {
            return dir;
        }
        dir = dir.parent_path();
    }
    return {};
}

void testPixelMeasurementFunctions() {
    // 1. Static Phase 2 desktop BMP verification (live cards A=255 -> exact left=36, right=383, width=347).
    //    When running in a clean/open-source checkout without archived evidence BMPs, synthesize an equivalent
    //    2160p live-card BGRA frame so the pixel measurement algorithms stay 100% exercised.
    const std::filesystem::path repoRoot = findRepoRootFromExe();
    const std::filesystem::path phase2Bmp =
        repoRoot / L"evidence" / L"phase4_gate" / L"step2_desktop_20261123_090940" / L"phase2" / L"phase2_grid_7slots_4layers.bmp";
    uint32_t bmpW = 0, bmpH = 0;
    std::vector<uint8_t> bmpBgra;
    bool loadedBmp = !repoRoot.empty() && loadBgraBmp(phase2Bmp, bmpW, bmpH, bmpBgra);
    bool usedSyntheticBmp = false;
    if (!loadedBmp || bmpW < 400 || bmpH != 2160) {
        bmpW = 456;
        bmpH = 2160;
        bmpBgra.assign(static_cast<size_t>(bmpW) * bmpH * 4, 0);
        auto paintLiveCard = [&](int yCenter) {
            for (int y = std::max(0, yCenter - 108); y < std::min(static_cast<int>(bmpH), yCenter + 109); ++y) {
                for (int x = 36; x < 383; ++x) {
                    const size_t idx = (static_cast<size_t>(y) * bmpW + static_cast<size_t>(x)) * 4;
                    bmpBgra[idx + 0] = 240;
                    bmpBgra[idx + 1] = 240;
                    bmpBgra[idx + 2] = 240;
                    bmpBgra[idx + 3] = 255;
                }
            }
        };
        paintLiveCard(159);
        paintLiveCard(466);
        paintLiveCard(1080);
        loadedBmp = true;
        usedSyntheticBmp = true;
    }
    expect(loadedBmp && bmpW >= 400 && bmpH == 2160,
        usedSyntheticBmp ? "Synthesized equivalent 2160p Phase 2 live-card buffer"
                         : "Loaded static Phase 2 desktop BMP (phase2_grid_7slots_4layers.bmp)",
        std::to_string(bmpW) + "x" + std::to_string(bmpH));
    if (loadedBmp && bmpW >= 400 && bmpH == 2160) {
        for (int y : { 159, 466, 1080 }) {
            uint8_t maxA = 0;
            const double rx = measureRightEdgeBand(bmpBgra.data(), bmpW, bmpH, bmpW * 4, y, Rgb{ 255, 255, 255, 255, true }, maxA);
            const double wid = measureWidthBand(bmpBgra.data(), bmpW, bmpH, bmpW * 4, y, Rgb{ 255, 255, 255, 255, true });
            const double lx = rx - wid;
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(3) << "y=" << y << " left=" << lx << " right=" << rx << " width=" << wid;
            expect(std::fabs(rx - 383.0) <= 0.05 && std::fabs(wid - 347.0) <= 0.05 && std::fabs(lx - 36.0) <= 0.05,
                ("Static Phase 2 BMP card bounds y=" + std::to_string(y) + " (left=36 right=383 w=347)").c_str(),
                oss.str());
        }
    }

    // 2. Synthetic premultiplied placeholder card (alpha=224, RGB=(22,25,29)) + centered 0xF6C125 icon:
    //    must eliminate the old -7.563 px bias EVEN when fallbackRgb is set to the yellow icon color!
    constexpr uint32_t kW = 456;
    constexpr uint32_t kH = 2160;
    std::vector<uint8_t> frame(static_cast<size_t>(kW) * kH * 4, 0);
    auto fillRect = [&](int x0, int y0, int x1, int y1, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        for (int y = std::max(0, y0); y < std::min(static_cast<int>(kH), y1); ++y) {
            for (int x = std::max(0, x0); x < std::min(static_cast<int>(kW), x1); ++x) {
                const size_t idx = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4;
                frame[idx + 0] = b;
                frame[idx + 1] = g;
                frame[idx + 2] = r;
                frame[idx + 3] = a;
            }
        }
    };
    // Slot 0 card [36..383) x [51..268) + centered yellow icon [180..238) x [130..188)
    fillRect(36, 51, 383, 268, 22, 25, 29, 224);
    fillRect(180, 130, 238, 188, 246, 193, 37, 255);
    // Slot 3 card [36..383) x [972..1189) + distinct cyan icon [180..238) x [1051..1109)
    fillRect(36, 972, 383, 1189, 22, 25, 29, 224);
    fillRect(180, 1051, 238, 1109, 40, 200, 255, 255);

    uint8_t maxA = 0;
    const Rgb wrongYellowFallback{ 246, 193, 37, 255, true };
    const double rxPh = measureRightEdgeBand(frame.data(), kW, kH, kW * 4, 159, wrongYellowFallback, maxA);
    const double wPh = measureWidthBand(frame.data(), kW, kH, kW * 4, 1080, wrongYellowFallback);
    std::ostringstream ossPh;
    ossPh << std::fixed << std::setprecision(3) << "rightX=" << rxPh << " width=" << wPh;
    expect(std::fabs(rxPh - 383.0) <= 0.05 && std::fabs(wPh - 347.0) <= 0.05,
        "Placeholder alpha=224 card eliminates -7.563px bias (right=383.000 width=347.000)",
        ossPh.str());

    // 3. Unique icon tracking on Slot 3 MUST track y=1051.000 without locking onto Slot 0 (y=130)
    double topY = 0.0;
    const bool gotTop = measureSlotTopY(frame.data(), kW, kH, kW * 4, Rgb{ 40, 200, 255, 255, true }, 180, 237, topY);
    expect(gotTop && std::fabs(topY - 1051.0) <= 0.05,
        "measureSlotTopY unique Slot 3 icon recovers 1051.000 (ignores Slot 0)",
        "topY=" + std::to_string(topY));
}

int runOfflineCsvAnalysis(const std::filesystem::path& csvPath, int targetRun) {
    std::ifstream in(csvPath);
    if (!in) {
        std::printf("[OFFLINE] FAIL: cannot open CSV %s\n", csvPath.string().c_str());
        return 1;
    }

    struct CsvRow {
        double ts = 0.0;
        double rx = 0.0;
        double width = 0.0;
        double s3y = 0.0;
        int alpha = 0;
    };
    std::map<std::string, std::vector<CsvRow>> phases;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.rfind("run,", 0) == 0) continue;
        std::stringstream ss(line);
        std::string cRun, cPhase, cTs, cRx, cW, cS3y, cAlpha;
        if (!std::getline(ss, cRun, ',') ||
            !std::getline(ss, cPhase, ',') ||
            !std::getline(ss, cTs, ',') ||
            !std::getline(ss, cRx, ',') ||
            !std::getline(ss, cW, ',') ||
            !std::getline(ss, cS3y, ',') ||
            !std::getline(ss, cAlpha, ',')) {
            continue;
        }
        if (std::stoi(cRun) != targetRun) continue;
        CsvRow r{};
        r.ts = std::stod(cTs);
        r.rx = std::stod(cRx);
        r.width = std::stod(cW);
        r.s3y = std::stod(cS3y);
        r.alpha = std::stoi(cAlpha);
        phases[cPhase].push_back(r);
    }

    const motion::MotionTokens tok = motion::kDefaultMotion;
    auto printCurve = [](const char* label, const CurveAnalysisResult& r) {
        std::printf("[OFFLINE] %s: verdict=%s failKind=%s (%s)\n",
            label, verdictStr(r.verdict), failKindStr(r.failKind), r.reason.c_str());
        std::printf("  startFit=%+.2f ms (n=%d) start=%.3f end=%.3f dur=%.2f/%.2f ms (err=%+.2f%%) maxCpErr=%.2f ms fps=%.2f avgIv=%.2f ms maxIv=%.2f ms over16.7=%d\n",
            r.startFitOffsetMs, r.startFitSamples, r.measuredStartValue, r.measuredEndValue, r.measuredDurationMs, r.expectedDurationMs,
            r.durationErrorPct, r.maxAbsCheckpointErrMs, r.effectiveFps, r.avgIntervalMs, r.maxIntervalMs, r.intervalsOver16_7ms);
        std::printf("  checkpoints: ");
        for (size_t i = 0; i < 5; ++i) {
            std::printf("%d%%[exp=%.2f meas=%.2f err=%+.2fms]%s",
                static_cast<int>(std::lround(r.checkpoints[i] * 100.0)),
                r.expectedTimeMs[i], r.measuredTimeMs[i], r.errorMs[i],
                (i < 4) ? " | " : "\n");
        }
    };

    std::printf("=== Offline CSV Analysis (run=%d file=%s) ===\n", targetRun, csvPath.string().c_str());

    if (const auto it = phases.find("slideIn"); it != phases.end()) {
        std::vector<FrameSample> s;
        for (const auto& x : it->second) s.push_back({ x.ts, x.rx });
        printCurve("slideIn (right_x_1080, known start -15)", analyzeCurveFromData(slideInFromVisible(s, -15.0), tok.slideIn, +1.0, 300.0, 0.35, 60.0));
    }
    if (const auto it = phases.find("hover"); it != phases.end()) {
        std::vector<FrameSample> s;
        for (const auto& x : it->second) s.push_back({ x.ts, x.width });
        printCurve("hover (width_466)", analyzeCurveFromData(s, tok.hover, +1.0, 35.0, 0.20, 60.0));
    }
    if (const auto it = phases.find("scroll"); it != phases.end()) {
        std::vector<FrameSample> sRaw;
        for (const auto& x : it->second) sRaw.push_back({ x.ts, x.s3y });
        printCurve("scroll RAW Run1 CSV (slot3_top_y with old shared-icon Slot0->Slot1 jump)",
            analyzeCurveFromData(sRaw, tok.scroll, -1.0, 200.0, 0.25, 60.0));
        // Secondary diagnostic: slice starting from the post-switch Slot1 peak in Run1 CSV (excluding pre-switch Slot0 rows)
        size_t peakIdx = 0;
        for (size_t i = 1; i < sRaw.size(); ++i) {
            if (sRaw[i].value > sRaw[peakIdx].value) peakIdx = i;
        }
        if (peakIdx + 5 < sRaw.size()) {
            std::vector<FrameSample> sPost(sRaw.begin() + static_cast<ptrdiff_t>(peakIdx), sRaw.end());
            printCurve("scroll NOTE (post-Slot1-jump segment only)",
                analyzeCurveFromData(sPost, tok.scroll, -1.0, 200.0, 0.25, 60.0));
        }
    }
    if (const auto it = phases.find("leave"); it != phases.end()) {
        std::vector<FrameSample> pts;
        for (const auto& x : it->second) pts.push_back({ x.ts, x.rx });
        size_t gapIdx = 0;
        if (!pts.empty()) {
            const double startVal = pts[0].value;
            for (size_t i = 3; i < pts.size(); ++i) {
                if (pts[i].timestampMs - pts[i - 1].timestampMs >= 25.0 && pts[i - 1].value < startVal - 40.0) {
                    gapIdx = i;
                    break;
                }
            }
        }
        std::vector<FrameSample> tiltSeg, outSeg;
        if (gapIdx > 2 && gapIdx < pts.size()) {
            tiltSeg.assign(pts.begin(), pts.begin() + static_cast<ptrdiff_t>(gapIdx));
            outSeg.assign(pts.begin() + static_cast<ptrdiff_t>(gapIdx), pts.end());
        }
        tiltSeg = linearizeTiltRightX(tiltSeg, 347.0, 36.0, 2345.0, 36.0);
        const double span = std::ceil(36.0 + 347.0 * std::cos(36.0 * 3.14159265358979323846 / 180.0) *
            (2345.0 / (2345.0 + 347.0 * std::sin(36.0 * 3.14159265358979323846 / 180.0))) + 15.0);
        const auto rLeave = analyzeLeaveSegmentedFromData(
            tiltSeg, tok.tilt, tok.leaveHoldDelayMs, outSeg, tok.slideOut, span, 0.40, 0.50, 60.0, 0.91);
        printCurve("leave-tilt (right_x_1080)", rLeave.tilt);
        printCurve("leave-slideOut (right_x_1080)", rLeave.slideOut);
        std::printf("[OFFLINE] leave segmented: verdict=%s failKind=%s (%s) hold=%.2f/60.00ms total=%.2f/433.00ms (err=%+.2f%%)\n",
            verdictStr(rLeave.verdict), failKindStr(rLeave.failKind), rLeave.reason.c_str(),
            rLeave.holdMeasuredMs, rLeave.totalMeasuredMs, rLeave.totalErrorPct);
    }
    if (const auto it = phases.find("midReversal"); it != phases.end()) {
        std::vector<FrameSample> pts;
        for (const auto& x : it->second) pts.push_back({ x.ts, x.rx });
        const double transMs = pts.empty() ? 0.0 : (pts.front().timestampMs + 60.0);
        ContinuityParams p{};
        p.allowSignFlip = true;
        const auto r = analyzeContinuity(pts, transMs, p);
        std::printf("[OFFLINE] midReversal (right_x_1080): verdict=%s failKind=%s (%s) maxStep=%.2fpx maxAccel=%.1f px/s^2\n",
            verdictStr(r.verdict), failKindStr(r.failKind), r.reason.c_str(), r.maxStepValueDelta, r.maxObservedAccelPerSec2);
    }
    if (const auto it = phases.find("midRetarget"); it != phases.end()) {
        std::vector<FrameSample> pts;
        for (const auto& x : it->second) pts.push_back({ x.ts, x.s3y });
        const double transMs = pts.empty() ? 0.0 : (pts.front().timestampMs + 110.0);
        ContinuityParams p{};
        p.allowSignFlip = false;
        p.maxSpeedPerSec = 6500.0;
        p.maxAccelPerSec2 = 110000.0;
        p.retargetBackstepTol = 12.0;
        const auto r = analyzeContinuity(pts, transMs, p);
        std::printf("[OFFLINE] midRetarget RAW Run1 CSV (slot3_top_y): verdict=%s failKind=%s (%s) maxStep=%.2fpx maxAccel=%.1f px/s^2\n",
            verdictStr(r.verdict), failKindStr(r.failKind), r.reason.c_str(), r.maxStepValueDelta, r.maxObservedAccelPerSec2);
    }
    return 0;
}

void testMp4WriterSelfCheck() {
    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);
    const std::filesystem::path mp4Path = std::filesystem::path(tmpDir) / L"stagedeck_mf_selftest.mp4";
    std::error_code ec;
    std::filesystem::remove(mp4Path, ec);

    constexpr uint32_t kW = 520;
    constexpr uint32_t kH = 2160;
    std::vector<uint8_t> frame(static_cast<size_t>(kW) * kH * 4, 0);
    for (uint32_t y = 100; y < 300; ++y) {
        for (uint32_t x = 36; x < 383; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4;
            frame[idx + 0] = 217;
            frame[idx + 1] = 166;
            frame[idx + 2] = 73;
            frame[idx + 3] = 255;
        }
    }

    Mp4VideoWriter writer;
    std::string err;
    bool ok = writer.open(mp4Path, kW, kH, 60, err);
    if (ok) {
        for (int i = 0; i < 30; ++i) {
            if (!writer.writePremultipliedFrame(frame.data(), kW * 4, i * 16.667, 16.667, err)) {
                ok = false;
                break;
            }
        }
        if (!writer.finalize()) ok = false;
    }
    const auto sz = std::filesystem::exists(mp4Path, ec) ? std::filesystem::file_size(mp4Path, ec) : 0;
    std::filesystem::remove(mp4Path, ec);
    expect(ok && sz > 1024, "Media Foundation IMFSinkWriter H.264 520x2160 self-check",
        ok ? ("bytes=" + std::to_string(sz)) : err);
}

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--offline-csv") == 0 && i + 1 < argc) {
            const std::filesystem::path csvPath = argv[i + 1];
            int targetRun = 1;
            if (i + 3 < argc && std::strcmp(argv[i + 2], "--run") == 0) {
                targetRun = std::stoi(argv[i + 3]);
            }
            return runOfflineCsvAnalysis(csvPath, targetRun);
        }
    }

    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    testValidCurvesAndIntervals();
    testRealControllerContinuity();
    testFromDataAndLeaveSegmented();
    testRequiredFailureCounterexamples();
    testPixelMeasurementFunctions();
    testMp4WriterSelfCheck();
    if (SUCCEEDED(hrCo)) CoUninitialize();
    std::printf("phase3 anim unit tests PASS=%d FAIL=%d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
