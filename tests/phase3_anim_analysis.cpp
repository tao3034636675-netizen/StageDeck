#include "phase3_anim_analysis.h"

#include <algorithm>
#include <cmath>

namespace stagedeck::animtest {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kMaxCheckpointErrMs = 16.7;
// Two frames at 160 Hz plus one at 60 Hz: more than this is no latency or sub-frame start any more.
constexpr double kMaxStartFitOffsetMs = 30.0;
// Velocities come from lines fitted over this distance on each side of a frame. Raw second differences of 6.25 ms
// frames turn sub-pixel and sub-millisecond jitter into 1e5 px/s^2.
constexpr double kContinuityFitHalfWindowMs = 20.0;
constexpr double kMaxDurationErrPct = 5.0;
constexpr double kMinCaptureFps = 59.8;
constexpr double kMaxMedianIntervalFor60FpsMs = 17.5;

double computeMedian(std::vector<double> sorted) {
    if (sorted.empty()) return 0.0;
    const size_t n = sorted.size();
    if (n % 2 == 1) return sorted[n / 2];
    return 0.5 * (sorted[n / 2 - 1] + sorted[n / 2]);
}

bool checkMonotonicTimestamps(const std::vector<double>& ts, std::string& outErr) {
    if (ts.size() < 5) {
        outErr = "insufficient samples (< 5)";
        return false;
    }
    for (size_t i = 1; i < ts.size(); ++i) {
        if (!std::isfinite(ts[i]) || ts[i] <= ts[i - 1]) {
            outErr = "non-increasing or invalid timestamp";
            return false;
        }
    }
    return true;
}

} // namespace

IntervalStats analyzeFrameIntervals(
    const std::vector<double>& timestampsMs,
    double expectedCadenceHz,
    double maxDropRatePct) {
    IntervalStats res{};
    res.frameCount = timestampsMs.size();
    if (!checkMonotonicTimestamps(timestampsMs, res.reason)) {
        res.verdict = Verdict::Fail;
        return res;
    }

    std::vector<double> dts;
    dts.reserve(timestampsMs.size() - 1);
    for (size_t i = 1; i < timestampsMs.size(); ++i) {
        const double dt = timestampsMs[i] - timestampsMs[i - 1];
        dts.push_back(dt);
        if (dt > 16.7) {
            ++res.intervalsOver16_7ms;
            const bool isFirst = (i == 1);
            if (!isFirst) ++res.nonFirstIntervalsOver16_7ms;
            res.over16_7Entries.push_back(Over16_7Entry{ i - 1, dt, isFirst });
        }
    }

    std::vector<double> sorted = dts;
    std::sort(sorted.begin(), sorted.end());

    res.spanMs = timestampsMs.back() - timestampsMs.front();
    res.minIntervalMs = sorted.front();
    res.medianIntervalMs = computeMedian(sorted);
    res.maxIntervalMs = sorted.back();
    res.avgIntervalMs = res.spanMs / static_cast<double>(dts.size());
    res.effectiveFps = (res.spanMs > 0.0) ? (static_cast<double>(dts.size()) * 1000.0 / res.spanMs) : 0.0;

    const double nominalMs = 1000.0 / std::max(1.0, expectedCadenceHz);
    const double dropThresholdMs = nominalMs * 1.5;
    for (double dt : dts) {
        if (dt > dropThresholdMs) {
            const int missed = std::max(1, static_cast<int>(std::llround(dt / nominalMs)) - 1);
            res.droppedFrames += missed;
        }
    }
    const double totalSlots = static_cast<double>(dts.size()) + static_cast<double>(res.droppedFrames);
    res.dropRatePct = (totalSlots > 0.0) ? (100.0 * static_cast<double>(res.droppedFrames) / totalSlots) : 0.0;

    if (res.medianIntervalMs > kMaxMedianIntervalFor60FpsMs ||
        (res.droppedFrames == 0 && res.effectiveFps < kMinCaptureFps)) {
        res.verdict = Verdict::Unverified;
        res.reason = "capture frame rate below 60 fps";
        return res;
    }

    if (res.dropRatePct > maxDropRatePct || res.effectiveFps < kMinCaptureFps) {
        res.verdict = Verdict::Fail;
        res.reason = "dropped frames or effective fps below requirement";
        return res;
    }

    res.verdict = Verdict::Pass;
    res.reason = "ok";
    return res;
}

