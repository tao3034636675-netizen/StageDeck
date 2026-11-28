#include "window/RecoveryJournal.h"

#include "common/Logger.h"
#include "common/Utf8.h"
#include "window/SafeCalls.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace stagedeck::win {

namespace {

constexpr char kHeaderTagV1[] = "STAGEDECK_JOURNAL_V1";
constexpr char kHeaderTagV2[] = "STAGEDECK_JOURNAL_V2";
constexpr size_t kMaxJournalBytes = 16u * 1024u * 1024u;
constexpr size_t kRestoreChunk = 16;      // Windows handled in parallel after the visibility step.
constexpr DWORD kPositionPollMaxMs = 250; // Asynchronous moves need a moment before the readback.
constexpr int64_t kOurLayerBits = WS_EX_LAYERED | WS_EX_TRANSPARENT;

constexpr std::array<uint32_t, 256> makeCrc32Table() noexcept {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256u; ++i) {
        uint32_t c = i;
        for (int b = 0; b < 8; ++b) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        t[i] = c;
    }
    return t;
}

constexpr auto kCrc32Table = makeCrc32Table();

uint32_t crc32Update(uint32_t crc, const uint8_t* data, size_t len) noexcept {
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc = kCrc32Table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return ~crc;
}

std::string hex8(uint32_t v) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out(8, '0');
    for (int i = 7; i >= 0; --i) {
        out[static_cast<size_t>(i)] = kHex[v & 0xFu];
        v >>= 4;
    }
    return out;
}

bool sameKey(const WindowJournalEntry& a, const WindowJournalEntry& b) noexcept {
    return a.hwnd == b.hwnd && a.pid == b.pid && a.processCreateTime == b.processCreateTime;
}

// ---- Text format -------------------------------------------------------------------------------------------

std::vector<std::string_view> splitBySpace(std::string_view s) {
    std::vector<std::string_view> out;
    out.reserve(34);
    size_t pos = 0;
    while (true) {
        const size_t sp = s.find(' ', pos);
        if (sp == std::string_view::npos) {
            out.push_back(s.substr(pos));
            return out;
        }
        out.push_back(s.substr(pos, sp - pos));
        pos = sp + 1;
    }
}

template <typename T>
bool parseNum(std::string_view s, T& out, int base = 10) {
    const auto r = std::from_chars(s.data(), s.data() + s.size(), out, base);
    return r.ec == std::errc() && r.ptr == s.data() + s.size();
}

bool parseCrc(std::string_view s, uint32_t& out) {
    return s.size() == 8 && parseNum(s, out, 16);
}

template <typename T>
void appendNum(std::string& s, T v) {
    s.push_back(' ');
    char buf[32];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    if (ec == std::errc()) {
        s.append(buf, static_cast<size_t>(ptr - buf));
    }
}

void appendHexU64(std::string& s, uint64_t v) {
    s.push_back(' ');
    char buf[24];
    static constexpr char kHex[] = "0123456789ABCDEF";
    size_t n = 0;
    if (v == 0) {
        buf[n++] = '0';
    } else {
        while (v != 0) {
            buf[n++] = kHex[v & 0xFu];
            v >>= 4;
        }
        std::reverse(buf, buf + n);
    }
    s.append(buf, n);
}

void appendRect(std::string& s, const RectPx& r) {
    appendNum(s, r.left);
    appendNum(s, r.top);
    appendNum(s, r.right);
    appendNum(s, r.bottom);
}

std::string formatEntryLine(size_t seq, const WindowJournalEntry& e) {
    std::string s;
    s.reserve(256);
    s.append("ENTRY");
    appendNum(s, seq);
    appendHexU64(s, e.hwnd);
    appendNum(s, e.pid);
    appendNum(s, e.threadId);
    appendNum(s, e.processCreateTime);
    s.push_back(' ');
    s.append(safe::encodeClassName(e.className));
    appendNum(s, e.exStyle);
    appendNum(s, e.appliedBits);
    appendNum(s, e.wasLayered);
    appendNum(s, e.hasLwa);
    appendNum(s, e.lwaColorKey);
    appendNum(s, e.lwaAlpha);
    appendNum(s, e.lwaFlags);
    appendRect(s, e.origRect);
    appendRect(s, e.hiddenRect);
    appendNum(s, e.placement.flags);
    appendNum(s, e.placement.showCmd);
    appendNum(s, e.placement.ptMinX);
    appendNum(s, e.placement.ptMinY);
    appendNum(s, e.placement.ptMaxX);
    appendNum(s, e.placement.ptMaxY);
    appendRect(s, e.placement.rcNormalPosition);
    appendNum(s, static_cast<uint32_t>(e.hideMethod));
    const uint32_t crc = computeCrc32(s.data(), s.size());
    s.push_back(' ');
    s.append(hex8(crc));
    return s;
}

// Reads consecutive numeric tokens; a single bad one makes the whole line invalid.
class TokenReader {
public:
    TokenReader(const std::vector<std::string_view>& toks, size_t start) : toks_(toks), pos_(start) {}
    template <typename T>
    TokenReader& num(T& out, int base = 10) {
        ok_ = ok_ && pos_ < toks_.size() && parseNum(toks_[pos_], out, base);
        ++pos_;
        return *this;
    }
    TokenReader& rect(RectPx& r) { return num(r.left).num(r.top).num(r.right).num(r.bottom); }
    TokenReader& className(std::wstring& out) {
        ok_ = ok_ && pos_ < toks_.size() && safe::decodeClassName(std::string(toks_[pos_]), out);
        ++pos_;
        return *this;
    }
    bool finished(size_t expectedTokens) const { return ok_ && pos_ == expectedTokens && toks_.size() == expectedTokens; }

private:
    const std::vector<std::string_view>& toks_;
    size_t pos_;
    bool ok_ = true;
};

