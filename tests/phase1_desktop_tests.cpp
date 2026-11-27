// Phase 1 desktop verification (docs/phase1_contract.md, REVIEW_phase1.md A1-A10, A13, A14, rules 1-7).
//
// Runs on the real desktop, needs no keyboard/mouse, never uses SendInput / SetCursorPos, changes no system setting and
// only ever moves or restyles windows that this program created itself (EC-7 only reads other windows).
//
// Exit codes: 0 everything PASS (only "real key press" and "foreground not obtainable" may stay unverified)
//             1 at least one FAIL             2 no FAIL, but something else is unverified
//            70 recovery journal exists       71 a StageDeck process is already running
//            72 environment problem (job object, product executables, elevated)   73 cannot prepare the evidence folder
//            74 an executable is older than the sources it is built from
#include "common/Utf8.h"
#include "window/RecoveryJournal.h"
#include "window/RescueService.h"
#include "window/SafeCalls.h"
#include "window/WindowTracker.h"

#include <windows.h>
#include <objbase.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
namespace sdw = stagedeck::win;

namespace {

// ===========================================================================================================
// Basics: log, clock, strings
// ===========================================================================================================
FILE* g_logFile = nullptr;
std::mutex g_logMutex;
UINT g_oldCp = 0;

void logf(const char* fmt, ...) {
    char buf[4096]{};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_logMutex);
    fwrite(buf, 1, std::strlen(buf), stdout);
    fflush(stdout);
    if (g_logFile) {
        fwrite(buf, 1, std::strlen(buf), g_logFile);
        fflush(g_logFile);
    }
}

double nowMs() {
    static const double freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart);
    }();
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / freq;
}

std::string u8(const std::wstring& w) { return stagedeck::wideToUtf8(w); }

std::string lower(std::string s) {
    for (auto& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::wstring lowerW(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

std::wstring timestamp() {
    SYSTEMTIME t{};
    GetLocalTime(&t);
    wchar_t b[64]{};
    swprintf_s(b, L"%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return b;
}

std::wstring selfPath() {
    wchar_t p[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, p, static_cast<DWORD>(std::size(p)));
    return p;
}

bool fileExists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::string readFileShared(const std::wstring& path) {
    std::string out;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    char buf[8192];
    DWORD n = 0;
    while (ReadFile(f, buf, sizeof(buf), &n, nullptr) && n > 0) out.append(buf, n);
    CloseHandle(f);
    return out;
}

std::vector<std::string> splitLines(const std::string& s) {
    std::vector<std::string> v;
    size_t i = 0;
    while (i < s.size()) {
        const size_t e = s.find('\n', i);
        v.push_back(s.substr(i, (e == std::string::npos ? s.size() : e) - i));
        if (e == std::string::npos) break;
        i = e + 1;
    }
    return v;
}

// ===========================================================================================================
// Results, deadlines
// ===========================================================================================================
struct CaseAbort {
    std::string why;
};

enum class St { Pass, Fail, Unverified };

struct CaseState {
    std::string id;
    int pass = 0;
    int fail = 0;
    int unverified = 0;
    int unverifiedNotAllowed = 0;
    std::string firstNote;
};

CaseState* g_cur = nullptr;
std::atomic<double> g_caseDeadline{ 0.0 };

struct UnverifiedItem {
    std::string caseId, name, reason;
    bool allowed = false; // needs a human or the foreground: does not change the exit code
};
std::vector<UnverifiedItem> g_unverified;

void note(const std::string& s) {
    if (g_cur && g_cur->firstNote.empty()) g_cur->firstNote = s;
}

bool expect(bool ok, const std::string& name, const std::string& detail = "") {
    if (g_cur) (ok ? g_cur->pass : g_cur->fail)++;
    if (!ok) note(name + (detail.empty() ? "" : " | " + detail));
    logf("  [%s] %s%s%s\n", ok ? "PASS" : "FAIL", name.c_str(), detail.empty() ? "" : "  -- ", detail.c_str());
    return ok;
}

// allowed: this unverified item may remain without changing the overall exit code (see file header).
void unverified(const std::string& name, const std::string& reason, bool allowed = false) {
    if (g_cur) {
        g_cur->unverified++;
        if (!allowed) g_cur->unverifiedNotAllowed++;
        g_unverified.push_back({ g_cur->id, name, reason, allowed });
    }
    note("未验证: " + name + " | " + reason);
    logf("  [未验证] %s  -- %s\n", name.c_str(), reason.c_str());
}

std::string fmtS(const char* fmt, ...) {
    char buf[2048]{};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    return buf;
}

void checkDeadline() {
    const double d = g_caseDeadline.load();
    if (d != 0.0 && nowMs() > d) throw CaseAbort{ "用例超时" };
}

void sleepMs(double ms) {
    const double end = nowMs() + ms;
    for (;;) {
        checkDeadline();
        const double left = end - nowMs();
        if (left <= 0) return;
        Sleep(static_cast<DWORD>(std::min(left, 50.0)) + 1);
    }
}

template <class Pred>
bool waitUntil(double timeoutMs, Pred pred, DWORD pollMs = 10) {
    const double end = nowMs() + timeoutMs;
    for (;;) {
        checkDeadline();
        if (pred()) return true;
        if (nowMs() >= end) return pred();
        Sleep(pollMs);
    }
}

bool sendMsg(HWND h, UINT msg, WPARAM wp, LPARAM lp, DWORD timeoutMs, DWORD_PTR* out = nullptr) {
    DWORD_PTR r = 0;
    if (!h) return false;
    const LRESULT ok = SendMessageTimeoutW(h, msg, wp, lp, SMTO_ABORTIFHUNG, timeoutMs, &r);
    if (out) *out = r;
    return ok != 0;
}

// ===========================================================================================================
// Helper windows (run in a separate process of this same executable: --sdv-helper <mode> x y w h)
// Class name must NOT start with "StageDeck": the tracker excludes its own windows by that prefix.
// ===========================================================================================================
constexpr wchar_t kHelperClass[] = L"SDVHelperWnd";
constexpr UINT kHelperHang = WM_APP + 101;  // wp = milliseconds the window thread sleeps
constexpr UINT kHelperGrantFg = WM_APP + 103; // wp = the test app PID
constexpr UINT kHelperSetFg = WM_APP + 102; // lp = HWND to bring to the foreground

namespace helper {

struct State {
    std::wstring mode;
    uint32_t tick = 0;
    bool ulwInit = false;
};

void paint(HDC hdc, int w, int h, uint32_t tick) {
    RECT full{ 0, 0, w, h };
    HBRUSH bg = CreateSolidBrush(RGB(32, 130, 220));
    FillRect(hdc, &full, bg);
    DeleteObject(bg);
    const int barW = std::max(20, w / 5);
    const int span = std::max(1, w - 40 - barW);
    const int bx = 20 + static_cast<int>((tick * 9) % static_cast<uint32_t>(span));
    RECT bar{ bx, h / 2 - 20, bx + barW, h / 2 + 20 };
    HBRUSH acc = CreateSolidBrush(RGB(230, 70, 40));
    FillRect(hdc, &bar, acc);
    DeleteObject(acc);
}

bool updateUlw(HWND hwnd, State* st) {
    RECT rc{};
    GetWindowRect(hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return false;
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    uint8_t* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(mem, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&bits), nullptr, 0);
    BOOL ok = FALSE;
    if (bmp && bits) {
        HGDIOBJ old = SelectObject(mem, bmp);
        paint(mem, w, h, st->tick);
        const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
        for (size_t i = 0; i < total; ++i) bits[i * 4 + 3] = 255;
        POINT src{ 0, 0 };
        SIZE sz{ w, h };
        POINT dst{ rc.left, rc.top };
        BLENDFUNCTION bf{ AC_SRC_OVER, 0, 225, AC_SRC_ALPHA };
        // After the first paint pptDst is null, so a repaint never overrides a position set by somebody else.
        ok = UpdateLayeredWindow(hwnd, screen, st->ulwInit ? nullptr : &dst, &sz, mem, &src, 0, &bf, ULW_ALPHA);
        if (ok) st->ulwInit = true;
        SelectObject(mem, old);
        DeleteObject(bmp);
    }
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    SetPropW(hwnd, L"SDVUlwOk", reinterpret_cast<HANDLE>(static_cast<uintptr_t>(ok ? 1 : 2)));
    return ok != FALSE;
}

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<State*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_NCCREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        break; // must still reach DefWindowProc
    }
    case WM_CREATE:
        SetTimer(hwnd, 1, 20, nullptr);
        return 0;
    case WM_TIMER:
        if (st) {
            st->tick++;
            SetPropW(hwnd, L"SDVTick", reinterpret_cast<HANDLE>(static_cast<uintptr_t>(st->tick)));
            if (st->mode == L"ulw") updateUlw(hwnd, st);
            else InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case kHelperHang:
        SetPropW(hwnd, L"SDVHang", reinterpret_cast<HANDLE>(static_cast<uintptr_t>(1)));
        Sleep(static_cast<DWORD>(wp)); // a real unresponsive window: no message is processed until this returns
        RemovePropW(hwnd, L"SDVHang");
        return 0;
    case kHelperGrantFg:
        return AllowSetForegroundWindow(static_cast<DWORD>(wp));
    case kHelperSetFg:
        AllowSetForegroundWindow(ASFW_ANY);
        SetForegroundWindow(reinterpret_cast<HWND>(lp));
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        if (st && st->mode != L"ulw") {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            paint(dc, rc.right, rc.bottom, st->tick);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_DESTROY:
        KillTimer(hwnd, 1);
        RemovePropW(hwnd, L"SDVTick");
        RemovePropW(hwnd, L"SDVUlwOk");
        RemovePropW(hwnd, L"SDVReady");
        if (st) PostQuitMessage(0); // owned dialogs have no State
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int run(int argc, wchar_t** argv) {
    if (argc < 7) return 2;
    DisableProcessWindowsGhosting(); // a hung helper must not be replaced by a ghost window with another handle
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    State st{};
    st.mode = argv[2];
    const int x = _wtoi(argv[3]);
    const int y = _wtoi(argv[4]);
    const int w = _wtoi(argv[5]);
    const int h = _wtoi(argv[6]);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kHelperClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassExW(&wc)) return 3;

    DWORD style = WS_OVERLAPPEDWINDOW;
    DWORD ex = WS_EX_APPWINDOW;
    if (st.mode == L"lwa") {
        ex |= WS_EX_LAYERED;
    } else if (st.mode == L"ulw") {
        style = WS_POPUP;
        ex |= WS_EX_LAYERED;
    } else if (st.mode == L"tiny") {
        style = WS_POPUP; // overlapped windows are clamped to the minimum track size
    } else if (st.mode == L"tool") {
        ex = WS_EX_TOOLWINDOW;
    } else if (st.mode == L"maximized") {
        style |= WS_MAXIMIZE;
    }

    HWND hwnd = CreateWindowExW(ex, kHelperClass, L"SDV helper", style, x, y, w, h, nullptr, nullptr, wc.hInstance, &st);
    if (!hwnd) return 4;
    if (st.mode == L"lwa") SetLayeredWindowAttributes(hwnd, 0, 210, LWA_ALPHA);
    if (st.mode == L"ulw") updateUlw(hwnd, &st);
    if (st.mode == L"protected") {
        if (!SetWindowDisplayAffinity(hwnd, 0x11 /* WDA_EXCLUDEFROMCAPTURE */)) SetWindowDisplayAffinity(hwnd, WDA_MONITOR);
    }
    if (st.mode == L"owned") {
        HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, kHelperClass, L"SDV dialog", WS_OVERLAPPEDWINDOW, x + 40, y + 40, 320,
            240, hwnd, nullptr, wc.hInstance, nullptr);
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        if (dlg) ShowWindow(dlg, SW_SHOWNOACTIVATE);
    } else if (st.mode == L"maximized") {
        ShowWindow(hwnd, SW_SHOWNA); // created with WS_MAXIMIZE: shows maximized without activating
    } else if (st.mode == L"fg") {
        ShowWindow(hwnd, SW_SHOW);
        SetForegroundWindow(hwnd);
    } else {
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    }
    UpdateWindow(hwnd);
    SetPropW(hwnd, L"SDVReady", reinterpret_cast<HANDLE>(static_cast<uintptr_t>(1)));

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

} // namespace helper

// ===========================================================================================================
// Window snapshots
// ===========================================================================================================
struct WinSnap {
    HWND hwnd = nullptr;
    LONG_PTR ex = 0;
    LONG_PTR style = 0;
    bool hasLwa = false;
    COLORREF key = 0;
    BYTE alpha = 255;
    DWORD lwaFlags = 0;
    RECT rect{};
    WINDOWPLACEMENT wp{};
    bool visible = false;
    bool zoomed = false;
};

WinSnap snapOf(HWND h) {
    WinSnap s{};
    s.hwnd = h;
    s.ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    s.style = GetWindowLongPtrW(h, GWL_STYLE);
    s.hasLwa = GetLayeredWindowAttributes(h, &s.key, &s.alpha, &s.lwaFlags) != FALSE;
    GetWindowRect(h, &s.rect);
    s.wp.length = sizeof(s.wp);
    GetWindowPlacement(h, &s.wp);
    s.visible = IsWindowVisible(h) != FALSE;
    s.zoomed = IsZoomed(h) != FALSE;
    return s;
}

bool rectEq(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

// Field-by-field comparator. Z order is deliberately not compared.
std::vector<std::string> diffFields(const WinSnap& a, const WinSnap& b) {
    std::vector<std::string> d;
    if (a.ex != b.ex) d.push_back("exStyle");
    if (a.style != b.style) d.push_back("style");
    if (a.hasLwa != b.hasLwa || (a.hasLwa && (a.key != b.key || a.alpha != b.alpha || a.lwaFlags != b.lwaFlags))) d.push_back("LWA");
    if (!rectEq(a.rect, b.rect)) d.push_back("rect");
    if (a.wp.showCmd != b.wp.showCmd) d.push_back("showCmd");
    if (!rectEq(a.wp.rcNormalPosition, b.wp.rcNormalPosition)) d.push_back("rcNormalPosition");
    if (a.wp.flags != b.wp.flags) d.push_back("placement.flags");
    if (a.zoomed != b.zoomed) d.push_back("zoomed");
    if (a.visible != b.visible) d.push_back("visible");
    return d;
}

std::string join(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) s += (s.empty() ? "" : ",") + x;
    return s;
}

std::string diffText(const WinSnap& base) {
    if (!IsWindow(base.hwnd)) return "窗口已不存在";
    return join(diffFields(base, snapOf(base.hwnd)));
}

bool sameAs(const WinSnap& base) { return diffText(base).empty(); }

enum class Kind { Normal, Maximized, Lwa, Ulw };

const char* kindName(Kind k) {
    switch (k) {
    case Kind::Normal: return "普通";
    case Kind::Maximized: return "最大化";
    case Kind::Lwa: return "LWA";
    case Kind::Ulw: return "ULW";
    }
    return "?";
}

const wchar_t* kindMode(Kind k) {
    switch (k) {
    case Kind::Normal: return L"normal";
    case Kind::Maximized: return L"maximized";
    case Kind::Lwa: return L"lwa";
    case Kind::Ulw: return L"ulw";
    }
    return L"normal";
}

bool ulwViolated(HWND h) { // GetLayeredWindowAttributes succeeding means SetLayeredWindowAttributes was called on it
    COLORREF k = 0;
    BYTE a = 0;
    DWORD f = 0;
    return GetLayeredWindowAttributes(h, &k, &a, &f) != FALSE;
}

bool hiddenLt(HWND h) {
    const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    if (!(ex & WS_EX_LAYERED) || !(ex & WS_EX_TRANSPARENT)) return false;
    COLORREF k = 0;
    BYTE a = 255;
    DWORD f = 0;
    return GetLayeredWindowAttributes(h, &k, &a, &f) && (f & LWA_ALPHA) && a == 0;
}

bool hiddenOffscreen(HWND h) { // outside every monitor
    RECT rc{};
    return GetWindowRect(h, &rc) && MonitorFromRect(&rc, MONITOR_DEFAULTTONULL) == nullptr;
}

bool isHidden(Kind k, HWND h) {
    if (k == Kind::Ulw) {
        return hiddenOffscreen(h) && (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_LAYERED) && !ulwViolated(h);
    }
    return hiddenLt(h);
}

// ===========================================================================================================
// Processes: job object, helpers, product instances
// ===========================================================================================================
HANDLE g_job = nullptr;

struct Env {
    std::wstring name, tag, journal, log, wdlog, ready;
};

std::wstring g_binDir;
std::wstring g_runDir;

std::wstring testExe() { return g_binDir + L"\\StageDeckTest.exe"; }
std::wstring wdTestExe() { return g_binDir + L"\\StageDeckWatchdogTest.exe"; }
std::wstring relExe() { return g_binDir + L"\\StageDeck.exe"; }
std::wstring wdRelExe() { return g_binDir + L"\\StageDeckWatchdog.exe"; }

Env makeEnv(const std::wstring& name) {
    Env e;
    e.name = name;
    e.tag = L"sdv" + std::to_wstring(GetCurrentProcessId()) + L"_" + name;
    e.journal = g_runDir + L"\\" + name + L".txt";
    e.log = g_runDir + L"\\" + name + L".log";
    e.wdlog = g_runDir + L"\\" + name + L"_wd.log";
    e.ready = L"Local\\SDV_Ready_" + e.tag;
    return e;
}

bool spawn(const std::wstring& cmdline, PROCESS_INFORMATION& pi, DWORD flags = CREATE_NO_WINDOW) {
    std::wstring cmd = cmdline;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    return CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, flags, nullptr, nullptr, &si, &pi) != FALSE;
}

struct Helper {
    HANDLE h = nullptr;
    DWORD pid = 0;
    HWND hwnd = nullptr;
    HWND owned = nullptr;
    WinSnap base{};
    WinSnap ownedBase{};

    Helper() = default;
    Helper(const Helper&) = delete;
    Helper& operator=(const Helper&) = delete;
    ~Helper() { close(); }

    void close() {
        if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        if (h) {
            if (WaitForSingleObject(h, 600) != WAIT_OBJECT_0) {
                TerminateProcess(h, 0);
                WaitForSingleObject(h, 1500);
            }
            CloseHandle(h);
        }
        h = nullptr;
        pid = 0;
        hwnd = owned = nullptr;
    }

    bool launch(const wchar_t* mode, int slot = 0) {
        close();
        const int x = 140 + (slot % 6) * 60;
        const int y = 120 + (slot % 6) * 50;
        int w = 560;
        int hh = 380;
        if (std::wcscmp(mode, L"tiny") == 0) { w = 80; hh = 50; }
        if (std::wcscmp(mode, L"fg") == 0) { w = 320; hh = 160; }
        const std::wstring cmd = L"\"" + selfPath() + L"\" --sdv-helper " + mode + L" " + std::to_wstring(x) + L" " +
            std::to_wstring(y) + L" " + std::to_wstring(w) + L" " + std::to_wstring(hh);
        PROCESS_INFORMATION pi{};
        if (!spawn(cmd, pi)) {
            logf("  helper CreateProcess 失败 err=%lu\n", GetLastError());
            return false;
        }
        CloseHandle(pi.hThread);
        h = pi.hProcess;
        pid = pi.dwProcessId;
        const bool needOwned = std::wcscmp(mode, L"owned") == 0;
        struct Ctx { DWORD pid; HWND main; HWND owned; };
        const bool found = waitUntil(4000, [&] {
            Ctx c{ pid, nullptr, nullptr };
            EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
                auto* cc = reinterpret_cast<Ctx*>(lp);
                DWORD p = 0;
                GetWindowThreadProcessId(hw, &p);
                if (p != cc->pid || !IsWindowVisible(hw)) return TRUE;
                wchar_t cls[64]{};
                GetClassNameW(hw, cls, 64);
                if (std::wcscmp(cls, kHelperClass) != 0) return TRUE;
                if (GetWindow(hw, GW_OWNER) == nullptr) cc->main = hw;
                else cc->owned = hw;
                return TRUE;
            }, reinterpret_cast<LPARAM>(&c));
            if (!c.main || (needOwned && !c.owned)) return false;
            hwnd = c.main;
            owned = c.owned;
            return GetPropW(hwnd, L"SDVReady") != nullptr;
        });
        if (!found) {
            logf("  helper 窗口未就绪 (mode=%s)\n", u8(mode).c_str());
            close();
            return false;
        }
        // Baseline only once the window has settled.
        waitUntil(1500, [&] {
            const WinSnap a = snapOf(hwnd);
            Sleep(60);
            return diffFields(a, snapOf(hwnd)).empty();
        });
        base = snapOf(hwnd);
        if (owned) ownedBase = snapOf(owned);
        if (std::wcscmp(mode, L"maximized") == 0 && !base.zoomed) {
            logf("  helper 未处于最大化状态\n");
            close();
            return false;
        }
        return true;
    }

    uintptr_t tick() const { return reinterpret_cast<uintptr_t>(GetPropW(hwnd, L"SDVTick")); }

    bool hang(DWORD ms) {
        PostMessageW(hwnd, kHelperHang, ms, 0);
        return waitUntil(1500, [&] { return GetPropW(hwnd, L"SDVHang") != nullptr; });
    }
};

Helper* g_fg = nullptr; // separate window that holds the foreground (REVIEW A3)

bool ensureForeground() {
    if (!g_fg || !IsWindow(g_fg->hwnd)) return false;
    if (GetForegroundWindow() == g_fg->hwnd) return true;
    PostMessageW(g_fg->hwnd, kHelperSetFg, 0, reinterpret_cast<LPARAM>(g_fg->hwnd));
    return waitUntil(600, [] { return GetForegroundWindow() == g_fg->hwnd; });
}

bool returnForegroundToPlaceholder(HWND h1 = nullptr, HWND h2 = nullptr) {
    if (!g_fg || !IsWindow(g_fg->hwnd)) return false;
    const HWND fgNow = GetForegroundWindow();
    if (fgNow == g_fg->hwnd) return true;
    HWND sender = nullptr;
    if (fgNow && (fgNow == h1 || fgNow == h2) && IsWindow(fgNow)) sender = fgNow;
    else if (h1 && IsWindow(h1)) sender = h1;
    else if (h2 && IsWindow(h2)) sender = h2;
    if (sender) {
        PostMessageW(sender, kHelperSetFg, 0, reinterpret_cast<LPARAM>(g_fg->hwnd));
        if (waitUntil(600, [] { return GetForegroundWindow() == g_fg->hwnd; }, 5)) return true;
    }
    return ensureForeground();
}

struct FgReturnGuard {
    HWND* h1 = nullptr;
    HWND* h2 = nullptr;
    FgReturnGuard(HWND* a, HWND* b) : h1(a), h2(b) {}
    ~FgReturnGuard() { returnForegroundToPlaceholder(h1 ? *h1 : nullptr, h2 ? *h2 : nullptr); }
    FgReturnGuard(const FgReturnGuard&) = delete;
    FgReturnGuard& operator=(const FgReturnGuard&) = delete;
};

std::wstring productCommand(const std::wstring& exe, const Env& e, const std::wstring& args) {
    return L"\"" + exe + L"\" --instance-tag " + e.tag + L" --journal \"" + e.journal + L"\" --log \"" + e.log +
        L"\" --watchdog-log \"" + e.wdlog + L"\" --ready-event \"" + e.ready + L"\" " + args;
}

// Asks the main window(s) of exactly this process to close (a clean exit restores everything first).
void postCloseToProcess(DWORD pid) {
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        DWORD p = 0;
        GetWindowThreadProcessId(h, &p);
        if (p != static_cast<DWORD>(lp)) return TRUE;
        wchar_t cls[64]{};
        GetClassNameW(h, cls, 64);
        if (std::wcscmp(cls, L"StageDeckMainWindow") == 0) PostMessageW(h, WM_CLOSE, 0, 0);
        return TRUE;
    }, static_cast<LPARAM>(pid));
}

