#include "verify_common.h"

#include "app/StageDeckApp.h"
#include "common/Utf8.h"
#include "core/InstallerService.h"

#include <windows.h>
#include <dwmapi.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

using namespace stagedeck;
using namespace stagedeck::app;

constexpr wchar_t kHelperClass[] = L"SDP8PerfHelper";
constexpr UINT kMsgHelperCmd = WM_APP + 120; // wp=6: AllowSetForegroundWindow(lp)

int g_pass = 0;
int g_fail = 0;
std::ofstream g_logFile;
verify::HarnessRuntime g_runtime;

void logLine(const std::string& s) {
    std::printf("%s\n", s.c_str());
    std::fflush(stdout);
    if (g_logFile.is_open()) {
        g_logFile << s << "\n";
        g_logFile.flush();
    }
}

void recordBool(const std::string& id, bool ok, const std::string& detail = {}) {
    if (ok) {
        ++g_pass;
        logLine("[PASS] " + id + (detail.empty() ? "" : (" -- " + detail)));
    } else {
        ++g_fail;
        logLine("[FAIL] " + id + (detail.empty() ? "" : (" -- " + detail)));
    }
}

void pumpMessagesSlice(double durationMs) {
    const double deadline = verify::nowMs() + durationMs;
    do {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (verify::nowMs() >= deadline) break;
        Sleep(1);
    } while (verify::nowMs() < deadline);
}

template <typename Pred>
bool waitUntil(double timeoutMs, Pred&& pred, double pollMs = 5.0) {
    const double deadline = verify::nowMs() + timeoutMs;
    while (verify::nowMs() < deadline) {
        g_runtime.checkDeadline();
        if (pred()) return true;
        pumpMessagesSlice(pollMs);
    }
    return pred();
}

std::vector<DWORD> jobPids() {
    std::vector<DWORD> out;
    HANDLE job = verify::detail::globalJobHandle();
    if (!job) return out;
    alignas(8) unsigned char buf[sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + 128 * sizeof(ULONG_PTR)]{};
    DWORD got = 0;
    if (!QueryInformationJobObject(job, JobObjectBasicProcessIdList, buf, sizeof(buf), &got)) return out;
    const auto* list = reinterpret_cast<const JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buf);
    for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i) {
        out.push_back(static_cast<DWORD>(list->ProcessIdList[i]));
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

namespace helper {

struct HelperState {
    COLORREF fill = RGB(68, 138, 224);
};

LRESULT CALLBACK wndProc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hw, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hw, msg, wp, lp);
    }
    auto* st = reinterpret_cast<HelperState*>(GetWindowLongPtrW(hw, GWLP_USERDATA));
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hw, &ps);
        HBRUSH br = CreateSolidBrush(st ? st->fill : RGB(68, 138, 224));
        FillRect(hdc, &ps.rcPaint, br);
        DeleteObject(br);
        EndPaint(hw, &ps);
        return 0;
    }
    case kMsgHelperCmd:
        if (wp == 6) {
            AllowSetForegroundWindow(static_cast<DWORD>(lp));
        }
        return 1;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hw, msg, wp, lp);
    }
}

int runHelperMain(const std::wstring& title, int x, int y, int w, int h, COLORREF fill) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kHelperClass;
    RegisterClassExW(&wc);

    HelperState st{ fill };
    HWND hw = CreateWindowExW(
        WS_EX_APPWINDOW, kHelperClass, title.c_str(),
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        x, y, w, h, nullptr, nullptr, wc.hInstance, &st);
    if (!hw) return 2;
    ShowWindow(hw, SW_SHOW);
    UpdateWindow(hw);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

} // namespace helper

struct SpawnedHelper {
    verify::ScopedChildProcess proc{};
    DWORD pid = 0;
    HWND hwnd = nullptr;

    void close() {
        if (hwnd && IsWindow(hwnd)) {
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            DWORD code = 0;
            verify::waitProcessWithDeadline(proc.processHandle(), 1500.0, g_runtime, code);
        }
        proc.terminateAndClose();
        pid = 0;
        hwnd = nullptr;
    }
    ~SpawnedHelper() { close(); }
};