bool parseV2EntryLine(std::string_view line, size_t& outSeq, WindowJournalEntry& out, std::string& outErr) {
    const size_t lastSpace = line.rfind(' ');
    uint32_t declaredCrc = 0;
    if (lastSpace == std::string_view::npos || !parseCrc(line.substr(lastSpace + 1), declaredCrc)) {
        outErr = "missing or malformed per-line CRC";
        return false;
    }
    // The CRC is checked before any number is believed.
    if (computeCrc32(line.data(), lastSpace) != declaredCrc) {
        outErr = "per-line CRC32 mismatch";
        return false;
    }
    const auto toks = splitBySpace(line.substr(0, lastSpace));
    WindowJournalEntry e{};
    unsigned long long seq = 0;
    uint32_t method = 0;
    TokenReader rd(toks, 1);
    rd.num(seq).num(e.hwnd, 16).num(e.pid).num(e.threadId).num(e.processCreateTime).className(e.className)
        .num(e.exStyle).num(e.appliedBits).num(e.wasLayered).num(e.hasLwa)
        .num(e.lwaColorKey).num(e.lwaAlpha).num(e.lwaFlags)
        .rect(e.origRect).rect(e.hiddenRect)
        .num(e.placement.flags).num(e.placement.showCmd)
        .num(e.placement.ptMinX).num(e.placement.ptMinY).num(e.placement.ptMaxX).num(e.placement.ptMaxY)
        .rect(e.placement.rcNormalPosition).num(method);
    if (!rd.finished(33) || toks[0] != "ENTRY") {
        outErr = "ENTRY field count or syntax";
        return false;
    }
    if (method > static_cast<uint32_t>(HideMethod::OffscreenSharedThumb)) {
        outErr = "invalid hideMethod";
        return false;
    }
    e.hideMethod = static_cast<HideMethod>(method);
    outSeq = static_cast<size_t>(seq);
    out = e;
    return true;
}

// V1 has no thread id, class name, hidden rectangle or applied bits. They are derived (bits) or left unknown.
bool parseV1EntryLine(std::string_view line, WindowJournalEntry& out, std::string& outErr) {
    const auto toks = splitBySpace(line);
    WindowJournalEntry e{};
    TokenReader rd(toks, 1);
    rd.num(e.hwnd, 16).num(e.pid).num(e.processCreateTime).num(e.exStyle)
        .num(e.wasLayered).num(e.hasLwa).num(e.lwaColorKey).num(e.lwaAlpha).num(e.lwaFlags)
        .rect(e.origRect).num(e.placement.flags).num(e.placement.showCmd)
        .num(e.placement.ptMinX).num(e.placement.ptMinY).num(e.placement.ptMaxX).num(e.placement.ptMaxY)
        .rect(e.placement.rcNormalPosition);
    if (!rd.finished(24) || toks[0] != "ENTRY") {
        outErr = "V1 ENTRY field count or syntax";
        return false;
    }
    if (e.isUlw()) {
        e.hideMethod = HideMethod::OffscreenSharedThumb;
        e.hiddenRect = RectPx{}; // Unknown; "not on any monitor" decides instead.
    } else {
        e.hideMethod = HideMethod::LayeredTransparent;
        e.hiddenRect = e.origRect;
        e.appliedBits = kOurLayerBits & ~e.exStyle;
    }
    out = e;
    return true;
}

// ---- Raw file access ---------------------------------------------------------------------------------------

bool readRawBytes(const std::wstring& path, std::string& out, DWORD& outErr) {
    out.clear();
    outErr = ERROR_SUCCESS;
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 5; ++attempt) {
        h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) break;
        outErr = GetLastError();
        if (outErr != ERROR_SHARING_VIOLATION && outErr != ERROR_ACCESS_DENIED) return false;
        Sleep(20); // Another process may be replacing or scanning the file right now.
    }
    if (h == INVALID_HANDLE_VALUE) return false;
    outErr = ERROR_SUCCESS;

    LARGE_INTEGER fileSz{};
    if (GetFileSizeEx(h, &fileSz)) {
        if (fileSz.QuadPart > static_cast<LONGLONG>(kMaxJournalBytes)) {
            CloseHandle(h);
            outErr = ERROR_FILE_TOO_LARGE;
            return false;
        }
        if (fileSz.QuadPart > 0) {
            out.reserve(static_cast<size_t>(fileSz.QuadPart));
        }
    }

    bool ok = true;
    char buf[16384];
    while (true) {
        DWORD rd = 0;
        if (!ReadFile(h, buf, sizeof(buf), &rd, nullptr)) {
            outErr = GetLastError();
            ok = false;
            break;
        }
        if (rd == 0) break;
        out.append(buf, rd);
        if (out.size() > kMaxJournalBytes) {
            outErr = ERROR_FILE_TOO_LARGE;
            ok = false;
            break;
        }
    }
    CloseHandle(h);
    return ok;
}

// Atomic replacement that also works while another process has the target open with FILE_SHARE_DELETE.
bool renameOver(HANDLE tmpFile, const std::wstring& target) {
    wchar_t fullStack[512];
    std::wstring fullHeap;
    const wchar_t* fullPtr = target.c_str();
    size_t fullLen = target.size();
    const DWORD got = GetFullPathNameW(target.c_str(), static_cast<DWORD>(std::size(fullStack)), fullStack, nullptr);
    if (got > 0 && got < std::size(fullStack)) {
        fullPtr = fullStack;
        fullLen = got;
    } else if (got >= std::size(fullStack)) {
        fullHeap.assign(got, L'\0');
        const DWORD got2 = GetFullPathNameW(target.c_str(), got, fullHeap.data(), nullptr);
        if (got2 > 0 && got2 < got) {
            fullHeap.resize(got2);
            fullPtr = fullHeap.c_str();
            fullLen = got2;
        }
    }
    const size_t bytes = sizeof(FILE_RENAME_INFO) + fullLen * sizeof(wchar_t);
    uint64_t stackBuf[140]{}; // 1120 bytes aligned for FILE_RENAME_INFO
    std::vector<uint64_t> heapBuf;
    FILE_RENAME_INFO* info = nullptr;
    if (bytes <= sizeof(stackBuf)) {
        info = reinterpret_cast<FILE_RENAME_INFO*>(stackBuf);
    } else {
        heapBuf.resize(bytes / sizeof(uint64_t) + 1);
        info = reinterpret_cast<FILE_RENAME_INFO*>(heapBuf.data());
    }
    info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    info->FileNameLength = static_cast<DWORD>(fullLen * sizeof(wchar_t));
    std::copy_n(fullPtr, fullLen, info->FileName);
    if (!SetFileInformationByHandle(tmpFile, FileRenameInfoEx, info, static_cast<DWORD>(bytes))) return false;
    FlushFileBuffers(tmpFile);
    return true;
}

bool writeFileAtomicThrough(const std::wstring& path, const std::string& data) {
    static std::atomic<unsigned> counter{ 0 };
    const std::wstring tmp = path + L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(++counter);
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PATH_NOT_FOUND) {
        std::error_code ec;
        const std::filesystem::path p(path);
        if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
        h = CreateFileW(tmp.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    }
    if (h == INVALID_HANDLE_VALUE) return false;
    size_t total = 0;
    bool ok = true;
    while (ok && total < data.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - total, 64 * 1024));
        DWORD written = 0;
        ok = WriteFile(h, data.data() + total, chunk, &written, nullptr) && written > 0;
        total += written;
    }
    ok = ok && FlushFileBuffers(h);
    const bool renamed = ok && renameOver(h, path);
    CloseHandle(h);
    if (renamed) return true;
    // File systems without POSIX rename.
    for (int attempt = 0; ok && attempt < 10; ++attempt) {
        if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        const DWORD err = GetLastError();
        if (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED) break;
        Sleep(20);
    }
    DeleteFileW(tmp.c_str());
    return false;
}

