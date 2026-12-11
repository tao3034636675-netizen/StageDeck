#include "window/WindowMover.h"

#include "common/Logger.h"
#include "window/SafeCalls.h"

#include <algorithm>
#include <iterator>
#include <memory>
#include <utility>

namespace stagedeck::win {

namespace {

constexpr DWORD kCallTimeoutMs = 600;
constexpr DWORD kPingTimeoutMs = 300;
constexpr int kOffscreenGapPx = 2000;

HWND toHwnd(uint64_t v) noexcept { return reinterpret_cast<HWND>(static_cast<uintptr_t>(v)); }

bool sameKey(const WindowJournalEntry& a, const WindowJournalEntry& b) noexcept {
    return a.hwnd == b.hwnd && a.pid == b.pid && a.processCreateTime == b.processCreateTime;
}

// Visible windows owned by host, directly or through another owned window.
std::vector<HWND> visibleOwnedWindows(HWND host) {
    struct Ctx {
        HWND host;
        std::vector<HWND> found;
    } ctx{ host, {} };
    EnumWindows([](HWND w, LPARAM lp) -> BOOL {
        auto& c = *reinterpret_cast<Ctx*>(lp);
        if (w == c.host || !IsWindowVisible(w)) return TRUE;
        HWND owner = GetWindow(w, GW_OWNER);
        for (int depth = 0; owner && depth < 16; ++depth) {
            if (owner == c.host) {
                RECT rc{};
                if (GetWindowRect(w, &rc) && rc.right > rc.left && rc.bottom > rc.top) c.found.push_back(w);
                break;
            }
            owner = GetWindow(owner, GW_OWNER);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

RectPx moved(const RectPx& r, int32_t dx, int32_t dy) noexcept {
    return RectPx{ r.left + dx, r.top + dy, r.right + dx, r.bottom + dy };
}

// Writes the extended style / position without ever blocking the caller for longer than kCallTimeoutMs.
safe::CallStatus setExStyleTimed(HWND hwnd, int64_t value, bool& outOk, DWORD& outErr) {
    struct Shared {
        bool ok = false;
        DWORD err = 0;
    };
    const auto sh = std::make_shared<Shared>();
    const auto st = safe::runWithTimeout(hwnd, kCallTimeoutMs, [sh, hwnd, value]() {
        SetLastError(0);
        const LONG_PTR prev = SetWindowLongPtrW(hwnd, GWL_EXSTYLE, static_cast<LONG_PTR>(value));
        sh->err = GetLastError();
        sh->ok = prev != 0 || sh->err == 0;
    });
    if (st == safe::CallStatus::Done) {
        outOk = sh->ok;
        outErr = sh->err;
    }
    return st;
}

safe::CallStatus moveTimed(HWND hwnd, const RectPx& to, bool resize, UINT extraFlags, bool& outOk, DWORD& outErr) {
    struct Shared {
        bool ok = false;
        DWORD err = 0;
    };
    const auto sh = std::make_shared<Shared>();
    const UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | extraFlags | (resize ? 0u : SWP_NOSIZE);
    const auto st = safe::runWithTimeout(hwnd, kCallTimeoutMs, [sh, hwnd, to, flags]() {
        SetLastError(0);
        sh->ok = SetWindowPos(hwnd, nullptr, to.left, to.top, to.width(), to.height(), flags) != FALSE;
        sh->err = GetLastError();
    });
    if (st == safe::CallStatus::Done) {
        outOk = sh->ok;
        outErr = sh->err;
    }
    return st;
}

bool answersPing(HWND hwnd) {
    if (GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId()) return true;
    // SMTO_BLOCK: no message of ours may be handled in the middle of hiding a window.
    DWORD_PTR ignored = 0;
    return SendMessageTimeoutW(hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, kPingTimeoutMs, &ignored) != 0;
}

std::string errText(const char* what, DWORD err) { return std::string(what) + " err=" + std::to_string(err); }

} // namespace

WindowMover::WindowMover(WindowMoverConfig config) {
    setConfig(std::move(config));
}

void WindowMover::setConfig(WindowMoverConfig config) {
    if (config.journalPath.empty()) config.journalPath = getDefaultJournalPath();
    if (!journal_ || journal_->path() != config.journalPath) {
        if (!hidden_.empty()) SD_LOG_WARN("mover", "Journal path changed while %zu windows are hidden", hidden_.size());
        journal_ = std::make_unique<JournalStore>(config.journalPath);
    }
    config_ = std::move(config);
}

void WindowMover::setCrashInjection(CrashInjectionPoint point, CrashCallback onTrigger) {
    crashPoint_ = point;
    crashCallback_ = std::move(onTrigger);
    crashArmed_ = point != CrashInjectionPoint::None && static_cast<bool>(crashCallback_);
}

void WindowMover::maybeTriggerCrash(CrashInjectionPoint pt) {
    if (!crashArmed_ || crashPoint_ != pt) return;
    crashArmed_ = false;
    const auto cb = std::move(crashCallback_);
    cb(pt);
}

bool WindowMover::isKnownLayeredRefused(HWND hwnd, uint32_t pid, uint64_t createTime) const noexcept {
    if (!hwnd || pid == 0 || createTime == 0) return false;
    const auto it = layeredRefused_.find(hwnd);
    return it != layeredRefused_.end() &&
        it->second.pid == pid && it->second.processCreateTime == createTime;
}

bool WindowMover::isKnownLayeredPaintVerified(HWND hwnd, uint32_t pid, uint64_t createTime) const noexcept {
    if (!hwnd || pid == 0 || createTime == 0) return false;
    const auto it = layeredPaintVerified_.find(hwnd);
    return it != layeredPaintVerified_.end() &&
        it->second.pid == pid && it->second.processCreateTime == createTime;
}

HideMethod WindowMover::selectHideMethod(const WindowFlags& flags) noexcept {
    if (flags.elevated || flags.excluded || flags.fullscreenGame || flags.protectedContent || flags.hungSuspected) {
        return HideMethod::None;
    }
    return flags.isUlw ? HideMethod::OffscreenSharedThumb : HideMethod::LayeredTransparent;
}

MoveStatus WindowMover::hideWindow(const WindowItem& item, std::string* outReason) {
    const HWND hwnd = toHwnd(item.hwnd);
    const MoveStatus st = hideSingle(hwnd, item.pid, item.flags, outReason);
    if (st != MoveStatus::Ok) return st;

    // Dialogs and tool windows of the host go with it. Each has its own journal record.
    std::vector<HWND> family;
    if (const auto famIt = ownedHiddenWith_.find(hwnd); famIt != ownedHiddenWith_.end()) {
        family = famIt->second;
    }
    WindowFlags ownedFlags = item.flags;
    ownedFlags.isChromium = false;
    ownedFlags.isUlw = false;
    for (const HWND owned : visibleOwnedWindows(hwnd)) {
        DWORD pid = 0;
        GetWindowThreadProcessId(owned, &pid);
        std::string why;
        const MoveStatus ownedSt = hideSingle(owned, pid, ownedFlags, &why);
        if (ownedSt == MoveStatus::Ok || ownedSt == MoveStatus::RollbackFailed) {
            if (std::find(family.begin(), family.end(), owned) == family.end()) family.push_back(owned);
        } else {
            SD_LOG_WARN("mover", "Owned window 0x%llX not hidden with its host: %s",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(owned)), why.c_str());
        }
    }
    if (family.empty()) ownedHiddenWith_.erase(hwnd);
    else ownedHiddenWith_[hwnd] = std::move(family);
    return st;
}

MoveStatus WindowMover::hideSingle(HWND hwnd, uint32_t expectedPid, const WindowFlags& flags, std::string* outReason) {
    const auto stop = [&](MoveStatus st, std::string why) {
        if (outReason) *outReason = std::move(why);
        return st;
    };
    if (!hwnd || !IsWindow(hwnd)) return stop(MoveStatus::InvalidWindow, "invalid window");
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid != expectedPid) return stop(MoveStatus::InvalidWindow, "pid differs from the expected one");

    const HideMethod wanted = selectHideMethod(flags);
    if (wanted == HideMethod::None) return stop(MoveStatus::Excluded, "excluded by flags (elevated/protected/hung/excluded)");

    if (const auto it = hidden_.find(hwnd); it != hidden_.end()) {
        const auto idCheck = safe::checkIdentity(it->second);
        const auto state = safe::classifyOurState(hwnd, it->second);
        if (idCheck != safe::IdentityCheck::Gone &&
            (safe::hasPendingCall(hwnd) || state == safe::OurState::LayeredFull || state == safe::OurState::Offscreen)) {
            return stop(MoveStatus::Ok, "already hidden");
        }
        // The program showed itself again (what we left on it has to go first), or the handle belongs to someone else.
        const WindowJournalEntry old = it->second;
        bool strippedLayeredAfterHide = false;
        if (idCheck == safe::IdentityCheck::Same &&
            old.hideMethod == HideMethod::LayeredTransparent && !old.wasLayered &&
            state == safe::OurState::LayeredBitsOnly &&
            !config_.applyExStyle && !config_.applyAlphaZero) {
            int64_t exNow = 0;
            if (safe::readExStyle(hwnd, exNow) && !(exNow & WS_EX_LAYERED)) {
                strippedLayeredAfterHide = true;
            }
        }
        const RestoreResult r = restoreEntry(old, kCallTimeoutMs);
        if (!outcomeClearsEntry(r.outcome)) return stop(MoveStatus::RollbackFailed, "earlier hide not undone: " + r.reason);
        journal_->removeIfSame(old);
        hidden_.erase(hwnd);
        if (strippedLayeredAfterHide) {
            layeredPaintVerified_.erase(hwnd);
            if (layeredRefused_.size() > 512) layeredRefused_.clear();
            layeredRefused_[hwnd] = LayeredRefusalKey{ old.pid, old.processCreateTime };
            SD_LOG_INFO("mover", "Window 0x%llX (pid=%u) stripped WS_EX_LAYERED after hide; promoting to OffscreenSharedThumb",
                static_cast<unsigned long long>(old.hwnd), old.pid);
        }
    }

    if (!IsWindowVisible(hwnd)) return stop(MoveStatus::Excluded, "window is not visible");
    if (IsIconic(hwnd)) return stop(MoveStatus::Excluded, "window is minimized");
    {
        // Includes a program's own alpha 0 without TRANSPARENT: such a window is invisible anyway and must stay so.
        COLORREF key = 0;
        BYTE alpha = 255;
        DWORD lwaFlags = 0;
        if (safe::readLayeredAttributes(hwnd, key, alpha, lwaFlags) && (lwaFlags & LWA_ALPHA) && alpha == 0) {
            return stop(MoveStatus::Excluded, "window already has alpha 0");
        }
    }
    DWORD affinity = 0;
    if (GetWindowDisplayAffinity(hwnd, &affinity) && affinity != WDA_NONE) {
        return stop(MoveStatus::Excluded, "window is capture-protected");
    }
    if (IsHungAppWindow(hwnd) || safe::hasPendingCall(hwnd)) return stop(MoveStatus::Excluded, "window is not responding");

    if (config_.dryRun) {
        ++dryRunPlanned_;
        return stop(MoveStatus::DryRunSkipped, "dry-run (no change)");
    }
    if (!config_.canHide || !config_.canHide()) return stop(MoveStatus::NotProtected, "no live watchdog");
    if (!answersPing(hwnd)) return stop(MoveStatus::Excluded, "window is not responding");

    WindowJournalEntry entry{};
    std::string captureReason;
    if (!captureWindowJournalEntry(hwnd, entry, wanted, &captureReason)) {
        return stop(MoveStatus::InvalidWindow, "capture failed: " + captureReason);
    }

    // The live state decides, never the (possibly stale) tracker flag: a ULW window must never see
    // SetLayeredWindowAttributes. Also skip layered hide for windows that previously vetoed WS_EX_LAYERED
    // in WM_STYLECHANGING (e.g. WPF HwndWrapper with AllowsTransparency=False).
    const bool ulw = entry.isUlw();
    const bool useOffscreen = ulw ||
        (!config_.applyExStyle && !config_.applyAlphaZero &&
         isKnownLayeredRefused(hwnd, entry.pid, entry.processCreateTime));
    const bool dock = !useOffscreen && config_.enableChromiumStripDock && flags.isChromium;
    if (useOffscreen) {
        entry.hideMethod = HideMethod::OffscreenSharedThumb;
        entry.appliedBits = 0;
        const int virtualRight = GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN);
        entry.hiddenRect = moved(entry.origRect, virtualRight + kOffscreenGapPx - entry.origRect.left, 0);
    } else {
        entry.hideMethod = HideMethod::LayeredTransparent;
        entry.appliedBits = (WS_EX_LAYERED | WS_EX_TRANSPARENT) & ~entry.exStyle;
        if (dock) entry.hiddenRect = moved(entry.origRect, 0, -entry.origRect.top);
        else if (config_.testShiftAfterStylePx != 0) entry.hiddenRect = moved(entry.origRect, config_.testShiftAfterStylePx, 0);
    }

    // The record is on disk before the window is touched.
    const JournalOp op = journal_->upsert(entry);
    if (op != JournalOp::Ok) {
        return stop(MoveStatus::JournalWriteFailed, "journal write failed (op=" + std::to_string(static_cast<int>(op)) + ")");
    }
    maybeTriggerCrash(CrashInjectionPoint::AfterJournalWriteBeforeStyle);

    // Nothing may have changed while the record was written.
    WindowJournalEntry again{};
    const bool unchanged = captureWindowJournalEntry(hwnd, again, wanted) && IsWindowVisible(hwnd) && !IsIconic(hwnd) &&
        again.pid == entry.pid && again.threadId == entry.threadId && again.className == entry.className &&
        again.processCreateTime == entry.processCreateTime && again.exStyle == entry.exStyle &&
        again.hasLwa == entry.hasLwa && again.lwaAlpha == entry.lwaAlpha && again.lwaFlags == entry.lwaFlags &&
        again.lwaColorKey == entry.lwaColorKey && again.origRect == entry.origRect && again.placement == entry.placement;
    if (!unchanged) {
        journal_->removeIfSame(entry);
        return stop(MoveStatus::Excluded, "window changed while its record was written");
    }
    if (!config_.canHide()) {
        journal_->removeIfSame(entry);
        return stop(MoveStatus::NotProtected, "watchdog went away");
    }

    hidden_[hwnd] = entry;

    // A rescue in another process may have seen the record before the window changed, judged it AlreadyFine and deleted
    // it. So the record is checked again once the window really is hidden. Returns Ok when it is on disk.
    const auto keepRecord = [&](const WindowJournalEntry& e) {
        const JournalReadResult disk = journal_->read();
        if (disk.isIntact() && std::find(disk.entries.begin(), disk.entries.end(), e) != disk.entries.end()) {
            return JournalOp::Ok;
        }
        SD_LOG_WARN("mover", "Record of 0x%llX vanished while hiding; writing it again", static_cast<unsigned long long>(e.hwnd));
        const JournalOp opKeep = journal_->upsert(e);
        if (opKeep != JournalOp::Ok) return opKeep;
        // Or the rescue came after the change and the window is visible again: then this is no successful hide.
        const auto state = safe::classifyOurState(hwnd, e);
        return state == safe::OurState::LayeredFull || state == safe::OurState::Offscreen ? JournalOp::Ok : JournalOp::Changed;
    };
    const auto recordLost = [&](const WindowJournalEntry& e, JournalOp keep) {
        if (outReason) *outReason = "record could not be kept (op=" + std::to_string(static_cast<int>(keep)) + ")";
        return rollback(hwnd, e, MoveStatus::JournalWriteFailed, outReason);
    };

    const auto performOffscreenHide = [&](WindowJournalEntry& e) -> MoveStatus {
        maybeTriggerCrash(CrashInjectionPoint::AfterStyleBeforeMove);
        bool ok = false;
        DWORD err = 0;
        const auto st = moveTimed(hwnd, e.hiddenRect, false, SWP_NOSENDCHANGING, ok, err);
        if (st != safe::CallStatus::Done) return rollback(hwnd, e, MoveStatus::MoveFailed, outReason);
        if (!ok) {
            if (outReason) *outReason = errText("off-screen move failed", err);
            return rollback(hwnd, e, MoveStatus::MoveFailed, outReason);
        }
        RectPx now{};
        if (!safe::readWindowRect(hwnd, now) || safe::intersectsAnyMonitor(now, safe::enumerateMonitors())) {
            if (outReason) *outReason = "window did not stay off-screen";
            return rollback(hwnd, e, MoveStatus::ReadbackMismatchRolledBack, outReason);
        }
        if (!(now == e.hiddenRect)) {
            e.hiddenRect = now;
            hidden_[hwnd] = e;
            if (const JournalOp upd = journal_->upsert(e); upd != JournalOp::Ok) {
                return recordLost(e, upd);
            }
        }
        if (const JournalOp keep = keepRecord(e); keep != JournalOp::Ok) return recordLost(e, keep);
        return stop(MoveStatus::Ok, "hidden off-screen");
    };

    if (useOffscreen) {
        return performOffscreenHide(entry);
    }

    const auto fallbackToOffscreenAfterLayeredVeto = [&](const char* whyTag) -> MoveStatus {
        int64_t exAfter = 0;
        if (!safe::readExStyle(hwnd, exAfter)) {
            if (outReason) *outReason = "extended style unreadable after WS_EX_LAYERED refusal";
            return rollback(hwnd, entry, MoveStatus::StyleApplyFailed, outReason);
        }
        const int64_t stuckBits = exAfter & entry.appliedBits;
        if (stuckBits != 0) {
            bool undoOk = false;
            DWORD undoErr = 0;
            const auto undoSt = setExStyleTimed(hwnd, exAfter & ~stuckBits, undoOk, undoErr);
            int64_t exVerify = 0;
            if (undoSt != safe::CallStatus::Done || !undoOk ||
                !safe::readExStyle(hwnd, exVerify) || (exVerify & stuckBits) != 0) {
                if (outReason) *outReason = "failed clearing partial bits after WS_EX_LAYERED refusal";
                return rollback(hwnd, entry, MoveStatus::StyleApplyFailed, outReason);
            }
        }
        layeredPaintVerified_.erase(hwnd);
        if (layeredRefused_.size() > 512) layeredRefused_.clear();
        layeredRefused_[hwnd] = LayeredRefusalKey{ entry.pid, entry.processCreateTime };

        WindowJournalEntry offEntry = entry;
        offEntry.hideMethod = HideMethod::OffscreenSharedThumb;
        offEntry.appliedBits = 0;
        const int virtualRight = GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN);
        offEntry.hiddenRect = moved(offEntry.origRect, virtualRight + kOffscreenGapPx - offEntry.origRect.left, 0);

        if (const JournalOp op2 = journal_->upsert(offEntry); op2 != JournalOp::Ok) {
            journal_->removeIfSame(entry);
            hidden_.erase(hwnd);
            return stop(MoveStatus::JournalWriteFailed,
                "off-screen fallback journal write failed (op=" + std::to_string(static_cast<int>(op2)) + ")");
        }
        hidden_[hwnd] = offEntry;
        SD_LOG_INFO("mover", "Window 0x%llX (pid=%u) %s; using OffscreenSharedThumb",
            static_cast<unsigned long long>(offEntry.hwnd), offEntry.pid, whyTag);
        return performOffscreenHide(offEntry);
    };

