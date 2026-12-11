// Unit tests for RecoveryJournal, WindowMover, RescueService and SafeCalls.
// All windows belong to this process, are WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE and are never activated. They are either
// off-screen or fully transparent. No system setting and no default journal path is ever touched.
// "[B1]" etc. in a test name is the REVIEW_phase1.md item that the old implementation fails.
#include "common/Types.h"
#include "window/RecoveryJournal.h"
#include "window/RescueService.h"
#include "window/SafeCalls.h"
#include "window/WindowMover.h"
#include "window/WindowTracker.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace stagedeck;
using namespace stagedeck::win;

namespace {

int g_fail = 0;
int g_pass = 0;
int g_unverified = 0;
std::string g_test;

#define EXPECT(cond)                                                                      \
    do {                                                                                  \
        if (cond) {                                                                       \
            ++g_pass;                                                                     \
        } else {                                                                          \
            ++g_fail;                                                                     \
            printf("  FAIL [%s] line %d: %s\n", g_test.c_str(), __LINE__, #cond);         \
        }                                                                                 \
    } while (0)

void unverified(const char* why) {
    ++g_unverified;
    printf("  UNVERIFIED(未验证) [%s]: %s\n", g_test.c_str(), why);
}

bool haveMonitor() { return GetSystemMetrics(SM_CMONITORS) > 0; }

// ---- Files -------------------------------------------------------------------------------------------------

std::filesystem::path tempRoot() {
    static const std::filesystem::path root = [] {
        auto p = std::filesystem::temp_directory_path() / (L"sd_unit_recovery_" + std::to_wstring(GetCurrentProcessId()));
        std::filesystem::create_directories(p);
        return p;
    }();
    return root;
}

std::wstring newJournalPath() {
    static int n = 0;
    const auto dir = tempRoot() / std::to_wstring(++n);
    std::filesystem::create_directories(dir);
    return (dir / L"journal.txt").wstring();
}

std::string slurp(const std::wstring& path) {
    std::string out;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") == 0 && f) {
        char buf[4096];
        size_t n = 0;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
        fclose(f);
    }
    return out;
}

void spit(const std::wstring& path, const std::string& data) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
        fwrite(data.data(), 1, data.size(), f);
        fclose(f);
    }
}

bool exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::vector<std::wstring> archivesOf(const std::wstring& path) {
    std::vector<std::wstring> out;
    const std::wstring prefix = std::filesystem::path(path).filename().wstring() + L".corrupt.";
    for (const auto& d : std::filesystem::directory_iterator(std::filesystem::path(path).parent_path())) {
        if (d.path().filename().wstring().rfind(prefix, 0) == 0) out.push_back(d.path().wstring());
    }
    return out;
}

std::vector<std::string> splitLines(const std::string& s) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos < s.size()) {
        const size_t nl = s.find('\n', pos);
        out.push_back(s.substr(pos, nl - pos));
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return out;
}

std::string joinLines(const std::vector<std::string>& lines) {
    std::string out;
    for (const auto& l : lines) out += l + "\n";
    return out;
}

SnapSettingAccess noSnap() { // Never reaches the real system setting.
    SnapSettingAccess a;
    a.get = [] { return -1; };
    a.set = [](int) { return false; };
    return a;
}

// Journal-only entry; the handle is no window.
WindowJournalEntry fakeEntry(int i) {
    WindowJournalEntry e;
    e.hwnd = 0xFFFF0000u + static_cast<uint64_t>(i);
    e.pid = 1000u + static_cast<uint32_t>(i);
    e.threadId = 2000u + static_cast<uint32_t>(i);
    e.processCreateTime = 133000000000000000ull + static_cast<uint64_t>(i);
    e.className = L"Fake Class%" + std::to_wstring(i) + L"窗口";
    e.exStyle = 0x80;
    e.appliedBits = WS_EX_LAYERED | WS_EX_TRANSPARENT;
    e.wasLayered = i % 2;
    e.hasLwa = i % 2;
    e.lwaAlpha = 210;
    e.lwaFlags = LWA_ALPHA;
    e.origRect = { -10 * i, 20, 300, 400 };
    e.hiddenRect = { -10 * i + 5, 20, 305, 400 };
    e.placement.showCmd = 1;
    e.placement.ptMinX = -32000;
    e.placement.rcNormalPosition = { 1, 2, 3, 4 };
    e.hideMethod = HideMethod::LayeredTransparent;
    return e;
}

// ---- Windows -----------------------------------------------------------------------------------------------

constexpr UINT kMsgInvoke = WM_APP + 1;
constexpr UINT kMsgHang = WM_APP + 2;
std::atomic<int> g_hangsStarted{ 0 };
std::atomic<int> g_stripLayeredCalls{ 0 };
std::atomic<int> g_stripLayeredOnPaintCalls{ 0 };

LRESULT CALLBACK testProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == kMsgInvoke) {
        (*reinterpret_cast<std::function<void()>*>(l))();
        return 0;
    }
    if (m == kMsgHang) {
        ++g_hangsStarted;
        Sleep(static_cast<DWORD>(w));
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// Reproduces WPF HwndWrapper (AllowsTransparency=False) which strips WS_EX_LAYERED in WM_STYLECHANGING.
LRESULT CALLBACK stripLayeredProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_STYLECHANGING && w == static_cast<WPARAM>(GWL_EXSTYLE) && l != 0) {
        auto* ss = reinterpret_cast<STYLESTRUCT*>(l);
        if ((ss->styleNew & WS_EX_LAYERED) != 0) {
            ++g_stripLayeredCalls;
            ss->styleNew &= ~WS_EX_LAYERED;
        }
        return 0;
    }
    return testProc(h, m, w, l);
}

// Reproduces Qt6 FramelessWindowHint / qframelesswindow / qfluentwidgets which accepts WS_EX_LAYERED in
// SetWindowLongPtrW, then strips WS_EX_LAYERED during WM_PAINT backing-store flush while leaving WS_EX_TRANSPARENT.
LRESULT CALLBACK stripLayeredOnPaintProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) {
        PAINTSTRUCT ps{};
        BeginPaint(h, &ps);
        const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        if ((ex & WS_EX_LAYERED) != 0) {
            ++g_stripLayeredOnPaintCalls;
            SetWindowLongPtrW(h, GWL_EXSTYLE, ex & ~WS_EX_LAYERED);
        }
        EndPaint(h, &ps);
        return 0;
    }
    return testProc(h, m, w, l);
}

constexpr wchar_t kClass[] = L"SdUnit Recovery%类";
constexpr wchar_t kClassB[] = L"SdUnitRecoveryB";
constexpr wchar_t kClassStripLayered[] = L"HwndWrapper[SdUnitStripLayered;;fake]";
constexpr wchar_t kClassStripLayeredOnPaint[] = L"Qt691QWindowIcon_SdUnitStripPaint";

// A thread that owns windows and pumps messages, like a foreign program does.
class UiThread {
public:
    UiThread() {
        ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        thread_ = std::thread([this] {
            for (const wchar_t* name : { kClass, kClassB }) {
                WNDCLASSW wc{};
                wc.lpfnWndProc = testProc;
                wc.hInstance = GetModuleHandleW(nullptr);
                wc.lpszClassName = name;
                RegisterClassW(&wc);
            }
            {
                WNDCLASSW wc{};
                wc.lpfnWndProc = stripLayeredProc;
                wc.hInstance = GetModuleHandleW(nullptr);
                wc.lpszClassName = kClassStripLayered;
                RegisterClassW(&wc);
            }
            {
                WNDCLASSW wc{};
                wc.lpfnWndProc = stripLayeredOnPaintProc;
                wc.hInstance = GetModuleHandleW(nullptr);
                wc.lpszClassName = kClassStripLayeredOnPaint;
                RegisterClassW(&wc);
            }
            ctl_ = CreateWindowExW(0, kClassB, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
            SetEvent(ready_);
            MSG msg;
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        });
        WaitForSingleObject(ready_, INFINITE);
    }
    ~UiThread() {
        PostThreadMessageW(GetThreadId(thread_.native_handle()), WM_QUIT, 0, 0);
        thread_.join();
        CloseHandle(ready_);
    }
    UiThread(const UiThread&) = delete;
    UiThread& operator=(const UiThread&) = delete;

    void invoke(std::function<void()> fn) { SendMessageW(ctl_, kMsgInvoke, 0, reinterpret_cast<LPARAM>(&fn)); }
    void hang(DWORD ms) {
        const int before = g_hangsStarted.load();
        PostMessageW(ctl_, kMsgHang, ms, 0);
        while (g_hangsStarted.load() == before) Sleep(1);
    }

private:
    HANDLE ready_ = nullptr;
    HWND ctl_ = nullptr;
    std::thread thread_;
};

UiThread& ui() {
    static UiThread* t = new UiThread(); // Lives as long as the process.
    return *t;
}

struct TestWin {
    HWND hwnd = nullptr;
    UiThread* owner = nullptr;
    TestWin() = default;
    TestWin(HWND h, UiThread* o) : hwnd(h), owner(o) {}
    ~TestWin() {
        if (hwnd) owner->invoke([h = hwnd] { DestroyWindow(h); });
    }
    TestWin(const TestWin&) = delete;
    TestWin& operator=(const TestWin&) = delete;
};

POINT offscreenPoint() {
    return { GetSystemMetrics(SM_XVIRTUALSCREEN) - 4000, GetSystemMetrics(SM_YVIRTUALSCREEN) + 20 };
}

void updateUlwTransparent(HWND h, int w, int hgt) { // All pixels alpha 0: invisible, mouse falls through.
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -hgt;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bmp && bits) memset(bits, 0, static_cast<size_t>(w) * hgt * 4);
    HGDIOBJ old = SelectObject(mem, bmp);
    SIZE sz{ w, hgt };
    POINT src{ 0, 0 };
    BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UpdateLayeredWindow(h, screen, nullptr, &sz, mem, &src, 0, &bf, ULW_ALPHA);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
}

enum class Kind { Normal, Lwa, Ulw, LwaFaint };