bool deleteJournalFile(const std::wstring& path) {
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (DeleteFileW(path.c_str())) return true;
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return true;
        if (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED) return false;
        Sleep(20);
    }
    return false;
}

// ---- Lock --------------------------------------------------------------------------------------------------

class JournalLock {
public:
    JournalLock(const std::wstring& lockName, DWORD timeoutMs) {
        h_ = CreateMutexW(nullptr, FALSE, lockName.c_str());
        if (!h_) return;
        const DWORD r = WaitForSingleObject(h_, timeoutMs);
        held_ = (r == WAIT_OBJECT_0 || r == WAIT_ABANDONED);
    }
    ~JournalLock() {
        if (held_) ReleaseMutex(h_);
        if (h_) CloseHandle(h_);
    }
    JournalLock(const JournalLock&) = delete;
    JournalLock& operator=(const JournalLock&) = delete;
    bool held() const noexcept { return held_; }

private:
    HANDLE h_ = nullptr;
    bool held_ = false;
};

// Copies the damaged file aside without ever replacing an earlier archive. Caller holds the lock.
bool archiveDamaged(const std::wstring& path, std::wstring& outArchive) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t stamp[64]{};
    swprintf_s(stamp, L".corrupt.%04u%02u%02u-%02u%02u%02u-%lu-", st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond, static_cast<unsigned long>(GetCurrentProcessId()));
    for (int n = 0; n < 1000; ++n) {
        const std::wstring target = path + stamp + std::to_wstring(n);
        if (CopyFileW(path.c_str(), target.c_str(), TRUE)) {
            outArchive = target;
            return true;
        }
        if (GetLastError() != ERROR_FILE_EXISTS) return false;
    }
    return false;
}

// What mutate() works on. The edit returns Ok when the file must be rewritten, anything else leaves it untouched.
struct JournalContent {
    std::vector<WindowJournalEntry> entries;
    int snap = -1;
};

JournalOp mutate(const std::wstring& path, const std::wstring& lockName, DWORD lockTimeoutMs,
    const std::function<JournalOp(JournalContent&)>& edit, std::wstring* outArchive = nullptr) {
    const JournalLock lock(lockName, lockTimeoutMs);
    if (!lock.held()) return JournalOp::Busy;

    const JournalReadResult r = readJournalFile(path);
    if (r.status == JournalStatus::IoError) return JournalOp::IoError;

    JournalContent c;
    c.entries = r.entries;
    c.snap = r.snapTrusted ? r.snapOrigState : -1;
    const JournalOp op = edit(c);
    if (op != JournalOp::Ok) return op;

    std::wstring archive;
    if (r.status == JournalStatus::Damaged) {
        if (!archiveDamaged(path, archive)) {
            SD_LOG_ERROR("journal", "Damaged journal could not be archived; refusing to write");
            return JournalOp::ArchiveFailed;
        }
        SD_LOG_WARN("journal", "Damaged journal archived, %zu entries kept", r.entries.size());
        if (outArchive) *outArchive = archive;
    }
    const bool written = (c.entries.empty() && c.snap < 0) ? deleteJournalFile(path)
                                                           : writeJournalFileAtomic(path, c.entries, r.generation + 1, c.snap);
    if (written) return JournalOp::Ok;
    if (!archive.empty() && readJournalFile(path).status == JournalStatus::Damaged) {
        // The damaged file itself is still there, so the copy is no evidence we need; retries would pile up copies.
        DeleteFileW(archive.c_str());
        if (outArchive) outArchive->clear();
    }
    return JournalOp::IoError;
}

// ---- Restore -----------------------------------------------------------------------------------------------

struct FinishInput {
    WindowJournalEntry entry;
    safe::OurState state = safe::OurState::NotOurs;
    int64_t clearBits = 0;
    bool alphaFailed = false;
    DWORD pollMs = kPositionPollMaxMs;
    std::shared_ptr<const std::vector<safe::MonitorRects>> monitors;
};

bool writeExStyle(HWND hwnd, int64_t value) {
    SetLastError(0);
    const LONG_PTR prev = SetWindowLongPtrW(hwnd, GWL_EXSTYLE, static_cast<LONG_PTR>(value));
    return prev != 0 || GetLastError() == 0;
}

bool callPlacement(HWND hwnd, WINDOWPLACEMENT wp) {
    wp.flags |= WPF_ASYNCWINDOWPLACEMENT;
    return SetWindowPlacement(hwnd, &wp) != FALSE;
}

WINDOWPLACEMENT toNative(const WindowPlacementSnapshot& s) {
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    wp.flags = s.flags;
    wp.showCmd = s.showCmd;
    wp.ptMinPosition = POINT{ s.ptMinX, s.ptMinY };
    wp.ptMaxPosition = POINT{ s.ptMaxX, s.ptMaxY };
    wp.rcNormalPosition = RECT{ s.rcNormalPosition.left, s.rcNormalPosition.top,
        s.rcNormalPosition.right, s.rcNormalPosition.bottom };
    return wp;
}

// The rcNormalPosition to write for this window: the recorded one, pulled into view when its monitor is gone.
RectPx normalPositionToRestore(const WindowJournalEntry& e, bool toolWindow,
    const std::vector<safe::MonitorRects>& monitors) {
    const RectPx screen = safe::workspaceToScreen(e.placement.rcNormalPosition, toolWindow);
    const RectPx reachable = safe::reachableRect(screen, monitors);
    return reachable == screen ? e.placement.rcNormalPosition : safe::screenToWorkspace(reachable, toolWindow);
}

