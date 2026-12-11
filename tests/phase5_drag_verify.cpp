#include "common/LayoutTokens.h"
#include "common/MotionTokens.h"
#include "common/Utf8.h"
#include "core/SlotLayout.h"
#include "verify_common.h"

#include <windows.h>
#include <dwmapi.h>
#include <shellscalingapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace stagedeck;
namespace fs = std::filesystem;

constexpr UINT kMsgTestQuery       = WM_APP + 15;
constexpr UINT kMsgTestStripQuery  = WM_APP + 26;
constexpr UINT kMsgTestClickGroup  = WM_APP + 31;
constexpr UINT kMsgTestFlightQuery = WM_APP + 33;
constexpr UINT kMsgTestDragBegin   = WM_APP + 34;
constexpr UINT kMsgTestDragMove    = WM_APP + 35;
constexpr UINT kMsgTestDragEnd     = WM_APP + 36;
constexpr UINT kMsgTestDragQuery   = WM_APP + 37;
constexpr UINT kMsgTestStripPull   = WM_APP + 45;

constexpr wchar_t kHelperClass[] = L"SDP5DragHelper";
constexpr UINT kMsgHelperCmd = WM_APP + 120; // wp=1: top/fg, wp=3: close, wp=6: AllowSetForegroundWindow(lp)

int g_pass = 0;
int g_fail = 0;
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

void recordBool(const char* name, bool ok, const std::string& detail = {}) {
    if (ok) ++g_pass;
    else ++g_fail;
    std::ostringstream oss;
    oss << "[" << (ok ? "PASS" : "FAIL") << "] " << name;
    if (!detail.empty()) oss << " -- " << detail;
    logLine(oss.str());
}

void waitSleep(double ms) {
    const double end = verify::nowMs() + ms;
    while (verify::nowMs() < end) {
        g_runtime.checkDeadline();
        const double left = end - verify::nowMs();
        if (left <= 0.0) break;
        Sleep(static_cast<DWORD>(std::min(left, 15.0)));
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
// Job-scoped safety guards & user window snapshot (never touches any process outside this test's Job Object)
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
            if (!alive) continue;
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

// ---------------------------------------------------------------------------------------------------------------------
// Self-owned helper window process
// ---------------------------------------------------------------------------------------------------------------------
namespace helper {

struct HelperState {
    COLORREF fill = RGB(70, 170, 220);
};

LRESULT CALLBACK wndProc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hw, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hw, msg, wp, lp);
    }
    auto* st = reinterpret_cast<HelperState*>(GetWindowLongPtrW(hw, GWLP_USERDATA));
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT && st) {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hw, &ps);
        RECT rc{};
        GetClientRect(hw, &rc);
        HBRUSH br = CreateSolidBrush(st->fill);
        FillRect(dc, &rc, br);
        DeleteObject(br);
        EndPaint(hw, &ps);
        return 0;
    }
    if (msg == kMsgHelperCmd) {
        if (wp == 1) {
            SetForegroundWindow(hw);
            SetWindowPos(hw, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        } else if (wp == 3) {
            PostMessageW(hw, WM_CLOSE, 0, 0);
        } else if (wp == 6) {
            AllowSetForegroundWindow(static_cast<DWORD>(lp));
        }
        return 1;
    }
    if (msg == WM_CLOSE) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hw, msg, wp, lp);
}

int runHelperMain(int x, int y, int w, int h, COLORREF fill, const std::wstring& propTag) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kHelperClass;
    RegisterClassExW(&wc);

    HelperState st{ fill };
    HWND hwnd = CreateWindowExW(WS_EX_APPWINDOW, kHelperClass, L"SDP5Helper", WS_OVERLAPPEDWINDOW,
        x, y, w, h, nullptr, nullptr, wc.hInstance, &st);
    if (!hwnd) return 5;
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd);
    SetPropW(hwnd, propTag.c_str(), reinterpret_cast<HANDLE>(1));

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (IsWindow(hwnd)) DestroyWindow(hwnd);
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