std::unique_ptr<TestWin> makeWin(Kind kind, POINT at, HWND owner = nullptr, UiThread* t = nullptr,
    const wchar_t* cls = kClass, int w = 200, int h = 120) {
    if (!t) t = &ui();
    HWND hw = nullptr;
    t->invoke([&] {
        const DWORD ex = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | (kind == Kind::Normal ? 0 : WS_EX_LAYERED);
        hw = CreateWindowExW(ex, cls, L"sd unit", WS_POPUP, at.x, at.y, w, h, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (kind == Kind::Lwa) SetLayeredWindowAttributes(hw, 0, 210, LWA_ALPHA);
        if (kind == Kind::LwaFaint) SetLayeredWindowAttributes(hw, 0, 1, LWA_ALPHA); // Practically invisible.
        if (kind == Kind::Ulw) updateUlwTransparent(hw, w, h);
        ShowWindow(hw, SW_SHOWNA);
    });
    return std::make_unique<TestWin>(hw, t);
}

struct Snap {
    LONG_PTR ex = 0, style = 0;
    BOOL visible = FALSE, hasLwa = FALSE;
    COLORREF key = 0;
    BYTE alpha = 0;
    DWORD flags = 0;
    RectPx rect{};
    WINDOWPLACEMENT wp{};
    bool operator==(const Snap& o) const {
        return ex == o.ex && style == o.style && visible == o.visible && hasLwa == o.hasLwa && alpha == o.alpha &&
            flags == o.flags && key == o.key && rect == o.rect && wp.showCmd == o.wp.showCmd && wp.flags == o.wp.flags &&
            EqualRect(&wp.rcNormalPosition, &o.wp.rcNormalPosition) && wp.ptMinPosition.x == o.wp.ptMinPosition.x &&
            wp.ptMaxPosition.x == o.wp.ptMaxPosition.x;
    }
};

Snap snap(HWND h) {
    Snap s;
    s.ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    s.style = GetWindowLongPtrW(h, GWL_STYLE);
    s.visible = IsWindowVisible(h);
    s.hasLwa = GetLayeredWindowAttributes(h, &s.key, &s.alpha, &s.flags);
    if (!s.hasLwa) s.key = 0, s.alpha = 0, s.flags = 0;
    if (!(s.flags & LWA_ALPHA)) s.alpha = 0; // Meaningless without its flag.
    if (!(s.flags & LWA_COLORKEY)) s.key = 0;
    safe::readWindowRect(h, s.rect);
    s.wp.length = sizeof(s.wp);
    GetWindowPlacement(h, &s.wp);
    return s;
}

WindowItem itemFor(HWND h) {
    WindowItem it;
    it.hwnd = reinterpret_cast<uintptr_t>(h);
    it.pid = GetCurrentProcessId();
    return it;
}

WindowMoverConfig moverConfig(const std::wstring& path) {
    WindowMoverConfig c;
    c.dryRun = false;
    c.journalPath = path;
    c.canHide = [] { return true; };
    return c;
}

bool looksHidden(HWND h) { return safe::looksHiddenByUs(h); }

struct CrashSim {};

ULONGLONG nowMs() { return GetTickCount64(); }

// ---- Journal tests -----------------------------------------------------------------------------------------

void tEncoding() {
    for (const std::wstring& s : { std::wstring(L"Chrome_WidgetWin_1"), std::wstring(L"a b%c"), std::wstring(L"-"),
             std::wstring(L"窗口类"), std::wstring(L""), std::wstring(L"x\xD800y") }) {
        const std::string enc = safe::encodeClassName(s);
        std::wstring back;
        EXPECT(enc.find(' ') == std::string::npos && !enc.empty());
        EXPECT(safe::decodeClassName(enc, back) && back == s);
    }
    std::wstring x;
    EXPECT(!safe::decodeClassName("%2", x));
    EXPECT(!safe::decodeClassName("%u12", x));
    EXPECT(!safe::decodeClassName("", x));
}

void tRoundTrip() {
    const auto path = newJournalPath();
    EXPECT(readJournalFile(path).status == JournalStatus::NotFound);
    std::vector<WindowJournalEntry> in{ fakeEntry(1), fakeEntry(2), fakeEntry(3) };
    in[1].exStyle = -5;
    in[1].hideMethod = HideMethod::OffscreenSharedThumb;
    in[2].className.clear();
    in[2].threadId = 0;
    in[2].origRect = { INT32_MIN, INT32_MAX, -1, 0 };
    EXPECT(writeJournalFileAtomic(path, in, 41, 1));
    const auto r = readJournalFile(path);
    EXPECT(r.status == JournalStatus::Ok && r.version == 2 && r.declaredCount == 3);
    EXPECT(r.generation == 41 && r.snapOrigState == 1 && r.snapTrusted);
    EXPECT(r.entries == in && r.errors.empty());
    const auto lines = splitLines(slurp(path));
    EXPECT(lines.size() == 5 && lines[0].rfind("STAGEDECK_JOURNAL_V2 3 ", 0) == 0);
    EXPECT(std::count(lines[0].begin(), lines[0].end(), ' ') == 5);
    EXPECT(lines[4].rfind("END 3 ", 0) == 0);
    EXPECT(writeJournalFileAtomic(path, {}, 1, -1));
    EXPECT(readJournalFile(path).status == JournalStatus::EmptyOk);
    // No temporary file is left behind.
    int files = 0;
    for (const auto& d : std::filesystem::directory_iterator(std::filesystem::path(path).parent_path())) files += d.exists() ? 1 : 0;
    EXPECT(files == 1);
}

void tV1Compat() {
    const auto path = newJournalPath();
    const std::string lwa = "ENTRY FFFF0001 11 133000000000000001 128 0 0 0 255 0 1 2 3 4 0 1 -1 -1 -1 -1 1 2 3 4\n";
    const std::string ulw = "ENTRY FFFF0002 12 133000000000000002 524416 1 0 0 255 0 1 2 3 4 0 1 -1 -1 -1 -1 1 2 3 4\n";
    spit(path, "STAGEDECK_JOURNAL_V1\n" + lwa + ulw);
    const auto r = readJournalFile(path);
    EXPECT(r.status == JournalStatus::LegacyV1Ok && r.isIntact() && r.version == 1 && r.entries.size() == 2);
    if (r.entries.size() == 2) {
        EXPECT(r.entries[0].className.empty() && r.entries[0].threadId == 0);
        EXPECT(r.entries[0].appliedBits == (WS_EX_LAYERED | WS_EX_TRANSPARENT));
        EXPECT(r.entries[0].hideMethod == HideMethod::LayeredTransparent && !r.entries[0].moved());
        EXPECT(r.entries[1].hideMethod == HideMethod::OffscreenSharedThumb && r.entries[1].isUlw() && r.entries[1].moved());
    }
    spit(path, "STAGEDECK_JOURNAL_V1\n" + lwa + "ENTRY FFFF0002 12 1330");
    const auto d = readJournalFile(path);
    EXPECT(d.status == JournalStatus::Damaged && d.entries.size() == 1);
    EXPECT(!readJournalFile(path).snapTrusted);
    // A V1 file becomes V2 on the next write, nothing is lost.
    spit(path, "STAGEDECK_JOURNAL_V1\n" + lwa + ulw);
    JournalStore st(path, noSnap());
    EXPECT(st.upsert(fakeEntry(5)) == JournalOp::Ok);
    const auto r2 = readJournalFile(path);
    EXPECT(r2.status == JournalStatus::Ok && r2.version == 2 && r2.entries.size() == 3 && r2.generation == 1);
}

void tDamage() { // C8, SPIKE section 6
    const auto path = newJournalPath();
    const std::vector<WindowJournalEntry> in{ fakeEntry(1), fakeEntry(2), fakeEntry(3) };
    writeJournalFileAtomic(path, in, 7, 1);
    const std::string good = slurp(path);
    const auto lines = splitLines(good);
    const auto check = [&](const char* what, const std::string& data, size_t salvage, bool snapOk) {
        spit(path, data);
        const auto r = readJournalFile(path);
        const std::string keep = g_test;
        g_test = keep + "/" + what;
        EXPECT(r.status == JournalStatus::Damaged);
        EXPECT(r.entries.size() == salvage);
        EXPECT(r.snapTrusted == snapOk);
        EXPECT(snapOk || r.snapOrigState == -1);
        EXPECT(!r.errors.empty());
        g_test = keep;
    };
    auto L = lines;
    L[0][L[0].find(' ') + 1] = '9'; // count
    check("header bad", joinLines(L), 3, false);
    L = lines;
    const size_t snapPos = L[0].rfind(' ', L[0].rfind(' ') - 1) + 1;
    L[0][snapPos] = '0'; // [C8] flipped snapOrigState, nothing else touched
    check("snap flipped", joinLines(L), 3, false);
    L = lines;
    L[4].back() = L[4].back() == '0' ? '1' : '0';
    check("tail bad", joinLines(L), 3, false);
    L = lines;
    L[2][10] = static_cast<char>(L[2][10] ^ 1);
    check("middle bit", joinLines(L), 2, true);
    L = lines;
    L.pop_back();
    check("line-boundary truncation", joinLines(L), 3, false);
    check("truncated inside entry 3", good.substr(0, good.find("ENTRY 2") + 30), 2, false);
    check("truncated without final newline", good.substr(0, good.size() - 1), 3, false);
    L = lines;
    L.erase(L.begin() + 2);
    check("lost entry", joinLines(L), 2, true);
    L = lines;
    L.insert(L.begin() + 2, L[1]);
    check("duplicate entry", joinLines(L), 3, true);
    L = lines;
    L.erase(L.begin());
    check("lost header keeps first ENTRY", joinLines(L), 3, false);
    L = lines;
    std::swap(L[1], L[2]);
    check("reordered", joinLines(L), 3, true);
    check("empty file", "", 0, false);
    check("NUL bytes", std::string(512, '\0'), 0, false);
    check("only header", lines[0] + "\n", 0, false);
    L = lines;
    L.push_back("garbage");
    check("extra line", joinLines(L), 3, true);
    std::string crlf;
    for (const auto& l : lines) crlf += l + "\r\n";
    check("CRLF", crlf, 3, true);

    // Every single-bit error is noticed, and never yields a wrong entry.
    size_t missed = 0, wrong = 0;
    for (size_t i = 0; i < good.size(); ++i) {
        for (int b = 0; b < 8; b += 3) {
            std::string d = good;
            d[i] = static_cast<char>(d[i] ^ (1 << b));
            spit(path, d);
            const auto r = readJournalFile(path);
            if (r.isIntact()) ++missed;
            for (const auto& e : r.entries) {
                bool known = false;
                for (const auto& o : in) known = known || o == e;
                if (!known) ++wrong;
            }
        }
    }
    EXPECT(missed == 0);
    EXPECT(wrong == 0);
    // Truncation at every byte position is noticed.
    size_t missedCut = 0;
    for (size_t n = 0; n < good.size(); n += 3) {
        spit(path, good.substr(0, n));
        if (readJournalFile(path).isIntact()) ++missedCut;
    }
    EXPECT(missedCut == 0);
}

void tStoreBasics() {
    const auto path = newJournalPath();
    JournalStore st(path, noSnap());
    EXPECT(st.read().status == JournalStatus::NotFound);
    EXPECT(st.removeIfSame(fakeEntry(1)) == JournalOp::NotFound);
    EXPECT(!exists(path));
    EXPECT(st.upsert(fakeEntry(1)) == JournalOp::Ok);
    EXPECT(st.read().generation == 1);
    EXPECT(st.upsert(fakeEntry(2)) == JournalOp::Ok);
    EXPECT(st.read().generation == 2);
    auto e1 = fakeEntry(1);
    e1.hiddenRect.left += 7;
    EXPECT(st.upsert(e1) == JournalOp::Ok); // Same key, replaced in place.
    EXPECT(st.read().generation == 3 && st.read().entries.size() == 2);
    EXPECT(st.removeIfSame(fakeEntry(1)) == JournalOp::Changed); // [B5] content changed: keep it.
    EXPECT(st.read().entries.size() == 2 && st.read().generation == 3);
    EXPECT(st.removeIfSame(e1) == JournalOp::Ok);
    EXPECT(st.read().entries.size() == 1);
    // Same handle, other process: a different key.
    auto other = fakeEntry(2);
    other.pid += 1;
    EXPECT(st.upsert(other) == JournalOp::Ok);
    EXPECT(st.read().entries.size() == 2);
    EXPECT(st.removeIfSame(other) == JournalOp::Ok && st.removeIfSame(fakeEntry(2)) == JournalOp::Ok);
    EXPECT(!exists(path)); // Nothing left: no file left.
    EXPECT(st.setSnapOrigState(1) == JournalOp::Ok);
    EXPECT(st.read().snapOrigState == 1 && st.read().status == JournalStatus::EmptyOk);
    EXPECT(st.upsert(fakeEntry(3)) == JournalOp::Ok && st.read().snapOrigState == 1);
    EXPECT(st.removeIfSame(fakeEntry(3)) == JournalOp::Ok && exists(path) && st.read().snapOrigState == 1);
    EXPECT(st.setSnapOrigState(-1) == JournalOp::Ok && !exists(path));

    // A reader that allows deletion does not block writers, and a directory is an I/O error.
    st.upsert(fakeEntry(1));
    HANDLE rd = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    EXPECT(rd != INVALID_HANDLE_VALUE && st.upsert(fakeEntry(2)) == JournalOp::Ok && st.read().entries.size() == 2);
    CloseHandle(rd);
    JournalStore dir(std::filesystem::path(path).parent_path().wstring(), noSnap());
    EXPECT(dir.read().status == JournalStatus::IoError);
    EXPECT(dir.upsert(fakeEntry(1)) == JournalOp::IoError);
    EXPECT(dir.recoverAll().writeBack == JournalOp::IoError);
}

void tNoLostEntries() { // [B5] [B2]
    const auto path = newJournalPath();
    JournalStore a(path, noSnap());
    JournalStore b(path, noSnap());
    for (int i = 0; i < 20; ++i) EXPECT((i % 2 ? a : b).upsert(fakeEntry(100 + i)) == JournalOp::Ok);
    EXPECT(a.read().entries.size() == 20 && b.read().generation == 20);

    const auto p2 = newJournalPath();
    std::atomic<int> bad{ 0 };
    const auto worker = [&](int base) {
        JournalStore s(p2, noSnap());
        for (int i = 0; i < 200; ++i) {
            if (s.upsert(fakeEntry(base + i % 25)) != JournalOp::Ok) ++bad;
            if (i % 5 == 4 && i % 25 != 24 && s.removeIfSame(fakeEntry(base + i % 25)) != JournalOp::Ok) ++bad;
        }
    };
    std::thread t1(worker, 1000), t2(worker, 2000);
    t1.join();
    t2.join();
    EXPECT(bad == 0);
    const auto r = readJournalFile(p2);
    EXPECT(r.status == JournalStatus::Ok);
    std::set<uint64_t> have, want;
    for (const auto& e : r.entries) have.insert(e.hwnd);
    for (int base : { 1000, 2000 }) {
        for (int i = 0; i < 25; ++i) {
            if (i % 5 == 4 && i != 24) continue; // Removed again right after being written, in every round.
            want.insert(fakeEntry(base + i).hwnd);
        }
    }
    EXPECT(have == want);
    EXPECT(r.entries.size() == want.size());
    for (const auto& e : r.entries) EXPECT(e == fakeEntry(static_cast<int>(e.hwnd - 0xFFFF0000u)));
}

void tArchive() { // [B15] + D (same-second archive)
    const auto path = newJournalPath();
    JournalStore st(path, noSnap());
    auto w = makeWin(Kind::Normal, offscreenPoint());
    WindowJournalEntry e;
    EXPECT(captureWindowJournalEntry(w->hwnd, e, HideMethod::LayeredTransparent));
    e.processCreateTime = 0; // Identity cannot be verified -> must survive.
    const auto damage = [&] {
        writeJournalFileAtomic(path, { e, fakeEntry(7) }, 3, -1);
        std::string d = slurp(path);
        d.resize(d.size() - 8); // END damaged
        spit(path, d);
    };
    std::set<std::wstring> names;
    for (int round = 1; round <= 3; ++round) {
        damage();
        const std::string evidence = slurp(path);
        const auto sum = st.recoverAll();
        EXPECT(sum.readResult.status == JournalStatus::Damaged);
        EXPECT(sum.attempted == 2 && sum.unverifiable == 1 && sum.skippedGone == 1);
        EXPECT(!sum.archivedCorruptPath.empty() && slurp(sum.archivedCorruptPath) == evidence);
        names.insert(sum.archivedCorruptPath);
        EXPECT(!sum.journalDeleted);
        const auto r = readJournalFile(path);
        EXPECT(r.status == JournalStatus::Ok && r.entries.size() == 1 && r.entries[0] == e);
        EXPECT(archivesOf(path).size() == static_cast<size_t>(round));
    }
    EXPECT(names.size() == 3);
    // upsert on a damaged file archives and merges; a failed lookup changes nothing.
    damage();
    EXPECT(st.removeIfSame(fakeEntry(99)) == JournalOp::NotFound && archivesOf(path).size() == 3);
    EXPECT(st.upsert(fakeEntry(8)) == JournalOp::Ok);
    EXPECT(archivesOf(path).size() == 4);
    EXPECT(readJournalFile(path).status == JournalStatus::Ok && readJournalFile(path).entries.size() == 3);

    // Archive impossible (name component would exceed 255 characters) -> nothing is written.
    const std::wstring longPath = L"\\\\?\\" + (tempRoot() / L"long").wstring() + L"\\" + std::wstring(240, L'x');
    std::filesystem::create_directories(tempRoot() / L"long");
    HANDLE h = CreateFileW(longPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD wr = 0;
    WriteFile(h, "broken\n", 7, &wr, nullptr);
    CloseHandle(h);
    JournalStore lng(longPath, noSnap());
    EXPECT(lng.upsert(fakeEntry(1)) == JournalOp::ArchiveFailed);
    EXPECT(slurp(longPath) == "broken\n");
    WindowMover m(moverConfig(longPath));
    const Snap before = snap(w->hwnd);
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::JournalWriteFailed && snap(w->hwnd) == before && m.hiddenCount() == 0);
    DeleteFileW(longPath.c_str()); // Too long a name for the cleanup at the end.
}

void tLock() { // [B5]
    const auto pathA = newJournalPath();
    const auto pathB = newJournalPath();
    EXPECT(safe::journalLockName(pathA) != safe::journalLockName(pathB));
    std::wstring upper = pathA;
    CharUpperBuffW(upper.data(), static_cast<DWORD>(upper.size()));
    EXPECT(safe::journalLockName(pathA) == safe::journalLockName(upper));
    const std::wstring dotted = (std::filesystem::path(pathA).parent_path() / L"." / L"journal.txt").wstring();
    EXPECT(safe::journalLockName(pathA) == safe::journalLockName(dotted));
    EXPECT(safe::journalLockName(pathA).rfind(L"Local\\StageDeck_Jrnl_", 0) == 0 && safe::journalLockName(pathA).size() == 21 + 16);

    JournalStore a(pathA, noSnap());
    JournalStore b(pathB, noSnap());
    EXPECT(a.upsert(fakeEntry(1)) == JournalOp::Ok);
    a.setLockTimeoutMs(150);
    b.setLockTimeoutMs(150);
    HANDLE go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE held = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread holder([&] {
        HANDLE mx = CreateMutexW(nullptr, FALSE, safe::journalLockName(pathA).c_str());
        WaitForSingleObject(mx, INFINITE);
        SetEvent(held);
        WaitForSingleObject(go, INFINITE);
        ReleaseMutex(mx);
        CloseHandle(mx);
    });
    WaitForSingleObject(held, INFINITE);
    const ULONGLONG t0 = nowMs();
    EXPECT(a.upsert(fakeEntry(2)) == JournalOp::Busy);
    EXPECT(nowMs() - t0 < 1500);
    EXPECT(a.removeIfSame(fakeEntry(1)) == JournalOp::Busy);
    EXPECT(a.setSnapOrigState(1) == JournalOp::Busy);
    EXPECT(b.upsert(fakeEntry(3)) == JournalOp::Ok); // Other path, other lock.
    EXPECT(readJournalFile(pathA).entries.size() == 1);
    const auto unlockedRead = a.read();
    EXPECT(unlockedRead.status == JournalStatus::Ok && unlockedRead.lockUnavailable && unlockedRead.entries.size() == 1);

    // Busy means: the window is not touched.
    auto w = makeWin(Kind::Normal, offscreenPoint());
    WindowMover m(moverConfig(pathA));
    m.journal()->setLockTimeoutMs(150);
    const Snap before = snap(w->hwnd);
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::JournalWriteFailed);
    EXPECT(snap(w->hwnd) == before && m.hiddenCount() == 0);
    SetEvent(go);
    holder.join();

    // An abandoned mutex counts as taken over.
    std::thread([&] {
        HANDLE mx = CreateMutexW(nullptr, FALSE, safe::journalLockName(pathA).c_str());
        WaitForSingleObject(mx, INFINITE); // Thread ends while owning it.
    }).join();
    EXPECT(a.upsert(fakeEntry(2)) == JournalOp::Ok && a.read().entries.size() == 2);
    EXPECT(!a.read().lockUnavailable);
    CloseHandle(go);
    CloseHandle(held);
}

