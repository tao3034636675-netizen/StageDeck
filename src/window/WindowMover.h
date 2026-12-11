#pragma once

#include "common/Types.h"
#include "window/RecoveryJournal.h"

#include <windows.h>

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// See docs/phase1_contract.md section 3.
namespace stagedeck::win {

enum class CrashInjectionPoint {
    None = 0,
    AfterJournalWriteBeforeStyle,
    AfterStyleBeforeMove,   // Also fires for ULW after the journal write and right before the off-screen move.
    MidRestoreHalfway,
};

enum class MoveStatus {
    Ok = 0,
    DryRunSkipped,
    Excluded,            // elevated / protected / hung / minimized / invisible / already hidden-looking
    NotProtected,        // canHide() returned false: no live watchdog
    InvalidWindow,
    JournalWriteFailed,
    StyleApplyFailed,    // rolled back
    MoveFailed,          // rolled back
    ReadbackMismatchRolledBack,
    RollbackFailed,      // window may still be hidden; entry kept for retry
    RestoreFailed,
};

struct WindowMoverConfig {
    bool dryRun = true;
    bool enableChromiumStripDock = false; // Stage 4.
    int  testShiftAfterStylePx = 0;       // Fault-injection tests only.
    std::wstring journalPath;
    std::function<bool()> canHide;        // Must be set when !dryRun; empty means "not protected".
    // Test seams. Empty = real implementation.
    std::function<bool(HWND, int64_t)> applyExStyle;
    std::function<bool(HWND)> applyAlphaZero;
};

class WindowMover {
public:
    using CrashCallback = std::function<void(CrashInjectionPoint)>;

    explicit WindowMover(WindowMoverConfig config = {});
    ~WindowMover() = default;
    WindowMover(const WindowMover&) = delete;
    WindowMover& operator=(const WindowMover&) = delete;

    void setConfig(WindowMoverConfig config);
    const WindowMoverConfig& config() const noexcept { return config_; }
    JournalStore* journal() noexcept { return journal_.get(); }

    void setCrashInjection(CrashInjectionPoint point, CrashCallback onTrigger);

    static HideMethod selectHideMethod(const WindowFlags& flags) noexcept;

    MoveStatus hideWindow(const WindowItem& item, std::string* outReason = nullptr);
    MoveStatus restoreWindow(HWND hwnd, std::string* outReason = nullptr);

    // Restores in-memory AND on-disk entries (the disk may hold leftovers from an earlier run). Returns true when no
    // live window is still hidden.
    bool restoreAll(int* outRestored = nullptr, int* outFailed = nullptr);

    // Re-applies the visible-area rule to managed visible windows. Writes a journal record before moving each one.
    int clampWindowsToVisibleMonitors(const std::vector<WindowItem>& visibleManagedWindows);
    static RectPx clampRectToWorkArea(const RectPx& rect, const RectPx& workArea) noexcept;

    // Section 8.9: temporarily suppress Windows Snap during strip-zone drag, persisted via RecoveryJournal.
    bool disableSnapForDrag();
    void restoreSnapAfterDrag();
    bool isSnapDisabledForDrag() const noexcept { return snapTemporarilyDisabled_; }

    // Section 7.1 #4: preserve exact bottom-to-top Z-order inside a multi-window group without stealing focus.
    void applyGroupZOrderNoActivate(const std::vector<WindowId>& bottomToTop) const;

    bool isHidden(HWND hwnd) const noexcept;
    const WindowJournalEntry* findHidden(HWND hwnd) const noexcept;
    bool updateHiddenOriginalRect(HWND hwnd, const RectPx& newOrigRect);
    size_t hiddenCount() const noexcept { return hidden_.size(); }
    size_t dryRunPlannedCount() const noexcept { return dryRunPlanned_; }
    std::vector<WindowJournalEntry> activeEntries() const;

private:
    MoveStatus hideSingle(HWND hwnd, uint32_t expectedPid, const WindowFlags& flags, std::string* outReason);
    MoveStatus rollback(HWND hwnd, const WindowJournalEntry& entry, MoveStatus why, std::string* outReason);
    void maybeTriggerCrash(CrashInjectionPoint pt);
    bool isKnownLayeredRefused(HWND hwnd, uint32_t pid, uint64_t createTime) const noexcept;
    bool isKnownLayeredPaintVerified(HWND hwnd, uint32_t pid, uint64_t createTime) const noexcept;

    struct LayeredRefusalKey {
        uint32_t pid = 0;
        uint64_t processCreateTime = 0;
    };

    WindowMoverConfig config_{};
    std::unique_ptr<JournalStore> journal_;
    std::unordered_map<HWND, WindowJournalEntry> hidden_;
    std::unordered_map<HWND, std::vector<HWND>> ownedHiddenWith_;
    std::unordered_map<HWND, LayeredRefusalKey> layeredRefused_;
    std::unordered_map<HWND, LayeredRefusalKey> layeredPaintVerified_;
    size_t dryRunPlanned_ = 0;
    CrashInjectionPoint crashPoint_ = CrashInjectionPoint::None;
    CrashCallback crashCallback_;
    bool crashArmed_ = false;
    bool snapTemporarilyDisabled_ = false;
    int snapOrigStateSaved_ = -1;
};

} // namespace stagedeck::win