bool spawnHelper(const fs::path& selfExe, int x, int y, int w, int h, COLORREF fill, const std::wstring& tag, HelperProcess& out) {
    out.stop();
    std::wstringstream cmd;
    cmd << L"\"" << selfExe.wstring() << L"\" --drag-helper "
        << x << L" " << y << L" " << w << L" " << h
        << L" " << static_cast<unsigned long>(fill) << L" " << tag;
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
    const std::wstring readyName = L"Local\\SDP5DragReady_" + tag;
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

void grantForegroundToApp(HWND mainHwnd, const std::vector<HWND>& helpers) {
    DWORD appPid = 0;
    if (mainHwnd) GetWindowThreadProcessId(mainHwnd, &appPid);
    if (appPid == 0) return;
    const HWND fg = GetForegroundWindow();
    if (fg && isHwndInOurJob(fg)) {
        for (HWND h : helpers) {
            if (h && h == fg) {
                SendMessageW(h, kMsgHelperCmd, 6, static_cast<LPARAM>(appPid));
                break;
            }
        }
    }
    AllowSetForegroundWindow(appPid);
}

bool waitSettledFlightAndDrag(HWND mainHwnd, double timeoutMs = 2500.0) {
    return waitUntil(timeoutMs, [&]() {
        const LRESULT flightActive = SendMessageW(mainHwnd, kMsgTestFlightQuery, 1, 0);
        const LRESULT dragPhase = SendMessageW(mainHwnd, kMsgTestDragQuery, 1, 0);
        const LRESULT shown = SendMessageW(mainHwnd, kMsgTestFlightQuery, 4, 0);
        return flightActive == 0 && dragPhase == 0 && shown == 0;
    });
}

void runDragVerificationSuite(const fs::path& testExe, const fs::path& selfExe, const fs::path& evDir, bool isIsolatedDesktop) {
    g_runtime.setCaseDeadline("PH5.dragSuite", 90.0);
    logLine(std::string("\n=== [PH5.dragSuite] End-to-End Drag Shrink, Merge, Gap Slot 0, Split, Cancel & Close (") +
        (isIsolatedDesktop ? "Isolated Desktop" : "Real Default Desktop") + ") ===");

    // 1. Safety gate self-check
    {
        DWORD foreignPid = 42424242;
        HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (hSnap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(hSnap, &pe)) {
                do {
                    if (pe.th32ProcessID > 4 && pe.th32ProcessID != GetCurrentProcessId() &&
                        !isPidInOurJob(pe.th32ProcessID)) {
                        foreignPid = pe.th32ProcessID;
                        break;
                    }
                } while (Process32NextW(hSnap, &pe));
            }
            CloseHandle(hSnap);
        }
        verify::ScopedChildProcess dummy;
        HWND dummyHwnd = nullptr;
        const bool rejectedForeign = !launchStageDeck(testExe, L"p5_bad_pid",
            evDir / L"p5_bad_j.txt", evDir / L"p5_bad.log", evDir / L"p5_bad_wd.log",
            { foreignPid }, L"--dry-run --no-watchdog", dummy, dummyHwnd);
        recordBool("PH5.1 Safety gate refuses non-job --allow-pid", rejectedForeign);
    }

    // Spawn 3 test-job helper windows
    HelperProcess ha, hb, hc;
    if (!spawnHelper(selfExe, 800, 220, 720, 520, RGB(40, 180, 220), L"P5A", ha) ||
        !spawnHelper(selfExe, 820, 240, 720, 520, RGB(220, 120, 60), L"P5B", hb) ||
        !spawnHelper(selfExe, 840, 260, 720, 520, RGB(120, 195, 85), L"P5C", hc)) {
        recordBool("PH5.helpers", false, "failed to spawn job helpers");
        ha.stop(); hb.stop(); hc.stop();
        g_runtime.clearCaseDeadline();
        return;
    }

    if (!isIsolatedDesktop && isHwndInOurJob(ha.hwnd)) {
        SwitchToThisWindow(ha.hwnd, TRUE);
        waitUntil(800.0, [&]() { return GetForegroundWindow() == ha.hwnd; });
    }

    std::wstring extraFlags = L"--strip --enable-hide --test-no-mouse-hook --test-allow-overlay-capture";
    if (isIsolatedDesktop) {
        extraFlags += L" --test-isolated-no-fg";
    }

    verify::ScopedChildProcess app;
    HWND mainHwnd = nullptr;
    const fs::path logPath = evDir / L"p5_drag.log";
    if (!launchStageDeck(testExe, L"p5_drag", evDir / L"p5_drag_j.txt", logPath, evDir / L"p5_drag_wd.log",
            { ha.pid, hb.pid, hc.pid }, extraFlags, app, mainHwnd)) {
        recordBool("PH5.start", false, "failed to start StageDeckTest");
        ha.stop(); hb.stop(); hc.stop();
        g_runtime.clearCaseDeadline();
        return;
    }

    const std::vector<HWND> helpers{ ha.hwnd, hb.hwnd, hc.hwnd };
    waitUntil(3000.0, [&]() { return SendMessageW(mainHwnd, kMsgTestQuery, 1, 0) == 3; });

    // Ensure ha is on stage before starting drag tests
    if (SendMessageW(mainHwnd, kMsgTestFlightQuery, 7, 0) !=
        SendMessageW(mainHwnd, kMsgTestFlightQuery, 13, reinterpret_cast<LPARAM>(ha.hwnd))) {
        grantForegroundToApp(mainHwnd, helpers);
        SendMessageW(mainHwnd, kMsgTestClickGroup, 0, reinterpret_cast<LPARAM>(ha.hwnd));
        waitSettledFlightAndDrag(mainHwnd, 3000.0);
    }

    RECT haOrigRc{};
    GetWindowRect(ha.hwnd, &haOrigRc);

    const HMONITOR priMon = MonitorFromWindow(mainHwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(priMon, &mi);
    UINT dpiX = 96, dpiY = 96;
    if (FAILED(GetDpiForMonitor(priMon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY))) dpiX = 96;
    const float monDpi = static_cast<float>(dpiX) / 96.0f;
    const int monW = static_cast<int>(std::max<LONG>(1, mi.rcMonitor.right - mi.rcMonitor.left));
    const int monH = static_cast<int>(std::max<LONG>(1, mi.rcMonitor.bottom - mi.rcMonitor.top));
    const auto expectedSlotGeom = core::computeSlotGeometry(
        monH, monDpi, 3, layout::LayoutTokens{}, monW);
    const int cardMaxW = static_cast<int>(std::ceil(expectedSlotGeom.cardMaxW));
    const int cardMaxH = static_cast<int>(std::ceil(expectedSlotGeom.cardMaxH));
    const auto looksOffscreenOrHidden = [](HWND hw) -> bool {
        if (!IsWindowVisible(hw)) return true;
        COLORREF key = 0;
        BYTE alpha = 255;
        DWORD lwaFlags = 0;
        if (GetLayeredWindowAttributes(hw, &key, &alpha, &lwaFlags) &&
            (lwaFlags & LWA_ALPHA) && alpha == 0) {
            return true;
        }
        RECT rc{};
        if (!GetWindowRect(hw, &rc)) return true;
        return rc.left <= -10000 || rc.top <= -10000;
    };

    // 2. Drag ha into strip zone -> shrinks to <= card size smoothly at VSync cadence, ha hidden (no pop-back),
    //    no oversized half-screen overlay/blur window, drag out expands back, Esc restores origin.
    {
        const WPARAM grabPt = MAKELPARAM(1000, 260);
        const bool begun = SendMessageW(mainHwnd, kMsgTestDragBegin, grabPt, reinterpret_cast<LPARAM>(ha.hwnd)) == 1;
        LRESULT prevDraws = SendMessageW(mainHwnd, kMsgTestFlightQuery, 10, 0);
        double prevDrawMs = verify::nowMs();
        std::vector<double> drawIntervals;
        for (int step = 0; step < 48; ++step) {
            const int x = 420 - (step * 5);
            SendMessageW(mainHwnd, kMsgTestDragMove, std::max(180, x), 400);
            waitSleep(8.0);
            const LRESULT nowDraws = SendMessageW(mainHwnd, kMsgTestFlightQuery, 10, 0);
            if (nowDraws > prevDraws) {
                const double nowT = verify::nowMs();
                if (!drawIntervals.empty() || prevDraws > 0) {
                    drawIntervals.push_back(nowT - prevDrawMs);
                }
                prevDraws = nowDraws;
                prevDrawMs = nowT;
            }
        }
        double medianIntervalMs = 999.0;
        if (!drawIntervals.empty()) {
            std::sort(drawIntervals.begin(), drawIntervals.end());
            medianIntervalMs = drawIntervals[drawIntervals.size() / 2];
        }
        const bool shrunkInZone = waitUntil(800.0, [&]() {
            return SendMessageW(mainHwnd, kMsgTestDragQuery, 2, 0) == 1 &&
                   SendMessageW(mainHwnd, kMsgTestDragQuery, 3, 0) >= 950 &&
                   SendMessageW(mainHwnd, kMsgTestDragQuery, 6, 0) <= cardMaxW + 2 &&
                   SendMessageW(mainHwnd, kMsgTestDragQuery, 7, 0) <= cardMaxH + 2;
        });
        const bool flightShownDuringDrag = SendMessageW(mainHwnd, kMsgTestFlightQuery, 4, 0) == 1;
        const bool realHiddenDuringDrag = looksOffscreenOrHidden(ha.hwnd);
        const bool smoothCadence = isIsolatedDesktop ? (drawIntervals.size() >= 1) : (medianIntervalMs <= 20.0);
        const LRESULT dragW = SendMessageW(mainHwnd, kMsgTestDragQuery, 6, 0);
        const LRESULT dragH = SendMessageW(mainHwnd, kMsgTestDragQuery, 7, 0);
        const LRESULT stripStateInDrag = SendMessageW(mainHwnd, kMsgTestStripQuery, 7, 0); // 6 == StripAnimState::DragShown

        // Drag outside strip zone (x = 900) -> expands back, strip stays DragShown
        SendMessageW(mainHwnd, kMsgTestDragMove, 900, 400);
        const bool expandedOut = waitUntil(1200.0, [&]() {
            return SendMessageW(mainHwnd, kMsgTestDragQuery, 2, 0) == 0 &&
                   SendMessageW(mainHwnd, kMsgTestDragQuery, 3, 0) <= 100;
        });
        const LRESULT stripStateStillDragShown = SendMessageW(mainHwnd, kMsgTestStripQuery, 7, 0);

        // Drag back inside strip zone (x = 180) and press Esc (cancel)
        SendMessageW(mainHwnd, kMsgTestDragMove, 180, 400);
        waitUntil(1000.0, [&]() { return SendMessageW(mainHwnd, kMsgTestDragQuery, 3, 0) >= 800; });
        const bool cancelSent = SendMessageW(mainHwnd, kMsgTestDragEnd, static_cast<WPARAM>(-1), 0) == 1;
        const bool cancelSettled = cancelSent && waitSettledFlightAndDrag(mainHwnd, 2500.0);

        RECT afterCancelRc{};
        GetWindowRect(ha.hwnd, &afterCancelRc);
        const bool rectRestored = std::abs(afterCancelRc.left - haOrigRc.left) <= 2 &&
                                  std::abs(afterCancelRc.top - haOrigRc.top) <= 2 &&
                                  IsWindowVisible(ha.hwnd);
        recordBool("PH5.2 Drag shrink<=cardSize, 1-frame proxy cadence, hidden source, DragShown & Esc cancel",
            begun && shrunkInZone && flightShownDuringDrag && realHiddenDuringDrag && smoothCadence &&
            stripStateInDrag == 6 && expandedOut && stripStateStillDragShown == 6 && cancelSettled && rectRestored,
            "begun=" + std::to_string(begun ? 1 : 0) +
            " shrunk=" + std::to_string(shrunkInZone ? 1 : 0) +
            " size=" + std::to_string(dragW) + "x" + std::to_string(dragH) +
            " max=" + std::to_string(cardMaxW) + "x" + std::to_string(cardMaxH) +
            " shown=" + std::to_string(flightShownDuringDrag ? 1 : 0) +
            " hidden=" + std::to_string(realHiddenDuringDrag ? 1 : 0) +
            " medMs=" + std::to_string(static_cast<int>(std::lround(medianIntervalMs))) +
            " draws=" + std::to_string(drawIntervals.size()) +
            " expanded=" + std::to_string(expandedOut ? 1 : 0) +
            " rectRestored=" + std::to_string(rectRestored ? 1 : 0));
    }

    // 3. Drag ha to strip gap (y = 10, above Slot 0) -> inserts new card at Slot 0, stage becomes empty
    GroupId gidHa = static_cast<GroupId>(SendMessageW(mainHwnd, kMsgTestFlightQuery, 13, reinterpret_cast<LPARAM>(ha.hwnd)));
    {
        SendMessageW(mainHwnd, kMsgTestDragBegin, MAKELPARAM(1000, 260), reinterpret_cast<LPARAM>(ha.hwnd));
        SendMessageW(mainHwnd, kMsgTestDragMove, 180, 10);
        waitSleep(120.0);
        const bool droppedGap = SendMessageW(mainHwnd, kMsgTestDragEnd, 180, 10) == 1;
        const bool gapSettled = droppedGap && waitSettledFlightAndDrag(mainHwnd, 2500.0);
        const LRESULT outcome = SendMessageW(mainHwnd, kMsgTestDragQuery, 9, 0); // 2 == NewCardSlot0
        gidHa = static_cast<GroupId>(SendMessageW(mainHwnd, kMsgTestFlightQuery, 13, reinterpret_cast<LPARAM>(ha.hwnd)));
        const GroupId topStripGid = static_cast<GroupId>(SendMessageW(mainHwnd, kMsgTestDragQuery, 12, 0));
        const LRESULT stageAfterGap = SendMessageW(mainHwnd, kMsgTestFlightQuery, 7, 0);
        recordBool("PH5.3 Drop in gap inserts card at Slot 0 and flies 270 ms",
            gapSettled && outcome == 2 && gidHa != 0 && topStripGid == gidHa && stageAfterGap == 0,
            "outcome=" + std::to_string(outcome) +
            " topGid=" + std::to_string(topStripGid) +
            " haNewGid=" + std::to_string(gidHa) +
            " stage=" + std::to_string(stageAfterGap));
    }

    // 4. Bring hc to Stage, drag hc onto Slot 0 card (ha) -> merges hc into ha's group (0 / 33 / 140 ms), then click merged group & split hc out
    {
        grantForegroundToApp(mainHwnd, helpers);
        SendMessageW(mainHwnd, kMsgTestClickGroup, 0, reinterpret_cast<LPARAM>(hc.hwnd));
        waitSettledFlightAndDrag(mainHwnd, 2500.0);

        const int slot0CenterY = static_cast<int>(SendMessageW(mainHwnd, kMsgTestDragQuery, 13, 0));

        SendMessageW(mainHwnd, kMsgTestDragBegin, MAKELPARAM(1000, 280), reinterpret_cast<LPARAM>(hc.hwnd));
        SendMessageW(mainHwnd, kMsgTestDragMove, 180, slot0CenterY);
        const bool hoveredSlot0 = waitUntil(1000.0, [&]() {
            return static_cast<GroupId>(SendMessageW(mainHwnd, kMsgTestDragQuery, 8, 0)) == gidHa;
        });
        const bool mergedDrop = SendMessageW(mainHwnd, kMsgTestDragEnd, 180, slot0CenterY) == 1;
        const LRESULT groupSizeImmediate = SendMessageW(mainHwnd, kMsgTestDragQuery, 11, static_cast<LPARAM>(gidHa));
        const bool iconHidden0 = (SendMessageW(mainHwnd, kMsgTestDragQuery, 10, 0) == 1);
        const bool ghostShown0 = (SendMessageW(mainHwnd, kMsgTestFlightQuery, 4, 0) == 1);
        const bool iconRevealed33 = waitUntil(90.0, [&]() {
            return SendMessageW(mainHwnd, kMsgTestDragQuery, 10, 0) == 0;
        });
        const bool ghostStillShownMid = (SendMessageW(mainHwnd, kMsgTestFlightQuery, 4, 0) == 1);
        const bool mergeSettled = mergedDrop && waitSettledFlightAndDrag(mainHwnd, 2500.0);
        waitSleep(100.0);
        const bool hcStayedHiddenAfterDrop = looksOffscreenOrHidden(hc.hwnd);
        const LRESULT outcome = SendMessageW(mainHwnd, kMsgTestDragQuery, 9, 0); // 1 == Merged

        // Now click merged group gidHa ([ha, hc]) onto Stage, then drag hc to gap (y = 10) to split hc back to Slot 0
        grantForegroundToApp(mainHwnd, helpers);
        SendMessageW(mainHwnd, kMsgTestClickGroup, static_cast<WPARAM>(gidHa), 0);
        waitSettledFlightAndDrag(mainHwnd, 2500.0);

        SendMessageW(mainHwnd, kMsgTestDragBegin, MAKELPARAM(1000, 280), reinterpret_cast<LPARAM>(hc.hwnd));
        SendMessageW(mainHwnd, kMsgTestDragMove, 180, 10);
        waitSleep(80.0);
        SendMessageW(mainHwnd, kMsgTestDragEnd, 180, 10);
        const bool splitSettled = waitSettledFlightAndDrag(mainHwnd, 2500.0);
        const LRESULT haGroupSizeAfterSplit = SendMessageW(mainHwnd, kMsgTestDragQuery, 11, static_cast<LPARAM>(gidHa));
        const LRESULT stageStillHa = SendMessageW(mainHwnd, kMsgTestFlightQuery, 7, 0);

        recordBool("PH5.4 Drop on card merges (0ms layer + 33ms icon + 140ms ghost, no pop-back) & split",
            hoveredSlot0 && groupSizeImmediate == 2 && iconHidden0 && ghostShown0 &&
            iconRevealed33 && ghostStillShownMid && mergeSettled && hcStayedHiddenAfterDrop &&
            outcome == 1 && splitSettled && haGroupSizeAfterSplit == 1 && static_cast<GroupId>(stageStillHa) == gidHa,
            "hovered=" + std::to_string(hoveredSlot0 ? 1 : 0) +
            " sizeImm=" + std::to_string(groupSizeImmediate) +
            " icon0=" + std::to_string(iconHidden0 ? 1 : 0) +
            " ghost0=" + std::to_string(ghostShown0 ? 1 : 0) +
            " icon33=" + std::to_string(iconRevealed33 ? 1 : 0) +
            " ghostMid=" + std::to_string(ghostStillShownMid ? 1 : 0) +
            " stayedHidden=" + std::to_string(hcStayedHiddenAfterDrop ? 1 : 0) +
            " mergeSettled=" + std::to_string(mergeSettled ? 1 : 0) +
            " splitSettled=" + std::to_string(splitSettled ? 1 : 0));
    }

    // 5. Outside drop moves window & mid-drag close recovers cleanly
    {
        SendMessageW(mainHwnd, kMsgTestDragBegin, MAKELPARAM(900, 260), reinterpret_cast<LPARAM>(ha.hwnd));
        SendMessageW(mainHwnd, kMsgTestDragMove, 180, 300);
        waitSleep(60.0);
        SendMessageW(mainHwnd, kMsgTestDragMove, 1050, 340);
        waitSleep(60.0);
        const bool outDropped = SendMessageW(mainHwnd, kMsgTestDragEnd, 1050, 340) == 1;
        const LRESULT outOutcome = SendMessageW(mainHwnd, kMsgTestDragQuery, 9, 0); // 3 == DroppedOutside

        // Start dragging ha again, then close ha mid-drag
        SendMessageW(mainHwnd, kMsgTestDragBegin, MAKELPARAM(1050, 340), reinterpret_cast<LPARAM>(ha.hwnd));
        SendMessageW(mainHwnd, kMsgTestDragMove, 180, 300);
        waitSleep(60.0);
        ha.stop();
        const bool closeCleaned = waitUntil(2500.0, [&]() {
            return SendMessageW(mainHwnd, kMsgTestDragQuery, 1, 0) == 0;
        });
        recordBool("PH5.5 Outside drop moves window without stowing & mid-drag window close cleans up safely",
            outDropped && outOutcome == 3 && closeCleaned,
            "outOutcome=" + std::to_string(outOutcome) +
            " closeCleaned=" + std::to_string(closeCleaned ? 1 : 0));
    }

    // 6. Strip card pull-right onto occupied stage merges windows onto active stage (both windows visible together)
    {
        grantForegroundToApp(mainHwnd, helpers);
        SendMessageW(mainHwnd, kMsgTestClickGroup, 0, reinterpret_cast<LPARAM>(hb.hwnd));
        waitSettledFlightAndDrag(mainHwnd, 2500.0);

        const GroupId gidHb = static_cast<GroupId>(
            SendMessageW(mainHwnd, kMsgTestFlightQuery, 13, reinterpret_cast<LPARAM>(hb.hwnd)));
        const GroupId gidHc = static_cast<GroupId>(
            SendMessageW(mainHwnd, kMsgTestFlightQuery, 13, reinterpret_cast<LPARAM>(hc.hwnd)));

        // Pulling inside empty strip space and releasing cancels cleanly without pulling hc onto stage
        const int emptyStripY = std::max(12, static_cast<int>(expectedSlotGeom.top0 * 0.35f));
        const bool pullStartCancel = SendMessageW(mainHwnd, kMsgTestStripPull, 1, static_cast<LPARAM>(gidHc)) == 1;
        const LRESULT phaseInDrag = SendMessageW(mainHwnd, kMsgTestStripPull, 5, 0);
        SendMessageW(mainHwnd, kMsgTestStripPull, 2, MAKELPARAM(220, emptyStripY));
        const bool pullRet = SendMessageW(mainHwnd, kMsgTestStripPull, 3, MAKELPARAM(220, emptyStripY)) == 1;
        waitSettledFlightAndDrag(mainHwnd, 2500.0);
        const bool hcStillStowed = looksOffscreenOrHidden(hc.hwnd);

        // Pull hc rightward out of strip onto occupied stage (hb remains visible, hc joins same stage)
        grantForegroundToApp(mainHwnd, helpers);
        const bool pullStart = SendMessageW(mainHwnd, kMsgTestStripPull, 1, static_cast<LPARAM>(gidHc)) == 1;
        SendMessageW(mainHwnd, kMsgTestStripPull, 2, MAKELPARAM(1200, 480));
        waitSleep(60.0);
        const bool flightShownDuringPull = SendMessageW(mainHwnd, kMsgTestFlightQuery, 4, 0) == 1;
        const bool pullDrop = SendMessageW(mainHwnd, kMsgTestStripPull, 3, MAKELPARAM(1200, 480)) == 1;
        const bool pullSettled = waitSettledFlightAndDrag(mainHwnd, 2500.0);

        const GroupId stageAfterPull = static_cast<GroupId>(SendMessageW(mainHwnd, kMsgTestFlightQuery, 7, 0));
        const GroupId hcGroupAfterPull = static_cast<GroupId>(
            SendMessageW(mainHwnd, kMsgTestFlightQuery, 13, reinterpret_cast<LPARAM>(hc.hwnd)));
        const LRESULT stageSizeAfterPull = SendMessageW(mainHwnd, kMsgTestDragQuery, 11, static_cast<LPARAM>(gidHb));
        const bool bothVisible = !looksOffscreenOrHidden(hb.hwnd) && !looksOffscreenOrHidden(hc.hwnd);

        recordBool("PH5.6 Strip card pull-right adds group onto occupied stage cleanly (plus strip return cancel)",
            pullStartCancel && phaseInDrag == 1 && pullRet && hcStillStowed &&
            pullStart && flightShownDuringPull && pullDrop && pullSettled &&
            stageAfterPull == gidHb && hcGroupAfterPull == gidHb &&
            stageSizeAfterPull == 2 && bothVisible,
            "cancelOk=" + std::to_string((pullStartCancel && hcStillStowed) ? 1 : 0) +
            " pullShown=" + std::to_string(flightShownDuringPull ? 1 : 0) +
            " settled=" + std::to_string(pullSettled ? 1 : 0) +
            " stageMatch=" + std::to_string((stageAfterPull == gidHb && hcGroupAfterPull == gidHb) ? 1 : 0) +
            " size=" + std::to_string(stageSizeAfterPull) +
            " bothVisible=" + std::to_string(bothVisible ? 1 : 0));
    }

    // 7. Direct strip-to-strip card drag merges two stowed strip cards into one stacked group (without opening stage)
    {
        // Split hc to strip Slot 0, then stow hb to strip Slot 0 -> two separate strip cards: Slot 0 = hb, Slot 1 = hc.
        SendMessageW(mainHwnd, kMsgTestDragBegin, MAKELPARAM(1000, 280), reinterpret_cast<LPARAM>(hc.hwnd));
        SendMessageW(mainHwnd, kMsgTestDragMove, 180, 10);
        waitSleep(80.0);
        SendMessageW(mainHwnd, kMsgTestDragEnd, 180, 10);
        waitSettledFlightAndDrag(mainHwnd, 2500.0);

        SendMessageW(mainHwnd, kMsgTestDragBegin, MAKELPARAM(1000, 280), reinterpret_cast<LPARAM>(hb.hwnd));
        SendMessageW(mainHwnd, kMsgTestDragMove, 180, 10);
        waitSleep(80.0);
        SendMessageW(mainHwnd, kMsgTestDragEnd, 180, 10);
        waitSettledFlightAndDrag(mainHwnd, 2500.0);

        const GroupId gidHbStrip = static_cast<GroupId>(
            SendMessageW(mainHwnd, kMsgTestFlightQuery, 13, reinterpret_cast<LPARAM>(hb.hwnd)));
        const GroupId gidHcStrip = static_cast<GroupId>(
            SendMessageW(mainHwnd, kMsgTestFlightQuery, 13, reinterpret_cast<LPARAM>(hc.hwnd)));
        const LRESULT stripCountBefore = SendMessageW(mainHwnd, kMsgTestFlightQuery, 8, 0);

        const int slotX = static_cast<int>(SendMessageW(mainHwnd, kMsgTestDragQuery, 15, 0));
        const int slot0Y = static_cast<int>(SendMessageW(mainHwnd, kMsgTestDragQuery, 13, 0));
        const int slot1Y = static_cast<int>(SendMessageW(mainHwnd, kMsgTestDragQuery, 13, 1));

        // Begin dragging Slot 1 (hc) inside strip; hovering its own vacated slot must NOT mark a merge target.
        const bool dragStartOk = SendMessageW(mainHwnd, kMsgTestStripPull, 1, static_cast<LPARAM>(gidHcStrip)) == 1;
        SendMessageW(mainHwnd, kMsgTestStripPull, 2, MAKELPARAM(slotX, slot1Y));
        waitSleep(180.0);
        const GroupId selfHoverTarget = static_cast<GroupId>(SendMessageW(mainHwnd, kMsgTestDragQuery, 14, 0));

        // Drag Slot 1 (hc) directly vertically onto Slot 0 (hb) -> merge target latches to gidHbStrip.
        SendMessageW(mainHwnd, kMsgTestStripPull, 2, MAKELPARAM(slotX, slot0Y));
        const bool mergeTargetLatched = waitUntil(1200.0, [&]() {
            SendMessageW(mainHwnd, kMsgTestStripPull, 2, MAKELPARAM(slotX, slot0Y));
            return static_cast<GroupId>(SendMessageW(mainHwnd, kMsgTestDragQuery, 14, 0)) == gidHbStrip;
        });

        const bool mergeDropOk = SendMessageW(mainHwnd, kMsgTestStripPull, 3, MAKELPARAM(slotX, slot0Y)) == 1;
        const bool mergeSettled = waitSettledFlightAndDrag(mainHwnd, 2500.0);

        const GroupId hbGroupAfter = static_cast<GroupId>(
            SendMessageW(mainHwnd, kMsgTestFlightQuery, 13, reinterpret_cast<LPARAM>(hb.hwnd)));
        const GroupId hcGroupAfter = static_cast<GroupId>(
            SendMessageW(mainHwnd, kMsgTestFlightQuery, 13, reinterpret_cast<LPARAM>(hc.hwnd)));
        const LRESULT mergedGroupSize = SendMessageW(mainHwnd, kMsgTestDragQuery, 11, static_cast<LPARAM>(gidHbStrip));
        const LRESULT stripCountAfter = SendMessageW(mainHwnd, kMsgTestFlightQuery, 8, 0);
        const LRESULT stageAfterMerge = SendMessageW(mainHwnd, kMsgTestFlightQuery, 7, 0);
        const bool bothStayedStowed = looksOffscreenOrHidden(hb.hwnd) && looksOffscreenOrHidden(hc.hwnd);

        // Click the merged strip card -> both hb and hc appear together on stage cleanly.
        grantForegroundToApp(mainHwnd, helpers);
        SendMessageW(mainHwnd, kMsgTestClickGroup, static_cast<WPARAM>(gidHbStrip), 0);
        const bool openSettled = waitSettledFlightAndDrag(mainHwnd, 2500.0);
        const bool bothVisibleOnStage = !looksOffscreenOrHidden(hb.hwnd) && !looksOffscreenOrHidden(hc.hwnd);

        recordBool("PH5.7 Direct strip-to-strip card drag merges two strip cards into one stacked group",
            stripCountBefore == 2 && gidHbStrip != 0 && gidHcStrip != 0 && gidHbStrip != gidHcStrip &&
            dragStartOk && selfHoverTarget == 0 && mergeTargetLatched && mergeDropOk && mergeSettled &&
            hbGroupAfter == gidHbStrip && hcGroupAfter == gidHbStrip && mergedGroupSize == 2 &&
            stripCountAfter == 1 && stageAfterMerge == 0 && bothStayedStowed &&
            openSettled && bothVisibleOnStage,
            "before=" + std::to_string(stripCountBefore) +
            " selfTgt=" + std::to_string(selfHoverTarget) +
            " latched=" + std::to_string(mergeTargetLatched ? 1 : 0) +
            " drop=" + std::to_string(mergeDropOk ? 1 : 0) +
            " size=" + std::to_string(mergedGroupSize) +
            " after=" + std::to_string(stripCountAfter) +
            " stage=" + std::to_string(stageAfterMerge) +
            " stowed=" + std::to_string(bothStayedStowed ? 1 : 0) +
            " bothVis=" + std::to_string(bothVisibleOnStage ? 1 : 0));
    }

    closeAppCleanly(app, mainHwnd);
    waitUntil(2500.0, [&]() { return verify::runningStageDeckProcesses().empty(); }, 20.0);
    ha.stop(); hb.stop(); hc.stop();
    g_runtime.clearCaseDeadline();
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    verify::CpGuard cpGuard;

    if (argc >= 7 && std::wcscmp(argv[1], L"--drag-helper") == 0) {
        const int x = _wtoi(argv[2]);
        const int y = _wtoi(argv[3]);
        const int w = _wtoi(argv[4]);
        const int h = _wtoi(argv[5]);
        const COLORREF fill = static_cast<COLORREF>(wcstoul(argv[6], nullptr, 10));
        const std::wstring tag = (argc >= 8) ? argv[7] : L"SDP5";
        return helper::runHelperMain(x, y, w, h, fill, tag);
    }

    fs::path evDir;
    bool selfCheckIsoOnly = false;
    for (int i = 1; i < argc; ++i) {
        if (std::wcscmp(argv[i], L"--evidence-dir") == 0 && i + 1 < argc) {
            evDir = argv[++i];
        } else if (std::wcscmp(argv[i], L"--self-check-isolated") == 0) {
            selfCheckIsoOnly = true;
        } else {
            std::printf("Unknown or incomplete argument: %s\n", wideToUtf8(argv[i]).c_str());
            return verify::kExitBadArgs;
        }
    }

    const fs::path selfExe = verify::selfPath();
    const fs::path root = verify::projectRoot(selfExe);
    const fs::path releaseExe = selfExe.parent_path().parent_path() / L"src" / L"StageDeck.exe";
    const fs::path testExe = selfExe.parent_path().parent_path() / L"src" / L"StageDeckTest.exe";
    const fs::path watchdogExe = selfExe.parent_path().parent_path() / L"src" / L"StageDeckWatchdog.exe";
    const fs::path watchdogTestExe = selfExe.parent_path().parent_path() / L"src" / L"StageDeckWatchdogTest.exe";

    if (selfCheckIsoOnly) {
        if (!g_runtime.initJob()) return verify::kExitEnvError;
        g_runtime.startMonitor([](const std::string& s) { logLine(s); });
        std::error_code ec;
        const fs::path tmpDir = fs::temp_directory_path() /
            (L"SD_P5_IsoCheck_" + std::to_wstring(GetCurrentProcessId()) + L"_" + verify::timestamp());
        fs::create_directories(tmpDir, ec);
        runDragVerificationSuite(testExe, selfExe, tmpDir, true);
        g_runtime.stopMonitor();
        fs::remove_all(tmpDir, ec);
        logLine("\n=== SUMMARY: PASS=" + std::to_string(g_pass) + " FAIL=" + std::to_string(g_fail) + " ===");
        return g_fail == 0 ? 0 : 1;
    }

    const std::vector<verify::FreshnessTarget> targets{
        { releaseExe, verify::defaultAppFreshnessInputs(root) },
        { testExe, verify::defaultAppFreshnessInputs(root) },
        { watchdogExe, verify::defaultWatchdogFreshnessInputs(root) },
        { watchdogTestExe, verify::defaultWatchdogFreshnessInputs(root) },
        { selfExe, { root / L"tests" / L"phase5_drag_verify.cpp", root / L"tests" / L"verify_common.h" } },
    };

    verify::PreflightInfo pre{};
    const int preRc = verify::runPreflight(targets, pre);
    if (preRc != verify::kExitPass) {
        return preRc;
    }

    if (evDir.empty()) {
        evDir = root / L"evidence" / L"phase5" / (L"drag_verify_" + verify::timestamp());
    }
    std::vector<std::pair<std::wstring, std::wstring>> archived;
    if (!verify::archiveExistingEvidence(evDir, { L"verify.log" }, verify::timestamp(), archived)) {
        return verify::kExitEvidenceError;
    }

    g_logFile.open(evDir / L"verify.log", std::ios::binary | std::ios::app);
    if (!g_logFile.is_open()) {
        std::printf("EVIDENCE_ERROR: cannot open %s\n", wideToUtf8((evDir / L"verify.log").wstring()).c_str());
        return verify::kExitEvidenceError;
    }

    if (!g_runtime.initJob()) return verify::kExitEnvError;
    g_runtime.startMonitor([](const std::string& s) { logLine(s); });

    const auto userWindowsBefore = captureUserWindows();
    runDragVerificationSuite(testExe, selfExe, evDir, false);

    waitUntil(3000.0, [&]() { return verify::runningStageDeckProcesses().empty(); }, 20.0);
    const auto userWindowsAfter = captureUserWindows();
    std::vector<std::string> userDiffLines;
    const std::string userSummary = compareUserWindows(userWindowsBefore, userWindowsAfter, userDiffLines);
    recordBool("PH5.safety.userWindowsUnchanged All non-job user windows unchanged before/after run",
        userDiffLines.empty(), userSummary);
    for (const auto& dl : userDiffLines) {
        logLine("  [USER_WIN_DIFF] " + dl);
    }

    g_runtime.stopMonitor();
    logLine("\n=== SUMMARY: PASS=" + std::to_string(g_pass) + " FAIL=" + std::to_string(g_fail) + " ===");
    return (g_fail == 0) ? verify::kExitPass : verify::kExitFail;
}
