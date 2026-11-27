#include "window/RescueService.h"

#include "common/Logger.h"
#include "common/Utf8.h"
#include "window/SafeCalls.h"

#include <algorithm>
#include <cwctype>
#include <sstream>
#include <vector>

namespace stagedeck::win {

namespace {

const char* sourceLabel(RescueTriggerSource src) {
    switch (src) {
    case RescueTriggerSource::Cli: return "CLI --rescue";
    case RescueTriggerSource::TrayMenu: return "Tray Menu";
    case RescueTriggerSource::GlobalHotkey: return "Watchdog Global Hotkey";
    case RescueTriggerSource::StartupRecovery: return "Startup Recovery";
    case RescueTriggerSource::WatchdogCrashRecovery: return "Watchdog Crash Recovery";
    }
    return "Unknown";
}

} // namespace

StartupRecoveryBlock RescueReport::startupBlock() const noexcept {
    if (journalSummary.readResult.lockUnavailable || journalSummary.readResult.status == JournalStatus::IoError ||
        journalSummary.writeBack == JournalOp::IoError || journalSummary.writeBack == JournalOp::Busy) {
        return StartupRecoveryBlock::JournalUnavailable;
    }
    return stillHidden > 0 ? StartupRecoveryBlock::WindowsUnrestored : StartupRecoveryBlock::None;
}

bool RescueReport::journalDamaged() const noexcept {
    return journalSummary.readResult.status == JournalStatus::Damaged || journalSummary.writeBack == JournalOp::ArchiveFailed;
}

int RescueReport::exitCode() const noexcept {
    if (stillHidden > 0 || journalSummary.readResult.status == JournalStatus::IoError ||
        journalSummary.writeBack == JournalOp::IoError || journalSummary.writeBack == JournalOp::Busy) {
        return 21;
    }
    return journalDamaged() ? 20 : 0;
}

RescueReport executeRescue(const RescueRequest& req) {
    RescueReport rep{};
    const std::wstring jpath = !req.journalPath.empty() ? req.journalPath
        : (req.mover && !req.mover->config().journalPath.empty()) ? req.mover->config().journalPath
                                                                  : getDefaultJournalPath();
    const bool dryRun = req.dryRun || (req.mover && req.mover->config().dryRun);
    SD_LOG_INFO("rescue", "Executing rescue via %s (journal=%s%s)",
        sourceLabel(req.source), wideToUtf8(jpath).c_str(), dryRun ? ", dry-run" : "");

    if (dryRun) {
        // Read only: no event, no pausing, no file access beyond reading.
        rep.journalSummary.readResult = readJournalFile(jpath);
        for (const auto& e : rep.journalSummary.readResult.entries) {
            RestoreResult r;
            r.entry = e;
            switch (safe::checkIdentity(e, &r.reason)) {
            case safe::IdentityCheck::Gone:
                r.outcome = RestoreOutcome::SkippedGone;
                break;
            case safe::IdentityCheck::Unverifiable:
                r.outcome = RestoreOutcome::SkippedUnverifiable;
                break;
            case safe::IdentityCheck::Same: {
                const HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(e.hwnd));
                const bool ours = safe::classifyOurState(hwnd, e) != safe::OurState::NotOurs;
                r.outcome = ours ? RestoreOutcome::FailedLive : RestoreOutcome::AlreadyFine;
                r.reason = ours ? "dry-run: would be restored" : "dry-run: nothing to do";
                break;
            }
            }
            if (r.outcome == RestoreOutcome::FailedLive || r.outcome == RestoreOutcome::SkippedUnverifiable) ++rep.stillHidden;
            rep.journalSummary.results.push_back(std::move(r));
        }
        rep.ok = rep.stillHidden == 0 && rep.journalSummary.readResult.status != JournalStatus::IoError;
        SD_LOG_INFO("rescue", "Dry-run rescue: %zu entries, %d would need restoring",
            rep.journalSummary.results.size(), rep.stillHidden);
        return rep;
    }

    if (req.onDisableStaging) req.onDisableStaging();
    if (!req.rescueEventName.empty()) {
        // Before restoring, so that a running main process pauses instead of hiding windows again.
        if (HANDLE evt = OpenEventW(EVENT_MODIFY_STATE, FALSE, req.rescueEventName.c_str())) {
            rep.rescueEventSignaled = SetEvent(evt) != FALSE;
            CloseHandle(evt);
        }
    }