    // LAYERED + TRANSPARENT, then alpha 0.
    int64_t ex = 0;
    if (!safe::readExStyle(hwnd, ex)) {
        if (outReason) *outReason = "extended style unreadable";
        return rollback(hwnd, entry, MoveStatus::StyleApplyFailed, outReason);
    }
    const int64_t newEx = ex | entry.appliedBits;
    if (config_.applyExStyle) {
        if (!config_.applyExStyle(hwnd, newEx)) {
            if (outReason) *outReason = "applying the extended style failed";
            return rollback(hwnd, entry, MoveStatus::StyleApplyFailed, outReason);
        }
    } else {
        bool ok = false;
        DWORD err = 0;
        const auto st = setExStyleTimed(hwnd, newEx, ok, err);
        if (st != safe::CallStatus::Done || !ok) {
            if (outReason) *outReason = errText("applying the extended style failed", err);
            return rollback(hwnd, entry, MoveStatus::StyleApplyFailed, outReason);
        }
        // Detect windows that actively strip WS_EX_LAYERED in WM_STYLECHANGING (e.g. WPF HwndWrapper with
        // AllowsTransparency=False). Cleanly clear any partial bits that stuck (such as WS_EX_TRANSPARENT),
        // cache this window's refusal, and switch atomically to journaled OffscreenSharedThumb hiding.
        if (!config_.applyAlphaZero && !entry.wasLayered) {
            int64_t exAfter = 0;
            if (safe::readExStyle(hwnd, exAfter) && !(exAfter & WS_EX_LAYERED)) {
                return fallbackToOffscreenAfterLayeredVeto("vetoed WS_EX_LAYERED in WM_STYLECHANGING");
            }
        }
    }