double solveSpecProgressTime(const motion::MotionSpec& spec, double targetProgress) {
    targetProgress = std::clamp(targetProgress, 0.0, 1.0);
    if (targetProgress <= 0.0) return 0.0;
    if (targetProgress >= 1.0) return static_cast<double>(spec.durationMs);
    double lo = 0.0;
    double hi = 1.0;
    for (int i = 0; i < 40; ++i) {
        const double mid = 0.5 * (lo + hi);
        if (static_cast<double>(spec.sample(static_cast<float>(mid))) < targetProgress) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return 0.5 * (lo + hi) * static_cast<double>(spec.durationMs);
}

CurveAnalysisResult analyzeCurve(
    const std::vector<FrameSample>& samples,
    const motion::MotionSpec& spec,
    double startValue,
    double endValue,
    double settleTol,
    double expectedCadenceHz,
    double minEndProgress) {
    CurveAnalysisResult res{};
    res.expectedDurationMs = static_cast<double>(spec.durationMs);
    res.measuredStartValue = startValue;
    res.measuredEndValue = endValue;
    for (size_t i = 0; i < 5; ++i) {
        res.expectedTimeMs[i] = solveSpecProgressTime(spec, res.checkpoints[i]);
    }

    const double totalDelta = endValue - startValue;
    if (std::fabs(totalDelta) <= 1e-4 || spec.durationMs <= 1.0f) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::InvalidInput;
        res.reason = "invalid start/end/spec";
        return res;
    }
    if (samples.size() < 5) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::InsufficientSamples;
        res.reason = "insufficient samples (< 5)";
        return res;
    }

    std::vector<double> ts;
    std::vector<double> prog;
    ts.reserve(samples.size());
    prog.reserve(samples.size());
    for (const auto& s : samples) {
        if (!std::isfinite(s.timestampMs) || !std::isfinite(s.value)) {
            res.verdict = Verdict::Fail;
            res.failKind = FailKind::InvalidInput;
            res.reason = "non-finite sample";
            return res;
        }
        ts.push_back(s.timestampMs);
        prog.push_back((s.value - startValue) / totalDelta);
    }

    if (!checkMonotonicTimestamps(ts, res.reason)) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::NonMonotonicTimestamps;
        return res;
    }

    const double epsFrac = std::clamp(settleTol / std::fabs(totalDelta), 0.0005, 0.01);

    size_t firstMoving = samples.size();
    for (size_t i = 0; i < prog.size(); ++i) {
        if (prog[i] > epsFrac) {
            firstMoving = i;
            break;
        }
    }
    if (firstMoving == 0 || firstMoving >= samples.size()) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::MissingBaseline;
        res.reason = "missing pre-motion baseline or motion never started";
        return res;
    }

    // Confirm motion reaches target and settles there (or reaches minEndProgress when window hides at exit).
    size_t firstSettled = samples.size();
    bool exitedAtEnd = false;
    for (size_t i = firstMoving; i < prog.size(); ++i) {
        if (prog[i] >= 1.0 - epsFrac) {
            bool staysSettled = true;
            for (size_t j = i + 1; j < prog.size(); ++j) {
                if (prog[j] < 1.0 - epsFrac * 2.0) {
                    staysSettled = false;
                    break;
                }
            }
            if (staysSettled) {
                firstSettled = i;
                break;
            }
        }
    }
    if (firstSettled >= samples.size() && minEndProgress < 1.0 && prog.back() >= minEndProgress) {
        firstSettled = samples.size() - 1;
        exitedAtEnd = true;
    }
    if (firstSettled >= samples.size() || firstSettled <= firstMoving) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::TargetNotReached;
        res.reason = "animation did not reach target";
        return res;
    }

    // Analyze capture cadence strictly across the active [lastIdle, firstSettled] animation window
    // so zero-redraw idle rests before or after motion do not inject fake frame gaps.
    const size_t lastIdle = firstMoving - 1;
    const std::vector<double> activeTs(
        ts.begin() + static_cast<ptrdiff_t>(lastIdle),
        ts.begin() + static_cast<ptrdiff_t>(firstSettled + 1));
    const IntervalStats istats = analyzeFrameIntervals(activeTs, expectedCadenceHz, 100.0);
    res.activeIntervals = istats;
    res.activeTimestampsMs = activeTs;
    res.effectiveFps = istats.effectiveFps;
    res.avgIntervalMs = istats.avgIntervalMs;
    res.maxIntervalMs = istats.maxIntervalMs;
    res.intervalsOver16_7ms = istats.intervalsOver16_7ms;
    res.droppedFrames = istats.droppedFrames;
    res.dropRatePct = istats.dropRatePct;
    if (istats.verdict == Verdict::Fail) {
        res.verdict = Verdict::Fail;
        res.failKind = (activeTs.size() < 5) ? FailKind::InsufficientSamples : FailKind::LowCaptureFps;
        res.reason = istats.reason;
        return res;
    }
    if (istats.verdict == Verdict::Unverified) {
        res.verdict = Verdict::Unverified;
        res.failKind = FailKind::LowCaptureFps;
        res.reason = "capture frame rate below 60 fps";
        return res;
    }

    // Estimate startMs / endMs using sub-frame progress. For flat-tangent ease-in/ease-out curves
    // (e.g. hover), allow bracketing into the adjacent active frame (<= 25 ms) if subtle initial/final
    // motion fell inside settleTol.
    const bool prevIdleContinuous = (lastIdle > 0 && (ts[lastIdle] - ts[lastIdle - 1]) <= 25.0);
    const double startMinTs = prevIdleContinuous ? ts[lastIdle - 1] : ts[lastIdle];
    double tStart = 0.5 * (ts[lastIdle] + ts[firstMoving]);
    if (prog[firstMoving] > epsFrac && prog[firstMoving] < 0.5) {
        const double expectedElapsedAtFirst = solveSpecProgressTime(spec, prog[firstMoving]);
        tStart = std::clamp(ts[firstMoving] - expectedElapsedAtFirst, startMinTs, ts[firstMoving]);
    }

    size_t lastMoving = exitedAtEnd ? firstSettled : (firstSettled - 1);
    size_t endBracketRight = firstSettled;
    if (!exitedAtEnd && firstSettled + 1 < prog.size() &&
        (ts[firstSettled + 1] - ts[firstSettled]) <= 25.0 &&
        prog[firstSettled] < 1.0 - epsFrac * 0.1 &&
        prog[firstSettled + 1] > prog[firstSettled] + 1e-5) {
        lastMoving = firstSettled;
        endBracketRight = firstSettled + 1;
    }
    double tEnd = exitedAtEnd ? ts[lastMoving] : 0.5 * (ts[lastMoving] + ts[endBracketRight]);
    if (prog[lastMoving] > 0.5 && prog[lastMoving] < 1.0 - epsFrac * 0.1) {
        const double expectedElapsedAtLast = solveSpecProgressTime(spec, prog[lastMoving]);
        const double expectedRemaining = static_cast<double>(spec.durationMs) - expectedElapsedAtLast;
        if (exitedAtEnd) {
            tEnd = ts[lastMoving] + expectedRemaining;
        } else {
            tEnd = std::clamp(ts[lastMoving] + expectedRemaining, ts[lastMoving], ts[endBracketRight]);
        }
    }

    res.startMs = tStart;
    res.endMs = tEnd;
    res.measuredDurationMs = tEnd - tStart;
    res.durationErrorPct =
        ((res.measuredDurationMs - res.expectedDurationMs) / res.expectedDurationMs) * 100.0;

    // Measure 10/25/50/75/90% crossing timestamps by linear interpolation across the transition window.
    const size_t crossStart = (tStart < ts[lastIdle] && lastIdle > 0) ? (lastIdle - 1) : lastIdle;
    for (size_t c = 0; c < 5; ++c) {
        const double targetP = res.checkpoints[c];
        bool found = false;
        for (size_t i = crossStart; i < endBracketRight; ++i) {
            const double p0 = prog[i];
            const double p1 = prog[i + 1];
            if (p0 <= targetP && p1 >= targetP && p1 > p0 + 1e-9) {
                const double frac = (targetP - p0) / (p1 - p0);
                const double tCross = ts[i] + frac * (ts[i + 1] - ts[i]);
                res.measuredTimeMs[c] = tCross - tStart;
                res.errorMs[c] = res.measuredTimeMs[c] - res.expectedTimeMs[c];
                res.maxAbsCheckpointErrMs = std::max(res.maxAbsCheckpointErrMs, std::fabs(res.errorMs[c]));
                found = true;
                break;
            }
        }
        if (!found) {
            res.verdict = Verdict::Fail;
            res.failKind = FailKind::MissingCheckpoint;
            res.reason = "checkpoint crossing missing";
            return res;
        }
    }

    // Fit t = t0 + s * T(p) over all frames between 5% and 95% (T: the spec's time for progress p). t0 absorbs display
    // latency and the unknown sub-frame start; s * duration is the measured duration; the checkpoints are compared
    // with t0 + T(p), so a wrong duration shows there as well. Falls back to the bracket estimates with too few frames.
    {
        std::vector<double> xs, ys;
        for (size_t i = crossStart; i <= endBracketRight && i < prog.size(); ++i) {
            if (prog[i] >= 0.05 && prog[i] <= 0.95) {
                xs.push_back(solveSpecProgressTime(spec, prog[i]));
                ys.push_back(ts[i]);
            }
        }
        res.startFitSamples = static_cast<int>(xs.size());
        if (xs.size() >= 5) {
            double mx = 0, my = 0;
            for (size_t i = 0; i < xs.size(); ++i) { mx += xs[i]; my += ys[i]; }
            mx /= static_cast<double>(xs.size());
            my /= static_cast<double>(xs.size());
            double sxy = 0, sxx = 0;
            for (size_t i = 0; i < xs.size(); ++i) { sxy += (xs[i] - mx) * (ys[i] - my); sxx += (xs[i] - mx) * (xs[i] - mx); }
            if (sxx > 1e-9) {
                const double scale = sxy / sxx;
                const double t0 = my - scale * mx;
                for (size_t i = 0; i < xs.size(); ++i) {
                    res.fitResidualMaxMs = std::max(res.fitResidualMaxMs, std::fabs(ys[i] - (t0 + scale * xs[i])));
                }
            }
            // With the wrong shape the fitted start and duration mean nothing: keep the bracket estimates then.
            if (sxx > 1e-9 && res.fitResidualMaxMs <= kMaxCheckpointErrMs) {
                const double scale = sxy / sxx;
                const double t0 = my - scale * mx;
                res.startFitOffsetMs = t0 - tStart;
                res.startMs = t0;
                res.endMs = t0 + scale * static_cast<double>(spec.durationMs);
                res.measuredDurationMs = res.endMs - res.startMs;
                res.durationErrorPct = ((res.measuredDurationMs - res.expectedDurationMs) / res.expectedDurationMs) * 100.0;
                res.maxAbsCheckpointErrMs = 0.0;
                for (size_t c = 0; c < 5; ++c) {
                    const double tCross = res.measuredTimeMs[c] + tStart;
                    res.measuredTimeMs[c] = tCross - t0;
                    res.errorMs[c] = res.measuredTimeMs[c] - res.expectedTimeMs[c];
                    res.maxAbsCheckpointErrMs = std::max(res.maxAbsCheckpointErrMs, std::fabs(res.errorMs[c]));
                }
            }
        }
    }

    // A curve of the wrong shape cannot be described by any start and duration: that is a checkpoint error, whatever
    // the fitted duration says.
    if (res.fitResidualMaxMs > kMaxCheckpointErrMs) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::CheckpointOutOfRange;
        res.reason = "curve shape does not match the spec (fit residual exceeds 16.7 ms)";
        return res;
    }
    if (std::fabs(res.startFitOffsetMs) > kMaxStartFitOffsetMs) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::CheckpointOutOfRange;
        res.reason = "fitted start too far from the observed start";
        return res;
    }
    if (std::fabs(res.durationErrorPct) > kMaxDurationErrPct) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::DurationOutOfRange;
        res.reason = "duration error exceeds 5%";
        return res;
    }
    if (res.maxAbsCheckpointErrMs > kMaxCheckpointErrMs) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::CheckpointOutOfRange;
        res.reason = "checkpoint error exceeds 16.7 ms";
        return res;
    }

    res.verdict = Verdict::Pass;
    res.failKind = FailKind::None;
    res.reason = "ok";
    return res;
}