    JournalStore store(jpath);
    if (req.mover) {
        rep.journalSummary.readResult = store.read();
        const bool startup = req.source == RescueTriggerSource::StartupRecovery;
        if (startup && rep.startupBlock() == StartupRecoveryBlock::JournalUnavailable) {
            // A lock-free read is useful for emergency rescue but cannot authorize new hides.
            rep.journalSummary.writeBack = rep.journalSummary.readResult.lockUnavailable ? JournalOp::Busy : JournalOp::IoError;
            SD_LOG_WARN("rescue", "Startup recovery cannot confirm journal access (lockUnavailable=%d status=%d)",
                rep.journalSummary.readResult.lockUnavailable, static_cast<int>(rep.journalSummary.readResult.status));
            return rep;
        }
        const bool moverOk = req.mover->restoreAll(&rep.moverRestored, &rep.moverFailed);
        rep.stillHidden = rep.moverFailed;
        // What restoreAll() does not handle: a damaged file, or one that only still holds the window-arranging setting.
        const JournalReadResult after = store.read();
        if (startup && after.lockUnavailable) {
            rep.journalSummary.writeBack = JournalOp::Busy;
        } else if (after.status == JournalStatus::Damaged || (after.isIntact() && after.entries.empty())) {
            const JournalStatus firstStatus = rep.journalSummary.readResult.status;
            rep.journalSummary = store.recoverAll();
            if (firstStatus == JournalStatus::Damaged) rep.journalSummary.readResult.status = firstStatus;
            rep.stillHidden = std::max(rep.stillHidden, rep.journalSummary.failedLive + rep.journalSummary.unverifiable);
        } else if (after.status == JournalStatus::IoError) {
            rep.journalSummary.writeBack = JournalOp::IoError;
        } else {
            if (after.isIntact() && after.snapTrusted && after.snapOrigState >= 0) {
                store.recoverSnapSetting(after.snapOrigState);
            }
            if (after.isIntact() && after.entries.size() > static_cast<size_t>(rep.moverFailed)) {
                rep.journalSummary.writeBack = JournalOp::Busy; // Restored, but some records could not be removed.
            }
        }
        if (!moverOk && rep.stillHidden == 0 && rep.journalSummary.readResult.status != JournalStatus::IoError) {
            // restoreAll() could not read the journal, although we could: treat it as an I/O error, not as success.
            rep.journalSummary.writeBack = JournalOp::IoError;
        }
    } else {
        rep.journalSummary = store.recoverAll();
        rep.stillHidden = rep.journalSummary.failedLive + rep.journalSummary.unverifiable;
    }
    rep.ok = rep.exitCode() == 0 || rep.exitCode() == 20;

    SD_LOG_INFO("rescue",
        "Rescue done (%s): moverRestored=%d moverFailed=%d journalStatus=%d restored=%d gone=%d fine=%d unverifiable=%d failedLive=%d stillHidden=%d exit=%d",
        sourceLabel(req.source), rep.moverRestored, rep.moverFailed,
        static_cast<int>(rep.journalSummary.readResult.status), rep.journalSummary.restored,
        rep.journalSummary.skippedGone, rep.journalSummary.alreadyFine, rep.journalSummary.unverifiable,
        rep.journalSummary.failedLive, rep.stillHidden, rep.exitCode());
    return rep;
}

bool isHotkeyAvailable(HWND probeHwnd, const HotkeySpec& spec, DWORD* outWinErr) {
    constexpr int kProbeId = 0x7F01;
    SetLastError(0);
    const BOOL ok = RegisterHotKey(probeHwnd, kProbeId, spec.modifiers | MOD_NOREPEAT, spec.vk);
    const DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    if (ok) {
        UnregisterHotKey(probeHwnd, kProbeId);
    }
    if (outWinErr) *outWinErr = err;
    return ok != FALSE;
}

bool registerRescueHotkey(HWND hwnd, int hotkeyId, const HotkeySpec& spec, DWORD* outWinErr) {
    SetLastError(0);
    const BOOL ok = RegisterHotKey(hwnd, hotkeyId, spec.modifiers | MOD_NOREPEAT, spec.vk);
    const DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    if (outWinErr) *outWinErr = err;
    return ok != FALSE;
}

