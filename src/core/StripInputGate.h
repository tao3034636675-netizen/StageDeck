#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace stagedeck::core {

// What the input thread may know about the strip. Written by the UI thread, read by the input thread.
struct StripInputSnapshot {
    int monitorLeft = 0, monitorTop = 0, monitorBottom = 0;                   // Primary monitor, physical pixels.
    int virtualLeft = 0, virtualTop = 0, virtualRight = 0, virtualBottom = 0; // All monitors.
    int zoneRight = 0;         // Last x of the strip zone (hysteresis included), relative to the active edge.
    int edgeRight = 0;         // Last x that counts as the trigger edge, relative to the active edge.
    bool trackMoves = false;   // Any state but Hidden: every pointer move matters.
    bool acceptsWheel = false; // The strip is visible and has something to scroll.
    int scrollTarget = 0, scrollLimit = 0;
    int monitorRight = 0;      // 0 = legacy left-edge unbounded right; > monitorLeft bounds the monitor on right.
    bool rightSide = false;    // True when strip is mounted on the right edge of the monitor.
    bool hotkeyOnly = false;   // True when StripDisplayMode::HotkeyOnly disables edge reveal.
    bool captureDesktopClicks = false; // True when Section 7.5 blank-desktop click stow is enabled.
};

struct StripPointer {
    int x = 0, y = 0; // Relative to the primary monitor; x is StripInputGate::kOutside when the pointer is elsewhere.
    double timeMs = 0.0;
};

// Lock-free hand-over between the thread that owns the mouse hook and the UI thread that owns StripController.
// Why: a low-level mouse hook delays every mouse event of the whole system until it returns, and the UI thread may wait
// seconds for the recovery journal or a hung window. onMove() and onWheel() therefore never lock, allocate or wait.
// One input thread and one UI thread: onMove() and onWheel() belong to the former, everything else to the latter.
class StripInputGate {
public:
    static constexpr int kOutside = 30000;
    static constexpr int kWheelDelta = 120;
    // Wheel steps the UI thread has not handled for this long: it is busy, so the wheel belongs to the window below.
    static constexpr double kBusyMs = 250.0;

    struct WheelResult {
        bool consume = false;
        bool post = false;
    };

