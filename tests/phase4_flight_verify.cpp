#include "common/LayoutTokens.h"
#include "common/MotionTokens.h"
#include "common/Utf8.h"
#include "core/FlightController.h"
#include "phase3_anim_analysis.h"
#include "verify_common.h"

#include <windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <psapi.h>
#include <roapi.h>
#include <shellscalingapi.h>
#include <tlhelp32.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace stagedeck;
using namespace stagedeck::animtest;
using Microsoft::WRL::ComPtr;

namespace capture = winrt::Windows::Graphics::Capture;
namespace directx = winrt::Windows::Graphics::DirectX;
namespace direct3d = winrt::Windows::Graphics::DirectX::Direct3D11;
namespace fs = std::filesystem;

constexpr UINT kMsgTestQuery       = WM_APP + 15;
constexpr UINT kMsgTestStripReveal = WM_APP + 24;
constexpr UINT kMsgTestStripQuery  = WM_APP + 26;
constexpr UINT kMsgTestClickGroup  = WM_APP + 31;
constexpr UINT kMsgTestStowStage   = WM_APP + 32;
constexpr UINT kMsgTestFlightQuery = WM_APP + 33;

constexpr wchar_t kHelperClass[] = L"SDP4BFlightHelper";
constexpr UINT kMsgHelperCmd = WM_APP + 120; // wp=1: set topmost/foreground, wp=2: maximize, wp=3: close, wp=4: dialog, wp=5: color, wp=6: AllowSetForegroundWindow(lp)

int g_pass = 0;
int g_fail = 0;
int g_unverified = 0;
std::ofstream g_logFile;
std::mutex g_logMutex;
verify::HarnessRuntime g_runtime;

void logLine(const std::string& line) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
    if (g_logFile.is_open()) {
        g_logFile << line << '\n';
        g_logFile.flush();
    }
}

void record(const char* name, Verdict v, const std::string& detail = {}) {
    if (v == Verdict::Pass) ++g_pass;
    else if (v == Verdict::Fail) ++g_fail;
    else ++g_unverified;
    std::ostringstream oss;
    oss << "[" << verdictStr(v) << "] " << name;
    if (!detail.empty()) oss << " " << detail;
    logLine(oss.str());
}

void recordBool(const char* name, bool ok, const std::string& detail = {}) {
    record(name, ok ? Verdict::Pass : Verdict::Fail, detail);
}

void waitSleep(double ms) {
    const double end = verify::nowMs() + ms;
    for (;;) {
        g_runtime.checkDeadline();
        const double left = end - verify::nowMs();
        if (left <= 0.0) break;
        Sleep(static_cast<DWORD>(std::min(left, 20.0)));
    }
}

template <typename Pred>
bool waitUntil(double timeoutMs, Pred&& pred, double pollMs = 5.0) {
    const double end = verify::nowMs() + timeoutMs;
    while (verify::nowMs() < end) {
        g_runtime.checkDeadline();
        if (pred()) return true;
        Sleep(static_cast<DWORD>(pollMs));
    }
    g_runtime.checkDeadline();
    return pred();
}

// ---------------------------------------------------------------------------------------------------------------------
// Job-scoped safety guards & desktop snapshot helpers (strictly test-job processes only)
// ---------------------------------------------------------------------------------------------------------------------
std::vector<DWORD> jobPids() {
    std::vector<DWORD> out;
    HANDLE job = verify::detail::globalJobHandle();
    if (!job) return out;
    std::vector<uint8_t> buf(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + 1024 * sizeof(ULONG_PTR));
    auto* list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buf.data());
    if (QueryInformationJobObject(job, JobObjectBasicProcessIdList, list,
            static_cast<DWORD>(buf.size()), nullptr)) {
        for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i) {
            out.push_back(static_cast<DWORD>(list->ProcessIdList[i]));
        }
    }
    return out;
}

bool isPidInOurJob(DWORD pid) {
    if (pid == 0 || pid == GetCurrentProcessId()) return false;
    const auto pids = jobPids();
    return std::find(pids.begin(), pids.end(), pid) != pids.end();
}

bool isHwndInOurJob(HWND hw) {
    if (!hw || !IsWindow(hw)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hw, &pid);
    return isPidInOurJob(pid);
}

std::wstring processImageNameLower(DWORD pid) {
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return {};
    std::wstring buf(1024, L'\0');
    DWORD len = static_cast<DWORD>(buf.size());
    const BOOL ok = QueryFullProcessImageNameW(hProc, 0, buf.data(), &len);
    CloseHandle(hProc);
    if (!ok || len == 0) return {};
    buf.resize(len);
    std::wstring name = fs::path(buf).filename().wstring();
    for (wchar_t& ch : name) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return name;
}

// Visible, large Chrome_WidgetWin_1 top-level windows belonging strictly to msedge.exe inside this test's job object.
std::vector<HWND> browserWindows() {
    struct Ctx {
        DWORD selfPid;
        std::vector<DWORD> pids;
        std::vector<HWND> out;
    } ctx{ GetCurrentProcessId(), jobPids(), {} };
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto& c = *reinterpret_cast<Ctx*>(lp);
        if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
        wchar_t cls[64]{};
        GetClassNameW(h, cls, 64);
        if (std::wcscmp(cls, L"Chrome_WidgetWin_1") != 0) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid == 0 || pid == c.selfPid) return TRUE;
        if (std::find(c.pids.begin(), c.pids.end(), pid) == c.pids.end()) return TRUE;
        if (processImageNameLower(pid) != L"msedge.exe") return TRUE;
        RECT r{};
        GetWindowRect(h, &r);
        if (r.right - r.left > 400 && r.bottom - r.top > 300) {
            c.out.push_back(h);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.out;
}

struct UserWindowSnap {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    std::wstring proc;
    std::wstring cls;
    LONG_PTR exStyle = 0;
    LONG_PTR style = 0;
    bool hasLwa = false;
    COLORREF key = 0;
    BYTE alpha = 255;
    DWORD lwaFlags = 0;
    RECT rect{};
    WINDOWPLACEMENT wp{};
    bool visible = false;
    bool zoomed = false;
    bool iconic = false;
};

std::map<HWND, UserWindowSnap> captureUserWindows() {
    std::map<HWND, UserWindowSnap> out;
    struct Ctx {
        DWORD selfPid;
        std::vector<DWORD> jobPids;
        std::map<HWND, UserWindowSnap>* out;
    } ctx{ GetCurrentProcessId(), jobPids(), &out };
    EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (!IsWindowVisible(hw) || GetWindow(hw, GW_OWNER) != nullptr) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(hw, &pid);
        if (pid == 0 || pid == c->selfPid) return TRUE;
        if (std::find(c->jobPids.begin(), c->jobPids.end(), pid) != c->jobPids.end()) return TRUE;

        const LONG_PTR ex = GetWindowLongPtrW(hw, GWL_EXSTYLE);
        // Ignore non-app floating toolwindows (e.g. IME status bars) unless explicitly marked WS_EX_APPWINDOW.
        if ((ex & WS_EX_TOOLWINDOW) && !(ex & WS_EX_APPWINDOW)) return TRUE;

        wchar_t cls[128]{};
        GetClassNameW(hw, cls, 128);
        if (std::wstring(cls).rfind(L"StageDeck", 0) == 0) return TRUE;

        UserWindowSnap s{};
        s.hwnd = hw;
        s.pid = pid;
        s.proc = processImageNameLower(pid);
        s.cls = cls;
        s.exStyle = ex;
        s.style = GetWindowLongPtrW(hw, GWL_STYLE);
        s.hasLwa = GetLayeredWindowAttributes(hw, &s.key, &s.alpha, &s.lwaFlags) != FALSE;
        GetWindowRect(hw, &s.rect);
        s.wp.length = sizeof(s.wp);
        GetWindowPlacement(hw, &s.wp);
        s.visible = (IsWindowVisible(hw) != FALSE);
        s.zoomed = (IsZoomed(hw) != FALSE);
        s.iconic = (IsIconic(hw) != FALSE);
        c->out->emplace(hw, std::move(s));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return out;
}

std::string compareUserWindows(
    const std::map<HWND, UserWindowSnap>& before,
    const std::map<HWND, UserWindowSnap>& after,
    std::vector<std::string>& outDiffLines) {
    outDiffLines.clear();
    for (const auto& [hw, b] : before) {
        const auto it = after.find(hw);
        if (it == after.end()) {
            const bool alive = (IsWindow(hw) != FALSE);
            const bool vis = alive && (IsWindowVisible(hw) != FALSE);
            if (!alive) continue; // User/system window closed externally; not modified by StageDeck hide/restore
            if (!vis) {
                std::ostringstream d;
                d << "hwnd=0x" << std::hex << reinterpret_cast<uintptr_t>(hw) << std::dec
                  << " pid=" << b.pid << " proc=" << wideToUtf8(b.proc)
                  << " cls=" << wideToUtf8(b.cls) << " diff=hidden(visible:1->0)";
                outDiffLines.push_back(d.str());
            }
            continue;
        }
        const UserWindowSnap& a = it->second;
        std::vector<std::string> fields;
        if (a.rect.left != b.rect.left || a.rect.top != b.rect.top ||
            a.rect.right != b.rect.right || a.rect.bottom != b.rect.bottom) fields.push_back("rect");
        if (a.zoomed != b.zoomed) fields.push_back("zoomed");
        if (a.iconic != b.iconic) fields.push_back("iconic");
        if (a.wp.showCmd != b.wp.showCmd) fields.push_back("showCmd");
        if ((a.exStyle & (WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_TOOLWINDOW)) !=
            (b.exStyle & (WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_TOOLWINDOW))) {
            fields.push_back("exStyle");
        }
        if ((a.style & (WS_MAXIMIZE | WS_MINIMIZE | WS_VISIBLE)) !=
            (b.style & (WS_MAXIMIZE | WS_MINIMIZE | WS_VISIBLE))) {
            fields.push_back("style");
        }
        if (a.hasLwa != b.hasLwa || (a.hasLwa && (a.key != b.key || a.alpha != b.alpha || a.lwaFlags != b.lwaFlags))) {
            fields.push_back("LWA");
        }
        if (!fields.empty()) {
            std::ostringstream d;
            d << "hwnd=0x" << std::hex << reinterpret_cast<uintptr_t>(hw) << std::dec
              << " pid=" << b.pid << " proc=" << wideToUtf8(b.proc)
              << " cls=" << wideToUtf8(b.cls) << " diff=";
            for (size_t i = 0; i < fields.size(); ++i) {
                if (i) d << ',';
                d << fields[i];
            }
            outDiffLines.push_back(d.str());
        }
    }
    return "checked=" + std::to_string(before.size()) + " diffs=" + std::to_string(outDiffLines.size());
}

// Read-only diagnostic: logs non-title metadata of visible top-level windows overlapping rc (to spot external topmost occluders).
void logVisibleWindowsInRect(const char* tag, RECT rc) {
    struct Ctx {
        const char* tag;
        RECT rc;
    } ctx{ tag, rc };
    EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (!IsWindowVisible(hw)) return TRUE;
        RECT wr{};
        if (!GetWindowRect(hw, &wr)) return TRUE;
        RECT inter{};
        if (!IntersectRect(&inter, &wr, &c->rc)) return TRUE;
        if (inter.right - inter.left < 8 || inter.bottom - inter.top < 8) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(hw, &pid);
        wchar_t cls[128]{};
        GetClassNameW(hw, cls, 128);
        const LONG_PTR ex = GetWindowLongPtrW(hw, GWL_EXSTYLE);
        std::ostringstream oss;
        oss << "  [VIS-WIN " << c->tag << "] hwnd=0x" << std::hex << reinterpret_cast<uintptr_t>(hw) << std::dec
            << " pid=" << pid << " proc=" << wideToUtf8(processImageNameLower(pid))
            << " cls=" << wideToUtf8(cls)
            << " rect=(" << wr.left << "," << wr.top << "," << wr.right << "," << wr.bottom << ")"
            << " topmost=" << ((ex & WS_EX_TOPMOST) ? 1 : 0)
            << " inJob=" << (isPidInOurJob(pid) ? 1 : 0);
        logLine(oss.str());
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
}

HWND g_jobAnchorHwnd = nullptr;

// If foreground is currently a non-job window, pauses up to 2000 ms without performing ANY operation on any non-job window.
// Returns true if foreground belongs to a job process; false if still a non-job window after 2 seconds (caller marks UNVERIFIED).
// Foreground == NULL (no foreground window at all): asks our own job-owned FGAnchor helper (via its own message loop) to take
// the foreground. Only ever touches the job anchor window; never any non-job window. Returns true once a job window is foreground.
bool recoverNullForegroundViaJobAnchor() {
    if (!g_jobAnchorHwnd || !IsWindow(g_jobAnchorHwnd) || !isHwndInOurJob(g_jobAnchorHwnd)) return false;
    DWORD anchorPid = 0;
    GetWindowThreadProcessId(g_jobAnchorHwnd, &anchorPid);
    if (anchorPid == 0 || !isPidInOurJob(anchorPid)) return false;
    logLine("  [FG-GUARD] Foreground is 0x0 (no foreground window); asking job-owned FGAnchor to take foreground");
    const double end = verify::nowMs() + 1500.0;
    while (verify::nowMs() < end) {
        g_runtime.checkDeadline();
        const HWND cur = GetForegroundWindow();
        if (cur && isHwndInOurJob(cur)) return true;
        if (cur) return false; // a real non-job window took foreground meanwhile: do not touch it, fall back to pause
        AllowSetForegroundWindow(anchorPid);
        SendMessageW(g_jobAnchorHwnd, kMsgHelperCmd, 6, static_cast<LPARAM>(GetCurrentProcessId()));
        SendMessageW(g_jobAnchorHwnd, kMsgHelperCmd, 1, 0);
        if (waitUntil(150.0, [&]() {
                const HWND f = GetForegroundWindow();
                return f != nullptr && isHwndInOurJob(f);
            }, 10.0)) {
            logLine("  [FG-GUARD] Foreground recovered onto job FGAnchor");
            return true;
        }
    }
    return false;
}

bool ensureJobForegroundOrPause() {
    waitUntil(250.0, [&]() { return GetForegroundWindow() != nullptr; }, 10.0);
    HWND fg = GetForegroundWindow();
    if (fg && isHwndInOurJob(fg)) return true;
    if (!fg) {
        if (recoverNullForegroundViaJobAnchor()) return true;
        fg = GetForegroundWindow();
        if (fg && isHwndInOurJob(fg)) return true;
        if (!fg) {
            logLine("  [FG-GUARD] Foreground still 0x0 after FGAnchor attempts -> marking round UNVERIFIED");
            return false;
        }
    }
    std::ostringstream oss;
    oss << "  [FG-GUARD] Foreground is non-job window (hwnd=0x"
        << std::hex << reinterpret_cast<uintptr_t>(fg) << std::dec
        << "); pausing up to 2000 ms without touching non-job window...";
    logLine(oss.str());
    const bool recovered = waitUntil(2000.0, [&]() {
        const HWND cur = GetForegroundWindow();
        return cur != nullptr && isHwndInOurJob(cur);
    }, 25.0);
    if (!recovered) {
        logLine("  [FG-GUARD] Foreground remained non-job window after 2000 ms -> marking round UNVERIFIED");
    }
    return recovered;
}

void grantForegroundToApp(HWND mainHwnd, const std::vector<HWND>& helpers) {
    DWORD appPid = 0;
    if (mainHwnd) GetWindowThreadProcessId(mainHwnd, &appPid);
    if (appPid == 0) return;
    const HWND fg = GetForegroundWindow();
    if (fg && isHwndInOurJob(fg)) {
        bool matchedHelper = false;
        for (HWND h : helpers) {
            if (h && h == fg) {
                SendMessageW(h, kMsgHelperCmd, 6, static_cast<LPARAM>(appPid));
                matchedHelper = true;
                break;
            }
        }
        if (!matchedHelper && g_jobAnchorHwnd && fg == g_jobAnchorHwnd) {
            SendMessageW(g_jobAnchorHwnd, kMsgHelperCmd, 6, static_cast<LPARAM>(appPid));
            matchedHelper = true;
        }
        if (!matchedHelper && fg != mainHwnd) {
            DWORD fgPid = 0;
            const DWORD fgTid = GetWindowThreadProcessId(fg, &fgPid);
            const DWORD selfTid = GetCurrentThreadId();
            if (isPidInOurJob(fgPid) && fgTid != 0 && fgTid != selfTid) {
                const bool attached = (AttachThreadInput(selfTid, fgTid, TRUE) != FALSE);
                AllowSetForegroundWindow(appPid);
                if (attached) AttachThreadInput(selfTid, fgTid, FALSE);
            } else {
                AllowSetForegroundWindow(appPid);
            }
        } else {
            AllowSetForegroundWindow(appPid);
        }
    } else {
        AllowSetForegroundWindow(appPid);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Self-owned helper process: supports solid / max / lwa / ulw / backdrop / dialog modes
// ---------------------------------------------------------------------------------------------------------------------
namespace helper {

struct HelperState {
    HWND hwnd = nullptr;
    HWND ownedDialog = nullptr;
    std::wstring mode;
    COLORREF fill = RGB(73, 166, 217);
    COLORREF keyColor = RGB(255, 0, 255);
    HICON icon = nullptr;
    bool hasPulseDot = false;
    RECT pulseRect{};
    int pulseToggle = 0;
};

HICON makeSolidIcon(COLORREF) {
    // Use a distinct neutral badge icon color so color-rect tracking of flying windows never merges with stationary strip badges.
    constexpr int S = 64;
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = S;
    bi.bV5Height = -S;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x0000FF;
    bi.bV5AlphaMask = 0xFF000000;
    HDC hdc = GetDC(nullptr);
    uint32_t* bits = nullptr;
    HBITMAP hc = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS,
        reinterpret_cast<void**>(&bits), nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!hc || !bits) {
        if (hc) DeleteObject(hc);
        return nullptr;
    }
    const uint32_t argb = 0xFFF4F6FAu;
    for (int i = 0; i < S * S; ++i) bits[i] = argb;
    HBITMAP hm = CreateBitmap(S, S, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = hm;
    ii.hbmColor = hc;
    HICON ico = CreateIconIndirect(&ii);
    DeleteObject(hc);
    DeleteObject(hm);
    return ico;
}

void paintUlwSurface(HWND hwnd, int w, int h) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    uint8_t* bits = nullptr;
    HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, reinterpret_cast<void**>(&bits), nullptr, 0);
    if (dib && bits) {
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                uint8_t* px = bits + (static_cast<size_t>(y) * w + x) * 4;
                // Distinct regions: opaque frame border (green), translucent interior (blue a=160), bottom-right transparent hole (a=0).
                const bool inHole = (x >= w / 2 + 20 && x < w - 20 && y >= h / 2 + 20 && y < h - 20);
                const bool inBorder = (x < 24 || y < 24 || x >= w - 24 || y >= h - 24);
                if (inHole) {
                    px[0] = px[1] = px[2] = px[3] = 0;
                } else if (inBorder) {
                    px[0] = 90; px[1] = 220; px[2] = 60; px[3] = 255;
                } else {
                    const uint8_t a = 160;
                    px[0] = static_cast<uint8_t>((230 * a + 127) / 255);
                    px[1] = static_cast<uint8_t>((130 * a + 127) / 255);
                    px[2] = static_cast<uint8_t>((40 * a + 127) / 255);
                    px[3] = a;
                }
            }
        }
        HGDIOBJ old = SelectObject(mem, dib);
        POINT srcPt{ 0, 0 };
        SIZE sz{ w, h };
        BLENDFUNCTION bf{};
        bf.BlendOp = AC_SRC_OVER;
        bf.SourceConstantAlpha = 255;
        bf.AlphaFormat = AC_SRC_ALPHA;
        UpdateLayeredWindow(hwnd, screen, nullptr, &sz, mem, &srcPt, 0, &bf, ULW_ALPHA);
        SelectObject(mem, old);
        DeleteObject(dib);
    }
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
}