bool parseHotkeySpec(const std::wstring& text, HotkeySpec& outSpec) {
    if (text.empty()) return false;
    UINT mods = 0;
    UINT vk = 0;

    std::wstringstream ss(text);
    std::wstring tok;
    while (std::getline(ss, tok, L'+')) {
        for (auto& c : tok) c = static_cast<wchar_t>(std::towupper(c));
        while (!tok.empty() && tok.front() == L' ') tok.erase(tok.begin());
        while (!tok.empty() && tok.back() == L' ') tok.pop_back();
        if (tok.empty()) continue;

        if (tok == L"CTRL" || tok == L"CONTROL") mods |= MOD_CONTROL;
        else if (tok == L"ALT") mods |= MOD_ALT;
        else if (tok == L"SHIFT") mods |= MOD_SHIFT;
        else if (tok == L"WIN") mods |= MOD_WIN;
        else if (tok.size() == 1 && ((tok[0] >= L'A' && tok[0] <= L'Z') || (tok[0] >= L'0' && tok[0] <= L'9'))) {
            vk = static_cast<UINT>(tok[0]);
        } else if (tok[0] == L'F' && tok.size() >= 2 && tok.size() <= 3) {
            bool allDigits = true;
            for (size_t di = 1; di < tok.size(); ++di) {
                if (tok[di] < L'0' || tok[di] > L'9') { allDigits = false; break; }
            }
            if (!allDigits) return false;
            const int fnum = _wtoi(tok.c_str() + 1);
            if (fnum >= 1 && fnum <= 24) vk = static_cast<UINT>(VK_F1 + (fnum - 1));
            else return false;
        } else if (tok == L"HOME") vk = VK_HOME;
        else if (tok == L"END") vk = VK_END;
        else if (tok == L"PAUSE") vk = VK_PAUSE;
        else return false;
    }

    if (mods == 0 || vk == 0) return false;
    outSpec = HotkeySpec{ mods, vk };
    return true;
}

std::wstring formatHotkeySpec(const HotkeySpec& spec) {
    std::wstring out;
    if (spec.modifiers & MOD_CONTROL) out += L"Ctrl+";
    if (spec.modifiers & MOD_ALT) out += L"Alt+";
    if (spec.modifiers & MOD_SHIFT) out += L"Shift+";
    if (spec.modifiers & MOD_WIN) out += L"Win+";
    if ((spec.vk >= 'A' && spec.vk <= 'Z') || (spec.vk >= '0' && spec.vk <= '9')) {
        out.push_back(static_cast<wchar_t>(spec.vk));
    } else if (spec.vk >= VK_F1 && spec.vk <= VK_F24) {
        out += L"F" + std::to_wstring(spec.vk - VK_F1 + 1);
    } else if (spec.vk == VK_HOME) out += L"Home";
    else if (spec.vk == VK_END) out += L"End";
    else if (spec.vk == VK_PAUSE) out += L"Pause";
    else out += L"VK_" + std::to_wstring(spec.vk);
    return out;
}

std::wstring buildSessionObjectName(const wchar_t* kind, const std::wstring& instanceTag) {
    DWORD sessionId = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);
    std::wstringstream ss;
    ss << L"Local\\StageDeck_" << (kind ? kind : L"Obj") << L"_S" << sessionId;
    if (!instanceTag.empty()) {
        ss << L"_" << instanceTag;
    }
    return ss.str();
}

std::wstring buildProcessObjectName(const wchar_t* kind, const std::wstring& instanceTag, DWORD mainPid, uint64_t mainStart) {
    wchar_t suffix[64]{};
    swprintf_s(suffix, L"_P%lu_%llx", static_cast<unsigned long>(mainPid), static_cast<unsigned long long>(mainStart));
    return buildSessionObjectName(kind, instanceTag) + suffix;
}

bool acquireSessionMutex(
    const wchar_t* kind,
    const std::wstring& instanceTag,
    HANDLE& outMutex,
    bool& outAlreadyExists) {
    outMutex = nullptr;
    outAlreadyExists = false;
    const std::wstring name = buildSessionObjectName(kind, instanceTag);
    SetLastError(0);
    HANDLE h = CreateMutexW(nullptr, FALSE, name.c_str());
    const DWORD err = GetLastError();
    if (!h) return false;
    outMutex = h;
    outAlreadyExists = (err == ERROR_ALREADY_EXISTS);
    return true;
}

} // namespace stagedeck::win
