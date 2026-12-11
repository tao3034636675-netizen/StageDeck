#pragma once

#include "common/Types.h"

#include <windows.h>

#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace stagedeck::win {

enum class TrackerEventKind {
    Added = 0,
    Updated,
    Removed,
    ForegroundChanged,
    Minimized,
    RestoredFromMinimize,
};

struct TrackerEvent {
    TrackerEventKind kind = TrackerEventKind::Updated;
    WindowItem item{};
};

struct WindowTrackerConfig {
    std::vector<std::wstring> excludedProcesses; // lowercased filenames, e.g. L"foo.exe"
    std::vector<std::wstring> excludedClasses;
    // Optional safe test isolation: when non-empty, ONLY track windows whose PID is in allowedPids.
    std::unordered_set<DWORD> allowedPids;
    // Creation time of each allowed PID, checked on every evaluation so a recycled PID is rejected.
    std::unordered_map<DWORD, uint64_t> allowedPidStart;
    std::unordered_set<HWND> allowedHwnds; // From --real-windows --hwnd. Both lists empty = track everything (dry-run only).
    std::vector<std::wstring> allowedProcessNames; // Lowercase filenames or "*" for dynamic runtime new-window discovery.
};

struct WindowEvaluation {
    bool eligible = false;
    std::string rejectReason;
    WindowItem item{};
};

class WindowTracker {
public:
    using Callback = std::function<void(const TrackerEvent&)>;

    WindowTracker() = default;
    ~WindowTracker();

    WindowTracker(const WindowTracker&) = delete;
    WindowTracker& operator=(const WindowTracker&) = delete;

    void setConfig(WindowTrackerConfig config);
    const WindowTrackerConfig& config() const noexcept { return config_; }
    void updateExcludedProcessesLive(std::vector<std::wstring> excludedLower);

    // Installs SetWinEventHook listeners on the calling thread (must pump a Win32 message loop) and scans initial windows.
    // WinEvents are only queued by the hook; the callback fires exclusively from start()'s initial scan, refreshAll() and drain().
    bool start(Callback cb);
    void stop();
    void drain();
    HANDLE pendingEvent() const noexcept { return pendingEvent_; } // Auto-reset, signaled when drain() has work.

    // Forces an immediate re-scan (e.g., after display/exclusion list change). Primary updates remain hook-driven.
    void refreshAll();

    // Mark a window as currently stowed by WindowMover so transient hide mutations (alpha=0/offscreen)
    // do not cause WindowTracker to drop it or overwrite its saved originalRect.
    void markStowed(HWND hwnd, bool stowed);
    bool isStowed(HWND hwnd) const noexcept;

    // Inspect a single HWND using Section 2.3 + SPIKE.md rules without modifying the window.
    WindowEvaluation inspectWindow(HWND hwnd) const;

    // Privacy-safe string: "hwnd=0x... pid=... proc=... class=... flags=[...]" (NEVER includes title).
    static std::string describeSafe(const WindowItem& item);
    static bool isProcessElevated(DWORD pid);
    static bool isCurrentProcessElevated() noexcept;
    static bool isPrivilegeBlocked(
        bool targetElevated, DWORD targetIntegrityRid,
        bool selfElevated, DWORD selfIntegrityRid) noexcept;

    std::vector<WindowItem> snapshotWindows() const;
    size_t trackedCount() const noexcept { return tracked_.size(); }

private:
    static void CALLBACK winEventThunk(
        HWINEVENTHOOK hook,
        DWORD event,
        HWND hwnd,
        LONG idObject,
        LONG idChild,
        DWORD eventThread,
        DWORD eventTime);

    void onWinEvent(DWORD event, HWND hwnd, LONG idObject, LONG idChild);
    void evaluateAndDispatch(HWND hwnd, bool isDestroy, bool isMinimizeEvent, bool isRestoreEvent, bool isForeground,
        bool isNameChange = false, bool isLocationChange = false);
    bool isProcessExcluded(const std::wstring& procFilenameLower) const;
    bool isClassExcluded(const std::wstring& className) const;

    WindowTrackerConfig config_{};
    Callback callback_;
    struct RawEvent {
        DWORD event;
        HWND hwnd;
    };
    std::vector<RawEvent> queue_;
    HANDLE pendingEvent_ = nullptr;
    bool draining_ = false;
    std::vector<HWINEVENTHOOK> hooks_;
    std::unordered_map<HWND, WindowItem> tracked_;
    std::unordered_set<HWND> stowedHwnds_;
    bool running_ = false;
    bool comInitialized_ = false;
};

} // namespace stagedeck::win