LRESULT CALLBACK wndProc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hw, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hw, msg, wp, lp);
    }
    auto* st = reinterpret_cast<HelperState*>(GetWindowLongPtrW(hw, GWLP_USERDATA));
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT && st && st->mode != L"ulw") {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hw, &ps);
        RECT rc{};
        GetClientRect(hw, &rc);
        if (st->mode == L"lwa") {
            RECT leftRc = rc;
            leftRc.right = (rc.left + rc.right) / 2;
            RECT rightRc = rc;
            rightRc.left = leftRc.right;
            HBRUSH brL = CreateSolidBrush(st->fill);
            HBRUSH brR = CreateSolidBrush(st->keyColor);
            FillRect(dc, &leftRc, brL);
            FillRect(dc, &rightRc, brR);
            DeleteObject(brL);
            DeleteObject(brR);
        } else {
            HBRUSH br = CreateSolidBrush(st->fill);
            FillRect(dc, &rc, br);
            DeleteObject(br);
            if (st->hasPulseDot) {
                const uint8_t d = (st->pulseToggle & 1) ? 4 : 0;
                const COLORREF dotCol = RGB(
                    static_cast<uint8_t>((GetRValue(st->fill) >= 8) ? (GetRValue(st->fill) - d) : (GetRValue(st->fill) + d)),
                    static_cast<uint8_t>((GetGValue(st->fill) >= 8) ? (GetGValue(st->fill) - d) : (GetGValue(st->fill) + d)),
                    static_cast<uint8_t>((GetBValue(st->fill) >= 8) ? (GetBValue(st->fill) - d) : (GetBValue(st->fill) + d)));
                HBRUSH brDot = CreateSolidBrush(dotCol);
                FillRect(dc, &st->pulseRect, brDot);
                DeleteObject(brDot);
            }
            // Draw inner 4 px high-contrast frame marker so edge positions stay razor clear without affecting outer 20 px ring.
            if (st->mode == L"solid" || st->mode == L"max") {
                RECT inner = rc;
                InflateRect(&inner, -2, -2);
                HBRUSH brEdge = CreateSolidBrush(RGB(40, 210, 140));
                FrameRect(dc, &inner, brEdge);
                DeleteObject(brEdge);
            }
        }
        EndPaint(hw, &ps);
        return 0;
    }
    if (msg == kMsgHelperCmd && st) {
        if (wp == 1) {
            SetForegroundWindow(hw);
            SetWindowPos(hw, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        } else if (wp == 2) {
            ShowWindow(hw, SW_SHOWMAXIMIZED);
        } else if (wp == 3) {
            PostMessageW(hw, WM_CLOSE, 0, 0);
        } else if (wp == 4 && !st->ownedDialog) {
            st->ownedDialog = CreateWindowExW(WS_EX_TOOLWINDOW, kHelperClass, L"OwnedDlg",
                WS_POPUP | WS_CAPTION | WS_VISIBLE,
                static_cast<int>(LOWORD(lp)), static_cast<int>(HIWORD(lp)), 240, 160,
                hw, nullptr, GetModuleHandleW(nullptr), st);
        } else if (wp == 5) {
            st->fill = static_cast<COLORREF>(lp);
            st->hasPulseDot = false;
            InvalidateRect(hw, nullptr, TRUE);
            UpdateWindow(hw);
        } else if (wp == 6) {
            AllowSetForegroundWindow(static_cast<DWORD>(lp));
        } else if (wp == 7) {
            // Paint a tiny 6x6 pulse dot at client-mapped screen point lp to prompt DWM/WGC damage outside card/stage regions.
            POINT pt{ static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)) };
            ScreenToClient(hw, &pt);
            st->hasPulseDot = true;
            st->pulseRect = RECT{ pt.x, pt.y, pt.x + 6, pt.y + 6 };
            ++st->pulseToggle;
            InvalidateRect(hw, &st->pulseRect, FALSE);
            UpdateWindow(hw);
        }
        return 1;
    }
    if (msg == WM_CLOSE) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hw, msg, wp, lp);
}

int runHelperMain(const std::wstring& mode, int x, int y, int w, int h, COLORREF fill, const std::wstring& propTag) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kHelperClass;
    RegisterClassExW(&wc);

    HelperState st{};
    st.mode = mode;
    st.fill = fill;

    DWORD style = WS_OVERLAPPEDWINDOW;
    DWORD exStyle = WS_EX_APPWINDOW;
    if (mode == L"lwa" || mode == L"ulw") {
        style = WS_POPUP;
        exStyle |= WS_EX_LAYERED;
    } else if (mode == L"backdrop" || mode == L"anchor") {
        style = WS_POPUP;
        exStyle = WS_EX_TOOLWINDOW | (mode == L"backdrop" ? WS_EX_NOACTIVATE : 0);
    }

    st.hwnd = CreateWindowExW(exStyle, kHelperClass, L"SDP4BHelper", style,
        x, y, w, h, nullptr, nullptr, wc.hInstance, &st);
    if (!st.hwnd) return 5;

    if (mode != L"solid" && mode != L"max") {
        const DWM_WINDOW_CORNER_PREFERENCE pref = DWMWCP_DONOTROUND;
        DwmSetWindowAttribute(st.hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref));
    }

    if (mode == L"lwa") {
        SetLayeredWindowAttributes(st.hwnd, st.keyColor, 178, LWA_ALPHA | LWA_COLORKEY);
        ShowWindow(st.hwnd, SW_SHOWNOACTIVATE);
        UpdateWindow(st.hwnd);
    } else if (mode == L"ulw") {
        ShowWindow(st.hwnd, SW_SHOWNOACTIVATE);
        paintUlwSurface(st.hwnd, w, h);
    } else if (mode == L"max") {
        ShowWindow(st.hwnd, SW_SHOWMAXIMIZED);
        UpdateWindow(st.hwnd);
    } else if (mode == L"anchor") {
        ShowWindow(st.hwnd, SW_SHOWNORMAL);
        SetForegroundWindow(st.hwnd);
        UpdateWindow(st.hwnd);
    } else {
        ShowWindow(st.hwnd, SW_SHOWNOACTIVATE);
        UpdateWindow(st.hwnd);
    }

    st.icon = makeSolidIcon(fill);
    if (st.icon) {
        SendMessageW(st.hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(st.icon));
        SendMessageW(st.hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(st.icon));
    }
    SetPropW(st.hwnd, propTag.c_str(), reinterpret_cast<HANDLE>(1));

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (st.ownedDialog && IsWindow(st.ownedDialog)) DestroyWindow(st.ownedDialog);
    if (st.hwnd && IsWindow(st.hwnd)) DestroyWindow(st.hwnd);
    if (st.icon) DestroyIcon(st.icon);
    return 0;
}

} // namespace helper

struct HelperProcess {
    verify::ScopedChildProcess proc;
    DWORD pid = 0;
    HWND hwnd = nullptr;

    void stop() {
        if (hwnd && IsWindow(hwnd)) {
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            DWORD code = 0;
            verify::waitProcessWithDeadline(proc.processHandle(), 2000.0, g_runtime, code);
        }
        proc.terminateAndClose();
        pid = 0;
        hwnd = nullptr;
    }
};

bool spawnHelper(
    const fs::path& selfExe,
    const std::wstring& mode,
    int x, int y, int w, int h,
    COLORREF fill,
    const std::wstring& tag,
    HelperProcess& out) {
    out.stop();
    if (mode != L"backdrop") {
        AllowSetForegroundWindow(ASFW_ANY);
        const HWND curFg = GetForegroundWindow();
        if (curFg && isHwndInOurJob(curFg)) {
            SendMessageW(curFg, kMsgHelperCmd, 6, static_cast<LPARAM>(ASFW_ANY));
        }
    }
    std::wstringstream cmd;
    cmd << L"\"" << selfExe.wstring() << L"\" --flight-helper " << mode
        << L" " << x << L" " << y << L" " << w << L" " << h
        << L" " << static_cast<unsigned long>(fill)
        << L" " << tag;
    if (!out.proc.spawn(cmd.str(), CREATE_NO_WINDOW)) return false;
    out.pid = GetProcessId(out.proc.processHandle());
    if (!isPidInOurJob(out.pid)) {
        out.stop();
        return false;
    }
    return waitUntil(5000.0, [&]() {
        struct Ctx { DWORD pid; std::wstring prop; HWND found; } ctx{ out.pid, tag, nullptr };
        EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(lp);
            DWORD p = 0;
            GetWindowThreadProcessId(hw, &p);
            if (p != c->pid || !IsWindowVisible(hw)) return TRUE;
            if (GetPropW(hw, c->prop.c_str()) != nullptr) {
                c->found = hw;
                return FALSE;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
        out.hwnd = ctx.found;
        return out.hwnd != nullptr;
    });
}

// ---------------------------------------------------------------------------------------------------------------------
// ROI Monitor Capture via WGC (captures composited screen ROI at native refresh rate, never reads outside ROI)
// ---------------------------------------------------------------------------------------------------------------------
struct RoiFrame {
    double timestampMs = 0.0;
    int width = 0;
    int height = 0;
    std::vector<uint8_t> bgra;
};

class MonitorRoiRecorder {
public:
    ~MonitorRoiRecorder() { stop(); }

    bool start(RECT roi, std::string& outErr) {
        stop();
        roi_ = roi;
        const int w = roi.right - roi.left;
        const int h = roi.bottom - roi.top;
        if (w <= 0 || h <= 0) {
            outErr = "invalid ROI";
            return false;
        }
        constexpr D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0 };
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 1, D3D11_SDK_VERSION,
            &device_, nullptr, &context_);
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 1, D3D11_SDK_VERSION,
                &device_, nullptr, &context_);
        }
        if (FAILED(hr) || !device_) {
            outErr = "D3D11CreateDevice failed";
            return false;
        }
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(device_.As(&mt))) mt->SetMultithreadProtected(TRUE);

        ComPtr<IDXGIDevice> dxgi;
        if (FAILED(device_.As(&dxgi))) { outErr = "IDXGIDevice query failed"; return false; }
        winrt::com_ptr<IInspectable> insp;
        if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), insp.put()))) {
            outErr = "CreateDirect3D11DeviceFromDXGIDevice failed";
            return false;
        }
        rtDevice_ = insp.as<direct3d::IDirect3DDevice>();

        try {
            const HMONITOR mon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
            auto factory = winrt::get_activation_factory<capture::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
            capture::GraphicsCaptureItem item{ nullptr };
            winrt::check_hresult(factory->CreateForMonitor(mon,
                winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(), winrt::put_abi(item)));
            itemSize_ = item.Size();
            if (itemSize_.Width < roi.right || itemSize_.Height < roi.bottom) {
                outErr = "ROI exceeds monitor bounds";
                return false;
            }
            pool_ = capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
                rtDevice_, directx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 4, itemSize_);
            session_ = pool_.CreateCaptureSession(item);
            try { session_.IsCursorCaptureEnabled(false); } catch (...) {}
            try { session_.IsBorderRequired(false); } catch (...) {}
            try { session_.MinUpdateInterval(std::chrono::microseconds(0)); } catch (...) {}
            try { session_.DirtyRegionMode(capture::GraphicsCaptureDirtyRegionMode::ReportOnly); } catch (...) {}

            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = static_cast<UINT>(w);
            sd.Height = static_cast<UINT>(h);
            sd.MipLevels = sd.ArraySize = 1;
            sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(device_->CreateTexture2D(&sd, nullptr, &staging_))) {
                outErr = "staging texture creation failed";
                return false;
            }

            token_ = pool_.FrameArrived([this](const auto& sender, const auto&) { onFrame(sender); });
            session_.StartCapture();
            return true;
        } catch (const winrt::hresult_error& e) {
            outErr = wideToUtf8(std::wstring(e.message()));
            stop();
            return false;
        }
    }

    void stop() {
        try { if (pool_) pool_.FrameArrived(token_); } catch (...) {}
        try { if (session_) session_.Close(); } catch (...) {}
        try { if (pool_) pool_.Close(); } catch (...) {}
        session_ = nullptr;
        pool_ = nullptr;
        staging_.Reset();
        context_.Reset();
        device_.Reset();
    }

    void clearFrames() {
        std::lock_guard<std::mutex> lk(mutex_);
        frames_.clear();
    }

    std::vector<RoiFrame> takeFrames() {
        std::lock_guard<std::mutex> lk(mutex_);
        auto out = std::move(frames_);
        frames_.clear();
        return out;
    }

    size_t frameCount() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return frames_.size();
    }

private:
    void onFrame(const capture::Direct3D11CaptureFramePool& sender) {
        std::unique_lock<std::mutex> capLk(capMutex_);
        for (;;) {
            capture::Direct3D11CaptureFrame frame{ nullptr };
            try { frame = sender.TryGetNextFrame(); } catch (...) { return; }
            if (!frame) return;
            try {
                const double ts = std::chrono::duration<double, std::milli>(frame.SystemRelativeTime()).count();
                auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                ComPtr<ID3D11Texture2D> src;
                if (SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&src)))) {
                    const int w = roi_.right - roi_.left;
                    const int h = roi_.bottom - roi_.top;
                    const D3D11_BOX box{
                        static_cast<UINT>(roi_.left), static_cast<UINT>(roi_.top), 0,
                        static_cast<UINT>(roi_.right), static_cast<UINT>(roi_.bottom), 1
                    };
                    context_->CopySubresourceRegion(staging_.Get(), 0, 0, 0, 0, src.Get(), 0, &box);
                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    if (SUCCEEDED(context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                        RoiFrame rf{};
                        rf.timestampMs = ts;
                        rf.width = w;
                        rf.height = h;
                        const size_t stride = static_cast<size_t>(w) * 4;
                        rf.bgra.resize(stride * h);
                        for (int y = 0; y < h; ++y) {
                            std::memcpy(rf.bgra.data() + y * stride,
                                static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
                                stride);
                        }
                        context_->Unmap(staging_.Get(), 0);
                        std::lock_guard<std::mutex> lk(mutex_);
                        if (!frames_.empty() && rf.timestampMs <= frames_.back().timestampMs) {
                            frames_.back() = std::move(rf);
                        } else {
                            frames_.push_back(std::move(rf));
                        }
                    }
                }
            } catch (...) {}
            try { frame.Close(); } catch (...) {}
        }
    }

    RECT roi_{};
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Texture2D> staging_;
    direct3d::IDirect3DDevice rtDevice_{ nullptr };
    capture::Direct3D11CaptureFramePool pool_{ nullptr };
    capture::GraphicsCaptureSession session_{ nullptr };
    winrt::event_token token_{};
    winrt::Windows::Graphics::SizeInt32 itemSize_{};
    mutable std::mutex capMutex_;
    mutable std::mutex mutex_;
    std::vector<RoiFrame> frames_;
};

// ---------------------------------------------------------------------------------------------------------------------
// Pure pixel & handoff geometry analyzers (also exercised by --self-check-analysis on isolated desktop!)
// ---------------------------------------------------------------------------------------------------------------------
namespace analyzer {

struct BoxBounds {
    bool found = false;
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    int pixelCount = 0;
};

// Locates a solid color marker rect (within per-channel tolerance) in a BGRA buffer.
BoxBounds findColorRect(const RoiFrame& f, uint8_t rTarget, uint8_t gTarget, uint8_t bTarget, int tol = 18, RECT search = {}) {
    if (search.right <= search.left) search = { 0, 0, f.width, f.height };
    const int x0 = std::clamp<int>(search.left, 0, f.width);
    const int y0 = std::clamp<int>(search.top, 0, f.height);
    const int x1 = std::clamp<int>(search.right, x0, f.width);
    const int y1 = std::clamp<int>(search.bottom, y0, f.height);
    int minX = x1, minY = y1, maxX = -1, maxY = -1, count = 0;
    for (int y = y0; y < y1; ++y) {
        const uint8_t* row = f.bgra.data() + static_cast<size_t>(y) * f.width * 4;
        for (int x = x0; x < x1; ++x) {
            const uint8_t b = row[x * 4 + 0];
            const uint8_t g = row[x * 4 + 1];
            const uint8_t r = row[x * 4 + 2];
            if (std::abs(int(r) - int(rTarget)) <= tol &&
                std::abs(int(g) - int(gTarget)) <= tol &&
                std::abs(int(b) - int(bTarget)) <= tol) {
                minX = std::min(minX, x);
                minY = std::min(minY, y);
                maxX = std::max(maxX, x);
                maxY = std::max(maxY, y);
                ++count;
            }
        }
    }
    BoxBounds out{};
    if (count > 0 && maxX >= minX && maxY >= minY) {
        out.found = true;
        out.left = minX;
        out.top = minY;
        out.right = maxX + 1;
        out.bottom = maxY + 1;
        out.pixelCount = count;
    }
    return out;
}

double outerRingMae(const RoiFrame& a, const RoiFrame& b, RECT winRectInRoi, int ringPx = 20) {
    if (a.width != b.width || a.height != b.height || a.bgra.size() != b.bgra.size()) return 255.0;
    const int x0 = std::clamp<int>(winRectInRoi.left - ringPx, 0, a.width);
    const int y0 = std::clamp<int>(winRectInRoi.top - ringPx, 0, a.height);
    const int x1 = std::clamp<int>(winRectInRoi.right + ringPx, x0, a.width);
    const int y1 = std::clamp<int>(winRectInRoi.bottom + ringPx, y0, a.height);
    double sum = 0.0;
    size_t cnt = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            if (x >= winRectInRoi.left && x < winRectInRoi.right &&
                y >= winRectInRoi.top && y < winRectInRoi.bottom) continue;
            const size_t i = (static_cast<size_t>(y) * a.width + x) * 4;
            const int db = std::abs(int(a.bgra[i + 0]) - int(b.bgra[i + 0]));
            const int dg = std::abs(int(a.bgra[i + 1]) - int(b.bgra[i + 1]));
            const int dr = std::abs(int(a.bgra[i + 2]) - int(b.bgra[i + 2]));
            sum += (db + dg + dr) / 3.0;
            ++cnt;
        }
    }
    return cnt > 0 ? (sum / static_cast<double>(cnt)) : 0.0;
}