    void publish(const StripInputSnapshot& s) noexcept {
        const uint32_t seq = seq_.load(std::memory_order_relaxed);
        seq_.store(seq + 1, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const int v[kFields] = { s.monitorLeft, s.monitorTop, s.monitorBottom, s.virtualLeft, s.virtualTop, s.virtualRight,
            s.virtualBottom, s.zoneRight, s.edgeRight, s.trackMoves ? 1 : 0, s.acceptsWheel ? 1 : 0, s.scrollTarget, s.scrollLimit,
            static_cast<int>(applied_), static_cast<int>(rounds_),
            s.monitorRight, s.rightSide ? 1 : 0, s.hotkeyOnly ? 1 : 0, s.captureDesktopClicks ? 1 : 0 };
        for (int i = 0; i < kFields; ++i) fields_[i].store(v[i], std::memory_order_relaxed);
        seq_.store(seq + 2, std::memory_order_release);
    }

    // Input thread. True: the caller posts one "pointer" message.
    bool onMove(int screenX, int screenY, double timeMs) noexcept {
        refresh(); // An unlucky moment only means deciding with the snapshot before.
        if (!known_) return false;
        int edgeDist = kOutside;
        const StripPointer p = locate(screenX, screenY, timeMs, &edgeDist);
        const bool triggerEdge = !seen_.hotkeyOnly && edgeDist <= seen_.edgeRight;
        const bool interesting = seen_.trackMoves || triggerEdge;
        const bool wanted = interesting || lastInteresting_; // Leaving the edge has to be told as well.
        lastInteresting_ = interesting;
        if (!wanted) return false;
        pointer_.store(pack(p), std::memory_order_release);
        return !pointerPosted_.exchange(true, std::memory_order_acq_rel);
    }

    // Input thread. delta as in WM_MOUSEWHEEL (positive: away from the user, towards earlier groups).
    WheelResult onWheel(int screenX, int screenY, int delta, double timeMs) noexcept {
        if (delta == 0) return {};
        const bool fresh = refresh();
        // What we consumed and the snapshot does not contain yet. Both numbers belong together: the applied steps come with
        // the scroll target they led to.
        const uint32_t mine = accepted_.load(std::memory_order_relaxed);
        const int waiting = static_cast<int>(mine - seenApplied_);
        if (seenRounds_ != lastRounds_) {
            lastRounds_ = seenRounds_;
            oldestWheelMs_ = waiting != 0 ? timeMs : -1.0;
        }
        const bool busy = oldestWheelMs_ >= 0.0 && timeMs - oldestWheelMs_ > kBusyMs;
        const int limit = std::max(0, seen_.scrollLimit);
        const int target = std::clamp(seen_.scrollTarget + waiting, 0, limit);
        const bool room = delta > 0 ? target > 0 : target < limit;
        int edgeDist = kOutside;
        (void)locate(screenX, screenY, timeMs, &edgeDist);
        if (!fresh || busy || !seen_.acceptsWheel || !room || edgeDist > seen_.zoneRight) {
            remainder_ = 0; // Must not be added to a later, unrelated turn of the wheel.
            // A step whose message got lost must not block the wheel for good.
            return { false, waiting != 0 && !wheelPosted_.exchange(true, std::memory_order_acq_rel) };
        }
        if ((remainder_ > 0) != (delta > 0)) remainder_ = 0;
        remainder_ += delta;
        const int room2 = delta > 0 ? target : limit - target;
        const int notches = std::clamp(-(remainder_ / kWheelDelta), -room2, room2);
        remainder_ %= kWheelDelta;
        if (notches == 0) return { true, false };
        if (oldestWheelMs_ < 0.0) oldestWheelMs_ = timeMs;
        accepted_.store(mine + static_cast<uint32_t>(notches), std::memory_order_release);
        return { true, !wheelPosted_.exchange(true, std::memory_order_acq_rel) };
    }

    // UI thread: the answers to the two messages. The flag is cleared first, so whatever comes in later posts again.
    StripPointer takePointer(double nowMs) noexcept {
        pointerPosted_.exchange(false, std::memory_order_acq_rel);
        return unpack(pointer_.load(std::memory_order_acquire), nowMs);
    }
    int wheelToApply() noexcept {
        wheelPosted_.exchange(false, std::memory_order_acq_rel);
        return static_cast<int>(accepted_.load(std::memory_order_acquire) - applied_);
    }
    // After the controller has scrolled; the next publish() tells the input thread.
    void wheelApplied(int notches) noexcept {
        applied_ += static_cast<uint32_t>(notches);
        ++rounds_;
    }

    // The message could not be posted: the next event tries again.
    void pointerPostFailed() noexcept { pointerPosted_.store(false, std::memory_order_release); }
    void wheelPostFailed() noexcept { wheelPosted_.store(false, std::memory_order_release); }

    bool wantsDesktopClicks() noexcept {
        refresh();
        return known_ && seen_.captureDesktopClicks;
    }
    bool recordDesktopClick(int screenX, int screenY) noexcept {
        const uint64_t packed = (static_cast<uint64_t>(static_cast<uint32_t>(screenX)) << 32) |
            static_cast<uint32_t>(screenY);
        desktopClickPt_.store(packed, std::memory_order_release);
        return !desktopClickPosted_.exchange(true, std::memory_order_acq_rel);
    }
    void desktopClickPostFailed() noexcept { desktopClickPosted_.store(false, std::memory_order_release); }
    void takeDesktopClick(int& outScreenX, int& outScreenY) noexcept {
        desktopClickPosted_.exchange(false, std::memory_order_acq_rel);
        const uint64_t packed = desktopClickPt_.load(std::memory_order_acquire);
        outScreenX = static_cast<int>(static_cast<int32_t>(packed >> 32));
        outScreenY = static_cast<int>(static_cast<int32_t>(static_cast<uint32_t>(packed)));
    }

private:
    static constexpr int kFields = 19;
    static constexpr double kTicksPerMs = 10.0;

    StripPointer locate(int screenX, int screenY, double timeMs, int* outEdgeDist = nullptr) const noexcept {
        // The hook reports positions beyond the desktop while the pointer is pushed against its border.
        const int cx = std::clamp(screenX, seen_.virtualLeft, std::max(seen_.virtualLeft, seen_.virtualRight - 1));
        const int cy = std::clamp(screenY, seen_.virtualTop, std::max(seen_.virtualTop, seen_.virtualBottom - 1));
        const bool rightBounded = (seen_.monitorRight > seen_.monitorLeft);
        const bool outsideX = cx < seen_.monitorLeft || (rightBounded && cx >= seen_.monitorRight);
        const bool outside = outsideX || cy < seen_.monitorTop || cy >= seen_.monitorBottom;
        StripPointer p;
        if (outside) {
            p.x = kOutside;
            if (outEdgeDist) *outEdgeDist = kOutside;
        } else {
            p.x = std::min(cx - seen_.monitorLeft, kOutside);
            if (outEdgeDist) {
                *outEdgeDist = (seen_.rightSide && rightBounded)
                    ? std::min((seen_.monitorRight - 1) - cx, kOutside)
                    : p.x;
            }
        }
        p.y = std::clamp(cy - seen_.monitorTop, -kOutside, kOutside);
        p.timeMs = timeMs;
        return p;
    }

    bool refresh() noexcept {
        for (int attempt = 0; attempt < 8; ++attempt) {
            const uint32_t before = seq_.load(std::memory_order_acquire);
            if (before == 0) return false; // Nothing published yet.
            if (before & 1u) continue;
            int v[kFields];
            for (int i = 0; i < kFields; ++i) v[i] = fields_[i].load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq_.load(std::memory_order_relaxed) != before) continue;
            seen_ = { v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9] != 0, v[10] != 0, v[11], v[12],
                v[15], v[16] != 0, v[17] != 0, v[18] != 0 };
            seenApplied_ = static_cast<uint32_t>(v[13]);
            seenRounds_ = static_cast<uint32_t>(v[14]);
            known_ = true;
            return true;
        }
        return false;
    }

    // x and y fit 16 bits. 32 bits of time wrap after five days, so the reader completes them from its own clock.
    static uint64_t pack(const StripPointer& p) noexcept {
        const double safeMs = p.timeMs > 0.0 ? p.timeMs : 0.0;
        const auto t = static_cast<uint32_t>(static_cast<uint64_t>(safeMs * kTicksPerMs));
        return (static_cast<uint64_t>(t) << 32) |
            (static_cast<uint64_t>(static_cast<uint16_t>(static_cast<int16_t>(p.x))) << 16) |
            static_cast<uint16_t>(static_cast<int16_t>(p.y));
    }
    static StripPointer unpack(uint64_t v, double nowMs) noexcept {
        const double safeNow = nowMs > 0.0 ? nowMs : 0.0;
        const auto now = static_cast<uint64_t>(safeNow * kTicksPerMs);
        const auto age = static_cast<int32_t>(static_cast<uint32_t>(now) - static_cast<uint32_t>(v >> 32));
        StripPointer p;
        p.x = static_cast<int16_t>(static_cast<uint16_t>(v >> 16));
        p.y = static_cast<int16_t>(static_cast<uint16_t>(v));
        p.timeMs = static_cast<double>(static_cast<int64_t>(now) - age) / kTicksPerMs;
        return p;
    }

    std::atomic<uint32_t> seq_{ 0 };
    std::atomic<int> fields_[kFields]{};
    std::atomic<uint64_t> pointer_{ 0 };
    std::atomic<bool> pointerPosted_{ false };
    std::atomic<bool> wheelPosted_{ false };
    std::atomic<uint64_t> desktopClickPt_{ 0 };
    std::atomic<bool> desktopClickPosted_{ false };
    std::atomic<uint32_t> accepted_{ 0 }; // Sum of all consumed steps, written by the input thread only.

    // Input thread only.
    StripInputSnapshot seen_{};
    uint32_t seenApplied_ = 0;
    uint32_t seenRounds_ = 0;
    uint32_t lastRounds_ = 0;
    bool known_ = false;
    bool lastInteresting_ = false;
    int remainder_ = 0;
    double oldestWheelMs_ = -1.0;

    // UI thread only.
    uint32_t applied_ = 0;
    uint32_t rounds_ = 0;
};

} // namespace stagedeck::core
