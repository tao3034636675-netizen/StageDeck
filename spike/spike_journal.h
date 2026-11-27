#pragma once

#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace spike {

struct WindowJournalEntry {
    uint64_t hwnd = 0;
    DWORD pid = 0;
    uint64_t processCreateTime = 0; // FILETIME 100ns ticks; detects HWND recycling across processes.
    int64_t exStyle = 0;
    int wasLayered = 0;
    int hasLwa = 0;
    uint32_t lwaColorKey = 0;
    uint32_t lwaAlpha = 255;
    uint32_t lwaFlags = 0;
    RECT origRect{};
    WINDOWPLACEMENT placement{};
};

inline bool getProcessCreationTime64(DWORD pid, uint64_t& outTime) {
    outTime = 0;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return false;
    FILETIME ct{}, et{}, kt{}, ut{};
    BOOL ok = GetProcessTimes(hProc, &ct, &et, &kt, &ut);
    CloseHandle(hProc);
    if (!ok) return false;
    ULARGE_INTEGER u{};
    u.LowPart = ct.dwLowDateTime;
    u.HighPart = ct.dwHighDateTime;
    outTime = u.QuadPart;
    return true;
}

inline bool captureWindowJournalEntry(HWND hwnd, WindowJournalEntry& out) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    out = {};
    out.hwnd = reinterpret_cast<uintptr_t>(hwnd);
    GetWindowThreadProcessId(hwnd, &out.pid);
    getProcessCreationTime64(out.pid, out.processCreateTime);
    out.exStyle = static_cast<int64_t>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
    out.wasLayered = (out.exStyle & WS_EX_LAYERED) ? 1 : 0;
    if (out.wasLayered) {
        COLORREF key = 0;
        BYTE alpha = 255;
        DWORD flags = 0;
        if (GetLayeredWindowAttributes(hwnd, &key, &alpha, &flags)) {
            out.hasLwa = 1;
            out.lwaColorKey = static_cast<uint32_t>(key);
            out.lwaAlpha = static_cast<uint32_t>(alpha);
            out.lwaFlags = static_cast<uint32_t>(flags);
        }
    }
    GetWindowRect(hwnd, &out.origRect);
    out.placement.length = sizeof(WINDOWPLACEMENT);
    GetWindowPlacement(hwnd, &out.placement);
    return true;
}