int maxSingleBlendChannelError(
    const RoiFrame& f,
    RECT sampleRect,
    uint8_t fgR, uint8_t fgG, uint8_t fgB,
    uint8_t bgR, uint8_t bgG, uint8_t bgB,
    double alpha) {
    const int x0 = std::clamp<int>(sampleRect.left, 0, f.width);
    const int y0 = std::clamp<int>(sampleRect.top, 0, f.height);
    const int x1 = std::clamp<int>(sampleRect.right, x0, f.width);
    const int y1 = std::clamp<int>(sampleRect.bottom, y0, f.height);
    const double expR = bgR * (1.0 - alpha) + fgR * alpha;
    const double expG = bgG * (1.0 - alpha) + fgG * alpha;
    const double expB = bgB * (1.0 - alpha) + fgB * alpha;
    int maxErr = 0;
    for (int y = y0; y < y1; ++y) {
        const uint8_t* row = f.bgra.data() + static_cast<size_t>(y) * f.width * 4;
        for (int x = x0; x < x1; ++x) {
            maxErr = std::max(maxErr, static_cast<int>(std::llround(std::fabs(double(row[x * 4 + 0]) - expB))));
            maxErr = std::max(maxErr, static_cast<int>(std::llround(std::fabs(double(row[x * 4 + 1]) - expG))));
            maxErr = std::max(maxErr, static_cast<int>(std::llround(std::fabs(double(row[x * 4 + 2]) - expR))));
        }
    }
    return maxErr;
}

struct SequenceCheckResult {
    bool ok = false;
    int blankFlashFrames = 0;
    int doubleSourceFrames = 0;
    int edgeJumpPx = 0;
    double outerMae = 0.0;
    std::string detail;
};

// Checks a frame sequence spanning transition from settled T0 (before restore) -> T1 (restored under cover) -> T2/T3 (overlay dropped).
SequenceCheckResult checkHandoffFrames(
    const std::vector<RoiFrame>& tailFrames,
    RECT expectedWinInRoi,
    uint8_t winR, uint8_t winG, uint8_t winB,
    uint8_t bgR, uint8_t bgG, uint8_t bgB,
    bool checkRingMae) {
    SequenceCheckResult res{};
    if (tailFrames.size() < 4) {
        res.detail = "insufficient tail frames";
        return res;
    }

    const int cx = (expectedWinInRoi.left + expectedWinInRoi.right) / 2;
    const int cy = (expectedWinInRoi.top + expectedWinInRoi.bottom) / 2;
    const RECT probeRegion{
        std::max<LONG>(0L, expectedWinInRoi.left - 30),
        std::max<LONG>(0L, expectedWinInRoi.top - 30),
        expectedWinInRoi.right + 30,
        expectedWinInRoi.bottom + 30
    };

    for (size_t idx = 0; idx < tailFrames.size(); ++idx) {
        const RoiFrame& f = tailFrames[idx];
        const size_t ci = (static_cast<size_t>(cy) * f.width + cx) * 4;
        const int db = std::abs(int(f.bgra[ci + 0]) - int(bgB));
        const int dg = std::abs(int(f.bgra[ci + 1]) - int(bgG));
        const int dr = std::abs(int(f.bgra[ci + 2]) - int(bgR));
        const int dwR = std::abs(int(f.bgra[ci + 2]) - int(winR));
        const int dwG = std::abs(int(f.bgra[ci + 1]) - int(winG));
        const int dwB = std::abs(int(f.bgra[ci + 0]) - int(winB));

        // If center pixel matches backdrop (blank flash!) or white/black flash instead of expected window interior.
        if ((db <= 6 && dg <= 6 && dr <= 6) || (dwR > 35 && dwG > 35 && dwB > 35)) {
            ++res.blankFlashFrames;
        }
        // Double image: window color appearing significantly outside expectedWinInRoi + 2px margin
        const BoxBounds b = findColorRect(f, winR, winG, winB, 25, probeRegion);
        if (b.found) {
            if (b.left < expectedWinInRoi.left - 2 || b.top < expectedWinInRoi.top - 2 ||
                b.right > expectedWinInRoi.right + 2 || b.bottom > expectedWinInRoi.bottom + 2) {
                ++res.doubleSourceFrames;
            }
        }
    }

    const BoxBounds b0 = findColorRect(tailFrames.front(), winR, winG, winB, 25, probeRegion);
    const BoxBounds bEnd = findColorRect(tailFrames.back(), winR, winG, winB, 25, probeRegion);
    if (!b0.found || !bEnd.found) {
        res.detail = "edge marker missing in T0 or T2 frame";
        return res;
    }
    res.edgeJumpPx = std::max({
        std::abs(bEnd.left - b0.left),
        std::abs(bEnd.top - b0.top),
        std::abs(bEnd.right - b0.right),
        std::abs(bEnd.bottom - b0.bottom)
    });
    if (checkRingMae) {
        res.outerMae = outerRingMae(tailFrames.front(), tailFrames.back(), expectedWinInRoi, 20);
    }

    res.ok = (res.blankFlashFrames == 0) &&
             (res.doubleSourceFrames == 0) &&
             (res.edgeJumpPx <= 1) &&
             (!checkRingMae || res.outerMae <= 3.0);

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2)
        << "blank=" << res.blankFlashFrames
        << " double=" << res.doubleSourceFrames
        << " edgeJump=" << res.edgeJumpPx << "px"
        << " outerMae=" << res.outerMae;
    res.detail = oss.str();
    return res;
}

} // namespace analyzer

// ---------------------------------------------------------------------------------------------------------------------
// Isolated self-check of analysis & counterexample detectors (--self-check-analysis)
// ---------------------------------------------------------------------------------------------------------------------
int runSelfCheckAnalysis() {
    logLine("=== [SelfCheckAnalysis] Positive + Counterexample Analyzer Verification (No Default Desktop Needed) ===");
    const int W = 900, H = 650;
    const RECT winRc{ 50, 50, 850, 600 };
    auto makeFrame = [&](double ts, int offX, int offY, bool blankFlash, bool doubleShadowRing, bool secondShiftedGhost, double blendAlpha) {
        RoiFrame f{};
        f.timestampMs = ts;
        f.width = W;
        f.height = H;
        f.bgra.resize(static_cast<size_t>(W) * H * 4);
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                uint8_t r = 210, g = 212, b = 216;
                const bool inWin = !blankFlash &&
                    (x >= winRc.left + offX && x < winRc.right + offX &&
                     y >= winRc.top + offY && y < winRc.bottom + offY);
                const bool inGhost = secondShiftedGhost &&
                    (x >= winRc.left + 12 && x < winRc.right + 12 &&
                     y >= winRc.top + 8 && y < winRc.bottom + 8);
                if (inWin) {
                    r = static_cast<uint8_t>(std::llround(210 * (1.0 - blendAlpha) + 40 * blendAlpha));
                    g = static_cast<uint8_t>(std::llround(212 * (1.0 - blendAlpha) + 180 * blendAlpha));
                    b = static_cast<uint8_t>(std::llround(216 * (1.0 - blendAlpha) + 220 * blendAlpha));
                } else if (inGhost) {
                    r = 40; g = 180; b = 220;
                } else {
                    const int dOut = std::max({ winRc.left - x, x - winRc.right + 1, winRc.top - y, y - winRc.bottom + 1 });
                    if (dOut > 0 && dOut <= 20) {
                        const int drop = doubleShadowRing ? 48 : 22;
                        r = static_cast<uint8_t>(std::max(0, 210 - drop));
                        g = static_cast<uint8_t>(std::max(0, 212 - drop));
                        b = static_cast<uint8_t>(std::max(0, 216 - drop));
                    }
                }
                const size_t i = (static_cast<size_t>(y) * W + x) * 4;
                f.bgra[i + 0] = b; f.bgra[i + 1] = g; f.bgra[i + 2] = r; f.bgra[i + 3] = 255;
            }
        }
        return f;
    };

    // Positive handoff
    {
        std::vector<RoiFrame> seq{
            makeFrame(0.0, 0, 0, false, false, false, 1.0),
            makeFrame(6.25, 0, 0, false, false, false, 1.0),
            makeFrame(12.5, 0, 0, false, false, false, 1.0),
            makeFrame(18.75, 0, 0, false, false, false, 1.0),
        };
        const auto res = analyzer::checkHandoffFrames(seq, winRc, 40, 180, 220, 210, 212, 216, true);
        recordBool("SC-1 Positive handoff passes (0 blank, 0 double, 0 jump, 0 MAE)", res.ok, res.detail);
    }
    // CEX-A: 1 blank flash frame
    {
        std::vector<RoiFrame> seq{
            makeFrame(0.0, 0, 0, false, false, false, 1.0),
            makeFrame(6.25, 0, 0, true, false, false, 1.0),
            makeFrame(12.5, 0, 0, false, false, false, 1.0),
            makeFrame(18.75, 0, 0, false, false, false, 1.0),
        };
        const auto res = analyzer::checkHandoffFrames(seq, winRc, 40, 180, 220, 210, 212, 216, true);
        recordBool("SC-2 CEX 1-frame blank flash rejected", !res.ok && res.blankFlashFrames == 1, res.detail);
    }
    // CEX-B: double ghost frame
    {
        std::vector<RoiFrame> seq{
            makeFrame(0.0, 0, 0, false, false, false, 1.0),
            makeFrame(6.25, 0, 0, false, false, true, 1.0),
            makeFrame(12.5, 0, 0, false, false, false, 1.0),
            makeFrame(18.75, 0, 0, false, false, false, 1.0),
        };
        const auto res = analyzer::checkHandoffFrames(seq, winRc, 40, 180, 220, 210, 212, 216, true);
        recordBool("SC-3 CEX double-source ghost frame rejected", !res.ok && res.doubleSourceFrames == 1, res.detail);
    }
    // CEX-C: double shadow MAE > 3.0
    {
        std::vector<RoiFrame> seq{
            makeFrame(0.0, 0, 0, false, true, false, 1.0),
            makeFrame(6.25, 0, 0, false, false, false, 1.0),
            makeFrame(12.5, 0, 0, false, false, false, 1.0),
            makeFrame(18.75, 0, 0, false, false, false, 1.0),
        };
        const auto res = analyzer::checkHandoffFrames(seq, winRc, 40, 180, 220, 210, 212, 216, true);
        recordBool("SC-4 CEX double-shadow ring MAE > 3.0 rejected", !res.ok && res.outerMae > 3.0, res.detail);
    }
    // CEX-D: 2 px edge jump
    {
        std::vector<RoiFrame> seq{
            makeFrame(0.0, 2, 0, false, false, false, 1.0),
            makeFrame(6.25, 0, 0, false, false, false, 1.0),
            makeFrame(12.5, 0, 0, false, false, false, 1.0),
            makeFrame(18.75, 0, 0, false, false, false, 1.0),
        };
        const auto res = analyzer::checkHandoffFrames(seq, winRc, 40, 180, 220, 210, 212, 216, false);
        recordBool("SC-5 CEX 2px edge jump rejected", !res.ok && res.edgeJumpPx == 2, res.detail);
    }
    // CEX-E: translucent single-blend vs double-blend (> 3/ch)
    {
        const double singleAlpha = 178.0 / 255.0;
        const double doubleAlpha = 1.0 - (1.0 - singleAlpha) * (1.0 - singleAlpha);
        const RoiFrame goodBlend = makeFrame(0.0, 0, 0, false, false, false, singleAlpha);
        const RoiFrame badBlend = makeFrame(6.25, 0, 0, false, false, false, doubleAlpha);
        const RECT inner{ winRc.left + 40, winRc.top + 40, winRc.right - 40, winRc.bottom - 40 };
        const int errOk = analyzer::maxSingleBlendChannelError(goodBlend, inner, 40, 180, 220, 210, 212, 216, singleAlpha);
        const int errBad = analyzer::maxSingleBlendChannelError(badBlend, inner, 40, 180, 220, 210, 212, 216, singleAlpha);
        recordBool("SC-6 Single-blend <= 3/ch passes and double-blend > 3/ch fails",
            errOk <= 3 && errBad > 3,
            "errOk=" + std::to_string(errOk) + " errBad=" + std::to_string(errBad));
    }
    logLine("SelfCheckAnalysis PASS=" + std::to_string(g_pass) + " FAIL=" + std::to_string(g_fail));
    return g_fail == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------------------------------------------------
// App launching & desktop helpers
// ---------------------------------------------------------------------------------------------------------------------
HWND findMainByTag(const std::wstring& tag) {
    return FindWindowW(L"StageDeckMainWindow", (L"StageDeckMain_" + tag).c_str());
}

bool launchStageDeck(
    const fs::path& exePath,
    const std::wstring& tag,
    const fs::path& journal,
    const fs::path& log,
    const fs::path& watchdogLog,
    const std::vector<DWORD>& allowPids,
    const std::wstring& extraArgs,
    verify::ScopedChildProcess& outProc,
    HWND& outMainHwnd) {
    for (DWORD p : allowPids) {
        if (!isPidInOurJob(p)) {
            logLine("SAFETY_ABORT: refused --allow-pid outside test job pid=" + std::to_string(p));
            return false;
        }
    }

    const std::wstring readyName = L"Local\\SDP4BFlightReady_" + tag;
    HANDLE readyEvt = CreateEventW(nullptr, TRUE, FALSE, readyName.c_str());
    if (!readyEvt) return false;

    std::wstringstream cmd;
    cmd << L"\"" << exePath.wstring() << L"\""
        << L" --strip --no-tray --no-hotkey"
        << L" --instance-tag " << tag
        << L" --journal \"" << journal.wstring() << L"\""
        << L" --log \"" << log.wstring() << L"\""
        << L" --watchdog-log \"" << watchdogLog.wstring() << L"\""
        << L" --ready-event \"" << readyName << L"\"";
    for (DWORD p : allowPids) cmd << L" --allow-pid " << p;
    if (!extraArgs.empty()) cmd << L" " << extraArgs;

    if (!outProc.spawn(cmd.str(), CREATE_NO_WINDOW)) {
        CloseHandle(readyEvt);
        return false;
    }
    HANDLE hs[2]{ readyEvt, outProc.processHandle() };
    bool ready = false;
    const double end = verify::nowMs() + 10000.0;
    while (verify::nowMs() < end) {
        g_runtime.checkDeadline();
        const DWORD rc = WaitForMultipleObjects(2, hs, FALSE, 50);
        if (rc == WAIT_OBJECT_0) { ready = true; break; }
        if (rc == WAIT_OBJECT_0 + 1) break;
    }
    CloseHandle(readyEvt);
    if (!ready) return false;
    outMainHwnd = findMainByTag(tag);
    if (!outMainHwnd) return false;
    DWORD mainPid = 0;
    GetWindowThreadProcessId(outMainHwnd, &mainPid);
    return mainPid == GetProcessId(outProc.processHandle()) && isPidInOurJob(mainPid);
}

void closeAppCleanly(verify::ScopedChildProcess& proc, HWND mainHwnd) {
    if (mainHwnd && IsWindow(mainHwnd)) {
        PostMessageW(mainHwnd, WM_CLOSE, 0, 0);
        DWORD code = 0;
        verify::waitProcessWithDeadline(proc.processHandle(), 5000.0, g_runtime, code);
    }
    proc.terminateAndClose();
}

bool waitSettledFlight(HWND mainHwnd, uint64_t minTx = 0, double timeoutMs = 2500.0) {
    return waitUntil(timeoutMs, [&]() {
        const LRESULT active = SendMessageW(mainHwnd, kMsgTestFlightQuery, 1, 0);
        const LRESULT shown = SendMessageW(mainHwnd, kMsgTestFlightQuery, 4, 0);
        const LRESULT doneTx = SendMessageW(mainHwnd, kMsgTestFlightQuery, 5, 0);
        return active == 0 && shown == 0 && static_cast<uint64_t>(doneTx) >= minTx;
    });
}

void pulseCornerForWgc(HWND bgHwnd, int screenX, int screenY) {
    if (!bgHwnd || !IsWindow(bgHwnd) || !isHwndInOurJob(bgHwnd)) return;
    SendMessageW(bgHwnd, kMsgHelperCmd, 7, MAKELPARAM(screenX, screenY));
}

bool waitEdgeForegroundAndGiveToHelper(HWND targetHwnd) {
    if (!isHwndInOurJob(targetHwnd)) {
        logLine("SAFETY_ABORT: refused waitEdgeForeground on non-job window");
        return false;
    }
    if (GetForegroundWindow() == targetHwnd) return true;
    if (!ensureJobForegroundOrPause()) return false;
    const HWND fg = GetForegroundWindow();
    if (!fg || !isHwndInOurJob(fg)) return false;

    DWORD targetPid = 0;
    GetWindowThreadProcessId(targetHwnd, &targetPid);
    AllowSetForegroundWindow(targetPid);
    SendMessageW(fg, kMsgHelperCmd, 6, static_cast<LPARAM>(targetPid));
    const DWORD selfTid = GetCurrentThreadId();
    const DWORD fgTid = GetWindowThreadProcessId(fg, nullptr);
    bool attached = false;
    if (fgTid != 0 && fgTid != selfTid) attached = AttachThreadInput(selfTid, fgTid, TRUE) != FALSE;
    BringWindowToTop(targetHwnd);
    SetForegroundWindow(targetHwnd);
    if (attached) AttachThreadInput(selfTid, fgTid, FALSE);
    SendMessageW(targetHwnd, kMsgHelperCmd, 1, 0);
    return waitUntil(1200.0, [&]() { return GetForegroundWindow() == targetHwnd; });
}