// One product process, with everything the tests ask of it.
struct App {
    Env env;
    HANDLE h = nullptr;
    DWORD pid = 0;
    bool ready = false;

    App() = default;
    App(const App&) = delete;
    App& operator=(const App&) = delete;
    ~App() { killAll(); }

    static HWND find(const wchar_t* cls, const std::wstring& base, const std::wstring& tag) {
        return FindWindowW(cls, (base + L"_" + tag).c_str());
    }
    HWND mainWnd() const { return find(L"StageDeckMainWindow", L"StageDeckMain", env.tag); }
    HWND wdWnd() const { return find(L"StageDeckWatchdogWindow", L"StageDeckWatchdog", env.tag); }
    DWORD wdPid() const {
        DWORD p = 0;
        if (HWND w = wdWnd()) GetWindowThreadProcessId(w, &p);
        return p;
    }

    bool start(const std::wstring& exe, const Env& e, const std::wstring& args, DWORD readyMs = 12000) {
        env = e;
        ready = false;
        HANDLE evt = CreateEventW(nullptr, TRUE, FALSE, e.ready.c_str());
        ResetEvent(evt);
        const std::wstring cmd = productCommand(exe, e, args);
        PROCESS_INFORMATION pi{};
        if (!spawn(cmd, pi)) {
            logf("  启动失败 err=%lu: %s\n", GetLastError(), u8(exe).c_str());
            CloseHandle(evt);
            return false;
        }
        CloseHandle(pi.hThread);
        h = pi.hProcess;
        pid = pi.dwProcessId;
        if (readyMs == 0) {
            CloseHandle(evt);
            return true;
        }
        HANDLE hs[2] = { evt, h };
        const double end = nowMs() + readyMs;
        while (nowMs() < end) {
            checkDeadline();
            const DWORD r = WaitForMultipleObjects(2, hs, FALSE, 100);
            if (r == WAIT_OBJECT_0) { ready = true; break; }
            if (r == WAIT_OBJECT_0 + 1) break;
        }
        CloseHandle(evt);
        if (!ready) {
            DWORD c = 0;
            GetExitCodeProcess(h, &c);
            logf("  就绪事件未到：进程%s exit=%lu\n", c == STILL_ACTIVE ? "仍在运行" : "已退出", c);
        }
        return ready;
    }

    bool waitExit(double ms, DWORD& code) {
        code = STILL_ACTIVE;
        if (!h) return false;
        if (!waitUntil(ms, [&] { return WaitForSingleObject(h, 0) == WAIT_OBJECT_0; })) return false;
        return GetExitCodeProcess(h, &code) != FALSE;
    }

    bool alive() const { return h && WaitForSingleObject(h, 0) == WAIT_TIMEOUT; }

    // -1 = the query message could not be delivered.
    long long query(int key) const {
        DWORD_PTR r = 0;
        return sendMsg(mainWnd(), WM_APP + 15, static_cast<WPARAM>(key), 0, 3000, &r) ? static_cast<long long>(r) : -1;
    }

    bool closeGraceful(DWORD& code, double ms = 8000) {
        HWND m = mainWnd();
        if (!m) return false;
        PostMessageW(m, WM_CLOSE, 0, 0);
        return waitExit(ms, code);
    }

    void kill() {
        if (h) {
            TerminateProcess(h, 9);
            WaitForSingleObject(h, 2000);
        }
    }

    void killAll() {
        const DWORD wp = env.tag.empty() ? 0 : wdPid();
        if (h) {
            if (WaitForSingleObject(h, 0) != WAIT_OBJECT_0) {
                TerminateProcess(h, 9);
                WaitForSingleObject(h, 1500);
            }
            CloseHandle(h);
            h = nullptr;
        }
        if (wp) {
            if (HANDLE w = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, wp)) {
                TerminateProcess(w, 9);
                WaitForSingleObject(w, 1500);
                CloseHandle(w);
            }
        }
    }
};

struct ProcHandle {
    HANDLE h = nullptr;
    ~ProcHandle() { if (h) CloseHandle(h); }
    ProcHandle() = default;
    ProcHandle(const ProcHandle&) = delete;
    ProcHandle& operator=(const ProcHandle&) = delete;
    bool open(DWORD pid) {
        if (h) CloseHandle(h);
        h = pid ? OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr;
        return h != nullptr;
    }
    bool gone(double ms) {
        return h && waitUntil(ms, [&] { return WaitForSingleObject(h, 0) == WAIT_OBJECT_0; });
    }
};

// Runs a product process to its end; returns the exit code (-1 = did not start, -2 = did not finish in time).
// Only the process started here is ever ended, never a watchdog or anything else found by tag. If it does not finish it
// is asked to close, then the same journal is recovered, and only after that the process is terminated.
long long runToEnd(const std::wstring& exe, const Env& e, const std::wstring& args, double timeoutMs = 10000) {
    const bool isRescue = args.find(L"--recover") != std::wstring::npos || args.find(L"--rescue") != std::wstring::npos;
    logf("  将运行 %s %s\n", u8(fs::path(exe).filename().wstring()).c_str(), u8(args).c_str());
    PROCESS_INFORMATION pi{};
    if (!spawn(productCommand(exe, e, args), pi)) {
        logf("  启动失败 err=%lu\n", GetLastError());
        return -1;
    }
    CloseHandle(pi.hThread);
    struct Closer {
        HANDLE h;
        ~Closer() { CloseHandle(h); }
    } closer{ pi.hProcess };
    const auto finished = [&] { return WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0; };
    DWORD code = 0;
    if (waitUntil(timeoutMs, finished)) {
        GetExitCodeProcess(pi.hProcess, &code);
        return static_cast<long long>(code);
    }
    logf("  超过 %.0f ms 没有结束：先发 WM_CLOSE 等 5 秒\n", timeoutMs);
    postCloseToProcess(pi.dwProcessId);
    waitUntil(5000, finished);
    if (!isRescue) {
        Env r = e;
        r.log = e.log + L".timeout_recover.log";
        const long long rc = runToEnd(exe, r, L"--recover");
        logf("  同一日志 --recover 退出码 %lld\n", rc);
    }
    if (!finished()) {
        TerminateProcess(pi.hProcess, 9);
        WaitForSingleObject(pi.hProcess, 2000);
    }
    return -2;
}

std::wstring procNameOf(DWORD pid) {
    std::wstring name;
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t buf[MAX_PATH * 2]{};
        DWORD n = static_cast<DWORD>(std::size(buf));
        if (QueryFullProcessImageNameW(p, 0, buf, &n)) name = fs::path(buf).filename().wstring();
        CloseHandle(p);
    }
    return name;
}

// Ends whatever a case left inside our job. Product main processes are closed cleanly first (that restores windows), then
// their watchdogs get time to finish recovering, and only then anything is terminated. Helpers come last.
void killLeftovers() {
    if (!g_job) return;
    const auto members = [&] {
        std::vector<uint8_t> buf(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + 512 * sizeof(ULONG_PTR));
        auto* list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buf.data());
        std::vector<std::pair<DWORD, std::wstring>> out;
        if (!QueryInformationJobObject(g_job, JobObjectBasicProcessIdList, list, static_cast<DWORD>(buf.size()), nullptr)) return out;
        for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i) {
            const DWORD pid = static_cast<DWORD>(list->ProcessIdList[i]);
            if (pid == GetCurrentProcessId() || (g_fg && pid == g_fg->pid)) continue;
            const std::wstring n = lowerW(procNameOf(pid));
            if (n.rfind(L"stagedeck", 0) == 0) out.push_back({ pid, n });
        }
        return out;
    };
    const auto isWatchdog = [](const std::wstring& n) { return n.rfind(L"stagedeckwatchdog", 0) == 0; };
    const std::wstring self = lowerW(fs::path(selfPath()).filename().wstring());
    const auto endOf = [](DWORD pid, DWORD graceMs) {
        HANDLE p = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
        if (!p) return;
        if (WaitForSingleObject(p, graceMs) != WAIT_OBJECT_0) {
            TerminateProcess(p, 9);
            WaitForSingleObject(p, 1500);
        }
        CloseHandle(p);
    };
    for (const auto& m : members()) {
        if (m.second == self || isWatchdog(m.second)) continue;
        postCloseToProcess(m.first);
        endOf(m.first, 3000);
    }
    for (const auto& m : members()) {
        if (isWatchdog(m.second)) endOf(m.first, 3000);
    }
    for (const auto& m : members()) {
        if (m.second == self) endOf(m.first, 0);
    }
    // A case that ended early may leave a journal about windows that are gone now. It stays as evidence, but must not look
    // like an active one.
    std::error_code ec;
    std::vector<fs::path> journals;
    for (fs::directory_iterator it(fs::path(g_runDir), ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() == L".txt") journals.push_back(it->path());
    }
    for (const auto& j : journals) {
        std::error_code renamed;
        fs::rename(j, fs::path(j.wstring() + L".leftover"), renamed);
        logf("  用例留下的日志 %s%s\n", u8(j.filename().wstring()).c_str(), renamed ? " 归档失败" : " 已归档为 .leftover");
    }
}

// ===========================================================================================================
// Shared checks
// ===========================================================================================================
struct Target {
    HWND hwnd;
    WinSnap base;
};

struct RestoreWait {
    bool ok = false;
    double ms = 0;
    std::string detail;
};

// Waits until every target equals its baseline in all fields (and, when journalGone != null, the journal file is gone).
RestoreWait waitRestored(const std::vector<Target>& ts, const std::wstring* journalGone, double t0, double limitMs) {
    RestoreWait r;
    for (;;) {
        checkDeadline();
        std::string d;
        for (const auto& t : ts) {
            const std::string x = diffText(t.base);
            if (!x.empty()) d += fmtS("[0x%llX:%s]", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(t.hwnd)), x.c_str());
        }
        if (journalGone && fileExists(*journalGone)) d += "[日志仍在]";
        r.ms = nowMs() - t0;
        r.detail = d;
        if (d.empty()) {
            r.ok = true;
            return r;
        }
        if (r.ms > limitMs) return r;
        Sleep(10);
    }
}

bool lineHasNonzero(const std::string& line, const std::string& field) {
    const std::string key = " " + field + "=";
    const size_t p = line.find(key);
    if (p == std::string::npos) return false;
    const size_t value = p + key.size();
    return value < line.size() && line[value] >= '1' && line[value] <= '9';
}

// Startup recovery counts restored windows in moverRestored. Standalone recovery uses restored or fine.
bool findRecoveryRecord(const std::wstring& path, const std::vector<std::string>& labels, std::string* line) {
    for (const auto& raw : splitLines(readFileShared(path))) {
        const std::string l = lower(raw);
        bool hit = false;
        for (const auto& lab : labels) hit = hit || l.find("rescue done (" + lab + "):") != std::string::npos;
        if (!hit) continue;
        if (l.ends_with(" exit=0") &&
            (lineHasNonzero(l, "moverrestored") || lineHasNonzero(l, "restored") || lineHasNonzero(l, "fine"))) {
            if (line) *line = raw;
            return true;
        }
    }
    return false;
}

const std::vector<std::string> kLabelWatchdog = { "watchdog crash recovery", "watchdogcrashrecovery" };
const std::vector<std::string> kLabelStartup = { "startup recovery", "startuprecovery" };

bool waitRecord(const std::wstring& path, const std::vector<std::string>& labels, double ms) {
    return waitUntil(ms, [&] { return findRecoveryRecord(path, labels, nullptr); }, 30);
}

bool rectEqPx(const stagedeck::RectPx& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

// Returns the reason the on-disk entry is wrong, or "" when it is right.
std::string journalEntryProblem(const Env& env, size_t expectCount, HWND hwnd, const WinSnap& base, Kind kind) {
    const sdw::JournalReadResult rr = sdw::readJournalFile(env.journal);
    if (rr.status != sdw::JournalStatus::Ok) return fmtS("日志状态=%d", static_cast<int>(rr.status));
    if (rr.entries.size() != expectCount) return fmtS("条目数=%zu 期望=%zu", rr.entries.size(), expectCount);
    for (const auto& e : rr.entries) {
        if (e.hwnd != static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd))) continue;
        DWORD pid = 0;
        const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
        uint64_t start = 0;
        if (!sdw::getProcessCreationTime64(pid, start)) return "取不到进程启动时间";
        if (e.pid != pid || e.threadId != tid || e.processCreateTime != start) return "pid/tid/启动时间不符";
        if (e.className != kHelperClass) return "类名不符";
        if (e.exStyle != static_cast<int64_t>(base.ex)) return "原扩展样式不符";
        if (!rectEqPx(e.origRect, base.rect)) return "原矩形不符";
        if (e.placement.showCmd != base.wp.showCmd || e.placement.flags != base.wp.flags ||
            !rectEqPx(e.placement.rcNormalPosition, base.wp.rcNormalPosition)) return "placement 不符";
        if (kind == Kind::Ulw) {
            if (e.hideMethod != stagedeck::HideMethod::OffscreenSharedThumb) return "ULW 的隐藏方式不符";
            if (!e.wasLayered || e.hasLwa) return "ULW 标记不符";
            if (rectEqPx(e.hiddenRect, base.rect)) return "hiddenRect 没有移出";
        } else {
            if (e.hideMethod != stagedeck::HideMethod::LayeredTransparent) return "隐藏方式不符";
            if (!rectEqPx(e.hiddenRect, base.rect)) return "hiddenRect 应等于原矩形";
            if (e.appliedBits == 0 || (e.appliedBits & static_cast<int64_t>(base.ex)) != 0) return "appliedBits 包含原有的位";
            if (kind == Kind::Lwa) {
                if (!e.wasLayered || !e.hasLwa || e.lwaAlpha != 210u) return "LWA 原值不符";
            } else if (e.wasLayered || e.hasLwa) {
                return "不该有分层标记";
            }
        }
        return "";
    }
    return "日志里没有这个窗口";
}

bool journalHas(const Env& env, HWND h) {
    const auto rr = sdw::readJournalFile(env.journal);
    for (const auto& e : rr.entries) {
        if (e.hwnd == static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h))) return true;
    }
    return false;
}

std::wstring allowArgs(const std::vector<const Helper*>& hs) {
    std::wstring s;
    for (const auto* x : hs) s += L" --allow-pid " + std::to_wstring(x->pid);
    return s;
}

std::wstring wdMutexName(const Env& e) { return sdw::buildSessionObjectName(L"Watchdog", e.tag); }

bool mutexExists(const std::wstring& name) {
    HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, name.c_str());
    if (!m) return GetLastError() == ERROR_ACCESS_DENIED;
    CloseHandle(m);
    return true;
}

enum class KillResult { Frozen, Raced, Error };

// Kills watchdog and main back to back and proves nothing recovered afterwards (REVIEW A5).
KillResult killBoth(App& app, bool wdFirst, const std::function<bool()>& stillHidden, std::string& why) {
    ProcHandle wd;
    const DWORD wp = app.wdPid();
    if (!wp) { why = "找不到看门狗窗口"; return KillResult::Error; }
    if (!wd.open(wp)) { why = "打不开看门狗进程"; return KillResult::Error; }
    const std::wstring mtx = wdMutexName(app.env);
    if (!mutexExists(mtx)) { why = "强杀前看门狗互斥体不存在（对照失败，名字约定可能不符）"; return KillResult::Error; }
    if (!stillHidden()) { why = "强杀前窗口不处于隐藏状态"; return KillResult::Error; }

    const int oldPrio = GetThreadPriority(GetCurrentThread());
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    if (wdFirst) {
        TerminateProcess(wd.h, 9);
        TerminateProcess(app.h, 9);
    } else {
        TerminateProcess(app.h, 9);
        TerminateProcess(wd.h, 9);
    }
    SetThreadPriority(GetCurrentThread(), oldPrio);

    if (!wd.gone(3000) || !waitUntil(3000, [&] { return WaitForSingleObject(app.h, 0) == WAIT_OBJECT_0; })) {
        why = "有进程没有终止";
        return KillResult::Error;
    }
    sleepMs(1000);
    if (app.wdWnd() || mutexExists(mtx)) { why = "另一个看门狗已被拉起"; return KillResult::Raced; }
    if (!stillHidden()) { why = "窗口已被恢复"; return KillResult::Raced; }
    if (!fileExists(app.env.journal)) { why = "日志已被清掉"; return KillResult::Raced; }
    return KillResult::Frozen;
}

// Hides `hs` with a fresh product instance, then freezes the scene by killing both processes. Retries up to 3 times when
// the recovery won the race. Every attempt uses its own helpers (make is called again).
KillResult freezeScene(const std::wstring& envName, bool wdFirst, const std::function<bool()>& makeHelpers,
    const std::function<std::wstring()>& allow, const std::function<bool()>& allHidden, App& app, Env& env, std::string& why) {
    for (int attempt = 1; attempt <= 3; ++attempt) {
        app.killAll();
        env = makeEnv(envName + L"_t" + std::to_wstring(attempt));
        if (!makeHelpers()) { why = "helper 启动失败"; return KillResult::Error; }
        if (!app.start(testExe(), env, L"--enable-hide --hide-all-allowed --no-tray --no-hotkey" + allow())) {
            why = "主程序未就绪";
            return KillResult::Error;
        }
        if (!waitUntil(3000, allHidden)) { why = "窗口没有被隐藏"; return KillResult::Error; }
        const KillResult r = killBoth(app, wdFirst, allHidden, why);
        if (r != KillResult::Raced) return r;
        logf("  第 %d 次尝试：恢复抢先了（%s），重试\n", attempt, why.c_str());
    }
    return KillResult::Raced;
}

// Assertions whose message needs a value produced by the checked call: the value is always taken first (the evaluation
// order of function arguments is unspecified, so nothing with a side effect may sit in the condition itself).
bool expectClose(App& app, const std::string& name, double ms = 8000, DWORD want = 0) {
    DWORD code = 0;
    const bool done = app.closeGraceful(code, ms);
    return expect(done && code == want, name, fmtS("结束=%d exit=%lu", done, code));
}

bool expectSame(const WinSnap& base, const std::string& name) {
    const std::string d = diffText(base);
    return expect(d.empty(), name, d);
}

bool expectQuery(const App& app, int key, long long want, const std::string& name) {
    const long long v = app.query(key);
    return expect(v == want, name, fmtS("查询 %d = %lld，期望 %lld", key, v, want));
}

bool expectMsg(HWND h, UINT msg, WPARAM wp, LPARAM lp, DWORD timeoutMs, DWORD_PTR want, const std::string& name) {
    DWORD_PTR r = 0;
    const bool sent = sendMsg(h, msg, wp, lp, timeoutMs, &r);
    return expect(sent && r == want, name, fmtS("送达=%d 返回=%llu 期望=%llu", sent, static_cast<unsigned long long>(r),
        static_cast<unsigned long long>(want)));
}

// Rewrites a file byte for byte (used only on journals inside this test's own run folder).
bool writeFileRaw(const std::wstring& path, const std::string& data) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    const bool ok = WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &n, nullptr) && n == data.size();
    CloseHandle(f);
    return ok;
}

int corruptArchives(const Env& env) {
    const std::wstring prefix = fs::path(env.journal).filename().wstring() + L".corrupt.";
    std::error_code ec;
    int archives = 0;
    for (fs::directory_iterator it(fs::path(env.journal).parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().wstring().rfind(prefix, 0) == 0) ++archives;
    }
    return archives;
}

// Changes one digit in the middle of the nth ENTRY line: its checksum no longer fits, the other lines stay trusted.
bool damageEntry(const std::wstring& journal, int index) {
    std::string raw = readFileShared(journal);
    size_t p = raw.find("ENTRY");
    for (int i = 0; i < index && p != std::string::npos; ++i) p = raw.find("ENTRY", p + 1);
    const size_t e = (p == std::string::npos) ? p : raw.find('\n', p);
    if (p == std::string::npos || e == std::string::npos) return false;
    for (size_t i = p + (e - p) / 2; i < e; ++i) {
        if (raw[i] >= '0' && raw[i] <= '9') {
            raw[i] = raw[i] == '9' ? '8' : static_cast<char>(raw[i] + 1);
            return writeFileRaw(journal, raw);
        }
    }
    return false;
}

// ===========================================================================================================
// EC-1: classification + rule 3 (REVIEW A1)
// ===========================================================================================================
void caseClassify() {
    Helper hn, hOwned, hTool, hTiny, hUlw, hLwa;
    if (!expect(hn.launch(L"normal", 0) && hOwned.launch(L"owned", 1) && hTool.launch(L"tool", 2) && hTiny.launch(L"tiny", 3) &&
                hUlw.launch(L"ulw", 4) && hLwa.launch(L"lwa", 5), "启动分类窗口")) return;

    sdw::WindowTracker tracker;
    sdw::WindowTrackerConfig cfg{};
    const Helper* all[] = { &hn, &hOwned, &hTool, &hTiny, &hUlw, &hLwa };
    for (const auto* h : all) {
        cfg.allowedPids.insert(h->pid);
        uint64_t st = 0;
        sdw::getProcessCreationTime64(h->pid, st);
        cfg.allowedPidStart[h->pid] = st;
    }
    tracker.setConfig(cfg);

    const auto reject = [&](HWND h, const std::vector<std::string>& words, const char* name) {
        const auto ev = tracker.inspectWindow(h);
        const std::string r = lower(ev.rejectReason);
        bool hit = false;
        for (const auto& w : words) hit = hit || r.find(w) != std::string::npos;
        expect(!ev.eligible && hit, name, "rejectReason=\"" + ev.rejectReason + "\"");
    };
    const auto en = tracker.inspectWindow(hn.hwnd);
    expect(en.eligible, "普通窗口可收纳（类名 SDVHelperWnd 不被排除）", "rejectReason=\"" + en.rejectReason + "\"");
    reject(hOwned.owned, { "owned", "owner" }, "owned 对话框被拒且原因正确");
    const auto eo = tracker.inspectWindow(hOwned.hwnd);
    expect(eo.eligible, "带对话框的主窗口可收纳", "rejectReason=\"" + eo.rejectReason + "\"");
    reject(hTool.hwnd, { "tool" }, "工具窗口被拒且原因正确");
    reject(hTiny.hwnd, { "80x60", "minimum", "small" }, "小于 80x60 DIP 被拒且原因正确");
    const auto eu = tracker.inspectWindow(hUlw.hwnd);
    expect(eu.eligible && eu.item.flags.isUlw && !eu.item.flags.hasLwa, "ULW 识别", "rejectReason=\"" + eu.rejectReason + "\"");
    const auto el = tracker.inspectWindow(hLwa.hwnd);
    expect(el.eligible && el.item.flags.hasLwa && !el.item.flags.isUlw, "LWA 识别", "rejectReason=\"" + el.rejectReason + "\"");

    // A PID outside the allow list, and a recycled PID (start time differs), are both rejected.
    {
        sdw::WindowTracker other;
        sdw::WindowTrackerConfig c2{};
        c2.allowedPids.insert(hn.pid);
        c2.allowedPidStart[hn.pid] = 1; // wrong start time
        other.setConfig(c2);
        const auto wrongStart = other.inspectWindow(hn.hwnd);
        expect(!wrongStart.eligible, "PID 启动时间不符被拒（防 PID 复用）", "rejectReason=\"" + wrongStart.rejectReason + "\"");
        const auto outside = other.inspectWindow(hLwa.hwnd);
        expect(!outside.eligible, "不在允许名单的 PID 被拒", "rejectReason=\"" + outside.rejectReason + "\"");
    }
    logf("  说明：管理员窗口（规则 3 的另一半）无法在不提权的情况下造出来，本程序不覆盖\n");
}