    bool alphaOk = false;
    if (config_.applyAlphaZero) {
        alphaOk = config_.applyAlphaZero(hwnd);
    } else {
        // GetLayeredWindowAttributes first, except right after we turned a non-layered window into a layered one.
        COLORREF key = 0;
        BYTE alpha = 255;
        DWORD lwaFlags = 0;
        const bool mayCall = !entry.wasLayered || safe::readLayeredAttributes(hwnd, key, alpha, lwaFlags);
        alphaOk = mayCall && SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA) != FALSE;
    }
    if (!alphaOk) {
        if (outReason) *outReason = "setting alpha 0 failed";
        return rollback(hwnd, entry, MoveStatus::StyleApplyFailed, outReason);
    }
    if (!safe::looksHiddenByUs(hwnd)) {
        if (outReason) *outReason = "style readback mismatch";
        return rollback(hwnd, entry, MoveStatus::ReadbackMismatchRolledBack, outReason);
    }
    // Probe once per window with a tiny 1x1 WM_PAINT so frameworks (e.g. Qt6 FramelessWindowHint /
    // qframelesswindow / qfluentwidgets) that accept WS_EX_LAYERED in SetWindowLongPtrW but strip it on the
    // first backing-store flush are promoted immediately to OffscreenSharedThumb without leaving WS_EX_TRANSPARENT.
    if (!config_.applyExStyle && !config_.applyAlphaZero && !entry.wasLayered &&
        !isKnownLayeredPaintVerified(hwnd, entry.pid, entry.processCreateTime)) {
        const RECT tinyRc{ 0, 0, 1, 1 };
        InvalidateRect(hwnd, &tinyRc, FALSE);
        DWORD_PTR paintIgnored = 0;
        constexpr DWORD kPaintProbeTimeoutMs = 80;
        const bool paintDone = SendMessageTimeoutW(
            hwnd, WM_PAINT, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, kPaintProbeTimeoutMs, &paintIgnored) != 0;
        if (!safe::looksHiddenByUs(hwnd)) {
            int64_t exAfterPaint = 0;
            if (safe::readExStyle(hwnd, exAfterPaint) && !(exAfterPaint & WS_EX_LAYERED)) {
                return fallbackToOffscreenAfterLayeredVeto("stripped WS_EX_LAYERED during WM_PAINT");
            }
            if (outReason) *outReason = "layered alpha lost during WM_PAINT";
            return rollback(hwnd, entry, MoveStatus::ReadbackMismatchRolledBack, outReason);
        }
        if (paintDone) {
            if (layeredPaintVerified_.size() > 512) layeredPaintVerified_.clear();
            layeredPaintVerified_[hwnd] = LayeredRefusalKey{ entry.pid, entry.processCreateTime };
        }
    }
    if (const JournalOp keep = keepRecord(entry); keep != JournalOp::Ok) return recordLost(entry, keep);
    maybeTriggerCrash(CrashInjectionPoint::AfterStyleBeforeMove);

