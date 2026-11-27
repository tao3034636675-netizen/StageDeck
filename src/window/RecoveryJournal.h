#pragma once

#include "common/Types.h"

#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// See docs/phase1_contract.md sections 1 and 2.
namespace stagedeck::win {

struct WindowJournalEntry {
    uint64_t hwnd = 0;
    uint32_t pid = 0;
    uint32_t threadId = 0;
    uint64_t processCreateTime = 0; // FILETIME ticks; 0 is never written: a window without it is refused.
    std::wstring className;
    int64_t  exStyle = 0;           // Original extended style before we touched the window.
    int64_t  appliedBits = 0;       // Only the bits WE added; restore clears exactly these.
    int      wasLayered = 0;
    int      hasLwa = 0;
    uint32_t lwaColorKey = 0;
    uint32_t lwaAlpha = 255;
    uint32_t lwaFlags = 0;
    RectPx   origRect{};
    RectPx   hiddenRect{};          // Where we put it; equals origRect when the position was not changed.
    WindowPlacementSnapshot placement{};
    HideMethod hideMethod = HideMethod::None;

    bool operator==(const WindowJournalEntry&) const = default;
    bool isUlw() const noexcept { return wasLayered && !hasLwa; }
    bool moved() const noexcept { return !(hiddenRect == origRect); }
};

enum class JournalStatus { NotFound = 0, Ok, EmptyOk, LegacyV1Ok, Damaged, IoError };

struct JournalReadResult {
    JournalStatus status = JournalStatus::NotFound;
    bool lockUnavailable = false; // JournalStore::read read the atomic snapshot without its lock.
    int version = 0;
    int declaredCount = 0;
    uint64_t generation = 0;
    int snapOrigState = -1;
    bool snapTrusted = false; // Header CRC and END trailer both verified.
    std::vector<WindowJournalEntry> entries;
    std::vector<std::string> errors;
    bool isIntact() const noexcept {
        return status == JournalStatus::Ok || status == JournalStatus::EmptyOk || status == JournalStatus::LegacyV1Ok;
    }
};

enum class JournalOp { Ok = 0, Busy, IoError, ArchiveFailed, NotFound, Changed };

enum class RestoreOutcome {
    Restored = 0,
    RestoredInexact,      // Visible again, position off by more than 2 px.
    AlreadyFine,          // Not in a state we caused; left untouched.
    SkippedGone,          // Window or process no longer exists (or was recycled).
    SkippedUnverifiable,  // Identity could not be checked; entry must be kept.
    FailedLive,           // Window exists and is still hidden by us; entry must be kept.
};

// Entries with these outcomes no longer need a journal record.
bool outcomeClearsEntry(RestoreOutcome o) noexcept;
const char* outcomeName(RestoreOutcome o) noexcept;

struct RestoreResult {
    WindowJournalEntry entry;
    RestoreOutcome outcome = RestoreOutcome::FailedLive;
    std::string reason;
};

struct RecoverSummary {
    JournalReadResult readResult;
    std::vector<RestoreResult> results;
    int attempted = 0;
    int restored = 0;      // Restored + RestoredInexact
    int alreadyFine = 0;
    int skippedGone = 0;
    int unverifiable = 0;
    int failedLive = 0;
    bool journalDeleted = false;
    JournalOp writeBack = JournalOp::Ok;
    std::wstring archivedCorruptPath;
};

// Read/Write access to SPI_GET/SETWINARRANGING, replaceable so unit tests never touch the real system setting.
struct SnapSettingAccess {
    std::function<int()> get;          // returns 0/1, or -1 on failure
    std::function<bool(int)> set;
};
SnapSettingAccess realSnapSettingAccess();

class JournalStore {
public:
    explicit JournalStore(std::wstring path, SnapSettingAccess snap = realSnapSettingAccess());
    const std::wstring& path() const noexcept { return path_; }

    JournalReadResult read() const;                       // Lock held only while reading.
    JournalOp upsert(const WindowJournalEntry& e);        // Read-modify-write keyed by hwnd+pid+processCreateTime.
    JournalOp removeIfSame(const WindowJournalEntry& e);  // Removes only if the on-disk record is identical.
    JournalOp removeIfSameBatch(const std::vector<WindowJournalEntry>& entries); // Batched atomic remove of identical records.
    JournalOp setSnapOrigState(int state);
    JournalOp recoverSnapSetting(int expectedSnapState);

    // Restores everything on disk without holding the lock during restores, then removes the cleared entries in one batch.
    // Damaged files are archived first. Deletes the file only when nothing is left.
    RecoverSummary recoverAll(const std::function<void(size_t done, size_t total)>& onProgress = {});

    // Test seam: lock wait in ms (default 3000).
    void setLockTimeoutMs(DWORD ms) noexcept { lockTimeoutMs_ = ms; }

private:
    std::wstring path_;
    std::wstring lockName_;
    SnapSettingAccess snap_;
    DWORD lockTimeoutMs_ = 3000;
};

uint32_t computeCrc32(const void* data, size_t len) noexcept;
bool getProcessCreationTime64(DWORD pid, uint64_t& outTime) noexcept;

// Fails (returns false with reason) whenever any identity or placement field cannot be read,
// or the window already looks hidden by us (LAYERED + TRANSPARENT + alpha 0).
bool captureWindowJournalEntry(HWND hwnd, WindowJournalEntry& out, HideMethod method, std::string* outReason = nullptr);

// Low-level, lock-free file access used by JournalStore and by tests.
bool writeJournalFileAtomic(const std::wstring& path, const std::vector<WindowJournalEntry>& entries,
    uint64_t generation, int snapOrigState);
JournalReadResult readJournalFile(const std::wstring& path);

// Restores many windows: visibility of ALL of them first, then styles and positions. Never blocks on a hung window
// longer than perWindowTimeoutMs. Idempotent and safe to run concurrently from two processes.
std::vector<RestoreResult> restoreEntries(const std::vector<WindowJournalEntry>& entries, DWORD perWindowTimeoutMs = 600,
    const std::function<void(size_t done, size_t total)>& onProgress = {});
RestoreResult restoreEntry(const WindowJournalEntry& e, DWORD perWindowTimeoutMs = 600);

std::wstring getDefaultJournalPath(const std::wstring& instanceTag = L"");

} // namespace stagedeck::win