void caseRule3() {
    Helper hn, hp, hh;
    if (!expect(hn.launch(L"normal", 0) && hp.launch(L"protected", 1) && hh.launch(L"normal", 2), "启动普通/防截屏/待卡死窗口")) return;
    DWORD aff = 0;
    GetWindowDisplayAffinity(hp.hwnd, &aff);
    expect(aff != 0, "防截屏窗口确实设置了 display affinity", fmtS("affinity=0x%lX", aff));
    if (!expect(hh.hang(20000), "窗口进入卡死")) return;
    const bool hung = waitUntil(9000, [&] { return IsHungAppWindow(hh.hwnd) != FALSE; }, 100);
    if (!expect(hung, "系统已判定该窗口无响应 (IsHungAppWindow)")) return;

    App app;
    const Env env = makeEnv(L"EC-1_rule3");
    if (!expect(app.start(testExe(), env, L"--enable-hide --hide-all-allowed --no-tray --no-hotkey" + allowArgs({ &hn, &hp, &hh })),
                "主程序就绪")) return;
    expect(waitUntil(3000, [&] { return isHidden(Kind::Normal, hn.hwnd); }), "对照：普通窗口被隐藏");
    sleepMs(300);
    expectSame(hp.base, "防截屏窗口未被改动");
    expectSame(hh.base, "无响应窗口未被改动");
    expect(!journalHas(env, hp.hwnd) && !journalHas(env, hh.hwnd), "日志里没有这两个窗口");
    expectClose(app, "正常退出");
    expectSame(hn.base, "普通窗口恢复");
}

// ===========================================================================================================
// EC-2: kill the main process 20 times (4 kinds x 5), REVIEW A10
// ===========================================================================================================
void caseKillMain() {
    const Kind kinds[] = { Kind::Normal, Kind::Maximized, Kind::Lwa, Kind::Ulw };
    int okRounds = 0;
    double worst = 0;
    int perKind[4] = {};
    for (int round = 0; round < 20; ++round) {
        const Kind kind = kinds[round % 4];
        std::vector<std::string> bad;
        Helper h;
        App app;
        const Env env = makeEnv(L"EC-2_" + std::to_wstring(round + 1));
        const std::string label = fmtS("EC-2 第 %d 轮 (%s)", round + 1, kindName(kind));
        double ms = -1;
        do {
            if (!h.launch(kindMode(kind), round)) { bad.push_back("helper 启动失败"); break; }
            if (!app.start(testExe(), env, L"--enable-hide --hide-all-allowed --no-tray --no-hotkey" + allowArgs({ &h }))) {
                bad.push_back("主程序未就绪");
                break;
            }
            if (!waitUntil(3000, [&] { return isHidden(kind, h.hwnd); })) {
                bad.push_back("杀之前没有真的隐藏");
                if (kind == Kind::Ulw && ulwViolated(h.hwnd)) bad.push_back("ULW 违规：被调用了 SetLayeredWindowAttributes");
                break;
            }
            if (kind == Kind::Ulw && ulwViolated(h.hwnd)) bad.push_back("ULW 违规：被调用了 SetLayeredWindowAttributes");
            const std::string jp = journalEntryProblem(env, 1, h.hwnd, h.base, kind);
            if (!jp.empty()) bad.push_back("日志条目: " + jp);
            ProcHandle wd;
            wd.open(app.wdPid());
            if (!wd.h) bad.push_back("找不到看门狗");

            const double t0 = nowMs();
            TerminateProcess(app.h, 9);
            const RestoreWait rw = waitRestored({ { h.hwnd, h.base } }, &env.journal, t0, 2000);
            ms = rw.ms;
            if (!rw.ok) bad.push_back(fmtS("2000 ms 内没有全字段恢复: %s", rw.detail.c_str()));
            worst = std::max(worst, rw.ms);
            if (!waitRecord(env.wdlog, kLabelWatchdog, 1500)) bad.push_back("看门狗日志里没有恢复记录");
            if (kind == Kind::Ulw) {
                if (ulwViolated(h.hwnd)) bad.push_back("ULW 违规：恢复后 GetLayeredWindowAttributes 成功");
                const auto t1 = h.tick();
                if (!waitUntil(1000, [&] { return h.tick() > t1; })) bad.push_back("ULW 恢复后不再刷新");
                if (reinterpret_cast<uintptr_t>(GetPropW(h.hwnd, L"SDVUlwOk")) != 1) bad.push_back("UpdateLayeredWindow 失败");
            } else {
                const auto t1 = h.tick();
                if (!waitUntil(1000, [&] { return h.tick() > t1; })) bad.push_back("恢复后 tick 不再增长");
            }
            if (wd.h && !wd.gone(4000)) bad.push_back("看门狗恢复后没有退出");
        } while (false);
        if (bad.empty()) {
            ++okRounds;
            ++perKind[round % 4];
        }
        expect(bad.empty(), label, bad.empty() ? fmtS("%.0f ms", ms) : join(bad));
    }
    expect(okRounds == 20, "EC-2 合计", fmtS("%d/20，普通 %d/5 最大化 %d/5 LWA %d/5 ULW %d/5，最慢 %.0f ms", okRounds, perKind[0],
        perKind[1], perKind[2], perKind[3], worst));
}

// ===========================================================================================================
// EC-3a: kill watchdog 5 times, every round a new main process and a new window (rule 5, REVIEW A6)
// ===========================================================================================================
void caseKillWatchdog() {
    const Kind kinds[] = { Kind::Normal, Kind::Maximized, Kind::Lwa, Kind::Ulw, Kind::Normal };
    int okRounds = 0;
    for (int round = 0; round < 5; ++round) {
        const Kind kind = kinds[round];
        std::vector<std::string> bad;
        Helper h;
        App app;
        const Env env = makeEnv(L"EC-3a_" + std::to_wstring(round + 1));
        double ms = -1;
        do {
            if (!h.launch(kindMode(kind), round)) { bad.push_back("helper 启动失败"); break; }
            if (!app.start(testExe(), env, L"--enable-hide --hide-all-allowed --no-tray --no-hotkey" + allowArgs({ &h }))) {
                bad.push_back("主程序未就绪");
                break;
            }
            if (!waitUntil(3000, [&] { return isHidden(kind, h.hwnd); })) { bad.push_back("没有隐藏"); break; }
            if (app.query(4) != 1) bad.push_back("杀之前看门狗未就绪");
            const DWORD old = app.wdPid();
            ProcHandle wd;
            if (!wd.open(old)) { bad.push_back("找不到看门狗"); break; }
            TerminateProcess(wd.h, 9);
            if (!wd.gone(2000)) bad.push_back("看门狗没有终止");
            const bool fresh = waitUntil(8000, [&] {
                const DWORD p = app.wdPid();
                return p != 0 && p != old && app.query(4) == 1;
            }, 30);
            if (!fresh) { bad.push_back("8 秒内没有新的就绪看门狗"); break; }
            if (!isHidden(kind, h.hwnd)) bad.push_back("换看门狗后窗口不再隐藏");
            sleepMs(250);
            if (!isHidden(kind, h.hwnd)) bad.push_back("换看门狗后窗口被放出");
            if (!journalEntryProblem(env, 1, h.hwnd, h.base, kind).empty()) bad.push_back("换看门狗后日志条目丢失或不符");
            const double t0 = nowMs();
            TerminateProcess(app.h, 9);
            const RestoreWait rw = waitRestored({ { h.hwnd, h.base } }, &env.journal, t0, 2000);
            ms = rw.ms;
            if (!rw.ok) bad.push_back("杀主进程后 2000 ms 内没有恢复: " + rw.detail);
            if (!waitRecord(env.wdlog, kLabelWatchdog, 1500)) bad.push_back("看门狗日志里没有恢复记录");
        } while (false);
        if (bad.empty()) ++okRounds;
        expect(bad.empty(), fmtS("EC-3a 第 %d 轮 (%s)", round + 1, kindName(kind)), bad.empty() ? fmtS("%.0f ms", ms) : join(bad));
    }
    expect(okRounds == 5, "EC-3a 合计", fmtS("%d/5", okRounds));
}

// ===========================================================================================================
// EC-3b: both killed, both orders (REVIEW A5)
// ===========================================================================================================
void caseKillBoth() {
    int okRounds = 0;
    const Kind kinds[] = { Kind::Normal, Kind::Maximized, Kind::Lwa, Kind::Ulw, Kind::Normal };
    for (int round = 0; round < 5; ++round) {
        const Kind kind = kinds[round];
        const bool wdFirst = (round % 2 == 0);
        const std::string label = fmtS("EC-3b 第 %d 轮 (%s，%s)", round + 1, kindName(kind), wdFirst ? "先杀看门狗" : "先杀主进程");
        Helper h;
        Helper other; // the only window the restarted main may hide: it hides every allowed window that is not in front
        App app;
        Env env;
        std::string why;
        const KillResult kr = freezeScene(L"EC-3b_" + std::to_wstring(round + 1), wdFirst,
            [&] { return h.launch(kindMode(kind), round); },
            [&] { return allowArgs({ &h }); },
            [&] { return isHidden(kind, h.hwnd); }, app, env, why);
        if (kr == KillResult::Raced) { unverified(label, "3 次尝试都是恢复抢先: " + why); continue; }
        if (!expect(kr == KillResult::Frozen, label + " 冻结现场", why)) continue;

        if (!expect(other.launch(L"normal", round + 1), label + " 启动第二个 helper")) continue;

        std::vector<std::string> bad;
        const std::string jp = journalEntryProblem(env, 1, h.hwnd, h.base, kind);
        if (!jp.empty()) bad.push_back("现场日志: " + jp);
        Env env2 = env;
        env2.log = g_runDir + L"\\EC-3b_" + std::to_wstring(round + 1) + L"_restart.log";
        App app2;
        const double t0 = nowMs();
        // No --hide-all-allowed, and the restored window is not in the allow list: otherwise it would be hidden again at once.
        const bool ready = app2.start(testExe(), env2, L"--enable-hide --no-tray --no-hotkey" + allowArgs({ &other }));
        if (!ready) bad.push_back("重启的主程序未就绪");
        const RestoreWait rw = waitRestored({ { h.hwnd, h.base } }, nullptr, t0, 15000);
        if (!rw.ok) bad.push_back("重启后没有恢复: " + rw.detail);
        DWORD code = 0;
        if (!app2.closeGraceful(code) || code != 0) bad.push_back(fmtS("重启的主程序退出码 %lu", code));
        // Logger opens the file exclusively. Read it after the restarted process closes it.
        if (!findRecoveryRecord(env2.log, kLabelStartup, nullptr)) bad.push_back("--log 里没有 StartupRecovery 成功记录");
        const RestoreWait rw2 = waitRestored({ { h.hwnd, h.base }, { other.hwnd, other.base } }, &env.journal, nowMs(), 2000);
        if (!rw2.ok) bad.push_back("最终状态: " + rw2.detail);
        if (bad.empty()) ++okRounds;
        expect(bad.empty(), label, bad.empty() ? "启动恢复成功" : join(bad));
    }
    logf("  EC-3b 完整通过 %d/5 轮（失败或未验证的轮见上，各自计入结果）\n", okRounds);
}

// ===========================================================================================================
// EC-4: crash injection (REVIEW A4, rule 6)
// ===========================================================================================================
void runCrash(bool withWatchdog, const wchar_t* point, Kind kind) {
    const std::string p = u8(point);
    const std::string label = fmtS("EC-4 %s %s %s", p.c_str(), kindName(kind), withWatchdog ? "带看门狗" : "不带看门狗");
    const bool mid = (p == "mid_restore");
    std::vector<std::string> bad;
    Helper a, b;
    App app;
    const Env env = makeEnv(L"EC-4_" + std::wstring(point) + L"_" + kindMode(kind) + (withWatchdog ? L"_wd" : L"_nowd"));
    do {
        if (!a.launch(kindMode(kind), 0) || (mid && !b.launch(L"normal", 1))) { bad.push_back("helper 启动失败"); break; }
        std::wstring args = L"--enable-hide --hide-all-allowed --no-tray --no-hotkey --crash-point " + std::wstring(point) + allowArgs({ &a });
        if (mid) args += allowArgs({ &b });
        if (!withWatchdog) args += L" --no-watchdog";

        DWORD code = 0;
        std::vector<Target> targets{ { a.hwnd, a.base } };
        if (mid) targets.push_back({ b.hwnd, b.base });
        double tExit = 0;
        if (!mid) {
            if (!app.start(testExe(), env, args, 0)) { bad.push_back("启动失败"); break; }
        } else {
            if (!app.start(testExe(), env, args)) { bad.push_back("主程序未就绪"); break; }
            if (!waitUntil(3000, [&] { return hiddenLt(a.hwnd) && hiddenLt(b.hwnd); })) { bad.push_back("两个窗口没有都隐藏"); break; }
            const auto rr = sdw::readJournalFile(env.journal);
            if (rr.entries.size() != 2) bad.push_back(fmtS("隐藏后日志条数=%zu 期望=2", rr.entries.size()));
            sendMsg(app.mainWnd(), WM_APP + 13, 0, 0, 5000); // the process dies inside this message
        }
        if (!app.waitExit(12000, code)) { bad.push_back("没有崩溃退出"); break; }
        tExit = nowMs();
        if (code != 99) { bad.push_back(fmtS("退出码=%lu 期望=99", code)); break; }

        if (!withWatchdog) {
            sleepMs(400);
            const auto rr = sdw::readJournalFile(env.journal);
            if (rr.status != sdw::JournalStatus::Ok) bad.push_back(fmtS("现场日志状态=%d", static_cast<int>(rr.status)));
            if (p == "after_journal") {
                if (rr.entries.size() != 1) bad.push_back(fmtS("日志条数=%zu 期望=1", rr.entries.size()));
                if (!journalHas(env, a.hwnd)) bad.push_back("日志里没有目标窗口");
                if (!sameAs(a.base)) bad.push_back("样式/位置已变: " + diffText(a.base));
            } else if (p == "after_style") {
                if (rr.entries.size() != 1) bad.push_back(fmtS("日志条数=%zu 期望=1", rr.entries.size()));
                if (kind == Kind::Ulw) {
                    if (!sameAs(a.base)) bad.push_back("ULW 已被动过: " + diffText(a.base));
                    if (hiddenOffscreen(a.hwnd)) bad.push_back("ULW 已移出屏幕");
                    if (ulwViolated(a.hwnd)) bad.push_back("ULW 违规");
                    const std::string jp = journalEntryProblem(env, 1, a.hwnd, a.base, Kind::Ulw);
                    if (!jp.empty()) bad.push_back("ULW 条目: " + jp);
                } else {
                    if (!hiddenLt(a.hwnd)) bad.push_back("样式没有改成 alpha 0");
                    RECT rc{};
                    GetWindowRect(a.hwnd, &rc);
                    if (!rectEq(rc, a.base.rect)) bad.push_back("矩形已被移动");
                }
            } else {
                const bool aHidden = hiddenLt(a.hwnd);
                const bool bHidden = hiddenLt(b.hwnd);
                const bool aOk = sameAs(a.base);
                const bool bOk = sameAs(b.base);
                if (!((aHidden && bOk) || (bHidden && aOk))) {
                    bad.push_back(fmtS("不是恰好一个恢复一个仍隐藏 (a:隐藏=%d 原样=%d b:隐藏=%d 原样=%d)", aHidden, aOk, bHidden, bOk));
                } else if (!journalHas(env, aHidden ? a.hwnd : b.hwnd)) {
                    bad.push_back("日志里没有仍隐藏的窗口");
                }
                if (rr.entries.empty() || rr.entries.size() > 2) bad.push_back(fmtS("日志条数=%zu", rr.entries.size()));
            }
        } else {
            const RestoreWait rw = waitRestored(targets, &env.journal, tExit, 2000);
            if (!rw.ok) bad.push_back("看门狗 2000 ms 内没有恢复: " + rw.detail);
            if (!waitRecord(env.wdlog, kLabelWatchdog, 1500)) bad.push_back("看门狗日志里没有恢复记录");
        }
        Env env2 = env;
        env2.log = env.log + L".recover.log";
        const long long rc = runToEnd(testExe(), env2, L"--recover");
        if (rc != 0) bad.push_back(fmtS("--recover 退出码=%lld", rc));
        const RestoreWait rw = waitRestored(targets, &env.journal, nowMs(), 2000);
        if (!rw.ok) bad.push_back("--recover 后: " + rw.detail);
    } while (false);
    expect(bad.empty(), label, join(bad));
}

void caseCrash() {
    const wchar_t* const points[] = { L"after_journal", L"after_style", L"mid_restore" };
    for (bool wd : { false, true }) {
        for (const auto* p : points) runCrash(wd, p, Kind::Normal);
        runCrash(wd, L"after_style", Kind::Ulw);
    }
}

// ===========================================================================================================
// EC-5: rescue entries, single instance, end session (REVIEW A7, A13)
// ===========================================================================================================
constexpr wchar_t kBaseHide[] = L"--enable-hide --hide-all-allowed";

void caseTray() {
    Helper h;
    App app;
    const Env env = makeEnv(L"EC-5_tray");
    if (!expect(h.launch(L"normal", 0), "启动 helper")) return;
    if (!expect(app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-hotkey" + allowArgs({ &h })), "主程序就绪")) return;
    if (!expect(waitUntil(3000, [&] { return hiddenLt(h.hwnd); }), "窗口已隐藏")) return;
    if (!expect(app.mainWnd() != nullptr, "找到主窗口")) return;
    expectQuery(app, 5, 1, "托盘图标已添加（查询 5）");
    const double t0 = nowMs();
    expect(sendMsg(app.mainWnd(), WM_APP + 10, 1, MAKELPARAM(WM_LBUTTONDBLCLK, 0), 5000), "发送托盘左键双击回调");
    const RestoreWait rw = waitRestored({ { h.hwnd, h.base } }, &env.journal, t0, 2000);
    expect(rw.ok, "托盘救援恢复窗口", rw.ok ? fmtS("%.0f ms", rw.ms) : rw.detail);
    expectQuery(app, 6, 1, "救援后已暂停（查询 6）");
    expectQuery(app, 2, 0, "隐藏数为 0（查询 2）");
    expectQuery(app, 7, 0, "最近一次恢复失败数为 0（查询 7）");
    expectClose(app, "正常退出");
}

bool g_manualHotkey = false;

void runHotkeyRescue(bool manual) {
    Helper h;
    App app;
    const Env env = makeEnv(manual ? L"EC-5_realkey" : L"EC-5_hotkey");
    const std::wstring hotkeyArg = manual ? L"" : L" --hotkey Ctrl+Alt+Shift+F22";
    if (!expect(h.launch(L"normal", 0), "启动 helper")) return;
    if (!expect(app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray" + hotkeyArg + allowArgs({ &h })),
                "主程序就绪")) return;
    if (!expect(waitUntil(3000, [&] { return hiddenLt(h.hwnd); }), "窗口已隐藏")) return;
    HWND wd = app.wdWnd();
    if (!expect(wd != nullptr, "找到看门狗窗口")) return;
    DWORD_PTR reg = 0;
    const bool sent = sendMsg(wd, WM_APP + 43, 1, 0, 3000, &reg);
    if (!expect(sent && reg == 1, "热键已真实注册（WM_APP+43 = 1）", fmtS("送达=%d 返回=%llu", sent, static_cast<unsigned long long>(reg)))) return;
    const double t0 = nowMs();
    if (manual) {
        logf("  真实热键已就绪：请在 45 秒内按 Ctrl+Alt+Shift+R 一次\n");
    } else {
        expectMsg(wd, WM_APP + 42, 0, 0, 8000, 1, "触发热键处理（WM_APP+42 = 1）");
    }
    const RestoreWait rw = waitRestored({ { h.hwnd, h.base } }, &env.journal, t0, manual ? 45000 : 2000);
    if (manual && !rw.ok) {
        unverified("真实按键", "45 秒内未观察到按键救援恢复窗口和清理日志");
        expectClose(app, "正常退出");
        return;
    }
    expect(rw.ok, "热键救援恢复窗口", rw.ok && !manual ? fmtS("%.0f ms", rw.ms) : rw.detail);
    expect(waitUntil(2000, [&] { return app.query(6) == 1; }), "主程序随后暂停");
    expectClose(app, "正常退出");
    if (manual) {
        expect(waitUntil(2000, [&] {
            return readFileShared(env.wdlog).find("Global hotkey triggered rescue") != std::string::npos;
        }), "看门狗日志确认收到全局热键");
    }
}

void caseHotkey() { runHotkeyRescue(false); }

struct HotkeyHolder {
    bool held = false;
    HotkeyHolder(UINT vk) { held = RegisterHotKey(nullptr, 0x5D1, MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, vk) != FALSE; }
    ~HotkeyHolder() { if (held) UnregisterHotKey(nullptr, 0x5D1); }
    HotkeyHolder(const HotkeyHolder&) = delete;
    HotkeyHolder& operator=(const HotkeyHolder&) = delete;
};

void caseHotkeyConflict() {
    Helper h;
    App app;
    const Env env = makeEnv(L"EC-5_conflict");
    HotkeyHolder holder(VK_F21);
    if (!expect(holder.held, "测试先占住热键 Ctrl+Alt+Shift+F21")) return;
    if (!expect(h.launch(L"normal", 0), "启动 helper")) return;
    if (!expect(app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --hotkey Ctrl+Alt+Shift+F21" + allowArgs({ &h })),
                "热键被占用时主程序仍就绪")) return;
    if (!expect(waitUntil(3000, [&] { return hiddenLt(h.hwnd); }), "窗口照常隐藏")) return;
    HWND wd = app.wdWnd();
    expectMsg(wd, WM_APP + 43, 1, 0, 3000, 0, "看门狗报告热键未注册");
    expectMsg(wd, WM_APP + 42, 0, 0, 3000, 0, "未注册时 WM_APP+42 不处理");
    sleepMs(300);
    expect(hiddenLt(h.hwnd), "未注册的热键不会触发恢复");
    expect(app.alive() && app.query(4) == 1, "主程序与看门狗仍正常");
    expectClose(app, "正常退出");
    expectSame(h.base, "退出后窗口恢复");
}

void caseHangRescue() {
    constexpr DWORD kHang = 6000;
    Helper h;
    App app;
    const Env env = makeEnv(L"EC-5_hang");
    if (!expect(h.launch(L"normal", 0), "启动 helper")) return;
    if (!expect(app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --hotkey Ctrl+Alt+Shift+F23 --test-hang-after-hide-ms " +
                std::to_wstring(kHang) + allowArgs({ &h })), "主程序就绪")) return;
    const double tReady = nowMs();
    if (!expect(waitUntil(2000, [&] { return hiddenLt(h.hwnd); }), "窗口已隐藏")) return;
    HWND mainW = app.mainWnd();
    HWND wd = app.wdWnd();
    if (!expect(mainW && wd, "找到两个窗口")) return;
    expect(!sendMsg(mainW, WM_NULL, 0, 0, 400), "主界面确实卡住（WM_NULL 超时）");
    expectMsg(wd, WM_APP + 43, 1, 0, 3000, 1, "看门狗热键已注册");
    const double t0 = nowMs();
    expectMsg(wd, WM_APP + 42, 0, 0, 8000, 1, "卡死期间热键处理被执行");
    const RestoreWait rw = waitRestored({ { h.hwnd, h.base } }, nullptr, t0, 2000);
    expect(rw.ok, "主界面卡死时窗口仍被恢复", rw.ok ? fmtS("%.0f ms", rw.ms) : rw.detail);
    const bool inHangWindow = nowMs() < tReady + kHang - 500;
    const bool mainAnswers = sendMsg(mainW, WM_NULL, 0, 0, 300);
    expect(inHangWindow && !mainAnswers, "恢复时主界面仍在卡住", fmtS("仍在卡死时段=%d 主界面应答=%d", inHangWindow, mainAnswers));
    expect(waitUntil(kHang + 3000.0, [&] { return sendMsg(mainW, WM_NULL, 0, 0, 200); }, 50), "卡死结束后主界面恢复响应");
    expect(waitUntil(2000, [&] { return app.query(6) == 1; }), "卡死结束后处于暂停状态");
    sleepMs(500);
    expectSame(h.base, "卡死结束后没有再次隐藏");
    expectClose(app, "正常退出");
}

void caseRealKey() {
    if (g_manualHotkey) runHotkeyRescue(true);
    else unverified("真实按键", "单独运行 --only EC-5.realkey --manual-key，并人工按 Ctrl+Alt+Shift+R", true);
}

void caseSingleInstance() {
    Helper h;
    App app;
    const Env env = makeEnv(L"EC-5_single");
    if (!expect(h.launch(L"normal", 0), "启动 helper")) return;
    if (!expect(app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &h })), "第一个主程序就绪")) return;
    if (!expect(waitUntil(3000, [&] { return hiddenLt(h.hwnd); }), "窗口已隐藏")) return;
    if (!expect(app.alive() && app.query(4) == 1, "第一个实例在运行且看门狗就绪")) return;
    const DWORD firstWd = app.wdPid();

    Env env2 = env;
    env2.log = env.log + L".second.log";
    env2.wdlog = env.wdlog + L".second.log";
    const long long c1 = runToEnd(testExe(), env2, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &h }));
    expect(c1 == 2, "第二个主进程退出码 2", fmtS("exit=%lld", c1));

    uint64_t start = 0;
    sdw::getProcessCreationTime64(app.pid, start);
    const std::wstring cmd = L"\"" + wdTestExe() + L"\" --main-pid " + std::to_wstring(app.pid) + L" --main-start " + std::to_wstring(start) +
        L" --journal \"" + env.journal + L"\" --instance-tag " + env.tag + L" --log \"" + env.wdlog + L".second_wd.log\" --no-hotkey";
    PROCESS_INFORMATION pi{};
    if (expect(spawn(cmd, pi), "启动第二个看门狗")) {
        CloseHandle(pi.hThread);
        const bool done = waitUntil(8000, [&] { return WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0; });
        DWORD c = 0;
        GetExitCodeProcess(pi.hProcess, &c);
        if (!done) TerminateProcess(pi.hProcess, 9);
        CloseHandle(pi.hProcess);
        expect(done && c == 2, "第二个看门狗退出码 2", fmtS("done=%d exit=%lu", done, c));
    }
    const bool firstAlive = app.alive();
    const long long wdReady = app.query(4);
    const bool wdUnchanged = app.wdPid() == firstWd;
    const bool stillThere = hiddenLt(h.hwnd) && journalHas(env, h.hwnd);
    expect(firstAlive && wdReady == 1 && wdUnchanged && stillThere, "第一个实例、它的看门狗与日志都不受影响",
        fmtS("主程序=%d 看门狗就绪=%lld 看门狗未换=%d 隐藏且在日志=%d", firstAlive, wdReady, wdUnchanged, stillThere));
    expectClose(app, "正常退出");
    expectSame(h.base, "退出后窗口恢复");
}

