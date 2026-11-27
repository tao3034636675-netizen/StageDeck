#pragma once

#include "common/LayoutTokens.h"
#include "common/MotionTokens.h"
#include "common/Types.h"
#include "core/Animator.h"

#include <cstdint>
#include <vector>

namespace stagedeck::core {

enum class FlightRole : uint8_t {
    Incoming = 0,
    Outgoing,
    Stowing,
};

enum class FlightTrackStage : uint8_t {
    Flying = 0,
    WaitingHandoffFlushes,
};

struct FlightFaultInjection {
    bool linearCurve = false;
    float durationScale = 1.0f;
    bool delayOutgoingOneFrame = false;
    bool dropVelocityOnRetarget = false;
    bool keepShadowAtT1 = false;
    bool earlyDropBeforeTwoFlushes = false;
    float landingOffsetPx = 0.0f;
    bool doubleBlendTranslucentAtT1 = false;
};

struct FlightControllerConfig {
    motion::MotionSpec launchSpec = motion::kDefaultMotion.launch;
    float speedMultiplier = motion::kDefaultMotion.speedMultiplier;
    layout::LayoutTokens layout = layout::kDefaultLayout;
    bool reducedMotion = false;
    FlightFaultInjection faults{};
};

struct FlightWindowSpec {
    WindowId hwnd = 0;
    GroupId groupId = 0;
    int layerIndex = 0;   // 0 .. layerCount - 1 (bottom -> top)
    int layerCount = 1;
    bool isTopOfGroup = true;
    bool isTranslucent = false; // LWA (<255 or colorkey) or ULW
    bool isUlw = false;
    bool isMaximized = false;
    bool hasDwmShadow = true;
    bool activateOnLand = true;
    float contentOpacity = 1.0f;
    bool hasColorKey = false;
    uint32_t colorKeyRgb = 0; // COLORREF (0x00BBGGRR)

    RectF startRect{};
    RectF destRect{};
    float startTilt = 0.0f;
    float destTilt = 0.0f;
    float startRadius = 0.0f;
    float destRadius = 0.0f;
    float startSlideX = 0.0f;
    float destSlideX = 0.0f;
    float startPivotOffsetX = 0.0f;
    float destPivotOffsetX = 0.0f;
};

struct FlightRenderItem {
    WindowId hwnd = 0;
    GroupId groupId = 0;
    int layerIndex = 0;
    int layerCount = 1;
    FlightRole role = FlightRole::Outgoing;
    FlightTrackStage stage = FlightTrackStage::Flying;
    uint64_t transactionId = 0;

    RectF rect{};
    float tilt = 0.0f;
    float radius = 0.0f;
    float slideX = 0.0f;
    float pivotOffsetX = 0.0f;
    float opacity = 1.0f;
    float contentOpacity = 1.0f;
    bool hasColorKey = false;
    uint32_t colorKeyRgb = 0;

    bool hasDwmShadow = true;
    bool activateOnLand = true;
    bool shadowSuppressed = false;
    float shadowRamp = 0.0f; // 0 = card shadow, 1 = Win11 active/inactive DWM shadow
};

struct FlightHandoffRequest {
    WindowId hwnd = 0;
    GroupId groupId = 0;
    uint64_t transactionId = 0;
    bool isTranslucent = false;
    bool isUlw = false;
    bool activateOnLand = true;
};

struct FlightLandedGroup {
    GroupId groupId = 0;
    FlightRole role = FlightRole::Outgoing;
    uint64_t transactionId = 0;
    std::vector<WindowId> hwnds;
};

struct FlightTickEvents {
    bool visualChanged = false;
    std::vector<FlightLandedGroup> outgoingLanded;
    std::vector<FlightHandoffRequest> incomingReadyToRestore;
    std::vector<FlightHandoffRequest> handoffReadyToDrop;
};

struct FlightTrackSnapshot {
    WindowId hwnd = 0;
    GroupId groupId = 0;
    FlightRole role = FlightRole::Outgoing;
    FlightTrackStage stage = FlightTrackStage::Flying;
    uint64_t transactionId = 0;
    RectF rect{};
    float vx = 0.0f;
    float vy = 0.0f;
    float vw = 0.0f;
    float vh = 0.0f;
    float tilt = 0.0f;
    float vtilt = 0.0f;
    float radius = 0.0f;
    float vradius = 0.0f;
    bool shadowSuppressed = false;
    bool omitQuadAtT1 = false;
    double startTimeMs = 0.0;
    double durationMs = 0.0;
};

// Pure C++20 Phase 4 launch/swap/stow flight & 2-DwmFlush handoff state machine (zero Win32 dependencies).
class FlightController {
public:
    explicit FlightController(FlightControllerConfig config = {});