CurveAnalysisResult analyzeCurveFromData(
    const std::vector<FrameSample>& samples,
    const motion::MotionSpec& spec,
    double expectedSign,
    double minSpan,
    double settleTol,
    double expectedCadenceHz,
    bool offscreenExit,
    double knownOffscreenSpan,
    double minEndProgress) {
    CurveAnalysisResult res{};
    res.expectedDurationMs = static_cast<double>(spec.durationMs);
    if (samples.size() < 5) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::InsufficientSamples;
        res.reason = "insufficient samples (< 5)";
        return res;
    }
    for (size_t i = 0; i < samples.size(); ++i) {
        if (!std::isfinite(samples[i].timestampMs) || !std::isfinite(samples[i].value)) {
            res.verdict = Verdict::Fail;
            res.failKind = FailKind::InvalidInput;
            res.reason = "non-finite sample";
            return res;
        }
        if (i > 0 && samples[i].timestampMs <= samples[i - 1].timestampMs) {
            res.verdict = Verdict::Fail;
            res.failKind = FailKind::NonMonotonicTimestamps;
            res.reason = "non-increasing or invalid timestamp";
            return res;
        }
    }
    const double dirSign = (expectedSign >= 0.0) ? 1.0 : -1.0;

    // Discard at most one stale pre-reset WGC frame if the initial jump moves decisively opposite expectedSign
    // (e.g. a lingering prior-visibility frame before slideIn snaps to the offscreen start).
    size_t startIdx = 0;
    if (samples.size() >= 6) {
        const double jump01 = (samples[1].value - samples[0].value) * dirSign;
        if (jump01 < -std::max(settleTol * 4.0, 2.0)) {
            startIdx = 1;
        }
    }
    std::vector<FrameSample> cleaned(samples.begin() + static_cast<ptrdiff_t>(startIdx), samples.end());

    // Measure start value directly from the leading idle plateau.
    double startSum = cleaned[0].value;
    int startCount = 1;
    for (size_t i = 1; i < cleaned.size() && startCount < 4; ++i) {
        if (std::fabs(cleaned[i].value - cleaned[0].value) <= settleTol * 0.5) {
            startSum += cleaned[i].value;
            ++startCount;
        } else {
            break;
        }
    }
    const double startValue = startSum / static_cast<double>(startCount);

    double endValue = 0.0;
    if (offscreenExit) {
        if (knownOffscreenSpan <= 1.0) {
            res.verdict = Verdict::Fail;
            res.failKind = FailKind::InvalidInput;
            res.reason = "invalid knownOffscreenSpan";
            return res;
        }
        endValue = startValue + dirSign * knownOffscreenSpan;
    } else {
        double endSum = cleaned.back().value;
        int endCount = 1;
        for (size_t k = 1; k < cleaned.size() && endCount < 4; ++k) {
            const size_t idx = cleaned.size() - 1 - k;
            if (std::fabs(cleaned[idx].value - cleaned.back().value) <= settleTol * 0.5) {
                endSum += cleaned[idx].value;
                ++endCount;
            } else {
                break;
            }
        }
        endValue = endSum / static_cast<double>(endCount);
        if ((endValue - startValue) * dirSign < minSpan) {
            res.verdict = Verdict::Fail;
            res.failKind = FailKind::TargetNotReached;
            res.measuredStartValue = startValue;
            res.measuredEndValue = endValue;
            res.reason = "measured travel below minimum expected span";
            return res;
        }
    }

    return analyzeCurve(
        cleaned, spec, startValue, endValue, settleTol, expectedCadenceHz,
        offscreenExit ? minEndProgress : 1.0);
}