void caseEndSession() {
    Helper h;
    App app;
    const Env env = makeEnv(L"EC-5_endsession");
    if (!expect(h.launch(L"normal", 0), "启动 helper")) return;
    if (!expect(app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &h })), "主程序就绪")) return;
    if (!expect(waitUntil(3000, [&] { return hiddenLt(h.hwnd); }), "窗口已隐藏")) return;
    HWND m = app.mainWnd();
    ProcHandle wd;
    if (!expect(m && wd.open(app.wdPid()), "找到主窗口与看门狗")) return;

    expectMsg(m, WM_QUERYENDSESSION, 0, 0, 8000, TRUE, "WM_QUERYENDSESSION 返回 TRUE");
    RestoreWait rw = waitRestored({ { h.hwnd, h.base } }, &env.journal, nowMs(), 2000);
    expect(rw.ok, "QUERYENDSESSION 后窗口恢复", rw.detail);
    expectQuery(app, 6, 1, "已暂停（查询 6）");
    expect(WaitForSingleObject(wd.h, 0) == WAIT_TIMEOUT, "看门狗仍在");

    expect(sendMsg(m, WM_ENDSESSION, FALSE, 0, 5000), "发送 WM_ENDSESSION FALSE");
    waitUntil(2000, [&] { return app.query(6) == 0; });
    expectQuery(app, 6, 0, "关机取消后不再暂停");
    sendMsg(m, WM_APP + 12, 0, 0, 5000);
    expect(waitUntil(3000, [&] { return hiddenLt(h.hwnd); }), "关机取消后可以再次隐藏");
    expect(WaitForSingleObject(wd.h, 0) == WAIT_TIMEOUT && app.query(4) == 1, "看门狗仍在且就绪");

    sendMsg(m, WM_QUERYENDSESSION, 0, 0, 8000);
    sendMsg(m, WM_ENDSESSION, TRUE, 0, 8000); // may not return: the process exits
    DWORD code = 0;
    const bool ended = app.waitExit(8000, code);
    expect(ended && code == 0, "WM_ENDSESSION TRUE 后正常退出", fmtS("结束=%d exit=%lu", ended, code));
    expect(wd.gone(5000), "看门狗随之退出");
    rw = waitRestored({ { h.hwnd, h.base } }, &env.journal, nowMs(), 2000);
    expect(rw.ok, "窗口恢复且日志已删", rw.detail);
}

// ===========================================================================================================
// EC-6: handle / GDI / USER growth inside StageDeckTest.exe (rule 4, REVIEW A8)
// ===========================================================================================================
struct Counts {
    DWORD handles = 0;
    DWORD gdi = 0;
    DWORD user = 0;
    bool gdiCallOk = false;
};

Counts sampleOnce(HANDLE proc) {
    Counts c{};
    GetProcessHandleCount(proc, &c.handles);
    SetLastError(ERROR_SUCCESS);
    c.gdi = GetGuiResources(proc, GR_GDIOBJECTS);
    c.gdiCallOk = c.gdi > 0 || GetLastError() == ERROR_SUCCESS;
    c.user = GetGuiResources(proc, GR_USEROBJECTS);
    return c;
}

// Waits until two consecutive samples agree (pool threads may still be closing handles).
Counts sampleStable(HANDLE proc) {
    Counts prev = sampleOnce(proc);
    for (int i = 0; i < 10; ++i) {
        sleepMs(150);
        const Counts cur = sampleOnce(proc);
        if (cur.handles == prev.handles && cur.gdi == prev.gdi && cur.user == prev.user) return cur;
        prev = cur;
    }
    return prev;
}

// Covers every monitor with a static grey sheet so the user does not see EC-6 flicker. It never takes the foreground.
// It disappears with this process (exit, Ctrl+C, job kill) and is forced away after 8 minutes by a separate thread.
class Overlay {
public:
    Overlay() = default;
    Overlay(const Overlay&) = delete;
    Overlay& operator=(const Overlay&) = delete;
    ~Overlay() { close(); }

    void open(const std::wstring& text) {
        setText(text);
        ui_ = std::thread([this] { uiThread(); });
        guard_ = std::thread([this] { guardThread(); });
    }

    void setText(const std::wstring& text) {
        {
            std::lock_guard<std::mutex> lk(m_);
            text_ = text;
        }
        if (HWND h = hwnd_.load()) InvalidateRect(h, nullptr, FALSE);
    }

    void close() {
        {
            std::lock_guard<std::mutex> lk(m_);
            if (stop_) return;
            stop_ = true;
        }
        cv_.notify_all();
        if (HWND h = hwnd_.load()) PostMessageW(h, WM_CLOSE, 0, 0);
        if (ui_.joinable()) ui_.join();
        if (guard_.joinable()) guard_.join();
    }

private:
    static constexpr DWORD kMaxMs = 8 * 60 * 1000;

    static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<Overlay*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        switch (msg) {
        case WM_NCCREATE:
            SetWindowLongPtrW(h, GWLP_USERDATA,
                reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
            break;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(h, &ps);
            RECT rc{};
            GetClientRect(h, &rc);
            HBRUSH bg = CreateSolidBrush(RGB(96, 96, 96));
            FillRect(dc, &rc, bg);
            DeleteObject(bg);
            std::wstring text;
            if (self) {
                std::lock_guard<std::mutex> lk(self->m_);
                text = self->text_;
            }
            HFONT font = CreateFontW(-48, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
            HGDIOBJ old = SelectObject(dc, font);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(240, 240, 240));
            RECT tr = rc;
            DrawTextW(dc, text.c_str(), -1, &tr, DT_CENTER | DT_CALCRECT);
            const int th = tr.bottom - tr.top;
            tr = rc;
            tr.top = (rc.bottom - rc.top - th) / 2;
            DrawTextW(dc, text.c_str(), -1, &tr, DT_CENTER);
            SelectObject(dc, old);
            DeleteObject(font);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_CLOSE:
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    void uiThread() {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"SDVOverlayWnd";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);
        const int x = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        const int h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"", WS_POPUP, x, y, w, h,
            nullptr, nullptr, wc.hInstance, this);
        if (!hwnd) {
            logf("  遮罩窗口创建失败 err=%lu（继续测试，只是会看到闪烁）\n", GetLastError());
            return;
        }
        hwnd_ = hwnd;
        SetWindowPos(hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        bool stopped = false;
        {
            std::lock_guard<std::mutex> lk(m_);
            stopped = stop_;
        }
        if (stopped) DestroyWindow(hwnd);
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        hwnd_ = nullptr;
    }

    void guardThread() {
        std::unique_lock<std::mutex> lk(m_);
        if (cv_.wait_for(lk, std::chrono::milliseconds(kMaxMs), [this] { return stop_; })) return;
        lk.unlock();
        logf("  遮罩超过 8 分钟，强制关闭\n");
        HWND h = hwnd_.load();
        if (!h) return;
        PostMessageW(h, WM_CLOSE, 0, 0);
        for (int i = 0; i < 30 && hwnd_.load(); ++i) Sleep(100);
        if (hwnd_.load()) {
            logf("  遮罩没有响应关闭，终止整个测试程序\n");
            if (g_oldCp) SetConsoleOutputCP(g_oldCp);
            if (g_job) TerminateJobObject(g_job, 1);
            TerminateProcess(GetCurrentProcess(), 1);
        }
    }

    std::mutex m_;
    std::condition_variable cv_;
    std::wstring text_;
    bool stop_ = false;
    std::atomic<HWND> hwnd_{ nullptr };
    std::thread ui_;
    std::thread guard_;
};

void logTail(const std::wstring& path, size_t count) {
    const auto lines = splitLines(readFileShared(path));
    const size_t from = lines.size() > count ? lines.size() - count : 0;
    for (size_t i = from; i < lines.size(); ++i) logf("    | %s\n", lines[i].c_str());
}

void caseHandles() {
    constexpr double kBudgetMs = 8.0 * 60.0 * 1000.0;
    constexpr int kWarmup = 100;
    Overlay overlay;
    overlay.open(L"测试进行中，正在估算时间，请勿操作");
    Helper hs[4];
    const Kind kinds[4] = { Kind::Normal, Kind::Maximized, Kind::Lwa, Kind::Ulw };
    for (int i = 0; i < 4; ++i) {
        const bool up = hs[i].launch(kindMode(kinds[i]), i);
        if (!expect(up, std::string("启动 helper ") + kindName(kinds[i]))) return;
    }
    App app;
    const Env env = makeEnv(L"EC-6");
    const bool ready = app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" +
        allowArgs({ &hs[0], &hs[1], &hs[2], &hs[3] }));
    if (!expect(ready, "主程序就绪")) return;
    bool allHid = true;
    for (int i = 0; i < 4; ++i) allHid = waitUntil(3000, [&] { return isHidden(kinds[i], hs[i].hwnd); }) && allHid;
    if (!expect(allHid, "四类窗口都被隐藏")) return;
    HWND m = app.mainWnd();
    if (!expect(m != nullptr, "找到主窗口")) return;

    // Independent observer: proves the loop really hides every kind (the return value alone is the product's own claim).
    std::atomic<bool> stopObs{ false };
    std::atomic<int> seen[4] = {};
    std::atomic<int> ulwBad{ 0 };
    std::thread obs([&] {
        while (!stopObs.load()) {
            for (int i = 0; i < 4; ++i) {
                if (kinds[i] == Kind::Ulw && ulwViolated(hs[i].hwnd)) ulwBad++;
                if (isHidden(kinds[i], hs[i].hwnd)) seen[i]++;
            }
            Sleep(1);
        }
    });
    struct Joiner {
        std::thread& t;
        std::atomic<bool>& s;
        ~Joiner() { s = true; if (t.joinable()) t.join(); }
    } joiner{ obs, stopObs };

    int retries = 0;
    // One message of n loops; an occasional failed hide is reported and the same batch repeated once.
    const auto runBatch = [&](int n, DWORD timeoutMs) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            DWORD_PTR r = 0;
            const bool sent = sendMsg(m, WM_APP + 14, static_cast<WPARAM>(n), 0, timeoutMs, &r);
            if (sent && r == static_cast<DWORD_PTR>(n)) return true;
            const long long failed = app.query(7);
            logf("  循环次数不足：请求 %d，送达=%d 返回 %llu，查询 7（最近一次恢复失败数）= %lld，主程序日志最后 5 行：\n", n, sent,
                static_cast<unsigned long long>(r), failed);
            logTail(env.log, 5);
            if (attempt == 0) {
                ++retries;
                logf("  重试该批一次\n");
                if (!waitUntil(30000, [&] { return app.query(2) >= 0; }, 200)) return false;
            }
        }
        return false;
    };

    const double tEst = nowMs();
    for (int i = 0; i < 10; ++i) {
        const bool ok = runBatch(1, 20000);
        if (!expect(ok, fmtS("WM_APP+14 估算循环 %d/10", i + 1))) return;
    }
    const double perLoop = std::max(1.0, (nowMs() - tEst) / 10.0);
    int perSeg = 125;
    double total = perLoop * (kWarmup + 4.0 * perSeg);
    logf("  10 次实测每次 %.0f ms，按 125 次/段估算总时长 %.1f 分钟（上限 8 分钟）\n", perLoop, total / 60000.0);
    if (total > kBudgetMs) {
        perSeg = std::clamp(static_cast<int>((kBudgetMs / perLoop - kWarmup) / 4.0), 60, 125);
        total = perLoop * (kWarmup + 4.0 * perSeg);
        logf("  已降为 %d 次/段，估算 %.1f 分钟\n", perSeg, total / 60000.0);
        note(fmtS("EC-6 已降为 %d 次/段", perSeg));
    }
    // Keep one message well under the 5 s "hung" threshold; never more than 25 loops per message.
    const int batch = std::clamp(static_cast<int>(3500.0 / perLoop), 1, 25);
    const DWORD timeout = static_cast<DWORD>(std::clamp(perLoop * batch * 4.0 + 3000.0, 5000.0, 60000.0));
    const std::wstring minutes = std::to_wstring(static_cast<int>(total / 60000.0) + 1);
    const auto show = [&](const std::wstring& what) {
        overlay.setText(L"测试进行中，约 " + minutes + L" 分钟，请勿操作\n" + what);
    };
    logf("  每条消息 %d 次，超时 %lu ms\n", batch, timeout);
    const auto run = [&](int count, const std::wstring& what) {
        for (int done = 0; done < count;) {
            show(what + L"  " + std::to_wstring(done) + L" / " + std::to_wstring(count));
            const int n = std::min(count - done, batch);
            if (!runBatch(n, timeout)) return false;
            checkDeadline();
            done += n;
        }
        return true;
    };
    const bool warm = run(kWarmup - 10, L"热身");
    if (!expect(warm, "热身 100 次")) return;
    Counts seg[4];
    for (int k = 0; k < 4; ++k) {
        const bool ok = run(perSeg, L"第 " + std::to_wstring(k + 1) + L" / 4 段");
        if (!expect(ok, fmtS("第 %d 段 %d 次", k + 1, perSeg), perSeg == 125 ? "" : fmtS("已降为 %d 次/段", perSeg))) return;
        seg[k] = sampleStable(app.h);
        // 0 from GetProcessHandleCount / USER means the call failed; GDI can legitimately be 0 for a window without drawing.
        expect(seg[k].handles > 0 && seg[k].user > 0 && seg[k].gdiCallOk, fmtS("第 %d 段采样有效（> 0）", k + 1),
            fmtS("句柄=%lu GDI=%lu(调用%s) USER=%lu", seg[k].handles, seg[k].gdi, seg[k].gdiCallOk ? "成功" : "失败", seg[k].user));
    }
    expect(seg[3].handles <= seg[0].handles, "句柄：末段 <= 首段", fmtS("%lu -> %lu", seg[0].handles, seg[3].handles));
    expect(seg[3].gdi <= seg[0].gdi, "GDI：末段 <= 首段", fmtS("%lu -> %lu", seg[0].gdi, seg[3].gdi));
    expect(seg[3].user <= seg[0].user, "USER：末段 <= 首段", fmtS("%lu -> %lu", seg[0].user, seg[3].user));
    for (int i = 0; i < 4; ++i) {
        const int n = seen[i].load();
        expect(n > 0, std::string("循环期间独立观察到隐藏: ") + kindName(kinds[i]), fmtS("%d 次", n));
    }
    const int bad = ulwBad.load();
    expect(bad == 0, "循环期间 ULW 从未被调用 SetLayeredWindowAttributes", fmtS("违规观察 %d 次", bad));
    logf("  批次重试 %d 次\n", retries);

    std::vector<Target> ts;
    for (int i = 0; i < 4; ++i) ts.push_back({ hs[i].hwnd, hs[i].base });
    RestoreWait rw = waitRestored(ts, nullptr, nowMs(), 2000);
    expect(rw.ok, "循环结束后与基线全字段相等", rw.detail);
    expectClose(app, "正常退出");
    rw = waitRestored(ts, &env.journal, nowMs(), 2000);
    expect(rw.ok, "退出后与基线全字段相等且日志已删", rw.detail);
}

// ===========================================================================================================
// EC-7: dry-run on the real desktop, read only (rule 1, REVIEW A9)
// ===========================================================================================================
struct DeskWin {
    WinSnap snap;
    std::string cls;
    std::string proc;
    DWORD pid = 0;
};

std::vector<DeskWin> snapDesktop() {
    std::vector<DeskWin> v;
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        if (!IsWindowVisible(h)) return TRUE;
        DeskWin d;
        d.snap = snapOf(h);
        wchar_t cls[128]{};
        GetClassNameW(h, cls, 128);
        d.cls = u8(cls);
        GetWindowThreadProcessId(h, &d.pid);
        d.proc = u8(procNameOf(d.pid));
        reinterpret_cast<std::vector<DeskWin>*>(lp)->push_back(d);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&v));
    return v;
}

struct DeskDiff {
    HWND hwnd = nullptr;
    std::string cls, proc, fields; // no window title
    std::vector<std::string> list;
    bool gone = false;
};

using FieldKey = std::pair<HWND, std::string>; // one field of one window

std::vector<DeskDiff> diffDesktop(const std::vector<DeskWin>& a, const std::vector<DeskWin>& b) {
    std::vector<DeskDiff> out;
    for (const auto& w : a) {
        DeskDiff d;
        d.hwnd = w.snap.hwnd;
        d.cls = w.cls;
        d.proc = w.proc;
        if (!IsWindow(w.snap.hwnd)) {
            d.gone = true;
            d.fields = "gone";
            out.push_back(d);
            continue;
        }
        const WinSnap* cur = nullptr;
        for (const auto& x : b) {
            if (x.snap.hwnd == w.snap.hwnd) cur = &x.snap;
        }
        const WinSnap now = cur ? *cur : snapOf(w.snap.hwnd); // not in b any more = no longer visible
        const auto f = diffFields(w.snap, now);
        if (f.empty()) continue;
        d.list = f;
        d.fields = join(f);
        out.push_back(d);
    }
    return out;
}

DWORD lastInputTick() {
    LASTINPUTINFO li{};
    li.cbSize = sizeof(li);
    GetLastInputInfo(&li);
    return li.dwTime;
}

// Read-only listener for position/size changes of top-level windows, so that a change that is undone again is seen too.
class MoveWatch {
public:
    struct Ev {
        HWND hwnd;
        DWORD tick;
    };
    MoveWatch() {
        current() = this;
        ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        th_ = std::thread([this] { run(); });
        WaitForSingleObject(ready_, 3000);
    }
    ~MoveWatch() {
        PostThreadMessageW(tid_, WM_QUIT, 0, 0);
        if (th_.joinable()) th_.join();
        current() = nullptr;
        CloseHandle(ready_);
    }
    MoveWatch(const MoveWatch&) = delete;
    MoveWatch& operator=(const MoveWatch&) = delete;

    bool active() const { return hook_ != nullptr; }
    std::set<HWND> between(DWORD from, DWORD to) {
        std::set<HWND> out;
        std::lock_guard<std::mutex> lk(m_);
        for (const auto& e : ev_) {
            if (e.tick - from <= to - from) out.insert(e.hwnd);
        }
        return out;
    }

private:
    static MoveWatch*& current() {
        static MoveWatch* p = nullptr;
        return p;
    }
    static void CALLBACK onEvent(HWINEVENTHOOK, DWORD, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD time) {
        MoveWatch* self = current();
        if (!self || !hwnd || idObject != OBJID_WINDOW || idChild != CHILDID_SELF) return;
        if (GetAncestor(hwnd, GA_ROOT) != hwnd) return;
        std::lock_guard<std::mutex> lk(self->m_);
        self->ev_.push_back({ hwnd, time });
    }
    void run() {
        tid_ = GetCurrentThreadId();
        MSG msg{};
        PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE); // creates the message queue before ready_ is set
        hook_ = SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, nullptr, onEvent, 0, 0,
            WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        SetEvent(ready_);
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
        if (hook_) UnhookWinEvent(hook_);
    }
    std::mutex m_;
    std::vector<Ev> ev_;
    std::thread th_;
    HANDLE ready_ = nullptr;
    DWORD tid_ = 0;
    HWINEVENTHOOK hook_ = nullptr;
};

// What changes by itself while no product process is running: same window, same field, plus windows that moved meanwhile.
void controlPeriod(double ms, MoveWatch& watch, std::set<FieldKey>& fields, std::set<HWND>& movers) {
    const DWORD from = GetTickCount();
    const auto a = snapDesktop();
    sleepMs(ms);
    const auto b = snapDesktop();
    for (const auto& d : diffDesktop(a, b)) {
        for (const auto& f : d.list) fields.insert({ d.hwnd, f });
    }
    for (HWND h : watch.between(from, GetTickCount())) movers.insert(h);
}

