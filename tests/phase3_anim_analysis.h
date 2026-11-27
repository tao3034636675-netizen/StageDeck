#pragma once

#include "common/MotionTokens.h"

#include <array>
#include <cstddef>
#include <string>
#include <vector>

namespace stagedeck::animtest {

enum class Verdict {
    Pass = 0,
    Fail,
    Unverified,
};

enum class FailKind {
    None = 0,
    InvalidInput,
    InsufficientSamples,
    NonMonotonicTimestamps,
    LowCaptureFps,
    MissingBaseline,
    TargetNotReached,
    MissingCheckpoint,
    DurationOutOfRange,
    CheckpointOutOfRange,
    HoldOutOfRange,
    GeometryOutOfRange,
    ContinuityC0,
    ContinuityC1,
};

inline const char* verdictStr(Verdict v) noexcept {
    switch (v) {
    case Verdict::Pass: return "PASS";
    case Verdict::Fail: return "FAIL";
    case Verdict::Unverified: return "未验证";
    }
    return "?";
}

inline const char* failKindStr(FailKind k) noexcept {
    switch (k) {
    case FailKind::None: return "None";
    case FailKind::InvalidInput: return "InvalidInput";
    case FailKind::InsufficientSamples: return "InsufficientSamples";
    case FailKind::NonMonotonicTimestamps: return "NonMonotonicTimestamps";
    case FailKind::LowCaptureFps: return "LowCaptureFps";
    case FailKind::MissingBaseline: return "MissingBaseline";
    case FailKind::TargetNotReached: return "TargetNotReached";
    case FailKind::MissingCheckpoint: return "MissingCheckpoint";
    case FailKind::DurationOutOfRange: return "DurationOutOfRange";
    case FailKind::CheckpointOutOfRange: return "CheckpointOutOfRange";
    case FailKind::HoldOutOfRange: return "HoldOutOfRange";
    case FailKind::GeometryOutOfRange: return "GeometryOutOfRange";
    case FailKind::ContinuityC0: return "ContinuityC0";
    case FailKind::ContinuityC1: return "ContinuityC1";
    }
    return "?";
}

struct FrameSample {
    double timestampMs = 0.0;
    double value = 0.0;
};

struct Over16_7Entry {
    size_t intervalIndex = 0;
    double intervalMs = 0.0;
    bool isFirst = false;
};

struct IntervalStats {
    Verdict verdict = Verdict::Fail;
    std::string reason;
    size_t frameCount = 0;
    double spanMs = 0.0;
    double effectiveFps = 0.0;
    double minIntervalMs = 0.0;
    double medianIntervalMs = 0.0;
    double avgIntervalMs = 0.0;
    double maxIntervalMs = 0.0;
    int intervalsOver16_7ms = 0;
    int nonFirstIntervalsOver16_7ms = 0;
    std::vector<Over16_7Entry> over16_7Entries;
    int droppedFrames = 0;
    double dropRatePct = 0.0;
};

struct CurveAnalysisResult {
    Verdict verdict = Verdict::Fail;
    FailKind failKind = FailKind::None;
    std::string reason;
    double measuredStartValue = 0.0;
    double measuredEndValue = 0.0;
    double startMs = 0.0;
    double endMs = 0.0;
    double measuredDurationMs = 0.0;
    double expectedDurationMs = 0.0;
    double durationErrorPct = 0.0;
    double effectiveFps = 0.0;
    double avgIntervalMs = 0.0;
    double maxIntervalMs = 0.0;
    int intervalsOver16_7ms = 0;
    int droppedFrames = 0;
    double dropRatePct = 0.0;
    IntervalStats activeIntervals{};
    std::vector<double> activeTimestampsMs;
    std::array<double, 5> checkpoints{ 0.10, 0.25, 0.50, 0.75, 0.90 };
    std::array<double, 5> expectedTimeMs{};
    std::array<double, 5> measuredTimeMs{};
    std::array<double, 5> errorMs{};
    double maxAbsCheckpointErrMs = 0.0;
    // Start and duration come from fitting t = t0 + s * T(p) to all frames between 5% and 95%, so display latency and
    // the unknown sub-frame start do not count as curve error. startFitOffsetMs is how far t0 lies from the observed
    // start (the frames around the first movement); it is bounded by kMaxStartFitOffsetMs.
    double startFitOffsetMs = 0.0;
    int startFitSamples = 0;
    double fitResidualMaxMs = 0.0; // Largest distance of a frame from the fitted t0 + s * T(p).
};

struct LeaveSegmentedResult {
    Verdict verdict = Verdict::Fail;
    FailKind failKind = FailKind::None;
    std::string reason;
    CurveAnalysisResult tilt;
    double holdMeasuredMs = 0.0;
    double holdExpectedMs = 60.0;
    CurveAnalysisResult slideOut;
    double totalMeasuredMs = 0.0;
    double totalExpectedMs = 433.0;
    double totalErrorPct = 0.0;
};

struct ContinuityParams {
    double maxSpeedPerSec = 4500.0;
    double posJumpTol = 12.0;
    double maxAccelPerSec2 = 35000.0;
    double velNoisePerSec = 400.0;
    double maxSignFlipJumpPerSec = 600.0;
    bool allowSignFlip = true;
    double retargetBackstepTol = 2.0;
};

struct ContinuityAnalysisResult {
    Verdict verdict = Verdict::Fail;
    FailKind failKind = FailKind::None;
    std::string reason;
    double effectiveFps = 0.0;
    double maxStepValueDelta = 0.0;
    double maxSignFlipJumpPerSec = 0.0;
    double maxVelDeltaPerSec = 0.0;
    double maxObservedAccelPerSec2 = 0.0;
};

struct TiltGeometryResult {
    Verdict verdict = Verdict::Fail;
    FailKind failKind = FailKind::None;
    std::string reason;
    double measuredRightX = 0.0;
    double expectedRightX = 0.0;
    double errorPx = 0.0;
    double impliedAngleDeg = 0.0;
};

struct FiveRunSummary {
    Verdict verdict = Verdict::Fail;
    size_t runCount = 0;
    double worstMaxCheckpointErrMs = 0.0;
    double worstAbsDurationErrPct = 0.0;
    double worstMaxIntervalMs = 0.0;
    double lowestEffectiveFps = 0.0;
    int totalDroppedFrames = 0;
};

IntervalStats analyzeFrameIntervals(
    const std::vector<double>& timestampsMs,
    double expectedCadenceHz = 60.0,
    double maxDropRatePct = 1.0);

double solveSpecProgressTime(const motion::MotionSpec& spec, double targetProgress);

CurveAnalysisResult analyzeCurve(
    const std::vector<FrameSample>& samples,
    const motion::MotionSpec& spec,
    double startValue,
    double endValue,
    double settleTol = 0.25,
    double expectedCadenceHz = 60.0,
    double minEndProgress = 1.0);

CurveAnalysisResult analyzeCurveFromData(
    const std::vector<FrameSample>& samples,
    const motion::MotionSpec& spec,
    double expectedSign,
    double minSpan,
    double settleTol = 0.25,
    double expectedCadenceHz = 60.0,
    bool offscreenExit = false,
    double knownOffscreenSpan = 0.0,
    double minEndProgress = 0.91);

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
    double settleTolTilt = 0.5,
    double settleTolSlideOut = 0.5,
    double expectedCadenceHz = 60.0,
    double slideOutMinEndProgress = 0.91);