void parkForegroundOnJobAnchor() {
    if (g_jobAnchorHwnd && IsWindow(g_jobAnchorHwnd) && isHwndInOurJob(g_jobAnchorHwnd)) {
        waitEdgeForegroundAndGiveToHelper(g_jobAnchorHwnd);
    }
}

bool isWindowCurrentlyOnStage(HWND mainHwnd, HWND targetHwnd) {
    if (!mainHwnd || !targetHwnd) return false;
    const LRESULT stageGid = SendMessageW(mainHwnd, kMsgTestFlightQuery, 7, 0);
    const LRESULT targetGid = SendMessageW(mainHwnd, kMsgTestFlightQuery, 13, reinterpret_cast<LPARAM>(targetHwnd));
    return stageGid != 0 && stageGid == targetGid;
}

bool sendClickAndWaitSettle(
    HWND mainHwnd,
    HWND cardHwnd,
    uint64_t prevTx,
    const std::vector<HWND>& helpers = {}) {
    if (cardHwnd && !isHwndInOurJob(cardHwnd)) {
        logLine("SAFETY_ABORT: refused click target outside test job");
        return false;
    }
    grantForegroundToApp(mainHwnd, helpers);
    if (SendMessageW(mainHwnd, kMsgTestClickGroup, 0, reinterpret_cast<LPARAM>(cardHwnd)) != 1) return false;
    return waitSettledFlight(mainHwnd, prevTx + 1, 2500.0);
}

bool ensureWindowOnStage(HWND mainHwnd, HWND targetHwnd, const std::vector<HWND>& helpers) {
    if (isWindowCurrentlyOnStage(mainHwnd, targetHwnd)) {
        return waitSettledFlight(mainHwnd, 0, 2500.0);
    }
    const uint64_t prevTx = static_cast<uint64_t>(SendMessageW(mainHwnd, kMsgTestFlightQuery, 5, 0));
    return sendClickAndWaitSettle(mainHwnd, targetHwnd, prevTx, helpers);
}

void logRoiPixelStats(
    const char* tag,
    const RoiFrame& f,
    uint8_t tgtR,
    uint8_t tgtG,
    uint8_t tgtB,
    int tol,
    POINT samplePt1,
    POINT samplePt2) {
    if (f.width <= 0 || f.height <= 0 || f.bgra.empty()) return;
    const auto box = analyzer::findColorRect(f, tgtR, tgtG, tgtB, tol, { 0, 0, f.width, f.height });
    auto sampleAt = [&](POINT pt) -> std::string {
        const int x = std::clamp<int>(pt.x, 0, f.width - 1);
        const int y = std::clamp<int>(pt.y, 0, f.height - 1);
        const size_t idx = (static_cast<size_t>(y) * f.width + x) * 4;
        std::ostringstream s;
        s << "(" << x << "," << y << ")=RGB("
          << int(f.bgra[idx + 2]) << "," << int(f.bgra[idx + 1]) << "," << int(f.bgra[idx + 0]) << ")";
        return s.str();
    };
    std::ostringstream oss;
    oss << "  [PIXEL-STAT " << tag << "] frame=" << f.width << "x" << f.height
        << " targetRGB=(" << int(tgtR) << "," << int(tgtG) << "," << int(tgtB) << ")"
        << " matchedPx=" << box.pixelCount;
    if (box.found) {
        oss << " bbox=(" << box.left << "," << box.top << "," << box.right << "," << box.bottom << ")";
    } else {
        oss << " bbox=none";
    }
    oss << " " << sampleAt(samplePt1) << " " << sampleAt(samplePt2);
    logLine(oss.str());
}

// ---------------------------------------------------------------------------------------------------------------------
// Case 1: PH4B.release
// ---------------------------------------------------------------------------------------------------------------------
void runCaseRelease(const fs::path& releaseExe, const fs::path& selfExe, const fs::path& evDir) {
    g_runtime.setCaseDeadline("PH4B.release", 40.0);
    logLine("\n=== [PH4B.release] Release StageDeck.exe excludes test hooks & keeps WDA_EXCLUDEFROMCAPTURE ===");
    const std::array<std::wstring, 11> badFlags{
        L"--test-flight-linear",
        L"--test-flight-duration-scale 1.2",
        L"--test-flight-delay-outgoing",
        L"--test-flight-drop-velocity",
        L"--test-flight-keep-shadow",
        L"--test-flight-early-drop",
        L"--test-flight-offset-px 2",
        L"--test-flight-double-blend",
        L"--test-isolated-no-fg",
        L"--crash-point mid_flight",
        L"--crash-point after_restore_overlay",
    };
    bool all64 = true;
    for (const auto& f : badFlags) {
        verify::ScopedChildProcess p;
        DWORD code = 999;
        bool ok = p.spawn(L"\"" + releaseExe.wstring() + L"\" " + f, CREATE_NO_WINDOW);
        if (ok) {
            ok = verify::waitProcessWithDeadline(p.processHandle(), 4000.0, g_runtime, code) == verify::WaitProcessResult::Exited &&
                 code == 64;
        }
        all64 = all64 && ok;
    }
    recordBool("PH4B.release.switches StageDeck.exe rejects all test flight switches with exit 64", all64);

    HelperProcess h1;
    const bool hOk = spawnHelper(selfExe, L"solid", 800, 300, 600, 450, RGB(80, 170, 220), L"RelH1", h1);
    if (!hOk) {
        recordBool("PH4B.release.helper", false);
        g_runtime.clearCaseDeadline();
        return;
    }
    verify::ScopedChildProcess rel;
    HWND mainHwnd = nullptr;
    const bool started = launchStageDeck(
        releaseExe, L"p4b_rel", evDir / L"p4b_rel_j.txt", evDir / L"p4b_rel.log", evDir / L"p4b_rel_wd.log",
        { h1.pid }, L"--strip-mode always --dry-run --no-watchdog", rel, mainHwnd);
    const DWORD pid = started ? GetProcessId(rel.processHandle()) : 0;

    HWND stripOv = nullptr, flightOv = nullptr;
    if (pid) {
        waitUntil(2000.0, [&]() {
            struct Ctx { DWORD pid; HWND s; HWND f; } ctx{ pid, nullptr, nullptr };
            EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<Ctx*>(lp);
                DWORD p = 0;
                GetWindowThreadProcessId(hw, &p);
                if (p != c->pid) return TRUE;
                wchar_t cls[64]{};
                GetClassNameW(hw, cls, 64);
                if (std::wcscmp(cls, L"StageDeckStripOverlay") == 0) c->s = hw;
                else if (std::wcscmp(cls, L"StageDeckFlightOverlay") == 0) c->f = hw;
                return TRUE;
            }, reinterpret_cast<LPARAM>(&ctx));
            stripOv = ctx.s;
            flightOv = ctx.f;
            return stripOv != nullptr && flightOv != nullptr;
        });
    }
    DWORD affS = 0, affF = 0;
    const BOOL gotS = stripOv ? GetWindowDisplayAffinity(stripOv, &affS) : FALSE;
    const BOOL gotF = flightOv ? GetWindowDisplayAffinity(flightOv, &affF) : FALSE;
    closeAppCleanly(rel, mainHwnd);
    h1.stop();
    recordBool("PH4B.release.affinity Strip & Flight overlays keep WDA_EXCLUDEFROMCAPTURE (0x11)",
        started && gotS && affS == 0x11 && gotF && affF == 0x11);
    g_runtime.clearCaseDeadline();
}

// ---------------------------------------------------------------------------------------------------------------------
// Case 2: PH4B.launch (5 rounds WGC >= 60 fps curve + checkpoints + collinearity + slot invariants)
// ---------------------------------------------------------------------------------------------------------------------
void runCaseLaunch(const fs::path& testExe, const fs::path& selfExe, const fs::path& evDir) {
    g_runtime.setCaseDeadline("PH4B.launch", 90.0);
    logLine("\n=== [PH4B.launch] 5-Round WGC Capture of 430 ms launch Curve & Card Strip Consistency ===");
    const int stageX = 900, stageY = 260, stageW = 1000, stageH = 720;
    const int monH = std::max<int>(1080, GetSystemMetrics(SM_CYSCREEN));
    const int roiBottom = std::min<int>(monH, std::max<int>(stageY + stageH + 60, 1440));
    HelperProcess backdrop, ha, hb, hc;
    if (!spawnHelper(selfExe, L"backdrop", 0, 0, stageX + stageW + 80, roiBottom + 40, RGB(210, 212, 216), L"LBg", backdrop) ||
        !spawnHelper(selfExe, L"solid", stageX, stageY, stageW, stageH, RGB(40, 180, 220), L"LA", ha) ||
        !spawnHelper(selfExe, L"solid", stageX, stageY, stageW, stageH, RGB(220, 110, 70), L"LB", hb) ||
        !spawnHelper(selfExe, L"solid", stageX, stageY, stageW, stageH, RGB(120, 195, 85), L"LC", hc)) {
        recordBool("PH4B.launch.helpers", false);
        parkForegroundOnJobAnchor();
        ha.stop(); hb.stop(); hc.stop(); backdrop.stop();
        g_runtime.clearCaseDeadline();
        return;
    }

    // Z-order from bottom to top: backdrop -> hb -> hc -> ha.
    // EnumWindows visits top-to-bottom (ha onStage=1, then hc inserted at front -> {hc}, then hb inserted at front -> {hb, hc}).
    // This places hb in Slot 0 (top slot) and hc in Slot 1 (bottom slot), so hb/ha swap between Slot 0 and Stage without crossing Slot 1!
    SetWindowPos(backdrop.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(hb.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(hc.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(ha.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (!waitEdgeForegroundAndGiveToHelper(ha.hwnd)) {
        record("PH4B.launch.5runs 430ms+-5% & checkpoints <= 1 frame across 5 rounds",
            Verdict::Unverified, "前台为非作业窗口且等待 2 秒未恢复");
        record("PH4B.launch.otherSlot Uninvolved strip card stayed at slot left=36+-2 px",
            Verdict::Unverified, "前台为非作业窗口且等待 2 秒未恢复");
        parkForegroundOnJobAnchor();
        ha.stop(); hb.stop(); hc.stop(); backdrop.stop();
        g_runtime.clearCaseDeadline();
        return;
    }
    verify::ScopedChildProcess app;
    HWND mainHwnd = nullptr;
    if (!launchStageDeck(testExe, L"p4b_launch", evDir / L"p4b_launch_j.txt", evDir / L"p4b_launch.log",
            evDir / L"p4b_launch_wd.log", { ha.pid, hb.pid, hc.pid },
            L"--strip-mode always --enable-hide --test-no-mouse-hook --test-allow-overlay-capture", app, mainHwnd)) {
        recordBool("PH4B.launch.start", false);
        parkForegroundOnJobAnchor();
        ha.stop(); hb.stop(); hc.stop(); backdrop.stop();
        g_runtime.clearCaseDeadline();
        return;
    }

    // Wait until hb and hc are hidden cleanly and stage has ha
    const bool trackedOk = waitUntil(3000.0, [&]() {
        return SendMessageW(mainHwnd, kMsgTestQuery, 1, 0) >= 3 &&
               SendMessageW(mainHwnd, kMsgTestQuery, 2, 0) >= 2;
    });
    const LRESULT trackedN = SendMessageW(mainHwnd, kMsgTestQuery, 1, 0);
    const LRESULT hiddenN  = SendMessageW(mainHwnd, kMsgTestQuery, 2, 0);
    logLine("  tracked=" + std::to_string(trackedN) + " hidden=" + std::to_string(hiddenN));
    if (!trackedOk) {
        recordBool("PH4B.launch.tracked", false,
            "tracked=" + std::to_string(trackedN) + " hidden=" + std::to_string(hiddenN));
    }

    const RECT roi{ 0, 0, stageX + stageW + 60, roiBottom };
    MonitorRoiRecorder rec;
    std::string wgcErr;
    if (!rec.start(roi, wgcErr)) {
        recordBool("PH4B.launch.wgc", false, wgcErr);
        closeAppCleanly(app, mainHwnd);
        parkForegroundOnJobAnchor();
        ha.stop(); hb.stop(); hc.stop(); backdrop.stop();
        g_runtime.clearCaseDeadline();
        return;
    }

    std::ofstream csv(evDir / L"phase4_launch_curves.csv");
    csv << "run,tsMs,rightEdgePx,leftEdgePx\n";

    std::vector<CurveAnalysisResult> curveResults;
    std::vector<IntervalStats> intervalStats;
    std::vector<RoiFrame> lastRunFrames;
    HWND targets[2]{ hb.hwnd, ha.hwnd };
    uint8_t tgtR[2]{ 220, 40 };
    uint8_t tgtG[2]{ 110, 180 };
    uint8_t tgtB[2]{ 70, 220 };
    const std::vector<HWND> launchHelpers{ ha.hwnd, hb.hwnd, hc.hwnd };
    bool abortedByNonJobFg = false;

    logVisibleWindowsInRect("launch.stripBand", RECT{ 0, 0, 500, roi.bottom });

    for (int run = 0; run < 5; ++run) {
        if (!ensureJobForegroundOrPause()) {
            abortedByNonJobFg = true;
            break;
        }
        const int which = run % 2;
        const HWND nextHwnd = targets[which];
        const uint64_t prevTx = static_cast<uint64_t>(SendMessageW(mainHwnd, kMsgTestFlightQuery, 5, 0));

        rec.clearFrames();
        // Pulse 6x6 corner dot inside LBg outside card/stage regions to collect real 160 Hz WGC pre-motion baseline frames.
        for (int p = 0; p < 3; ++p) {
            pulseCornerForWgc(backdrop.hwnd, roi.right - 12, roi.bottom - 12);
            waitSleep(8.0);
        }
        if (!ensureJobForegroundOrPause()) {
            abortedByNonJobFg = true;
            break;
        }
        grantForegroundToApp(mainHwnd, launchHelpers);
        const bool clicked = SendMessageW(mainHwnd, kMsgTestClickGroup, 0, reinterpret_cast<LPARAM>(nextHwnd)) == 1;
        const bool settled = clicked && waitSettledFlight(mainHwnd, prevTx + 1, 2500.0);
        for (int p = 0; p < 3; ++p) {
            waitSleep(8.0);
            pulseCornerForWgc(backdrop.hwnd, roi.right - 12, roi.bottom - 12);
        }
        waitSleep(16.0);

        const auto frames = rec.takeFrames();
        if (!frames.empty()) lastRunFrames = frames;
        if (run == 0 && frames.size() >= 3) {
            logRoiPixelStats("launch.run1.pre", frames.front(), tgtR[which], tgtG[which], tgtB[which], 22, { 150, 950 }, { 324, 950 });
            logRoiPixelStats("launch.run1.midFlight", frames[frames.size() / 2], tgtR[which], tgtG[which], tgtB[which], 22, { 325, 950 }, { 150, 1200 });
            logRoiPixelStats("launch.run1.landed", frames.back(), tgtR[which], tgtG[which], tgtB[which], 22, { 150, 1200 }, { 1300, 600 });
        }
        std::vector<FrameSample> rightSamples;
        rightSamples.reserve(frames.size());
        int minObservedLeft = 99999;
        for (const auto& f : frames) {
            const auto b = analyzer::findColorRect(f, tgtR[which], tgtG[which], tgtB[which], 22, { 0, 0, roi.right, roi.bottom });
            if (b.found) {
                minObservedLeft = std::min(minObservedLeft, b.left);
                rightSamples.push_back({ f.timestampMs, static_cast<double>(b.right) });
                csv << run << "," << std::fixed << std::setprecision(4) << f.timestampMs << "," << b.right << "," << b.left << "\n";
            }
        }
        const CurveAnalysisResult car = analyzeCurveFromData(
            rightSamples, motion::kDefaultMotion.launch, 1.0, 500.0, 3.0, 60.0, false, 0.0, 1.0);
        curveResults.push_back(car);
        intervalStats.push_back(car.activeIntervals);
        const double t95 = solveSpecProgressTime(motion::kDefaultMotion.launch, 0.95);
        const double t99 = solveSpecProgressTime(motion::kDefaultMotion.launch, 0.99);
        logLine("  [Run " + std::to_string(run + 1) + "] settled=" + std::to_string(settled ? 1 : 0) +
            " verdict=" + verdictStr(car.verdict) +
            " reason=\"" + car.reason + "\"" +
            " samples=" + std::to_string(rightSamples.size()) +
            " minLeft=" + std::to_string(minObservedLeft) +
            " dur=" + std::to_string(car.measuredDurationMs) + "ms" +
            " maxCpErr=" + std::to_string(car.maxAbsCheckpointErrMs) + "ms" +
            " exp95=" + std::to_string(t95) + "ms exp99=" + std::to_string(t99) + "ms" +
            " fps=" + std::to_string(car.effectiveFps));
        waitUntil(1000.0, [&]() { return GetForegroundWindow() == nextHwnd; });
    }

    if (abortedByNonJobFg) {
        record("PH4B.launch.5runs 430ms+-5% & checkpoints <= 1 frame across 5 rounds",
            Verdict::Unverified, "测试执行中前台变为非作业窗口且等待 2 秒未恢复");
        record("PH4B.launch.otherSlot Uninvolved strip card stayed at slot left=36+-2 px",
            Verdict::Unverified, "测试执行中前台变为非作业窗口且等待 2 秒未恢复");
    } else {
        const FiveRunSummary sum = aggregateFiveRuns(curveResults, intervalStats);
        record("PH4B.launch.5runs 430ms+-5% & checkpoints <= 1 frame across 5 rounds",
            sum.verdict,
            "worstMaxCpErr=" + std::to_string(sum.worstMaxCheckpointErrMs) +
            "ms worstDurErr=" + std::to_string(sum.worstAbsDurationErrPct) +
            "% lowestFps=" + std::to_string(sum.lowestEffectiveFps));

        // Confirm uninvolved strip card (hc in slot 1) stayed fixed in slot both mid-flight and after landing (left=36+-2 px).
        bool slot1Intact = false;
        std::string slot1Detail;
        if (lastRunFrames.size() >= 3) {
            const auto& midF = lastRunFrames[lastRunFrames.size() / 2];
            const auto& endF = lastRunFrames.back();
            const auto cMid = analyzer::findColorRect(midF, 120, 195, 85, 25, { 0, 0, 450, roi.bottom });
            const auto cEnd = analyzer::findColorRect(endF, 120, 195, 85, 25, { 0, 0, 450, roi.bottom });
            slot1Intact = cMid.found && cEnd.found && std::abs(cMid.left - 38) <= 6 && std::abs(cEnd.left - 38) <= 6;
            slot1Detail = "midFound=" + std::to_string(cMid.found ? 1 : 0) +
                " midLeft=" + std::to_string(cMid.left) +
                " endFound=" + std::to_string(cEnd.found ? 1 : 0) +
                " endLeft=" + std::to_string(cEnd.left) +
                " endTop=" + std::to_string(cEnd.top) +
                " endPx=" + std::to_string(cEnd.pixelCount);
        }
        recordBool("PH4B.launch.otherSlot Uninvolved strip card stayed at slot left=36+-2 px", slot1Intact, slot1Detail);
    }

    rec.stop();
    closeAppCleanly(app, mainHwnd);
    parkForegroundOnJobAnchor();
    ha.stop(); hb.stop(); hc.stop(); backdrop.stop();
    g_runtime.clearCaseDeadline();
}

// ---------------------------------------------------------------------------------------------------------------------
// Lightweight center-pixel WGC sampler for self-launched Edge wake latency check
// ---------------------------------------------------------------------------------------------------------------------
class EdgeCenterSampler {
public:
    ~EdgeCenterSampler() { stop(); }

    bool start(HWND hwnd) {
        stop();
        constexpr D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0 };
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 1,
                D3D11_SDK_VERSION, &device_, nullptr, &context_))) {
            return false;
        }
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(device_.As(&mt))) mt->SetMultithreadProtected(TRUE);
        ComPtr<IDXGIDevice> dxgi;
        device_.As(&dxgi);
        winrt::com_ptr<IInspectable> insp;
        if (!dxgi || FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), insp.put()))) return false;
        rtDevice_ = insp.as<direct3d::IDirect3DDevice>();
        try {
            auto factory = winrt::get_activation_factory<capture::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
            capture::GraphicsCaptureItem item{ nullptr };
            winrt::check_hresult(factory->CreateForWindow(hwnd,
                winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(), winrt::put_abi(item)));
            size_ = item.Size();
            pool_ = capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
                rtDevice_, directx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 3, size_);
            session_ = pool_.CreateCaptureSession(item);
            try { session_.IsCursorCaptureEnabled(false); } catch (...) {}
            try { session_.IsBorderRequired(false); } catch (...) {}
            try { session_.MinUpdateInterval(std::chrono::microseconds(0)); } catch (...) {}
            token_ = pool_.FrameArrived([this](const auto& p, const auto&) { onFrame(p); });
            session_.StartCapture();
            return true;
        } catch (...) {
            stop();
            return false;
        }
    }

    void stop() {
        try { if (pool_) pool_.FrameArrived(token_); } catch (...) {}
        try { if (session_) session_.Close(); } catch (...) {}
        try { if (pool_) pool_.Close(); } catch (...) {}
        session_ = nullptr;
        pool_ = nullptr;
        staging_.Reset();
        context_.Reset();
        device_.Reset();
    }

    double lastChangeMs() const {
        std::lock_guard<std::mutex> lk(mu_);
        return lastChangeMs_;
    }

    bool firstChangeAfter(double t0, double& outTs) const {
        std::lock_guard<std::mutex> lk(mu_);
        const Sample* ref = nullptr;
        for (const auto& s : samples_) {
            if (s.ts <= t0) ref = &s;
            else if (ref && (std::abs(s.r - ref->r) + std::abs(s.g - ref->g) + std::abs(s.b - ref->b)) > 30) {
                outTs = s.ts;
                return true;
            }
        }
        return false;
    }