void caseDryRun() {
    Helper hs[5];
    const wchar_t* modes[5] = { L"normal", L"lwa", L"ulw", L"maximized", L"owned" };
    for (int i = 0; i < 5; ++i) {
        const bool up = hs[i].launch(modes[i], i);
        if (!expect(up, "启动 helper " + u8(modes[i]))) return;
    }
    const auto isOurs = [&](HWND h) {
        for (auto& x : hs) {
            if (h == x.hwnd || (x.owned && h == x.owned)) return true;
        }
        return false;
    };
    MoveWatch watch;
    if (!expect(watch.active(), "位置变化监听已安装")) return;

    for (int attempt = 1; attempt <= 3; ++attempt) {
        logf("  正式轮 %d\n", attempt);
        const DWORD in0 = lastInputTick();
        std::set<FieldKey> controlFields;
        std::set<HWND> controlMovers;
        controlPeriod(3000, watch, controlFields, controlMovers);

        const auto base = snapDesktop();
        App app;
        const Env env = makeEnv(L"EC-7_" + std::to_wstring(attempt));
        const bool ready = app.start(testExe(), env, L"--dry-run --no-tray --no-hotkey --run-ms 20000");
        if (!expect(ready, "dry-run 主程序就绪")) return;
        const long long tracked = app.query(1);
        const DWORD trigFrom = GetTickCount();
        const bool trig = sendMsg(app.mainWnd(), WM_APP + 12, 0, 0, 8000);
        const DWORD trigTo = GetTickCount() + 500;
        sleepMs(1500);
        const long long planned = app.query(3);
        const long long hidden = app.query(2);
        const auto after = snapDesktop();
        const bool noJournalWhileRunning = !fileExists(env.journal);
        DWORD code = 0;
        const bool closed = app.closeGraceful(code);
        const bool noJournalAfter = !fileExists(env.journal);
        sleepMs(400);
        const auto after2 = snapDesktop();
        if (lastInputTick() != in0) {
            logf("  期间有用户输入，本轮作废\n");
            if (attempt == 3) unverified("EC-7 正式轮", "3 轮期间都有用户输入");
            continue;
        }
        expect(trig && tracked > 0, "追踪数 > 0", fmtS("tracked=%lld", tracked));
        expect(planned > 0, "计划隐藏数 > 0", fmtS("planned=%lld", planned));
        expect(hidden == 0, "实际隐藏数 = 0", fmtS("hidden=%lld", hidden));
        expect(noJournalWhileRunning && noJournalAfter, "没有日志文件");
        expect(closed && code == 0, "dry-run 正常退出", fmtS("结束=%d exit=%lu", closed, code));

        std::vector<DeskDiff> diffs = diffDesktop(base, after);
        for (const auto& d : diffDesktop(base, after2)) {
            const bool dup = std::any_of(diffs.begin(), diffs.end(), [&](const DeskDiff& x) { return x.hwnd == d.hwnd && x.fields == d.fields; });
            if (!dup) diffs.push_back(d);
        }
        // Windows that existed before the run and moved within 500 ms of WM_APP+12.
        std::vector<const DeskWin*> movedNow;
        for (HWND h : watch.between(trigFrom, trigTo)) {
            for (const auto& w : base) {
                if (w.snap.hwnd == h && w.cls.rfind("StageDeck", 0) != 0) movedNow.push_back(&w);
            }
        }
        const auto explained = [&](const DeskDiff& d) {
            return std::all_of(d.list.begin(), d.list.end(), [&](const std::string& f) { return controlFields.count({ d.hwnd, f }) != 0; });
        };
        bool needPost = false;
        for (const auto& d : diffs) needPost = needPost || (!d.gone && !explained(d));
        for (const auto* w : movedNow) needPost = needPost || !controlMovers.count(w->snap.hwnd);
        if (needPost) {
            logf("  有差异，追加一段无被测程序的对照期\n");
            controlPeriod(4000, watch, controlFields, controlMovers);
        }
        int real = 0;
        for (const auto& d : diffs) {
            if (d.gone) {
                logf("  [信息] 期间消失的窗口: 类=%s 进程=%s\n", d.cls.c_str(), d.proc.c_str());
                continue;
            }
            const bool ignorable = !isOurs(d.hwnd) && explained(d);
            logf("  %s 类=%s 进程=%s 变化=%s\n", ignorable ? "[同一窗口同一字段在对照期也变过，忽略]" : "[差异]", d.cls.c_str(), d.proc.c_str(),
                d.fields.c_str());
            if (!ignorable) ++real;
        }
        expect(real == 0, "全部可见顶层窗口 0 修改", fmtS("检查 %zu 个窗口，未解释的差异 %d 个", base.size(), real));
        int suspicious = 0;
        for (const auto* w : movedNow) {
            const bool ok = controlMovers.count(w->snap.hwnd) != 0;
            if (!ok) ++suspicious;
            logf("  %s 类=%s 进程=%s（WM_APP+12 之后 500 ms 内有位置变化）\n", ok ? "[对照期也动过，忽略]" : "[可疑]", w->cls.c_str(),
                w->proc.c_str());
        }
        expect(suspicious == 0, "WM_APP+12 后没有短暂移动（含移回原处）", fmtS("监听到移动的窗口 %zu 个，可疑 %d 个", movedNow.size(), suspicious));
        return;
    }
}

void caseDryRunCounter() {
    Helper moved, styled, untouched;
    if (!expect(moved.launch(L"normal", 0) && styled.launch(L"normal", 1) && untouched.launch(L"normal", 2), "启动三个 helper")) return;
    App app;
    const Env env = makeEnv(L"EC-7_counter");
    if (!expect(app.start(testExe(), env, L"--dry-run --no-tray --no-hotkey --run-ms 20000"), "dry-run 主程序就绪")) return;
    const auto base = snapDesktop();
    // Deliberate modification of two windows this program created: the comparator must report exactly these two.
    SetWindowPos(moved.hwnd, nullptr, moved.base.rect.left + 1, moved.base.rect.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowLongPtrW(styled.hwnd, GWL_EXSTYLE, styled.base.ex | WS_EX_NOACTIVATE);
    sleepMs(400);
    const auto after = snapDesktop();
    bool sawMove = false;
    bool sawStyle = false;
    bool falseHit = false;
    for (const auto& d : diffDesktop(base, after)) {
        if (d.hwnd == moved.hwnd) sawMove = d.fields.find("rect") != std::string::npos;
        if (d.hwnd == styled.hwnd) sawStyle = d.fields.find("exStyle") != std::string::npos;
        if (d.hwnd == untouched.hwnd) falseHit = true;
    }
    expect(sawMove, "反例：移动 1 px 被比对器发现");
    expect(sawStyle, "反例：改 exStyle 被比对器发现");
    expect(!falseHit, "没动过的 helper 没有被误报");
    expectClose(app, "正常退出");
}

// ===========================================================================================================
// EC-8: window-loss regressions (REVIEW B)
// ===========================================================================================================

class WindowSampling {
public:
    WindowSampling(const WinSnap& window, std::function<bool()> pending)
        : worker_([this, window, pending = std::move(pending)](std::stop_token stop) {
            const double start = nowMs();
            double last = start;
            while (!stop.stop_requested()) {
                const double at = nowMs();
                const bool before = pending();
                const std::string diff = diffText(window);
                if (before && pending()) {
                    ++samples_;
                    if (!diff.empty() && firstDiff_.empty()) firstDiff_ = fmtS("%.1f ms: %s", at - start, diff.c_str());
                }
                maxGap_ = std::max(maxGap_, at - last);
                last = at;
                if (!started_.load()) {
                    started_.store(true);
                    started_.notify_one();
                }
                Sleep(10); // Sampling cadence. No test condition is inferred from a sleep.
            }
        }) {
        started_.wait(false);
    }

    void expectUnchanged(const char* label) {
        worker_.request_stop();
        worker_.join();
        expect(samples_ >= 2 && firstDiff_.empty(), label,
            fmtS("有效样本=%zu，最大采样间隔=%.1f ms，首次差异=%s",
                samples_, maxGap_, firstDiff_.empty() ? "无" : firstDiff_.c_str()));
    }

private:
    std::atomic<bool> started_{ false };
    size_t samples_ = 0;
    double maxGap_ = 0;
    std::string firstDiff_;
    std::jthread worker_;
};

constexpr wchar_t kGateArgs[] = L"--enable-hide --hide-all-allowed --no-tray --no-hotkey";

struct StartupScene {
    Helper oldWindow, newWindow;
    App first, restarted;
    Env env;
    Env restartEnv;

    bool prepare(const wchar_t* name) {
        std::string why;
        const auto frozen = freezeScene(name, true, [&] { return oldWindow.launch(L"normal"); },
            [&] { return allowArgs({ &oldWindow }); }, [&] { return hiddenLt(oldWindow.hwnd); }, first, env, why);
        if (!expect(frozen == KillResult::Frozen, "制造启动残留，原主进程和看门狗均已退出", why)) return false;
        restartEnv = env;
        restartEnv.log += L".restart.log";
        restartEnv.wdlog += L".restart.log";
        return expect(newWindow.launch(L"normal", 1), "启动新窗口");
    }

    bool restart() {
        return expect(restarted.start(testExe(), restartEnv, kGateArgs + allowArgs({ &newWindow })),
            "带残留仍能启动，并运行看门狗") &&
            expect(restarted.query(4) == 1, "新看门狗就绪") && gateHolds();
    }

    // Asked for explicitly, with the watchdog ready and the leftover still there: without the gate the new window is hidden.
    bool gateHolds() {
        expectMsg(restarted.mainWnd(), WM_APP + 12, 0, 0, 7000, 0, "残留未解决时主动请求隐藏，被拒绝");
        const std::string diff = diffText(newWindow.base);
        const bool inJournal = journalHas(env, newWindow.hwnd);
        const bool pending = journalHas(env, oldWindow.hwnd);
        return expect(pending && diff.empty() && !inJournal, "请求隐藏后新窗口原样、不在日志里，且残留仍未解决",
            fmtS("残留=%d 新窗口在日志=%d 差异=%s", pending, inJournal, diff.empty() ? "无" : diff.c_str()));
    }

    bool oldResolved() const { return sameAs(oldWindow.base) && !journalHas(env, oldWindow.hwnd); }

    bool restoredOld() const {
        return expect(waitUntil(14000, [&] { return oldResolved(); }),
            "旧窗口恢复到原样，旧条目已清除");
    }

    void expectNewHidden() const {
        expect(waitUntil(4500, [&] { return hiddenLt(newWindow.hwnd); }), "残留解决后自动隐藏新窗口");
    }

    bool hangOld() {
        return expect(oldWindow.hang(10500), "原窗口仍卡死");
    }
};

void caseStartupHung() {
    StartupScene s;
    if (!s.prepare(L"EC-8_startup_a") || !s.hangOld()) return;
    WindowSampling seen(s.newWindow.base, [&] { return !sameAs(s.oldWindow.base); });
    if (!s.restart()) return;
    expect(GetPropW(s.oldWindow.hwnd, L"SDVHang") != nullptr && journalHas(s.env, s.oldWindow.hwnd),
        "新主程序就绪时旧窗口仍卡死，旧条目仍在");
    if (s.restoredOld()) s.expectNewHidden();
    seen.expectUnchanged("自启动前至旧窗口恢复，新窗口始终原样");
    expectClose(s.restarted, "主程序正常退出");
}

void caseStartupGone() {
    StartupScene s;
    if (!s.prepare(L"EC-8_startup_b") || !s.hangOld()) return;
    WindowSampling seen(s.newWindow.base, [&] { return IsWindow(s.oldWindow.hwnd) != FALSE; });
    if (!s.restart()) return;
    expect(journalHas(s.env, s.oldWindow.hwnd), "结束所属进程前，旧条目还在");
    const bool exited = TerminateProcess(s.oldWindow.h, 9) &&
        WaitForSingleObject(s.oldWindow.h, 1500) == WAIT_OBJECT_0;
    if (!expect(exited && !IsWindow(s.oldWindow.hwnd), "已结束旧窗口所属进程")) return;
    expect(waitUntil(4500, [&] { return !journalHas(s.env, s.oldWindow.hwnd); }), "已清除失效条目");
    s.expectNewHidden();
    seen.expectUnchanged("旧进程退出前，新窗口始终原样");
    expectClose(s.restarted, "主程序正常退出");
}

void caseStartupWatchdog() {
    StartupScene s;
    if (!s.prepare(L"EC-8_startup_c") || !s.hangOld()) return;
    WindowSampling seen(s.newWindow.base, [] { return true; });
    if (!s.restart()) return;
    ProcHandle watchdog;
    if (!expect(watchdog.open(s.restarted.wdPid()), "找到此次启动的看门狗")) return;
    if (!expect(GetPropW(s.oldWindow.hwnd, L"SDVHang") && journalHas(s.env, s.oldWindow.hwnd),
        "主进程被强杀前旧窗口仍卡死，且旧条目还在")) return;
    s.restarted.kill();
    expect(!s.restarted.alive(), "只强杀主进程");
    if (s.restoredOld()) expect(watchdog.gone(4500), "新看门狗恢复后退出");
    expect(waitRecord(s.restartEnv.wdlog, kLabelWatchdog, 2000), "有此次看门狗接管恢复的日志");
    seen.expectUnchanged("自启动前至看门狗恢复结束，新窗口始终原样");
}

void caseStartupRescuePause() {
    StartupScene s;
    if (!s.prepare(L"EC-8_startup_d") || !s.hangOld()) return;
    WindowSampling seen(s.newWindow.base, [] { return true; });
    if (!s.restart()) return;
    if (!expect(GetPropW(s.oldWindow.hwnd, L"SDVHang") && journalHas(s.env, s.oldWindow.hwnd),
        "救援前旧窗口仍卡死，且旧条目还在")) return;
    expect(sendMsg(s.restarted.mainWnd(), WM_APP + 13, 0, 0, 7000), "触发救援");
    expectQuery(s.restarted, 6, 1, "救援设为暂停");
    if (!s.restoredOld()) return;
    expectQuery(s.restarted, 6, 1, "残留解决后，仍维持救援暂停");
    expectMsg(s.restarted.mainWnd(), WM_APP + 12, 0, 0, 3000, 0, "暂停期间再请求隐藏，仍拒绝");
    seen.expectUnchanged("自启动前至残留和救援处理结束，新窗口始终原样");
    expect(sendMsg(s.restarted.mainWnd(), WM_COMMAND, 1002, 0, 3000), "显式解除救援暂停");
    expect(sendMsg(s.restarted.mainWnd(), WM_APP + 12, 0, 0, 3000), "显式请求隐藏");
    expect(waitUntil(3000, [&] { return hiddenLt(s.newWindow.hwnd); }), "显式解除暂停后能隐藏");
    expectClose(s.restarted, "主程序正常退出");
}

// Own the same named mutex in a child process until the verifier signals release.
int runJournalLock(const wchar_t* journal, const wchar_t* ready, const wchar_t* release) {
    const HANDLE mutex = CreateMutexW(nullptr, FALSE, sdw::safe::journalLockName(journal).c_str());
    const HANDLE readyEvent = OpenEventW(EVENT_MODIFY_STATE, FALSE, ready);
    const HANDLE releaseEvent = OpenEventW(SYNCHRONIZE, FALSE, release);
    if (!mutex || !readyEvent || !releaseEvent) return 1;
    const DWORD acquired = WaitForSingleObject(mutex, 2000);
    if (acquired != WAIT_OBJECT_0 && acquired != WAIT_ABANDONED) return 2;
    const bool ok = SetEvent(readyEvent) && WaitForSingleObject(releaseEvent, 25000) == WAIT_OBJECT_0;
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    CloseHandle(readyEvent);
    CloseHandle(releaseEvent);
    return ok ? 0 : 3;
}

void caseStartupLocked() {
    StartupScene s;
    if (!s.prepare(L"EC-8_startup_e")) return;
    const std::wstring readyName = s.env.ready + L"_lock_ready";
    const std::wstring releaseName = s.env.ready + L"_lock_release";
    struct LockChild {
        HANDLE ready = nullptr, release = nullptr, process = nullptr;
        ~LockChild() {
            if (release) SetEvent(release);
            if (process) CloseHandle(process);
            if (release) CloseHandle(release);
            if (ready) CloseHandle(ready);
        }
    } lock;
    lock.ready = CreateEventW(nullptr, TRUE, FALSE, readyName.c_str());
    lock.release = CreateEventW(nullptr, TRUE, FALSE, releaseName.c_str());
    if (!expect(lock.ready && lock.release, "创建独立持锁进程的同步事件")) return;
    PROCESS_INFORMATION pi{};
    const std::wstring cmd = L"\"" + selfPath() + L"\" --sdv-lock-journal \"" + s.env.journal + L"\" " + readyName + L" " + releaseName;
    if (!expect(spawn(cmd, pi), "启动独立日志持锁进程")) return;
    CloseHandle(pi.hThread);
    lock.process = pi.hProcess;
    if (!expect(WaitForSingleObject(lock.ready, 3000) == WAIT_OBJECT_0, "独立进程已取得日志锁")) return;
    WindowSampling seen(s.newWindow.base, [&] {
        return WaitForSingleObject(lock.process, 0) == WAIT_TIMEOUT || !sameAs(s.oldWindow.base);
    });
    if (!s.restart()) return;
    expect(WaitForSingleObject(lock.process, 0) == WAIT_TIMEOUT && journalHas(s.env, s.oldWindow.hwnd),
        "启动完成，日志仍被锁定，旧条目还在");
    expect(SetEvent(lock.release) && WaitForSingleObject(lock.process, 3000) == WAIT_OBJECT_0, "释放日志锁");
    DWORD code = 0;
    expect(GetExitCodeProcess(lock.process, &code) && code == 0, "持锁进程正常退出");
    if (s.restoredOld()) s.expectNewHidden();
    seen.expectUnchanged("自启动前至释放日志锁且旧窗口恢复，新窗口始终原样");
    expectClose(s.restarted, "主程序正常退出");
}

void caseStartupClean() {
    Helper window;
    App app;
    const Env env = makeEnv(L"EC-8_startup_f");
    if (!expect(window.launch(L"normal") && !fileExists(env.journal), "新窗口已启动，日志无残留")) return;
    if (!expect(app.start(testExe(), env, kGateArgs + allowArgs({ &window })), "正常启动")) return;
    expect(waitUntil(3000, [&] { return hiddenLt(window.hwnd) && journalHas(env, window.hwnd); }),
        "无残留时正常隐藏并留下恢复条目");
    expectQuery(app, 6, 0, "日志没有损坏时不暂停");
    expectClose(app, "正常退出");
    expectSame(window.base, "退出后恢复原样");
}

void caseStartupGraceful() {
    StartupScene s;
    if (!s.prepare(L"EC-8_startup_g") || !s.hangOld()) return;
    WindowSampling seen(s.newWindow.base, [] { return true; });
    if (!s.restart()) return;
    ProcHandle watchdog;
    if (!expect(watchdog.open(s.restarted.wdPid()), "找到此次启动的看门狗")) return;
    if (!expectClose(s.restarted, "残留未解决时退出并报告恢复失败", 5000, 21)) return;
    expect(GetPropW(s.oldWindow.hwnd, L"SDVHang") && journalHas(s.env, s.oldWindow.hwnd) &&
        WaitForSingleObject(watchdog.h, 0) == WAIT_TIMEOUT, "退出后仍保留旧条目和看门狗");
    if (s.restoredOld()) expect(watchdog.gone(4500), "看门狗恢复后退出");
    seen.expectUnchanged("自启动前至看门狗恢复结束，新窗口始终原样");
}

// A damaged journal may have lost a window nobody can find any more, so hiding waits for the user's confirmation.
void caseStartupDamaged() {
    StartupScene s;
    if (!s.prepare(L"EC-8_startup_h")) return;
    const bool damaged = damageEntry(s.env.journal, 0);
    const auto rr = sdw::readJournalFile(s.env.journal);
    if (!expect(damaged && rr.status == sdw::JournalStatus::Damaged && rr.entries.empty(), "日志损坏，没有可信条目",
            fmtS("状态=%d 条数=%zu", static_cast<int>(rr.status), rr.entries.size()))) return;
    if (!expect(s.restarted.start(testExe(), s.restartEnv, kGateArgs + allowArgs({ &s.newWindow })), "损坏日志下仍能启动")) return;
    expectQuery(s.restarted, 4, 1, "看门狗就绪");
    expectQuery(s.restarted, 6, 1, "日志损坏后进入暂停");
    expectMsg(s.restarted.mainWnd(), WM_APP + 12, 0, 0, 7000, 0, "未确认时请求隐藏，被拒绝");
    expectSame(s.newWindow.base, "未确认时新窗口原样");
    expect(!journalHas(s.env, s.newWindow.hwnd), "未确认时新窗口不在日志里");
    expect(sendMsg(s.restarted.mainWnd(), WM_COMMAND, 1002, 0, 3000), "用户确认（托盘菜单的恢复台前调度）");
    expectQuery(s.restarted, 6, 0, "确认后解除暂停");
    expect(waitUntil(3000, [&] { return hiddenLt(s.newWindow.hwnd) && journalHas(s.env, s.newWindow.hwnd); }), "确认后能隐藏");
    expectClose(s.restarted, "主程序正常退出");
    expectSame(s.newWindow.base, "退出后新窗口恢复");
}

// Damage and an unrestored window together: confirming the pause must not lift the startup gate.
void caseStartupDamagedHung() {
    StartupScene s;
    Helper second;
    std::string why;
    const auto frozen = freezeScene(L"EC-8_startup_i", true,
        [&] { return s.oldWindow.launch(L"normal") && second.launch(L"normal", 2); },
        [&] { return allowArgs({ &s.oldWindow, &second }); },
        [&] { return hiddenLt(s.oldWindow.hwnd) && hiddenLt(second.hwnd); }, s.first, s.env, why);
    if (!expect(frozen == KillResult::Frozen, "制造两条启动残留", why)) return;
    s.restartEnv = s.env;
    s.restartEnv.log += L".restart.log";
    s.restartEnv.wdlog += L".restart.log";
    const bool damaged = damageEntry(s.env.journal, 1);
    const auto rr = sdw::readJournalFile(s.env.journal);
    if (!expect(damaged && rr.status == sdw::JournalStatus::Damaged && rr.entries.size() == 1, "日志损坏，恰好一条可信",
            fmtS("状态=%d 条数=%zu", static_cast<int>(rr.status), rr.entries.size()))) return;
    const HWND trusted = reinterpret_cast<HWND>(static_cast<uintptr_t>(rr.entries[0].hwnd));
    Helper& old = (trusted == s.oldWindow.hwnd) ? s.oldWindow : second;
    if (!expect(s.newWindow.launch(L"normal", 1), "启动新窗口")) return;
    if (!expect(old.hang(10500), "可信条目的窗口卡死")) return;
    const auto oldPending = [&] { return GetPropW(old.hwnd, L"SDVHang") != nullptr; };
    WindowSampling seen(s.newWindow.base, oldPending);
    if (!expect(s.restarted.start(testExe(), s.restartEnv, kGateArgs + allowArgs({ &s.newWindow })), "带残留和损坏仍能启动")) return;
    expectQuery(s.restarted, 4, 1, "看门狗就绪");
    expectQuery(s.restarted, 6, 1, "日志损坏后进入暂停");
    expect(sendMsg(s.restarted.mainWnd(), WM_COMMAND, 1002, 0, 3000), "残留未解决时用户确认");
    expectQuery(s.restarted, 6, 0, "确认后解除暂停");
    expectMsg(s.restarted.mainWnd(), WM_APP + 12, 0, 0, 7000, 0, "确认暂停不能绕过启动禁止");
    const std::string diff = diffText(s.newWindow.base);
    expect(oldPending() && diff.empty() && !journalHas(s.env, s.newWindow.hwnd), "残留仍卡死，新窗口原样", diff);
    expect(waitUntil(14000, [&] { return sameAs(old.base) && !journalHas(s.env, old.hwnd); }), "可信条目的窗口恢复，条目已清除");
    expectQuery(s.restarted, 6, 0, "后续重试没有再次暂停");
    s.expectNewHidden();
    seen.expectUnchanged("残留卡死期间，新窗口始终原样");
    expectClose(s.restarted, "主程序正常退出");
    expectSame(s.newWindow.base, "退出后新窗口恢复");
}

// The damaged file cannot be replaced for a while, so every retry sees it again: the confirmation must survive that.
void caseStartupDamagedStuck() {
    StartupScene s;
    if (!s.prepare(L"EC-8_startup_j")) return;
    if (!expect(damageEntry(s.env.journal, 0), "日志损坏")) return;
    const HANDLE held = CreateFileW(s.env.journal.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (!expect(held != INVALID_HANDLE_VALUE, "占住损坏的日志，使其不能被替换")) return;
    if (!expect(s.restarted.start(testExe(), s.restartEnv, kGateArgs + allowArgs({ &s.newWindow })), "损坏且被占用的日志下仍能启动")) {
        CloseHandle(held);
        return;
    }
    expectQuery(s.restarted, 6, 1, "日志损坏后进入暂停");
    expect(sendMsg(s.restarted.mainWnd(), WM_COMMAND, 1002, 0, 3000), "用户确认");
    expectQuery(s.restarted, 6, 0, "确认后解除暂停");
    const double t0 = nowMs();
    const bool rePaused = waitUntil(5000, [&] { return s.restarted.query(6) == 1; }, 50); // Retries run every 2 s.
    expect(!rePaused, "日志仍损坏时的重试没有撤销用户的确认", fmtS("观察 %.0f ms", nowMs() - t0));
    expectMsg(s.restarted.mainWnd(), WM_APP + 12, 0, 0, 7000, 0, "日志写不进去时请求隐藏，被拒绝");
    expectSame(s.newWindow.base, "日志写不进去时新窗口原样");
    expect(corruptArchives(s.env) == 0, "换不掉损坏的日志时，重试没有堆积归档文件", fmtS("归档 %d 个", corruptArchives(s.env)));
    CloseHandle(held);
    s.expectNewHidden();
    expect(corruptArchives(s.env) == 1, "换掉损坏的日志时，归档恰好一份", fmtS("归档 %d 个", corruptArchives(s.env)));
    expect(journalHas(s.env, s.newWindow.hwnd), "新窗口在日志里");
    expectClose(s.restarted, "主程序正常退出");
    expectSame(s.newWindow.base, "退出后新窗口恢复");
}

void caseB2() {
    Helper a, b;
    App app;
    const Env env = makeEnv(L"EC-8_B2");
    if (!expect(a.launch(L"normal", 0) && b.launch(L"normal", 1), "启动两个 helper")) return;
    ShowWindow(b.hwnd, SW_HIDE);
    if (!expect(app.start(testExe(), env, kGateArgs + allowArgs({ &a, &b })), "无残留启动")) return;
    if (!expect(hiddenLt(a.hwnd) && !IsWindowVisible(b.hwnd) && !journalHas(env, b.hwnd), "启动时仅收纳旧窗口")) return;
    if (!expect(a.hang(10500), "旧窗口卡死")) return;
    if (!expectMsg(app.mainWnd(), WM_APP + 14, 1, 0, 5000, 0, "运行时恢复失败") ||
        !expectQuery(app, 7, 1, "运行时留下一个恢复失败条目")) return;
    ShowWindow(b.hwnd, SW_SHOWNOACTIVATE);
    if (!expect(waitUntil(3000, [&] { return app.query(1) == 2; }), "新窗口进入跟踪")) return;
    expect(sendMsg(app.mainWnd(), WM_APP + 12, 0, 0, 4000), "请求收纳新窗口");
    expect(hiddenLt(b.hwnd) && GetPropW(a.hwnd, L"SDVHang") && !sameAs(a.base),
        "新窗口被隐藏，且旧窗口仍卡死、未恢复");
    const auto aRecord = journalEntryProblem(env, 2, a.hwnd, a.base, Kind::Normal);
    const auto bRecord = journalEntryProblem(env, 2, b.hwnd, b.base, Kind::Normal);
    expect(aRecord.empty(), "旧条目不被覆盖，且身份与恢复数据正确", aRecord);
    expect(bRecord.empty(), "新条目存在，且身份与恢复数据正确", bRecord);
    expect(waitUntil(13000, [&] { return !GetPropW(a.hwnd, L"SDVHang"); }), "旧窗口结束卡死");
    expectClose(app, "正常退出，恢复两个窗口");
    const auto restored = waitRestored({ { a.hwnd, a.base }, { b.hwnd, b.base } }, &env.journal, nowMs(), 3000);
    expect(restored.ok, "两个窗口最终恢复，且日志清空", restored.detail);
}


void caseB5() {
    Helper a, b;
    App app;
    const Env env = makeEnv(L"EC-8_B5");
    if (!expect(a.launch(L"normal", 0) && b.launch(L"lwa", 1), "启动 helper")) return;
    if (!expect(app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &a, &b })), "主程序就绪")) return;
    const auto bothHidden = [&] { return hiddenLt(a.hwnd) && isHidden(Kind::Lwa, b.hwnd); };
    if (!expect(waitUntil(3000, bothHidden), "两个窗口已隐藏")) return;
    const std::vector<Target> ts{ { a.hwnd, a.base }, { b.hwnd, b.base } };

    Env env2 = env;
    env2.log = env.log + L".rescue.log";
    const double t0 = nowMs();
    const long long rc = runToEnd(testExe(), env2, L"--rescue");
    expect(rc == 0, "另起的 --rescue 退出码 0", fmtS("exit=%lld", rc));
    RestoreWait rw = waitRestored(ts, nullptr, t0, 4000);
    expect(rw.ok, "主进程运行中 --rescue 恢复窗口", rw.ok ? fmtS("%.0f ms", rw.ms) : rw.detail);
    expect(waitUntil(2000, [&] { return app.query(6) == 1; }), "主进程收到救援事件后暂停");
    expect(waitUntil(2000, [&] { return !fileExists(env.journal); }), "日志已清空");

    // Resume staging (tray menu command 1002 = pause/resume; end-session cancel as fallback) and hide again.
    HWND m = app.mainWnd();
    sendMsg(m, WM_COMMAND, 1002, 0, 5000);
    const auto canHideAgain = [&] { return app.query(4) == 1 && app.query(6) == 0; };
    if (!waitUntil(3000, canHideAgain)) sendMsg(m, WM_ENDSESSION, FALSE, 0, 5000);
    const bool resumed = waitUntil(5000, canHideAgain);
    if (!expect(resumed, "取消暂停：看门狗就绪(4)=1 且未暂停(6)=0")) return;
    bool hidAgain = false;
    int sends = 0;
    for (; sends < 5 && !hidAgain; ++sends) {
        sendMsg(m, WM_APP + 12, 0, 0, 8000);
        hidAgain = waitUntil(1500, bothHidden);
    }
    if (!expect(hidAgain, "救援之后主进程能再次隐藏", fmtS("WM_APP+12 发送 %d 次", sends))) return;
    sleepMs(300);
    expect(journalHas(env, a.hwnd) && journalHas(env, b.hwnd), "再次隐藏的窗口在日志里（没有被先前的救援清掉）");
    const double t1 = nowMs();
    app.kill();
    rw = waitRestored(ts, &env.journal, t1, 2000);
    expect(rw.ok, "此时强杀主进程，看门狗仍能恢复", rw.ok ? fmtS("%.0f ms", rw.ms) : rw.detail);
}