HWND findWindowForJobPid(DWORD pid, const std::wstring& expectedTitle) {
    if (!isPidInOurJob(pid)) return nullptr;
    struct Ctx {
        DWORD pid;
        std::wstring title;
        HWND found = nullptr;
    } ctx{ pid, expectedTitle, nullptr };

    EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        DWORD wpid = 0;
        GetWindowThreadProcessId(hw, &wpid);
        if (wpid != c->pid || !IsWindowVisible(hw)) return TRUE;
        wchar_t cls[64]{};
        GetClassNameW(hw, cls, 64);
        if (std::wcscmp(cls, kHelperClass) != 0) return TRUE;
        wchar_t t[256]{};
        GetWindowTextW(hw, t, 256);
        if (c->title == t) {
            c->found = hw;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

bool spawnHelper(const fs::path& selfExe, const std::wstring& title,
    int x, int y, int w, int h, COLORREF fill, SpawnedHelper& out) {
    out.close();
    std::wostringstream cmd;
    cmd << L"\"" << selfExe.wstring() << L"\" --helper --title \"" << title << L"\" --rect "
        << x << L" " << y << L" " << w << L" " << h << L" --color " << static_cast<unsigned long>(fill);
    if (!out.proc.spawn(cmd.str(), CREATE_NO_WINDOW)) return false;
    out.pid = GetProcessId(out.proc.processHandle());
    if (!isPidInOurJob(out.pid)) {
        out.close();
        return false;
    }
    const bool ok = waitUntil(4000.0, [&]() {
        out.hwnd = findWindowForJobPid(out.pid, title);
        return out.hwnd != nullptr && isHwndInOurJob(out.hwnd);
    }, 15.0);
    return ok;
}

bool validateAllowPidsInJob(const std::vector<DWORD>& allowPids) {
    for (DWORD pid : allowPids) {
        if (!isPidInOurJob(pid)) {
            logLine("SAFETY_ABORT: refused --allow-pid outside test job pid=" + std::to_string(pid));
            return false;
        }
    }
    return true;
}

HWND findMainWindowForTag(const std::wstring& tag) {
    const std::wstring title = L"StageDeckMain_" + tag;
    return FindWindowW(L"StageDeckMainWindow", title.c_str());
}

LRESULT sendAppMsg(HWND mainHwnd, UINT msg, WPARAM wp = 0, LPARAM lp = 0, DWORD timeoutMs = 3000) {
    DWORD_PTR res = 0;
    if (!SendMessageTimeoutW(mainHwnd, msg, wp, lp, SMTO_NORMAL, timeoutMs, &res)) {
        return -1;
    }
    return static_cast<LRESULT>(res);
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

uint64_t fileTimeToU64(const FILETIME& ft) noexcept {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
}

bool readProcessCpuTime100Ns(HANDLE hProc, uint64_t& outTotal100Ns) noexcept {
    FILETIME ftCreate{}, ftExit{}, ftKernel{}, ftUser{};
    if (!GetProcessTimes(hProc, &ftCreate, &ftExit, &ftKernel, &ftUser)) return false;
    outTotal100Ns = fileTimeToU64(ftKernel) + fileTimeToU64(ftUser);
    return true;
}

bool readProcessMemoryMb(HANDLE hProc, double& outWorkingSetMb, double& outPrivateMb) noexcept {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (!GetProcessMemoryInfo(hProc, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        return false;
    }
    outWorkingSetMb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    outPrivateMb = static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
    return true;
}

void runPhase8Suite(
    const fs::path& releaseExe,
    const fs::path& testExe,
    const fs::path& selfExe,
    const fs::path& rootDir,
    const fs::path& evDir,
    bool isolatedNoFg) {
    logLine("\n=== [PH8.suite] Phase 8 Performance (Frame Pacing, Idle CPU/RAM) & User-Mode Installer Verification ===");

    // -----------------------------------------------------------------------------------------------------------------
    // PH8.1: Safety gate checks (non-job PID refused + real user Start Menu / Startup refused in test mode)
    // -----------------------------------------------------------------------------------------------------------------
    const bool pidRefused = !validateAllowPidsInJob({ GetCurrentProcessId() });
    core::InstallPaths unsafePaths = core::InstallerService::defaultUserPaths(releaseExe.parent_path(), rootDir, true);
    unsafePaths.testModeForbidRealShellPaths = true;
    const core::InstallReport unsafeRep = core::InstallerService::install(unsafePaths);
    recordBool("PH8.1 Safety gates refuse non-job PID and forbid touching real Start Menu / Startup",
        pidRefused && !unsafeRep.ok, unsafeRep.error);

    // -----------------------------------------------------------------------------------------------------------------
    // PH8.2 & PH8.3: Live Frame Interval / Draw Timing & Idle CPU / Memory Footprint Measurement
    // -----------------------------------------------------------------------------------------------------------------
    SpawnedHelper ha, hb, hc;
    if (!spawnHelper(selfExe, L"SDP8_A", 880, 240, 1000, 700, RGB(52, 168, 224), ha) ||
        !spawnHelper(selfExe, L"SDP8_B", 880, 240, 1000, 700, RGB(224, 118, 68), hb) ||
        !spawnHelper(selfExe, L"SDP8_C", 880, 240, 1000, 700, RGB(98, 194, 88), hc)) {
        recordBool("PH8.spawn 3 helper windows spawned inside job", false);
        return;
    }

    const std::vector<DWORD> pids = { ha.pid, hb.pid, hc.pid };
    if (!validateAllowPidsInJob(pids)) {
        recordBool("PH8.jobCheck Helper PIDs inside job", false);
        return;
    }

    const std::wstring tag = L"p8_perf";
    const std::wstring readyName = L"Local\\SDP8Ready_" + std::to_wstring(GetCurrentProcessId());
    HANDLE hReady = CreateEventW(nullptr, TRUE, FALSE, readyName.c_str());

    const fs::path jPath = evDir / L"p8_journal.bin";
    const fs::path lPath = evDir / L"p8_app.log";
    const fs::path wPath = evDir / L"p8_wd.log";

    std::wostringstream cmd;
    cmd << L"\"" << testExe.wstring() << L"\" --strip --enable-hide"
        << L" --instance-tag " << tag
        << L" --ready-event " << readyName
        << L" --journal \"" << jPath.wstring() << L"\""
        << L" --log \"" << lPath.wstring() << L"\""
        << L" --watchdog-log \"" << wPath.wstring() << L"\""
        << L" --test-no-mouse-hook --test-allow-overlay-capture";
    if (isolatedNoFg) {
        cmd << L" --test-isolated-no-fg";
    }
    for (DWORD pid : pids) {
        cmd << L" --allow-pid " << pid;
    }

    verify::ScopedChildProcess appProc{};
    if (!appProc.spawn(cmd.str(), CREATE_NO_WINDOW)) {
        CloseHandle(hReady);
        recordBool("PH8.spawnApp StageDeckTest started", false);
        return;
    }

    const bool readyOk = waitUntil(6000.0, [&]() {
        return WaitForSingleObject(hReady, 0) == WAIT_OBJECT_0;
    }, 15.0);
    CloseHandle(hReady);
    HWND mainHwnd = findMainWindowForTag(tag);
    if (!readyOk || !mainHwnd) {
        recordBool("PH8.ready StageDeckTest ready", false);
        appProc.terminateAndClose();
        return;
    }

    waitUntil(3000.0, [&]() {
        return sendAppMsg(mainHwnd, StageDeckApp::kMsgTestQuery, 1) >= 3 &&
               sendAppMsg(mainHwnd, StageDeckApp::kMsgTestQuery, 2) >= 2;
    }, 15.0);

    // 1. Measure strip slide-in + tilt + scroll animation frame intervals and draw CPU time
    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestStripResetPerf);
    const LRESULT stripDrawsBefore = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestStripQuery, 8);
    const double tStrip0 = verify::nowMs();
    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestStripReveal);
    waitUntil(1500.0, [&]() {
        return sendAppMsg(mainHwnd, StageDeckApp::kMsgTestStripQuery, 7) == 2; // ShownFlat
    }, 5.0);
    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestStripPointer, 520, 500); // Tilt in
    waitUntil(1000.0, [&]() {
        return sendAppMsg(mainHwnd, StageDeckApp::kMsgTestStripQuery, 7) == 4; // ShownTilted
    }, 5.0);
    const double tStrip1 = verify::nowMs();
    const LRESULT stripDrawsAfter = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestStripQuery, 8);
    const LRESULT avgDrawUs = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestStripQuery, 2);
    const LRESULT maxDrawUs = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestStripQuery, 3);
    const LRESULT avgWaitUs = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestStripQuery, 4);
    const int64_t stripFrames = std::max<int64_t>(1, stripDrawsAfter - stripDrawsBefore);
    const double stripAvgIntervalMs = (tStrip1 - tStrip0) / static_cast<double>(stripFrames);

    // 2. Measure 5 rounds of flight swaps (click-to-first-frame latency + flight frame interval)
    const std::vector<HWND> helpers = { ha.hwnd, hb.hwnd, hc.hwnd };
    HWND targets[3] = { hb.hwnd, hc.hwnd, ha.hwnd };
    const LRESULT flightDraws0 = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestFlightQuery, 10);
    double sumFlightWallMs = 0.0;
    double maxClickCallMs = 0.0;
    int completedSwaps = 0;

    for (int round = 0; round < 5; ++round) {
        const HWND nextTarget = targets[round % 3];
        const LRESULT prevTx = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestFlightQuery, 5);
        grantForegroundToApp(mainHwnd, helpers);
        const double tClick0 = verify::nowMs();
        const LRESULT clickOk = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestClickGroup, 0, reinterpret_cast<LPARAM>(nextTarget));
        const double tClick1 = verify::nowMs();
        maxClickCallMs = std::max(maxClickCallMs, tClick1 - tClick0);
        const bool settled = (clickOk == 1) && waitUntil(2500.0, [&]() {
            return sendAppMsg(mainHwnd, StageDeckApp::kMsgTestFlightQuery, 1) == 0 &&
                   sendAppMsg(mainHwnd, StageDeckApp::kMsgTestFlightQuery, 4) == 0 &&
                   sendAppMsg(mainHwnd, StageDeckApp::kMsgTestFlightQuery, 5) > prevTx;
        }, 4.0);
        const double tDone = verify::nowMs();
        if (settled) {
            ++completedSwaps;
            sumFlightWallMs += (tDone - tClick0);
        }
    }
    const LRESULT flightDraws1 = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestFlightQuery, 10);
    const int64_t totalFlightDraws = std::max<int64_t>(1, flightDraws1 - flightDraws0);
    const double avgFlightFrameIntervalMs = sumFlightWallMs / static_cast<double>(totalFlightDraws);
    const double avgDrawCpuMs = static_cast<double>(avgDrawUs) / 1000.0;
    const double maxDrawCpuMs = static_cast<double>(maxDrawUs) / 1000.0;
    const double avgPresentWaitMs = static_cast<double>(avgWaitUs) / 1000.0;

    std::ostringstream perfDetail;
    perfDetail << std::fixed << std::setprecision(2)
               << "swaps=" << completedSwaps << "/5"
               << " maxClickDispatchMs=" << maxClickCallMs
               << " flightFrames=" << totalFlightDraws
               << " avgFlightIntervalMs=" << avgFlightFrameIntervalMs
               << " stripFrames=" << stripFrames
               << " stripAvgIntervalMs=" << stripAvgIntervalMs
               << " avgDrawCpuMs=" << avgDrawCpuMs
               << " maxDrawCpuMs=" << maxDrawCpuMs
               << " avgPresentWaitMs=" << avgPresentWaitMs;

    recordBool("PH8.2 Strip & Flight animation frame pacing, fast click dispatch (<= 33 ms) & low draw CPU",
        completedSwaps == 5 && maxClickCallMs <= 33.0 && avgDrawCpuMs <= 4.0 && totalFlightDraws >= 50,
        perfDetail.str());

    // 3. Measure Idle CPU % and Memory footprint over a 1500 ms idle window (strip hidden, no flight active)
    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestStripPointer, 1600, 900); // Move pointer outside strip zone so strip hides
    waitUntil(1500.0, [&]() {
        return sendAppMsg(mainHwnd, StageDeckApp::kMsgTestStripQuery, 7) == 0; // Hidden
    }, 10.0);
    pumpMessagesSlice(150.0);

    SYSTEM_INFO sysInfo{};
    GetSystemInfo(&sysInfo);
    const uint32_t logicalCpus = std::max<uint32_t>(1u, sysInfo.dwNumberOfProcessors);

    uint64_t cpuBefore100Ns = 0;
    readProcessCpuTime100Ns(appProc.processHandle(), cpuBefore100Ns);
    const LRESULT idleStripDraws0 = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestStripQuery, 8);
    const LRESULT idleFlightDraws0 = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestFlightQuery, 10);
    const double tIdle0 = verify::nowMs();

    Sleep(1500);

    const double tIdle1 = verify::nowMs();
    uint64_t cpuAfter100Ns = cpuBefore100Ns;
    readProcessCpuTime100Ns(appProc.processHandle(), cpuAfter100Ns);
    const LRESULT idleStripDraws1 = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestStripQuery, 8);
    const LRESULT idleFlightDraws1 = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestFlightQuery, 10);

    const double idleElapsedMs = std::max(1.0, tIdle1 - tIdle0);
    const double cpuDeltaMs = static_cast<double>(cpuAfter100Ns - cpuBefore100Ns) / 10000.0;
    const double idleCpuPct = (cpuDeltaMs / (idleElapsedMs * static_cast<double>(logicalCpus))) * 100.0;

    double workingSetMb = 0.0;
    double privateMb = 0.0;
    readProcessMemoryMb(appProc.processHandle(), workingSetMb, privateMb);

    std::ostringstream idleDetail;
    idleDetail << std::fixed << std::setprecision(2)
               << "idleCpuPct=" << idleCpuPct << "%"
               << " workingSetMb=" << workingSetMb << "MB"
               << " privateMb=" << privateMb << "MB"
               << " idleStripDraws=" << (idleStripDraws1 - idleStripDraws0)
               << " idleFlightDraws=" << (idleFlightDraws1 - idleFlightDraws0);

    recordBool("PH8.3 Idle CPU (< 1.0%) & Memory (< 300 MB) with 0 background strip/flight draws",
        idleCpuPct < 1.0 && workingSetMb < 300.0 && privateMb < 300.0 &&
        idleStripDraws1 == idleStripDraws0 && idleFlightDraws1 == idleFlightDraws0,
        idleDetail.str());

    PostMessageW(mainHwnd, WM_CLOSE, 0, 0);
    DWORD appExit = 0;
    verify::waitProcessWithDeadline(appProc.processHandle(), 4000.0, g_runtime, appExit);
    appProc.terminateAndClose();
    ha.close();
    hb.close();
    hc.close();

    // -----------------------------------------------------------------------------------------------------------------
    // PH8.4: User-mode install to temporary test directory, run installed StageDeck.exe, and clean uninstall
    // -----------------------------------------------------------------------------------------------------------------
    std::error_code ec;
    const fs::path tempInstallRoot = evDir / L"p8_temp_install_test";
    fs::remove_all(tempInstallRoot, ec);

    core::InstallPaths testInstall{};
    testInstall.sourceBinDir = releaseExe.parent_path();
    testInstall.projectRootDir = rootDir;
    testInstall.installDir = tempInstallRoot / L"Programs" / L"StageDeck";
    testInstall.startMenuDir = tempInstallRoot / L"StartMenu" / L"Programs" / L"StageDeck";
    testInstall.startupDir = tempInstallRoot / L"StartMenu" / L"Programs" / L"Startup";
    testInstall.appDataDir = tempInstallRoot / L"LocalAppData" / L"StageDeck";
    testInstall.enableAutoStart = true;
    testInstall.testModeForbidRealShellPaths = true;

    const core::InstallReport instRep = core::InstallerService::install(testInstall);
    std::string instVerifyReason;
    const bool instVerified = instRep.ok && core::InstallerService::verifyInstallation(testInstall, &instVerifyReason);

    // Run installed StageDeck.exe in dry-run mode for 250 ms from the installed directory to verify binary integrity
    bool installedExeRanOk = false;
    if (instVerified) {
        const fs::path installedExe = testInstall.installDir / L"StageDeck.exe";
        const fs::path instJournal = testInstall.appDataDir / L"inst_j.bin";
        const fs::path instLog = tempInstallRoot / L"inst_run.log";
        fs::create_directories(testInstall.appDataDir, ec);
        std::wostringstream runCmd;
        runCmd << L"\"" << installedExe.wstring() << L"\" --dry-run --no-watchdog --no-tray --no-hotkey"
               << L" --instance-tag p8_installed"
               << L" --journal \"" << instJournal.wstring() << L"\""
               << L" --log \"" << instLog.wstring() << L"\""
               << L" --run-ms 200";
        verify::ScopedChildProcess instProc{};
        DWORD instExitCode = 999;
        if (instProc.spawn(runCmd.str(), CREATE_NO_WINDOW)) {
            if (verify::waitProcessWithDeadline(instProc.processHandle(), 4000.0, g_runtime, instExitCode) ==
                verify::WaitProcessResult::Exited) {
                installedExeRanOk = (instExitCode == 0);
            }
            instProc.terminateAndClose();
        }
    }

    const core::InstallReport uninstRep = core::InstallerService::uninstall(testInstall);
    std::string uninstVerifyReason;
    const bool cleanUninstalled = uninstRep.ok &&
        core::InstallerService::verifyCleanUninstall(testInstall, &uninstVerifyReason);
    fs::remove_all(tempInstallRoot, ec);

    recordBool("PH8.4 User-mode install to temp dir, run installed StageDeck.exe & clean uninstall",
        instVerified && installedExeRanOk && cleanUninstalled,
        "inst=" + instVerifyReason + " ranOk=" + std::to_string(installedExeRanOk ? 1 : 0) +
        " uninst=" + uninstVerifyReason);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    bool isHelper = false;
    std::wstring helperTitle = L"SDP8Helper";
    int hx = 800, hy = 200, hw = 1000, hh = 700;
    COLORREF hColor = RGB(68, 138, 224);
    bool selfCheckIso = false;
    fs::path evDir;

    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--helper") {
            isHelper = true;
        } else if (a == L"--title" && i + 1 < argc) {
            helperTitle = argv[++i];
        } else if (a == L"--rect" && i + 4 < argc) {
            hx = _wtoi(argv[++i]);
            hy = _wtoi(argv[++i]);
            hw = _wtoi(argv[++i]);
            hh = _wtoi(argv[++i]);
        } else if (a == L"--color" && i + 1 < argc) {
            hColor = static_cast<COLORREF>(wcstoul(argv[++i], nullptr, 10));
        } else if (a == L"--self-check-isolated") {
            selfCheckIso = true;
        } else if (a == L"--evidence-dir" && i + 1 < argc) {
            evDir = argv[++i];
        }
    }

    if (isHelper) {
        return helper::runHelperMain(helperTitle, hx, hy, hw, hh, hColor);
    }

    verify::CpGuard cp;
    const fs::path selfExe = verify::selfPath();
    const fs::path root = verify::projectRoot(selfExe);
    const fs::path releaseExe = selfExe.parent_path().parent_path() / L"src" / L"StageDeck.exe";
    const fs::path testExe = selfExe.parent_path().parent_path() / L"src" / L"StageDeckTest.exe";
    const fs::path watchdogExe = selfExe.parent_path().parent_path() / L"src" / L"StageDeckWatchdog.exe";
    const fs::path watchdogTestExe = selfExe.parent_path().parent_path() / L"src" / L"StageDeckWatchdogTest.exe";

    if (selfCheckIso) {
        if (!g_runtime.initJob()) return 2;
        g_runtime.startMonitor([](const std::string& s) { logLine(s); });
        std::error_code ec;
        const fs::path tmpDir = fs::temp_directory_path(ec) / (L"sd_p8_iso_" + std::to_wstring(GetCurrentProcessId()));
        fs::create_directories(tmpDir, ec);
        runPhase8Suite(releaseExe, testExe, selfExe, root, tmpDir, true);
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
        { selfExe, { root / L"tests" / L"phase8_perf_install_verify.cpp", root / L"tests" / L"verify_common.h" } },
    };

    verify::PreflightInfo pre{};
    const int preRc = verify::runPreflight(targets, pre);
    if (preRc != verify::kExitPass) {
        return preRc;
    }

    if (evDir.empty()) {
        evDir = root / L"evidence" / L"phase8" / (L"perf_install_verify_" + verify::timestamp());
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
    runPhase8Suite(releaseExe, testExe, selfExe, root, evDir, false);

    waitUntil(3000.0, [&]() { return verify::runningStageDeckProcesses().empty(); }, 20.0);
    const auto userWindowsAfter = captureUserWindows();
    std::vector<std::string> userDiffLines;
    const std::string userSummary = compareUserWindows(userWindowsBefore, userWindowsAfter, userDiffLines);
    recordBool("PH8.safety.userWindowsUnchanged All non-job user windows unchanged before/after run",
        userDiffLines.empty(), userSummary);
    for (const auto& dl : userDiffLines) {
        logLine("  [USER_WIN_DIFF] " + dl);
    }

    g_runtime.stopMonitor();
    logLine("\n=== SUMMARY: PASS=" + std::to_string(g_pass) + " FAIL=" + std::to_string(g_fail) + " ===");
    return g_fail == 0 ? verify::kExitPass : verify::kExitFail;
}