    if (entry.moved()) {
        bool ok = false;
        DWORD err = 0;
        const auto st = moveTimed(hwnd, entry.hiddenRect, false, SWP_NOSENDCHANGING, ok, err);
        if (st != safe::CallStatus::Done || !ok) {
            if (outReason) *outReason = errText("move after style failed", err);
            return rollback(hwnd, entry, MoveStatus::MoveFailed, outReason);
        }
        RectPx now{};
        // If the program adjusted the position, record where it really is, or restore could not recognize it.
        WindowJournalEntry actual = entry;
        if (safe::readWindowRect(hwnd, now)) actual.hiddenRect = now;
        hidden_[hwnd] = actual;
        if (!(actual == entry)) {
            const JournalOp upd = journal_->upsert(actual);
            if (upd != JournalOp::Ok) {
                if (outReason) *outReason = "record update after move failed (op=" + std::to_string(static_cast<int>(upd)) + ")";
                return rollback(hwnd, entry, MoveStatus::JournalWriteFailed, outReason);
            }
            const auto state = safe::classifyOurState(hwnd, actual);
            if (state != safe::OurState::LayeredFull && state != safe::OurState::Offscreen) {
                return recordLost(actual, JournalOp::Changed);
            }
        } else {
            if (const JournalOp keep = keepRecord(actual); keep != JournalOp::Ok) return recordLost(actual, keep);
        }
    }
    return stop(MoveStatus::Ok, "hidden with alpha 0");
}