void caseB6() {
    Helper a;
    App app;
    const Env env = makeEnv(L"EC-8_B6");
    if (!expect(a.launch(L"normal", 0), "启动 helper")) return;
    if (!expect(app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &a })), "主程序就绪")) return;
    if (!expect(waitUntil(3000, [&] { return hiddenLt(a.hwnd); }), "窗口已隐藏")) return;
    const bool placeholderReady = ensureForeground();
    const HWND previousForeground = GetForegroundWindow();
    if (!previousForeground || previousForeground == a.hwnd) {
        unverified("B6", "无法确认切换前是另一个前台窗口", true);
        expectClose(app, "正常退出");
        return;
    }
    const bool requested = placeholderReady && PostMessageW(g_fg->hwnd, kHelperSetFg, 0, reinterpret_cast<LPARAM>(a.hwnd));
    if (!requested || !waitUntil(500, [&] { return GetForegroundWindow() == a.hwnd; }, 5)) {
        logf("  使用窗口切换路径，仍须观察到目标成为前台\n");
        SwitchToThisWindow(a.hwnd, TRUE);
        if (!waitUntil(500, [&] { return GetForegroundWindow() == a.hwnd; }, 5)) {
            unverified("B6", "无法把已隐藏的窗口切到前台", true);
            expectClose(app, "正常退出");
            return;
        }
    }
    const double t0 = nowMs(); // the window is in the foreground from here on
    const RestoreWait rw = waitRestored({ { a.hwnd, a.base } }, nullptr, t0, 1000);
    expect(rw.ok, "切到已隐藏窗口后 1 秒内恢复", rw.ok ? fmtS("%.0f ms", rw.ms) : rw.detail);
    sleepMs(400);
    expect(!hiddenLt(a.hwnd), "恢复后没有马上再被隐藏");
    returnForegroundToPlaceholder(a.hwnd);
    expectClose(app, "正常退出");
    expectSame(a.base, "退出后窗口恢复");
}

void runB7(Kind hungKind) {
    const DWORD kHang = 5000;
    Helper hung, normal;
    App app;
    const Env env = makeEnv(std::wstring(L"EC-8_B7_") + kindMode(hungKind));
    const std::string label = std::string("B7(卡死=") + kindName(hungKind) + ")";
    if (!expect(hung.launch(kindMode(hungKind), 0) && normal.launch(L"normal", 1), label + " 启动 helper")) return;
    if (!expect(app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &hung, &normal })), label + " 主程序就绪")) return;
    if (!expect(waitUntil(3000, [&] { return isHidden(hungKind, hung.hwnd) && hiddenLt(normal.hwnd); }), label + " 两个窗口已隐藏")) return;
    const double tHang = nowMs();
    if (!expect(hung.hang(kHang), label + " 窗口进入卡死")) return;
    const double t0 = nowMs();
    TerminateProcess(app.h, 9);
    const RestoreWait n = waitRestored({ { normal.hwnd, normal.base } }, nullptr, t0, 2000);
    expect(n.ok, label + " 正常窗口 2 秒内恢复（不被卡死窗口拖住）", n.ok ? fmtS("%.0f ms", n.ms) : n.detail);
    const bool hangMarker = GetPropW(hung.hwnd, L"SDVHang") != nullptr;
    const bool answers = sendMsg(hung.hwnd, WM_NULL, 0, 0, 200); // a sleeping window thread cannot answer
    const bool inTime = nowMs() < tHang + kHang;
    expect(hangMarker && !answers && inTime, label + " 正常窗口恢复时另一窗口确实仍在卡死（不应答消息）",
        fmtS("标记=%d 应答=%d 仍在卡死时段=%d", hangMarker, answers, inTime));
    const RestoreWait r = waitRestored({ { hung.hwnd, hung.base } }, nullptr, nowMs(), (tHang + kHang + 3000.0) - nowMs());
    expect(r.ok, label + " 卡死窗口恢复响应后 3 秒内由看门狗重试恢复", r.ok ? fmtS("卡死开始后 %.0f ms", nowMs() - tHang) : r.detail);
    expect(waitUntil(3000, [&] { return !fileExists(env.journal); }), label + " 日志最终清空");
    if (hungKind == Kind::Ulw) expect(!ulwViolated(hung.hwnd), label + " ULW 没有被调用 SetLayeredWindowAttributes");
}

void caseB7() {
    runB7(Kind::Normal);
    runB7(Kind::Ulw);
}

void caseB8NoWatchdog() {
    Helper a;
    if (!expect(a.launch(L"normal", 0), "启动 helper")) return;
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / (L"sdv_b8_" + std::to_wstring(GetCurrentProcessId()));
    fs::create_directories(dir, ec);
    const fs::path exe = dir / L"StageDeckTest.exe";
    fs::copy_file(testExe(), exe, fs::copy_options::overwrite_existing, ec);
    if (expect(!ec && fs::exists(exe) && !fs::exists(dir / L"StageDeckWatchdogTest.exe"), "单独复制 StageDeckTest.exe（没有看门狗）")) {
        App app;
        const Env env = makeEnv(L"EC-8_B8_missing");
        bool everHidden = false;
        if (expect(app.start(exe.wstring(), env, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &a }), 0), "启动")) {
            DWORD code = 0;
            const bool done = waitUntil(12000, [&] {
                if (!sameAs(a.base)) everHidden = true;
                return WaitForSingleObject(app.h, 0) == WAIT_OBJECT_0;
            }, 2);
            GetExitCodeProcess(app.h, &code);
            expect(done && code == 6, "看门狗缺失时退出码 6", fmtS("done=%d exit=%lu", done, code));
            const std::string da = diffText(a.base);
            expect(!everHidden && da.empty(), "没有窗口被隐藏", da);
            expect(!fileExists(env.journal), "没有留下日志");
        }
    }
    fs::remove_all(dir, ec);
}

void caseB8Budget() {
    Helper a;
    App app;
    const Env env = makeEnv(L"EC-8_B8_budget");
    if (!expect(a.launch(L"normal", 0), "启动 helper")) return;
    if (!expect(app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &a })), "主程序就绪")) return;
    if (!expect(waitUntil(3000, [&] { return hiddenLt(a.hwnd); }), "窗口已隐藏")) return;
    int respawns = 0;
    bool paused = false;
    const double t0 = nowMs();
    for (int kill = 1; kill <= 8 && !paused; ++kill) {
        const DWORD old = app.wdPid();
        ProcHandle wd;
        if (!wd.open(old)) {
            expect(false, "第 " + std::to_string(kill) + " 次杀之前找不到看门狗");
            return;
        }
        TerminateProcess(wd.h, 9);
        wd.gone(2000);
        const bool changed = waitUntil(7000, [&] {
            if (app.query(6) == 1) return true;
            const DWORD p = app.wdPid();
            return p != 0 && p != old && app.query(4) == 1;
        }, 25);
        if (!changed) { expect(false, fmtS("第 %d 次杀后既没有新看门狗也没有暂停", kill)); return; }
        if (app.query(6) == 1) paused = true;
        else ++respawns;
    }
    const double spent = nowMs() - t0;
    expect(paused, "60 秒内连杀超过预算后主程序暂停", fmtS("重启 %d 次后暂停，用时 %.1f s", respawns, spent / 1000.0));
    expect(respawns == 5, "预算为 60 秒 5 次重启", fmtS("观察到重启 %d 次", respawns));
    const RestoreWait rw = waitRestored({ { a.hwnd, a.base } }, &env.journal, nowMs(), 3000);
    expect(rw.ok, "超出预算后全部恢复", rw.detail);
    expect(app.query(2) == 0 && app.alive(), "隐藏数 0，主程序仍在");
    expectClose(app, "正常退出");
}

void caseB9() {
    // The pre-fix stop event name (tag only). Left signalled for the whole case: a watchdog that still listened to it would
    // leave at once after every start.
    const Env probe = makeEnv(L"EC-8_B9");
    const std::wstring oldName = sdw::buildSessionObjectName(L"WatchdogStop", probe.tag);
    HANDLE oldStop = CreateEventW(nullptr, TRUE, TRUE, oldName.c_str());
    if (!expect(oldStop != nullptr, "创建并置位旧名字的停止事件", u8(oldName))) return;
    SetEvent(oldStop);
    struct Closer {
        HANDLE h;
        ~Closer() { CloseHandle(h); }
    } closer{ oldStop };
    int ok = 0;
    for (int i = 1; i <= 5; ++i) {
        Helper a;
        App app;
        const Env env = probe; // same tag and journal every time: leftovers of one run must not affect the next
        std::vector<std::string> bad;
        do {
            if (!a.launch(L"normal", i)) { bad.push_back("helper 启动失败"); break; }
            if (!app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &a }))) { bad.push_back("未就绪"); break; }
            if (app.query(4) != 1) bad.push_back("看门狗未就绪");
            if (!waitUntil(3000, [&] { return hiddenLt(a.hwnd); })) bad.push_back("没有隐藏");
            ProcHandle wd;
            if (!wd.open(app.wdPid())) bad.push_back("找不到看门狗进程");
            sleepMs(2000);
            if (!wd.h || WaitForSingleObject(wd.h, 0) != WAIT_TIMEOUT || app.query(4) != 1) bad.push_back("看门狗没有持续存活 2 秒");
            if (WaitForSingleObject(oldStop, 0) != WAIT_OBJECT_0) bad.push_back("对照失败：旧名字的事件不再处于置位状态");
            DWORD code = 0;
            const bool closed = app.closeGraceful(code);
            if (!closed || code != 0) bad.push_back(fmtS("退出码 %lu", code));
            if (wd.h && !wd.gone(4000)) bad.push_back("看门狗没有随主程序退出");
            const RestoreWait rw = waitRestored({ { a.hwnd, a.base } }, &env.journal, nowMs(), 2000);
            if (!rw.ok) bad.push_back(rw.detail);
        } while (false);
        if (bad.empty()) ++ok;
        expect(bad.empty(), fmtS("B9 第 %d 次启动/退出（旧停止事件全程置位）", i), join(bad));
    }
    expect(ok == 5, "B9 合计", fmtS("%d/5", ok));
}

// A watchdog that is still retrying a window that cannot be restored must hand over to the one of a new main process.
void caseB9Takeover() {
    constexpr DWORD kHang = 18000;
    Helper stuck, other;
    App app1, app2;
    const Env env = makeEnv(L"EC-8_B9t");
    const bool up = stuck.launch(L"normal", 0) && other.launch(L"normal", 1);
    if (!expect(up, "启动两个 helper")) return;
    const bool ready1 = app1.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &stuck }));
    if (!expect(ready1, "第一个主程序就绪")) return;
    const bool hid = waitUntil(3000, [&] { return hiddenLt(stuck.hwnd); });
    if (!expect(hid, "窗口已隐藏")) return;
    const DWORD oldPid = app1.wdPid();
    ProcHandle oldWd;
    const bool opened = oldWd.open(oldPid);
    if (!expect(opened, "找到旧看门狗")) return;
    const double tHang = nowMs();
    const bool hung = stuck.hang(kHang);
    if (!expect(hung, "窗口进入卡死（使恢复得到 FailedLive）")) return;
    TerminateProcess(app1.h, 9);
    sleepMs(2500);
    const bool oldAlive = WaitForSingleObject(oldWd.h, 0) == WAIT_TIMEOUT;
    const bool stillStuck = GetPropW(stuck.hwnd, L"SDVHang") != nullptr;
    const bool entryKept = journalHas(env, stuck.hwnd);
    if (!expect(oldAlive && stillStuck && entryKept, "旧看门狗仍在重试，条目保留", fmtS("旧看门狗存活=%d 仍卡死=%d 条目=%d", oldAlive, stillStuck, entryKept)))
        return;

    Env env2 = env;
    env2.log = env.log + L".second.log";
    env2.wdlog = env.wdlog + L".second.log";
    const bool ready2 = app2.start(testExe(), env2, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &other }), 15000);
    if (!expect(ready2, "新主程序就绪（看门狗接手成功）")) return;
    const bool inTime = nowMs() < tHang + kHang;
    const bool fresh = waitUntil(3000, [&] {
        const DWORD p = app2.wdPid();
        return p != 0 && p != oldPid && app2.query(4) == 1;
    }, 25);
    expect(fresh, "新看门狗就绪且不是旧进程");
    const bool oldGone = oldWd.gone(5000);
    expect(oldGone, "旧看门狗让位退出");
    expect(inTime, "接手发生时窗口仍在卡死（检验有效）");
    const bool unhung = waitUntil(kHang + 3000.0, [&] { return GetPropW(stuck.hwnd, L"SDVHang") == nullptr; }, 50);
    expect(unhung, "卡死结束");
    const bool otherHidden = waitUntil(3000, [&] { return hiddenLt(other.hwnd); });
    expect(otherHidden, "残留可恢复后，新主程序能正常隐藏自己的窗口");
    expectClose(app2, "新主程序正常退出", 15000);
    const RestoreWait rw = waitRestored({ { stuck.hwnd, stuck.base }, { other.hwnd, other.base } }, &env.journal, nowMs(), 5000);
    expect(rw.ok, "两个窗口最终都恢复且日志清空", rw.detail);
}

void caseOwned() {
    Helper a;
    const Env env = makeEnv(L"EC-8_owned");
    App app;
    if (!expect(a.launch(L"owned", 0) && a.owned, "启动主窗口 + owned 对话框")) return;
    if (!expect(app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &a })), "主程序就绪")) return;
    const std::vector<Target> ts{ { a.hwnd, a.base }, { a.owned, a.ownedBase } };
    if (!expect(waitUntil(3000, [&] { return hiddenLt(a.hwnd) && hiddenLt(a.owned); }), "主窗口与对话框都被隐藏")) return;
    const auto rr = sdw::readJournalFile(env.journal);
    expect(rr.entries.size() == 2 && journalHas(env, a.hwnd) && journalHas(env, a.owned), "各有一条日志", fmtS("条数=%zu", rr.entries.size()));
    const double t0 = nowMs();
    app.kill();
    RestoreWait rw = waitRestored(ts, &env.journal, t0, 2000);
    expect(rw.ok, "强杀主进程后主窗口与对话框一并恢复", rw.ok ? fmtS("%.0f ms", rw.ms) : rw.detail);

    Helper b;
    App app2;
    const Env env2 = makeEnv(L"EC-8_owned2");
    if (!expect(b.launch(L"owned", 2) && b.owned, "第二组主窗口 + 对话框")) return;
    if (!expect(app2.start(testExe(), env2, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &b })), "主程序就绪")) return;
    if (!expect(waitUntil(3000, [&] { return hiddenLt(b.hwnd) && hiddenLt(b.owned); }), "都被隐藏")) return;
    expectClose(app2, "正常退出");
    rw = waitRestored({ { b.hwnd, b.base }, { b.owned, b.ownedBase } }, &env2.journal, nowMs(), 2000);
    expect(rw.ok, "正常退出后一并恢复", rw.detail);
}

// ===========================================================================================================
// REL: the release executable (rules 1, 2, 7)
// ===========================================================================================================
void caseRelease() {
    Helper a;
    if (!expect(a.launch(L"normal", 0), "启动 helper")) return;
    const std::wstring allow = allowArgs({ &a });
    int n = 0;
    const auto run = [&](const std::wstring& exe, const std::wstring& args, long long want, const char* name) {
        const Env env = makeEnv(L"REL_" + std::to_wstring(++n));
        const long long c = runToEnd(exe, env, args);
        expect(c == want, name, fmtS("exit=%lld 期望=%lld", c, want));
        const std::string da = diffText(a.base);
        const bool journalLeft = fileExists(env.journal);
        expect(da.empty() && !journalLeft, std::string(name) + "：窗口未变且无日志", da + (journalLeft ? " 日志存在" : ""));
    };
    // Rule 7: test switches do not exist in the release build.
    run(relExe(), L"--crash-point after_journal", 64, "正式版拒绝 --crash-point");
    run(relExe(), L"--enable-hide --hide-all-allowed" + allow, 64, "正式版拒绝 --hide-all-allowed");
    run(relExe(), L"--test-shift-px 1", 64, "正式版拒绝 --test-shift-px");
    run(relExe(), L"--test-hang-after-hide-ms 1", 64, "正式版拒绝 --test-hang-after-hide-ms");
    run(relExe(), L"--no-such-option", 64, "正式版拒绝未知参数");
    run(testExe(), L"--no-such-option", 64, "测试版拒绝未知参数");
    run(relExe(), L"--enable-hide --no-watchdog" + allow, 64, "正式版拒绝 --no-watchdog 与 --enable-hide 同用");
    // Rule 2: hiding needs an allow list.
    run(relExe(), L"--enable-hide --run-ms 800", 4, "正式版 --enable-hide 无白名单退出码 4");
    run(relExe(), L"--enable-hide --real-windows --run-ms 800", 4, "正式版 --real-windows 无句柄退出码 4");
    run(testExe(), L"--enable-hide --run-ms 800", 4, "测试版 --enable-hide 无白名单退出码 4");

    // Rule 1: dry-run with a leftover journal changes nothing and exits 3; --recover restores.
    Helper b;
    App app;
    Env env;
    std::string why;
    const KillResult kr = freezeScene(L"REL_residual", true, [&] { return b.launch(L"normal", 1); }, [&] { return allowArgs({ &b }); },
        [&] { return hiddenLt(b.hwnd); }, app, env, why);
    if (kr == KillResult::Raced) { unverified("REL 残留日志", "造不出残留日志: " + why); return; }
    if (!expect(kr == KillResult::Frozen, "造出残留日志", why)) return;
    const std::string journalBefore = readFileShared(env.journal);
    const WinSnap hiddenSnap = snapOf(b.hwnd);
    Env e2 = env;
    e2.log = env.log + L".dry.log";
    const long long c = runToEnd(relExe(), e2, L"--dry-run --run-ms 3000 --no-tray --no-hotkey");
    expect(c == 3, "正式版 dry-run 有残留日志退出码 3", fmtS("exit=%lld", c));
    const std::string changed = join(diffFields(hiddenSnap, snapOf(b.hwnd)));
    const bool stillHidden = hiddenLt(b.hwnd);
    expect(changed.empty() && stillHidden, "dry-run 没有改动窗口", changed);
    const std::string journalNow = readFileShared(env.journal);
    expect(journalNow == journalBefore && !journalBefore.empty(), "dry-run 没有改动日志");
    Env e3 = env;
    e3.log = env.log + L".recover.log";
    const long long r = runToEnd(relExe(), e3, L"--recover");
    expect(r == 0, "正式版 --recover 退出码 0", fmtS("exit=%lld", r));
    const RestoreWait rw = waitRestored({ { b.hwnd, b.base } }, &env.journal, nowMs(), 2000);
    expect(rw.ok, "--recover 恢复残留窗口并删除日志", rw.detail);
}