// Moves the window back. Returns the rectangle it should end up with, or nothing when the rectangle is not checked.
std::optional<RectPx> moveBack(HWND hwnd, const WindowJournalEntry& e, const RectPx& cur,
    const std::vector<safe::MonitorRects>& monitors) {
    int64_t ex = 0;
    safe::readExStyle(hwnd, ex);
    const bool tool = (ex & WS_EX_TOOLWINDOW) != 0;
    const bool zoomed = IsZoomed(hwnd) != FALSE;
    const bool wasZoomed = e.placement.showCmd == SW_SHOWMAXIMIZED;

    if (IsIconic(hwnd)) {
        // Minimized while hidden: only where it will come back to has to be fixed. SW_SHOWMINNOACTIVE never activates.
        WINDOWPLACEMENT wp{};
        wp.length = sizeof(wp);
        if (GetWindowPlacement(hwnd, &wp)) {
            const RectPx n = normalPositionToRestore(e, tool, monitors);
            wp.rcNormalPosition = RECT{ n.left, n.top, n.right, n.bottom };
            wp.showCmd = IsWindowVisible(hwnd) ? SW_SHOWMINNOACTIVE : SW_HIDE;
            callPlacement(hwnd, wp);
        }
        return std::nullopt;
    }
    if (zoomed != wasZoomed) {
        // The program changed its own show state meanwhile: go back to the recorded one, with a reachable normal position.
        WINDOWPLACEMENT wp = toNative(e.placement);
        const RectPx n = normalPositionToRestore(e, tool, monitors);
        wp.rcNormalPosition = RECT{ n.left, n.top, n.right, n.bottom };
        if (!IsWindowVisible(hwnd)) {
            wp.showCmd = SW_HIDE;
        } else {
            wp.showCmd = wasZoomed ? SW_SHOWMAXIMIZED : SW_SHOWNOACTIVATE;
        }
        callPlacement(hwnd, wp);
        return safe::reachableRect(e.origRect, monitors);
    }

    RectPx target = safe::reachableRect(e.origRect, monitors);
    if (zoomed && !(target == e.origRect)) {
        // Its monitor is gone: fill the nearest work area, and make "restore down" land in view as well.
        // SW_SHOWNA keeps the maximized state and does not activate.
        const RECT rc{ e.origRect.left, e.origRect.top, e.origRect.right, e.origRect.bottom };
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        HMONITOR mon = MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
        if (mon && GetMonitorInfoW(mon, &mi)) {
            target = RectPx{ mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom };
        }
        WINDOWPLACEMENT wp{};
        wp.length = sizeof(wp);
        const RectPx n = normalPositionToRestore(e, tool, monitors);
        if (GetWindowPlacement(hwnd, &wp) && !(n == e.placement.rcNormalPosition)) {
            wp.rcNormalPosition = RECT{ n.left, n.top, n.right, n.bottom };
            wp.showCmd = IsWindowVisible(hwnd) ? SW_SHOWNA : SW_HIDE;
            callPlacement(hwnd, wp);
        }
    }
    if (!(cur == target)) {
        // Never SWP_SHOWWINDOW: a window its own program hid meanwhile must stay hidden.
        SetWindowPos(hwnd, nullptr, target.left, target.top, target.width(), target.height(),
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING | SWP_ASYNCWINDOWPOS);
    }
    return target;
}

// Everything after the visibility step: bits, position, readback. Runs under a timeout; every step may be the stuck one.
RestoreResult finishRestore(const FinishInput& in, const safe::CallContext& ctx) {
    const WindowJournalEntry& e = in.entry;
    const HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(e.hwnd));
    RestoreResult res;
    res.entry = e;
    const auto done = [&](RestoreOutcome o, std::string why) {
        res.outcome = o;
        res.reason = std::move(why);
        return res;
    };

    if (e.hideMethod == HideMethod::LayeredTransparent) {
        // Nothing else helps a window that was layered before: LAYERED stays, so alpha 0 keeps it invisible.
        if (in.alphaFailed && e.wasLayered) return done(RestoreOutcome::FailedLive, "alpha could not be restored");
        int64_t ex = 0;
        if (!safe::readExStyle(hwnd, ex)) {
            return done(IsWindow(hwnd) ? RestoreOutcome::FailedLive : RestoreOutcome::SkippedGone, "extended style unreadable");
        }
        if ((ex & in.clearBits) != 0) {
            writeExStyle(hwnd, ex & ~in.clearBits);
            if (ctx.cancelled.load()) return res;
            // Notify DWM / window frame that extended style bits changed (prevents stale hit-test / blank Chromium frames).
            SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                SWP_NOOWNERZORDER | SWP_FRAMECHANGED | SWP_ASYNCWINDOWPOS);
            RedrawWindow(hwnd, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
        }
        if (!safe::readExStyle(hwnd, ex)) {
            return done(IsWindow(hwnd) ? RestoreOutcome::FailedLive : RestoreOutcome::SkippedGone, "window lost while restoring");
        }
        if ((ex & in.clearBits) != 0) return done(RestoreOutcome::FailedLive, "our extended-style bits did not clear");
        if (e.hasLwa && (e.lwaFlags & LWA_ALPHA) && e.lwaAlpha != 0) {
            BYTE alpha = 255;
            DWORD flags = 0;
            if (GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) && (flags & LWA_ALPHA) && alpha == 0) {
                return done(RestoreOutcome::FailedLive, "still at alpha 0");
            }
        }
    }

    if (e.moved()) {
        RectPx cur{};
        if (!safe::readWindowRect(hwnd, cur)) {
            return done(IsWindow(hwnd) ? RestoreOutcome::FailedLive : RestoreOutcome::SkippedGone, "rectangle unreadable");
        }
        std::vector<safe::MonitorRects> localMonitors;
        const auto& monitors = in.monitors ? *in.monitors : (localMonitors = safe::enumerateMonitors());
        const bool ours = e.hideMethod == HideMethod::OffscreenSharedThumb || cur == e.hiddenRect ||
            (!monitors.empty() && !safe::intersectsAnyMonitor(cur, monitors));
        if (!ours) return done(RestoreOutcome::RestoredInexact, "program moved its own window; left there");

        if (ctx.cancelled.load()) return res;
        const std::optional<RectPx> target = moveBack(hwnd, e, cur, monitors);
        if (ctx.cancelled.load()) return res;

        if (target) {
            const ULONGLONG until = GetTickCount64() + in.pollMs;
            RectPx now{};
            bool readable = false;
            while (true) {
                readable = safe::readWindowRect(hwnd, now);
                if (!readable || safe::maxRectDiffPx(now, *target) <= 2) break;
                if (GetTickCount64() >= until || ctx.cancelled.load()) break;
                Sleep(5);
            }
            if (!readable) {
                return done(IsWindow(hwnd) ? RestoreOutcome::FailedLive : RestoreOutcome::SkippedGone, "rectangle unreadable");
            }
            if (e.hideMethod == HideMethod::OffscreenSharedThumb) {
                const bool stillAway = monitors.empty() ? now == e.hiddenRect : !safe::intersectsAnyMonitor(now, monitors);
                if (stillAway && !IsIconic(hwnd)) return done(RestoreOutcome::FailedLive, "still off-screen");
            }
            if (safe::maxRectDiffPx(now, *target) > 2) return done(RestoreOutcome::RestoredInexact, "position differs after move");
            if (!(*target == e.origRect)) return done(RestoreOutcome::RestoredInexact, "moved into a visible work area");
        }
    }
    return done(RestoreOutcome::Restored, in.state == safe::OurState::LayeredBitsOnly
        ? "already visible, only our TRANSPARENT bit was cleared; alpha and LAYERED kept" : "ok");
}