MoveStatus WindowMover::rollback(HWND hwnd, const WindowJournalEntry& entry, MoveStatus why, std::string* outReason) {
    const RestoreResult r = restoreEntry(entry, kCallTimeoutMs);
    const std::string original = outReason ? *outReason : std::string();
    if (outcomeClearsEntry(r.outcome)) {
        journal_->removeIfSame(entry);
        hidden_.erase(hwnd);
        if (outReason) *outReason = original + "; rolled back (" + outcomeName(r.outcome) + ")";
        return why;
    }
    // Still hidden, or cannot be checked: the record and the in-memory entry stay for the next attempt.
    hidden_[hwnd] = entry;
    SD_LOG_ERROR("mover", "Rollback of 0x%llX failed: %s (%s)", static_cast<unsigned long long>(entry.hwnd),
        outcomeName(r.outcome), r.reason.c_str());
    if (outReason) *outReason = original + "; rollback failed: " + r.reason;
    return MoveStatus::RollbackFailed;
}

MoveStatus WindowMover::restoreWindow(HWND hwnd, std::string* outReason) {
    if (config_.dryRun) {
        if (outReason) *outReason = "dry-run (no change)";
        return MoveStatus::DryRunSkipped;
    }

    // A host and its owned windows always come back together, whichever of them was asked for.
    HWND host = hwnd;
    for (const auto& [h, owned] : ownedHiddenWith_) {
        if (std::find(owned.begin(), owned.end(), hwnd) != owned.end()) host = h;
    }
    std::vector<HWND> family{ host };
    if (const auto it = ownedHiddenWith_.find(host); it != ownedHiddenWith_.end()) {
        family.insert(family.end(), it->second.begin(), it->second.end());
    }
    if (hwnd != host && std::find(family.begin(), family.end(), hwnd) == family.end()) family.push_back(hwnd);

    std::vector<WindowJournalEntry> entries;
    for (const HWND h : family) {
        if (const auto it = hidden_.find(h); it != hidden_.end()) entries.push_back(it->second);
    }
    if (entries.empty()) {
        if (outReason) *outReason = "window is not hidden";
        return MoveStatus::Ok;
    }

    MoveStatus status = MoveStatus::Ok;
    std::string reasons;
    std::vector<WindowJournalEntry> cleared;
    cleared.reserve(entries.size());
    for (const auto& r : restoreEntries(entries, kCallTimeoutMs)) {
        if (outcomeClearsEntry(r.outcome)) {
            cleared.push_back(r.entry);
            hidden_.erase(toHwnd(r.entry.hwnd));
        } else {
            status = MoveStatus::RestoreFailed;
        }
        reasons += std::string(reasons.empty() ? "" : "; ") + outcomeName(r.outcome) + ": " + r.reason;
    }
    if (!cleared.empty()) {
        journal_->removeIfSameBatch(cleared);
    }
    if (status == MoveStatus::Ok) ownedHiddenWith_.erase(host);
    if (outReason) *outReason = reasons;
    return status;
}