namespace {

LeaveSegmentedResult finishLeaveSegmented(
    CurveAnalysisResult tiltRes,
    CurveAnalysisResult outRes,
    const motion::MotionSpec& tiltSpec,
    double holdExpectedMs,
    const motion::MotionSpec& slideOutSpec) {
    LeaveSegmentedResult res{};
    res.holdExpectedMs = holdExpectedMs;
    res.totalExpectedMs = static_cast<double>(tiltSpec.durationMs) + holdExpectedMs + static_cast<double>(slideOutSpec.durationMs);
    res.tilt = std::move(tiltRes);
    res.slideOut = std::move(outRes);

    if (res.tilt.verdict == Verdict::Unverified || res.slideOut.verdict == Verdict::Unverified) {
        res.verdict = Verdict::Unverified;
        res.failKind = FailKind::LowCaptureFps;
        res.reason = "capture frame rate below 60 fps";
        return res;
    }
    if (res.tilt.verdict != Verdict::Pass) {
        res.verdict = Verdict::Fail;
        res.failKind = res.tilt.failKind;
        res.reason = "tilt failed: " + res.tilt.reason;
        return res;
    }
    if (res.slideOut.verdict != Verdict::Pass) {
        res.verdict = Verdict::Fail;
        res.failKind = res.slideOut.failKind;
        res.reason = "slideOut failed: " + res.slideOut.reason;
        return res;
    }

    res.holdMeasuredMs = res.slideOut.startMs - res.tilt.endMs;
    res.totalMeasuredMs = res.slideOut.endMs - res.tilt.startMs;
    res.totalErrorPct = ((res.totalMeasuredMs - res.totalExpectedMs) / res.totalExpectedMs) * 100.0;

    if (res.holdMeasuredMs < -1.0 || std::fabs(res.holdMeasuredMs - res.holdExpectedMs) > 25.0) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::HoldOutOfRange;
        res.reason = "hold segment out of range";
        return res;
    }
    if (std::fabs(res.totalErrorPct) > kMaxDurationErrPct) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::DurationOutOfRange;
        res.reason = "total leave duration error exceeds 5%";
        return res;
    }

    res.verdict = Verdict::Pass;
    res.failKind = FailKind::None;
    res.reason = "ok";
    return res;
}

} // namespace