void tSnap() { // [C8] [A12] - fake access only
    const auto path = newJournalPath();
    int cur = 1, sets = 0;
    bool setWorks = true;
    SnapSettingAccess fake;
    fake.get = [&] { return cur; };
    fake.set = [&](int v) {
        ++sets;
        if (setWorks) cur = v;
        return setWorks;
    };
    JournalStore st(path, fake);
    // Same value: no call to set.
    st.setSnapOrigState(1);
    auto sum = st.recoverAll();
    EXPECT(sets == 0 && sum.journalDeleted && !exists(path));
    // Different value: set once, then forgotten.
    st.setSnapOrigState(0);
    sum = st.recoverAll();
    EXPECT(sets == 1 && cur == 0 && !exists(path));
    // Untrusted (header flipped, END missing): set is never called.
    cur = 0;
    for (int variant = 0; variant < 2; ++variant) {
        writeJournalFileAtomic(path, { fakeEntry(1) }, 1, 1);
        auto L = splitLines(slurp(path));
        if (variant == 0) L[0][L[0].rfind(' ', L[0].rfind(' ') - 1) + 1] = '0';
        else L.pop_back();
        spit(path, joinLines(L));
        st.recoverAll();
        EXPECT(sets == 1 && cur == 0);
    }
    // set fails: kept for the next attempt.
    setWorks = false;
    st.setSnapOrigState(1);
    st.recoverAll();
    EXPECT(sets == 2 && st.read().snapOrigState == 1);
    // No access at all must not crash.
    JournalStore none(path, SnapSettingAccess{});
    none.recoverAll();
    EXPECT(none.read().snapOrigState == 1);
}

// ---- Restore tests -----------------------------------------------------------------------------------------

void hideRestoreRoundTrip(Kind kind, POINT at, const char* what) {
    const std::string keep = g_test;
    g_test = keep + "/" + what;
    const auto path = newJournalPath();
    auto w = makeWin(kind, at);
    const Snap before = snap(w->hwnd);
    WindowMover m(moverConfig(path));
    std::string why;
    EXPECT(m.hideWindow(itemFor(w->hwnd), &why) == MoveStatus::Ok);
    EXPECT(m.isHidden(w->hwnd) && m.hiddenCount() == 1);
    const auto onDisk = readJournalFile(path);
    EXPECT(onDisk.entries.size() == 1 && onDisk.entries == m.activeEntries());
    if (kind == Kind::Ulw) {
        RectPx now{};
        safe::readWindowRect(w->hwnd, now);
        EXPECT(!safe::intersectsAnyMonitor(now, safe::enumerateMonitors()));
        EXPECT(!GetLayeredWindowAttributes(w->hwnd, nullptr, nullptr, nullptr));
        EXPECT(snap(w->hwnd).ex == before.ex);
    } else {
        EXPECT(looksHidden(w->hwnd));
        EXPECT(snap(w->hwnd).rect == before.rect);
    }
    EXPECT(m.restoreWindow(w->hwnd, &why) == MoveStatus::Ok);
    EXPECT(snap(w->hwnd) == before);
    EXPECT(!m.isHidden(w->hwnd) && m.hiddenCount() == 0 && !exists(path));
    EXPECT(GetForegroundWindow() != w->hwnd);
    // C: idempotent. The same entry again is AlreadyFine and changes nothing.
    EXPECT(onDisk.entries.empty() || restoreEntry(onDisk.entries[0]).outcome == RestoreOutcome::AlreadyFine);
    EXPECT(snap(w->hwnd) == before);
    g_test = keep;
}

POINT onscreenPoint() {
    const auto ms = safe::enumerateMonitors();
    const RectPx r = ms.empty() ? RectPx{} : ms[0].work;
    return { r.left + 90, r.top + 90 };
}

void tRoundTripWindows() {
    hideRestoreRoundTrip(Kind::Normal, offscreenPoint(), "normal");
    hideRestoreRoundTrip(Kind::Lwa, offscreenPoint(), "lwa210");
    if (haveMonitor()) hideRestoreRoundTrip(Kind::Ulw, onscreenPoint(), "ulw");
    else unverified("no monitor");

    // Color key only: the alpha reported for such a window is meaningless and must not confuse us.
    auto w = makeWin(Kind::Lwa, offscreenPoint());
    ui().invoke([&] { SetLayeredWindowAttributes(w->hwnd, RGB(1, 2, 3), 0, LWA_COLORKEY); });
    const Snap before = snap(w->hwnd);
    WindowMover m(moverConfig(newJournalPath()));
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::Ok && looksHidden(w->hwnd));
    EXPECT(m.restoreAll() && snap(w->hwnd) == before);
}

void tKeepProgramChanges() { // [C3]
    auto w = makeWin(Kind::Normal, offscreenPoint());
    const LONG_PTR before = GetWindowLongPtrW(w->hwnd, GWL_EXSTYLE);
    const auto path = newJournalPath();
    WindowMover m(moverConfig(path));
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::Ok);
    ui().invoke([&] {
        SetWindowLongPtrW(w->hwnd, GWL_EXSTYLE, GetWindowLongPtrW(w->hwnd, GWL_EXSTYLE) | WS_EX_ACCEPTFILES | WS_EX_NOPARENTNOTIFY);
    });
    EXPECT(m.restoreWindow(w->hwnd) == MoveStatus::Ok);
    const LONG_PTR after = GetWindowLongPtrW(w->hwnd, GWL_EXSTYLE);
    EXPECT(after == (before | WS_EX_ACCEPTFILES | WS_EX_NOPARENTNOTIFY));
}

// Restores e, then once more: the second run must find nothing to do and change nothing.
RestoreOutcome restoreTwice(const WindowJournalEntry& e, std::string* reason = nullptr) {
    const HWND h = reinterpret_cast<HWND>(static_cast<uintptr_t>(e.hwnd));
    const RestoreResult first = restoreEntry(e);
    if (reason) *reason = first.reason;
    const Snap s = snap(h);
    EXPECT(restoreEntry(e).outcome == RestoreOutcome::AlreadyFine);
    EXPECT(snap(h) == s);
    return first.outcome;
}

void setEx(HWND h, LONG_PTR add, LONG_PTR remove = 0) { // As the owning program would.
    ui().invoke([=] { SetWindowLongPtrW(h, GWL_EXSTYLE, (GetWindowLongPtrW(h, GWL_EXSTYLE) | add) & ~remove); });
}

void becomeUlw(HWND h) { // The program clears LAYERED, sets it again and starts using UpdateLayeredWindow.
    setEx(h, 0, WS_EX_LAYERED);
    setEx(h, WS_EX_LAYERED);
    ui().invoke([h] { updateUlwTransparent(h, 200, 120); });
}

WindowJournalEntry hideAndGetEntry(HWND h) {
    WindowMover m(moverConfig(newJournalPath()));
    std::string why;
    EXPECT(m.hideWindow(itemFor(h), &why) == MoveStatus::Ok);
    return m.hiddenCount() == 1 ? m.activeEntries()[0] : WindowJournalEntry{};
}

// Never leave a window that cannot be seen or clicked.
void tAlphaZeroWithoutTransparent() { // A(1)
    for (const Kind k : { Kind::Normal, Kind::Lwa }) {
        auto w = makeWin(k, offscreenPoint());
        const Snap before = snap(w->hwnd);
        const auto e = hideAndGetEntry(w->hwnd);
        setEx(w->hwnd, 0, WS_EX_TRANSPARENT); // The program dropped our bit, alpha is still 0.
        EXPECT(!looksHidden(w->hwnd) && snap(w->hwnd).alpha == 0);
        EXPECT(restoreTwice(e) == RestoreOutcome::Restored);
        EXPECT(snap(w->hwnd) == before);
        // Complete state, for comparison.
        const auto e2 = hideAndGetEntry(w->hwnd);
        EXPECT(restoreTwice(e2) == RestoreOutcome::Restored && snap(w->hwnd) == before);
    }
    // Color key and alpha together come back exactly.
    auto c = makeWin(Kind::Lwa, offscreenPoint());
    ui().invoke([&] { SetLayeredWindowAttributes(c->hwnd, RGB(1, 2, 3), 128, LWA_ALPHA | LWA_COLORKEY); });
    const Snap before = snap(c->hwnd);
    const auto e = hideAndGetEntry(c->hwnd);
    setEx(c->hwnd, 0, WS_EX_TRANSPARENT);
    EXPECT(restoreTwice(e) == RestoreOutcome::Restored && snap(c->hwnd) == before);
}

void tOwnAlphaKeepsTransparentBit() { // A(2)
    for (const Kind k : { Kind::Normal, Kind::Lwa }) {
        auto w = makeWin(k, offscreenPoint());
        const Snap before = snap(w->hwnd);
        const auto e = hideAndGetEntry(w->hwnd);
        ui().invoke([&] { SetLayeredWindowAttributes(w->hwnd, 0, 180, LWA_ALPHA); });
        std::string why;
        EXPECT(restoreTwice(e, &why) == RestoreOutcome::Restored);
        EXPECT(why.find("TRANSPARENT") != std::string::npos);
        const Snap after = snap(w->hwnd);
        EXPECT(!(after.ex & WS_EX_TRANSPARENT) && after.hasLwa && after.alpha == 180 && after.flags == LWA_ALPHA);
        EXPECT(after.ex == (before.ex | WS_EX_LAYERED) && after.rect == before.rect);
    }
    // The program made itself non-layered: only our TRANSPARENT is left over.
    auto n = makeWin(Kind::Normal, offscreenPoint());
    const Snap nb = snap(n->hwnd);
    auto e = hideAndGetEntry(n->hwnd);
    setEx(n->hwnd, 0, WS_EX_LAYERED);
    EXPECT(restoreTwice(e) == RestoreOutcome::Restored && snap(n->hwnd) == nb);
    // TRANSPARENT that was there before stays, it is not ours.
    auto t = makeWin(Kind::Lwa, offscreenPoint());
    setEx(t->hwnd, WS_EX_TRANSPARENT);
    const Snap tb = snap(t->hwnd);
    e = hideAndGetEntry(t->hwnd);
    EXPECT(e.appliedBits == 0);
    EXPECT(restoreTwice(e) == RestoreOutcome::Restored && snap(t->hwnd) == tb);
}

void tUlwKeepsLayered() { // A(3)
    for (const Kind k : { Kind::Normal, Kind::Lwa }) {
        auto w = makeWin(k, offscreenPoint());
        const Snap before = snap(w->hwnd);
        const auto e = hideAndGetEntry(w->hwnd);
        becomeUlw(w->hwnd);
        EXPECT(!GetLayeredWindowAttributes(w->hwnd, nullptr, nullptr, nullptr));
        EXPECT(restoreTwice(e) == RestoreOutcome::Restored);
        const LONG_PTR ex = GetWindowLongPtrW(w->hwnd, GWL_EXSTYLE);
        EXPECT((ex & WS_EX_LAYERED) && !(ex & WS_EX_TRANSPARENT) && ex == (before.ex | WS_EX_LAYERED));
        // SetLayeredWindowAttributes was not called: attributes still unreadable and UpdateLayeredWindow still works.
        EXPECT(!GetLayeredWindowAttributes(w->hwnd, nullptr, nullptr, nullptr));
        BOOL ulwOk = FALSE;
        ui().invoke([&] {
            HDC screen = GetDC(nullptr);
            HDC mem = CreateCompatibleDC(screen);
            HBITMAP bmp = CreateCompatibleBitmap(screen, 200, 120);
            HGDIOBJ old = SelectObject(mem, bmp);
            SIZE sz{ 200, 120 };
            POINT src{ 0, 0 };
            BLENDFUNCTION bf{ AC_SRC_OVER, 0, 0, 0 };
            ulwOk = UpdateLayeredWindow(w->hwnd, screen, nullptr, &sz, mem, &src, 0, &bf, ULW_ALPHA);
            SelectObject(mem, old);
            DeleteObject(bmp);
            DeleteDC(mem);
            ReleaseDC(nullptr, screen);
        });
        EXPECT(ulwOk);
    }
    // ULW straight out of the half-done state (alpha never set): same.
    auto d = makeWin(Kind::Normal, offscreenPoint());
    const Snap db = snap(d->hwnd);
    WindowJournalEntry e;
    EXPECT(captureWindowJournalEntry(d->hwnd, e, HideMethod::LayeredTransparent));
    setEx(d->hwnd, WS_EX_LAYERED | WS_EX_TRANSPARENT);
    ui().invoke([&] { updateUlwTransparent(d->hwnd, 200, 120); });
    EXPECT(!GetLayeredWindowAttributes(d->hwnd, nullptr, nullptr, nullptr));
    EXPECT(restoreTwice(e) == RestoreOutcome::Restored);
    EXPECT(GetWindowLongPtrW(d->hwnd, GWL_EXSTYLE) == (db.ex | WS_EX_LAYERED));
    // LWA window on which the program cleared LAYERED and set it again, without attributes of its own yet.
    auto l = makeWin(Kind::Lwa, offscreenPoint());
    e = hideAndGetEntry(l->hwnd);
    setEx(l->hwnd, 0, WS_EX_LAYERED);
    setEx(l->hwnd, WS_EX_LAYERED);
    EXPECT(restoreTwice(e) == RestoreOutcome::Restored);
    EXPECT(!(GetWindowLongPtrW(l->hwnd, GWL_EXSTYLE) & WS_EX_TRANSPARENT));
}