// Atomically writes journal entries to disk with FlushFileBuffers + MoveFileExW(WRITE_THROUGH).
inline bool writeRecoveryJournalAtomic(const std::wstring& path, const std::vector<WindowJournalEntry>& entries) {
    std::wstring tmpPath = path + L".tmp";
    HANDLE hFile = CreateFileW(
        tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    std::string payload = "STAGEDECK_JOURNAL_V1\n";
    char line[512]{};
    for (const auto& e : entries) {
        int n = snprintf(line, sizeof(line),
            "ENTRY %llX %lu %llu %lld %d %d %u %u %u %ld %ld %ld %ld %u %u %ld %ld %ld %ld %ld %ld %ld %ld\n",
            static_cast<unsigned long long>(e.hwnd),
            static_cast<unsigned long>(e.pid),
            static_cast<unsigned long long>(e.processCreateTime),
            static_cast<long long>(e.exStyle),
            e.wasLayered, e.hasLwa,
            e.lwaColorKey, e.lwaAlpha, e.lwaFlags,
            e.origRect.left, e.origRect.top, e.origRect.right, e.origRect.bottom,
            static_cast<unsigned>(e.placement.flags),
            static_cast<unsigned>(e.placement.showCmd),
            e.placement.ptMinPosition.x, e.placement.ptMinPosition.y,
            e.placement.ptMaxPosition.x, e.placement.ptMaxPosition.y,
            e.placement.rcNormalPosition.left, e.placement.rcNormalPosition.top,
            e.placement.rcNormalPosition.right, e.placement.rcNormalPosition.bottom);
        if (n > 0) payload.append(line, static_cast<size_t>(n));
    }

    DWORD written = 0;
    BOOL ok = WriteFile(hFile, payload.data(), static_cast<DWORD>(payload.size()), &written, nullptr);
    if (ok) FlushFileBuffers(hFile);
    CloseHandle(hFile);
    if (!ok || written != payload.size()) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return MoveFileExW(tmpPath.c_str(), path.c_str(),
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

// Returns false when the file is missing, has no valid entry, or shows damage (truncated / unparsable ENTRY line).
// Entries that did parse are always kept in outEntries, so a caller may still restore them.
inline bool readRecoveryJournal(const std::wstring& path, std::vector<WindowJournalEntry>& outEntries) {
    outEntries.clear();
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return false;
    char line[512]{};
    bool damaged = false;
    while (fgets(line, sizeof(line), f)) {
        // The writer always ends lines with '\n'. Without this check a cut inside the last number
        // (e.g. "1820" -> "18") still yields 23 fields and would be applied as a wrong placement.
        const size_t len = strlen(line);
        if (len == 0 || line[len - 1] != '\n') {
            damaged = true;
            continue;
        }
        if (strncmp(line, "ENTRY ", 6) != 0) continue;
        WindowJournalEntry e{};
        e.placement.length = sizeof(WINDOWPLACEMENT);
        unsigned long long hwndVal = 0, ctimeVal = 0;
        unsigned long pidVal = 0;
        long long exVal = 0;
        unsigned flagsVal = 0, showVal = 0;
        int parsed = sscanf_s(line + 6,
            "%llX %lu %llu %lld %d %d %u %u %u %ld %ld %ld %ld %u %u %ld %ld %ld %ld %ld %ld %ld %ld",
            &hwndVal, &pidVal, &ctimeVal, &exVal,
            &e.wasLayered, &e.hasLwa,
            &e.lwaColorKey, &e.lwaAlpha, &e.lwaFlags,
            &e.origRect.left, &e.origRect.top, &e.origRect.right, &e.origRect.bottom,
            &flagsVal, &showVal,
            &e.placement.ptMinPosition.x, &e.placement.ptMinPosition.y,
            &e.placement.ptMaxPosition.x, &e.placement.ptMaxPosition.y,
            &e.placement.rcNormalPosition.left, &e.placement.rcNormalPosition.top,
            &e.placement.rcNormalPosition.right, &e.placement.rcNormalPosition.bottom);
        if (parsed == 23) {
            e.hwnd = hwndVal;
            e.pid = static_cast<DWORD>(pidVal);
            e.processCreateTime = ctimeVal;
            e.exStyle = exVal;
            e.placement.flags = flagsVal;
            e.placement.showCmd = showVal;
            outEntries.push_back(e);
        } else {
            damaged = true;
        }
    }
    fclose(f);
    return !damaged && !outEntries.empty();
}

inline bool restoreSingleJournalEntry(const WindowJournalEntry& e, std::string* outReason = nullptr) {
    HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(e.hwnd));
    if (!IsWindow(hwnd)) {
        if (outReason) *outReason = "HWND no longer exists";
        return false;
    }
    DWORD curPid = 0;
    GetWindowThreadProcessId(hwnd, &curPid);
    if (curPid != e.pid) {
        if (outReason) *outReason = "PID mismatch (HWND recycled)";
        return false;
    }
    uint64_t curCreateTime = 0;
    if (e.processCreateTime != 0 && getProcessCreationTime64(curPid, curCreateTime)) {
        if (curCreateTime != e.processCreateTime) {
            if (outReason) *outReason = "Process creation time mismatch (PID recycled)";
            return false;
        }
    }

    // 1. Restore layered attributes & extended window style safely.
    if (e.wasLayered) {
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, static_cast<LONG_PTR>(e.exStyle));
        if (e.hasLwa) {
            SetLayeredWindowAttributes(hwnd, static_cast<COLORREF>(e.lwaColorKey),
                static_cast<BYTE>(e.lwaAlpha), static_cast<DWORD>(e.lwaFlags));
        }
    } else {
        LONG_PTR curEx = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if (curEx & WS_EX_LAYERED) {
            SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
        }
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, static_cast<LONG_PTR>(e.exStyle));
    }

    // 2. Restore window placement & exact rect.
    WINDOWPLACEMENT wp = e.placement;
    wp.length = sizeof(WINDOWPLACEMENT);
    if (wp.showCmd == SW_SHOWMAXIMIZED) {
        SetWindowPos(hwnd, nullptr, e.origRect.left, e.origRect.top,
            e.origRect.right - e.origRect.left, e.origRect.bottom - e.origRect.top,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        SetWindowPlacement(hwnd, &wp);
        SetWindowPos(hwnd, nullptr, e.origRect.left, e.origRect.top,
            e.origRect.right - e.origRect.left, e.origRect.bottom - e.origRect.top,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    if (outReason) *outReason = "OK";
    return true;
}

} // namespace spike
