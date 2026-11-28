#pragma once

#include "window/RecoveryJournal.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

namespace stagedeck::app {

// Value-only transaction state. All window effects belong to StageDeckApp.
class PendingHandoff {
public:
    bool begin(const win::WindowJournalEntry& entry, uint64_t transaction,
        int64_t now, int64_t frequency, uint32_t eventTick, double timeoutSec = 1.0) {
        if (entry_ || entry.hwnd == 0 || entry.pid == 0 || entry.threadId == 0 ||
            entry.processCreateTime == 0 || entry.className.empty() || transaction == 0 ||
            now < 0 || frequency <= 0) return false;
        const double clampedSec = (std::isfinite(timeoutSec) && timeoutSec > 1.0)
            ? std::min(timeoutSec, 10.0) : 1.0;
        const int64_t timeoutTicks = (clampedSec <= 1.0)
            ? frequency
            : std::max<int64_t>(frequency, static_cast<int64_t>(std::llround(static_cast<double>(frequency) * clampedSec)));
        if (now > std::numeric_limits<int64_t>::max() - timeoutTicks) return false;
        entry_ = entry;
        transaction_ = transaction;
        deadline_ = now + timeoutTicks;
        eventTick_ = eventTick;
        fgBefore_ = 0;
        phase_ = Phase::Registered;
        observed_ = false;
        return true;
    }

    bool confirm(bool requested, uint64_t foreground, int64_t now, uint64_t fgBefore = 0) {
        if (!entry_ || !requested || expired(now)) {
            if (phase_ == Phase::AwaitingConfirm) phase_ = Phase::Registered;
            return false;
        }
        if (foreground == entry_->hwnd) {
            phase_ = Phase::Confirmed;
            return true;
        }
        if (phase_ == Phase::Registered &&
            (foreground == 0 || (fgBefore != 0 && foreground == fgBefore))) {
            phase_ = Phase::AwaitingConfirm;
            fgBefore_ = fgBefore;
            return true;
        }
        if (phase_ == Phase::AwaitingConfirm &&
            (foreground == 0 || (fgBefore_ != 0 && foreground == fgBefore_))) {
            return true;
        }
        if (phase_ == Phase::AwaitingConfirm) phase_ = Phase::Registered;
        return false;
    }

    bool allows(uint64_t hwnd, uint64_t transaction, bool sameIdentity, int64_t now) const {
        return entry_ && (phase_ == Phase::Confirmed || phase_ == Phase::AwaitingConfirm) &&
            hwnd == entry_->hwnd && transaction == transaction_ && sameIdentity && !expired(now);
    }

    // Every subsequent or nonmatching raw event takes the normal restoration path.
    bool observe(uint64_t hwnd, uint32_t eventTick, int64_t now) {
        if (!entry_ || (phase_ != Phase::Confirmed && phase_ != Phase::AwaitingConfirm) ||
            observed_ || hwnd != entry_->hwnd ||
            static_cast<int32_t>(eventTick - eventTick_) < 0 || expired(now)) {
            if (phase_ == Phase::AwaitingConfirm) phase_ = Phase::Registered;
            return false;
        }
        observed_ = true;
        phase_ = Phase::Confirmed;
        return true;
    }

    bool expired(int64_t now) const { return entry_ && now >= deadline_; }
    bool observed() const { return observed_; }
    bool awaitingConfirm() const { return phase_ == Phase::AwaitingConfirm; }
    bool confirmed() const { return phase_ == Phase::Confirmed; }
    bool active() const { return entry_.has_value(); }
    int64_t deadline() const { return deadline_; }
    uint64_t transaction() const { return transaction_; }
    uint64_t fgBefore() const { return fgBefore_; }
    const win::WindowJournalEntry* target() const { return entry_ ? &*entry_ : nullptr; }

    std::optional<win::WindowJournalEntry> clear() {
        auto old = std::move(entry_);
        entry_.reset();
        phase_ = Phase::Idle;
        observed_ = false;
        fgBefore_ = 0;
        transaction_ = 0;
        deadline_ = 0;
        eventTick_ = 0;
        return old;
    }

private:
    enum class Phase { Idle, Registered, AwaitingConfirm, Confirmed };

    std::optional<win::WindowJournalEntry> entry_;
    uint64_t transaction_ = 0;
    int64_t deadline_ = 0;
    uint32_t eventTick_ = 0;
    uint64_t fgBefore_ = 0;
    Phase phase_ = Phase::Idle;
    bool observed_ = false;
};

} // namespace stagedeck::app