// What separates "half-done" from "ULW by now" (see classifyOurState). If Windows ever behaves differently, this fails.
void tHalfVersusUlwMeasured() {
    const auto read = [](HWND h, BYTE& a, DWORD& f) {
        a = 77;
        f = 99;
        return GetLayeredWindowAttributes(h, nullptr, &a, &f) != FALSE;
    };
    BYTE a = 0;
    DWORD f = 0;
    const LONG_PTR both = WS_EX_LAYERED | WS_EX_TRANSPARENT;
    WindowJournalEntry e;

    auto fresh = makeWin(Kind::Normal, offscreenPoint()); // Never layered.
    const Snap fb = snap(fresh->hwnd);
    captureWindowJournalEntry(fresh->hwnd, e, HideMethod::LayeredTransparent);
    setEx(fresh->hwnd, both);
    EXPECT(read(fresh->hwnd, a, f) && a == 0 && f == 0);
    EXPECT(safe::classifyOurState(fresh->hwnd, e) == safe::OurState::LayeredHalf);
    EXPECT(restoreTwice(e) == RestoreOutcome::Restored && snap(fresh->hwnd) == fb);

    // Only LAYERED left in that state (the program dropped TRANSPARENT): still not drawn, so still restored.
    auto dropped = makeWin(Kind::Normal, offscreenPoint());
    const Snap pb = snap(dropped->hwnd);
    captureWindowJournalEntry(dropped->hwnd, e, HideMethod::LayeredTransparent);
    setEx(dropped->hwnd, both);
    setEx(dropped->hwnd, 0, WS_EX_TRANSPARENT);
    EXPECT(restoreTwice(e) == RestoreOutcome::Restored && snap(dropped->hwnd) == pb);

    auto stale = makeWin(Kind::Normal, offscreenPoint()); // Earlier layered phase with alpha 128 (fade-in).
    setEx(stale->hwnd, WS_EX_LAYERED);
    ui().invoke([&] { SetLayeredWindowAttributes(stale->hwnd, 0, 128, LWA_ALPHA); });
    setEx(stale->hwnd, 0, WS_EX_LAYERED);
    const Snap sb = snap(stale->hwnd);
    captureWindowJournalEntry(stale->hwnd, e, HideMethod::LayeredTransparent);
    setEx(stale->hwnd, both);
    EXPECT(read(stale->hwnd, a, f) && a == 255 && f == LWA_ALPHA); // Windows resets it, no leftover 128.
    EXPECT(restoreTwice(e) == RestoreOutcome::Restored && snap(stale->hwnd) == sb);

    auto nrb = makeWin(Kind::Normal, offscreenPoint()); // No redirection bitmap, as Chromium and WinUI use.
    setEx(nrb->hwnd, WS_EX_NOREDIRECTIONBITMAP);
    captureWindowJournalEntry(nrb->hwnd, e, HideMethod::LayeredTransparent);
    const Snap rb = snap(nrb->hwnd);
    setEx(nrb->hwnd, both);
    EXPECT(read(nrb->hwnd, a, f) && f == 0);
    EXPECT(restoreTwice(e) == RestoreOutcome::Restored && snap(nrb->hwnd) == rb);

    auto selfHidden = makeWin(Kind::Normal, offscreenPoint()); // Half-done, then the program hid itself.
    const Snap hb = snap(selfHidden->hwnd);
    captureWindowJournalEntry(selfHidden->hwnd, e, HideMethod::LayeredTransparent);
    setEx(selfHidden->hwnd, both);
    ui().invoke([&] { ShowWindow(selfHidden->hwnd, SW_HIDE); });
    printf("  half-done then SW_HIDE: readable=%d\n", read(selfHidden->hwnd, a, f) ? 1 : 0);
    EXPECT(restoreTwice(e) == RestoreOutcome::Restored && !IsWindowVisible(selfHidden->hwnd));
    ui().invoke([&] { ShowWindow(selfHidden->hwnd, SW_SHOWNA); });
    EXPECT(snap(selfHidden->hwnd) == hb);

    // Minimized in the half-done state: still recognized.
    auto mini = makeWin(Kind::Normal, offscreenPoint());
    captureWindowJournalEntry(mini->hwnd, e, HideMethod::LayeredTransparent);
    const Snap mb = snap(mini->hwnd);
    setEx(mini->hwnd, both);
    ui().invoke([&] { ShowWindow(mini->hwnd, SW_SHOWMINNOACTIVE); });
    EXPECT(restoreTwice(e) == RestoreOutcome::Restored && GetWindowLongPtrW(mini->hwnd, GWL_EXSTYLE) == mb.ex);
}

void tOwnAlphaZeroUntouched() { // B, counter-example
    auto w = makeWin(Kind::Lwa, offscreenPoint());
    ui().invoke([&] { SetLayeredWindowAttributes(w->hwnd, 0, 0, LWA_ALPHA); });
    const Snap before = snap(w->hwnd);
    EXPECT(before.alpha == 0 && before.flags == LWA_ALPHA);
    const auto path = newJournalPath();
    WindowMover m(moverConfig(path));
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::Excluded && m.hiddenCount() == 0 && !exists(path));
    EXPECT(snap(w->hwnd) == before);
    // Even an entry for it (older build, hand-made) never makes it visible.
    WindowJournalEntry e;
    EXPECT(captureWindowJournalEntry(w->hwnd, e, HideMethod::LayeredTransparent) && e.lwaAlpha == 0);
    EXPECT(restoreTwice(e) == RestoreOutcome::AlreadyFine && snap(w->hwnd) == before);
    setEx(w->hwnd, WS_EX_TRANSPARENT); // Our bit on it: only the bit goes, alpha stays 0.
    EXPECT(restoreTwice(e) == RestoreOutcome::Restored && snap(w->hwnd) == before);
}

void tHalfDone() {
    // LAYERED added, alpha never set: GetLayeredWindowAttributes fails and the window is invisible.
    auto w = makeWin(Kind::Normal, offscreenPoint());
    const Snap before = snap(w->hwnd);
    const auto path = newJournalPath();
    WindowMover m(moverConfig(path));
    m.setCrashInjection(CrashInjectionPoint::AfterStyleBeforeMove, [](CrashInjectionPoint) {});
    WindowJournalEntry e;
    EXPECT(captureWindowJournalEntry(w->hwnd, e, HideMethod::LayeredTransparent));
    EXPECT(e.appliedBits == (WS_EX_LAYERED | WS_EX_TRANSPARENT) && e.threadId != 0 && e.className == kClass);
    ui().invoke([&] { SetWindowLongPtrW(w->hwnd, GWL_EXSTYLE, before.ex | WS_EX_LAYERED | WS_EX_TRANSPARENT); });
    {
        // Measured: Windows 11 26200 reports success with alpha 0 and flags 0 here, not a failure.
        BYTE a = 9;
        DWORD f = 9;
        const BOOL g = GetLayeredWindowAttributes(w->hwnd, nullptr, &a, &f);
        EXPECT(!g || f == 0);
        EXPECT(!safe::looksHiddenByUs(w->hwnd));
        WindowJournalEntry half;
        EXPECT(!captureWindowJournalEntry(w->hwnd, half, HideMethod::LayeredTransparent)); // Not an original state.
    }
    EXPECT(restoreEntry(e).outcome == RestoreOutcome::Restored);
    EXPECT(snap(w->hwnd) == before);

    // Same, but the window still carries stale attributes from an earlier layered phase (fade-in and the like).
    ui().invoke([&] {
        SetWindowLongPtrW(w->hwnd, GWL_EXSTYLE, before.ex | WS_EX_LAYERED);
        SetLayeredWindowAttributes(w->hwnd, 0, 128, LWA_ALPHA);
        SetWindowLongPtrW(w->hwnd, GWL_EXSTYLE, before.ex);
        SetWindowLongPtrW(w->hwnd, GWL_EXSTYLE, before.ex | WS_EX_LAYERED | WS_EX_TRANSPARENT);
    });
    EXPECT(restoreEntry(e).outcome == RestoreOutcome::Restored && snap(w->hwnd) == before);

    // LWA window: only TRANSPARENT added, alpha untouched. Must not stay click-through.
    auto l = makeWin(Kind::Lwa, offscreenPoint());
    const Snap lb = snap(l->hwnd);
    EXPECT(captureWindowJournalEntry(l->hwnd, e, HideMethod::LayeredTransparent) && e.appliedBits == WS_EX_TRANSPARENT);
    ui().invoke([&] { SetWindowLongPtrW(l->hwnd, GWL_EXSTYLE, lb.ex | WS_EX_TRANSPARENT); });
    EXPECT(restoreEntry(e).outcome == RestoreOutcome::Restored && snap(l->hwnd) == lb);

    // A restore that died after the visibility step is finished by the next one.
    WindowMover m2(moverConfig(newJournalPath()));
    EXPECT(m2.hideWindow(itemFor(w->hwnd)) == MoveStatus::Ok);
    const auto act = m2.activeEntries();
    ui().invoke([&] { SetLayeredWindowAttributes(w->hwnd, 0, 255, LWA_ALPHA); });
    EXPECT(restoreEntry(act[0]).outcome == RestoreOutcome::Restored && snap(w->hwnd) == before);
}

void tAlreadyFineAndUlw() { // [C2] [C3]
    // Program undid everything itself: untouched.
    auto w = makeWin(Kind::Lwa, offscreenPoint());
    auto e = hideAndGetEntry(w->hwnd);
    setEx(w->hwnd, WS_EX_ACCEPTFILES, WS_EX_TRANSPARENT);
    ui().invoke([&] { SetLayeredWindowAttributes(w->hwnd, 0, 99, LWA_ALPHA); });
    const Snap mid = snap(w->hwnd);
    EXPECT(restoreTwice(e) == RestoreOutcome::AlreadyFine && snap(w->hwnd) == mid);
    // Recorded as LWA, ULW by now, our bit already gone: untouched.
    auto u = makeWin(Kind::Lwa, offscreenPoint());
    e = hideAndGetEntry(u->hwnd);
    becomeUlw(u->hwnd);
    setEx(u->hwnd, 0, WS_EX_TRANSPARENT);
    EXPECT(restoreTwice(e) == RestoreOutcome::AlreadyFine && !GetLayeredWindowAttributes(u->hwnd, nullptr, nullptr, nullptr));
    // ULW recorded: never SetLayeredWindowAttributes, even when the entry claims the layered method.
    auto x = makeWin(Kind::Ulw, offscreenPoint());
    EXPECT(captureWindowJournalEntry(x->hwnd, e, HideMethod::LayeredTransparent) && e.isUlw());
    EXPECT(restoreTwice(e) == RestoreOutcome::AlreadyFine && !GetLayeredWindowAttributes(x->hwnd, nullptr, nullptr, nullptr));
    // Off-screen method, program moved itself back: untouched.
    if (haveMonitor()) {
        auto o = makeWin(Kind::Ulw, onscreenPoint());
        e = hideAndGetEntry(o->hwnd);
        ui().invoke([&] { SetWindowPos(o->hwnd, nullptr, onscreenPoint().x + 30, onscreenPoint().y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE); });
        const Snap om = snap(o->hwnd);
        EXPECT(restoreTwice(e) == RestoreOutcome::AlreadyFine && snap(o->hwnd) == om);
    } else {
        unverified("no monitor");
    }
    // Hiding again after the program faded itself in (our TRANSPARENT still on it) starts from a clean state.
    auto r = makeWin(Kind::Lwa, offscreenPoint());
    const auto path = newJournalPath();
    WindowMover m(moverConfig(path));
    EXPECT(m.hideWindow(itemFor(r->hwnd)) == MoveStatus::Ok);
    ui().invoke([&] { SetLayeredWindowAttributes(r->hwnd, 0, 180, LWA_ALPHA); });
    EXPECT(m.hideWindow(itemFor(r->hwnd)) == MoveStatus::Ok && looksHidden(r->hwnd));
    EXPECT(m.activeEntries()[0].lwaAlpha == 180 && !(m.activeEntries()[0].exStyle & WS_EX_TRANSPARENT));
    EXPECT(m.restoreAll() && snap(r->hwnd).alpha == 180 && !exists(path));
}

void tIdentity() { // [C5]
    auto w = makeWin(Kind::Normal, offscreenPoint());
    const Snap before = snap(w->hwnd);
    const auto path = newJournalPath();
    WindowMover m(moverConfig(path));
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::Ok);
    const auto good = m.activeEntries()[0];
    const Snap hiddenState = snap(w->hwnd);
    auto e = good;
    e.pid += 4;
    EXPECT(restoreEntry(e).outcome == RestoreOutcome::SkippedGone);
    e = good;
    e.processCreateTime += 1;
    EXPECT(restoreEntry(e).outcome == RestoreOutcome::SkippedGone);
    e = good;
    e.className = L"SomethingElse";
    EXPECT(restoreEntry(e).outcome == RestoreOutcome::SkippedGone);
    e = good;
    e.threadId += 4;
    EXPECT(restoreEntry(e).outcome == RestoreOutcome::SkippedGone);
    e = good;
    e.processCreateTime = 0; // Old code skipped the check and restored anyway.
    EXPECT(restoreEntry(e).outcome == RestoreOutcome::SkippedUnverifiable);
    EXPECT(snap(w->hwnd) == hiddenState); // None of these touched the window.
    // V1 entry: no class name and thread id, start time and pid match -> restored.
    e = good;
    e.className.clear();
    e.threadId = 0;
    EXPECT(restoreEntry(e).outcome == RestoreOutcome::Restored && snap(w->hwnd) == before);
    // Gone window.
    WindowJournalEntry dead = good;
    dead.hwnd = 0xFFFF1234u;
    EXPECT(restoreEntry(dead).outcome == RestoreOutcome::SkippedGone);
    EXPECT(outcomeClearsEntry(RestoreOutcome::Restored) && outcomeClearsEntry(RestoreOutcome::SkippedGone));
    EXPECT(!outcomeClearsEntry(RestoreOutcome::FailedLive) && !outcomeClearsEntry(RestoreOutcome::SkippedUnverifiable));

    // recoverAll keeps the unverifiable one on disk.
    e = good;
    e.processCreateTime = 0;
    const auto p2 = newJournalPath();
    JournalStore st(p2, noSnap());
    EXPECT(st.upsert(e) == JournalOp::Ok);
    const auto sum = st.recoverAll();
    EXPECT(sum.unverifiable == 1 && !sum.journalDeleted && st.read().entries.size() == 1);
    WindowMover startup(moverConfig(p2));
    RescueRequest request{};
    request.source = RescueTriggerSource::StartupRecovery;
    request.journalPath = p2;
    request.mover = &startup;
    const auto unverified = executeRescue(request);
    EXPECT(unverified.stillHidden == 1 && unverified.startupBlock() == StartupRecoveryBlock::WindowsUnrestored);
    EXPECT(startup.hiddenCount() == 0 && st.read().entries.size() == 1);

    // The HWND is live, but its stored process start time points to a prior owner.
    EXPECT(st.removeIfSame(e) == JournalOp::Ok);
    e = good;
    e.processCreateTime += 1;
    EXPECT(st.upsert(e) == JournalOp::Ok);
    const auto recycled = executeRescue(request);
    EXPECT(recycled.stillHidden == 0 && recycled.startupBlock() == StartupRecoveryBlock::None);
    EXPECT(!exists(p2) && snap(w->hwnd) == before);
}

void tCaptureRefusals() { // [B4] [C7] [C5] and contract section 3
    auto w = makeWin(Kind::Lwa, offscreenPoint());
    WindowJournalEntry e;
    ui().invoke([&] {
        SetWindowLongPtrW(w->hwnd, GWL_EXSTYLE, GetWindowLongPtrW(w->hwnd, GWL_EXSTYLE) | WS_EX_TRANSPARENT);
        SetLayeredWindowAttributes(w->hwnd, 0, 0, LWA_ALPHA);
    });
    std::string why;
    EXPECT(!captureWindowJournalEntry(w->hwnd, e, HideMethod::LayeredTransparent, &why) && !why.empty());
    const auto path = newJournalPath();
    WindowMover m(moverConfig(path));
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::Excluded && !exists(path));
    EXPECT(!captureWindowJournalEntry(reinterpret_cast<HWND>(static_cast<uintptr_t>(0xFFFF1234u)), e, HideMethod::LayeredTransparent));

    auto n = makeWin(Kind::Normal, offscreenPoint());
    const Snap before = snap(n->hwnd);
    const auto expectRefused = [&](WindowMover& mv, const WindowItem& it, MoveStatus st) {
        EXPECT(mv.hideWindow(it) == st);
        EXPECT(snap(n->hwnd) == before && mv.hiddenCount() == 0 && !exists(path));
    };
    // No watchdog protection, empty callback or false.
    auto cfg = moverConfig(path);
    cfg.canHide = [] { return false; };
    WindowMover np(cfg);
    expectRefused(np, itemFor(n->hwnd), MoveStatus::NotProtected); // [B8]
    cfg.canHide = nullptr;
    np.setConfig(cfg);
    expectRefused(np, itemFor(n->hwnd), MoveStatus::NotProtected);
    // Dry-run: no journal, no change, only a count.
    cfg = moverConfig(path);
    cfg.dryRun = true;
    WindowMover dry(cfg);
    expectRefused(dry, itemFor(n->hwnd), MoveStatus::DryRunSkipped);
    EXPECT(dry.dryRunPlannedCount() == 1 && !dry.isHidden(n->hwnd));
    EXPECT(dry.restoreAll() && dry.restoreWindow(n->hwnd) == MoveStatus::DryRunSkipped && dry.clampWindowsToVisibleMonitors({ itemFor(n->hwnd) }) == 0);
    EXPECT(snap(n->hwnd) == before);
    // Flags. [C10]
    for (int f = 0; f < 5; ++f) {
        auto it = itemFor(n->hwnd);
        if (f == 0) it.flags.elevated = true;
        if (f == 1) it.flags.protectedContent = true;
        if (f == 2) it.flags.hungSuspected = true;
        if (f == 3) it.flags.excluded = true;
        if (f == 4) it.flags.fullscreenGame = true;
        expectRefused(m, it, MoveStatus::Excluded);
    }
    auto wrongPid = itemFor(n->hwnd);
    wrongPid.pid += 4;
    expectRefused(m, wrongPid, MoveStatus::InvalidWindow);
    // Live capture protection, even when the flag is stale.
    ui().invoke([&] { SetWindowDisplayAffinity(n->hwnd, WDA_MONITOR); });
    DWORD aff = 0;
    GetWindowDisplayAffinity(n->hwnd, &aff);
    if (aff == WDA_NONE) unverified("SetWindowDisplayAffinity had no effect here");
    else expectRefused(m, itemFor(n->hwnd), MoveStatus::Excluded);
    ui().invoke([&] { SetWindowDisplayAffinity(n->hwnd, WDA_NONE); });
    // Invisible.
    ui().invoke([&] { ShowWindow(n->hwnd, SW_HIDE); });
    EXPECT(m.hideWindow(itemFor(n->hwnd)) == MoveStatus::Excluded && !exists(path));
}