// ===========================================================================================================
// EC-9: release build hardening and --recover edge cases
// ===========================================================================================================
void caseReleaseMessages() {
    Helper a;
    const bool up = a.launch(L"normal", 0);
    if (!expect(up, "启动 helper")) return;
    App app;
    const Env env = makeEnv(L"EC-9_msg");
    logf("  将运行 StageDeck.exe --dry-run（只追踪），再向它的主窗口发送测试消息 WM_APP+12~15\n");
    const bool ready = app.start(relExe(), env, L"--dry-run --no-tray --no-hotkey --run-ms 15000");
    if (!expect(ready, "正式版 dry-run 就绪")) return;
    HWND m = app.mainWnd();
    if (!expect(m != nullptr, "找到正式版主窗口")) return;
    std::vector<std::string> bad;
    const auto probe = [&](UINT offset, WPARAM wp) {
        DWORD_PTR r = 77;
        const bool sent = sendMsg(m, WM_APP + offset, wp, 0, 3000, &r);
        if (!sent || r != 0) bad.push_back(fmtS("WM_APP+%u(%llu): 送达=%d 返回=%llu", offset, static_cast<unsigned long long>(wp), sent,
            static_cast<unsigned long long>(r)));
    };
    probe(12, 0);
    probe(13, 0);
    probe(14, 3);
    for (WPARAM key = 1; key <= 7; ++key) probe(15, key);
    sleepMs(700);
    expect(bad.empty(), "WM_APP+12~15 全部返回 0", join(bad));
    expectSame(a.base, "窗口无变化");
    const bool noJournal = !fileExists(env.journal);
    const bool alive = app.alive();
    expect(noJournal && alive, "没有日志，主程序仍在", fmtS("日志=%d 存活=%d", !noJournal, alive));
    expectClose(app, "正常退出");
}

void caseReleaseDryRunWins() {
    Helper a;
    const bool up = a.launch(L"normal", 0);
    if (!expect(up, "启动 helper")) return;
    const wchar_t* const orders[] = { L"--dry-run --enable-hide", L"--enable-hide --dry-run" };
    int n = 0;
    for (const auto* order : orders) {
        App app;
        const Env env = makeEnv(L"EC-9_both" + std::to_wstring(++n));
        const std::wstring args = std::wstring(order) + L" --no-tray --no-hotkey --run-ms 1500" + allowArgs({ &a });
        logf("  将运行 StageDeck.exe %s\n", u8(args).c_str());
        const bool started = app.start(relExe(), env, args, 0);
        if (!expect(started, "启动")) return;
        bool everChanged = false;
        const bool done = waitUntil(10000, [&] {
            everChanged = everChanged || !sameAs(a.base);
            return WaitForSingleObject(app.h, 0) == WAIT_OBJECT_0;
        }, 2);
        DWORD code = 0;
        GetExitCodeProcess(app.h, &code);
        expect(done && code == 0, u8(order) + "：dry-run 生效并正常结束", fmtS("结束=%d exit=%lu", done, code));
        const std::string da = diffText(a.base);
        expect(!everChanged && da.empty() && !fileExists(env.journal), u8(order) + "：0 修改、无日志", da);
    }
}

void caseRecoverDamaged() {
    Helper a, b;
    App app;
    Env env;
    std::string why;
    const KillResult kr = freezeScene(L"EC-9_damaged", true, [&] { return a.launch(L"normal", 0) && b.launch(L"normal", 1); },
        [&] { return allowArgs({ &a, &b }); }, [&] { return hiddenLt(a.hwnd) && hiddenLt(b.hwnd); }, app, env, why);
    if (kr == KillResult::Raced) { unverified("EC-9 损坏日志", "造不出残留日志: " + why); return; }
    if (!expect(kr == KillResult::Frozen, "造出两条残留", why)) return;

    const bool damaged = damageEntry(env.journal, 1);
    const auto rr = sdw::readJournalFile(env.journal);
    if (!expect(damaged && rr.status == sdw::JournalStatus::Damaged && rr.entries.size() == 1, "日志损坏成功，恰好一条可信",
            fmtS("状态=%d 条数=%zu", static_cast<int>(rr.status), rr.entries.size()))) return;
    const HWND good = reinterpret_cast<HWND>(static_cast<uintptr_t>(rr.entries[0].hwnd));
    const Helper& g = (good == a.hwnd) ? a : b;

    Env e2 = env;
    e2.log = env.log + L".recover.log";
    const long long rc = runToEnd(relExe(), e2, L"--recover");
    expect(rc == 20, "损坏日志 --recover 退出码 20", fmtS("exit=%lld", rc));
    const RestoreWait rw = waitRestored({ { g.hwnd, g.base } }, nullptr, nowMs(), 2000);
    expect(rw.ok, "可救的窗口已恢复", rw.detail);
    const int archives = corruptArchives(env);
    expect(archives >= 1, "损坏日志已归档", fmtS("归档文件 %d 个", archives));
    logf("  另一条记录已损坏，对应窗口无法识别，属预期；它是本测试自己的 helper，随用例结束\n");
}

void caseRecoverHung() {
    constexpr DWORD kHang = 9000;
    Helper a;
    App app;
    Env env;
    std::string why;
    const KillResult kr = freezeScene(L"EC-9_hung", true, [&] { return a.launch(L"normal", 0); }, [&] { return allowArgs({ &a }); },
        [&] { return hiddenLt(a.hwnd); }, app, env, why);
    if (kr == KillResult::Raced) { unverified("EC-9 卡死窗口 --recover", "造不出残留日志: " + why); return; }
    if (!expect(kr == KillResult::Frozen, "造出残留日志", why)) return;
    const bool hung = a.hang(kHang);
    if (!expect(hung, "窗口进入卡死")) return;
    Env e2 = env;
    e2.log = env.log + L".recover1.log";
    const long long rc1 = runToEnd(relExe(), e2, L"--recover", 8000);
    const bool stillHung = GetPropW(a.hwnd, L"SDVHang") != nullptr;
    if (!expect(stillHung, "第一次 --recover 结束时窗口仍在卡死（检验有效）")) return;
    const bool kept = journalHas(env, a.hwnd);
    expect(rc1 == 21 && kept, "卡死窗口 --recover 退出码 21 且条目保留", fmtS("exit=%lld 条目=%d", rc1, kept));
    const bool ended = waitUntil(kHang + 3000.0, [&] { return GetPropW(a.hwnd, L"SDVHang") == nullptr; }, 50);
    expect(ended, "窗口恢复响应");
    e2.log = env.log + L".recover2.log";
    const long long rc2 = runToEnd(relExe(), e2, L"--recover");
    expect(rc2 == 0, "恢复响应后再次 --recover 退出码 0", fmtS("exit=%lld", rc2));
    const RestoreWait rw = waitRestored({ { a.hwnd, a.base } }, &env.journal, nowMs(), 2000);
    expect(rw.ok, "窗口恢复且日志清空", rw.detail);
}

constexpr UINT kPendingBegin = WM_APP + 27;
constexpr UINT kPendingAction = WM_APP + 28;
constexpr UINT kPendingQuery = WM_APP + 29;

long long pendingQuery(const App& app, int key) {
    DWORD_PTR value = 0;
    return sendMsg(app.mainWnd(), kPendingQuery, static_cast<WPARAM>(key), 0, 1000, &value)
        ? static_cast<long long>(value) : -1;
}

bool registerPending(App& app, Helper& helper, bool activate) {
    DWORD_PTR value = 0;
    return sendMsg(app.mainWnd(), kPendingBegin, activate ? 1u : 0u,
        reinterpret_cast<LPARAM>(helper.hwnd), 1000, &value) && value != 0;
}

void casePendingLifecycle() {
    for (int action : { 0, 1, 2, 3, 4 }) {
        Helper a;
        App app;
        const Env env = makeEnv(L"PH4_pending_" + std::to_wstring(action));
        if (!expect(a.launch(L"normal", action), "启动待交接测试窗口")) return;
        if (!expect(app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &a })),
            "待交接主程序就绪")) return;
        if (!expect(waitUntil(3000, [&] { return hiddenLt(a.hwnd); }), "登记前确实隐藏")) return;
        const double started = nowMs();
        if (!expect(registerPending(app, a, false), "登记完整身份及一秒事务")) return;
        expect(pendingQuery(app, 1) == 1 && hiddenLt(a.hwnd) &&
            journalEntryProblem(env, 1, a.hwnd, a.base, Kind::Normal).empty(),
            "登记有效且目标仍隐藏（未激活的隔离路径）");
        if (action != 0) {
            expect(sendMsg(app.mainWnd(), kPendingAction, static_cast<WPARAM>(action), 0, 1000),
                "发起取消、完成、身份不符或失败路径");
        }
        const RestoreWait rw = waitRestored({ { a.hwnd, a.base } }, &env.journal, nowMs(), action == 0 ? 1500 : 1000);
        expect(rw.ok, "到期或异常后恢复全部原字段及日志", rw.detail);
        expect(pendingQuery(app, 1) == 0, "恢复前已经清除登记");
        const long long expectedReason = action == 0 ? 2 : (action == 2 ? 6 : action);
        const long long reason = pendingQuery(app, 2);
        expect(reason == expectedReason, "恢复原因匹配",
            fmtS("action=%d reason=%lld elapsed=%.1f ms", action, reason, nowMs() - started));
        if (action == 0) expect(nowMs() - started >= 900, "超时路径没有提前取消");
        expectClose(app, "正常退出");
    }

    // Real window close during registration must trigger IdentityCheck::Gone and clear only the closed window.
    {
        Helper a, b;
        App app;
        const Env env = makeEnv(L"PH4_pending_gone");
        if (!expect(a.launch(L"normal", 0) && b.launch(L"normal", 1), "启动待交接关闭测试窗口")) return;
        if (!expect(app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &a, &b })),
            "关闭测试主程序就绪")) return;
        if (!expect(waitUntil(3000, [&] { return hiddenLt(a.hwnd) && hiddenLt(b.hwnd); }), "关闭前两目标均隐藏")) return;
        if (!expect(registerPending(app, a, false), "登记即将关闭的目标")) return;
        if (!expect(pendingQuery(app, 1) == 1 &&
            journalEntryProblem(env, 2, a.hwnd, a.base, Kind::Normal).empty() &&
            journalEntryProblem(env, 2, b.hwnd, b.base, Kind::Normal).empty(),
            "关闭前双目标日志和登记完整")) return;
        a.close();
        expect(waitUntil(1000, [&] { return pendingQuery(app, 1) == 0; }, 5), "目标真实关闭后清除待交接登记");
        expect(pendingQuery(app, 2) == 3, "真实关闭触发身份结束原因", fmtS("reason=%lld", pendingQuery(app, 2)));
        expect(waitUntil(1000, [&] { return !journalHas(env, a.hwnd); }, 5), "已关闭目标条目从日志移除");
        expect(hiddenLt(b.hwnd) && journalHas(env, b.hwnd), "另一隐藏目标和日志不受影响");
        expectClose(app, "关闭测试主程序正常退出");
        expectSame(b.base, "退出后存活目标完整恢复");
        expect(!fileExists(env.journal), "退出后日志清空");
    }

    // Release build must ignore all Phase 4 pending-handoff test messages.
    {
        Helper a;
        App app;
        const Env env = makeEnv(L"PH4_pending_release_excl");
        if (!expect(a.launch(L"normal", 0), "启动正式版排他测试窗口")) return;
        if (!expect(app.start(relExe(), env, L"--dry-run --no-tray --no-hotkey --run-ms 15000"), "正式版 dry-run 就绪")) return;
        HWND m = app.mainWnd();
        if (!expect(m != nullptr, "找到正式版主窗口")) return;
        std::vector<std::string> bad;
        const auto probe = [&](UINT msg, WPARAM wp, LPARAM lp, const char* name) {
            DWORD_PTR r = 77;
            const bool sent = sendMsg(m, msg, wp, lp, 3000, &r);
            if (!sent || r != 0) {
                bad.push_back(fmtS("%s(%llu): sent=%d ret=%llu", name, static_cast<unsigned long long>(wp), sent,
                    static_cast<unsigned long long>(r)));
            }
        };
        probe(kPendingBegin, 0, reinterpret_cast<LPARAM>(a.hwnd), "WM_APP+27");
        probe(kPendingBegin, 1, reinterpret_cast<LPARAM>(a.hwnd), "WM_APP+27");
        for (WPARAM wp = 1; wp <= 4; ++wp) probe(kPendingAction, wp, 0, "WM_APP+28");
        for (WPARAM wp = 1; wp <= 4; ++wp) probe(kPendingQuery, wp, 0, "WM_APP+29");
        expect(bad.empty(), "正式版不响应 WM_APP+27~29", join(bad));
        expectSame(a.base, "正式版测试消息未改动窗口");
        expect(!fileExists(env.journal) && app.alive(), "正式版无日志且存活");
        expectClose(app, "正式版正常退出");
    }
}

void casePendingKill() {
    const Kind kinds[] = { Kind::Normal, Kind::Maximized, Kind::Lwa, Kind::Ulw };
    for (int round = 0; round < 4; ++round) {
        Helper a;
        App app;
        const Kind kind = kinds[round];
        const Env env = makeEnv(L"PH4_kill_" + std::to_wstring(round));
        if (!expect(a.launch(kindMode(kind), round), "启动事务中强杀测试窗口", kindName(kind))) return;
        if (!expect(app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &a })),
            "强杀测试主程序就绪")) return;
        if (!expect(waitUntil(3000, [&] { return isHidden(kind, a.hwnd); }), "登记前确实隐藏", kindName(kind))) return;
        if (!expect(registerPending(app, a, false), "强杀前登记有效（未激活的隔离路径）", kindName(kind))) return;
        if (!expect(pendingQuery(app, 1) == 1 && isHidden(kind, a.hwnd) && app.query(4) == 1 &&
            journalEntryProblem(env, 1, a.hwnd, a.base, kind).empty(), "杀前身份、隐藏、日志和看门狗均满足", kindName(kind))) return;
        ProcHandle wd;
        const DWORD watchdogPid = app.wdPid();
        wd.open(watchdogPid);
        if (!expect(watchdogPid != 0 && wd.h != nullptr, "杀前确认独立看门狗进程句柄")) return;
        const double started = nowMs();
        app.kill();
        const RestoreWait rw = waitRestored({ { a.hwnd, a.base } }, &env.journal, started, 2000);
        expect(rw.ok, "登记期间强杀由看门狗两秒内恢复全部字段",
            rw.ok ? fmtS("%s %.1f ms", kindName(kind), rw.ms) : fmtS("%s %s", kindName(kind), rw.detail.c_str()));
        if (kind == Kind::Ulw) expect(!ulwViolated(a.hwnd), "ULW未调用SetLayeredWindowAttributes");
        expect(wd.gone(4000), "看门狗恢复后退出");
        expect(waitRecord(env.wdlog, kLabelWatchdog, 1500), "看门狗原始日志确认恢复记录");
    }
}

// The foreground holder is a helper owned by this verifier. This grants only the
// test app permission; no injected input or product AttachThreadInput is used.
bool activatePending(App& app, Helper& target, double* registeredAtOut = nullptr) {
    if (!ensureForeground()) {
        unverified("PH4 foreground", "测试前台窗口拿不到前台权限");
        return false;
    }
    DWORD_PTR granted = 0;
    if (!sendMsg(g_fg->hwnd, kHelperGrantFg, app.pid, 0, 1000, &granted) || granted == 0) {
        unverified("PH4 foreground", "测试自己的前台窗口无法授权目标进程");
        return false;
    }
    if (registeredAtOut) *registeredAtOut = nowMs();
    const bool ok = registerPending(app, target, true);
    const auto diag = [&] {
        return fmtS("fg=0x%llX target=0x%llX active=%lld reason=%lld observed=%lld confirmed=%lld grant=%llu fgHolder=0x%llX fgPid=%lu appPid=%lu",
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(GetForegroundWindow())),
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(target.hwnd)),
            pendingQuery(app, 1), pendingQuery(app, 2), pendingQuery(app, 3), pendingQuery(app, 4),
            static_cast<unsigned long long>(granted),
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_fg ? g_fg->hwnd : nullptr)),
            g_fg ? g_fg->pid : 0ul, app.pid);
    };
    if (!expect(ok, "同一次处理登记并请求设为前台", diag())) return false;
    waitUntil(300, [&] {
        return pendingQuery(app, 1) == 0 ||
            (pendingQuery(app, 4) == 1 && pendingQuery(app, 3) == 1 && GetForegroundWindow() == target.hwnd);
    }, 2);
    if (!expect(pendingQuery(app, 4) == 1, "两段前台确认已完成", diag())) return false;
    if (!expect(GetForegroundWindow() == target.hwnd, "系统当前前台确实是登记目标", diag())) return false;
    return expect(pendingQuery(app, 3) == 1, "登记目标的原始前台事件确认一次", diag());
}

void casePendingForeground() {
    for (int action : { 0, 1, 2, 3, 4, 5, 6 }) {
        Helper a, other;
        FgReturnGuard fgGuard{ &a.hwnd, &other.hwnd };
        App app;
        const Env env = makeEnv(L"PH4_foreground_" + std::to_wstring(action));
        if (!expect(a.launch(L"normal", 0) && other.launch(L"normal", 1), "启动两个自有测试窗口")) return;
        if (!ensureForeground()) { unverified("PH4 foreground", "无法取得自有占位窗口前台"); return; }
        if (!expect(app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &a, &other })), "前台事务主程序就绪")) return;
        if (!expect(waitUntil(3000, [&] { return hiddenLt(a.hwnd) && hiddenLt(other.hwnd); }), "两个目标均已隐藏")) return;
        double started = 0.0;
        if (!activatePending(app, a, &started)) return;
        bool remainedHidden = true;
        size_t alphaSamples = 0;
        const double sampleUntil = nowMs() + 100;
        waitUntil(200, [&] {
            ++alphaSamples;
            remainedHidden = remainedHidden && hiddenLt(a.hwnd) && hiddenLt(other.hwnd);
            return nowMs() >= sampleUntil;
        }, 1);
        expect(remainedHidden && pendingQuery(app, 1) == 1 && pendingQuery(app, 4) == 1 && alphaSamples > 1, "设前台后持续采样100ms：真实窗口alpha0，其他目标无例外", fmtS("samples=%zu registration-to-sample=%.1fms", alphaSamples, nowMs()-started));
        expect(journalEntryProblem(env, 2, a.hwnd, a.base, Kind::Normal).empty() &&
            journalEntryProblem(env, 2, other.hwnd, other.base, Kind::Normal).empty(),
            "登记期间双目标日志均完整");
        if (action >= 1 && action <= 4) {
            expect(sendMsg(app.mainWnd(), kPendingAction, static_cast<WPARAM>(action), 0, 1000), "发起结束或受控错误");
        } else if (action == 5) {
            PostMessageW(a.hwnd, kHelperSetFg, 0, reinterpret_cast<LPARAM>(g_fg->hwnd));
            if (!waitUntil(500, [&] { return GetForegroundWindow() == g_fg->hwnd; }, 2)) { unverified("PH4 foreground", "无法切回自有占位窗口"); return; }
        } else if (action == 6) {
            expect(PostMessageW(a.hwnd, kHelperSetFg, 0, reinterpret_cast<LPARAM>(other.hwnd)) != FALSE, "请求切到另一个隐藏目标");
            if (!waitUntil(500, [&] { return GetForegroundWindow() == other.hwnd; }, 2)) {
                unverified("PH4 foreground", "另一个自有隐藏窗口未取得前台"); return;
            }
        }
        const RestoreWait rw = waitRestored({ { a.hwnd, a.base } }, nullptr, nowMs(), action == 0 ? 1500 : 1000);
        const double elapsed = nowMs() - started;
        expect(rw.ok, "超时或结束后登记目标恢复全部字段", rw.detail);
        expect(pendingQuery(app, 1) == 0, "恢复后登记已清除");
        const long long expected = action == 0 ? 2 : (action == 2 ? 6 : (action >= 5 ? 5 : action));
        expect(pendingQuery(app, 2) == expected, "结束原因匹配", fmtS("action=%d reason=%lld elapsed=%.1fms", action, pendingQuery(app, 2), elapsed));
        if (action == 0) expect(elapsed >= 900.0, "超时路径没有提前取消", fmtS("elapsed=%.1fms", elapsed));
        if (action == 6) {
            const RestoreWait otherRw = waitRestored({ { other.hwnd, other.base } }, nullptr, nowMs(), 1000);
            expect(otherRw.ok, "用户切到非登记的隐藏目标仍立即恢复", otherRw.detail);
            expect(waitUntil(1000, [&] { return !journalHas(env, a.hwnd) && !journalHas(env, other.hwnd) && !fileExists(env.journal); }, 10),
                "双目标恢复且日志清空");
        } else {
            expect(waitUntil(1000, [&] { return !journalHas(env, a.hwnd) && journalHas(env, other.hwnd); }, 10) && hiddenLt(other.hwnd),
                "登记目标日志已清理且另一隐藏目标及日志不受影响");
        }
        returnForegroundToPlaceholder(a.hwnd, other.hwnd);
        expectClose(app, "正常退出");
        expectSame(other.base, "退出后其他目标完整恢复");
        expect(!fileExists(env.journal), "退出后日志清空");
    }
}

