#pragma once

#include "window/RecoveryJournal.h"
#include "window/WindowMover.h"

#include <windows.h>

#include <functional>
#include <string>

namespace stagedeck::win {

enum class RescueTriggerSource {
    Cli = 0,
    TrayMenu,
    GlobalHotkey,
    StartupRecovery,
    WatchdogCrashRecovery,
};

struct HotkeySpec {
    UINT modifiers = MOD_CONTROL | MOD_ALT | MOD_SHIFT;
    UINT vk = 'R';
};

struct RescueRequest {
    RescueTriggerSource source = RescueTriggerSource::Cli;
    std::wstring journalPath;
    std::wstring rescueEventName; // Signaled so an active Main process disables staging & clears stowed state.
    WindowMover* mover = nullptr; // Non-null only when triggered inside the live Main process.
    std::function<void()> onDisableStaging;
    bool dryRun = false; // When true nothing is modified; the report only says what would have been restored.
};

enum class StartupRecoveryBlock { None, JournalUnavailable, WindowsUnrestored };

struct RescueReport {
    bool ok = false;
    int moverRestored = 0;
    int moverFailed = 0;
    RecoverSummary journalSummary{};
    bool rescueEventSignaled = false;
    int stillHidden = 0; // Unrestored windows, including unverifiable identities.
    StartupRecoveryBlock startupBlock() const noexcept;
    bool journalDamaged() const noexcept; // Records may be lost for good; only the user can tell whether a window is missing.
    int exitCode() const noexcept; // 0, 20 (journal damaged, salvageable part restored) or 21 (stillHidden > 0 or I/O error).
};

// Unified rescue entry point called identically by:
//   (1) CLI --rescue, (2) Tray menu "恢复所有窗口", and (3) Watchdog global hotkey.
RescueReport executeRescue(const RescueRequest& req);

// Hotkey conflict detection & registration helpers.
bool isHotkeyAvailable(HWND probeHwnd, const HotkeySpec& spec, DWORD* outWinErr = nullptr);
bool registerRescueHotkey(HWND hwnd, int hotkeyId, const HotkeySpec& spec, DWORD* outWinErr = nullptr);
bool parseHotkeySpec(const std::wstring& text, HotkeySpec& outSpec);
std::wstring formatHotkeySpec(const HotkeySpec& spec);

// Per-user-session single-instance mutex and IPC event naming.
std::wstring buildSessionObjectName(const wchar_t* kind, const std::wstring& instanceTag = L"");
// Unique per main-process lifetime, so a leftover signaled event from an earlier run can never be reopened.
std::wstring buildProcessObjectName(const wchar_t* kind, const std::wstring& instanceTag, DWORD mainPid, uint64_t mainStart);
bool acquireSessionMutex(const wchar_t* kind, const std::wstring& instanceTag, HANDLE& outMutex, bool& outAlreadyExists);

} // namespace stagedeck::win