void tRollback() { // [B1]
    const auto path = newJournalPath();
    auto w = makeWin(Kind::Normal, offscreenPoint());
    const Snap before = snap(w->hwnd);
    // Successful rollback: window untouched, record gone.
    auto cfg = moverConfig(path);
    cfg.applyAlphaZero = [](HWND) { return false; };
    WindowMover m(cfg);
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::StyleApplyFailed);
    EXPECT(snap(w->hwnd) == before && m.hiddenCount() == 0 && !exists(path));
    cfg = moverConfig(path);
    cfg.applyExStyle = [](HWND, int64_t) { return false; };
    m.setConfig(cfg);
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::StyleApplyFailed);
    EXPECT(snap(w->hwnd) == before && m.hiddenCount() == 0 && !exists(path));
    // Readback mismatch: alpha "applied" but not really, TRANSPARENT dropped.
    cfg = moverConfig(path);
    cfg.applyAlphaZero = [](HWND h) {
        ui().invoke([h] {
            SetLayeredWindowAttributes(h, 0, 0, LWA_ALPHA);
            SetWindowLongPtrW(h, GWL_EXSTYLE, GetWindowLongPtrW(h, GWL_EXSTYLE) & ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT));
        });
        return true;
    };
    m.setConfig(cfg);
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::ReadbackMismatchRolledBack);
    EXPECT(snap(w->hwnd) == before && m.hiddenCount() == 0 && !exists(path));

    // Rollback that cannot succeed right now (window stops answering): the record must stay.
    cfg = moverConfig(path);
    cfg.applyAlphaZero = [](HWND) {
        ui().hang(2500);
        return false;
    };
    m.setConfig(cfg);
    std::string why;
    const ULONGLONG t0 = nowMs();
    EXPECT(m.hideWindow(itemFor(w->hwnd), &why) == MoveStatus::RollbackFailed);
    EXPECT(nowMs() - t0 < 2300);
    EXPECT(m.isHidden(w->hwnd) && m.hiddenCount() == 1);
    EXPECT(readJournalFile(path).entries.size() == 1 && readJournalFile(path).entries == m.activeEntries());
    // While it is still stuck no second thread is started and the record stays.
    int failed = 0;
    EXPECT(!m.restoreAll(nullptr, &failed) && failed == 1 && readJournalFile(path).entries.size() == 1);
    ui().invoke([] {}); // Waits until the window thread is alive again.
    for (int i = 0; i < 100 && safe::hasPendingCall(w->hwnd); ++i) Sleep(10);
    EXPECT(m.restoreAll() && m.hiddenCount() == 0 && snap(w->hwnd) == before && !exists(path));
}

void tUnverifiableRollbackKeeps() { // [B1] second form: identity cannot be verified -> record stays
    const auto path = newJournalPath();
    auto w = makeWin(Kind::Normal, offscreenPoint());
    WindowMover m(moverConfig(path));
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::Ok);
    auto e = m.activeEntries()[0];
    JournalStore st(path, noSnap());
    EXPECT(st.removeIfSame(e) == JournalOp::Ok);
    e.processCreateTime = 0;
    EXPECT(st.upsert(e) == JournalOp::Ok);
    int restored = 0, failed = 0;
    EXPECT(!m.restoreAll(&restored, &failed));
    EXPECT(failed == 1 && restored == 1);
    const auto r = st.read();
    EXPECT(r.entries.size() == 1 && r.entries[0].processCreateTime == 0);
}

void tResidualEntries() { // [B2] [B3]
    const auto path = newJournalPath();
    auto residual = makeWin(Kind::Lwa, offscreenPoint());
    auto fresh = makeWin(Kind::Normal, offscreenPoint());
    const Snap rBefore = snap(residual->hwnd);
    const Snap fBefore = snap(fresh->hwnd);
    { // Earlier run that died without restoring.
        WindowMover dead(moverConfig(path));
        EXPECT(dead.hideWindow(itemFor(residual->hwnd)) == MoveStatus::Ok);
    }
    WindowMover m(moverConfig(path));
    EXPECT(m.hideWindow(itemFor(fresh->hwnd)) == MoveStatus::Ok);
    auto r = readJournalFile(path);
    EXPECT(r.entries.size() == 2); // The leftover is still there.
    EXPECT(m.restoreWindow(fresh->hwnd) == MoveStatus::Ok);
    r = readJournalFile(path);
    EXPECT(r.entries.size() == 1 && r.entries[0].hwnd == reinterpret_cast<uintptr_t>(residual->hwnd));
    EXPECT(looksHidden(residual->hwnd));
    // Nothing in memory, one on disk.
    int restored = 0, failed = 0;
    EXPECT(m.hiddenCount() == 0 && m.restoreAll(&restored, &failed) && restored == 1 && failed == 0);
    EXPECT(snap(residual->hwnd) == rBefore && snap(fresh->hwnd) == fBefore && !exists(path));

    // A leftover that only lives in memory and cannot be restored is written back to disk.
    const auto p2 = newJournalPath();
    WindowMover m2(moverConfig(p2));
    EXPECT(m2.hideWindow(itemFor(fresh->hwnd)) == MoveStatus::Ok);
    DeleteFileW(p2.c_str());
    ui().hang(2000);
    EXPECT(!m2.restoreAll() && m2.hiddenCount() == 1 && readJournalFile(p2).entries.size() == 1);
    ui().invoke([] {});
    for (int i = 0; i < 100 && safe::hasPendingCall(fresh->hwnd); ++i) Sleep(10);
    EXPECT(m2.restoreAll() && snap(fresh->hwnd) == fBefore && !exists(p2));
}

void tDamagedWithMover() { // [B3] [B15]
    const auto path = newJournalPath();
    auto w = makeWin(Kind::Normal, offscreenPoint());
    const Snap before = snap(w->hwnd);
    {
        WindowMover dead(moverConfig(path));
        EXPECT(dead.hideWindow(itemFor(w->hwnd)) == MoveStatus::Ok);
    }
    std::string d = slurp(path);
    d.resize(d.size() - 4);
    spit(path, d);
    RescueRequest req;
    req.journalPath = path;
    WindowMover m(moverConfig(path));
    req.mover = &m;
    const auto rep = executeRescue(req);
    EXPECT(snap(w->hwnd) == before);
    EXPECT(rep.exitCode() == 20 && rep.ok && rep.stillHidden == 0);
    EXPECT(!exists(path) && archivesOf(path).size() == 1);
}

void tSelfHiddenAndMoved() { // [C6]
    auto w = makeWin(Kind::Normal, offscreenPoint());
    const auto path = newJournalPath();
    WindowMover m(moverConfig(path));
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::Ok);
    ui().invoke([&] { ShowWindow(w->hwnd, SW_HIDE); }); // Closed to tray.
    EXPECT(m.restoreWindow(w->hwnd) == MoveStatus::Ok);
    EXPECT(!IsWindowVisible(w->hwnd) && !(GetWindowLongPtrW(w->hwnd, GWL_EXSTYLE) & (WS_EX_LAYERED | WS_EX_TRANSPARENT)));

    if (!haveMonitor()) {
        unverified("no monitor: moved windows");
        return;
    }
    auto u = makeWin(Kind::Ulw, onscreenPoint());
    EXPECT(m.hideWindow(itemFor(u->hwnd)) == MoveStatus::Ok);
    ui().invoke([&] { ShowWindow(u->hwnd, SW_HIDE); });
    EXPECT(m.restoreWindow(u->hwnd) == MoveStatus::Ok && !IsWindowVisible(u->hwnd));

    // Shifted layered window (alpha 1, so nothing noticeable is on screen).
    auto z = makeWin(Kind::LwaFaint, onscreenPoint(), nullptr, nullptr, kClass, 60, 60);
    const Snap zb = snap(z->hwnd);
    auto cfg = moverConfig(path);
    cfg.testShiftAfterStylePx = 37;
    WindowMover s(cfg);
    EXPECT(s.hideWindow(itemFor(z->hwnd)) == MoveStatus::Ok);
    const auto e = s.activeEntries()[0];
    EXPECT(snap(z->hwnd).rect == e.hiddenRect && e.moved() && e.hiddenRect.left == zb.rect.left + 37);
    EXPECT(readJournalFile(path).entries.size() == 1 && readJournalFile(path).entries[0] == e);
    EXPECT(s.restoreWindow(z->hwnd) == MoveStatus::Ok && snap(z->hwnd) == zb);
    // Style done, position not: finished by the next restore.
    EXPECT(s.hideWindow(itemFor(z->hwnd)) == MoveStatus::Ok);
    ui().invoke([&] { SetWindowLongPtrW(z->hwnd, GWL_EXSTYLE, zb.ex); });
    EXPECT(restoreEntry(e).outcome == RestoreOutcome::Restored && snap(z->hwnd) == zb);
    s.restoreAll();
    // [C4] The program moved itself meanwhile: style restored, position left alone, graded as inexact, record removed.
    EXPECT(s.hideWindow(itemFor(z->hwnd)) == MoveStatus::Ok);
    ui().invoke([&] { SetWindowPos(z->hwnd, nullptr, zb.rect.left + 400, zb.rect.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE); });
    EXPECT(restoreEntry(s.activeEntries()[0]).outcome == RestoreOutcome::RestoredInexact);
    EXPECT(snap(z->hwnd).rect.left == zb.rect.left + 400 && !(GetWindowLongPtrW(z->hwnd, GWL_EXSTYLE) & WS_EX_TRANSPARENT));
}

void tClampOnRestore() { // [B11]
    if (!haveMonitor()) {
        unverified("no monitor");
        return;
    }
    auto u = makeWin(Kind::Ulw, offscreenPoint()); // Where its monitor used to be.
    const auto path = newJournalPath();
    WindowMover m(moverConfig(path));
    const bool hiddenOk = m.hideWindow(itemFor(u->hwnd)) == MoveStatus::Ok;
    EXPECT(hiddenOk);
    if (!hiddenOk) return;
    const auto e = m.activeEntries()[0];
    const auto r = restoreEntry(e);
    EXPECT(r.outcome == RestoreOutcome::RestoredInexact && outcomeClearsEntry(r.outcome));
    RectPx now{};
    safe::readWindowRect(u->hwnd, now);
    EXPECT(safe::isReachable(now, safe::enumerateMonitors()));
    EXPECT(now.width() == 200 && now.height() == 120);
    EXPECT(!GetLayeredWindowAttributes(u->hwnd, nullptr, nullptr, nullptr));

    // Minimized meanwhile: stays minimized, comes back to a visible place. The ULW window is transparent.
    auto v = makeWin(Kind::Ulw, onscreenPoint());
    EXPECT(m.hideWindow(itemFor(v->hwnd)) == MoveStatus::Ok);
    ui().invoke([&] { ShowWindow(v->hwnd, SW_SHOWMINNOACTIVE); });
    EXPECT(m.restoreWindow(v->hwnd) == MoveStatus::Ok);
    ui().invoke([] {});
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    GetWindowPlacement(v->hwnd, &wp);
    const RectPx norm{ wp.rcNormalPosition.left, wp.rcNormalPosition.top, wp.rcNormalPosition.right, wp.rcNormalPosition.bottom };
    EXPECT(IsIconic(v->hwnd));
    EXPECT(norm.left == onscreenPoint().x && norm.top == onscreenPoint().y);

    // Maximized (style bit set directly, so nothing covers the screen) whose monitor is gone.
    auto z = makeWin(Kind::Ulw, onscreenPoint());
    ui().invoke([&] { SetWindowLongPtrW(z->hwnd, GWL_STYLE, GetWindowLongPtrW(z->hwnd, GWL_STYLE) | WS_MAXIMIZE); });
    const bool maxHidden = IsZoomed(z->hwnd) && m.hideWindow(itemFor(z->hwnd)) == MoveStatus::Ok;
    EXPECT(maxHidden);
    if (maxHidden) {
        const auto entries = m.activeEntries();
        WindowJournalEntry ze;
        for (const auto& a : entries) {
            if (a.hwnd == reinterpret_cast<uintptr_t>(z->hwnd)) ze = a;
        }
        EXPECT(ze.placement.showCmd == SW_SHOWMAXIMIZED);
        ze.origRect = { -30000, -30000, -29000, -29300 };
        ze.placement.rcNormalPosition = { -29900, -29900, -29700, -29780 };
        const HWND fg = GetForegroundWindow();
        const auto zr = restoreEntry(ze);
        ui().invoke([] {});
        EXPECT(outcomeClearsEntry(zr.outcome));
        safe::readWindowRect(z->hwnd, now);
        EXPECT(IsZoomed(z->hwnd));
        EXPECT(safe::isReachable(now, safe::enumerateMonitors()));
        EXPECT(GetForegroundWindow() != z->hwnd || fg == z->hwnd);
        wp.length = sizeof(wp);
        GetWindowPlacement(z->hwnd, &wp);
        const RectPx zn{ wp.rcNormalPosition.left, wp.rcNormalPosition.top, wp.rcNormalPosition.right, wp.rcNormalPosition.bottom };
        EXPECT(safe::isReachable(safe::workspaceToScreen(zn, true), safe::enumerateMonitors()));
    }
}