bool WindowMover::restoreAll(int* outRestored, int* outFailed) {
    if (outRestored) *outRestored = 0;
    if (outFailed) *outFailed = 0;
    if (config_.dryRun) return true;
    restoreSnapAfterDrag();

    // The disk is authoritative: its version wins, memory only adds what is missing there.
    const JournalReadResult disk = journal_->read();
    const bool diskReadable = disk.status != JournalStatus::IoError;
    std::vector<WindowJournalEntry> entries = disk.entries;
    std::vector<WindowJournalEntry> memoryOnly;
    for (const auto& e : activeEntries()) {
        const bool known = std::any_of(entries.begin(), entries.end(),
            [&](const WindowJournalEntry& o) { return sameKey(o, e); });
        if (!known) {
            entries.push_back(e);
            memoryOnly.push_back(e);
        }
    }
    std::sort(entries.begin(), entries.end(),
        [](const WindowJournalEntry& a, const WindowJournalEntry& b) { return a.hwnd < b.hwnd; });

    int restored = 0;
    int failed = 0;
    bool lockBusy = false; // Waiting again for every entry would only delay the restore; leftovers are AlreadyFine later.
    std::vector<WindowJournalEntry> batchCleared;
    const auto account = [&](const RestoreResult& r, bool batchRemove) {
        const HWND h = toHwnd(r.entry.hwnd);
        const auto it = hidden_.find(h);
        const bool mine = it != hidden_.end() && sameKey(it->second, r.entry);
        if (outcomeClearsEntry(r.outcome)) {
            if (batchRemove) {
                batchCleared.push_back(r.entry);
            } else if (!lockBusy) {
                lockBusy = journal_->removeIfSame(r.entry) == JournalOp::Busy;
            }
            if (mine) hidden_.erase(it);
            if (r.outcome == RestoreOutcome::Restored || r.outcome == RestoreOutcome::RestoredInexact) ++restored;
            return;
        }
        ++failed;
        // A leftover from an earlier run that is still hidden must be restorable by a later click as well.
        if (r.outcome == RestoreOutcome::FailedLive && it == hidden_.end()) hidden_[h] = r.entry;
        const bool onlyInMemory = std::any_of(memoryOnly.begin(), memoryOnly.end(),
            [&](const WindowJournalEntry& o) { return sameKey(o, r.entry); });
        if (onlyInMemory && journal_->upsert(r.entry) != JournalOp::Ok) {
            SD_LOG_ERROR("mover", "Could not write the record of unrestored window 0x%llX",
                static_cast<unsigned long long>(r.entry.hwnd));
        }
    };

    const bool injected = crashArmed_ && crashPoint_ == CrashInjectionPoint::MidRestoreHalfway;
    if (!injected) {
        batchCleared.reserve(entries.size());
        for (const auto& r : restoreEntries(entries, kCallTimeoutMs)) account(r, true);
        if (!batchCleared.empty()) {
            journal_->removeIfSameBatch(batchCleared);
        }
    } else {
        // Crash test only: one window at a time, so that at the crash some are restored and at least one is not.
        std::vector<WindowJournalEntry> live;
        for (const auto& e : entries) {
            if (safe::checkIdentity(e) == safe::IdentityCheck::Gone) account(restoreEntry(e, kCallTimeoutMs), false);
            else live.push_back(e);
        }
        const size_t half = std::min((live.size() + 1) / 2, live.size() - (live.empty() ? 0 : 1));
        if (live.size() < 2) SD_LOG_WARN("mover", "MidRestoreHalfway not triggered: %zu window(s) to restore", live.size());
        size_t doneCount = 0;
        for (const auto& e : live) {
            account(restoreEntry(e, kCallTimeoutMs), false);
            if (live.size() >= 2 && ++doneCount == half) maybeTriggerCrash(CrashInjectionPoint::MidRestoreHalfway);
        }
    }

    for (auto it = ownedHiddenWith_.begin(); it != ownedHiddenWith_.end();) {
        auto& owned = it->second;
        std::erase_if(owned, [&](HWND h) { return hidden_.count(h) == 0; });
        it = owned.empty() ? ownedHiddenWith_.erase(it) : std::next(it);
    }
    if (outRestored) *outRestored = restored;
    if (outFailed) *outFailed = failed;
    if (!diskReadable) SD_LOG_ERROR("mover", "Journal unreadable during restoreAll; leftovers on disk were not handled");
    return failed == 0 && diskReadable;
}