// First step for one window. Nothing here depends on the target's message loop.
// Returns a finished result, or fills outWork for finishRestore.
std::optional<RestoreResult> beginRestore(const WindowJournalEntry& e, FinishInput& outWork) {
    const HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(e.hwnd));
    RestoreResult r;
    r.entry = e;
    const auto finish = [&](RestoreOutcome o, std::string why) {
        r.outcome = o;
        r.reason = std::move(why);
        return r;
    };
    std::string why;
    switch (safe::checkIdentity(e, &why)) {
    case safe::IdentityCheck::Gone: return finish(RestoreOutcome::SkippedGone, why);
    case safe::IdentityCheck::Unverifiable: return finish(RestoreOutcome::SkippedUnverifiable, why);
    case safe::IdentityCheck::Same: break;
    }
    // An unfinished earlier call may still change the window, so its current state proves nothing.
    if (safe::hasPendingCall(hwnd)) return finish(RestoreOutcome::FailedLive, "an earlier call to this window is still stuck");

    outWork.entry = e;
    outWork.state = safe::classifyOurState(hwnd, e, &outWork.clearBits);
    if (outWork.state == safe::OurState::NotOurs) return finish(RestoreOutcome::AlreadyFine, "not in a state we caused");

    if (outWork.state == safe::OurState::LayeredFull) {
        // Rule: GetLayeredWindowAttributes must have succeeded right before every SetLayeredWindowAttributes.
        COLORREF key = 0;
        BYTE alpha = 255;
        DWORD flags = 0;
        const bool canSet = safe::readLayeredAttributes(hwnd, key, alpha, flags) && (flags & LWA_ALPHA) && alpha == 0;
        const BOOL ok = canSet && (e.wasLayered
            ? SetLayeredWindowAttributes(hwnd, e.lwaColorKey, static_cast<BYTE>(e.lwaAlpha), e.lwaFlags)
            : SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA));
        if (!ok) {
            // Someone else may have restored it between the two calls; that is not a failure.
            outWork.alphaFailed = safe::readLayeredAttributes(hwnd, key, alpha, flags) && (flags & LWA_ALPHA) && alpha == 0;
        }
    }
    return std::nullopt;
}

} // namespace

uint32_t computeCrc32(const void* data, size_t len) noexcept {
    if (!data || len == 0) return 0;
    return crc32Update(0u, static_cast<const uint8_t*>(data), len);
}

bool getProcessCreationTime64(DWORD pid, uint64_t& outTime) noexcept {
    outTime = 0;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return false;
    FILETIME ct{}, et{}, kt{}, ut{};
    const BOOL ok = GetProcessTimes(hProc, &ct, &et, &kt, &ut);
    CloseHandle(hProc);
    if (!ok) return false;
    ULARGE_INTEGER u{};
    u.LowPart = ct.dwLowDateTime;
    u.HighPart = ct.dwHighDateTime;
    outTime = u.QuadPart;
    return outTime != 0;
}

bool outcomeClearsEntry(RestoreOutcome o) noexcept {
    switch (o) {
    case RestoreOutcome::Restored:
    case RestoreOutcome::RestoredInexact:
    case RestoreOutcome::AlreadyFine:
    case RestoreOutcome::SkippedGone:
        return true;
    case RestoreOutcome::SkippedUnverifiable:
    case RestoreOutcome::FailedLive:
        return false;
    }
    return false;
}

const char* outcomeName(RestoreOutcome o) noexcept {
    switch (o) {
    case RestoreOutcome::Restored: return "Restored";
    case RestoreOutcome::RestoredInexact: return "RestoredInexact";
    case RestoreOutcome::AlreadyFine: return "AlreadyFine";
    case RestoreOutcome::SkippedGone: return "SkippedGone";
    case RestoreOutcome::SkippedUnverifiable: return "SkippedUnverifiable";
    case RestoreOutcome::FailedLive: return "FailedLive";
    }
    return "Unknown";
}

SnapSettingAccess realSnapSettingAccess() {
    SnapSettingAccess a;
    a.get = []() -> int {
        BOOL v = FALSE;
        if (!SystemParametersInfoW(SPI_GETWINARRANGING, 0, &v, 0)) return -1;
        return v ? 1 : 0;
    };
    a.set = [](int v) -> bool {
        return SystemParametersInfoW(SPI_SETWINARRANGING, static_cast<UINT>(v),
            reinterpret_cast<PVOID>(static_cast<uintptr_t>(v)), 0) != FALSE;
    };
    return a;
}

bool captureWindowJournalEntry(HWND hwnd, WindowJournalEntry& out, HideMethod method, std::string* outReason) {
    const auto fail = [&](const char* why) {
        if (outReason) *outReason = why;
        out = {};
        return false;
    };
    out = {};
    if (!hwnd || !IsWindow(hwnd)) return fail("invalid window");

    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (tid == 0 || pid == 0) return fail("thread/process id unreadable");
    uint64_t created = 0;
    if (!getProcessCreationTime64(pid, created)) return fail("process start time unreadable");
    wchar_t cls[257]{};
    if (GetClassNameW(hwnd, cls, 257) <= 0) return fail("class name unreadable");
    int64_t ex = 0;
    if (!safe::readExStyle(hwnd, ex)) return fail("extended style unreadable");
    COLORREF key = 0;
    BYTE alpha = 255;
    DWORD lwaFlags = 0;
    const bool haveLwa = (ex & WS_EX_LAYERED) && GetLayeredWindowAttributes(hwnd, &key, &alpha, &lwaFlags);
    if (haveLwa && (ex & WS_EX_TRANSPARENT)) {
        if ((lwaFlags & LWA_ALPHA) && alpha == 0) {
            return fail("window already looks hidden (LAYERED+TRANSPARENT+alpha 0)");
        }
        if (lwaFlags == 0) {
            return fail("window looks like a half-done hide (LAYERED+TRANSPARENT without attributes)");
        }
    }
    RectPx rc{};
    if (!safe::readWindowRect(hwnd, rc)) return fail("rectangle unreadable");
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (!GetWindowPlacement(hwnd, &wp)) return fail("window placement unreadable");

    out.hwnd = reinterpret_cast<uintptr_t>(hwnd);
    out.pid = pid;
    out.threadId = tid;
    out.processCreateTime = created;
    out.className = cls;
    out.exStyle = ex;
    out.wasLayered = (ex & WS_EX_LAYERED) ? 1 : 0;
    if (haveLwa && lwaFlags != 0) { // Flags 0: not decided yet, treated like ULW (never SetLayeredWindowAttributes).
        out.hasLwa = 1;
        out.lwaColorKey = key;
        out.lwaAlpha = alpha;
        out.lwaFlags = lwaFlags;
    }
    out.appliedBits = method == HideMethod::LayeredTransparent ? (kOurLayerBits & ~ex) : 0;
    out.origRect = rc;
    out.hiddenRect = rc;
    out.placement.flags = wp.flags;
    out.placement.showCmd = wp.showCmd;
    out.placement.ptMinX = wp.ptMinPosition.x;
    out.placement.ptMinY = wp.ptMinPosition.y;
    out.placement.ptMaxX = wp.ptMaxPosition.x;
    out.placement.ptMaxY = wp.ptMaxPosition.y;
    out.placement.rcNormalPosition = RectPx{ wp.rcNormalPosition.left, wp.rcNormalPosition.top,
        wp.rcNormalPosition.right, wp.rcNormalPosition.bottom };
    out.hideMethod = method;
    if (outReason) outReason->clear();
    return true;
}