void tClampVisible() { // [C9]
    if (!haveMonitor()) {
        unverified("no monitor");
        return;
    }
    const auto path = newJournalPath();
    auto u = makeWin(Kind::Ulw, offscreenPoint());
    auto mini = makeWin(Kind::Ulw, offscreenPoint());
    ui().invoke([&] { SetWindowLongPtrW(mini->hwnd, GWL_STYLE, GetWindowLongPtrW(mini->hwnd, GWL_STYLE) | WS_MAXIMIZE); });
    const Snap miniBefore = snap(mini->hwnd);
    WindowMover m(moverConfig(path));
    const JournalStore before(path, noSnap());
    EXPECT(m.clampWindowsToVisibleMonitors({ itemFor(u->hwnd), itemFor(mini->hwnd) }) == 1);
    RectPx now{};
    safe::readWindowRect(u->hwnd, now);
    EXPECT(safe::isReachable(now, safe::enumerateMonitors()));
    EXPECT(snap(mini->hwnd) == miniBefore); // Maximized: untouched.
    EXPECT(!exists(path));                  // Record removed after the move.
    EXPECT(m.clampWindowsToVisibleMonitors({ itemFor(u->hwnd) }) == 0);
    // Journal not writable -> the window is not moved.
    const auto dir = std::filesystem::path(newJournalPath()).parent_path().wstring();
    WindowMover bad(moverConfig(dir));
    auto u2 = makeWin(Kind::Ulw, offscreenPoint());
    const Snap s2 = snap(u2->hwnd);
    EXPECT(bad.clampWindowsToVisibleMonitors({ itemFor(u2->hwnd) }) == 0 && snap(u2->hwnd) == s2);
    // A crash in the middle of clamping leaves a record that recovery drops without touching the window.
    WindowJournalEntry e;
    EXPECT(captureWindowJournalEntry(u2->hwnd, e, HideMethod::None));
    e.hiddenRect = { 1, 2, 3, 4 };
    EXPECT(restoreEntry(e).outcome == RestoreOutcome::AlreadyFine && snap(u2->hwnd) == s2);
    // Pure geometry.
    EXPECT((WindowMover::clampRectToWorkArea({ -50, -50, 150, 50 }, { 0, 0, 1000, 800 }) == RectPx{ 0, 0, 200, 100 }));
    EXPECT((WindowMover::clampRectToWorkArea({ 950, 790, 1150, 890 }, { 0, 0, 1000, 800 }) == RectPx{ 800, 700, 1000, 800 }));
    EXPECT((WindowMover::clampRectToWorkArea({ 0, 0, 5000, 5000 }, { 10, 20, 1000, 800 }) == RectPx{ 10, 20, 1000, 800 }));
    const std::vector<safe::MonitorRects> mons{ { { 0, 0, 1000, 800 }, { 0, 0, 1000, 760 } } };
    EXPECT(safe::isReachable({ 880, 0, 1500, 500 }, mons));
    EXPECT(!safe::isReachable({ 881, 0, 1500, 500 }, mons));
    EXPECT(!safe::isReachable({ 0, 701, 500, 1200 }, mons) && safe::isReachable({ 0, 700, 500, 1200 }, mons));
    EXPECT(safe::isReachable({ 990, 10, 1000, 20 }, mons)); // Smaller than the minimum, fully inside.
}

void tCrashPoints() { // Contract section 3 and 6
    struct Case {
        Kind kind;
        CrashInjectionPoint pt;
    };
    for (const Case c : { Case{ Kind::Normal, CrashInjectionPoint::AfterJournalWriteBeforeStyle },
             Case{ Kind::Normal, CrashInjectionPoint::AfterStyleBeforeMove },
             Case{ Kind::Ulw, CrashInjectionPoint::AfterStyleBeforeMove } }) {
        if (c.kind == Kind::Ulw && !haveMonitor()) {
            unverified("no monitor: ULW crash point");
            continue;
        }
        const auto path = newJournalPath();
        auto w = makeWin(c.kind, c.kind == Kind::Ulw ? onscreenPoint() : offscreenPoint());
        const Snap before = snap(w->hwnd);
        WindowMover m(moverConfig(path));
        int fired = 0;
        Snap atCrash;
        size_t onDisk = 0;
        m.setCrashInjection(c.pt, [&](CrashInjectionPoint) {
            ++fired;
            atCrash = snap(w->hwnd);
            onDisk = readJournalFile(path).entries.size();
            throw CrashSim{};
        });
        try {
            m.hideWindow(itemFor(w->hwnd));
            EXPECT(false);
        } catch (const CrashSim&) {
        }
        EXPECT(fired == 1 && onDisk == 1);
        if (c.kind == Kind::Normal && c.pt == CrashInjectionPoint::AfterStyleBeforeMove) EXPECT(atCrash.ex != before.ex && atCrash.alpha == 0);
        else EXPECT(atCrash == before); // ULW: right before the off-screen move.
        JournalStore st(path, noSnap());
        const auto sum = st.recoverAll();
        EXPECT(sum.failedLive == 0 && sum.journalDeleted && snap(w->hwnd) == before);
    }
    // MidRestoreHalfway with 1, 2 and 3 windows.
    for (int n = 1; n <= 3; ++n) {
        const auto path = newJournalPath();
        std::vector<std::unique_ptr<TestWin>> wins;
        std::vector<Snap> before;
        WindowMover m(moverConfig(path));
        for (int i = 0; i < n; ++i) {
            wins.push_back(makeWin(i % 2 ? Kind::Lwa : Kind::Normal, offscreenPoint()));
            before.push_back(snap(wins.back()->hwnd));
            EXPECT(m.hideWindow(itemFor(wins.back()->hwnd)) == MoveStatus::Ok);
        }
        int fired = 0, hiddenAtCrash = -1;
        size_t onDisk = 0;
        m.setCrashInjection(CrashInjectionPoint::MidRestoreHalfway, [&](CrashInjectionPoint) {
            ++fired;
            hiddenAtCrash = 0;
            for (auto& w : wins) hiddenAtCrash += looksHidden(w->hwnd) ? 1 : 0;
            onDisk = readJournalFile(path).entries.size();
            throw CrashSim{};
        });
        bool crashed = false;
        try {
            m.restoreAll();
        } catch (const CrashSim&) {
            crashed = true;
        }
        EXPECT(crashed == (n >= 2) && fired == (n >= 2 ? 1 : 0));
        if (n >= 2) {
            EXPECT(hiddenAtCrash == 1 && onDisk == 1); // n=2: 1 of 2, n=3: 2 of 3 restored.
            JournalStore st(path, noSnap());
            st.recoverAll();
        }
        for (int i = 0; i < n; ++i) EXPECT(snap(wins[i]->hwnd) == before[i]);
        EXPECT(!exists(path));
    }
}

void tOwned() { // [C10]
    const auto path = newJournalPath();
    auto host = makeWin(Kind::Normal, offscreenPoint());
    auto dlg = makeWin(Kind::Lwa, offscreenPoint(), host->hwnd);
    auto sub = makeWin(Kind::Normal, offscreenPoint(), dlg->hwnd);
    auto invisible = makeWin(Kind::Normal, offscreenPoint(), host->hwnd);
    ui().invoke([&] { ShowWindow(invisible->hwnd, SW_HIDE); });
    const Snap hb = snap(host->hwnd), db = snap(dlg->hwnd), sb = snap(sub->hwnd), ib = snap(invisible->hwnd);
    WindowMover m(moverConfig(path));
    EXPECT(m.hideWindow(itemFor(host->hwnd)) == MoveStatus::Ok);
    EXPECT(m.hiddenCount() == 3 && readJournalFile(path).entries.size() == 3);
    EXPECT(looksHidden(host->hwnd) && looksHidden(dlg->hwnd) && looksHidden(sub->hwnd) && !looksHidden(invisible->hwnd));
    EXPECT(m.restoreWindow(dlg->hwnd) == MoveStatus::Ok); // Asking for the dialog brings the whole family back.
    EXPECT(snap(host->hwnd) == hb && snap(dlg->hwnd) == db && snap(sub->hwnd) == sb && snap(invisible->hwnd) == ib);
    EXPECT(m.hiddenCount() == 0 && !exists(path));
}

void tMoverBookkeeping() {
    const auto path = newJournalPath();
    auto w = makeWin(Kind::Normal, offscreenPoint());
    const Snap before = snap(w->hwnd);
    WindowMover m(moverConfig(path));
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::Ok && m.hideWindow(itemFor(w->hwnd)) == MoveStatus::Ok);
    EXPECT(readJournalFile(path).entries.size() == 1);
    // The program showed itself again; hiding it again captures it anew.
    ui().invoke([&] { SetWindowLongPtrW(w->hwnd, GWL_EXSTYLE, before.ex); });
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::Ok && looksHidden(w->hwnd) && m.hiddenCount() == 1);
    EXPECT(m.restoreAll() && snap(w->hwnd) == before && m.hiddenCount() == 0);
    EXPECT(m.restoreWindow(w->hwnd) == MoveStatus::Ok);

    // Window destroyed while hidden: the record disappears, nothing is reported as failed.
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::Ok);
    w.reset();
    int restored = 0, failed = 0;
    EXPECT(m.restoreAll(&restored, &failed) && restored == 0 && failed == 0 && m.hiddenCount() == 0 && !exists(path));

    // Window changed between the journal write and the hide: untouched, no record.
    auto c = makeWin(Kind::Normal, offscreenPoint());
    m.setCrashInjection(CrashInjectionPoint::AfterJournalWriteBeforeStyle, [&](CrashInjectionPoint) {
        ui().invoke([&] { SetWindowPos(c->hwnd, nullptr, offscreenPoint().x - 50, offscreenPoint().y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE); });
    });
    EXPECT(m.hideWindow(itemFor(c->hwnd)) == MoveStatus::Excluded);
    EXPECT(!looksHidden(c->hwnd) && m.hiddenCount() == 0 && !exists(path));

    // The watchdog disappears after the journal write.
    int calls = 0;
    auto cfg = moverConfig(path);
    cfg.canHide = [&] { return ++calls == 1; };
    WindowMover w2(cfg);
    EXPECT(w2.hideWindow(itemFor(c->hwnd)) == MoveStatus::NotProtected && !looksHidden(c->hwnd) && !exists(path));
    EXPECT(WindowMover::selectHideMethod({}) == HideMethod::LayeredTransparent);
}

void tRescue() { // [B3] + contract 4/5
    const auto path = newJournalPath();
    auto w = makeWin(Kind::Lwa, offscreenPoint());
    const Snap before = snap(w->hwnd);
    {
        WindowMover dead(moverConfig(path));
        EXPECT(dead.hideWindow(itemFor(w->hwnd)) == MoveStatus::Ok);
    }
    // Dry-run: reads, reports, changes nothing, signals nothing.
    const std::wstring evtName = buildProcessObjectName(L"RescueUnit", L"t", GetCurrentProcessId(), 77);
    EXPECT(evtName.find(L"_P" + std::to_wstring(GetCurrentProcessId()) + L"_4d") != std::wstring::npos);
    EXPECT(evtName != buildProcessObjectName(L"RescueUnit", L"t", GetCurrentProcessId(), 78));
    EXPECT(evtName.rfind(buildSessionObjectName(L"RescueUnit", L"t"), 0) == 0);
    HANDLE evt = CreateEventW(nullptr, TRUE, FALSE, evtName.c_str());
    bool staged = true;
    RescueRequest req;
    req.journalPath = path;
    req.rescueEventName = evtName;
    req.onDisableStaging = [&] { staged = false; };
    req.dryRun = true;
    const std::string fileBefore = slurp(path);
    auto rep = executeRescue(req);
    EXPECT(staged && !rep.rescueEventSignaled && WaitForSingleObject(evt, 0) == WAIT_TIMEOUT);
    EXPECT(rep.stillHidden == 1 && looksHidden(w->hwnd) && slurp(path) == fileBefore);
    // A dry-run mover makes the request dry-run as well.
    auto dryCfg = moverConfig(path);
    dryCfg.dryRun = true;
    WindowMover dryMover(dryCfg);
    req.dryRun = false;
    req.mover = &dryMover;
    rep = executeRescue(req);
    EXPECT(looksHidden(w->hwnd) && staged && slurp(path) == fileBefore);
    // Real rescue: staging is disabled and the event is set before the window is restored.
    req.mover = nullptr;
    bool hiddenWhenDisabled = false;
    req.onDisableStaging = [&] {
        staged = false;
        hiddenWhenDisabled = looksHidden(w->hwnd);
    };
    rep = executeRescue(req);
    EXPECT(!staged && hiddenWhenDisabled && rep.rescueEventSignaled && WaitForSingleObject(evt, 0) == WAIT_OBJECT_0);
    EXPECT(snap(w->hwnd) == before && rep.exitCode() == 0 && rep.ok && rep.journalSummary.restored == 1 && !exists(path));
    CloseHandle(evt);
    // Mover with nothing in memory: the leftover on disk is restored, not deleted unrestored. [B3]
    {
        WindowMover dead(moverConfig(path));
        EXPECT(dead.hideWindow(itemFor(w->hwnd)) == MoveStatus::Ok);
    }
    WindowMover live(moverConfig(path));
    RescueRequest r2;
    r2.journalPath = path;
    r2.mover = &live;
    rep = executeRescue(r2);
    EXPECT(snap(w->hwnd) == before && rep.moverRestored == 1 && rep.exitCode() == 0 && !exists(path));
    // Nothing to do.
    rep = executeRescue(r2);
    EXPECT(rep.exitCode() == 0 && rep.moverRestored == 0);

    // Exit codes.
    RescueReport x;
    EXPECT(x.exitCode() == 0);
    x.journalSummary.readResult.status = JournalStatus::Damaged;
    EXPECT(x.exitCode() == 20);
    x.stillHidden = 1;
    EXPECT(x.exitCode() == 21);
    x = {};
    x.journalSummary.readResult.status = JournalStatus::IoError;
    EXPECT(x.exitCode() == 21);
    RescueRequest io;
    io.journalPath = std::filesystem::path(path).parent_path().wstring();
    EXPECT(executeRescue(io).exitCode() == 21);

    // Damaged leftover without a mover, one entry unverifiable: 21, entry stays on disk.
    const auto p2 = newJournalPath();
    WindowJournalEntry e;
    EXPECT(captureWindowJournalEntry(w->hwnd, e, HideMethod::LayeredTransparent));
    e.processCreateTime = 0;
    writeJournalFileAtomic(p2, { e }, 1, -1);
    auto L = splitLines(slurp(p2));
    L.pop_back();
    spit(p2, joinLines(L));
    RescueRequest r3;
    r3.journalPath = p2;
    EXPECT(executeRescue(r3).exitCode() == 21 && readJournalFile(p2).entries.size() == 1 && archivesOf(p2).size() == 1);

    // Default path: session and tag are part of it. [B14]
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    const std::wstring def = getDefaultJournalPath();
    const std::wstring tagged = getDefaultJournalPath(L"t:1");
    EXPECT(def.find(L"recovery_v2_S" + std::to_wstring(session) + L".txt") != std::wstring::npos);
    EXPECT(tagged.find(L"recovery_v2_S" + std::to_wstring(session) + L"_t_1.txt") != std::wstring::npos);
}

// Holds the journal lock on another thread until destroyed.
class LockHolder {
public:
    explicit LockHolder(const std::wstring& path) {
        go_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE held = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        t_ = std::thread([this, path, held] {
            HANDLE mx = CreateMutexW(nullptr, FALSE, safe::journalLockName(path).c_str());
            WaitForSingleObject(mx, INFINITE);
            SetEvent(held);
            WaitForSingleObject(go_, INFINITE);
            ReleaseMutex(mx);
            CloseHandle(mx);
        });
        WaitForSingleObject(held, INFINITE);
        CloseHandle(held);
    }
    ~LockHolder() {
        SetEvent(go_);
        t_.join();
        CloseHandle(go_);
    }
    LockHolder(const LockHolder&) = delete;
    LockHolder& operator=(const LockHolder&) = delete;

private:
    HANDLE go_ = nullptr;
    std::thread t_;
};