RectPx WindowMover::clampRectToWorkArea(const RectPx& rect, const RectPx& workArea) noexcept {
    return safe::clampToWorkArea(rect, workArea);
}

int WindowMover::clampWindowsToVisibleMonitors(const std::vector<WindowItem>& visibleManagedWindows) {
    if (config_.dryRun) return 0;
    const auto monitors = safe::enumerateMonitors();
    if (monitors.empty()) return 0;

    int clamped = 0;
    for (const auto& item : visibleManagedWindows) {
        const HWND hwnd = toHwnd(item.hwnd);
        if (!hwnd || !IsWindow(hwnd) || isHidden(hwnd)) continue;
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == 0 || pid != item.pid) continue;
        if (item.flags.elevated || item.flags.excluded || item.flags.hungSuspected) continue;
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || IsZoomed(hwnd)) continue;
        if (IsHungAppWindow(hwnd) || safe::hasPendingCall(hwnd)) continue;

        RectPx cur{};
        if (!safe::readWindowRect(hwnd, cur) || safe::isReachable(cur, monitors)) continue;
        const RectPx target = safe::reachableRect(cur, monitors);
        if (target == cur) continue;

        // Not a hide: recovery recognizes HideMethod::None as "nothing to undo" and just drops the record.
        WindowJournalEntry entry{};
        if (!captureWindowJournalEntry(hwnd, entry, HideMethod::None)) continue;
        entry.hiddenRect = target;
        if (journal_->upsert(entry) != JournalOp::Ok) continue;
        bool ok = false;
        DWORD err = 0;
        if (moveTimed(hwnd, target, true, 0, ok, err) == safe::CallStatus::Done && ok) ++clamped;
        journal_->removeIfSame(entry);
    }
    return clamped;
}