LeaveSegmentedResult analyzeLeaveSegmented(
    const std::vector<FrameSample>& tiltSamples,
    double tiltStartValue,
    double tiltEndValue,
    const motion::MotionSpec& tiltSpec,
    double holdExpectedMs,
    const std::vector<FrameSample>& slideOutSamples,
    double slideOutStartValue,
    double slideOutEndValue,
    const motion::MotionSpec& slideOutSpec,
    double settleTolTilt,
    double settleTolSlideOut,
    double expectedCadenceHz,
    double slideOutMinEndProgress) {
    return finishLeaveSegmented(
        analyzeCurve(tiltSamples, tiltSpec, tiltStartValue, tiltEndValue, settleTolTilt, expectedCadenceHz, 1.0),
        analyzeCurve(slideOutSamples, slideOutSpec, slideOutStartValue, slideOutEndValue, settleTolSlideOut, expectedCadenceHz, slideOutMinEndProgress),
        tiltSpec, holdExpectedMs, slideOutSpec);
}

LeaveSegmentedResult analyzeLeaveSegmentedFromData(
    const std::vector<FrameSample>& tiltSamples,
    const motion::MotionSpec& tiltSpec,
    double holdExpectedMs,
    const std::vector<FrameSample>& slideOutSamples,
    const motion::MotionSpec& slideOutSpec,
    double knownSlideOutSpan,
    double settleTolTilt,
    double settleTolSlideOut,
    double expectedCadenceHz,
    double slideOutMinEndProgress) {
    return finishLeaveSegmented(
        analyzeCurveFromData(tiltSamples, tiltSpec, -1.0, 40.0, settleTolTilt, expectedCadenceHz, false, 0.0, 1.0),
        analyzeCurveFromData(slideOutSamples, slideOutSpec, -1.0, 40.0, settleTolSlideOut, expectedCadenceHz, true, knownSlideOutSpan, slideOutMinEndProgress),
        tiltSpec, holdExpectedMs, slideOutSpec);
}