void tRecordVanishesWhileHiding() { // D
    const auto path = newJournalPath();
    auto w = makeWin(Kind::Normal, offscreenPoint());
    const Snap before = snap(w->hwnd);
    JournalStore other(path, noSnap());
    const auto deleteRecords = [&] {
        for (const auto& e : other.read().entries) EXPECT(other.removeIfSame(e) == JournalOp::Ok);
        EXPECT(!exists(path));
    };
    const auto realAlpha = [](HWND h) { return SetLayeredWindowAttributes(h, 0, 0, LWA_ALPHA) != FALSE; };

    // Deleted while alpha is being set.
    auto cfg = moverConfig(path);
    int calls = 0;
    cfg.applyAlphaZero = [&](HWND h) {
        ++calls;
        deleteRecords();
        return realAlpha(h);
    };
    WindowMover m(cfg);
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::Ok && calls == 1 && looksHidden(w->hwnd));
    EXPECT(readJournalFile(path).entries.size() == 1 && readJournalFile(path).entries == m.activeEntries());
    { // A crash now is recoverable from disk alone.
        const auto sum = other.recoverAll();
        EXPECT(sum.restored == 1 && sum.journalDeleted && snap(w->hwnd) == before);
    }
    EXPECT(m.restoreAll() && m.hiddenCount() == 0);

    // The real race: a whole rescue between the journal write and the style change.
    m.setConfig(moverConfig(path));
    int alreadyFine = 0;
    m.setCrashInjection(CrashInjectionPoint::AfterJournalWriteBeforeStyle, [&](CrashInjectionPoint) {
        alreadyFine = other.recoverAll().alreadyFine;
        EXPECT(!exists(path));
    });
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::Ok && alreadyFine == 1 && looksHidden(w->hwnd));
    EXPECT(readJournalFile(path).entries == m.activeEntries() && m.hiddenCount() == 1);
    EXPECT(m.restoreAll() && snap(w->hwnd) == before && !exists(path));

    // Other records stay when the lost one is written again.
    EXPECT(other.upsert(fakeEntry(1)) == JournalOp::Ok);
    cfg.applyAlphaZero = [&](HWND h) {
        for (const auto& e : other.read().entries) {
            if (e.hwnd == reinterpret_cast<uintptr_t>(h)) EXPECT(other.removeIfSame(e) == JournalOp::Ok);
        }
        return realAlpha(h);
    };
    m.setConfig(cfg);
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::Ok && readJournalFile(path).entries.size() == 2);
    EXPECT(m.restoreAll() && !exists(path) && snap(w->hwnd) == before);

    // Cannot be written again, I/O error: rolled back.
    cfg.applyAlphaZero = [&](HWND h) {
        deleteRecords();
        std::filesystem::create_directory(path); // A directory in its place.
        return realAlpha(h);
    };
    m.setConfig(cfg);
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::JournalWriteFailed);
    EXPECT(snap(w->hwnd) == before && m.hiddenCount() == 0);
    std::filesystem::remove(path);

    // Cannot be written again, lock busy: rolled back.
    std::unique_ptr<LockHolder> holder;
    cfg.applyAlphaZero = [&](HWND h) {
        deleteRecords();
        holder = std::make_unique<LockHolder>(path);
        return realAlpha(h);
    };
    m.setConfig(cfg);
    m.journal()->setLockTimeoutMs(150);
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::JournalWriteFailed);
    EXPECT(snap(w->hwnd) == before && m.hiddenCount() == 0 && !exists(path));
    holder.reset();

    // Cannot be written again and cannot be rolled back (window hangs): reported, kept in memory, written back later.
    cfg.applyAlphaZero = [&](HWND h) {
        deleteRecords();
        std::filesystem::create_directory(path);
        const bool ok = realAlpha(h);
        ui().hang(1500);
        return ok;
    };
    m.setConfig(cfg);
    EXPECT(m.hideWindow(itemFor(w->hwnd)) == MoveStatus::RollbackFailed && m.isHidden(w->hwnd));
    std::filesystem::remove(path);
    EXPECT(!m.restoreAll() && readJournalFile(path).entries == m.activeEntries());
    ui().invoke([] {});
    for (int i = 0; i < 100 && safe::hasPendingCall(w->hwnd); ++i) Sleep(10);
    EXPECT(m.restoreAll() && snap(w->hwnd) == before && !exists(path));

    // Off-screen method and the shifted layered window, record deleted right before the move.
    if (!haveMonitor()) {
        unverified("no monitor: moved windows");
        return;
    }
    m.setConfig(moverConfig(path));
    auto u = makeWin(Kind::Ulw, onscreenPoint());
    const Snap ub = snap(u->hwnd);
    m.setCrashInjection(CrashInjectionPoint::AfterStyleBeforeMove, [&](CrashInjectionPoint) { deleteRecords(); });
    EXPECT(m.hideWindow(itemFor(u->hwnd)) == MoveStatus::Ok);
    EXPECT(readJournalFile(path).entries.size() == 1 && readJournalFile(path).entries == m.activeEntries());
    EXPECT(m.restoreAll() && snap(u->hwnd) == ub && !exists(path));
    cfg = moverConfig(path);
    cfg.testShiftAfterStylePx = 37;
    m.setConfig(cfg);
    auto z = makeWin(Kind::LwaFaint, onscreenPoint(), nullptr, nullptr, kClass, 60, 60);
    const Snap zb = snap(z->hwnd);
    m.setCrashInjection(CrashInjectionPoint::AfterStyleBeforeMove, [&](CrashInjectionPoint) { deleteRecords(); });
    EXPECT(m.hideWindow(itemFor(z->hwnd)) == MoveStatus::Ok);
    EXPECT(readJournalFile(path).entries.size() == 1 && readJournalFile(path).entries == m.activeEntries());
    EXPECT(m.restoreAll() && snap(z->hwnd) == zb && !exists(path));
    // A rescue that came after the style change: the window is visible again, so this is not a successful hide.
    m.setCrashInjection(CrashInjectionPoint::AfterStyleBeforeMove, [&](CrashInjectionPoint) { EXPECT(other.recoverAll().restored == 1); });
    EXPECT(m.hideWindow(itemFor(z->hwnd)) == MoveStatus::JournalWriteFailed);
    EXPECT(snap(z->hwnd) == zb && m.hiddenCount() == 0 && !exists(path));
}

void tWriteBackResults() { // E
    RescueReport x;
    x.journalSummary.writeBack = JournalOp::Busy;
    EXPECT(x.exitCode() == 21);
    x.journalSummary.writeBack = JournalOp::IoError;
    EXPECT(x.exitCode() == 21);
    x.journalSummary.writeBack = JournalOp::ArchiveFailed;
    EXPECT(x.exitCode() == 20);
    x.journalSummary.writeBack = JournalOp::Ok;
    EXPECT(x.exitCode() == 0);

    // Lock held by someone else: the windows still come back, the records stay, and it is reported.
    const auto path = newJournalPath();
    auto a = makeWin(Kind::Normal, offscreenPoint());
    auto b = makeWin(Kind::Lwa, offscreenPoint());
    const Snap ab = snap(a->hwnd), bb = snap(b->hwnd);
    {
        WindowMover dead(moverConfig(path));
        EXPECT(dead.hideWindow(itemFor(a->hwnd)) == MoveStatus::Ok && dead.hideWindow(itemFor(b->hwnd)) == MoveStatus::Ok);
    }
    JournalStore st(path, noSnap());
    st.setLockTimeoutMs(150);
    {
        LockHolder hold(path);
        const ULONGLONG t0 = nowMs();
        const auto sum = st.recoverAll();
        EXPECT(sum.writeBack == JournalOp::Busy && sum.restored == 2 && !sum.journalDeleted);
        EXPECT(nowMs() - t0 < 2000); // Does not wait again for every entry.
        EXPECT(snap(a->hwnd) == ab && snap(b->hwnd) == bb && readJournalFile(path).entries.size() == 2);
        RescueRequest req;
        req.journalPath = path;
        EXPECT(executeRescue(req).exitCode() == 21);
        WindowMover live(moverConfig(path));
        live.journal()->setLockTimeoutMs(150);
        req.mover = &live;
        const auto rep = executeRescue(req);
        EXPECT(rep.exitCode() == 21 && rep.stillHidden == 0 && rep.journalSummary.writeBack == JournalOp::Busy);
    }
    auto sum = st.recoverAll();
    EXPECT(sum.writeBack == JournalOp::Ok && sum.alreadyFine == 2 && sum.journalDeleted);

    // Read-only file: removing and rewriting both fail with an I/O error.
    for (const int entries : { 1, 2 }) {
        const auto p = newJournalPath();
        std::vector<WindowJournalEntry> es;
        for (int i = 0; i < entries; ++i) es.push_back(fakeEntry(i + 1));
        writeJournalFileAtomic(p, es, 1, -1);
        SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_READONLY);
        JournalStore ro(p, noSnap());
        sum = ro.recoverAll();
        EXPECT(sum.skippedGone == entries && sum.writeBack == JournalOp::IoError && !sum.journalDeleted);
        RescueRequest req;
        req.journalPath = p;
        EXPECT(executeRescue(req).exitCode() == 21);
        EXPECT(readJournalFile(p).entries == es);
        SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
        EXPECT(executeRescue(req).exitCode() == 0 && !exists(p));
    }

    // Worst one wins: the first removal fails with an I/O error, the second one finds the lock busy.
    const auto p = newJournalPath();
    const auto ev = fakeEntry(1);
    writeJournalFileAtomic(p, { ev, fakeEntry(2) }, 1, -1);
    SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_READONLY);
    JournalStore mix(p, noSnap());
    mix.setLockTimeoutMs(5);
    std::unique_ptr<LockHolder> holder;
    std::thread later([&] { // The first failing rewrite retries for about 200 ms; the lock is queued up meanwhile.
        Sleep(60);
        holder = std::make_unique<LockHolder>(p);
    });
    sum = mix.recoverAll();
    later.join();
    EXPECT(sum.writeBack == JournalOp::IoError);
    holder.reset();
    SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
}

void tHungWindow() { // [B7]
    UiThread other; // Its own thread, so the normal window keeps answering.
    const auto path = newJournalPath();
    auto hung = makeWin(Kind::Normal, offscreenPoint(), nullptr, &other);
    auto hungUlw = haveMonitor() ? makeWin(Kind::Ulw, onscreenPoint(), nullptr, &other) : nullptr;
    auto normal = makeWin(Kind::Lwa, offscreenPoint());
    const Snap hb = snap(hung->hwnd), nb = snap(normal->hwnd);
    const Snap ub = hungUlw ? snap(hungUlw->hwnd) : Snap{};
    {
        WindowMover m(moverConfig(path));
        EXPECT(m.hideWindow(itemFor(hung->hwnd)) == MoveStatus::Ok);
        if (hungUlw) EXPECT(m.hideWindow(itemFor(hungUlw->hwnd)) == MoveStatus::Ok);
        EXPECT(m.hideWindow(itemFor(normal->hwnd)) == MoveStatus::Ok);
    }
    const auto entries = readJournalFile(path).entries; // hung, (hungUlw), normal
    const size_t hungCount = hungUlw ? 2 : 1;
    EXPECT(entries.size() == hungCount + 1 && entries.back().hwnd == reinterpret_cast<uintptr_t>(normal->hwnd));
    other.hang(8000);
    const ULONGLONG t0 = nowMs();
    const auto res = restoreEntries(entries);
    const ULONGLONG took = nowMs() - t0;
    printf("  restoreEntries([hung%s, normal]) took %llu ms\n", hungUlw ? ", hung ULW" : "", took);
    EXPECT(took < 3000);
    EXPECT(res.size() == entries.size() && res.back().outcome == RestoreOutcome::Restored && snap(normal->hwnd) == nb);
    for (size_t i = 0; i < hungCount && i < res.size(); ++i) EXPECT(res[i].outcome == RestoreOutcome::FailedLive);
    // The visibility step does not need the window's thread: alpha is back although the window is hung.
    BYTE alpha = 0;
    EXPECT(GetLayeredWindowAttributes(hung->hwnd, nullptr, &alpha, nullptr) && alpha == 255);
    // Recovery keeps the records of the hung windows, and does not pile up threads.
    JournalStore st(path, noSnap());
    const ULONGLONG t1 = nowMs();
    const auto sum = st.recoverAll();
    EXPECT(nowMs() - t1 < 3000);
    EXPECT(sum.failedLive == static_cast<int>(hungCount) && sum.alreadyFine == 1 && !sum.journalDeleted);
    EXPECT(st.read().entries.size() == hungCount);
    for (int i = 0; i < 3; ++i) EXPECT(restoreEntry(entries[0]).outcome == RestoreOutcome::FailedLive);
    // A hung window is refused for hiding, quickly.
    auto other2 = makeWin(Kind::Normal, offscreenPoint());
    (void)other2;
    WindowMover m(moverConfig(newJournalPath()));
    const ULONGLONG t2 = nowMs();
    EXPECT(m.hideWindow(itemFor(hung->hwnd)) == MoveStatus::Excluded);
    EXPECT(nowMs() - t2 < 1500);

    other.invoke([] {}); // Waits until it answers again.
    for (int i = 0; i < 100 && safe::hasPendingCall(hung->hwnd); ++i) Sleep(10);
    const auto last = st.recoverAll();
    EXPECT(last.failedLive == 0 && last.journalDeleted);
    EXPECT(snap(hung->hwnd) == hb);
    if (hungUlw) {
        EXPECT(snap(hungUlw->hwnd) == ub);
        hungUlw.reset();
    }
    hung.reset();
}

void tStartupRecoveryBlock() {
    using Block = StartupRecoveryBlock;
    RescueReport report{};
    EXPECT(report.startupBlock() == Block::None);

    report.stillHidden = 1;
    EXPECT(report.startupBlock() == Block::WindowsUnrestored);
    report.stillHidden = 0;

    report.journalSummary.readResult.lockUnavailable = true;
    EXPECT(report.startupBlock() == Block::JournalUnavailable);
    report.journalSummary.readResult.lockUnavailable = false;
    report.journalSummary.readResult.status = JournalStatus::IoError;
    EXPECT(report.startupBlock() == Block::JournalUnavailable);
    report.journalSummary.readResult.status = JournalStatus::NotFound;
    report.journalSummary.writeBack = JournalOp::Busy;
    EXPECT(report.startupBlock() == Block::JournalUnavailable);
    report.journalSummary.writeBack = JournalOp::IoError;
    EXPECT(report.startupBlock() == Block::JournalUnavailable);

    report.journalSummary.writeBack = JournalOp::ArchiveFailed;
    report.journalSummary.readResult.status = JournalStatus::Damaged;
    EXPECT(report.exitCode() == 20 && report.startupBlock() == Block::None);
    EXPECT(report.journalDamaged());
    report.stillHidden = 1;
    EXPECT(report.exitCode() == 21 && report.startupBlock() == Block::WindowsUnrestored);
    EXPECT(report.journalDamaged()); // Still known while an unrestored window decides the exit code.
    for (const JournalStatus st : { JournalStatus::NotFound, JournalStatus::Ok, JournalStatus::EmptyOk, JournalStatus::LegacyV1Ok,
             JournalStatus::IoError }) {
        RescueReport intact{};
        intact.journalSummary.readResult.status = st;
        EXPECT(!intact.journalDamaged());
    }
    RescueReport unarchived{};
    unarchived.journalSummary.writeBack = JournalOp::ArchiveFailed;
    EXPECT(unarchived.journalDamaged());

    // A real unreadable path is reported even before the mover table has entries.
    const auto unreadable = newJournalPath();
    EXPECT(CreateDirectoryW(unreadable.c_str(), nullptr));
    WindowMover mover(moverConfig(unreadable));
    RescueRequest request{};
    request.source = RescueTriggerSource::StartupRecovery;
    request.journalPath = unreadable;
    request.mover = &mover;
    const auto failed = executeRescue(request);
    EXPECT(failed.exitCode() == 21 && failed.startupBlock() == Block::JournalUnavailable);
    EXPECT(RemoveDirectoryW(unreadable.c_str()));
    EXPECT(executeRescue(request).startupBlock() == Block::None);
}