bool writeJournalFileAtomic(const std::wstring& path, const std::vector<WindowJournalEntry>& entries,
    uint64_t generation, int snapOrigState) {
    std::string payload;
    payload.reserve(entries.size() * 224u);
    for (size_t i = 0; i < entries.size(); ++i) {
        payload += formatEntryLine(i, entries[i]);
        payload.push_back('\n');
    }
    const std::string payloadCrc = hex8(computeCrc32(payload.data(), payload.size()));
    std::string header = std::string(kHeaderTagV2) + " " + std::to_string(entries.size()) + " " + payloadCrc + " " +
        std::to_string(generation) + " " + std::to_string(snapOrigState);
    header += " " + hex8(computeCrc32(header.data(), header.size()));
    const std::string end = "END " + std::to_string(entries.size()) + " " + payloadCrc;
    std::string full;
    full.reserve(header.size() + payload.size() + end.size() + 2u);
    full.append(header);
    full.push_back('\n');
    full.append(payload);
    full.append(end);
    full.push_back('\n');
    return writeFileAtomicThrough(path, full);
}

JournalReadResult readJournalFile(const std::wstring& path) {
    JournalReadResult res{};
    std::string raw;
    DWORD winErr = ERROR_SUCCESS;
    if (!readRawBytes(path, raw, winErr)) {
        const bool missing = winErr == ERROR_FILE_NOT_FOUND || winErr == ERROR_PATH_NOT_FOUND;
        res.status = missing ? JournalStatus::NotFound : JournalStatus::IoError;
        if (!missing) res.errors.push_back("cannot read journal (winErr=" + std::to_string(winErr) + ")");
        return res;
    }

    bool damaged = false;
    const auto bad = [&](std::string why) {
        damaged = true;
        res.errors.push_back(std::move(why));
    };
    const auto finishStatus = [&]() {
        res.status = damaged ? JournalStatus::Damaged
                             : (res.entries.empty() ? JournalStatus::EmptyOk : JournalStatus::Ok);
    };

    struct RawLine {
        std::string_view text;
        bool complete = false;
    };
    std::vector<RawLine> lines;
    const std::string_view rawView(raw);
    for (size_t pos = 0; pos < rawView.size();) {
        const size_t nl = rawView.find('\n', pos);
        if (nl == std::string_view::npos) {
            lines.push_back({ rawView.substr(pos), false });
            break;
        }
        std::string_view sub = rawView.substr(pos, nl - pos);
        if (!sub.empty() && sub.back() == '\r') {
            sub.remove_suffix(1); // Not how we write it, but the entries can still be salvaged.
            bad("CR in line " + std::to_string(lines.size() + 1));
        }
        lines.push_back({ sub, true });
        pos = nl + 1;
    }
    if (lines.empty()) {
        bad("empty file");
        finishStatus();
        return res;
    }

    // Keyed by hwnd, pid and start time: the same handle may legitimately appear for an earlier, dead owner.
    const auto keepEntry = [&](const WindowJournalEntry& e, size_t lineNo) {
        const bool dup = std::any_of(res.entries.begin(), res.entries.end(),
            [&](const WindowJournalEntry& o) { return sameKey(o, e); });
        if (dup) {
            bad("duplicate entry on line " + std::to_string(lineNo));
        } else {
            res.entries.push_back(e);
        }
    };

    if (lines[0].text == kHeaderTagV1) {
        res.version = 1;
        for (size_t i = 0; i < lines.size(); ++i) {
            if (!lines[i].complete) {
                bad("V1 line without newline");
                continue;
            }
            if (i == 0 || lines[i].text.empty()) continue;
            WindowJournalEntry e{};
            std::string err;
            if (parseV1EntryLine(lines[i].text, e, err)) keepEntry(e, i + 1);
            else bad("line " + std::to_string(i + 1) + ": " + err);
        }
        if (res.entries.empty()) bad("V1 journal without entries");
        finishStatus();
        if (!damaged) res.status = JournalStatus::LegacyV1Ok;
        return res;
    }

    // Header. When it is missing or damaged, every line (the first one too) still gets a chance as ENTRY/END.
    size_t firstBodyLine = 0;
    uint64_t hdrCount = 0;
    uint32_t hdrPayloadCrc = 0;
    bool headerOk = false;
    if (lines[0].text.rfind("ENTRY ", 0) != 0 && lines[0].text.rfind("END ", 0) != 0) {
        firstBodyLine = 1;
        const auto toks = splitBySpace(lines[0].text);
        uint64_t gen = 0;
        int snap = -1;
        uint32_t declared = 0;
        const size_t lastSpace = lines[0].text.rfind(' ');
        if (lines[0].complete && toks.size() == 6 && toks[0] == kHeaderTagV2 && parseNum(toks[1], hdrCount) &&
            parseCrc(toks[2], hdrPayloadCrc) && parseNum(toks[3], gen) && parseNum(toks[4], snap) &&
            parseCrc(toks[5], declared) && computeCrc32(lines[0].text.data(), lastSpace) == declared) {
            headerOk = true;
            res.version = 2;
            res.declaredCount = static_cast<int>(std::min<uint64_t>(hdrCount, 0x7FFFFFFF));
            res.generation = gen;
            res.snapOrigState = snap;
        }
    }
    if (!headerOk) bad("header missing or damaged");

    uint32_t actualCrc = 0u;
    std::optional<std::pair<uint64_t, uint32_t>> end;
    size_t expectedSeq = 0;
    size_t entryLines = 0;
    static constexpr uint8_t kNlByte = static_cast<uint8_t>('\n');
    for (size_t i = firstBodyLine; i < lines.size(); ++i) {
        const std::string_view text = lines[i].text;
        const auto where = [&]() { return "line " + std::to_string(i + 1); };
        if (text.rfind("ENTRY ", 0) == 0) {
            actualCrc = crc32Update(actualCrc, reinterpret_cast<const uint8_t*>(text.data()), text.size());
            actualCrc = crc32Update(actualCrc, &kNlByte, 1u);
            ++entryLines;
            if (end) bad(where() + ": ENTRY after END");
            if (!lines[i].complete) bad(where() + ": truncated");
            size_t seq = 0;
            WindowJournalEntry e{};
            std::string err;
            // An unterminated last line can still carry a complete, CRC-verified entry.
            if (!parseV2EntryLine(text, seq, e, err)) {
                bad(where() + ": " + err);
                ++expectedSeq;
                continue;
            }
            if (seq != expectedSeq) bad(where() + ": sequence " + std::to_string(seq) + ", expected " + std::to_string(expectedSeq));
            expectedSeq = seq + 1;
            keepEntry(e, i + 1);
        } else if (text.rfind("END ", 0) == 0) {
            const auto toks = splitBySpace(text);
            uint64_t n = 0;
            uint32_t crc = 0;
            if (end) bad(where() + ": second END");
            else if (!lines[i].complete || toks.size() != 3 || !parseNum(toks[1], n) || !parseCrc(toks[2], crc)) bad(where() + ": malformed END");
            else end = std::make_pair(n, crc);
        } else {
            bad(where() + ": unexpected content");
        }
    }

    if (!end) bad("END trailer missing (truncated)");
    const bool endAgrees = headerOk && end && end->first == hdrCount && end->second == hdrPayloadCrc;
    if (headerOk) {
        if (end && !endAgrees) bad("END disagrees with header");
        if (entryLines != hdrCount) bad("entry count disagrees with header");
        if (actualCrc != hdrPayloadCrc) bad("payload CRC32 mismatch");
        if (res.snapOrigState < -1 || res.snapOrigState > 1) bad("snapOrigState out of range");
    }
    res.snapTrusted = endAgrees && res.snapOrigState >= -1 && res.snapOrigState <= 1;
    if (!res.snapTrusted) res.snapOrigState = -1;
    finishStatus();
    return res;
}