private:
    struct Sample { double ts; int r, g, b; };

    void onFrame(const capture::Direct3D11CaptureFramePool& sender) {
        for (;;) {
            capture::Direct3D11CaptureFrame frame{ nullptr };
            try { frame = sender.TryGetNextFrame(); } catch (...) { return; }
            if (!frame) return;
            try {
                const auto sz = frame.ContentSize();
                const double ts = verify::nowMs();
                if (sz.Width != size_.Width || sz.Height != size_.Height) {
                    size_ = sz;
                    pool_.Recreate(rtDevice_, directx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 3, size_);
                    frame.Close();
                    continue;
                }
                auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                ComPtr<ID3D11Texture2D> tex;
                winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(&tex)));
                constexpr UINT kBox = 16;
                if (!staging_) {
                    D3D11_TEXTURE2D_DESC d{};
                    d.Width = kBox; d.Height = kBox; d.MipLevels = d.ArraySize = 1;
                    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
                    d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    winrt::check_hresult(device_->CreateTexture2D(&d, nullptr, &staging_));
                }
                const UINT cx = static_cast<UINT>(sz.Width) / 2;
                const UINT cy = static_cast<UINT>(sz.Height) / 2;
                const D3D11_BOX box{ cx - kBox / 2, cy - kBox / 2, 0, cx + kBox / 2, cy + kBox / 2, 1 };
                context_->CopySubresourceRegion(staging_.Get(), 0, 0, 0, 0, tex.Get(), 0, &box);
                D3D11_MAPPED_SUBRESOURCE mp{};
                if (SUCCEEDED(context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &mp))) {
                    long r = 0, g = 0, b = 0;
                    for (UINT y = 0; y < kBox; ++y) {
                        const uint8_t* row = static_cast<const uint8_t*>(mp.pData) + y * mp.RowPitch;
                        for (UINT x = 0; x < kBox; ++x) {
                            b += row[x * 4]; g += row[x * 4 + 1]; r += row[x * 4 + 2];
                        }
                    }
                    context_->Unmap(staging_.Get(), 0);
                    const int n = kBox * kBox;
                    const Sample s{ ts, static_cast<int>(r / n), static_cast<int>(g / n), static_cast<int>(b / n) };
                    std::lock_guard<std::mutex> lk(mu_);
                    if (!samples_.empty()) {
                        const auto& p = samples_.back();
                        if ((std::abs(s.r - p.r) + std::abs(s.g - p.g) + std::abs(s.b - p.b)) > 30) lastChangeMs_ = ts;
                    }
                    samples_.push_back(s);
                }
            } catch (...) {}
            try { frame.Close(); } catch (...) {}
        }
    }

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Texture2D> staging_;
    direct3d::IDirect3DDevice rtDevice_{ nullptr };
    capture::Direct3D11CaptureFramePool pool_{ nullptr };
    capture::GraphicsCaptureSession session_{ nullptr };
    winrt::event_token token_{};
    winrt::Windows::Graphics::SizeInt32 size_{};
    mutable std::mutex mu_;
    std::vector<Sample> samples_;
    double lastChangeMs_ = 0.0;
};