void tTimedCalls() {
    UiThread other;
    auto w = makeWin(Kind::Normal, offscreenPoint(), nullptr, &other);
    other.hang(1500);
    int dummy = 0;
    const auto sh = std::make_shared<std::atomic<int>>(0);
    const HWND h = w->hwnd;
    const ULONGLONG t0 = nowMs();
    EXPECT(safe::runWithTimeout(h, 200, [sh, h] { SendMessageW(h, WM_NULL, 0, 0); ++*sh; }) == safe::CallStatus::TimedOut);
    EXPECT(safe::hasPendingCall(h));
    EXPECT(safe::runWithTimeout(h, 200, [&] { ++dummy; }) == safe::CallStatus::Refused); // No second thread.
    EXPECT(nowMs() - t0 < 1000 && dummy == 0 && sh->load() == 0);
    other.invoke([] {});
    for (int i = 0; i < 200 && safe::hasPendingCall(h); ++i) Sleep(10);
    EXPECT(!safe::hasPendingCall(h) && sh->load() == 1);
    EXPECT(safe::runWithTimeout(h, 500, [sh] { ++*sh; }) == safe::CallStatus::Done && sh->load() == 2);
    // A window of the calling thread is handled inline (no deadlock).
    bool inl = false;
    other.invoke([&] { inl = safe::runWithTimeout(h, 100, [h] { SendMessageW(h, WM_NULL, 0, 0); }) == safe::CallStatus::Done; });
    EXPECT(inl);
}

void tConcurrentRestore() { // B5: main process and watchdog restoring the same windows at once
    const auto path = newJournalPath();
    std::vector<std::unique_ptr<TestWin>> wins;
    std::vector<Snap> before;
    {
        WindowMover m(moverConfig(path));
        for (int i = 0; i < 6; ++i) {
            wins.push_back(makeWin(i % 2 ? Kind::Lwa : Kind::Normal, offscreenPoint()));
            before.push_back(snap(wins.back()->hwnd));
            EXPECT(m.hideWindow(itemFor(wins.back()->hwnd)) == MoveStatus::Ok);
        }
    }
    const auto run = [&] {
        JournalStore st(path, noSnap());
        for (int i = 0; i < 3; ++i) st.recoverAll();
    };
    std::thread a(run), b(run);
    a.join();
    b.join();
    JournalStore(path, noSnap()).recoverAll();
    for (size_t i = 0; i < wins.size(); ++i) EXPECT(snap(wins[i]->hwnd) == before[i]);
    EXPECT(!exists(path));
}

void tLayeredRefusedOffscreenFallback() {
    if (!haveMonitor()) {
        unverified("no monitor");
        return;
    }
    const auto path = newJournalPath();
    auto w = makeWin(Kind::Normal, onscreenPoint(), nullptr, nullptr, kClassStripLayered);
    const Snap before = snap(w->hwnd);
    EXPECT((before.ex & WS_EX_LAYERED) == 0 && (before.ex & WS_EX_TRANSPARENT) == 0);

    g_stripLayeredCalls.store(0);
    WindowMover m(moverConfig(path));
    std::string why;
    // First hide: target strips WS_EX_LAYERED in WM_STYLECHANGING -> must clean up WS_EX_TRANSPARENT
    // and fall back atomically to journaled OffscreenSharedThumb.
    EXPECT(m.hideWindow(itemFor(w->hwnd), &why) == MoveStatus::Ok);
    EXPECT(g_stripLayeredCalls.load() >= 1);
    EXPECT(m.isHidden(w->hwnd) && m.hiddenCount() == 1);
    const Snap during = snap(w->hwnd);
    EXPECT(during.ex == before.ex);
    EXPECT(!safe::intersectsAnyMonitor(during.rect, safe::enumerateMonitors()));
    const auto disk = readJournalFile(path);
    EXPECT(disk.status == JournalStatus::Ok && disk.entries.size() == 1);
    if (disk.entries.size() == 1) {
        EXPECT(disk.entries[0].hideMethod == HideMethod::OffscreenSharedThumb);
        EXPECT(disk.entries[0].appliedBits == 0);
        EXPECT(disk.entries[0].origRect == before.rect);
    }

    // Normal restore returns pixel-for-pixel to original position & exStyle.
    EXPECT(m.restoreWindow(w->hwnd) == MoveStatus::Ok);
    EXPECT(m.hiddenCount() == 0 && !exists(path));
    EXPECT(snap(w->hwnd) == before);

    // Second hide: cached layered refusal skips WS_EX_LAYERED attempt entirely (zero WM_STYLECHANGING calls).
    const int callsBeforeSecond = g_stripLayeredCalls.load();
    EXPECT(m.hideWindow(itemFor(w->hwnd), &why) == MoveStatus::Ok);
    EXPECT(g_stripLayeredCalls.load() == callsBeforeSecond);
    EXPECT(!safe::intersectsAnyMonitor(snap(w->hwnd).rect, safe::enumerateMonitors()));

    // Watchdog / disk-only crash recovery also restores it cleanly.
    const auto rec = JournalStore(path, noSnap()).recoverAll();
    EXPECT(rec.restored == 1 && rec.journalDeleted);
    EXPECT(snap(w->hwnd) == before);
}

void tLayeredStrippedOnPaintOffscreenFallback() {
    if (!haveMonitor()) {
        unverified("no monitor");
        return;
    }
    const auto path = newJournalPath();
    auto w = makeWin(Kind::Normal, onscreenPoint(), nullptr, nullptr, kClassStripLayeredOnPaint);
    const Snap before = snap(w->hwnd);
    EXPECT((before.ex & WS_EX_LAYERED) == 0 && (before.ex & WS_EX_TRANSPARENT) == 0);

    g_stripLayeredOnPaintCalls.store(0);
    WindowMover m(moverConfig(path));
    std::string why;
    // First hide: target accepts WS_EX_LAYERED + LWA_ALPHA=0, then strips WS_EX_LAYERED during WM_PAINT
    // (like Qt6 FramelessWindowHint / qfluentwidgets). Mover must detect via 1x1 paint probe, clear stuck
    // WS_EX_TRANSPARENT, cache layered refusal, and fall back atomically to OffscreenSharedThumb.
    EXPECT(m.hideWindow(itemFor(w->hwnd), &why) == MoveStatus::Ok);
    EXPECT(g_stripLayeredOnPaintCalls.load() >= 1);
    EXPECT(m.isHidden(w->hwnd) && m.hiddenCount() == 1);
    const Snap during = snap(w->hwnd);
    EXPECT(during.ex == before.ex);
    EXPECT(!safe::intersectsAnyMonitor(during.rect, safe::enumerateMonitors()));
    const auto disk = readJournalFile(path);
    EXPECT(disk.status == JournalStatus::Ok && disk.entries.size() == 1);
    if (disk.entries.size() == 1) {
        EXPECT(disk.entries[0].hideMethod == HideMethod::OffscreenSharedThumb);
        EXPECT(disk.entries[0].appliedBits == 0);
        EXPECT(disk.entries[0].origRect == before.rect);
    }

    EXPECT(m.restoreWindow(w->hwnd) == MoveStatus::Ok);
    EXPECT(m.hiddenCount() == 0 && !exists(path));
    EXPECT(snap(w->hwnd) == before);

    // Second hide: cached layered refusal skips WS_EX_LAYERED + WM_PAINT probe completely.
    const int callsBeforeSecond = g_stripLayeredOnPaintCalls.load();
    EXPECT(m.hideWindow(itemFor(w->hwnd), &why) == MoveStatus::Ok);
    EXPECT(g_stripLayeredOnPaintCalls.load() == callsBeforeSecond);
    EXPECT(!safe::intersectsAnyMonitor(snap(w->hwnd).rect, safe::enumerateMonitors()));

    // Disk-only Watchdog recovery restores pixel-for-pixel.
    const auto rec = JournalStore(path, noSnap()).recoverAll();
    EXPECT(rec.restored == 1 && rec.journalDeleted);
    EXPECT(snap(w->hwnd) == before);
}

void tLayeredStrippedDelayedRehidePromotesOffscreen() {
    if (!haveMonitor()) {
        unverified("no monitor");
        return;
    }
    const auto path = newJournalPath();
    auto w = makeWin(Kind::Normal, onscreenPoint());
    const Snap before = snap(w->hwnd);
    WindowMover m(moverConfig(path));
    std::string why;

    // Initial hide succeeds with LayeredTransparent and passes the 1x1 paint probe.
    EXPECT(m.hideWindow(itemFor(w->hwnd), &why) == MoveStatus::Ok);
    const auto* firstEntry = m.findHidden(w->hwnd);
    EXPECT(firstEntry && firstEntry->hideMethod == HideMethod::LayeredTransparent);
    EXPECT(safe::looksHiddenByUs(w->hwnd));

    // Simulate an app stripping WS_EX_LAYERED asynchronously later (leaving WS_EX_TRANSPARENT stuck).
    ui().invoke([&] {
        const LONG_PTR exNow = GetWindowLongPtrW(w->hwnd, GWL_EXSTYLE);
        SetWindowLongPtrW(w->hwnd, GWL_EXSTYLE, exNow & ~WS_EX_LAYERED);
    });
    EXPECT(!safe::looksHiddenByUs(w->hwnd));
    EXPECT((GetWindowLongPtrW(w->hwnd, GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0);

    // Self-healing re-hide clears stuck WS_EX_TRANSPARENT, records layered refusal, and promotes to OffscreenSharedThumb.
    EXPECT(m.hideWindow(itemFor(w->hwnd), &why) == MoveStatus::Ok);
    const auto* promotedEntry = m.findHidden(w->hwnd);
    EXPECT(promotedEntry && promotedEntry->hideMethod == HideMethod::OffscreenSharedThumb);
    const Snap promotedSnap = snap(w->hwnd);
    EXPECT(promotedSnap.ex == before.ex);
    EXPECT(!safe::intersectsAnyMonitor(promotedSnap.rect, safe::enumerateMonitors()));

    EXPECT(m.restoreWindow(w->hwnd) == MoveStatus::Ok);
    EXPECT(snap(w->hwnd) == before);
    EXPECT(!exists(path));
}

} // namespace

void tDeElevatedLaunchGuards() {
    EXPECT(!win::safe::shellExecuteDeElevated(L""));
    EXPECT(!win::safe::shellExecuteDeElevated(L"C:\\StageDeck_NoSuchPath_9f3a\\missing.exe"));

    // When this test runner is elevated (High integrity), verify via Explorer COM (which works even from
    // non-interactive desktops) that shellExecuteDeElevated spawns a Medium-integrity (S-1-16-8192) child
    // instead of inheriting High (S-1-16-12288).
    if (win::WindowTracker::isCurrentProcessElevated()) {
        const std::filesystem::path probeOut = tempRoot() / L"deelev_whoami.txt";
        std::error_code ec;
        std::filesystem::create_directories(tempRoot(), ec);
        std::filesystem::remove(probeOut, ec);
        const std::wstring args = L"/c whoami /groups > \"" + probeOut.wstring() + L"\"";
        EXPECT(win::safe::shellExecuteDeElevated(L"cmd.exe", args, {}, L"open", SW_HIDE));
        std::string content;
        for (int i = 0; i < 40; ++i) {
            Sleep(100);
            std::ifstream ifs(probeOut, std::ios::binary);
            if (ifs) {
                content.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                if (content.find("S-1-16-") != std::string::npos) break;
            }
        }
        EXPECT(content.find("S-1-16-8192") != std::string::npos);
        EXPECT(content.find("S-1-16-12288") == std::string::npos);
    }
}

int runRecoveryUnitTests() {
    g_fail = g_pass = g_unverified = 0;
    const HWND fgBefore = GetForegroundWindow();
    const std::vector<std::pair<const char*, void (*)()>> tests{
        { "class name encoding", tEncoding },
        { "journal round trip", tRoundTrip },
        { "journal V1 compat", tV1Compat },
        { "journal damage detection [C8]", tDamage },
        { "store upsert/removeIfSame/generation [B5]", tStoreBasics },
        { "store: no lost entries, two stores and threads [B2][B5]", tNoLostEntries },
        { "store: damaged archive, failed entry written back [B15]", tArchive },
        { "store: lock busy / other path / abandoned [B5]", tLock },
        { "snap setting via fake access [C8][A12]", tSnap },
        { "hide/restore all fields equal", tRoundTripWindows },
        { "program's own style changes survive [C3]", tKeepProgramChanges },
        { "half-done hide is recoverable [C2]", tHalfDone },
        { "AlreadyFine untouched, ULW never SLWA [C2][C3]", tAlreadyFineAndUlw },
        { "A(1) alpha 0 without TRANSPARENT is restored", tAlphaZeroWithoutTransparent },
        { "A(2) own alpha kept, our TRANSPARENT cleared", tOwnAlphaKeepsTransparentBit },
        { "A(3) ULW by now: LAYERED kept, never SLWA", tUlwKeepsLayered },
        { "half-done versus ULW, measured", tHalfVersusUlwMeasured },
        { "counter-example: own alpha 0 stays invisible", tOwnAlphaZeroUntouched },
        { "identity checks [C5]", tIdentity },
        { "capture and hide refusals [B4][B8][C7][C10]", tCaptureRefusals },
        { "rollback failure keeps the record [B1]", tRollback },
        { "unverifiable record stays on disk [B1][C5]", tUnverifiableRollbackKeeps },
        { "leftover disk entries survive and are restored [B2][B3]", tResidualEntries },
        { "damaged journal with live mover [B3][B15]", tDamagedWithMover },
        { "self-hidden, shifted and self-moved windows [C4][C6]", tSelfHiddenAndMoved },
        { "clamp to visible area on restore [B11]", tClampOnRestore },
        { "clamp visible windows writes a record [C9]", tClampVisible },
        { "crash points", tCrashPoints },
        { "owned windows follow the host [C10]", tOwned },
        { "mover bookkeeping", tMoverBookkeeping },
        { "rescue service [B3][B14]", tRescue },
        { "D: record deleted while hiding is written again", tRecordVanishesWhileHiding },
        { "E: write-back Busy/IoError is reported", tWriteBackResults },
        { "hung window does not block [B7]", tHungWindow },
        { "startup recovery blocks hides until verified", tStartupRecoveryBlock },
        { "runWithTimeout", tTimedCalls },
        { "concurrent recovery [B5]", tConcurrentRestore },
        { "WPF/WM_STYLECHANGING layered refusal falls back to OffscreenSharedThumb", tLayeredRefusedOffscreenFallback },
        { "Qt6/WM_PAINT layered stripping falls back to OffscreenSharedThumb", tLayeredStrippedOnPaintOffscreenFallback },
        { "Delayed async WS_EX_LAYERED stripping promotes to OffscreenSharedThumb", tLayeredStrippedDelayedRehidePromotesOffscreen },
        { "De-elevated shell launch via Explorer produces Medium child", tDeElevatedLaunchGuards },
    };
    for (const auto& [name, fn] : tests) {
        g_test = name;
        const int failsBefore = g_fail;
        const int unvBefore = g_unverified;
        const ULONGLONG t0 = nowMs();
        fn();
        const char* verdict = g_fail != failsBefore ? "FAIL" : (g_unverified != unvBefore ? "PASS (partly UNVERIFIED)" : "PASS");
        printf("[%s] %s (%llu ms)\n", verdict, name, nowMs() - t0);
        fflush(stdout);
    }
    printf("unit_recovery: PASS=%d FAIL=%d UNVERIFIED=%d foregroundChanged=%d\n", g_pass, g_fail, g_unverified,
        GetForegroundWindow() != fgBefore ? 1 : 0);
    std::error_code ec;
    std::filesystem::remove_all(tempRoot(), ec);
    return g_fail;
}