void casePendingKillForeground() {
    const Kind kinds[] = { Kind::Normal, Kind::Maximized, Kind::Lwa, Kind::Ulw };
    for (int round = 0; round < 4; ++round) {
        Helper a;
        FgReturnGuard fgGuard{ &a.hwnd, nullptr };
        App app;
        const Kind kind = kinds[round];
        const Env env = makeEnv(L"PH4_killForeground_" + std::to_wstring(round));
        if (!expect(a.launch(kindMode(kind), round), "启动自有强杀测试窗口", kindName(kind))) return;
        if (!ensureForeground()) { unverified("PH4 killForeground", "无法取得自有占位窗口前台"); return; }
        if (!expect(app.start(testExe(), env, std::wstring(kBaseHide) + L" --no-tray --no-hotkey" + allowArgs({ &a })), "激活强杀主程序就绪")) return;
        if (!expect(waitUntil(3000, [&] { return isHidden(kind, a.hwnd); }), "激活前确实隐藏", kindName(kind))) return;
        if (!activatePending(app, a)) return;
        bool remainedHidden = true;
        size_t hiddenSamples = 0;
        const double sampleUntil = nowMs() + 100;
        waitUntil(200, [&] {
            ++hiddenSamples;
            remainedHidden = remainedHidden && isHidden(kind, a.hwnd) && GetForegroundWindow() == a.hwnd;
            return nowMs() >= sampleUntil;
        }, 1);
        expect(remainedHidden && hiddenSamples > 1, "设前台后持续采样100ms仍保持对应隐藏且为前台",
            fmtS("%s samples=%zu", kindName(kind), hiddenSamples));
        if (kind == Kind::Ulw) expect(!ulwViolated(a.hwnd), "ULW设前台后未调用SetLayeredWindowAttributes");
        if (!expect(pendingQuery(app, 1) == 1 && pendingQuery(app, 3) == 1 && pendingQuery(app, 4) == 1 && isHidden(kind, a.hwnd) &&
            app.query(4) == 1 && journalEntryProblem(env, 1, a.hwnd, a.base, kind).empty(), "杀前实际激活、登记有效、隐藏、完整日志和看门狗就绪", kindName(kind))) return;
        ProcHandle wd;
        const DWORD watchdogPid = app.wdPid();
        wd.open(watchdogPid);
        if (!expect(watchdogPid != 0 && wd.h != nullptr, "杀前确认独立看门狗进程句柄")) return;
        const double started = nowMs();
        app.kill();
        const RestoreWait rw = waitRestored({ { a.hwnd, a.base } }, &env.journal, started, 2000);
        expect(rw.ok, "激活事务中强杀两秒内恢复全部字段和日志",
            rw.ok ? fmtS("%s %.1f ms", kindName(kind), rw.ms) : fmtS("%s %s", kindName(kind), rw.detail.c_str()));
        if (kind == Kind::Ulw) expect(!ulwViolated(a.hwnd), "ULW未调用SetLayeredWindowAttributes");
        expect(wd.gone(4000), "看门狗恢复后退出");
        expect(waitRecord(env.wdlog, kLabelWatchdog, 1500), "看门狗原始日志确认恢复记录");
        returnForegroundToPlaceholder(a.hwnd);
    }
}

// ===========================================================================================================
// Runner
// ===========================================================================================================
struct CaseDef {
    const char* id;
    const char* what;
    void (*fn)();
    double limitSec;
    double estSec;   // expected duration, for --list and the total printed at start
    bool maximizes;  // shows a maximized window
    bool foreground; // moves the foreground to a test window
};

const CaseDef kCases[] = {
    { "PH4.foreground", "实际前台登记、保持隐藏及全部结束路径（显式运行）", casePendingForeground, 60, 20, false, true },
    { "PH4.killForeground", "实际前台事务期间四类窗口强杀（显式运行）", casePendingKillForeground, 60, 15, true, true },
    { "PH4.lifecycle", "待交接登记、超时、取消和身份错误（显式运行）", casePendingLifecycle, 45, 12, false, false },
    { "PH4.kill", "待交接登记期间强杀（显式运行）", casePendingKill, 60, 18, true, false },
    { "EC-1", "窗口分类与拒绝原因 (A1)", caseClassify, 60, 5, false, false },
    { "EC-1.rule3", "防截屏/无响应窗口不收纳 (规则 3)", caseRule3, 60, 14, false, false },
    { "EC-2", "强杀主进程 20 次 (A10)", caseKillMain, 200, 55, true, false },
    { "EC-3a", "强杀看门狗 5 轮 (规则 5, A6)", caseKillWatchdog, 120, 22, true, false },
    { "EC-3b", "两个进程同杀 5 轮 (A5)", caseKillBoth, 180, 38, true, false },
    { "EC-4", "三个崩溃注入点 (A4, 规则 6)", caseCrash, 150, 30, false, false },
    { "EC-5.tray", "托盘救援 (A7)", caseTray, 45, 4, false, false },
    { "EC-5.hotkey", "热键救援 (A7)", caseHotkey, 45, 4, false, false },
    { "EC-5.conflict", "热键被占用", caseHotkeyConflict, 45, 4, false, false },
    { "EC-5.hang", "主界面卡死时救援", caseHangRescue, 60, 10, false, false },
    { "EC-5.realkey", "真实按键（人工）", caseRealKey, 70, 0, false, false },
    { "EC-5.single", "单实例 (A13)", caseSingleInstance, 45, 5, false, false },
    { "EC-5.endsession", "关机流程 (B13)", caseEndSession, 60, 6, false, false },
    { "EC-6", "句柄/GDI/USER 无增长，全屏遮罩 (规则 4, A8)", caseHandles, 540, 180, true, false },
    { "EC-7", "dry-run 真实桌面 0 修改 (规则 1, A9)", caseDryRun, 90, 14, true, false },
    { "EC-7.counter", "dry-run 反例 (A9)", caseDryRunCounter, 45, 5, false, false },
    { "EC-8.startup.a", "卡死残留期间禁止隐藏", caseStartupHung, 36, 12, false, false },
    { "EC-8.startup.b", "所属进程结束后解除禁止", caseStartupGone, 28, 5, false, false },
    { "EC-8.startup.c", "禁止期间强杀主进程", caseStartupWatchdog, 36, 12, false, false },
    { "EC-8.startup.d", "救援暂停与启动门槛独立", caseStartupRescuePause, 38, 12, false, false },
    { "EC-8.startup.e", "日志锁释放后恢复并解除禁止", caseStartupLocked, 38, 12, false, false },
    { "EC-8.startup.f", "无残留启动仍可隐藏", caseStartupClean, 15, 2, false, false },
    { "EC-8.startup.g", "正常退出后残留交给看门狗", caseStartupGraceful, 36, 12, false, false },
    { "EC-8.startup.h", "日志损坏后等用户确认", caseStartupDamaged, 30, 4, false, false },
    { "EC-8.startup.i", "日志损坏且有残留，两个条件独立", caseStartupDamagedHung, 45, 13, false, false },
    { "EC-8.startup.j", "损坏的日志暂时换不掉，用户确认不被撤销", caseStartupDamagedStuck, 40, 9, false, false },
    { "EC-8.B2", "残留日志不被新日志覆盖", caseB2, 70, 22, false, false },
    { "EC-8.B5", "运行中另起 --rescue", caseB5, 60, 10, false, false },
    { "EC-8.B6", "切到已隐藏窗口立即恢复", caseB6, 40, 6, false, true },
    { "EC-8.B7", "无响应窗口不拖住其他窗口", caseB7, 80, 26, false, false },
    { "EC-8.B8a", "看门狗缺失时拒绝隐藏", caseB8NoWatchdog, 40, 4, false, false },
    { "EC-8.B8b", "看门狗重启预算", caseB8Budget, 70, 12, false, false },
    { "EC-8.B9", "连续启动/退出 5 次，旧停止事件置位", caseB9, 80, 25, false, false },
    { "EC-8.B9t", "旧看门狗仍在重试时新主程序接手", caseB9Takeover, 90, 30, false, false },
    { "EC-8.owned", "owned 对话框一并隐藏与恢复", caseOwned, 60, 8, false, false },
    { "REL", "正式版参数与 dry-run 残留 (规则 1/2/7)", caseRelease, 120, 20, false, false },
    { "EC-9.msg", "正式版不响应测试消息", caseReleaseMessages, 45, 5, false, false },
    { "EC-9.both", "--dry-run 与 --enable-hide 并用", caseReleaseDryRunWins, 45, 8, false, false },
    { "EC-9.damaged", "损坏日志 --recover", caseRecoverDamaged, 60, 8, false, false },
    { "EC-9.hung", "卡死窗口 --recover", caseRecoverHung, 70, 18, false, false },
};

bool matches(const std::string& id, const std::string& filter) {
    const std::string a = lower(id);
    const std::string f = lower(filter);
    if (a.rfind(f, 0) != 0) return false;
    return a.size() == f.size() || !(a[f.size()] >= '0' && a[f.size()] <= '9');
}

BOOL WINAPI ctrlHandler(DWORD) {
    // Returning FALSE lets the default handler end the process; closing the job handle then kills every child.
    if (g_oldCp) SetConsoleOutputCP(g_oldCp);
    if (g_job) TerminateJobObject(g_job, 1);
    return FALSE;
}

std::vector<std::wstring> recoveryJournals() {
    std::vector<std::wstring> found;
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, static_cast<DWORD>(std::size(buf)));
    if (n == 0 || n >= std::size(buf)) return found;
    std::error_code ec;
    const fs::path dir = fs::path(buf) / L"StageDeck";
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (lowerW(it->path().filename().wstring()).rfind(L"recovery", 0) == 0) found.push_back(it->path().wstring());
    }
    return found;
}

std::vector<std::wstring> runningStageDeck() {
    std::vector<std::wstring> found;
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return found;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    for (BOOL ok = Process32FirstW(s, &pe); ok; ok = Process32NextW(s, &pe)) {
        if (pe.th32ProcessID == GetCurrentProcessId()) continue;
        if (lowerW(pe.szExeFile).rfind(L"stagedeck", 0) == 0) {
            found.push_back(std::wstring(pe.szExeFile) + L" (pid " + std::to_wstring(pe.th32ProcessID) + L")");
        }
    }
    CloseHandle(s);
    return found;
}

fs::path projectRoot() {
    fs::path cur = fs::path(selfPath()).parent_path();
    for (int i = 0; i < 6; ++i) {
        std::error_code ec;
        if (fs::exists(cur / L"CMakeLists.txt", ec) && fs::exists(cur / L"src", ec) && fs::exists(cur / L"docs", ec)) return cur;
        if (!cur.has_parent_path() || cur.parent_path() == cur) break;
        cur = cur.parent_path();
    }
    return {};
}

// Newest write time below the given files/folders (.cpp and .h only).
fs::file_time_type newestSource(const std::vector<fs::path>& places) {
    fs::file_time_type best = fs::file_time_type::min();
    std::error_code ec;
    const auto take = [&](const fs::path& f) {
        const std::wstring ext = lowerW(f.extension().wstring());
        const std::wstring name = f.filename().wstring();
        // Not compiled into any executable of this build: touching them must not require a rebuild.
        if ((ext != L".cpp" && ext != L".h") || name == L"MotionTokens.h" || name == L"SlotLayout.h") return;
        best = std::max(best, fs::last_write_time(f, ec));
    };
    for (const auto& p : places) {
        if (fs::is_directory(p, ec)) {
            for (fs::recursive_directory_iterator it(p, ec), end; !ec && it != end; it.increment(ec)) {
                if (it->is_regular_file(ec)) take(it->path());
            }
        } else {
            take(p);
        }
    }
    return best;
}

// Every executable must be newer than the sources it is linked from, otherwise the result would describe old code.
// Compared per executable (ninja does not relink an executable whose own sources did not change).
bool exesUpToDate(const fs::path& root) {
    const fs::path src = root / L"src";
    const std::vector<fs::path> appInputs = { src / L"common", src / L"core", src / L"window", src / L"visual", src / L"app" };
    const std::vector<fs::path> wdInputs = { src / L"common", src / L"window", src / L"watchdog" };
    const std::vector<fs::path> selfInputs = { src / L"common", src / L"window", root / L"tests" / L"phase1_desktop_tests.cpp" };
    const struct {
        std::wstring exe;
        std::vector<fs::path> from;
    } checks[] = {
        { relExe(), appInputs },
        { testExe(), appInputs },
        { wdRelExe(), wdInputs },
        { wdTestExe(), wdInputs },
        { selfPath(), selfInputs },
    };
    bool ok = true;
    for (const auto& c : checks) {
        std::error_code ec;
        const auto built = fs::last_write_time(c.exe, ec);
        const auto newest = newestSource(c.from);
        if (ec || built < newest) {
            printf("可执行文件旧于源码，请先重新编译：%s\n", u8(fs::path(c.exe).filename().wstring()).c_str());
            ok = false;
        }
    }
    return ok;
}

// Folders this test left in %TEMP% when it was killed during EC-8.B8a.
void cleanOldTempDirs() {
    std::error_code ec;
    const fs::path tmp = fs::temp_directory_path(ec);
    if (ec) return;
    std::vector<fs::path> old;
    for (fs::directory_iterator it(tmp, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (it->is_directory(e2) && it->path().filename().wstring().rfind(L"sdv_b8_", 0) == 0) old.push_back(it->path());
    }
    for (const auto& d : old) {
        std::error_code e2;
        fs::remove_all(d, e2);
    }
}

struct CpGuard {
    ~CpGuard() { if (g_oldCp) SetConsoleOutputCP(g_oldCp); }
};

int mainImpl(int argc, wchar_t** argv) {
    std::vector<std::string> only;
    bool listOnly = false;
    std::wstring evidenceOverride;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--list") {
            listOnly = true;
        } else if (a == L"--evidence-dir" && i + 1 < argc) {
            evidenceOverride = argv[++i];
        } else if (a == L"--manual-key") {
            g_manualHotkey = true;
        } else if (a == L"--only" && i + 1 < argc) {
            std::string s = u8(argv[++i]);
            size_t p = 0;
            while (p <= s.size()) {
                const size_t e = s.find(',', p);
                const std::string item = s.substr(p, (e == std::string::npos ? s.size() : e) - p);
                if (!item.empty()) only.push_back(item);
                if (e == std::string::npos) break;
                p = e + 1;
            }
        } else {
            printf("未知参数。用法: StageDeckPhase1Verify.exe [--list] [--only EC-2,EC-4]\n"
                "人工热键：StageDeckPhase1Verify.exe --only EC-5.realkey --manual-key\n");
            return 64;
        }
    }
    if (listOnly) {
        double sum = 0;
        for (const auto& c : kCases) {
            printf("%-16s 预计 %3.0f s  上限 %3.0f s  最大化窗口:%s  抢前台:%s  %s\n", c.id, c.estSec, c.limitSec, c.maximizes ? "是" : "否",
                c.foreground ? "是" : "否", c.what);
            sum += c.estSec;
        }
        printf("预计总时长 %.1f 分钟。启动时前台占位窗口会尝试拿一次前台；EC-6 期间有全屏静态遮罩。\n", sum / 60.0);
        return 0;
    }
    std::vector<const CaseDef*> todo;
    for (const auto& c : kCases) {
        bool take = only.empty() && std::strncmp(c.id, "PH4.", 4) != 0;
        for (const auto& f : only) {
            const bool phase4 = std::strncmp(c.id, "PH4.", 4) == 0;
            take = take || (phase4 ? f == c.id : matches(c.id, f));
        }
        if (take) todo.push_back(&c);
    }
    if (todo.empty()) {
        printf("--only 没有匹配到任何用例（用 --list 查看）\n");
        return 64;
    }
    if (g_manualHotkey && (todo.size() != 1 || std::strcmp(todo.front()->id, "EC-5.realkey") != 0)) {
        printf("--manual-key 只允许与 --only EC-5.realkey 同用\n");
        return 64;
    }

    // Preconditions: nothing is touched and no evidence is written before these pass.
    const auto journals = recoveryJournals();
    if (!journals.empty()) {
        printf("发现 StageDeck 恢复日志，测试未运行（请先用 StageDeck.exe --recover 处理）：\n");
        for (const auto& j : journals) printf("  %s\n", u8(j).c_str());
        return 70;
    }
    const auto procs = runningStageDeck();
    if (!procs.empty()) {
        printf("已有 StageDeck 进程在运行，测试未运行：\n");
        for (const auto& p : procs) printf("  %s\n", u8(p).c_str());
        return 71;
    }
    if (sdw::WindowTracker::isProcessElevated(GetCurrentProcessId())) {
        printf("本程序以管理员身份运行：helper 也会是管理员窗口而被排除，请用普通权限运行\n");
        return 72;
    }
    g_binDir = (fs::path(selfPath()).parent_path().parent_path() / L"src").wstring();
    for (const auto& exe : { testExe(), wdTestExe(), relExe(), wdRelExe() }) {
        if (!fileExists(exe)) {
            printf("找不到 %s\n", u8(exe).c_str());
            return 72;
        }
    }
    const fs::path root = projectRoot();
    if (root.empty()) {
        printf("找不到工程根目录\n");
        return 73;
    }
    if (!exesUpToDate(root)) return 74;
    cleanOldTempDirs();
    const fs::path ev = evidenceOverride.empty() ? root / L"evidence" / L"phase1" : fs::absolute(evidenceOverride);
    std::error_code ec;
    fs::create_directories(ev, ec);
    const std::wstring ts = timestamp();
    const fs::path logPath = ev / L"phase1_desktop_verify.log";
    const fs::path runPath = ev / L"run";
    if (fs::exists(logPath, ec)) fs::rename(logPath, ev / (L"phase1_desktop_verify." + ts + L".log"), ec);
    if (!ec && fs::exists(runPath, ec) && !fs::is_empty(runPath, ec)) fs::rename(runPath, ev / (L"run." + ts), ec);
    if (ec) {
        printf("无法改名旧证据: %s\n", ec.message().c_str());
        return 73;
    }
    fs::create_directories(runPath, ec);
    g_runDir = runPath.wstring();
    if (_wfopen_s(&g_logFile, logPath.c_str(), L"wb") != 0 || !g_logFile) {
        printf("无法创建日志\n");
        return 73;
    }

    // Everything this run starts dies with this process, even if it is killed.
    g_job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl{};
    jl.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!g_job || !SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &jl, sizeof(jl)) ||
        !AssignProcessToJobObject(g_job, GetCurrentProcess())) {
        logf("Job Object 建立失败 err=%lu，测试未运行\n", GetLastError());
        return 72;
    }
    SetConsoleCtrlHandler(ctrlHandler, TRUE);

    // Last-resort watchdog of the tests themselves: a blocked call cannot outlive its case limit by more than 20 s.
    std::atomic<bool> stopMonitor{ false };
    std::thread monitor([&] {
        while (!stopMonitor.load()) {
            Sleep(250);
            const double d = g_caseDeadline.load();
            if (d != 0.0 && nowMs() > d + 20000.0) {
                logf("用例 %s 卡死且超过硬上限，终止测试程序\n", g_cur ? g_cur->id.c_str() : "?");
                if (g_oldCp) SetConsoleOutputCP(g_oldCp);
                TerminateJobObject(g_job, 1);
                TerminateProcess(GetCurrentProcess(), 1);
            }
        }
    });

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    wchar_t desk[128]{};
    DWORD need = 0;
    GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, desk, sizeof(desk), &need);
    logf("StageDeck 阶段 1 桌面验证\n桌面=%s 屏幕=%dx%d 虚拟屏=%dx%d 显示器=%d DPI=%u\n", u8(desk).c_str(), GetSystemMetrics(SM_CXSCREEN),
        GetSystemMetrics(SM_CYSCREEN), GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN),
        GetSystemMetrics(SM_CMONITORS), GetDpiForSystem());
    double estSum = 0;
    for (const auto* c : todo) estSum += c->estSec;
    logf("用例 %zu 个，预计总时长 %.1f 分钟\n", todo.size(), estSum / 60.0);

    Helper fg;
    if (fg.launch(L"fg", 0)) {
        g_fg = &fg;
        logf("前台占位窗口：%s\n", ensureForeground() ? "已拿到前台" : "拿不到前台（需要前台的用例会记未验证）");
    } else {
        logf("前台占位窗口启动失败（需要前台的用例会记未验证）\n");
    }

    struct Row {
        std::string id, what;
        St st;
        double sec;
        int pass, fail, unv;
        std::string note;
        bool countsAsBad;
    };
    std::vector<Row> rows;
    const double tAll = nowMs();
    for (size_t i = 0; i < todo.size(); ++i) {
        const CaseDef& c = *todo[i];
        logf("\n=== %s  %s（上限 %.0f s） ===\n", c.id, c.what, c.limitSec);
        CaseState cs;
        cs.id = c.id;
        g_cur = &cs;
        const double t0 = nowMs();
        g_caseDeadline = t0 + c.limitSec * 1000.0;
        try {
            c.fn();
        } catch (const CaseAbort& e) {
            expect(false, "用例中止", e.why);
        } catch (const std::exception& e) {
            expect(false, "用例异常", e.what());
        } catch (...) {
            expect(false, "用例未知异常");
        }
        g_caseDeadline = 0.0;
        killLeftovers();
        const double sec = (nowMs() - t0) / 1000.0;
        if (cs.pass + cs.fail + cs.unverified == 0) {
            expect(false, "用例没有任何断言");
        }
        Row r;
        r.id = c.id;
        r.what = c.what;
        r.st = cs.fail ? St::Fail : (cs.unverified ? St::Unverified : St::Pass);
        r.sec = sec;
        r.pass = cs.pass;
        r.fail = cs.fail;
        r.unv = cs.unverified;
        r.note = cs.firstNote;
        r.countsAsBad = cs.unverifiedNotAllowed > 0;
        rows.push_back(r);
        g_cur = nullptr;
        logf("--- %s 用时 %.1f s：%s（PASS %d / FAIL %d / 未验证 %d）；剩余 %zu 个用例\n", c.id, sec,
            r.st == St::Pass ? "PASS" : (r.st == St::Fail ? "FAIL" : "未验证"), cs.pass, cs.fail, cs.unverified, todo.size() - i - 1);
    }

    logf("\n================ 汇总（总用时 %.1f s） ================\n", (nowMs() - tAll) / 1000.0);
    int nPass = 0;
    int nFail = 0;
    int nUnv = 0;
    bool badUnv = false;
    for (const auto& r : rows) {
        const char* s = r.st == St::Pass ? "PASS  " : (r.st == St::Fail ? "FAIL  " : "未验证");
        logf("%s  %-16s %6.1f s  断言 %3d/%d/%d  %s%s%s\n", s, r.id.c_str(), r.sec, r.pass, r.fail, r.unv, r.what.c_str(),
            r.note.empty() ? "" : "  -> ", r.note.c_str());
        if (r.st == St::Pass) ++nPass;
        else if (r.st == St::Fail) ++nFail;
        else ++nUnv;
        badUnv = badUnv || r.countsAsBad;
    }
    const int rc = nFail ? 1 : (badUnv ? 2 : 0);
    for (const bool allowed : { true, false }) {
        int n = 0;
        for (const auto& u : g_unverified) n += (u.allowed == allowed) ? 1 : 0;
        logf("%s：%d 项\n", allowed ? "未验证（需人工 / 前台未取得，不影响退出码）" : "未验证（其他原因，退出码 2）", n);
        for (const auto& u : g_unverified) {
            if (u.allowed == allowed) logf("    [%s] %s  -- %s\n", u.caseId.c_str(), u.name.c_str(), u.reason.c_str());
        }
    }
    logf("PASS=%d FAIL=%d 未验证=%d  退出码=%d\n", nPass, nFail, nUnv, rc);

    g_fg = nullptr;
    fg.close();
    stopMonitor = true;
    monitor.join();
    CoUninitialize();
    if (g_logFile) {
        fclose(g_logFile);
        g_logFile = nullptr;
    }
    return rc;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX); // also for helpers; no error dialog may block the run
    if (argc >= 2 && std::wcscmp(argv[1], L"--sdv-helper") == 0) return helper::run(argc, argv);

    if (argc == 5 && std::wcscmp(argv[1], L"--sdv-lock-journal") == 0) return runJournalLock(argv[2], argv[3], argv[4]);

    g_oldCp = GetConsoleOutputCP();
    SetConsoleOutputCP(CP_UTF8);
    CpGuard guard;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    return mainImpl(argc, argv);
}