// ---- JournalStore ------------------------------------------------------------------------------------------

JournalStore::JournalStore(std::wstring path, SnapSettingAccess snap)
    : path_(std::move(path)), lockName_(safe::journalLockName(path_)), snap_(std::move(snap)) {}

JournalReadResult JournalStore::read() const {
    const JournalLock lock(lockName_, lockTimeoutMs_);
    JournalReadResult r = readJournalFile(path_);
    // Replacement is atomic, so a read without the lock is still a consistent snapshot. Rescue must not wait forever.
    r.lockUnavailable = !lock.held();
    if (r.lockUnavailable) r.errors.push_back("lock busy: read without it");
    return r;
}

JournalOp JournalStore::upsert(const WindowJournalEntry& e) {
    return mutate(path_, lockName_, lockTimeoutMs_, [&](JournalContent& c) {
        for (auto& o : c.entries) {
            if (sameKey(o, e)) {
                o = e;
                return JournalOp::Ok;
            }
        }
        c.entries.push_back(e);
        return JournalOp::Ok;
    });
}

JournalOp JournalStore::removeIfSame(const WindowJournalEntry& e) {
    return mutate(path_, lockName_, lockTimeoutMs_, [&](JournalContent& c) {
        for (auto it = c.entries.begin(); it != c.entries.end(); ++it) {
            if (!sameKey(*it, e)) continue;
            if (!(*it == e)) return JournalOp::Changed;
            c.entries.erase(it);
            return JournalOp::Ok;
        }
        return JournalOp::NotFound;
    });
}

JournalOp JournalStore::removeIfSameBatch(const std::vector<WindowJournalEntry>& entries) {
    if (entries.empty()) return JournalOp::NotFound;
    return mutate(path_, lockName_, lockTimeoutMs_, [&](JournalContent& c) {
        bool removedAny = false;
        bool sawChanged = false;
        for (const auto& target : entries) {
            for (auto it = c.entries.begin(); it != c.entries.end(); ++it) {
                if (!sameKey(*it, target)) continue;
                if (*it == target) {
                    c.entries.erase(it);
                    removedAny = true;
                } else {
                    sawChanged = true;
                }
                break;
            }
        }
        if (removedAny) return JournalOp::Ok;
        return sawChanged ? JournalOp::Changed : JournalOp::NotFound;
    });
}

JournalOp JournalStore::setSnapOrigState(int state) {
    if (state < -1 || state > 1) state = -1;
    return mutate(path_, lockName_, lockTimeoutMs_, [&](JournalContent& c) {
        c.snap = state;
        return JournalOp::Ok;
    });
}

JournalOp JournalStore::recoverSnapSetting(int expectedSnapState) {
    if (expectedSnapState < 0 || !snap_.get || !snap_.set) return JournalOp::NotFound;
    const int cur = snap_.get();
    const bool ok = cur == expectedSnapState || (cur >= 0 && snap_.set(expectedSnapState));
    if (!ok) {
        SD_LOG_WARN("journal", "Window-arranging setting could not be restored; kept for the next attempt");
        return JournalOp::IoError;
    }
    return mutate(path_, lockName_, lockTimeoutMs_, [&](JournalContent& c) {
        if (c.snap != expectedSnapState) return JournalOp::Changed;
        c.snap = -1;
        return JournalOp::Ok;
    });
}

namespace {

// Keeps the worst write result. Busy outranks ArchiveFailed: a record of a restored window may still be on disk.
void noteWriteBack(JournalOp& worst, JournalOp op) {
    const auto rank = [](JournalOp o) {
        switch (o) {
        case JournalOp::IoError: return 3;
        case JournalOp::Busy: return 2;
        case JournalOp::ArchiveFailed: return 1;
        default: return 0; // NotFound and Changed need nothing from us.
        }
    };
    if (rank(op) > rank(worst)) worst = op;
}

} // namespace