ContinuityAnalysisResult analyzeContinuity(
    const std::vector<FrameSample>& samples,
    double transitionMs,
    const ContinuityParams& params) {
    ContinuityAnalysisResult res{};
    if (samples.size() < 6) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::InsufficientSamples;
        res.reason = "insufficient samples (< 6)";
        return res;
    }

    std::vector<double> ts;
    ts.reserve(samples.size());
    for (const auto& s : samples) {
        if (!std::isfinite(s.timestampMs) || !std::isfinite(s.value)) {
            res.verdict = Verdict::Fail;
            res.failKind = FailKind::InvalidInput;
            res.reason = "non-finite sample";
            return res;
        }
        ts.push_back(s.timestampMs);
    }

    const IntervalStats istats = analyzeFrameIntervals(ts, 60.0, 100.0);
    if (istats.verdict == Verdict::Fail) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::NonMonotonicTimestamps;
        res.reason = istats.reason;
        return res;
    }
    res.effectiveFps = istats.effectiveFps;
    if (istats.verdict == Verdict::Unverified) {
        res.verdict = Verdict::Unverified;
        res.failKind = FailKind::LowCaptureFps;
        res.reason = "capture frame rate below 60 fps";
        return res;
    }

    int beforeCount = 0;
    int afterCount = 0;
    for (double t : ts) {
        if (t <= transitionMs) ++beforeCount;
        else ++afterCount;
    }
    if (beforeCount < 2 || afterCount < 2) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::InsufficientSamples;
        res.reason = "insufficient samples around transition";
        return res;
    }

    const double overallDelta = samples.back().value - samples.front().value;
    const double overallSign = (overallDelta >= 0.0) ? 1.0 : -1.0;

    std::vector<double> vels;
    std::vector<double> midTimes;
    std::vector<double> dts;
    vels.reserve(samples.size() - 1);
    midTimes.reserve(samples.size() - 1);
    dts.reserve(samples.size() - 1);

    for (size_t i = 1; i < samples.size(); ++i) {
        const double dtMs = samples[i].timestampMs - samples[i - 1].timestampMs;
        const double dtSec = dtMs * 0.001;
        const double dv = samples[i].value - samples[i - 1].value;
        const double absDv = std::fabs(dv);
        res.maxStepValueDelta = std::max(res.maxStepValueDelta, absDv);

        const double maxAllowedStep = params.maxSpeedPerSec * dtSec + params.posJumpTol;
        if (absDv > maxAllowedStep) {
            res.verdict = Verdict::Fail;
            res.failKind = FailKind::ContinuityC0;
            res.reason = "C0 position discontinuity";
            return res;
        }
        if (!params.allowSignFlip && std::fabs(overallDelta) > 1e-4) {
            if (dv * overallSign < -params.retargetBackstepTol) {
                res.verdict = Verdict::Fail;
                res.failKind = FailKind::ContinuityC0;
                res.reason = "C0 retarget reversed/jumped backward";
                return res;
            }
        }

        vels.push_back(dv / dtSec);
        midTimes.push_back(0.5 * (samples[i].timestampMs + samples[i - 1].timestampMs));
        dts.push_back(dtSec);
    }

    // Velocity on each side of every frame from a least-squares line over the frames within W, and the jump between
    // them. A smooth curve changes its velocity by about a * W across a frame; a step of the velocity shows in full.
    // W is 20 ms, or one interval where frames are sparser (two frames per side at 60 Hz, three or four at 160 Hz).
    std::vector<double> sortedDt;
    for (size_t i = 1; i < samples.size(); ++i) sortedDt.push_back(samples[i].timestampMs - samples[i - 1].timestampMs);
    const double halfWindowMs = std::max(kContinuityFitHalfWindowMs, 1.05 * computeMedian(sortedDt));
    const auto sideVelocity = [&](size_t i, int dir, double& vel) -> bool {
        double sx = 0, sy = 0, sxx = 0, sxy = 0;
        int n = 0;
        for (size_t j = 0; j < samples.size(); ++j) {
            const double dtMs = (samples[j].timestampMs - samples[i].timestampMs) * dir;
            if (dtMs < -1e-9 || dtMs > halfWindowMs) continue;
            const double x = (samples[j].timestampMs - samples[i].timestampMs) * 0.001;
            sx += x; sy += samples[j].value; sxx += x * x; sxy += x * samples[j].value;
            ++n;
        }
        const double den = n * sxx - sx * sx;
        if (n < 2 || std::fabs(den) < 1e-15) return false;
        vel = (n * sxy - sx * sy) / den;
        return true;
    };

    const double winStart = transitionMs - 45.0;
    const double winEnd = transitionMs + 90.0;
    const double maxJump = params.maxAccelPerSec2 * (halfWindowMs * 0.001) + params.velNoisePerSec;
    for (size_t i = 0; i < samples.size(); ++i) {
        const double t = samples[i].timestampMs;
        if (t < winStart || t > winEnd) continue;
        double vL = 0.0, vR = 0.0;
        if (!sideVelocity(i, -1, vL) || !sideVelocity(i, +1, vR)) continue;
        const double jump = std::fabs(vR - vL);
        res.maxVelDeltaPerSec = std::max(res.maxVelDeltaPerSec, jump);
        res.maxObservedAccelPerSec2 = std::max(res.maxObservedAccelPerSec2, jump / (halfWindowMs * 0.001));
        if (vL * vR < 0.0 && jump > params.maxSignFlipJumpPerSec) {
            res.maxSignFlipJumpPerSec = std::max(res.maxSignFlipJumpPerSec, jump);
            res.verdict = Verdict::Fail;
            res.failKind = FailKind::ContinuityC1;
            res.reason = "C1 velocity sign-flip jump at transition";
            return res;
        }
        if (jump > maxJump) {
            res.verdict = Verdict::Fail;
            res.failKind = FailKind::ContinuityC1;
            res.reason = "C1 velocity discontinuity exceeds acceleration bound";
            return res;
        }
    }

    res.verdict = Verdict::Pass;
    res.failKind = FailKind::None;
    res.reason = "ok";
    return res;
}