bool WindowMover::disableSnapForDrag() {
    if (config_.dryRun || !journal_) return false;
    if (snapTemporarilyDisabled_) return true;
    const auto access = realSnapSettingAccess();
    const int cur = access.get ? access.get() : -1;
    if (cur <= 0) return true; // Already disabled by user or unreadable -> leave untouched.
    if (journal_->setSnapOrigState(cur) != JournalOp::Ok) {
        SD_LOG_WARN("mover", "Refused to disable system snap for drag: journal snap write failed");
        return false;
    }
    if (!access.set || !access.set(0)) {
        journal_->setSnapOrigState(-1);
        SD_LOG_WARN("mover", "Failed to temporarily disable SPI_SETWINARRANGING");
        return false;
    }
    snapOrigStateSaved_ = cur;
    snapTemporarilyDisabled_ = true;
    SD_LOG_INFO("mover", "Temporarily disabled SPI_SETWINARRANGING (orig=%d) for strip-zone drag", cur);
    return true;
}

void WindowMover::restoreSnapAfterDrag() {
    if (!snapTemporarilyDisabled_) return;
    const int orig = snapOrigStateSaved_;
    snapTemporarilyDisabled_ = false;
    snapOrigStateSaved_ = -1;
    bool restoredOk = true;
    if (orig >= 0) {
        const auto access = realSnapSettingAccess();
        if (access.set && access.set(orig)) {
            SD_LOG_INFO("mover", "Restored SPI_SETWINARRANGING=%d after drag", orig);
        } else {
            restoredOk = false;
            SD_LOG_WARN("mover", "Failed restoring SPI_SETWINARRANGING=%d after drag", orig);
        }
    }
    if (journal_ && restoredOk) journal_->setSnapOrigState(-1);
}

void WindowMover::applyGroupZOrderNoActivate(const std::vector<WindowId>& bottomToTop) const {
    if (config_.dryRun || bottomToTop.size() < 2) return;
    std::vector<HWND> valid;
    valid.reserve(bottomToTop.size());
    for (WindowId wid : bottomToTop) {
        const HWND hw = toHwnd(wid);
        if (hw && IsWindow(hw) && IsWindowVisible(hw) && !IsIconic(hw) && !isHidden(hw) &&
            !IsHungAppWindow(hw) && !safe::hasPendingCall(hw)) {
            valid.push_back(hw);
        }
    }
    if (valid.size() < 2) return;
    // Order top-down in DeferWindowPos so each lower window sits directly beneath the window above it.
    HDWP hdwp = BeginDeferWindowPos(static_cast<int>(valid.size() - 1));
    if (!hdwp) return;
    for (size_t i = valid.size() - 1; i-- > 0;) {
        hdwp = DeferWindowPos(hdwp, valid[i], valid[i + 1], 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS | SWP_NOSENDCHANGING);
        if (!hdwp) break;
    }
    if (hdwp) EndDeferWindowPos(hdwp);
}

bool WindowMover::isHidden(HWND hwnd) const noexcept {
    return hidden_.find(hwnd) != hidden_.end();
}

const WindowJournalEntry* WindowMover::findHidden(HWND hwnd) const noexcept {
    const auto it = hidden_.find(hwnd);
    return (it != hidden_.end()) ? &it->second : nullptr;
}

bool WindowMover::updateHiddenOriginalRect(HWND hwnd, const RectPx& newOrigRect) {
    auto it = hidden_.find(hwnd);
    if (it == hidden_.end() || newOrigRect.width() <= 0 || newOrigRect.height() <= 0) return false;
    it->second.origRect = newOrigRect;
    if (it->second.placement.showCmd != SW_SHOWMAXIMIZED) {
        it->second.placement.rcNormalPosition = newOrigRect;
    }
    if (journal_) {
        journal_->upsert(it->second);
    }
    return true;
}

std::vector<WindowJournalEntry> WindowMover::activeEntries() const {
    std::vector<WindowJournalEntry> out;
    out.reserve(hidden_.size());
    for (const auto& kv : hidden_) out.push_back(kv.second);
    std::sort(out.begin(), out.end(),
        [](const WindowJournalEntry& a, const WindowJournalEntry& b) { return a.hwnd < b.hwnd; });
    return out;
}

} // namespace stagedeck::win
