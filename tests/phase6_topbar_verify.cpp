#include "verify_common.h"

#include "app/StageDeckApp.h"
#include "common/Utf8.h"
#include "core/TopBarController.h"

#include <windows.h>
#include <dwmapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

using namespace stagedeck;
using namespace stagedeck::app;

constexpr wchar_t kHelperClass[] = L"SDP6TopBarHelper";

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

LRESULT CALLBACK wndProc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hw, &ps);
        HBRUSH br = CreateSolidBrush(RGB(68, 138, 224));
        FillRect(hdc, &ps.rcPaint, br);
        DeleteObject(br);
        EndPaint(hw, &ps);
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hw, msg, wp, lp);
    }
}

int runHelperMain(const std::wstring& title, int x, int y, int w, int h) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kHelperClass;
    RegisterClassExW(&wc);

    HWND hw = CreateWindowExW(
        WS_EX_APPWINDOW, kHelperClass, title.c_str(),
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        x, y, w, h, nullptr, nullptr, wc.hInstance, nullptr);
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
    int x, int y, int w, int h, SpawnedHelper& out) {
    out.close();
    std::wostringstream cmd;
    cmd << L"\"" << selfExe.wstring() << L"\" --helper --title \"" << title << L"\" --rect "
        << x << L" " << y << L" " << w << L" " << h;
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

bool isWindowAboveInZOrder(HWND upper, HWND lower) {
    if (!upper || !lower || !IsWindow(upper) || !IsWindow(lower)) return false;
    for (HWND cur = GetTopWindow(nullptr); cur != nullptr; cur = GetWindow(cur, GW_HWNDNEXT)) {
        if (cur == upper) return true;
        if (cur == lower) return false;
    }
    return false;
}

void runTopBarVerificationSuite(
    const fs::path& testExe,
    const fs::path& selfExe,
    const fs::path& evDir,
    bool isolatedNoFg) {
    logLine("\n=== [PH6.topBarSuite] Phase 6 Menu Bar & Popups End-to-End Verification ===");

    // 1. Safety gate check: non-job PID must be refused
    recordBool("PH6.1 Safety gate refuses non-job --allow-pid",
        !validateAllowPidsInJob({ GetCurrentProcessId() }));

    SpawnedHelper hApp;
    if (!spawnHelper(selfExe, L"记事本 - SDP6_Helper", 920, 260, 1100, 760, hApp)) {
        recordBool("PH6.spawn Helper window spawned in job", false);
        return;
    }

    const std::vector<DWORD> pids = { hApp.pid };
    if (!validateAllowPidsInJob(pids)) {
        recordBool("PH6.jobCheck Helper PID inside job", false);
        return;
    }

    const std::wstring tag = L"p6_topbar";
    const std::wstring readyName = L"Local\\SDP6Ready_" + std::to_wstring(GetCurrentProcessId());
    HANDLE hReady = CreateEventW(nullptr, TRUE, FALSE, readyName.c_str());

    // Use a dedicated sub-directory so we can also verify empty journal directory removal on clean exit!
    const fs::path jDir = evDir / L"p6_journal_clean_dir";
    std::error_code ec;
    fs::create_directories(jDir, ec);
    const fs::path jPath = jDir / L"p6_journal.bin";
    const fs::path lPath = evDir / L"p6_app.log";
    const fs::path wPath = evDir / L"p6_wd.log";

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
        recordBool("PH6.spawnApp StageDeckTest started", false);
        return;
    }

    const bool readyOk = waitUntil(6000.0, [&]() {
        return WaitForSingleObject(hReady, 0) == WAIT_OBJECT_0;
    }, 15.0);
    CloseHandle(hReady);
    HWND mainHwnd = findMainWindowForTag(tag);
    if (!readyOk || !mainHwnd) {
        recordBool("PH6.ready StageDeckTest ready", false);
        appProc.terminateAndClose();
        return;
    }
    pumpMessagesSlice(150.0);

    // -----------------------------------------------------------------------------------------------------------------
    // PH6.2: TopBar window geometry (36 px @ 150% DPI), Z-order above StripOverlay, and wallpaper luminance contrast
    // -----------------------------------------------------------------------------------------------------------------
    const HWND barHwnd = reinterpret_cast<HWND>(sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 1));
    const HWND stripHwnd = reinterpret_cast<HWND>(sendAppMsg(mainHwnd, StageDeckApp::kMsgTestStripQuery, 6));
    RECT barRc{};
    if (barHwnd) GetWindowRect(barHwnd, &barRc);
    const int barH = barRc.bottom - barRc.top;
    const bool zAboveStrip = isWindowAboveInZOrder(barHwnd, stripHwnd);
    const LRESULT paintCount0 = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 17);

    // Test bright wallpaper -> dark foreground (1), dark wallpaper -> light foreground (0)
    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarAction, 5, 230);
    const LRESULT darkOnBright = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 8);
    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarAction, 5, 18);
    const LRESULT darkOnDark = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 8);
    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarAction, 5, 225); // Restore bright default

    recordBool("PH6.2 TopBar height (36 px), Z-order above StripOverlay & wallpaper luminance contrast",
        barHwnd != nullptr && IsWindowVisible(barHwnd) && barH == 36 && zAboveStrip &&
        paintCount0 >= 1 && darkOnBright == 1 && darkOnDark == 0,
        "barH=" + std::to_string(barH) + " zAboveStrip=" + std::to_string(zAboveStrip ? 1 : 0) +
        " paints=" + std::to_string(paintCount0) + " darkOnBright=" + std::to_string(darkOnBright) +
        " darkOnDark=" + std::to_string(darkOnDark));

    // -----------------------------------------------------------------------------------------------------------------
    // PH6.3: Left zone immediate focus replacement (Desktop 6 menus vs App name) & Section 8.7 stage-emptied hold
    // -----------------------------------------------------------------------------------------------------------------
    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarAction, 2, 0); // Set Desktop foreground
    const LRESULT isDesk1 = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 9);
    const LRESULT leftCountDesk = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 10);

    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarAction, 3, reinterpret_cast<LPARAM>(hApp.hwnd)); // Set App fg
    const LRESULT isDesk2 = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 9);
    const LRESULT leftCountApp = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 10);

    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarAction, 8, 0); // Stage emptied -> hold app name
    const LRESULT isDeskHold = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 9);
    const LRESULT leftCountHold = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 10);

    recordBool("PH6.3 Immediate focus replacement (Desktop 7 items vs App 2 items) & stage-emptied hold",
        isDesk1 == 1 && leftCountDesk == 7 && isDesk2 == 0 && leftCountApp == 2 &&
        isDeskHold == 0 && leftCountHold == 2,
        "deskItems=" + std::to_string(leftCountDesk) + " appItems=" + std::to_string(leftCountApp) +
        " holdItems=" + std::to_string(leftCountHold));

    // -----------------------------------------------------------------------------------------------------------------
    // PH6.4: SystemMenu popup, 2-step dangerous confirmation (LockWorkstation) & high-CPU resource highlight
    // -----------------------------------------------------------------------------------------------------------------
    const LRESULT ringX = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 12,
        static_cast<LPARAM>(core::TopBarHitId::SystemMenu));
    const LRESULT ringY = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 13,
        static_cast<LPARAM>(core::TopBarHitId::SystemMenu));

    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarClick, static_cast<WPARAM>(ringX), static_cast<LPARAM>(ringY));
    const LRESULT popSys = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 4);

    // Row 4 in SystemMenu is LockWorkstation
    const LRESULT lockRowPacked = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 14, 4);
    const int lockX = static_cast<int>((lockRowPacked >> 16) & 0xFFFF);
    const int lockY = static_cast<int>(lockRowPacked & 0xFFFF);

    // 1st click on LockWorkstation: arms confirm (pendingConfirm == 14), popup stays open
    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarClick, static_cast<WPARAM>(lockX), static_cast<LPARAM>(lockY));
    const LRESULT pendingAfter1 = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 5);
    const LRESULT popStillOpen = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 4);

    // 2nd click on LockWorkstation: executes (in isolated dry-run mode) and closes popup
    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarClick, static_cast<WPARAM>(lockX), static_cast<LPARAM>(lockY));
    const LRESULT execAfter2 = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 6);
    const LRESULT popAfter2 = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 4);

    // High CPU alert highlight (>= 85%)
    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarAction, 7, 93);
    const LRESULT highAlert = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 19);

    recordBool("PH6.4 SystemMenu popup 2-step dangerous confirm & high resource highlight",
        popSys == static_cast<LRESULT>(core::TopBarPopupKind::SystemMenu) &&
        pendingAfter1 == static_cast<LRESULT>(core::TopBarActionId::LockWorkstation) &&
        popStillOpen == static_cast<LRESULT>(core::TopBarPopupKind::SystemMenu) &&
        execAfter2 == static_cast<LRESULT>(core::TopBarActionId::LockWorkstation) &&
        popAfter2 == static_cast<LRESULT>(core::TopBarPopupKind::None) &&
        highAlert == 1,
        "pending1=" + std::to_string(pendingAfter1) + " exec2=" + std::to_string(execAfter2) +
        " highAlert=" + std::to_string(highAlert));

    // -----------------------------------------------------------------------------------------------------------------
    // PH6.5: Right popups (Volume, IME, ControlCenter, Calendar month grid) & empty journal dir removal on exit
    // -----------------------------------------------------------------------------------------------------------------
    // Volume popup: click VolumeMenu, then click row 5 ("设为 75%")
    const LRESULT volX = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 12,
        static_cast<LPARAM>(core::TopBarHitId::VolumeMenu));
    const LRESULT volY = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 13,
        static_cast<LPARAM>(core::TopBarHitId::VolumeMenu));
    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarClick, static_cast<WPARAM>(volX), static_cast<LPARAM>(volY));
    const LRESULT popVol = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 4);
    const LRESULT vol75Packed = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 14, 5);
    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarClick,
        static_cast<WPARAM>((vol75Packed >> 16) & 0xFFFF), static_cast<LPARAM>(vol75Packed & 0xFFFF));
    const LRESULT volNow = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 20);

    // Calendar popup: click ClockCalendar, verify 42 cells, click row 2 ("下个月 ▶")
    const LRESULT calX = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 12,
        static_cast<LPARAM>(core::TopBarHitId::ClockCalendar));
    const LRESULT calY = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 13,
        static_cast<LPARAM>(core::TopBarHitId::ClockCalendar));
    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarClick, static_cast<WPARAM>(calX), static_cast<LPARAM>(calY));
    const LRESULT popCal = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 4);
    const LRESULT calCells = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 16);
    const LRESULT ymBefore = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 23);
    const LRESULT nextMonPacked = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 14, 2);
    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarClick,
        static_cast<WPARAM>((nextMonPacked >> 16) & 0xFFFF), static_cast<LPARAM>(nextMonPacked & 0xFFFF));
    const LRESULT ymAfter = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 23);

    // Esc closes calendar popup
    sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarAction, 1, 0);
    const LRESULT popAfterEsc = sendAppMsg(mainHwnd, StageDeckApp::kMsgTestTopBarQuery, 4);

    // Clean shutdown and verify empty journal directory jDir was removed!
    PostMessageW(mainHwnd, WM_CLOSE, 0, 0);
    DWORD appExit = 0;
    verify::waitProcessWithDeadline(appProc.processHandle(), 4000.0, g_runtime, appExit);
    appProc.terminateAndClose();
    hApp.close();

    const bool emptyJournalDirCleaned = !fs::exists(jDir, ec);

    recordBool("PH6.5 Volume & Calendar popups interactive + clean exit removes empty journal directory",
        popVol == static_cast<LRESULT>(core::TopBarPopupKind::VolumeMenu) &&
        volNow == 75 &&
        popCal == static_cast<LRESULT>(core::TopBarPopupKind::Calendar) &&
        calCells == 42 && ymAfter != ymBefore &&
        popAfterEsc == static_cast<LRESULT>(core::TopBarPopupKind::None) &&
        emptyJournalDirCleaned,
        "volNow=" + std::to_string(volNow) + " calCells=" + std::to_string(calCells) +
        " ym=" + std::to_string(ymBefore) + "->" + std::to_string(ymAfter) +
        " emptyDirCleaned=" + std::to_string(emptyJournalDirCleaned ? 1 : 0));
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    bool isHelper = false;
    std::wstring helperTitle = L"SDP6Helper";
    int hx = 800, hy = 200, hw = 1000, hh = 700;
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
        } else if (a == L"--self-check-isolated") {
            selfCheckIso = true;
        } else if (a == L"--evidence-dir" && i + 1 < argc) {
            evDir = argv[++i];
        }
    }

    if (isHelper) {
        return helper::runHelperMain(helperTitle, hx, hy, hw, hh);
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
        const fs::path tmpDir = fs::temp_directory_path(ec) / (L"sd_p6_iso_" + std::to_wstring(GetCurrentProcessId()));
        fs::create_directories(tmpDir, ec);
        runTopBarVerificationSuite(testExe, selfExe, tmpDir, true);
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
        { selfExe, { root / L"tests" / L"phase6_topbar_verify.cpp", root / L"tests" / L"verify_common.h" } },
    };

    verify::PreflightInfo pre{};
    const int preRc = verify::runPreflight(targets, pre);
    if (preRc != verify::kExitPass) {
        return preRc;
    }

    if (evDir.empty()) {
        evDir = root / L"evidence" / L"phase6" / (L"topbar_verify_" + verify::timestamp());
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
    runTopBarVerificationSuite(testExe, selfExe, evDir, false);

    waitUntil(3000.0, [&]() { return verify::runningStageDeckProcesses().empty(); }, 20.0);
    const auto userWindowsAfter = captureUserWindows();
    std::vector<std::string> userDiffLines;
    const std::string userSummary = compareUserWindows(userWindowsBefore, userWindowsAfter, userDiffLines);
    recordBool("PH6.safety.userWindowsUnchanged All non-job user windows unchanged before/after run",
        userDiffLines.empty(), userSummary);
    for (const auto& dl : userDiffLines) {
        logLine("  [USER_WIN_DIFF] " + dl);
    }

    g_runtime.stopMonitor();
    logLine("\n=== SUMMARY: PASS=" + std::to_string(g_pass) + " FAIL=" + std::to_string(g_fail) + " ===");
    return g_fail == 0 ? verify::kExitPass : verify::kExitFail;
}
