#pragma once

#include "common/Types.h"
#include "window/RecoveryJournal.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// Helpers shared by RecoveryJournal.cpp, WindowMover.cpp and RescueService.cpp. See docs/phase1_contract.md section 2.
namespace stagedeck::win::safe {

// ---- Calls into windows that may never answer ---------------------------------------------------------------

struct CallContext {
    // Set once the waiter gave up. A multi-step call must check it between steps, so that only the single Win32 call
    // that was stuck may still finish late.
    std::atomic<bool> cancelled{ false };
};

enum class CallStatus {
    Done = 0,
    TimedOut, // The call is abandoned; its thread ends by itself once the target answers or dies.
    Refused,  // An earlier call to the same window is still stuck (or too many are), so no new thread was started.
};

// Runs fn on its own thread. fn must capture by value only. When the window belongs to the calling thread, fn runs
// inline: another thread would deadlock against us.
class TimedCall {
public:
    static TimedCall start(HWND hwnd, std::function<void(const CallContext&)> fn);
    bool refused() const noexcept { return !state_; }
    bool wait(DWORD timeoutMs); // False: timed out, the call is now cancelled and abandoned.

private:
    struct State;
    std::shared_ptr<State> state_;
};

CallStatus runWithTimeout(HWND hwnd, DWORD timeoutMs, std::function<void()> fn);
bool hasPendingCall(HWND hwnd); // True while a call to this window has not returned in this process.

// ---- Monitors and rectangles -------------------------------------------------------------------------------

struct MonitorRects {
    RectPx monitor{};
    RectPx work{};
};
std::vector<MonitorRects> enumerateMonitors();
bool intersectsAnyMonitor(const RectPx& r, const std::vector<MonitorRects>& monitors) noexcept;
// At least min(width,120) x min(height,60) inside one work area. True when there is no monitor at all.
bool isReachable(const RectPx& r, const std::vector<MonitorRects>& monitors) noexcept;
RectPx clampToWorkArea(const RectPx& rect, const RectPx& work) noexcept;
// Unchanged when already reachable, else clamped into the nearest monitor's work area.
RectPx reachableRect(const RectPx& r, const std::vector<MonitorRects>& monitors) noexcept;
int maxRectDiffPx(const RectPx& a, const RectPx& b) noexcept;
bool readWindowRect(HWND hwnd, RectPx& out) noexcept;
bool readExStyle(HWND hwnd, int64_t& out) noexcept;

// WINDOWPLACEMENT.rcNormalPosition is in workspace coordinates, except for WS_EX_TOOLWINDOW windows.
RectPx workspaceToScreen(const RectPx& workspace, bool toolWindow) noexcept;
RectPx screenToWorkspace(const RectPx& screen, bool toolWindow) noexcept;

// ---- Journal text helpers ----------------------------------------------------------------------------------

std::string encodeClassName(const std::wstring& name); // Single token, lossless for any UTF-16; "-" means empty.
bool decodeClassName(const std::string& token, std::wstring& out);
std::wstring journalLockName(const std::wstring& path); // Local\StageDeck_Jrnl_<fnv1a64 of the normalized lower-case path>

// ---- Window state ------------------------------------------------------------------------------------------

// LAYERED + TRANSPARENT + alpha 0.
bool looksHiddenByUs(HWND hwnd) noexcept;
// Windows reports success with flags 0 and alpha 0 for a visible window that just got WS_EX_LAYERED and never saw
// SetLayeredWindowAttributes. Calling it there would break a later UpdateLayeredWindow.
// So only flags != 0 counts as "has layered attributes".
bool readLayeredAttributes(HWND hwnd, COLORREF& key, BYTE& alpha, DWORD& flags) noexcept;

enum class OurState {
    NotOurs = 0,
    LayeredFull,     // Alpha 0 although the window was not at alpha 0 before. TRANSPARENT may be gone already.
    LayeredHalf,     // We added LAYERED, but the window has no alpha of its own: clear our bits, never set attributes.
    LayeredBitsOnly, // Visible, but the TRANSPARENT bit we added is still there (clicks fall through): clear just that.
    PositionLeft,    // Style already restored, the window is still exactly where we put it.
    Offscreen,
};
// outClearBits: the extended-style bits a restore has to clear (always a subset of e.appliedBits).
OurState classifyOurState(HWND hwnd, const WindowJournalEntry& e, int64_t* outClearBits = nullptr);

enum class IdentityCheck { Same = 0, Gone, Unverifiable };
IdentityCheck checkIdentity(const WindowJournalEntry& e, std::string* outReason = nullptr);

// ---- De-elevated shell launch ------------------------------------------------------------------------------

// Launches a file, shortcut, folder, or shell target via Explorer's Medium-integrity desktop shell when StageDeck is
// elevated, so user apps (e.g. Antigravity, WeChat, Steam) do not inherit Administrator elevation and break UIPI
// (such as Medium-integrity IME voice hooks like WeType Right-Alt dictation or Explorer drag-and-drop).
// Falls back to ShellExecuteExW when not elevated or when Explorer COM is unavailable.
bool shellExecuteDeElevated(const std::wstring& file,
                            const std::wstring& args = {},
                            const std::wstring& dir = {},
                            const wchar_t* verb = L"open",
                            int showCmd = SW_SHOWNORMAL);

} // namespace stagedeck::win::safe