    void setConfig(const FlightControllerConfig& config);
    const FlightControllerConfig& config() const noexcept { return config_; }

    // Starts a new transition sharing one QPC start timestamp between incoming and outgoing tracks.
    // Any window already tracked preserves its exact current position and velocity (C0+C1 continuity).
    void startTransition(
        uint64_t transactionId,
        double nowMs,
        const std::vector<FlightWindowSpec>& incoming,
        const std::vector<FlightWindowSpec>& outgoing);

    // Flies the stage group back into the strip slot without bringing any new window onto stage.
    void startStow(
        uint64_t transactionId,
        double nowMs,
        const std::vector<FlightWindowSpec>& stowing);

    // Advances animations and tail-handoff flush tracking to (nowMs, currentDwmFlushCount).
    FlightTickEvents tick(double nowMs, uint64_t currentDwmFlushCount);

    // Called by StageDeckApp right after WindowMover::restoreWindow succeeds for a landed incoming window.
    // Ignores stale transactions cleanly. Sets T1 shadow suppression (opaque) or atomic quad omission (translucent).
    bool markIncomingRestored(WindowId hwnd, uint64_t transactionId, uint64_t currentDwmFlushCount);

    // Updates destination rects for an active outgoing/stowing group (for example, when another strip slot reflows).
    void retargetGroup(
        GroupId groupId,
        uint64_t transactionId,
        double nowMs,
        FlightRole newRole,
        const std::vector<FlightWindowSpec>& specs);

    // Smoothly adapts flying outgoing/stowing tracks if the strip tilts or slides while they fly back.
    void retargetOutgoingStripMotion(
        double nowMs,
        float stripTilt,
        float stripSlideX,
        bool stripVisible);

    bool removeWindow(WindowId hwnd);
    bool removeGroup(GroupId groupId);
    void cancelTransaction(uint64_t transactionId);
    void clear();

    bool active() const noexcept { return !tracks_.empty(); }
    bool isAnimating() const noexcept;
    size_t trackCount() const noexcept { return tracks_.size(); }
    bool isWindowTracked(WindowId hwnd) const noexcept;
    bool isWindowWaitingHandoff(WindowId hwnd) const noexcept;
    bool isGroupTracked(GroupId groupId) const noexcept;
    uint64_t latestTransactionId() const noexcept { return latestTransactionId_; }

    // Builds render items sorted strictly back-to-front (Outgoing/Stowing -> Incoming, bottom -> top layer).
    // Excludes tracks whose quad is omitted at T1 for translucent single-blend handoff.
    std::vector<FlightRenderItem> buildRenderList() const;

    // Inspection helper for deterministic unit tests (C0/C1 continuity, timing, handoff flags).
    bool snapshotTrack(WindowId hwnd, FlightTrackSnapshot& out) const noexcept;
    std::vector<WindowId> trackedWindowsForRole(FlightRole role) const;

private:
    struct Track {
        FlightWindowSpec spec{};
        FlightRole role = FlightRole::Outgoing;
        FlightTrackStage stage = FlightTrackStage::Flying;
        uint64_t transactionId = 0;

        double startTimeMs = 0.0;
        double durationMs = 430.0;
        bool hasStartedMotion = false;
        bool restoreRequested = false;
        bool shadowSuppressed = false;
        bool omitQuadAtT1 = false;
        uint64_t handoffStartFlush = 0;

        AnimatedScalar left{ 0.0f };
        AnimatedScalar top{ 0.0f };
        AnimatedScalar width{ 0.0f };
        AnimatedScalar height{ 0.0f };
        AnimatedScalar tilt{ 0.0f };
        AnimatedScalar radius{ 0.0f };
        AnimatedScalar slideX{ 0.0f };
        AnimatedScalar pivotOffsetX{ 0.0f };
        AnimatedScalar progress{ 0.0f };
    };

    void upsertTrack(
        const FlightWindowSpec& spec,
        FlightRole role,
        uint64_t transactionId,
        double startMs,
        double advanceNowMs);
    motion::MotionSpec effectiveSpec() const noexcept;

    FlightControllerConfig config_{};
    uint64_t latestTransactionId_ = 0;
    std::vector<Track> tracks_;
};

} // namespace stagedeck::core