RecoverSummary JournalStore::recoverAll(const std::function<void(size_t done, size_t total)>& onProgress) {
    RecoverSummary sum{};
    sum.readResult = read();
    if (sum.readResult.status == JournalStatus::NotFound) return sum;
    if (sum.readResult.status == JournalStatus::IoError) {
        sum.writeBack = JournalOp::IoError;
        return sum;
    }

    bool archiveFailed = false;
    if (sum.readResult.status == JournalStatus::Damaged) {
        // Keep the evidence, then replace the file with what could be salvaged. If that fails, the windows still get
        // restored; only the file stays as it is.
        const JournalOp op = mutate(path_, lockName_, lockTimeoutMs_, [&](JournalContent& c) {
            sum.readResult.entries = c.entries;
            return JournalOp::Ok;
        }, &sum.archivedCorruptPath);
        noteWriteBack(sum.writeBack, op);
        archiveFailed = op == JournalOp::ArchiveFailed;
    }

    if (sum.readResult.snapTrusted && sum.readResult.snapOrigState >= 0) {
        const JournalOp snapOp = recoverSnapSetting(sum.readResult.snapOrigState);
        if (snapOp != JournalOp::IoError) {
            noteWriteBack(sum.writeBack, snapOp);
        }
    }

    sum.attempted = static_cast<int>(sum.readResult.entries.size());
    sum.results = restoreEntries(sum.readResult.entries, 600, onProgress);
    std::vector<WindowJournalEntry> cleared;
    cleared.reserve(sum.results.size());
    for (const auto& r : sum.results) {
        switch (r.outcome) {
        case RestoreOutcome::Restored:
        case RestoreOutcome::RestoredInexact: ++sum.restored; break;
        case RestoreOutcome::AlreadyFine: ++sum.alreadyFine; break;
        case RestoreOutcome::SkippedGone: ++sum.skippedGone; break;
        case RestoreOutcome::SkippedUnverifiable: ++sum.unverifiable; break;
        case RestoreOutcome::FailedLive: ++sum.failedLive; break;
        }
        if (outcomeClearsEntry(r.outcome)) {
            cleared.push_back(r.entry);
        }
    }
    bool lockBusy = false;
    if (!cleared.empty()) {
        const JournalOp op = removeIfSameBatch(cleared);
        noteWriteBack(sum.writeBack, op);
        lockBusy = (op == JournalOp::Busy);
    }
    if (!archiveFailed && !lockBusy && GetFileAttributesW(path_.c_str()) != INVALID_FILE_ATTRIBUTES) {
        // Nothing left at all (an empty file, for example): the file goes away.
        noteWriteBack(sum.writeBack, mutate(path_, lockName_, lockTimeoutMs_, [](JournalContent& c) {
            return c.entries.empty() && c.snap < 0 ? JournalOp::Ok : JournalOp::NotFound;
        }));
    }
    sum.journalDeleted = GetFileAttributesW(path_.c_str()) == INVALID_FILE_ATTRIBUTES &&
        GetLastError() == ERROR_FILE_NOT_FOUND;
    return sum;
}

// ---- Restore entry points ----------------------------------------------------------------------------------

std::vector<RestoreResult> restoreEntries(const std::vector<WindowJournalEntry>& entries, DWORD perWindowTimeoutMs,
    const std::function<void(size_t done, size_t total)>& onProgress) {
    std::vector<RestoreResult> results(entries.size());
    std::vector<std::pair<size_t, FinishInput>> work;
    size_t finished = 0;
    const auto report = [&](size_t idx, RestoreResult r) {
        const bool trouble = r.outcome == RestoreOutcome::FailedLive || r.outcome == RestoreOutcome::SkippedUnverifiable;
        if (trouble) {
            SD_LOG_WARN("journal", "Restore 0x%llX pid=%u: %s (%s)", static_cast<unsigned long long>(r.entry.hwnd),
                r.entry.pid, outcomeName(r.outcome), r.reason.c_str());
        } else {
            SD_LOG_INFO("journal", "Restore 0x%llX pid=%u: %s (%s)", static_cast<unsigned long long>(r.entry.hwnd),
                r.entry.pid, outcomeName(r.outcome), r.reason.c_str());
        }
        results[idx] = std::move(r);
        ++finished;
        if (onProgress) onProgress(finished, entries.size());
    };

    // Step 1: visibility of every window, before anything that could block.
    std::shared_ptr<const std::vector<safe::MonitorRects>> sharedMonitors;
    if (!entries.empty()) {
        sharedMonitors = std::make_shared<const std::vector<safe::MonitorRects>>(safe::enumerateMonitors());
    }
    for (size_t i = 0; i < entries.size(); ++i) {
        FinishInput in;
        in.pollMs = std::min<DWORD>(kPositionPollMaxMs, perWindowTimeoutMs / 2);
        in.monitors = sharedMonitors;
        if (auto r = beginRestore(entries[i], in)) report(i, std::move(*r));
        else work.emplace_back(i, std::move(in));
    }

    // Step 2: styles and positions, several windows at once so hung ones do not delay the others.
    struct Running {
        size_t idx = 0;
        safe::TimedCall call;
        std::shared_ptr<RestoreResult> result;
    };
    for (size_t base = 0; base < work.size(); base += kRestoreChunk) {
        const ULONGLONG deadline = GetTickCount64() + perWindowTimeoutMs;
        std::vector<Running> running;
        for (size_t k = base; k < std::min(work.size(), base + kRestoreChunk); ++k) {
            Running run;
            run.idx = work[k].first;
            run.result = std::make_shared<RestoreResult>();
            const HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(work[k].second.entry.hwnd));
            run.call = safe::TimedCall::start(hwnd, [in = work[k].second, out = run.result](const safe::CallContext& ctx) {
                *out = finishRestore(in, ctx);
            });
            running.push_back(std::move(run));
        }
        for (auto& run : running) {
            const ULONGLONG now = GetTickCount64();
            const DWORD left = now < deadline ? static_cast<DWORD>(deadline - now) : 0;
            if (run.call.wait(left)) {
                report(run.idx, *run.result);
                continue;
            }
            RestoreResult r; // The abandoned call owns run.result; it is not read here.
            r.entry = entries[run.idx];
            r.outcome = RestoreOutcome::FailedLive;
            r.reason = run.call.refused() ? "too many stuck calls" : "window did not answer in time";
            report(run.idx, std::move(r));
        }
    }
    return results;
}

RestoreResult restoreEntry(const WindowJournalEntry& e, DWORD perWindowTimeoutMs) {
    return restoreEntries({ e }, perWindowTimeoutMs)[0];
}

std::wstring getDefaultJournalPath(const std::wstring& instanceTag) {
    std::filesystem::path base;
    std::wstring buf(GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0), L'\0');
    const DWORD len = buf.empty() ? 0 : GetEnvironmentVariableW(L"LOCALAPPDATA", buf.data(), static_cast<DWORD>(buf.size()));
    if (len > 0 && len < buf.size()) {
        buf.resize(len);
        base = buf;
    } else {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        base = std::filesystem::path(exePath).parent_path();
    }
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    std::wstring name = L"recovery_v2_S" + std::to_wstring(session);
    if (!instanceTag.empty()) {
        name.push_back(L'_');
        for (const wchar_t c : instanceTag) {
            name.push_back(std::wstring_view(L"<>:\"/\\|?*").find(c) != std::wstring_view::npos || c < 0x20 ? L'_' : c);
        }
    }
    return (base / L"StageDeck" / (name + L".txt")).wstring();
}

} // namespace stagedeck::win