TiltGeometryResult analyzeTiltedGeometryFromRightX(
    double measuredRightX,
    double cardWidthPx,
    double expectedTiltDeg,
    double perspectiveDistPx,
    double axisX,
    double tolPx) {
    TiltGeometryResult res{};
    res.measuredRightX = measuredRightX;
    if (!std::isfinite(measuredRightX) || cardWidthPx <= 1.0 || perspectiveDistPx <= 1.0) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::InvalidInput;
        res.reason = "invalid geometry arguments";
        return res;
    }

    const double expectedRad = expectedTiltDeg * (kPi / 180.0);
    const double fExp = perspectiveDistPx / (perspectiveDistPx + cardWidthPx * std::sin(expectedRad));
    res.expectedRightX = axisX + cardWidthPx * std::cos(expectedRad) * fExp;
    res.errorPx = std::fabs(measuredRightX - res.expectedRightX);

    // Invert x(theta) = axisX + w*cos(theta) * d / (d + w*sin(theta)) via monotonic bisection in [0, 80] deg.
    double lo = 0.0;
    double hi = 80.0;
    for (int i = 0; i < 40; ++i) {
        const double mid = 0.5 * (lo + hi);
        const double rad = mid * (kPi / 180.0);
        const double xMid = axisX + cardWidthPx * std::cos(rad) * (perspectiveDistPx / (perspectiveDistPx + cardWidthPx * std::sin(rad)));
        if (xMid > measuredRightX) lo = mid;
        else hi = mid;
    }
    res.impliedAngleDeg = 0.5 * (lo + hi);

    if (res.errorPx > tolPx) {
        res.verdict = Verdict::Fail;
        res.failKind = FailKind::GeometryOutOfRange;
        res.reason = "tilted right-edge error exceeds tolerance";
        return res;
    }
    res.verdict = Verdict::Pass;
    res.failKind = FailKind::None;
    res.reason = "ok";
    return res;
}