LeaveSegmentedResult analyzeLeaveSegmentedFromData(
    const std::vector<FrameSample>& tiltSamples,
    const motion::MotionSpec& tiltSpec,
    double holdExpectedMs,
    const std::vector<FrameSample>& slideOutSamples,
    const motion::MotionSpec& slideOutSpec,
    double knownSlideOutSpan,
    double settleTolTilt = 0.5,
    double settleTolSlideOut = 0.5,
    double expectedCadenceHz = 60.0,
    double slideOutMinEndProgress = 0.91);

ContinuityAnalysisResult analyzeContinuity(
    const std::vector<FrameSample>& samples,
    double transitionMs,
    const ContinuityParams& params = {});

TiltGeometryResult analyzeTiltedGeometryFromRightX(
    double measuredRightX,
    double cardWidthPx,
    double expectedTiltDeg,
    double perspectiveDistPx,
    double axisX,
    double tolPx = 2.0);

// The right edge of a tilted card moves non-linearly with the angle (shared-camera perspective, section 4.2). Maps each
// right-edge sample to a value that is linear in the tilt progress, on the same pixel scale: flatRightX at 0, the fully
// tilted right edge at tiltDeg.
std::vector<FrameSample> linearizeTiltRightX(
    const std::vector<FrameSample>& samples,
    double cardWidthPx,
    double axisX,
    double perspectiveDistPx,
    double tiltDeg);

// Slide-in starts with the right edge off screen, where it cannot be measured (the old reading of about -27.7 came from
// the shadow and was wrong). Keeps the frames from the first one at or beyond minVisibleX and puts one baseline frame
// with the known start value at the time of the frame before it.
std::vector<FrameSample> slideInFromVisible(
    const std::vector<FrameSample>& samples,
    double knownStartX,
    double minVisibleX = 2.0);

FiveRunSummary aggregateFiveRuns(
    const std::vector<CurveAnalysisResult>& runs,
    const std::vector<IntervalStats>& intervals);

} // namespace stagedeck::animtest