// ---------------------------------------------------------------------------------------------------------------------
// Case 3: PH4B.handoff (Normal 20x, Max 20x, LWA 20x light+dark, ULW 20x light+dark, Edge 20x)
// ---------------------------------------------------------------------------------------------------------------------
void runCaseHandoff(const fs::path& testExe, const fs::path& selfExe, const fs::path& evDir) {
    g_runtime.setCaseDeadline("PH4B.handoff", 300.0);
    logLine("\n=== [PH4B.handoff] Same-Frame Handoff Across Normal/Max/LWA/ULW/Edge ===");

    const int stageX = 860, stageY = 220, stageW = 800, stageH = 550;
    HelperProcess bg, normA, normB, lwaWin, ulwWin, maxWin;
    if (!spawnHelper(selfExe, L"backdrop", stageX - 80, stageY - 80, stageW + 160, stageH + 160, RGB(210, 212, 216), L"HBg", bg) ||
        !spawnHelper(selfExe, L"solid", stageX, stageY, stageW, stageH, RGB(40, 180, 220), L"HN1", normA) ||
        !spawnHelper(selfExe, L"solid", stageX, stageY, stageW, stageH, RGB(220, 120, 60), L"HN2", normB) ||
        !spawnHelper(selfExe, L"lwa", stageX, stageY, stageW, stageH, RGB(40, 190, 210), L"HLWA", lwaWin) ||
        !spawnHelper(selfExe, L"ulw", stageX, stageY, stageW, stageH, RGB(60, 220, 120), L"HULW", ulwWin) ||
        !spawnHelper(selfExe, L"max", 100, 100, 900, 600, RGB(150, 90, 210), L"HMAX", maxWin)) {
        recordBool("PH4B.handoff.helpers", false);
        normA.stop(); normB.stop(); lwaWin.stop(); ulwWin.stop(); maxWin.stop(); bg.stop();
        g_runtime.clearCaseDeadline();
        return;
    }

    SetWindowPos(bg.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(maxWin.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(ulwWin.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(lwaWin.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(normA.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(normB.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (!waitEdgeForegroundAndGiveToHelper(normB.hwnd)) {
        for (const char* lbl : {
                "PH4B.handoff.normal Normal window 20x",
                "PH4B.handoff.max Maximized window 20x",
                "PH4B.handoff.lwa LWA light+dark single-blend + colorKey hole 20x",
                "PH4B.handoff.ulw ULW light+dark single-blend + no-LWA 20x",
                "PH4B.handoff.edge Self-launched Edge 20x frozen>=1s + wake<=430ms",
                "PH4B.handoff.uwp UWP controlled sample" }) {
            record(lbl, Verdict::Unverified, "前台为非作业窗口且等待 2 秒未恢复");
        }
        parkForegroundOnJobAnchor();
        normA.stop(); normB.stop(); lwaWin.stop(); ulwWin.stop(); maxWin.stop(); bg.stop();
        g_runtime.clearCaseDeadline();
        return;
    }
    verify::ScopedChildProcess app;
    HWND mainHwnd = nullptr;
    if (!launchStageDeck(testExe, L"p4b_handoff", evDir / L"p4b_handoff_j.txt", evDir / L"p4b_handoff.log",
            evDir / L"p4b_handoff_wd.log", { normA.pid, normB.pid, lwaWin.pid, ulwWin.pid, maxWin.pid },
            L"--strip-mode always --enable-hide --test-no-mouse-hook --test-allow-overlay-capture", app, mainHwnd)) {
        recordBool("PH4B.handoff.start", false);
        parkForegroundOnJobAnchor();
        normA.stop(); normB.stop(); lwaWin.stop(); ulwWin.stop(); maxWin.stop(); bg.stop();
        g_runtime.clearCaseDeadline();
        return;
    }
    waitUntil(3000.0, [&]() { return SendMessageW(mainHwnd, kMsgTestQuery, 2, 0) >= 4; });

    MonitorRoiRecorder rec;
    std::string err;
    const RECT roi{ stageX - 40, stageY - 40, stageX + stageW + 40, stageY + stageH + 40 };
    if (!rec.start(roi, err)) {
        recordBool("PH4B.handoff.wgc", false, err);
        closeAppCleanly(app, mainHwnd);
        parkForegroundOnJobAnchor();
        normA.stop(); normB.stop(); lwaWin.stop(); ulwWin.stop(); maxWin.stop(); bg.stop();
        g_runtime.clearCaseDeadline();
        return;
    }

    const std::vector<HWND> handoffHelpers{ normA.hwnd, normB.hwnd, lwaWin.hwnd, ulwWin.hwnd, maxWin.hwnd };
    auto verifyType = [&](const char* label, HWND target, HWND restTarget, uint8_t r, uint8_t g, uint8_t b, bool checkRing) {
        int passCnt = 0;
        double worstMae = 0.0;
        int worstJump = 0;
        int blendErrMax = 0;
        int failLogs = 0;
        bool abortedByNonJobFg = false;
        for (int iter = 0; iter < 20; ++iter) {
            if (!ensureJobForegroundOrPause()) {
                abortedByNonJobFg = true;
                break;
            }
            const bool darkBg = (target == lwaWin.hwnd || target == ulwWin.hwnd) && (iter >= 10);
            const uint8_t bgR = darkBg ? 32 : 210;
            const uint8_t bgG = darkBg ? 34 : 212;
            const uint8_t bgB = darkBg ? 38 : 216;
            if (target == lwaWin.hwnd || target == ulwWin.hwnd) {
                SendMessageW(bg.hwnd, kMsgHelperCmd, 5, RGB(bgR, bgG, bgB));
            }
            if (!ensureWindowOnStage(mainHwnd, restTarget, handoffHelpers)) {
                if (!ensureJobForegroundOrPause()) abortedByNonJobFg = true;
                else if (failLogs < 3) {
                    logLine(std::string("  [") + label + "] iter=" + std::to_string(iter) + " ensureWindowOnStage(restTarget) failed");
                    ++failLogs;
                }
                break;
            }
            if (!ensureJobForegroundOrPause()) {
                abortedByNonJobFg = true;
                break;
            }
            rec.clearFrames();
            waitSleep(10.0);
            pulseCornerForWgc(bg.hwnd, roi.left + 2, roi.top + 2);
            waitSleep(12.0);
            const uint64_t prev = static_cast<uint64_t>(SendMessageW(mainHwnd, kMsgTestFlightQuery, 5, 0));
            const bool okClick = sendClickAndWaitSettle(mainHwnd, target, prev, handoffHelpers);
            for (int p = 0; p < 2; ++p) {
                waitSleep(8.0);
                pulseCornerForWgc(bg.hwnd, roi.left + 2, roi.top + 2);
            }
            waitSleep(14.0);
            const auto frames = rec.takeFrames();
            if (iter == 0 && frames.size() >= 3) {
                logRoiPixelStats(label, frames[frames.size() / 2], r, g, b, 25,
                    { (roi.right - roi.left) / 2, (roi.bottom - roi.top) / 2 }, { 60, 60 });
                logRoiPixelStats((std::string(label) + ".tail").c_str(), frames.back(), r, g, b, 25,
                    { (roi.right - roi.left) / 2, (roi.bottom - roi.top) / 2 }, { stageW / 2 + 60, 80 });
            }
            if (!okClick || frames.size() < 4 || GetForegroundWindow() != target) {
                if (!isHwndInOurJob(GetForegroundWindow())) {
                    if (!ensureJobForegroundOrPause()) {
                        abortedByNonJobFg = true;
                        break;
                    }
                }
                if (failLogs < 3) {
                    logLine(std::string("  [") + label + "] iter=" + std::to_string(iter) +
                        " okClick=" + std::to_string(okClick ? 1 : 0) +
                        " frames=" + std::to_string(frames.size()) +
                        " fgMatch=" + std::to_string(GetForegroundWindow() == target ? 1 : 0));
                    ++failLogs;
                }
                continue;
            }

            std::vector<RoiFrame> tail(frames.end() - std::min<size_t>(4, frames.size()), frames.end());
            RECT ext{};
            DwmGetWindowAttribute(target, DWMWA_EXTENDED_FRAME_BOUNDS, &ext, sizeof(ext));
            const RECT expInRoi{ ext.left - roi.left, ext.top - roi.top, ext.right - roi.left, ext.bottom - roi.top };

            if (target == normA.hwnd) {
                const auto seqRes = analyzer::checkHandoffFrames(tail, expInRoi, r, g, b, bgR, bgG, bgB, checkRing);
                worstMae = std::max(worstMae, seqRes.outerMae);
                worstJump = std::max(worstJump, seqRes.edgeJumpPx);
                if (seqRes.ok) {
                    ++passCnt;
                } else if (failLogs < 3) {
                    logLine(std::string("  [") + label + "] iter=" + std::to_string(iter) + " " + seqRes.detail);
                    ++failLogs;
                }
            } else if (target == lwaWin.hwnd) {
                const RECT sampleLwa{ expInRoi.left + 40, expInRoi.top + 40, expInRoi.left + 200, expInRoi.top + 200 };
                const RECT sampleHole{ expInRoi.left + stageW / 2 + 40, expInRoi.top + 40, expInRoi.left + stageW - 40, expInRoi.top + 200 };
                int iterErrMax = 0;
                for (size_t k = (tail.size() >= 2 ? tail.size() - 2 : 0); k < tail.size(); ++k) {
                    const int errSingle = analyzer::maxSingleBlendChannelError(
                        tail[k], sampleLwa, 40, 190, 210, bgR, bgG, bgB, 178.0 / 255.0);
                    const int errHole = analyzer::maxSingleBlendChannelError(
                        tail[k], sampleHole, bgR, bgG, bgB, bgR, bgG, bgB, 1.0);
                    iterErrMax = std::max({ iterErrMax, errSingle, errHole });
                }
                blendErrMax = std::max(blendErrMax, iterErrMax);
                if (iterErrMax <= 3) {
                    ++passCnt;
                } else if (failLogs < 3) {
                    logLine(std::string("  [") + label + "] iter=" + std::to_string(iter) +
                        " dark=" + std::to_string(darkBg ? 1 : 0) + " blendErr=" + std::to_string(iterErrMax));
                    ++failLogs;
                }
            } else if (target == ulwWin.hwnd) {
                const RECT sampleUlw{ expInRoi.left + stageW / 4, expInRoi.top + stageH / 4, expInRoi.left + stageW / 4 + 100, expInRoi.top + stageH / 4 + 100 };
                int iterErrMax = 0;
                for (size_t k = (tail.size() >= 2 ? tail.size() - 2 : 0); k < tail.size(); ++k) {
                    const int errSingle = analyzer::maxSingleBlendChannelError(
                        tail[k], sampleUlw, 40, 130, 230, bgR, bgG, bgB, 160.0 / 255.0);
                    iterErrMax = std::max(iterErrMax, errSingle);
                }
                const LONG_PTR ex = GetWindowLongPtrW(target, GWL_EXSTYLE);
                COLORREF k = 0; BYTE a = 0; DWORD fl = 0;
                const bool noLwa = !GetLayeredWindowAttributes(target, &k, &a, &fl) || fl == 0;
                blendErrMax = std::max(blendErrMax, iterErrMax);
                if (iterErrMax <= 3 && (ex & WS_EX_LAYERED) && !(ex & WS_EX_TRANSPARENT) && noLwa) {
                    ++passCnt;
                } else if (failLogs < 3) {
                    logLine(std::string("  [") + label + "] iter=" + std::to_string(iter) +
                        " dark=" + std::to_string(darkBg ? 1 : 0) + " ulwErr=" + std::to_string(iterErrMax) +
                        " noLwa=" + std::to_string(noLwa ? 1 : 0));
                    ++failLogs;
                }
            } else if (target == maxWin.hwnd) {
                const int cx = (roi.right - roi.left) / 2;
                const int cy = (roi.bottom - roi.top) / 2;
                bool colorOk = true;
                for (const auto& tf : tail) {
                    const size_t ci = (static_cast<size_t>(cy) * tf.width + cx) * 4;
                    if (std::abs(int(tf.bgra[ci + 2]) - 150) > 25 ||
                        std::abs(int(tf.bgra[ci + 1]) - 90) > 25 ||
                        std::abs(int(tf.bgra[ci + 0]) - 210) > 25) {
                        colorOk = false;
                        break;
                    }
                }
                if (IsZoomed(target) && IsWindowVisible(target) && colorOk) {
                    ++passCnt;
                } else if (failLogs < 3) {
                    logLine(std::string("  [") + label + "] iter=" + std::to_string(iter) +
                        " zoomed=" + std::to_string(IsZoomed(target) ? 1 : 0) +
                        " colorOk=" + std::to_string(colorOk ? 1 : 0));
                    ++failLogs;
                }
            }
        }
        std::ostringstream d;
        d << "pass=" << passCnt << "/20 worstMae=" << std::fixed << std::setprecision(2) << worstMae
          << " worstJump=" << worstJump << "px blendErrMax=" << blendErrMax;
        if (abortedByNonJobFg) {
            record(label, Verdict::Unverified, "前台变为非作业窗口且等待 2 秒未恢复 (" + d.str() + ")");
        } else {
            recordBool(label, passCnt == 20, d.str());
        }
    };

    verifyType("PH4B.handoff.normal Normal window 20x", normA.hwnd, normB.hwnd, 40, 180, 220, true);
    verifyType("PH4B.handoff.max Maximized window 20x", maxWin.hwnd, normB.hwnd, 150, 90, 210, false);
    verifyType("PH4B.handoff.lwa LWA light+dark single-blend + colorKey hole 20x", lwaWin.hwnd, normB.hwnd, 40, 190, 210, false);
    verifyType("PH4B.handoff.ulw ULW light+dark single-blend + no-LWA 20x", ulwWin.hwnd, normB.hwnd, 60, 220, 120, false);

    // Self-launched Microsoft Edge (Chromium) 20x frozen >= 1 s + wake <= 430 ms
    rec.stop();
    closeAppCleanly(app, mainHwnd);
    normA.stop(); lwaWin.stop(); ulwWin.stop(); maxWin.stop();

    const fs::path edgeExe = L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
    std::error_code ec;
    if (!fs::exists(edgeExe, ec)) {
        record("PH4B.handoff.edge Edge 20x wake <= 430 ms", Verdict::Unverified, "未安装 msedge.exe");
    } else {
        const fs::path tmpDir = fs::temp_directory_path() / (L"SD_P4B_Edge_" + verify::timestamp());
        const fs::path profileDir = tmpDir / L"profile";
        const fs::path pagePath = tmpDir / L"anim.html";
        fs::create_directories(profileDir, ec);
        {
            std::ofstream html(pagePath);
            html << "<!doctype html><html><body style='margin:0;overflow:hidden'>"
                 << "<script>let h=0;function f(){h=(h+37)%360;document.body.style.background=`hsl(${h},85%,52%)`;requestAnimationFrame(f);}f();</script>"
                 << "</body></html>";
        }
        verify::ScopedChildProcess edgeProc;
        const std::wstring edgeCmd = L"\"" + edgeExe.wstring() + L"\" --user-data-dir=\"" + profileDir.wstring() +
            L"\" --no-first-run --no-default-browser-check --disable-extensions --disable-sync"
            L" --disable-background-networking --disable-component-update --disable-features=msEdgeStartupBoost"
            L" --app=\"file:///" + pagePath.generic_wstring() + L"\"";
        edgeProc.spawn(edgeCmd, 0);

        HWND edgeHwnd = nullptr;
        DWORD edgePid = 0;
        waitUntil(10000.0, [&]() {
            const auto wins = browserWindows();
            if (!wins.empty()) {
                edgeHwnd = wins[0];
                GetWindowThreadProcessId(edgeHwnd, &edgePid);
                return edgeHwnd != nullptr && isPidInOurJob(edgePid);
            }
            return false;
        });

        if (!edgeHwnd || !isPidInOurJob(edgePid)) {
            record("PH4B.handoff.edge Edge 20x wake <= 430 ms", Verdict::Unverified, "作业对象内未出现自启动 msedge.exe 窗口");
        } else {
            SetWindowPos(edgeHwnd, nullptr, stageX, stageY, stageW, stageH, SWP_NOZORDER | SWP_NOACTIVATE);
            EdgeCenterSampler edgeSampler;
            const bool samplerOk = edgeSampler.start(edgeHwnd);
            SetWindowPos(bg.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            SetWindowPos(edgeHwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            SetWindowPos(normB.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            if (!waitEdgeForegroundAndGiveToHelper(normB.hwnd)) {
                record("PH4B.handoff.edge Self-launched Edge 20x frozen>=1s + wake<=430ms",
                    Verdict::Unverified, "前台为非作业窗口且等待 2 秒未恢复");
            } else {
                verify::ScopedChildProcess edgeApp;
                HWND edgeMain = nullptr;
                if (!launchStageDeck(testExe, L"p4b_edge", evDir / L"p4b_edge_j.txt", evDir / L"p4b_edge.log",
                        evDir / L"p4b_edge_wd.log", { edgePid, normB.pid },
                        L"--strip-mode always --enable-hide --test-no-mouse-hook --test-allow-overlay-capture", edgeApp, edgeMain)) {
                    recordBool("PH4B.handoff.edge.start", false);
                } else {
                    waitUntil(3000.0, [&]() { return SendMessageW(edgeMain, kMsgTestQuery, 2, 0) >= 1; });
                    const std::vector<HWND> edgeHelpers{ edgeHwnd, normB.hwnd };
                    int edgePass = 0;
                    double worstWakeMs = 0.0;
                    bool abortedByNonJobFg = false;
                    int edgeFailLogs = 0;
                    for (int iter = 0; iter < 20; ++iter) {
                        if (!ensureJobForegroundOrPause()) {
                            abortedByNonJobFg = true;
                            break;
                        }
                        if (!ensureWindowOnStage(edgeMain, normB.hwnd, edgeHelpers)) {
                            if (!ensureJobForegroundOrPause()) abortedByNonJobFg = true;
                            else if (edgeFailLogs < 3) {
                                logLine("  [PH4B.handoff.edge] iter=" + std::to_string(iter) + " ensureWindowOnStage(normB) failed");
                                ++edgeFailLogs;
                            }
                            break;
                        }
                        // Confirm Chromium stayed frozen for >= 1000 ms
                        const double fStart = verify::nowMs();
                        waitUntil(3500.0, [&]() { return verify::nowMs() - std::max(edgeSampler.lastChangeMs(), fStart) >= 1000.0; });
                        if (!ensureJobForegroundOrPause()) {
                            abortedByNonJobFg = true;
                            break;
                        }
                        const uint64_t prev = static_cast<uint64_t>(SendMessageW(edgeMain, kMsgTestFlightQuery, 5, 0));
                        const double tClick = verify::nowMs();
                        const bool okClick = sendClickAndWaitSettle(edgeMain, edgeHwnd, prev, edgeHelpers);
                        double tNewFrame = 0.0;
                        const bool woke = samplerOk && waitUntil(1500.0, [&]() { return edgeSampler.firstChangeAfter(tClick, tNewFrame); }, 2.0);
                        const double lat = woke ? (tNewFrame - tClick) : 9999.0;
                        worstWakeMs = std::max(worstWakeMs, lat);
                        if (okClick && woke && lat <= 430.0 && GetForegroundWindow() == edgeHwnd) {
                            ++edgePass;
                        } else if (edgeFailLogs < 3) {
                            const LRESULT appLat = SendMessageW(edgeMain, kMsgTestFlightQuery, 11, 0);
                            logLine("  [PH4B.handoff.edge] iter=" + std::to_string(iter) +
                                " okClick=" + std::to_string(okClick ? 1 : 0) +
                                " woke=" + std::to_string(woke ? 1 : 0) +
                                " samplerLatMs=" + std::to_string(lat) +
                                " appLatMs=" + std::to_string(appLat) +
                                " fgMatch=" + std::to_string(GetForegroundWindow() == edgeHwnd ? 1 : 0));
                            ++edgeFailLogs;
                        }
                    }
                    closeAppCleanly(edgeApp, edgeMain);
                    const std::string detail = "pass=" + std::to_string(edgePass) + "/20 worstWakeMs=" + std::to_string(worstWakeMs);
                    if (abortedByNonJobFg) {
                        record("PH4B.handoff.edge Self-launched Edge 20x frozen>=1s + wake<=430ms",
                            Verdict::Unverified, "前台变为非作业窗口且等待 2 秒未恢复 (" + detail + ")");
                    } else {
                        recordBool("PH4B.handoff.edge Self-launched Edge 20x frozen>=1s + wake<=430ms",
                            edgePass == 20, detail);
                    }
                }
            }
            edgeSampler.stop();
            PostMessageW(edgeHwnd, WM_CLOSE, 0, 0);
        }
        edgeProc.terminateAndClose();
        fs::remove_all(tmpDir, ec);
    }

    normB.stop(); bg.stop();
    record("PH4B.handoff.uwp UWP controlled sample", Verdict::Unverified, "无独立受控 UWP 样本，真实桌面另测");
    g_runtime.clearCaseDeadline();
}

// ---------------------------------------------------------------------------------------------------------------------
// Case 4: PH4B.interrupt (20x interrupts, 20x reversals with visual continuity, 10 rapid clicks in 0.5 s)
// ---------------------------------------------------------------------------------------------------------------------
void runCaseInterrupt(const fs::path& testExe, const fs::path& selfExe, const fs::path& evDir) {
    g_runtime.setCaseDeadline("PH4B.interrupt", 120.0);
    logLine("\n=== [PH4B.interrupt] Mid-Flight Interrupts, Reversals & 10 Rapid Clicks ===");
    const int sx = 860, sy = 220, sw = 800, sh = 550;
    const int monH = std::max<int>(1080, GetSystemMetrics(SM_CYSCREEN));
    const int roiBottom = std::min<int>(monH, std::max<int>(sy + sh + 60, 1480));
    HelperProcess intBg, ha, hb, hc, hd;
    if (!spawnHelper(selfExe, L"backdrop", 0, 0, sx + sw + 80, roiBottom + 20, RGB(210, 212, 216), L"IBg", intBg) ||
        !spawnHelper(selfExe, L"solid", sx, sy, sw, sh, RGB(40, 180, 220), L"IA", ha) ||
        !spawnHelper(selfExe, L"solid", sx, sy, sw, sh, RGB(220, 120, 60), L"IB", hb) ||
        !spawnHelper(selfExe, L"solid", sx, sy, sw, sh, RGB(120, 195, 85), L"IC", hc) ||
        !spawnHelper(selfExe, L"solid", sx, sy, sw, sh, RGB(180, 100, 210), L"ID", hd)) {
        recordBool("PH4B.interrupt.helpers", false);
        parkForegroundOnJobAnchor();
        ha.stop(); hb.stop(); hc.stop(); hd.stop(); intBg.stop();
        g_runtime.clearCaseDeadline();
        return;
    }

    SetWindowPos(intBg.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(hd.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(hc.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(hb.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(ha.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (!waitEdgeForegroundAndGiveToHelper(ha.hwnd)) {
        record("PH4B.interrupt.20x Interrupts + Reversals + Continuity + Rapid 10 clicks/0.5s",
            Verdict::Unverified, "前台为非作业窗口且等待 2 秒未恢复");
        parkForegroundOnJobAnchor();
        ha.stop(); hb.stop(); hc.stop(); hd.stop(); intBg.stop();
        g_runtime.clearCaseDeadline();
        return;
    }
    verify::ScopedChildProcess app;
    HWND mainHwnd = nullptr;
    if (!launchStageDeck(testExe, L"p4b_int", evDir / L"p4b_int_j.txt", evDir / L"p4b_int.log",
            evDir / L"p4b_int_wd.log", { ha.pid, hb.pid, hc.pid, hd.pid },
            L"--strip-mode always --enable-hide --test-no-mouse-hook --test-allow-overlay-capture", app, mainHwnd)) {
        recordBool("PH4B.interrupt.start", false);
        parkForegroundOnJobAnchor();
        ha.stop(); hb.stop(); hc.stop(); hd.stop(); intBg.stop();
        g_runtime.clearCaseDeadline();
        return;
    }
    waitUntil(3000.0, [&]() { return SendMessageW(mainHwnd, kMsgTestQuery, 2, 0) >= 3; });
    const std::vector<HWND> intHelpers{ ha.hwnd, hb.hwnd, hc.hwnd, hd.hwnd };

    MonitorRoiRecorder rec;
    std::string wgcErr;
    const RECT roi{ 0, 0, sx + sw + 60, roiBottom };
    const bool wgcOk = rec.start(roi, wgcErr);

    int okInt = 0, okRev = 0, okRevCont = 0, revContLowFps = 0, revFailLogs = 0;
    bool abortedByNonJobFg = false;
    const double delays[4]{ 30.0, 150.0, 350.0, 435.0 };
    for (int i = 0; i < 20; ++i) {
        if (!ensureJobForegroundOrPause()) {
            abortedByNonJobFg = true;
            break;
        }
        const double d = delays[i % 4];
        grantForegroundToApp(mainHwnd, intHelpers);
        SendMessageW(mainHwnd, kMsgTestClickGroup, 0, reinterpret_cast<LPARAM>(hb.hwnd));
        waitSleep(d);
        if (!ensureJobForegroundOrPause()) {
            abortedByNonJobFg = true;
            break;
        }
        grantForegroundToApp(mainHwnd, intHelpers);
        SendMessageW(mainHwnd, kMsgTestClickGroup, 0, reinterpret_cast<LPARAM>(hc.hwnd));
        if (waitSettledFlight(mainHwnd, 0, 2500.0) && GetForegroundWindow() == hc.hwnd) {
            ++okInt;
        } else if (!isHwndInOurJob(GetForegroundWindow()) && !ensureJobForegroundOrPause()) {
            abortedByNonJobFg = true;
            break;
        }
    }
    ContinuityParams flightContParams{};
    flightContParams.maxSpeedPerSec = 9500.0;
    flightContParams.posJumpTol = 28.0;
    flightContParams.maxAccelPerSec2 = 95000.0;
    flightContParams.velNoisePerSec = 1500.0;
    flightContParams.maxSignFlipJumpPerSec = 3200.0;
    flightContParams.allowSignFlip = true;
    const double revDelays[2]{ 150.0, 250.0 };
    for (int i = 0; i < 20 && !abortedByNonJobFg; ++i) {
        if (!ensureJobForegroundOrPause()) {
            abortedByNonJobFg = true;
            break;
        }
        const double d = revDelays[i % 2];
        HWND curFg = isWindowCurrentlyOnStage(mainHwnd, ha.hwnd) ? ha.hwnd
            : (isWindowCurrentlyOnStage(mainHwnd, hb.hwnd) ? hb.hwnd : hc.hwnd);
        if (!ensureWindowOnStage(mainHwnd, curFg, intHelpers)) {
            if (!ensureJobForegroundOrPause()) abortedByNonJobFg = true;
            break;
        }
        HWND alt = (curFg == ha.hwnd) ? hb.hwnd : ha.hwnd;
        const uint8_t altR = (alt == hb.hwnd) ? 220 : 40;
        const uint8_t altG = (alt == hb.hwnd) ? 120 : 180;
        const uint8_t altB = (alt == hb.hwnd) ? 60 : 220;
        if (wgcOk) {
            // Warm up WGC capture before clearing frames so the reversal capture starts with zero cold-start drops.
            pulseCornerForWgc(intBg.hwnd, roi.right - 12, roi.bottom - 12);
            waitSleep(16.0);
            rec.clearFrames();
        }
        pulseCornerForWgc(intBg.hwnd, roi.right - 12, roi.bottom - 12);
        waitSleep(10.0);
        if (!ensureJobForegroundOrPause()) {
            abortedByNonJobFg = true;
            break;
        }
        grantForegroundToApp(mainHwnd, intHelpers);
        SendMessageW(mainHwnd, kMsgTestClickGroup, 0, reinterpret_cast<LPARAM>(alt));
        waitSleep(d);
        double joinTs = 0.0;
        std::vector<RoiFrame> allFrames;
        if (wgcOk) {
            allFrames = rec.takeFrames();
            if (!allFrames.empty()) joinTs = allFrames.back().timestampMs;
        }
        if (!ensureJobForegroundOrPause()) {
            abortedByNonJobFg = true;
            break;
        }
        grantForegroundToApp(mainHwnd, intHelpers);
        SendMessageW(mainHwnd, kMsgTestClickGroup, 0, reinterpret_cast<LPARAM>(curFg));
        if (wgcOk) {
            waitSleep(6.0);
            pulseCornerForWgc(intBg.hwnd, roi.right - 12, roi.bottom - 12);
        }
        const bool settled = waitSettledFlight(mainHwnd, 0, 2500.0);
        if (wgcOk) {
            waitSleep(8.0);
            pulseCornerForWgc(intBg.hwnd, roi.right - 12, roi.bottom - 12);
            waitSleep(8.0);
        }
        if (settled && GetForegroundWindow() == curFg) {
            ++okRev;
        } else if (!isHwndInOurJob(GetForegroundWindow()) && !ensureJobForegroundOrPause()) {
            abortedByNonJobFg = true;
            break;
        }
        if (wgcOk && settled && joinTs > 0.0) {
            auto postFrames = rec.takeFrames();
            for (auto& pf : postFrames) {
                if (allFrames.empty() || pf.timestampMs > allFrames.back().timestampMs) {
                    allFrames.push_back(std::move(pf));
                }
            }
            if (i == 0 && allFrames.size() >= 3) {
                logRoiPixelStats("PH4B.interrupt", allFrames[allFrames.size() / 2], altR, altG, altB, 25,
                    { (roi.right - roi.left) / 2, (roi.bottom - roi.top) / 2 }, { sx + sw / 2, sy + sh / 2 });
            }
            std::vector<FrameSample> xs;
            for (const auto& f : allFrames) {
                const auto box = analyzer::findColorRect(f, altR, altG, altB, 25, { 0, 0, roi.right, roi.bottom });
                if (box.found) xs.push_back({ f.timestampMs, static_cast<double>(box.right) });
            }
            const double spanSec = (allFrames.size() >= 2)
                ? (allFrames.back().timestampMs - allFrames.front().timestampMs) / 1000.0 : 0.0;
            const double fps = (spanSec > 0.05) ? (static_cast<double>(allFrames.size() - 1) / spanSec) : 0.0;
            if (xs.size() >= 6) {
                const auto cont = analyzeContinuity(xs, joinTs, flightContParams);
                if (cont.verdict == Verdict::Pass) {
                    ++okRevCont;
                } else {
                    if (fps < 55.0) ++revContLowFps;
                    if (revFailLogs < 3) {
                        logLine("  [PH4B.interrupt.revCont] i=" + std::to_string(i) +
                            " frames=" + std::to_string(allFrames.size()) +
                            " xs=" + std::to_string(xs.size()) +
                            " fps=" + std::to_string(fps) +
                            " reason=" + cont.reason);
                        // Diagnostics only (no threshold change): the three largest per-frame steps, so a real
                        // position jump can be told apart from WGC timestamp jitter / duplicate frames.
                        std::vector<size_t> order;
                        for (size_t k = 1; k < xs.size(); ++k) order.push_back(k);
                        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                            return std::fabs(xs[a].value - xs[a - 1].value) > std::fabs(xs[b].value - xs[b - 1].value);
                        });
                        for (size_t n = 0; n < order.size() && n < 3; ++n) {
                            const size_t k = order[n];
                            const double ddt = xs[k].timestampMs - xs[k - 1].timestampMs;
                            const double ddv = xs[k].value - xs[k - 1].value;
                            logLine("    step#" + std::to_string(n) + " k=" + std::to_string(k) +
                                " tRelJoin=" + std::to_string(xs[k].timestampMs - joinTs) +
                                " dt=" + std::to_string(ddt) + "ms dv=" + std::to_string(ddv) +
                                "px speed=" + std::to_string(ddt > 0.0 ? ddv / (ddt * 0.001) : 0.0) +
                                "px/s limit=" + std::to_string(flightContParams.maxSpeedPerSec * ddt * 0.001 + flightContParams.posJumpTol));
                        }
                        ++revFailLogs;
                    }
                }
            } else {
                if (fps < 55.0) ++revContLowFps;
                if (revFailLogs < 3) {
                    logLine("  [PH4B.interrupt.revCont] i=" + std::to_string(i) +
                        " frames=" + std::to_string(allFrames.size()) +
                        " xs=" + std::to_string(xs.size()) +
                        " fps=" + std::to_string(fps) + " too_few_samples");
                    ++revFailLogs;
                }
            }
        }
    }

    // 10 rapid clicks in 0.5 s (50 ms interval), cycling helpers not currently settled on stage
    bool rapidOk = false;
    if (!abortedByNonJobFg) {
        HWND onStageNow = nullptr;
        std::vector<HWND> others;
        for (HWND hw : intHelpers) {
            if (!onStageNow && isWindowCurrentlyOnStage(mainHwnd, hw)) onStageNow = hw;
            else others.push_back(hw);
        }
        HWND finalTarget = nullptr;
        for (int c = 0; c < 10; ++c) {
            if (!ensureJobForegroundOrPause()) {
                abortedByNonJobFg = true;
                break;
            }
            finalTarget = others[static_cast<size_t>(c) % others.size()];
            grantForegroundToApp(mainHwnd, intHelpers);
            SendMessageW(mainHwnd, kMsgTestClickGroup, 0, reinterpret_cast<LPARAM>(finalTarget));
            if (c < 9) waitSleep(50.0);
        }
        if (!abortedByNonJobFg && finalTarget) {
            const bool rapidSettled = waitSettledFlight(mainHwnd, 0, 2500.0);
            if (!rapidSettled && !isHwndInOurJob(GetForegroundWindow()) && !ensureJobForegroundOrPause()) {
                abortedByNonJobFg = true;
            } else {
                rapidOk = rapidSettled && GetForegroundWindow() == finalTarget &&
                    SendMessageW(mainHwnd, kMsgTestQuery, 2, 0) == 3;
            }
        }
    }

    if (wgcOk) rec.stop();
    closeAppCleanly(app, mainHwnd);
    parkForegroundOnJobAnchor();
    ha.stop(); hb.stop(); hc.stop(); hd.stop(); intBg.stop();
    const std::string detail = "int=" + std::to_string(okInt) + "/20 rev=" + std::to_string(okRev) +
        "/20 revCont=" + std::to_string(okRevCont) + "/20 rapid=" + std::to_string(rapidOk ? 1 : 0) +
        " lowFps=" + std::to_string(revContLowFps);
    if (abortedByNonJobFg) {
        record("PH4B.interrupt.20x Interrupts + Reversals + Continuity + Rapid 10 clicks/0.5s",
            Verdict::Unverified, "前台变为非作业窗口且等待 2 秒未恢复 (" + detail + ")");
    } else if (okInt == 20 && okRev == 20 && rapidOk && wgcOk && okRevCont < 18 && (okRevCont + revContLowFps >= 18)) {
        record("PH4B.interrupt.20x Interrupts + Reversals + Continuity + Rapid 10 clicks/0.5s",
            Verdict::Unverified, "部分轮次 WGC 采集帧率低于 55 fps (" + detail + ")");
    } else {
        recordBool("PH4B.interrupt.20x Interrupts + Reversals + Continuity + Rapid 10 clicks/0.5s",
            okInt == 20 && okRev == 20 && rapidOk && (!wgcOk || okRevCont >= 18), detail);
    }
    g_runtime.clearCaseDeadline();
}

// ---------------------------------------------------------------------------------------------------------------------
// Case 5: PH4B.anomalies (close mid-flight, external drag/move, owned dialog, stow preserving scroll)
// ---------------------------------------------------------------------------------------------------------------------
void runCaseAnomalies(const fs::path& testExe, const fs::path& selfExe, const fs::path& evDir) {
    g_runtime.setCaseDeadline("PH4B.anomalies", 60.0);
    logLine("\n=== [PH4B.anomalies] Mid-Flight Close, Owned Dialog, External Move & Stow ===");
    HelperProcess ha, hb, hc;
    if (!spawnHelper(selfExe, L"solid", 860, 220, 800, 550, RGB(40, 180, 220), L"AA", ha) ||
        !spawnHelper(selfExe, L"solid", 860, 220, 800, 550, RGB(220, 120, 60), L"AB", hb) ||
        !spawnHelper(selfExe, L"solid", 860, 220, 800, 550, RGB(120, 195, 85), L"AC", hc)) {
        recordBool("PH4B.anomalies.helpers", false);
        parkForegroundOnJobAnchor();
        ha.stop(); hb.stop(); hc.stop();
        g_runtime.clearCaseDeadline();
        return;
    }

    if (!waitEdgeForegroundAndGiveToHelper(ha.hwnd)) {
        record("PH4B.anomalies Owned dialog + mid-flight close + empty-stage stow",
            Verdict::Unverified, "前台为非作业窗口且等待 2 秒未恢复");
        parkForegroundOnJobAnchor();
        ha.stop(); hb.stop(); hc.stop();
        g_runtime.clearCaseDeadline();
        return;
    }
    verify::ScopedChildProcess app;
    HWND mainHwnd = nullptr;
    if (!launchStageDeck(testExe, L"p4b_anom", evDir / L"p4b_anom_j.txt", evDir / L"p4b_anom.log",
            evDir / L"p4b_anom_wd.log", { ha.pid, hb.pid, hc.pid },
            L"--strip-mode always --enable-hide --test-no-mouse-hook", app, mainHwnd)) {
        recordBool("PH4B.anomalies.start", false);
        parkForegroundOnJobAnchor();
        ha.stop(); hb.stop(); hc.stop();
        g_runtime.clearCaseDeadline();
        return;
    }
    waitUntil(3000.0, [&]() { return SendMessageW(mainHwnd, kMsgTestQuery, 2, 0) >= 2; });
    const std::vector<HWND> anomHelpers{ ha.hwnd, hb.hwnd, hc.hwnd };

    bool abortedByNonJobFg = false;
    bool dlgOk = false, closeRecovered = false, stowSettled = false;
    LRESULT scrollBefore = 0, scrollAfter = -1, stageAfterStow = -1;

    // 1. Owned dialog attached to hc hides & restores with host
    SendMessageW(hc.hwnd, kMsgHelperCmd, 4, MAKELPARAM(950, 300));
    waitSleep(80.0);
    if (!ensureJobForegroundOrPause()) {
        abortedByNonJobFg = true;
    } else {
        grantForegroundToApp(mainHwnd, anomHelpers);
        SendMessageW(mainHwnd, kMsgTestClickGroup, 0, reinterpret_cast<LPARAM>(hc.hwnd));
        dlgOk = waitSettledFlight(mainHwnd, 0, 2500.0) &&
            SendMessageW(mainHwnd, kMsgTestFlightQuery, 7, 0) == SendMessageW(mainHwnd, kMsgTestFlightQuery, 13, reinterpret_cast<LPARAM>(hc.hwnd));
        if (!dlgOk && !isHwndInOurJob(GetForegroundWindow()) && !ensureJobForegroundOrPause()) {
            abortedByNonJobFg = true;
        }
    }

    // 2. External move on stage ha before switch cancels stale rect safely without dragging back
    // 3. Close target hb mid-flight -> app recovers cleanly with no ghost group
    if (!abortedByNonJobFg) {
        SetWindowPos(ha.hwnd, nullptr, 1100, 300, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        if (!ensureJobForegroundOrPause()) {
            abortedByNonJobFg = true;
        } else {
            grantForegroundToApp(mainHwnd, anomHelpers);
            SendMessageW(mainHwnd, kMsgTestClickGroup, 0, reinterpret_cast<LPARAM>(hb.hwnd));
            waitSleep(120.0);
            hb.stop();
            closeRecovered = waitUntil(2500.0, [&]() {
                return SendMessageW(mainHwnd, kMsgTestFlightQuery, 1, 0) == 0 &&
                       SendMessageW(mainHwnd, kMsgTestFlightQuery, 13, reinterpret_cast<LPARAM>(hb.hwnd)) == 0;
            });
        }
    }

    // 4. Empty stage stow preserves scroll index and leaves 0 hidden leaks on exit
    if (!abortedByNonJobFg) {
        if (!ensureJobForegroundOrPause()) {
            abortedByNonJobFg = true;
        } else {
            grantForegroundToApp(mainHwnd, anomHelpers);
            SendMessageW(mainHwnd, kMsgTestClickGroup, 0, reinterpret_cast<LPARAM>(hc.hwnd));
            waitSettledFlight(mainHwnd, 0, 2500.0);
            waitUntil(1000.0, [&]() { return SendMessageW(mainHwnd, kMsgTestFlightQuery, 7, 0) != 0; });
            scrollBefore = SendMessageW(mainHwnd, kMsgTestFlightQuery, 9, 0);
            const BOOL stowed = SendMessageW(mainHwnd, kMsgTestStowStage, 0, 0) != 0;
            stowSettled = stowed && waitSettledFlight(mainHwnd, 0, 2500.0);
            scrollAfter = SendMessageW(mainHwnd, kMsgTestFlightQuery, 9, 0);
            stageAfterStow = SendMessageW(mainHwnd, kMsgTestFlightQuery, 7, 0);
        }
    }

    closeAppCleanly(app, mainHwnd);
    parkForegroundOnJobAnchor();
    ha.stop(); hb.stop(); hc.stop();
    const std::string detail = "dlg=" + std::to_string(dlgOk ? 1 : 0) +
        " closeRec=" + std::to_string(closeRecovered ? 1 : 0) +
        " stow=" + std::to_string(stowSettled ? 1 : 0);
    if (abortedByNonJobFg) {
        record("PH4B.anomalies Owned dialog + mid-flight close + empty-stage stow",
            Verdict::Unverified, "前台变为非作业窗口且等待 2 秒未恢复 (" + detail + ")");
    } else {
        recordBool("PH4B.anomalies Owned dialog + mid-flight close + empty-stage stow",
            dlgOk && closeRecovered && stowSettled && stageAfterStow == 0 && scrollBefore == scrollAfter,
            detail);
    }
    g_runtime.clearCaseDeadline();
}

// ---------------------------------------------------------------------------------------------------------------------
// Case 6: PH4B.hardkill (20 runs across 5 kill points with live watchdog, <= 2 s recovery, 0 RestoredInexact)
// ---------------------------------------------------------------------------------------------------------------------
void runCaseHardKill20x(const fs::path& testExe, const fs::path& selfExe, const fs::path& evDir) {
    g_runtime.setCaseDeadline("PH4B.hardkill", 220.0);
    logLine("\n=== [PH4B.hardkill] 20x Hard-Kill Recovery Across 5 Kill Points (Watchdog <= 2 s) ===");
    HelperProcess hn, hmax, hlwa, hulw;
    if (!spawnHelper(selfExe, L"solid", 900, 220, 720, 520, RGB(40, 180, 220), L"KN", hn) ||
        !spawnHelper(selfExe, L"max", 100, 100, 800, 500, RGB(150, 90, 210), L"KMAX", hmax) ||
        !spawnHelper(selfExe, L"lwa", 1660, 220, 620, 420, RGB(40, 190, 210), L"KLWA", hlwa) ||
        !spawnHelper(selfExe, L"ulw", 1660, 700, 520, 380, RGB(60, 220, 120), L"KULW", hulw)) {
        recordBool("PH4B.hardkill.helpers", false);
        hn.stop(); hmax.stop(); hlwa.stop(); hulw.stop();
        g_runtime.clearCaseDeadline();
        return;
    }

    const auto baselineUsers = captureUserWindows();

    const wchar_t* killModes[5]{
        L"--crash-point after_journal",
        L"--crash-point after_style",
        L"--crash-point mid_flight",
        L"--crash-point after_restore_overlay",
        L"external_mid_flight",
    };

    const std::vector<HWND> hkHelpers{ hn.hwnd, hmax.hwnd, hlwa.hwnd, hulw.hwnd };
    int recoveredIn2s = 0;
    int zeroInexact = 0;
    bool abortedByNonJobFg = false;
    int runsDone = 0;
    for (int run = 0; run < 20; ++run) {
        const wchar_t* kmode = killModes[run % 5];
        const bool internalCrash = (run % 5) < 4;
        const std::wstring tag = L"p4b_hk_" + std::to_wstring(run);
        const fs::path jPath = evDir / (L"p4b_hk_j_" + std::to_wstring(run) + L".txt");
        const fs::path wdLog = evDir / (L"p4b_hk_wd_" + std::to_wstring(run) + L".log");
        std::wstring extra = L"--strip-mode always --enable-hide --test-no-mouse-hook";
        if (internalCrash) {
            extra += L" ";
            extra += kmode;
        }

        if (!waitEdgeForegroundAndGiveToHelper(hn.hwnd)) {
            abortedByNonJobFg = true;
            break;
        }
        verify::ScopedChildProcess app;
        HWND mainHwnd = nullptr;
        const bool started = launchStageDeck(testExe, tag, jPath,
            evDir / (L"p4b_hk_" + std::to_wstring(run) + L".log"),
            wdLog, { hn.pid, hmax.pid, hlwa.pid, hulw.pid }, extra, app, mainHwnd);

        double killT0 = verify::nowMs();
        bool killHit = false;
        if (started && (run % 5) >= 2) {
            waitUntil(3000.0, [&]() { return SendMessageW(mainHwnd, kMsgTestQuery, 2, 0) >= 3; });
            if (!ensureJobForegroundOrPause()) {
                app.terminateAndClose();
                waitUntil(2500.0, [&]() { return verify::runningStageDeckProcesses().empty(); }, 20.0);
                std::error_code ec;
                fs::remove(jPath, ec);
                abortedByNonJobFg = true;
                break;
            }
            grantForegroundToApp(mainHwnd, hkHelpers);
            SendMessageW(mainHwnd, kMsgTestClickGroup, 0, reinterpret_cast<LPARAM>(hlwa.hwnd));
            if (run % 5 == 4) {
                waitSleep(140.0);
                killT0 = verify::nowMs();
                TerminateProcess(app.processHandle(), 99);
                killHit = true;
            }
        }
        if (!killHit) {
            DWORD code = 0;
            const auto wr = verify::waitProcessWithDeadline(app.processHandle(), 5000.0, g_runtime, code);
            killHit = (wr == verify::WaitProcessResult::Exited);
            killT0 = verify::nowMs();
        }
        app.terminateAndClose();

        const bool recOk = waitUntil(2000.0, [&]() {
            const HWND checks[4]{ hn.hwnd, hmax.hwnd, hlwa.hwnd, hulw.hwnd };
            for (HWND hw : checks) {
                if (!IsWindowVisible(hw)) return false;
                if (GetWindowLongPtrW(hw, GWL_EXSTYLE) & WS_EX_TRANSPARENT) return false;
            }
            COLORREF key = 0; BYTE alpha = 0; DWORD flags = 0;
            if (!GetLayeredWindowAttributes(hlwa.hwnd, &key, &alpha, &flags) || alpha != 178 || !(flags & LWA_COLORKEY)) return false;
            RECT rN{}, rL{}, rU{};
            GetWindowRect(hn.hwnd, &rN); GetWindowRect(hlwa.hwnd, &rL); GetWindowRect(hulw.hwnd, &rU);
            if (std::abs(rN.left - 900) > 1 || std::abs(rN.top - 220) > 1) return false;
            if (std::abs(rL.left - 1660) > 1 || std::abs(rL.top - 220) > 1) return false;
            if (std::abs(rU.left - 1660) > 1 || std::abs(rU.top - 700) > 1) return false;
            if (!IsZoomed(hmax.hwnd)) return false;
            return true;
        }, 5.0);
        const double recMs = verify::nowMs() - killT0;
        waitUntil(2500.0, [&]() { return verify::runningStageDeckProcesses().empty(); }, 20.0);

        bool noInexact = true;
        std::ifstream wdf(wdLog);
        std::string line;
        while (std::getline(wdf, line)) {
            if (line.find("RestoredInexact") != std::string::npos) {
                noInexact = false;
                break;
            }
        }
        std::error_code ec;
        const bool jGone = !fs::exists(jPath, ec);
        if (noInexact) ++zeroInexact;
        if (killHit && recOk && recMs <= 2000.0 && noInexact && jGone) ++recoveredIn2s;
        ++runsDone;
        logLine("  [HardKill " + std::to_string(run + 1) + "/20 mode=" + std::to_string(run % 5) +
            "] hit=" + std::to_string(killHit ? 1 : 0) + " recOk=" + std::to_string(recOk ? 1 : 0) +
            " noInexact=" + std::to_string(noInexact ? 1 : 0) + " jGone=" + std::to_string(jGone ? 1 : 0) +
            " elapsed=" + std::to_string(recMs) + "ms");
        fs::remove(jPath, ec);
    }

    std::vector<std::string> hkUserDiffs;
    const auto afterUsers = captureUserWindows();
    compareUserWindows(baselineUsers, afterUsers, hkUserDiffs);
    const int otherDiff = static_cast<int>(hkUserDiffs.size());

    parkForegroundOnJobAnchor();
    hn.stop(); hmax.stop(); hlwa.stop(); hulw.stop();
    const std::string detail = "recovered=" + std::to_string(recoveredIn2s) + "/20 zeroInexact=" +
        std::to_string(zeroInexact) + "/20 runs=" + std::to_string(runsDone) +
        " otherDiff=" + std::to_string(otherDiff);
    if (abortedByNonJobFg) {
        record("PH4B.hardkill 20/20 recovered<=2s zero-RestoredInexact zero-other-window-diff",
            Verdict::Unverified, "前台变为非作业窗口且等待 2 秒未恢复 (" + detail + ")");
    } else {
        recordBool("PH4B.hardkill 20/20 recovered<=2s zero-RestoredInexact zero-other-window-diff",
            recoveredIn2s == 20 && zeroInexact == 20 && otherDiff == 0, detail);
    }
    g_runtime.clearCaseDeadline();
}

// ---------------------------------------------------------------------------------------------------------------------
// Isolated-desktop verification (--self-check-isolated): verifies job-PID safety gate, tracked > 0, and flight cycle
// ---------------------------------------------------------------------------------------------------------------------
int runSelfCheckIsolated(const fs::path& testExe, const fs::path& selfExe) {
    logLine("=== [SelfCheckIsolated] Safety Gate + Tracking + Flight Smoke Test (Isolated Desktop) ===");
    if (!g_runtime.initJob()) return verify::kExitEnvError;
    g_runtime.startMonitor([](const std::string& s) { logLine(s); });
    g_runtime.setCaseDeadline("SelfCheckIsolated", 45.0);

    std::error_code ec;
    const fs::path tmpDir = fs::temp_directory_path() /
        (L"SD_P4B_IsoCheck_" + std::to_wstring(GetCurrentProcessId()) + L"_" + verify::timestamp());
    fs::create_directories(tmpDir, ec);

    // 1. Safety gate: reject --allow-pid outside our job and reject own PID; browserWindows() must be empty
    {
        DWORD bogusPid = 42424242;
        HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (hSnap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(hSnap, &pe)) {
                do {
                    if (pe.th32ProcessID > 4 && pe.th32ProcessID != GetCurrentProcessId() &&
                        !isPidInOurJob(pe.th32ProcessID)) {
                        bogusPid = pe.th32ProcessID;
                        break;
                    }
                } while (Process32NextW(hSnap, &pe));
            }
            CloseHandle(hSnap);
        }
        verify::ScopedChildProcess dummy;
        HWND dummyHwnd = nullptr;
        const bool rejectedForeign = !launchStageDeck(testExe, L"p4b_iso_bad1",
            tmpDir / L"bad1_j.txt", tmpDir / L"bad1.log", tmpDir / L"bad1_wd.log",
            { bogusPid }, L"--dry-run --no-watchdog", dummy, dummyHwnd);
        const bool rejectedSelf = !launchStageDeck(testExe, L"p4b_iso_bad2",
            tmpDir / L"bad2_j.txt", tmpDir / L"bad2.log", tmpDir / L"bad2_wd.log",
            { GetCurrentProcessId() }, L"--dry-run --no-watchdog", dummy, dummyHwnd);
        const auto browsers = browserWindows();
        recordBool("ISO-1 Safety gate refuses non-job/self --allow-pid and isolates browserWindows()",
            rejectedForeign && rejectedSelf && browsers.empty(),
            "rejectedForeign=" + std::to_string(rejectedForeign ? 1 : 0) +
            " rejectedSelf=" + std::to_string(rejectedSelf ? 1 : 0) +
            " browsers=" + std::to_string(browsers.size()));
    }

    // 2. Real-config tracking + synchronous SetForegroundWindow failure check on isolated desktop
    {
        HelperProcess ha, hb, hc, hm;
        const bool hOk =
            spawnHelper(selfExe, L"solid", 600, 180, 600, 420, RGB(40, 180, 220), L"IA", ha) &&
            spawnHelper(selfExe, L"solid", 600, 180, 600, 420, RGB(220, 120, 60), L"IB", hb) &&
            spawnHelper(selfExe, L"lwa", 620, 200, 500, 360, RGB(40, 190, 210), L"IL", hc) &&
            spawnHelper(selfExe, L"ulw", 640, 220, 480, 320, RGB(60, 220, 120), L"IU", hm);
        verify::ScopedChildProcess app;
        HWND mainHwnd = nullptr;
        const fs::path logPath = tmpDir / L"iso_track.log";
        const bool started = hOk && launchStageDeck(testExe, L"p4b_iso_track",
            tmpDir / L"iso_track_j.txt", logPath, tmpDir / L"iso_track_wd.log",
            { ha.pid, hb.pid, hc.pid, hm.pid },
            L"--strip-mode always --enable-hide --test-no-mouse-hook", app, mainHwnd);

        bool all4Tracked = false;
        LRESULT tracked = 0, hidden = 0;
        if (started) {
            all4Tracked = waitUntil(3000.0, [&]() {
                tracked = SendMessageW(mainHwnd, kMsgTestQuery, 1, 0);
                hidden = SendMessageW(mainHwnd, kMsgTestQuery, 2, 0);
                return tracked == 4 && hidden == 4;
            });
        }
        closeAppCleanly(app, mainHwnd);
        waitUntil(2500.0, [&]() { return verify::runningStageDeckProcesses().empty(); }, 20.0);
        ha.stop(); hb.stop(); hc.stop(); hm.stop();

        bool logHasTracked4 = false;
        std::ifstream lf(logPath);
        std::string line;
        while (std::getline(lf, line)) {
            if (line.find("tracked=4") != std::string::npos) { logHasTracked4 = true; break; }
        }
        recordBool("ISO-2 Tracks and hides all 4 SDP4BFlightHelper window types (Normal/LWA/ULW)",
            started && all4Tracked && logHasTracked4,
            "tracked=" + std::to_string(tracked) + " hidden=" + std::to_string(hidden) +
            " logHasTracked4=" + std::to_string(logHasTracked4 ? 1 : 0));
    }

    // 3. Full flight + T1 restore + T2 2-flush drop + stow verification (--test-isolated-no-fg)
    {
        HelperProcess ha, hb, hc;
        const bool hOk =
            spawnHelper(selfExe, L"solid", 640, 180, 640, 440, RGB(40, 180, 220), L"FA", ha) &&
            spawnHelper(selfExe, L"solid", 640, 180, 640, 440, RGB(220, 120, 60), L"FB", hb) &&
            spawnHelper(selfExe, L"solid", 640, 180, 640, 440, RGB(120, 195, 85), L"FC", hc);
        verify::ScopedChildProcess app;
        HWND mainHwnd = nullptr;
        const fs::path logPath = tmpDir / L"iso_flight.log";
        const bool started = hOk && launchStageDeck(testExe, L"p4b_iso_flight",
            tmpDir / L"iso_flight_j.txt", logPath, tmpDir / L"iso_flight_wd.log",
            { ha.pid, hb.pid, hc.pid },
            L"--strip-mode always --enable-hide --test-no-mouse-hook --test-isolated-no-fg", app, mainHwnd);

        bool trackedOk = false, clickedOk = false, settledOk = false, stowedOk = false;
        LRESULT drawCount = 0, completedTx = 0, stageAfterStow = -1, hiddenAfter = -1;
        if (started) {
            trackedOk = waitUntil(3000.0, [&]() {
                return SendMessageW(mainHwnd, kMsgTestQuery, 1, 0) == 3 &&
                       SendMessageW(mainHwnd, kMsgTestQuery, 2, 0) == 3;
            });
            if (trackedOk) {
                const uint64_t prevTx = static_cast<uint64_t>(SendMessageW(mainHwnd, kMsgTestFlightQuery, 5, 0));
                clickedOk = (SendMessageW(mainHwnd, kMsgTestClickGroup, 0, reinterpret_cast<LPARAM>(hb.hwnd)) == 1);
                settledOk = clickedOk && waitSettledFlight(mainHwnd, prevTx + 1, 3000.0);
                drawCount = SendMessageW(mainHwnd, kMsgTestFlightQuery, 10, 0);
                completedTx = SendMessageW(mainHwnd, kMsgTestFlightQuery, 5, 0);
                hiddenAfter = SendMessageW(mainHwnd, kMsgTestQuery, 2, 0);
                const BOOL stowSent = (SendMessageW(mainHwnd, kMsgTestStowStage, 0, 0) != 0);
                stowedOk = stowSent && waitSettledFlight(mainHwnd, completedTx, 3000.0);
                stageAfterStow = SendMessageW(mainHwnd, kMsgTestFlightQuery, 7, 0);
            }
        }
        closeAppCleanly(app, mainHwnd);
        waitUntil(2500.0, [&]() { return verify::runningStageDeckProcesses().empty(); }, 20.0);
        ha.stop(); hb.stop(); hc.stop();

        bool hasStarted = false, hasT1 = false, hasT2 = false, hasTracked3 = false;
        std::ifstream lf(logPath);
        std::string line;
        while (std::getline(lf, line)) {
            if (line.find("tracked=3") != std::string::npos) hasTracked3 = true;
            if (line.find("Started tx=") != std::string::npos) hasStarted = true;
            if (line.find("T1 restored real window") != std::string::npos) hasT1 = true;
            if (line.find("T2 dropped flight overlay") != std::string::npos) hasT2 = true;
        }
        recordBool("ISO-3 Flight starts, draws FlightOverlay, finishes T1+T2 handoff and stows",
            started && trackedOk && clickedOk && settledOk && drawCount > 0 && completedTx >= 1 &&
            hiddenAfter == 2 && stowedOk && stageAfterStow == 0 &&
            hasTracked3 && hasStarted && hasT1 && hasT2,
            "trackedOk=" + std::to_string(trackedOk ? 1 : 0) +
            " clicked=" + std::to_string(clickedOk ? 1 : 0) +
            " settled=" + std::to_string(settledOk ? 1 : 0) +
            " draws=" + std::to_string(drawCount) +
            " tx=" + std::to_string(completedTx) +
            " hiddenAfter=" + std::to_string(hiddenAfter) +
            " stowed=" + std::to_string(stowedOk ? 1 : 0) +
            " T1=" + std::to_string(hasT1 ? 1 : 0) +
            " T2=" + std::to_string(hasT2 ? 1 : 0));
    }

    g_runtime.clearCaseDeadline();
    g_runtime.stopMonitor();
    fs::remove_all(tmpDir, ec);
    logLine("SelfCheckIsolated PASS=" + std::to_string(g_pass) + " FAIL=" + std::to_string(g_fail));
    return g_fail == 0 ? 0 : 1;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    verify::CpGuard cpGuard;

    if (argc >= 8 && std::wcscmp(argv[1], L"--flight-helper") == 0) {
        const std::wstring mode = argv[2];
        const int x = _wtoi(argv[3]);
        const int y = _wtoi(argv[4]);
        const int w = _wtoi(argv[5]);
        const int h = _wtoi(argv[6]);
        const COLORREF fill = static_cast<COLORREF>(wcstoul(argv[7], nullptr, 10));
        const std::wstring tag = (argc >= 9) ? argv[8] : L"SDP4B";
        return helper::runHelperMain(mode, x, y, w, h, fill, tag);
    }

    fs::path evDir;
    std::vector<std::wstring> onlyItems;
    bool selfCheckOnly = false;
    bool selfCheckIsoOnly = false;
    for (int i = 1; i < argc; ++i) {
        if (std::wcscmp(argv[i], L"--evidence-dir") == 0 && i + 1 < argc) {
            evDir = argv[++i];
        } else if (std::wcscmp(argv[i], L"--only") == 0 && i + 1 < argc) {
            const std::wstring list = argv[++i];
            size_t pos = 0;
            while (pos <= list.size()) {
                size_t comma = list.find(L',', pos);
                if (comma == std::wstring::npos) comma = list.size();
                const std::wstring item = list.substr(pos, comma - pos);
                if (!item.empty()) {
                    bool known = false;
                    for (const wchar_t* g : { L"release", L"launch", L"handoff", L"interrupt", L"anomalies", L"hardkill" }) {
                        const std::wstring full = std::wstring(L"PH4B.") + g;
                        if (full.rfind(item, 0) == 0 || full.rfind(L"PH4B." + item, 0) == 0) known = true;
                    }
                    if (!known) {
                        std::printf("Unknown --only group: %s\n", wideToUtf8(item).c_str());
                        return verify::kExitBadArgs;
                    }
                    onlyItems.push_back(item);
                }
                pos = comma + 1;
            }
        } else if (std::wcscmp(argv[i], L"--self-check-analysis") == 0) {
            selfCheckOnly = true;
        } else if (std::wcscmp(argv[i], L"--self-check-isolated") == 0) {
            selfCheckIsoOnly = true;
        } else {
            std::printf("Unknown or incomplete argument: %s\n", wideToUtf8(argv[i]).c_str());
            return verify::kExitBadArgs;
        }
    }

    if (selfCheckOnly) {
        return runSelfCheckAnalysis();
    }

    const fs::path selfExe = verify::selfPath();
    const fs::path root = verify::projectRoot(selfExe);
    const fs::path releaseExe = selfExe.parent_path().parent_path() / L"src" / L"StageDeck.exe";
    const fs::path testExe = selfExe.parent_path().parent_path() / L"src" / L"StageDeckTest.exe";
    const fs::path watchdogExe = selfExe.parent_path().parent_path() / L"src" / L"StageDeckWatchdog.exe";
    const fs::path watchdogTestExe = selfExe.parent_path().parent_path() / L"src" / L"StageDeckWatchdogTest.exe";

    if (selfCheckIsoOnly) {
        return runSelfCheckIsolated(testExe, selfExe);
    }

    const std::vector<verify::FreshnessTarget> targets{
        { releaseExe, verify::defaultAppFreshnessInputs(root) },
        { testExe, verify::defaultAppFreshnessInputs(root) },
        { watchdogExe, verify::defaultWatchdogFreshnessInputs(root) },
        { watchdogTestExe, verify::defaultWatchdogFreshnessInputs(root) },
        { selfExe, { root / L"tests" / L"phase4_flight_verify.cpp", root / L"tests" / L"verify_common.h" } },
    };

    verify::PreflightInfo pre{};
    const int preRc = verify::runPreflight(targets, pre);
    if (preRc != verify::kExitPass) {
        return preRc;
    }

    if (evDir.empty()) {
        evDir = root / L"evidence" / L"phase4" / (L"step3b_verify_" + verify::timestamp());
    }
    std::vector<std::pair<std::wstring, std::wstring>> archived;
    if (!verify::archiveExistingEvidence(evDir, { L"verify.log", L"phase4_launch_curves.csv" }, verify::timestamp(), archived)) {
        return verify::kExitEvidenceError;
    }

    g_logFile.open(evDir / L"verify.log", std::ios::binary | std::ios::app);
    if (!g_logFile.is_open()) {
        std::printf("EVIDENCE_ERROR: cannot open %s\n", wideToUtf8((evDir / L"verify.log").wstring()).c_str());
        return verify::kExitEvidenceError;
    }

    if (!g_runtime.initJob()) return verify::kExitEnvError;
    g_runtime.startMonitor([](const std::string& s) { logLine(s); });
    const HRESULT hrRo = RoInitialize(RO_INIT_MULTITHREADED);

    HelperProcess jobAnchor;
    if (spawnHelper(selfExe, L"anchor",
            std::max<int>(0, GetSystemMetrics(SM_CXSCREEN) - 60),
            std::max<int>(0, GetSystemMetrics(SM_CYSCREEN) - 40),
            48, 24, RGB(80, 80, 90), L"FGAnchor", jobAnchor)) {
        g_jobAnchorHwnd = jobAnchor.hwnd;
    }

    const auto userWindowsBefore = captureUserWindows();

    const auto want = [&](const wchar_t* c) {
        if (onlyItems.empty()) return true;
        const std::wstring name = c;
        for (const auto& it : onlyItems) {
            if (name.rfind(it, 0) == 0 || name.rfind(L"PH4B." + it, 0) == 0) return true;
        }
        return false;
    };
    {
        // Rough per-group wall-clock estimates (seconds) from the last real-desktop run.
        const struct { const wchar_t* name; int sec; } groups[] = {
            { L"PH4B.release", 3 }, { L"PH4B.launch", 8 }, { L"PH4B.handoff", 175 },
            { L"PH4B.interrupt", 40 }, { L"PH4B.anomalies", 15 }, { L"PH4B.hardkill", 60 },
        };
        int total = 0;
        std::string names;
        for (const auto& g : groups) {
            if (!want(g.name)) continue;
            total += g.sec;
            if (!names.empty()) names += ",";
            names += wideToUtf8(g.name);
        }
        logLine("Estimated duration: ~" + std::to_string(total) + " s (groups: " + names + ")");
    }
    const auto runGroup = [&](const wchar_t* name, auto&& fn) {
        if (!want(name)) return;
        const double t0 = verify::nowMs();
        fn();
        logLine("  [TIME] " + wideToUtf8(name) + " took " + std::to_string(static_cast<int>((verify::nowMs() - t0) / 1000.0)) + " s");
    };
    runGroup(L"PH4B.release",   [&]() { runCaseRelease(releaseExe, selfExe, evDir); });
    runGroup(L"PH4B.launch",    [&]() { runCaseLaunch(testExe, selfExe, evDir); });
    runGroup(L"PH4B.handoff",   [&]() { runCaseHandoff(testExe, selfExe, evDir); });
    runGroup(L"PH4B.interrupt", [&]() { runCaseInterrupt(testExe, selfExe, evDir); });
    runGroup(L"PH4B.anomalies", [&]() { runCaseAnomalies(testExe, selfExe, evDir); });
    runGroup(L"PH4B.hardkill",  [&]() { runCaseHardKill20x(testExe, selfExe, evDir); });

    waitUntil(3000.0, [&]() { return verify::runningStageDeckProcesses().empty(); }, 20.0);
    g_jobAnchorHwnd = nullptr;
    jobAnchor.stop();
    const auto userWindowsAfter = captureUserWindows();
    std::vector<std::string> userDiffLines;
    const std::string userSummary = compareUserWindows(userWindowsBefore, userWindowsAfter, userDiffLines);
    recordBool("PH4B.safety.userWindowsUnchanged All non-job user windows unchanged before/after run",
        userDiffLines.empty(), userSummary);
    for (const auto& dl : userDiffLines) {
        logLine("  [USER_WIN_DIFF] " + dl);
    }

    if (SUCCEEDED(hrRo)) RoUninitialize();
    g_runtime.stopMonitor();

    logLine("\n=== SUMMARY: PASS=" + std::to_string(g_pass) + " FAIL=" + std::to_string(g_fail) +
        " UNVERIFIED=" + std::to_string(g_unverified) + " ===");
    return (g_fail == 0) ? verify::kExitPass : verify::kExitFail;
}