std::vector<FrameSample> linearizeTiltRightX(
    const std::vector<FrameSample>& samples,
    double cardWidthPx,
    double axisX,
    double perspectiveDistPx,
    double tiltDeg) {
    const auto rightAt = [&](double deg) {
        const double rad = deg * (kPi / 180.0);
        return axisX + cardWidthPx * std::cos(rad) * (perspectiveDistPx / (perspectiveDistPx + cardWidthPx * std::sin(rad)));
    };
    const double flat = rightAt(0.0);
    const double tilted = rightAt(tiltDeg);
    std::vector<FrameSample> out;
    out.reserve(samples.size());
    for (const auto& smp : samples) {
        double lo = 0.0, hi = std::max(tiltDeg * 1.5, 1.0);
        for (int k = 0; k < 50; ++k) {
            const double mid = 0.5 * (lo + hi);
            if (rightAt(mid) > smp.value) lo = mid;
            else hi = mid;
        }
        const double deg = (smp.value >= flat) ? 0.0 : 0.5 * (lo + hi);
        out.push_back({ smp.timestampMs, flat - (flat - tilted) * (deg / tiltDeg) });
    }
    return out;
}

std::vector<FrameSample> slideInFromVisible(
    const std::vector<FrameSample>& samples,
    double knownStartX,
    double minVisibleX) {
    size_t k = 0;
    while (k < samples.size() && samples[k].value < minVisibleX) ++k;
    std::vector<FrameSample> out;
    if (k == 0 || k >= samples.size()) return out; // No frame before the visible motion, or no visible motion.
    out.push_back({ samples[k - 1].timestampMs, knownStartX });
    out.insert(out.end(), samples.begin() + static_cast<ptrdiff_t>(k), samples.end());
    return out;
}

FiveRunSummary aggregateFiveRuns(
    const std::vector<CurveAnalysisResult>& runs,
    const std::vector<IntervalStats>& intervals) {
    FiveRunSummary res{};
    res.runCount = runs.size();
    if (runs.size() < 5 || intervals.size() != runs.size()) {
        res.verdict = Verdict::Fail;
        return res;
    }

    bool anyUnverified = false;
    bool anyFail = false;
    res.lowestEffectiveFps = 1e9;
    for (size_t i = 0; i < runs.size(); ++i) {
        res.worstMaxCheckpointErrMs = std::max(res.worstMaxCheckpointErrMs, runs[i].maxAbsCheckpointErrMs);
        res.worstAbsDurationErrPct = std::max(res.worstAbsDurationErrPct, std::fabs(runs[i].durationErrorPct));
        res.worstMaxIntervalMs = std::max(res.worstMaxIntervalMs, intervals[i].maxIntervalMs);
        res.lowestEffectiveFps = std::min(res.lowestEffectiveFps, intervals[i].effectiveFps);
        res.totalDroppedFrames += intervals[i].droppedFrames;

        if (runs[i].verdict == Verdict::Fail || intervals[i].verdict == Verdict::Fail) anyFail = true;
        else if (runs[i].verdict == Verdict::Unverified || intervals[i].verdict == Verdict::Unverified) anyUnverified = true;
    }

    res.verdict = anyFail ? Verdict::Fail : (anyUnverified ? Verdict::Unverified : Verdict::Pass);
    return res;
}

} // namespace stagedeck::animtest
