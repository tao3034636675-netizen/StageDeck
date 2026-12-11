#include "app/StageDeckApp.h"
#include "common/PerfDiag.h"

#include "common/Logger.h"
#include "common/Utf8.h"
#include "core/InstallerService.h"
#include "visual/CaptureService.h"
#include "visual/DesktopDrawerOverlay.h"
#include "visual/FlightOverlay.h"
#include "visual/LiquidGlassSurface.h"
#include "visual/RightDockOverlay.h"
#include "visual/SettingsWindow.h"
#include "visual/StripOverlay.h"
#include "visual/TopBarOverlay.h"
#include "window/RecoveryJournal.h"
#include "window/SafeCalls.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <memory>
#include <sstream>
#include <system_error>
#include <thread>
#include <vector>

namespace stagedeck::app {

namespace {

#ifdef STAGEDECK_TEST_HOOKS
constexpr wchar_t kWatchdogExeName[] = L"StageDeckWatchdogTest.exe";
#else
constexpr wchar_t kWatchdogExeName[] = L"StageDeckWatchdog.exe";
#endif

constexpr DWORD kWatchdogReadyTimeoutMs = 3000;
constexpr DWORD kTakeoverTimeoutMs = 3000;
constexpr DWORD kEvictPollMs = 50;
constexpr ULONGLONG kRespawnWindowMs = 60000;
constexpr size_t kRespawnBudget = 5;
constexpr int kWatchdogExitAlreadyRunning = 2;
constexpr UINT kDisplayDebounceMs = 300;
constexpr UINT kMenuPollMs = 100;
constexpr UINT kRetryFastMs = 2000;
constexpr UINT kRetrySlowMs = 10000;
constexpr ULONGLONG kRetryFastPeriodMs = 60 * 1000;
constexpr ULONGLONG kRetryTotalMs = 10 * 60 * 1000;
constexpr DWORD kEndSessionBudgetMs = 3000;
constexpr ULONGLONG kExitRetryMs = 10000;
constexpr DWORD kExitRetryStepMs = 500;

std::atomic<HWND> g_ctrlHwnd{ nullptr };
thread_local StageDeckApp* g_pendingObserver = nullptr;
thread_local StageDeckApp* g_moveSizeObserver = nullptr;

int64_t handoffNow() {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}
int64_t handoffFrequency() {
    LARGE_INTEGER value{};
    QueryPerformanceFrequency(&value);
    return value.QuadPart;
}
// Never closed: the console handler thread may still be waiting on it while the process is exiting.
HANDLE g_shutdownDone = nullptr;

BOOL WINAPI consoleCtrlHandler(DWORD ctrlType) {
    const HWND hw = g_ctrlHwnd.load();
    if (!hw) return FALSE;
    switch (ctrlType) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
        return PostMessageW(hw, WM_CLOSE, 0, 0) ? TRUE : FALSE;
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        // The process is killed as soon as this handler returns, so give the main thread time to restore first.
        PostMessageW(hw, WM_CLOSE, 0, 0);
        WaitForSingleObject(g_shutdownDone, 4000);
        return TRUE;
    default:
        return FALSE;
    }
}

// Restoring windows here could deadlock on locks held by the crashed thread. Dying at once lets the watchdog do it.
LONG WINAPI fatalExceptionFilter(EXCEPTION_POINTERS* info) {
    const DWORD code = (info && info->ExceptionRecord) ? info->ExceptionRecord->ExceptionCode : 1u;
    TerminateProcess(GetCurrentProcess(), code);
    return EXCEPTION_EXECUTE_HANDLER;
}

// Procedural 16x16 original icon (blue rounded glyph with white strip bars) so StageDeck uses zero external assets.
HICON createOriginalTrayIcon() {
    constexpr int W = 16, H = 16;
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(BITMAPV5HEADER);
    bi.bV5Width = W;
    bi.bV5Height = -H;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask   = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask  = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    HDC hdc = GetDC(nullptr);
    uint32_t* bits = nullptr;
    HBITMAP hColor = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS,
        reinterpret_cast<void**>(&bits), nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!hColor || !bits) return nullptr;

    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const bool isLeftCard = (x >= 2 && x <= 5 && ((y >= 3 && y <= 5) || (y >= 7 && y <= 9) || (y >= 11 && y <= 13)));
            const bool isStageBox = (x >= 7 && x <= 13 && y >= 4 && y <= 11);
            if (isLeftCard || isStageBox) {
                bits[y * W + x] = 0xFFFFFFFFu;
            } else {
                bits[y * W + x] = 0xFF1F6FEBu;
            }
        }
    }

    HBITMAP hMask = CreateBitmap(W, H, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = hMask;
    ii.hbmColor = hColor;
    HICON hIcon = CreateIconIndirect(&ii);
    DeleteObject(hColor);
    DeleteObject(hMask);
    return hIcon;
}

std::wstring getWatchdogExePath() {
    wchar_t stackBuf[MAX_PATH * 4]{};
    DWORD n = GetModuleFileNameW(nullptr, stackBuf, static_cast<DWORD>(std::size(stackBuf)));
    if (n > 0 && n < std::size(stackBuf)) {
        return (std::filesystem::path(std::wstring_view(stackBuf, n)).parent_path() / kWatchdogExeName).wstring();
    }
    std::wstring exePath(32768, L'\0');
    exePath.resize(GetModuleFileNameW(nullptr, exePath.data(), static_cast<DWORD>(exePath.size())));
    return (std::filesystem::path(exePath).parent_path() / kWatchdogExeName).wstring();
}

// CommandLineToArgvW rules; a path ending in a backslash would otherwise swallow the closing quote.
std::wstring quoteArg(const std::wstring& arg) {
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++slashes;
            continue;
        }
        if (ch == L'"') out.append(slashes * 2 + 1, L'\\');
        else out.append(slashes, L'\\');
        slashes = 0;
        out.push_back(ch);
    }
    out.append(slashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

HWND toHwnd(WindowId id) {
    return reinterpret_cast<HWND>(static_cast<uintptr_t>(id));
}

bool isSameOrOwnedBy(HWND child, HWND owner) {
    int depth = 0;
    for (HWND h = child; h != nullptr && depth < 16; h = GetWindow(h, GW_OWNER), ++depth) {
        if (h == owner) return true;
    }
    return false;
}

bool isSignaled(HANDLE h) {
    return h && WaitForSingleObject(h, 0) == WAIT_OBJECT_0;
}

bool watchdogMutexExists(const std::wstring& tag) {
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, win::buildSessionObjectName(L"Watchdog", tag).c_str());
    if (h) {
        CloseHandle(h);
        return true;
    }
    return GetLastError() == ERROR_ACCESS_DENIED;
}

void requestWatchdogTakeover(const std::wstring& tag) {
    HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE,
        win::buildSessionObjectName(L"WatchdogTakeover", tag).c_str());
    if (h) {
        SetEvent(h);
        CloseHandle(h);
    }
}

void printNotice(const char* text) {
    fprintf(stderr, "%s\n", text);
    fflush(stderr);
}

bool isBlankDesktopPoint(int screenX, int screenY) {
    HWND hw = WindowFromPoint(POINT{ screenX, screenY });
    if (!hw) return false;
    for (HWND cur = hw; cur != nullptr; cur = GetParent(cur)) {
        wchar_t cls[96]{};
        if (GetClassNameW(cur, cls, static_cast<int>(std::size(cls))) <= 0) continue;
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"SHELLDLL_DefView") == 0) {
            return true;
        }
        if (wcscmp(cls, L"WorkerW") == 0) {
            if (FindWindowExW(cur, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr) return true;
            HWND root = GetAncestor(cur, GA_ROOT);
            if (root == cur && GetWindowLongPtrW(cur, GWL_EXSTYLE) == 0) return true;
        }
    }
    return false;
}

bool isDesktopForegroundWindow(HWND fg) {
    if (!fg || !IsWindow(fg)) return true;
    wchar_t cls[96]{};
    if (GetClassNameW(fg, cls, static_cast<int>(std::size(cls))) <= 0) return false;
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"SHELLDLL_DefView") == 0) return true;
    if (wcscmp(cls, L"WorkerW") == 0) {
        return FindWindowExW(fg, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr;
    }
    return false;
}

// The test binary never changes the shell for everyone: no reserved work area (it would resize the user's maximized
// windows) and no hidden desktop icons.
constexpr bool shellChangesAllowed() noexcept {
#ifdef STAGEDECK_TEST_HOOKS
    return false;
#else
    return true;
#endif
}

HWND findDesktopIconsListView(bool invalidateCache = false) {
    static HWND s_cachedLv = nullptr;
    if (invalidateCache) s_cachedLv = nullptr;
    if (s_cachedLv && IsWindow(s_cachedLv)) {
        wchar_t cls[32]{};
        wchar_t parentCls[32]{};
        HWND parent = GetParent(s_cachedLv);
        if (GetClassNameW(s_cachedLv, cls, static_cast<int>(std::size(cls))) > 0 &&
            wcscmp(cls, L"SysListView32") == 0 &&
            parent && IsWindow(parent) &&
            GetClassNameW(parent, parentCls, static_cast<int>(std::size(parentCls))) > 0 &&
            wcscmp(parentCls, L"SHELLDLL_DefView") == 0) {
            return s_cachedLv;
        }
        s_cachedLv = nullptr;
    }
    HWND defView = nullptr;
    if (HWND progman = FindWindowW(L"Progman", nullptr)) {
        defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
    }
    if (!defView) {
        for (HWND w = FindWindowExW(nullptr, nullptr, L"WorkerW", nullptr); w != nullptr;
             w = FindWindowExW(nullptr, w, L"WorkerW", nullptr)) {
            defView = FindWindowExW(w, nullptr, L"SHELLDLL_DefView", nullptr);
            if (defView) break;
        }
    }
    s_cachedLv = defView ? FindWindowExW(defView, nullptr, L"SysListView32", nullptr) : nullptr;
    return s_cachedLv;
}

HWND resolveEffectiveActivationTarget(HWND owner) {
    if (!owner || !IsWindow(owner)) return owner;
    HWND popup = GetLastActivePopup(owner);
    if (popup && popup != owner && IsWindow(popup) && IsWindowVisible(popup) &&
        IsWindowEnabled(popup) && isSameOrOwnedBy(popup, owner)) {
        return popup;
    }
    return owner;
}

bool isResizeHitTest(LRESULT ht) noexcept {
    switch (ht) {
    case HTLEFT:
    case HTRIGHT:
    case HTTOP:
    case HTBOTTOM:
    case HTTOPLEFT:
    case HTTOPRIGHT:
    case HTBOTTOMLEFT:
    case HTBOTTOMRIGHT:
    case HTBORDER:
    case HTGROWBOX:
        return true;
    default:
        return false;
    }
}

bool hasVisibleUnmanagedAppWindowOnMonitor(
    HMONITOR targetMon,
    DWORD selfPid,
    const win::WindowMover& mover) {
    struct Ctx {
        HMONITOR targetMon;
        DWORD selfPid;
        const win::WindowMover* mover;
        bool found = false;
    } ctx{ targetMon, selfPid, &mover, false };

    EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (c->found) return FALSE;
        if (!IsWindowVisible(hw) || IsIconic(hw)) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(hw, &pid);
        if (pid == 0 || pid == c->selfPid) return TRUE;
        if (c->mover->isHidden(hw)) return TRUE;
        const LONG_PTR exStyle = GetWindowLongPtrW(hw, GWL_EXSTYLE);
        if ((exStyle & WS_EX_TOOLWINDOW) != 0 && (exStyle & WS_EX_APPWINDOW) == 0) return TRUE;
        if ((exStyle & WS_EX_NOACTIVATE) != 0 && (exStyle & WS_EX_APPWINDOW) == 0) return TRUE;
        if ((exStyle & WS_EX_LAYERED) != 0) {
            BYTE alpha = 255;
            DWORD flags = 0;
            if (GetLayeredWindowAttributes(hw, nullptr, &alpha, &flags) && (flags & LWA_ALPHA) != 0 && alpha < 16) {
                return TRUE;
            }
        }
        BOOL cloaked = FALSE;
        if (SUCCEEDED(DwmGetWindowAttribute(hw, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return TRUE;
        wchar_t cls[96]{};
        if (GetClassNameW(hw, cls, static_cast<int>(std::size(cls))) > 0) {
            if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
                wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
                wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
                wcscmp(cls, L"ApplicationFrameWindow") == 0 && FindWindowExW(hw, nullptr, L"Windows.UI.Core.CoreWindow", nullptr) == nullptr) {
                return TRUE;
            }
        }
        RECT rc{};
        if (!GetWindowRect(hw, &rc) || (rc.right - rc.left) < 160 || (rc.bottom - rc.top) < 120) return TRUE;
        if (c->targetMon && MonitorFromWindow(hw, MONITOR_DEFAULTTONEAREST) != c->targetMon) return TRUE;
        c->found = true;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

} // namespace

StageDeckApp::StageDeckApp(AppOptions opts)
    : opts_(std::move(opts)) {
    if (opts_.journalPath.empty()) {
        opts_.journalPath = win::getDefaultJournalPath(opts_.instanceTag);
    }
}

StageDeckApp::~StageDeckApp() {
    clearPendingHandoff();
    if (settingsWindow_) {
        settingsWindow_->close();
        settingsWindow_.reset();
    }
    stopSecondaryMonitorHosts();
    if (rightDock_) {
        rightDock_->stop();
        rightDock_.reset();
    }
    if (desktopDrawer_) {
        desktopDrawer_->stop();
        desktopDrawer_.reset();
    }
    flightController_.clear();
    if (flightOverlay_) {
        flightOverlay_->stop();
        flightOverlay_.reset();
    }
    if (stripOverlay_) {
        stripOverlay_->stop();
        stripOverlay_.reset();
    }
    removeTrayIcon();
    tracker_.stop();
    closeWatchdogHandles();
    for (HANDLE* h : { &stopEvent_, &rescueEvent_, &watchdogReadyEvent_, &singleInstanceMutex_ }) {
        if (*h) {
            CloseHandle(*h);
            *h = nullptr;
        }
    }
    if (trayIcon_) { DestroyIcon(trayIcon_); trayIcon_ = nullptr; }
}

bool StageDeckApp::hideAllMode() const {
#ifdef STAGEDECK_TEST_HOOKS
    return opts_.hideAllAllowedTestMode;
#else
    return false;
#endif
}

bool StageDeckApp::stagingPaused() const {
    // A dry run hides nothing, so a missing watchdog is no reason to stop planning.
    return userPaused_ || sessionEnding_ || (phase_ == WatchdogPhase::Unavailable && !opts_.dryRun);
}

// ---------------------------------------------------------------------------------------------------------------------
// Window, tray
// ---------------------------------------------------------------------------------------------------------------------

bool StageDeckApp::createMainWindow() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &StageDeckApp::mainWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"StageDeckMainWindow";
    RegisterClassExW(&wc);

    std::wstring title = L"StageDeckMain";
    if (!opts_.instanceTag.empty()) title += L"_" + opts_.instanceTag;

    hwnd_ = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName,
        title.c_str(),
        WS_POPUP,
        0, 0, 0, 0,
        nullptr, nullptr, wc.hInstance, this);
    return hwnd_ != nullptr;
}

bool StageDeckApp::installTrayIcon() {
    if (!opts_.enableTray || !hwnd_) return true;
    if (!trayIcon_) {
        trayIcon_ = createOriginalTrayIcon();
    }
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kMsgTrayIcon;
    nid.hIcon = trayIcon_ ? trayIcon_ : LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(nid.szTip, opts_.dryRun ? L"StageDeck (Dry-Run)" : L"StageDeck");
    trayAdded_ = (Shell_NotifyIconW(NIM_ADD, &nid) != FALSE);
    if (!trayAdded_) SD_LOG_WARN("app", "Tray icon could not be added err=%lu", GetLastError());
    showStartupNotices();
    return trayAdded_;
}

// Each notice once. Damage comes last and so stays on screen: it is the one that needs the user.
void StageDeckApp::showStartupNotices() {
    if (!trayAdded_) return;
    if (!startupRecoveryNoticeShown_ && startupRecoveryBlock_ != win::StartupRecoveryBlock::None) {
        startupRecoveryNoticeShown_ = true;
        notifyUser(startupRecoveryBlock_ == win::StartupRecoveryBlock::JournalUnavailable
            ? L"暂时无法访问恢复日志，已暂停隐藏新窗口。StageDeck 会自动重试。"
            : L"上次隐藏的窗口尚未全部恢复，已暂停隐藏新窗口。StageDeck 会自动重试。");
    }
    if (!startupDamageNoticeShown_ && startupDamageSeen_) {
        startupDamageNoticeShown_ = true;
        notifyUser(L"恢复日志已损坏，可能有窗口没能找回，已暂停。确认窗口都在后，请在托盘菜单选“恢复台前调度”。");
    }
}

void StageDeckApp::removeTrayIcon() {
    if (!trayAdded_ || !hwnd_) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    trayAdded_ = false;
}

void StageDeckApp::notifyUser(const wchar_t* text) {
    SD_LOG_WARN("app", "Notice: %s", wideToUtf8(text).c_str());
    if (!trayAdded_ || !hwnd_) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = 1;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_WARNING;
    wcscpy_s(nid.szInfoTitle, L"StageDeck");
    wcsncpy_s(nid.szInfo, text, _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void StageDeckApp::showTrayContextMenu() {
    if (!hwnd_ || menuOpen_) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, kIdmRescue, L"恢复所有窗口 (Rescue All)");
    AppendMenuW(menu, MF_STRING, kIdmToggleStaging,
        stagingPaused() ? L"恢复台前调度" : L"暂停台前调度");
    AppendMenuW(menu, MF_STRING | (opts_.stripAlwaysVisible ? MF_CHECKED : 0), kIdmToggleStripMode,
        L"左侧卡片列：始终显示");
    const wchar_t* tbLabel = L"顶部菜单栏：始终显示 (点击切换)";
    if (topBarOverlay_) {
        const auto mode = topBarOverlay_->controller().displayMode();
        if (mode == core::TopBarDisplayMode::AutoHide) tbLabel = L"顶部菜单栏：自动隐藏 (点击切换)";
        else if (mode == core::TopBarDisplayMode::HideOnFullscreen) tbLabel = L"顶部菜单栏：全屏隐藏 (点击切换)";
    }
    AppendMenuW(menu, MF_STRING, kIdmCycleTopBarMode, tbLabel);
    AppendMenuW(menu, MF_STRING, kIdmOpenSettings, L"StageDeck 偏好设置...");
    if (win::WindowTracker::isCurrentProcessElevated()) {
        AppendMenuW(menu, MF_STRING | MF_GRAYED | MF_CHECKED, 0, L"已以管理员权限运行（支持管理员窗口）");
    } else if (!opts_.dryRun && shellChangesAllowed()) {
        AppendMenuW(menu, MF_STRING, kIdmRestartElevated, L"以管理员身份重启（纳管游戏启动器/管理员窗口）");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kIdmExit, L"退出 StageDeck");

    const HWND owner = hwnd_;
    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(owner);
    menuOpen_ = true;
    // TrackPopupMenu runs its own message loop, so our kernel objects have to be looked at from a timer meanwhile.
    SetTimer(owner, kTimerMenuPoll, kMenuPollMs, nullptr);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, owner, nullptr);
    KillTimer(owner, kTimerMenuPoll);
    menuOpen_ = false;
    PostMessageW(owner, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

// ---------------------------------------------------------------------------------------------------------------------
// Watchdog
// ---------------------------------------------------------------------------------------------------------------------

bool StageDeckApp::watchdogAlive() const {
    return phase_ == WatchdogPhase::Ready && watchdogProcess_ &&
           WaitForSingleObject(watchdogProcess_, 0) == WAIT_TIMEOUT;
}

// The event stays signaled until it has been handled, so a rescue requested while we are busy hiding stops us mid-way.
bool StageDeckApp::rescuePending() const {
    return isSignaled(rescueEvent_);
}

bool StageDeckApp::canHide() const {
    if (startupRecoveryBlock_ != win::StartupRecoveryBlock::None || stagingPaused() || rescuePending()) return false;
#ifdef STAGEDECK_TEST_HOOKS
    if (!opts_.enableWatchdog) return true;
#endif
    return watchdogAlive();
}

DWORD StageDeckApp::watchdogWaitMs() const {
    if (phase_ == WatchdogPhase::EvictingOld) return kEvictPollMs;
    if (phase_ == WatchdogPhase::Starting) {
        const ULONGLONG now = GetTickCount64();
        return now >= phaseDeadline_ ? 0 : static_cast<DWORD>(phaseDeadline_ - now);
    }
    return INFINITE;
}

void StageDeckApp::closeWatchdogHandles() {
    if (watchdogProcess_) {
        CloseHandle(watchdogProcess_);
        watchdogProcess_ = nullptr;
    }
}

void StageDeckApp::terminateWatchdogChild() {
    if (!watchdogProcess_) return;
    TerminateProcess(watchdogProcess_, 1);
    WaitForSingleObject(watchdogProcess_, 500);
    closeWatchdogHandles();
}

void StageDeckApp::startWatchdog() {
    evictDeadline_ = GetTickCount64() + kTakeoverTimeoutMs;
    launchOrEvict();
}

void StageDeckApp::launchOrEvict() {
    if (!watchdogMutexExists(opts_.instanceTag)) {
        spawnWatchdog();
        return;
    }
    SD_LOG_WARN("app", "An older watchdog still holds its mutex");
    // The names are per tag, not per journal: a dry run must not make a watchdog give up somebody else's windows.
    if (!opts_.dryRun) requestWatchdogTakeover(opts_.instanceTag);
    phase_ = WatchdogPhase::EvictingOld;
}

bool StageDeckApp::budgetExhausted() {
    const ULONGLONG now = GetTickCount64();
    while (!respawnTimes_.empty() && now - respawnTimes_.front() > kRespawnWindowMs) respawnTimes_.pop_front();
    return respawnTimes_.size() >= kRespawnBudget;
}

void StageDeckApp::spawnWatchdog() {
    closeWatchdogHandles();
    if (started_ && !shuttingDown_) {
        if (budgetExhausted()) {
            onWatchdogUnavailable("the watchdog restart budget (5 per 60 s) is exhausted");
            return;
        }
        respawnTimes_.push_back(GetTickCount64());
    }
    ResetEvent(watchdogReadyEvent_);

    std::wstringstream cmd;
    cmd << quoteArg(getWatchdogExePath())
        << L" --main-pid " << GetCurrentProcessId()
        << L" --main-start " << selfStart_
        << L" --journal " << quoteArg(opts_.journalPath)
        << L" --stop-event " << quoteArg(stopEventName_)
        << L" --rescue-event " << quoteArg(rescueEventName_)
        << L" --ready-event " << quoteArg(readyEventNameInternal_)
        << L" --hotkey " << quoteArg(opts_.hotkeySpecStr);
    if (!opts_.instanceTag.empty()) cmd << L" --instance-tag " << quoteArg(opts_.instanceTag);
    if (!opts_.watchdogLogPath.empty()) cmd << L" --log " << quoteArg(opts_.watchdogLogPath);
    if (!opts_.enableHotkey) cmd << L" --no-hotkey";
    if (opts_.dryRun) cmd << L" --dry-run";

    std::wstring cmdStr = cmd.str();
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdStr.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        SD_LOG_ERROR("app", "Failed to launch the watchdog err=%lu", GetLastError());
        onWatchdogUnavailable("the watchdog executable could not be started");
        return;
    }
    CloseHandle(pi.hThread);
    watchdogProcess_ = pi.hProcess;
    phase_ = WatchdogPhase::Starting;
    phaseDeadline_ = GetTickCount64() + kWatchdogReadyTimeoutMs;
    SD_LOG_INFO("app", "Launched watchdog pid=%lu; hiding stays blocked until it is ready", pi.dwProcessId);
}

void StageDeckApp::stepWatchdog() {
    switch (phase_) {
    case WatchdogPhase::EvictingOld:
        if (!watchdogMutexExists(opts_.instanceTag)) {
            spawnWatchdog();
        } else if (GetTickCount64() >= evictDeadline_) {
            onWatchdogUnavailable("an older watchdog did not give way in time");
        } else if (!opts_.dryRun) {
            // Repeated because the old watchdog may have created its takeover event only after our first attempt.
            requestWatchdogTakeover(opts_.instanceTag);
        }
        return;
    case WatchdogPhase::Starting:
        // The process is checked before the event: a watchdog that announced itself and died protects nothing.
        if (isSignaled(watchdogProcess_)) {
            DWORD code = 0;
            GetExitCodeProcess(watchdogProcess_, &code);
            closeWatchdogHandles();
            if (code == kWatchdogExitAlreadyRunning) {
                SD_LOG_WARN("app", "The new watchdog found an older one still running");
                phase_ = WatchdogPhase::EvictingOld;
                return;
            }
            onWatchdogLost(code, "before it was ready");
        } else if (isSignaled(watchdogReadyEvent_)) {
            phase_ = WatchdogPhase::Ready;
            SD_LOG_INFO("app", "Watchdog is ready");
            if (resumeHideAfterWatchdogReady_) {
                resumeHideAfterWatchdogReady_ = false;
                if (started_ && !shuttingDown_ && !stagingPaused()) {
                    hideWindows(hideAllMode());
                    syncStripDesktopContext();
                    applyDesktopIconsVisibility();
                    if (topBarOverlay_) topBarOverlay_->refreshNow();
                }
            }
        } else if (GetTickCount64() >= phaseDeadline_) {
            // A slow child could still take the mutex later and confuse the next attempt.
            terminateWatchdogChild();
            onWatchdogUnavailable("the watchdog did not become ready in time");
        }
        return;
    case WatchdogPhase::Ready:
        if (isSignaled(watchdogProcess_)) {
            DWORD code = 0;
            GetExitCodeProcess(watchdogProcess_, &code);
            closeWatchdogHandles();
            onWatchdogLost(code, "while monitoring");
        }
        return;
    case WatchdogPhase::Disabled:
    case WatchdogPhase::LostAtEndSession:
    case WatchdogPhase::Unavailable:
        return;
    }
}

void StageDeckApp::onWatchdogLost(DWORD exitCode, const char* when) {
    SD_LOG_WARN("app", "Watchdog exited %s (exit code %lu)", when, exitCode);
    if (sessionEnding_) {
        // Windows may kill the watchdog before us during log-off. Everything is already restored at this point.
        phase_ = WatchdogPhase::LostAtEndSession;
        return;
    }
    if (!started_ || shuttingDown_) {
        onWatchdogUnavailable("the watchdog exited before it was ready");
        return;
    }
    if (budgetExhausted()) {
        onWatchdogUnavailable("the watchdog restart budget (5 per 60 s) is exhausted");
        return;
    }
    startWatchdog();
}

void StageDeckApp::onWatchdogUnavailable(const char* why) {
    SD_LOG_ERROR("app", "Watchdog unavailable: %s", why);
    phase_ = WatchdogPhase::Unavailable;
    if (!started_ || shuttingDown_ || opts_.dryRun) return; // Startup turns this into exit code 6.
    restoreEverything("watchdog unavailable");
    notifyUser(L"看门狗不可用，已恢复所有窗口并暂停台前调度。可在托盘菜单里重新启用。");
}

// Bounded: at most kTakeoverTimeoutMs for an older watchdog plus kWatchdogReadyTimeoutMs for ours.
bool StageDeckApp::waitForWatchdog(bool serviceRescue) {
    while (phase_ == WatchdogPhase::EvictingOld || phase_ == WatchdogPhase::Starting) {
        HANDLE hs[3]{};
        DWORD n = 0;
        if (serviceRescue) hs[n++] = rescueEvent_;
        if (watchdogProcess_) hs[n++] = watchdogProcess_;
        if (phase_ == WatchdogPhase::Starting) hs[n++] = watchdogReadyEvent_;
        if (n > 0) WaitForMultipleObjects(n, hs, FALSE, watchdogWaitMs());
        else Sleep(watchdogWaitMs());
        if (serviceRescue) serviceRescueEvent();
        stepWatchdog();
    }
    return phase_ == WatchdogPhase::Ready;
}

// Windows are still hidden and we have to exit: our exit then looks like a crash to a live watchdog, which takes over.
bool StageDeckApp::handOverToWatchdog() {
    if (!opts_.enableWatchdog) return false;
    if (phase_ != WatchdogPhase::EvictingOld && phase_ != WatchdogPhase::Starting) startWatchdog();
    return waitForWatchdog(false) && watchdogAlive();
}

// ---------------------------------------------------------------------------------------------------------------------
// Restore, rescue, shutdown
// ---------------------------------------------------------------------------------------------------------------------

void StageDeckApp::refreshStowedMarks() {
    for (WindowId wid : model_.allWindowIds()) {
        tracker_.markStowed(toHwnd(wid), mover_.isHidden(toHwnd(wid)));
    }
}

bool StageDeckApp::restoreEverything(const char* why) {
    clearPendingHandoff();
    cancelActiveFlight(why, 2);
    if (opts_.dryRun) {
        lastRestoreFailed_ = 0;
        return true;
    }
    if (busy_ > 0) {
        // Reached through a sent message while the mover is working; its tables must not be changed under it.
        PostMessageW(hwnd_, kMsgDeferredRestore, 0, 0);
        return false;
    }
    int restored = 0, failed = 0;
    bool ok = false;
    {
        BusyGuard guard(*this);
        ok = mover_.restoreAll(&restored, &failed);
    }
    lastRestoreFailed_ = ok ? 0 : std::max(1, failed);
    refreshStowedMarks();
    SD_LOG_INFO("app", "restoreEverything(%s): ok=%d restored=%d failed=%d", why, ok ? 1 : 0, restored, failed);
    if (ok) pruneRetry();
    else rememberUnrestored();
    return ok;
}

bool StageDeckApp::tryStartupRecovery() {
    const auto previousBlock = startupRecoveryBlock_;
    const BusyGuard guard(*this);
    win::RescueRequest req{};
    req.source = win::RescueTriggerSource::StartupRecovery;
    req.journalPath = opts_.journalPath;
    req.mover = &mover_;
    const win::RescueReport rep = win::executeRescue(req);
    startupRecoveryBlock_ = rep.startupBlock();
    const bool clear = startupRecoveryBlock_ == win::StartupRecoveryBlock::None;
    lastRestoreFailed_ = clear ? 0 : std::max(1, rep.stillHidden);
    refreshStowedMarks();
    pruneRetry();
    if (!clear) rememberUnrestored();
    if (!clear && previousBlock != startupRecoveryBlock_) {
        SD_LOG_WARN("app", "Startup recovery blocks new hides (code=%d stillHidden=%d journalUnavailable=%d)",
            rep.exitCode(), rep.stillHidden, startupRecoveryBlock_ == win::StartupRecoveryBlock::JournalUnavailable);
    } else if (clear && previousBlock != win::StartupRecoveryBlock::None) {
        SD_LOG_INFO("app", "Startup recovery cleared its hide block");
    }
    if (rep.journalDamaged() && !startupDamageSeen_) {
        startupDamageSeen_ = true;
        userPaused_ = true;
        SD_LOG_WARN("app", "Startup recovery found a damaged journal (code=%d); paused until the user confirms", rep.exitCode());
        showStartupNotices();
    }
    if (clear && mover_.hiddenCount() == 0) {
        removeEmptyJournalDirectory();
    }
    return clear;
}

void StageDeckApp::removeEmptyJournalDirectory() const {
    const std::filesystem::path jPath(win::JournalStore(opts_.journalPath).path());
    const std::filesystem::path dir = jPath.parent_path();
    if (dir.empty()) return;
    std::error_code ec;
    if (std::filesystem::is_directory(dir, ec) && !ec &&
        std::filesystem::is_empty(dir, ec) && !ec) {
        std::filesystem::remove(dir, ec);
    }
}

// Log-off gives us a few seconds and then kills us, so the restore runs on a helper thread that is simply abandoned when
// the budget is used up. It works from the journal alone and never touches the mover's tables.
bool StageDeckApp::restoreForEndSession() {
    clearPendingHandoff();
    cancelActiveFlight("end session", 2);
    if (opts_.dryRun) {
        lastRestoreFailed_ = 0;
        return true;
    }
    struct Shared {
        HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        win::RecoverSummary sum;
        ~Shared() { if (done) CloseHandle(done); }
    };
    const ULONGLONG deadline = GetTickCount64() + kEndSessionBudgetMs;
    const auto sh = std::make_shared<Shared>();
    bool finished = false;
    try {
        std::thread([sh, path = opts_.journalPath]() {
            sh->sum = win::JournalStore(path).recoverAll();
            if (sh->done) SetEvent(sh->done);
        }).detach();
        finished = sh->done && WaitForSingleObject(sh->done, kEndSessionBudgetMs) == WAIT_OBJECT_0;
    } catch (const std::system_error&) {
        SD_LOG_ERROR("app", "Could not start the end-session restore thread");
    }
    if (!finished) {
        lastRestoreFailed_ = std::max(1, static_cast<int>(mover_.hiddenCount()));
        SD_LOG_ERROR("app", "End-session restore used up its %lu ms; entries stay in the journal", kEndSessionBudgetMs);
        rememberUnrestored();
        return false;
    }

    const win::RecoverSummary& sum = sh->sum;
    bool ok = sum.failedLive == 0 && sum.unverifiable == 0 &&
        sum.readResult.status != win::JournalStatus::IoError &&
        sum.writeBack != win::JournalOp::IoError && sum.writeBack != win::JournalOp::Busy &&
        (startupRecoveryBlock_ == win::StartupRecoveryBlock::None || !sum.readResult.lockUnavailable);
    if (busy_ == 0) {
        // Bring the mover's tables in line; the restored windows are recognized as fine and only dropped.
        for (const win::WindowJournalEntry& e : mover_.activeEntries()) {
            const bool stillFailing = std::any_of(sum.results.begin(), sum.results.end(),
                [&e](const win::RestoreResult& r) {
                    return r.entry.hwnd == e.hwnd && !win::outcomeClearsEntry(r.outcome);
                });
            if (stillFailing) continue;
            if (GetTickCount64() >= deadline) break;
            BusyGuard guard(*this);
            mover_.restoreWindow(toHwnd(e.hwnd));
        }
        ok = ok && mover_.hiddenCount() == 0;
    } else {
        PostMessageW(hwnd_, kMsgDeferredRestore, 0, 0);
    }
    lastRestoreFailed_ = ok ? 0 : std::max(1, sum.failedLive + sum.unverifiable);
    refreshStowedMarks();
    SD_LOG_INFO("app", "End-session restore: ok=%d restored=%d failed=%d", ok ? 1 : 0, sum.restored, lastRestoreFailed_);
    if (ok) pruneRetry();
    else rememberUnrestored();
    return ok;
}

void StageDeckApp::pruneRetry() {
    for (auto it = retryHwnds_.begin(); it != retryHwnds_.end();) {
        it = mover_.isHidden(*it) ? std::next(it) : retryHwnds_.erase(it);
    }
}

void StageDeckApp::rememberUnrestored() {
    for (const win::WindowJournalEntry& e : mover_.activeEntries()) retryHwnds_.insert(toHwnd(e.hwnd));
    scheduleRestoreRetry();
}

void StageDeckApp::afterBusy() {
    if (!endSessionPending_) return;
    endSessionPending_ = false;
    // WM_ENDSESSION arrived while the mover was working; the process may be killed once the outer call returns.
    finishShutdown(true);
    if (hwnd_) DestroyWindow(hwnd_);
}

void StageDeckApp::scheduleRestoreRetry() {
    if (!hwnd_ || shuttingDown_ || retryActive_) return;
    retryActive_ = true;
    retryStart_ = GetTickCount64();
    SetTimer(hwnd_, kTimerRestoreRetry, kRetryFastMs, nullptr);
}

void StageDeckApp::onRestoreRetryTimer() {
    if (busy_ > 0 || sessionEnding_) return;
    endPendingHandoff(HandoffEnd::Cancelled);
    const ULONGLONG elapsed = GetTickCount64() - retryStart_;
    const bool startupRetry = startupRecoveryBlock_ != win::StartupRecoveryBlock::None;
    bool done = false;
    if (startupRetry) {
        // An unverifiable entry or unreadable journal may leave nothing in the mover's retry table.
        done = tryStartupRecovery();
    } else if (elapsed >= kRetryTotalMs) {
        SD_LOG_ERROR("app", "Giving up automatic restore retries; entries stay in the journal");
        done = true;
    } else if (stagingPaused()) {
        done = restoreEverything("retry");
    } else {
        const std::vector<HWND> pending(retryHwnds_.begin(), retryHwnds_.end());
        for (HWND hw : pending) {
            if (mover_.isHidden(hw)) restoreOne(hw);
        }
        pruneRetry();
        done = retryHwnds_.empty();
    }
    if (shuttingDown_) return;
    if (done) {
        retryActive_ = false;
        KillTimer(hwnd_, kTimerRestoreRetry);
        if (startupRetry && started_) hideWindows(hideAllMode());
    } else {
        SetTimer(hwnd_, kTimerRestoreRetry, elapsed < kRetryFastPeriodMs ? kRetryFastMs : kRetrySlowMs, nullptr);
    }
}

void StageDeckApp::restoreOne(HWND hw) {
    if (pendingHandoff_.active()) {
        const HWND pending = toHwnd(pendingHandoff_.target()->hwnd);
        endPendingHandoff(HandoffEnd::Cancelled);
        if (hw == pending) return;
    }
    std::string reason;
    win::MoveStatus st = win::MoveStatus::Ok;
    {
        BusyGuard guard(*this);
        st = mover_.restoreWindow(hw, &reason);
    }
    tracker_.markStowed(hw, mover_.isHidden(hw));
    if (!mover_.isHidden(hw)) retryHwnds_.erase(hw);
    if (st != win::MoveStatus::Ok && mover_.isHidden(hw)) {
        SD_LOG_WARN("app", "Restore failed for hwnd=0x%llX: %s",
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hw)), reason.c_str());
        retryHwnds_.insert(hw);
        scheduleRestoreRetry();
    }
}

void StageDeckApp::onRescueTriggered(win::RescueTriggerSource src) {
    clearPendingHandoff();
    cancelActiveFlight("rescue", 2);
    if (!opts_.dryRun) {
        userPaused_ = true;
        settings_.enableStaging = false;
    }
    if (busy_ > 0) {
        PostMessageW(hwnd_, kMsgDeferredRescue, static_cast<WPARAM>(src), 0);
        return;
    }
    win::RescueReport rep{};
    {
        BusyGuard guard(*this);
        win::RescueRequest req{};
        req.source = src;
        req.journalPath = opts_.journalPath;
        req.mover = &mover_;
        req.dryRun = opts_.dryRun;
        req.onDisableStaging = [this]() {
            if (!opts_.dryRun) {
                userPaused_ = true;
                settings_.enableStaging = false;
            }
        };
        rep = win::executeRescue(req);
    }
    if (opts_.dryRun) {
        lastRestoreFailed_ = 0;
        notifyUser(L"Dry-run 模式：未改动任何窗口。");
        return;
    }
    mover_.restoreSnapAfterDrag();
    applyDesktopIconsVisibility(true);
    syncStripDesktopContext();
    const bool failed = rep.exitCode() == kExitRestoreFailed;
    lastRestoreFailed_ = failed ? std::max(1, rep.stillHidden) : 0;
    refreshStowedMarks();
    if (failed) {
        notifyUser(L"有窗口暂时无法恢复，将自动重试。");
        rememberUnrestored();
    } else {
        pruneRetry();
        if (mover_.hiddenCount() == 0) removeEmptyJournalDirectory();
    }
    if (topBarOverlay_) topBarOverlay_->refreshNow();
}

// Nobody is left to take over, so staying a little longer is the only chance for windows that are merely slow.
bool StageDeckApp::retryBeforeExit() {
    const ULONGLONG until = GetTickCount64() + kExitRetryMs;
    while (GetTickCount64() < until) {
        Sleep(kExitRetryStepMs);
        const bool restored = startupRecoveryBlock_ == win::StartupRecoveryBlock::None
            ? restoreEverything("retry before exit") : tryStartupRecovery();
        if (restored) return true;
    }
    return false;
}

void StageDeckApp::finishShutdown(bool sessionEnd) {
    if (shuttingDown_) return;
    shuttingDown_ = true;
    stowVerifyRemaining_ = 0;
    if (hwnd_) KillTimer(hwnd_, kTimerStowVerify);
    clearPendingHandoff();
    unregisterToggleHotkey();
    applyDesktopIconsVisibility(true);
    mover_.restoreSnapAfterDrag();
    if (moveSizeHook_) {
        UnhookWinEvent(moveSizeHook_);
        moveSizeHook_ = nullptr;
    }
    if (g_moveSizeObserver == this) g_moveSizeObserver = nullptr;
    if (settingsWindow_) {
        settingsWindow_->close();
        settingsWindow_.reset();
    }
    stopSecondaryMonitorHosts();
    dragController_.clear();
    dragWindowHwnd_ = nullptr;
    dragNewSlot0GroupId_ = 0;
    flightController_.clear();
    if (topBarOverlay_) {
        topBarOverlay_->stop();
        topBarOverlay_.reset();
    }
    if (rightDock_) {
        rightDock_->stop();
        rightDock_.reset();
    }
    if (desktopDrawer_) {
        desktopDrawer_->stop();
        desktopDrawer_.reset();
    }
    if (flightOverlay_) {
        flightOverlay_->stop();
        flightOverlay_.reset();
    }
    if (stripOverlay_) {
        stripOverlay_->stop();
        stripOverlay_.reset();
    }
    tracker_.stop();
    bool ok = false;
    if (sessionEnd) ok = restoreForEndSession();
    else if (startupRecoveryBlock_ != win::StartupRecoveryBlock::None) ok = tryStartupRecovery();
    else ok = restoreEverything("shutdown");
    bool handedOver = false;
    if (!ok && !sessionEnd) {
        handedOver = watchdogAlive() || handOverToWatchdog();
        if (!handedOver) ok = retryBeforeExit();
    }
    if (ok) {
        removeEmptyJournalDirectory();
        // Only a clean restore may retire the watchdog. Otherwise our exit must look like a crash so that it retries.
        if (stopEvent_) SetEvent(stopEvent_);
        if (watchdogProcess_) WaitForSingleObject(watchdogProcess_, sessionEnd ? 300 : 1500);
    } else {
        SD_LOG_ERROR("app", "Exiting with %d window(s) not restored (mover entries=%zu); %s", lastRestoreFailed_,
            mover_.hiddenCount(), handedOver ? "the watchdog takes over" : "they stay in the journal for the next start");
        if (exitCode_ == kExitOk) exitCode_ = kExitRestoreFailed;
    }
    closeWatchdogHandles();
    removeTrayIcon();
    if (g_shutdownDone) SetEvent(g_shutdownDone);
}

void StageDeckApp::onEndSession(bool ending) {
    if (ending) {
        sessionEnding_ = true;
        if (busy_ > 0) {
            // Still inside a mover call further up this stack. The journal-only restore is safe right now; the rest is
            // done by afterBusy() as soon as that call is over, before control returns to the message loop.
            endSessionPending_ = true;
            restoreForEndSession();
            return;
        }
        finishShutdown(true);
        DestroyWindow(hwnd_);
        return;
    }
    if (!sessionEnding_) return;
    // Nothing is hidden again on its own; the next foreground change resumes normal staging.
    sessionEnding_ = false;
    SD_LOG_INFO("app", "Session end was cancelled; staging is enabled again");
    if (phase_ == WatchdogPhase::LostAtEndSession) startWatchdog();
}

void StageDeckApp::toggleStaging() {
    if (busy_ > 0) return;
    if (!stagingPaused()) {
        userPaused_ = true;
        settings_.enableStaging = false;
        resumeHideAfterWatchdogReady_ = false;
        mover_.restoreSnapAfterDrag();
        restoreEverything("paused by user");
        applyDesktopIconsVisibility(true);
        syncStripDesktopContext();
        if (topBarOverlay_) topBarOverlay_->refreshNow();
        return;
    }
    userPaused_ = false;
    settings_.enableStaging = true;
    if (phase_ == WatchdogPhase::Unavailable) {
        respawnTimes_.clear();
        resumeHideAfterWatchdogReady_ = true;
        startWatchdog();
        if (topBarOverlay_) topBarOverlay_->refreshNow();
        return;
    }
    hideWindows(hideAllMode());
    syncStripDesktopContext();
    applyDesktopIconsVisibility();
    if (topBarOverlay_) topBarOverlay_->refreshNow();
}

// ---------------------------------------------------------------------------------------------------------------------
// Hiding and tracker events
// ---------------------------------------------------------------------------------------------------------------------

int StageDeckApp::hideWindows(bool everything) {
    if (pendingHandoff_.active()) return 0;
    if (busy_ > 0 || stagingPaused() || rescuePending() || shuttingDown_) return 0;
    if (!opts_.dryRun && !canHide()) {
        if (startupRecoveryBlock_ == win::StartupRecoveryBlock::None) {
            SD_LOG_WARN("app", "Hide request ignored: the watchdog is not protecting us right now");
        }
        return 0;
    }
    if (!everything && settings_.onlyShowListDoNotHide) {
        return 0;
    }
    BusyGuard guard(*this);

    // Copied up front: hiding can re-enter and change the model.
    std::vector<WindowId> ids;
    if (everything) {
        ids = model_.allWindowIds();
    } else {
        const auto stageGroup = model_.stage().groupId;
        for (GroupId gid : model_.strip().orderedGroupIds) {
            if (stageGroup && *stageGroup == gid) continue;
            if (const Group* grp = model_.findGroup(gid)) {
                ids.insert(ids.end(), grp->windows.begin(), grp->windows.end());
            }
        }
    }

    int newlyHidden = 0;
    for (WindowId wid : ids) {
        if (stagingPaused() || rescuePending()) break;
        const WindowItem* found = model_.findWindow(wid);
        if (!found) continue;
        const WindowItem item = *found;
        const HWND hw = toHwnd(wid);
        if (mover_.isHidden(hw) && !isPrematurelyExposed(hw)) continue;
        if (!everything && isSameOrOwnedBy(GetForegroundWindow(), hw)) continue;

        refreshCachedVisualInfo(hw, found);
        if (!opts_.dryRun && stripOverlay_ && stripOverlay_->captureService() &&
            !stripOverlay_->captureService()->frame(hw) && !item.flags.protectedContent) {
            stripOverlay_->captureService()->captureSnapshotNow(hw, item.pid, 40);
        }

        if (!opts_.dryRun) tracker_.markStowed(hw, true);
        std::string reason;
        const win::MoveStatus st = mover_.hideWindow(item, &reason);
        if (!opts_.dryRun) tracker_.markStowed(hw, mover_.isHidden(hw));

        if (st == win::MoveStatus::Ok) {
            ++newlyHidden;
            retryHwnds_.erase(hw);
        } else if (st != win::MoveStatus::DryRunSkipped) {
            SD_LOG_WARN("app", "Hide failed (status=%d) for %s: %s", static_cast<int>(st),
                win::WindowTracker::describeSafe(item).c_str(), reason.c_str());
            if (st == win::MoveStatus::RollbackFailed) {
                retryHwnds_.insert(hw);
                scheduleRestoreRetry();
            }
        }
    }
    if (everything) fgAtHide_ = GetForegroundWindow();
    if (newlyHidden > 0 && !opts_.dryRun) {
        scheduleStowVerifyBurst();
    }
    return newlyHidden;
}

void StageDeckApp::scheduleStowVerifyBurst() {
    if (opts_.dryRun || shuttingDown_ || !hwnd_) return;
    bool hasLayeredHidden = false;
    for (const auto& entry : mover_.activeEntries()) {
        if (entry.hideMethod == HideMethod::LayeredTransparent) {
            hasLayeredHidden = true;
            break;
        }
    }
    if (!hasLayeredHidden) {
        stowVerifyRemaining_ = 0;
        KillTimer(hwnd_, kTimerStowVerify);
        return;
    }
    stowVerifyRemaining_ = 2;
    SetTimer(hwnd_, kTimerStowVerify, 180, nullptr);
}

void StageDeckApp::onStowVerifyTimer() {
    if (hwnd_) KillTimer(hwnd_, kTimerStowVerify);
    if (shuttingDown_) {
        stowVerifyRemaining_ = 0;
        return;
    }
    reconcileExposedStowedWindows();
    if (stowVerifyRemaining_ > 0) --stowVerifyRemaining_;
    if (stowVerifyRemaining_ > 0 && hwnd_ && !shuttingDown_) {
        SetTimer(hwnd_, kTimerStowVerify, 550, nullptr);
    }
}

void StageDeckApp::reconcileExposedStowedWindows() {
    if (opts_.dryRun || shuttingDown_ || busy_ > 0 || stagingPaused() || rescuePending() ||
        !canHide() || pendingHandoff_.active() || flightController_.active() ||
        settings_.onlyShowListDoNotHide) {
        return;
    }
    const auto stageGroup = model_.stage().groupId;
    const HWND fgNow = GetForegroundWindow();
    std::vector<WindowId> toRehide;
    for (GroupId gid : model_.strip().orderedGroupIds) {
        if (stageGroup && *stageGroup == gid) continue;
        const Group* grp = model_.findGroup(gid);
        if (!grp) continue;
        for (WindowId wid : grp->windows) {
            const HWND hw = toHwnd(wid);
            if (!hw || !IsWindow(hw)) continue;
            if (dragController_.active() && hw == dragWindowHwnd_) continue;
            if (!mover_.isHidden(hw) || !isPrematurelyExposed(hw)) continue;
            if (fgNow && isSameOrOwnedBy(fgNow, hw)) continue;
            toRehide.push_back(wid);
        }
    }
    if (toRehide.empty()) return;

    BusyGuard guard(*this);
    for (WindowId wid : toRehide) {
        if (stagingPaused() || rescuePending() || shuttingDown_) break;
        const WindowItem* found = model_.findWindow(wid);
        if (!found) continue;
        const WindowItem item = *found;
        const HWND hw = toHwnd(wid);
        if (!mover_.isHidden(hw) || !isPrematurelyExposed(hw)) continue;
        if (isSameOrOwnedBy(GetForegroundWindow(), hw)) continue;

        std::string reason;
        const win::MoveStatus st = mover_.hideWindow(item, &reason);
        tracker_.markStowed(hw, mover_.isHidden(hw));
        SD_LOG_INFO("app", "Reconciled prematurely exposed stowed window hwnd=0x%llX status=%d: %s",
            static_cast<unsigned long long>(wid), static_cast<int>(st), reason.c_str());
        if (st == win::MoveStatus::RollbackFailed) {
            retryHwnds_.insert(hw);
            scheduleRestoreRetry();
        }
    }
}

void StageDeckApp::syncStrip() {
    stripOverlay_->syncFromModel(model_);
    const int visCap = stripOverlay_->controller().slotGeometry().visibleCount;
    if (visCap > 0) {
        model_.setMaxVisibleCards(visCap);
    }
    model_.setScrollIndex(stripOverlay_->controller().targetScroll());
    for (auto& host : secondaryHosts_) {
        if (host && host->stripOverlay) {
            host->stripOverlay->syncFromModel(model_);
        }
    }
    if (!stripOverlay_->inputHealthy() && !stripInputNoticeShown_) {
        stripInputNoticeShown_ = true;
        notifyUser(L"鼠标监听不可用，暂时不能贴边唤出和滚动。StageDeck 会自动重试。");
    }
}

void CALLBACK StageDeckApp::pendingForegroundProc(HWINEVENTHOOK hook, DWORD event, HWND target,
    LONG object, LONG child, DWORD, DWORD tick) {
    StageDeckApp* app = g_pendingObserver;
    if (!app || hook != app->pendingForegroundHook_ || event != EVENT_SYSTEM_FOREGROUND ||
        object != OBJID_WINDOW || child != CHILDID_SELF || !app->pendingHandoff_.active()) return;
    if (app->pendingForegroundCount_ == app->pendingForegroundEvents_.size()) {
        app->pendingForegroundOverflow_ = true;
    } else {
        app->pendingForegroundEvents_[app->pendingForegroundCount_++] =
            { target, tick, app->pendingHandoff_.transaction() };
    }
    if (!PostMessageW(app->hwnd_, kMsgPendingForeground, 0, 0)) app->pendingForegroundOverflow_ = true;
}

bool StageDeckApp::registerPendingHandoff(HWND target, uint64_t transaction) {
    if (busy_ > 0) return false;
    endPendingHandoff(HandoffEnd::Cancelled);
    if (opts_.dryRun || busy_ > 0 || shuttingDown_ || stagingPaused() || rescuePending() ||
        !canHide() || !target || retryHwnds_.count(target) != 0 || GetForegroundWindow() == target) return false;
    const win::WindowJournalEntry* hiddenEntry = mover_.findHidden(target);
    if (!hiddenEntry || win::safe::checkIdentity(*hiddenEntry) != win::safe::IdentityCheck::Same) return false;
    pendingForegroundCount_ = 0;
    pendingForegroundOverflow_ = false;
    pendingForegroundHook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
        nullptr, pendingForegroundProc, 0, 0, WINEVENT_OUTOFCONTEXT);
    if (!pendingForegroundHook_) return false;
    g_pendingObserver = this;
    const auto fcfg = flightController_.config();
    const float clampedSpeed = std::clamp(fcfg.speedMultiplier, 0.25f, 3.0f);
    const double effLaunchMs = static_cast<double>(fcfg.launchSpec.durationMs) / static_cast<double>(clampedSpeed);
    const double timeoutSec = std::max(1.0, (effLaunchMs + 600.0) / 1000.0);
    if (!pendingHandoff_.begin(*hiddenEntry, transaction, handoffNow(), handoffFrequency(), GetTickCount(), timeoutSec)) {
        clearPendingHandoff();
        return false;
    }
    lastIdentityCheckQpc_ = handoffNow();
    lastHandoffEnd_ = HandoffEnd::None;
    SD_LOG_INFO("handoff", "Registered hwnd=0x%llX transaction=%llu deadlineQpc=%lld",
        static_cast<unsigned long long>(hiddenEntry->hwnd), static_cast<unsigned long long>(transaction),
        static_cast<long long>(pendingHandoff_.deadline()));
    return true;
}

bool StageDeckApp::beginPendingHandoff(HWND target, uint64_t transaction) {
    if (!registerPendingHandoff(target, transaction)) return false;
    // A user switch during registration is not permission for our transaction.
    const HWND fgBefore = GetForegroundWindow();
    if (fgBefore == target) {
        endPendingHandoff(HandoffEnd::ExternalForeground);
        return false;
    }
    const HWND activateTarget = resolveEffectiveActivationTarget(target);
    SetLastError(0);
    const BOOL requested = SetForegroundWindow(activateTarget);
    const DWORD lastErr = GetLastError();
    const HWND foreground = GetForegroundWindow();
    const HWND normForeground = (foreground && isSameOrOwnedBy(foreground, target)) ? target : foreground;
    const int64_t confirmQpc = handoffNow();
    SD_LOG_INFO("handoff",
        "SetForegroundWindow transaction=%llu target=0x%llX requested=%d err=%lu fgBefore=0x%llX fgAfter=0x%llX",
        static_cast<unsigned long long>(transaction),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(target)),
        requested ? 1 : 0,
        static_cast<unsigned long>(lastErr),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(fgBefore)),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(foreground)));
    if (!pendingHandoff_.confirm(requested != FALSE,
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(normForeground)), confirmQpc,
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fgBefore)))) {
        if (!requested && normForeground != target) {
            // Focus was refused before target ever gained foreground: clear without popping a stowed window on screen.
            clearPendingHandoff();
            lastHandoffEnd_ = HandoffEnd::Error;
            return false;
        }
        endPendingHandoff(HandoffEnd::Error);
        return false;
    }
    if (pendingHandoff_.confirmed()) {
        SD_LOG_INFO("handoff", "Foreground confirmed transaction=%llu qpc=%lld",
            static_cast<unsigned long long>(transaction), static_cast<long long>(handoffNow()));
    } else {
        SD_LOG_INFO("handoff", "Foreground awaiting transaction=%llu fgBefore=0x%llX fgAfter=0x%llX",
            static_cast<unsigned long long>(transaction),
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(fgBefore)),
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(foreground)));
    }
    servicePendingHandoff();
    return pendingHandoff_.active();
}

void StageDeckApp::clearPendingHandoff() {
    pendingHandoff_.clear();
    if (pendingForegroundHook_) UnhookWinEvent(pendingForegroundHook_);
    pendingForegroundHook_ = nullptr;
    if (g_pendingObserver == this) g_pendingObserver = nullptr;
    pendingForegroundCount_ = 0;
    pendingForegroundOverflow_ = false;
    lastIdentityCheckQpc_ = 0;
#ifdef STAGEDECK_TEST_HOOKS
    testPendingIdentityMismatch_ = false;
#endif
}

void StageDeckApp::endPendingHandoff(HandoffEnd reason) {
    const auto* target = pendingHandoff_.target();
    if (!target) return;
    const HWND window = toHwnd(target->hwnd);
    const uint64_t transaction = pendingHandoff_.transaction();
    clearPendingHandoff();
    lastHandoffEnd_ = reason;
    SD_LOG_INFO("handoff", "End transaction=%llu reason=%d restoreQpc=%lld",
        static_cast<unsigned long long>(transaction), static_cast<int>(reason),
        static_cast<long long>(handoffNow()));
    if (mover_.isHidden(window)) restoreOne(window);
}

void StageDeckApp::servicePendingHandoff() {
    if (!pendingHandoff_.active() || busy_ > 0) return;
    if (!canHide() || shuttingDown_) {
        endPendingHandoff(HandoffEnd::Cancelled);
        return;
    }
    const int64_t nowQpc = handoffNow();
    if (pendingHandoff_.expired(nowQpc)) {
        endPendingHandoff(HandoffEnd::Timeout);
        return;
    }
    const auto* target = pendingHandoff_.target();
    const HWND targetHw = toHwnd(target->hwnd);
    const int64_t idInterval = std::max<int64_t>(1, handoffFrequency() / 120);
    bool checkIdNow = !IsWindow(targetHw) || lastIdentityCheckQpc_ == 0 ||
        (nowQpc - lastIdentityCheckQpc_) >= idInterval || pendingForegroundCount_ > 0;
#ifdef STAGEDECK_TEST_HOOKS
    if (testPendingIdentityMismatch_) checkIdNow = true;
#endif
    bool sameIdentity = true;
    if (checkIdNow) {
        lastIdentityCheckQpc_ = nowQpc;
        sameIdentity = win::safe::checkIdentity(*target) == win::safe::IdentityCheck::Same;
    }
#ifdef STAGEDECK_TEST_HOOKS
    sameIdentity = sameIdentity && !testPendingIdentityMismatch_;
#endif
    if (!sameIdentity) {
        endPendingHandoff(HandoffEnd::Identity);
        return;
    }
    if (pendingForegroundOverflow_) {
        SD_LOG_INFO("handoff", "ExternalForeground reason=overflow tx=%llu fg=0x%llX observed=%d",
            static_cast<unsigned long long>(pendingHandoff_.transaction()),
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(GetForegroundWindow())),
            pendingHandoff_.observed() ? 1 : 0);
        endPendingHandoff(HandoffEnd::ExternalForeground);
        return;
    }
    const size_t count = pendingForegroundCount_;
    pendingForegroundCount_ = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto& event = pendingForegroundEvents_[i];
        const bool wasAwaiting = pendingHandoff_.awaitingConfirm();
        const HWND normEvHw = (event.hwnd && isSameOrOwnedBy(event.hwnd, targetHw)) ? targetHw : event.hwnd;
        if (event.transaction != pendingHandoff_.transaction() ||
            !pendingHandoff_.observe(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(normEvHw)),
                event.eventTick, nowQpc)) {
            SD_LOG_INFO("handoff", "ExternalForeground reason=observe evHwnd=0x%llX evTick=%lu evTx=%llu curTx=%llu fg=0x%llX observed=%d",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(event.hwnd)),
                static_cast<unsigned long>(event.eventTick),
                static_cast<unsigned long long>(event.transaction),
                static_cast<unsigned long long>(pendingHandoff_.transaction()),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(GetForegroundWindow())),
                pendingHandoff_.observed() ? 1 : 0);
            endPendingHandoff(HandoffEnd::ExternalForeground);
            return;
        }
        if (wasAwaiting && pendingHandoff_.confirmed()) {
            SD_LOG_INFO("handoff", "Foreground confirmed (event) transaction=%llu qpc=%lld",
                static_cast<unsigned long long>(pendingHandoff_.transaction()),
                static_cast<long long>(handoffNow()));
        }
    }
    const HWND fgNow = GetForegroundWindow();
    const HWND normFgNow = (fgNow && isSameOrOwnedBy(fgNow, targetHw)) ? targetHw : fgNow;
    if (pendingHandoff_.awaitingConfirm()) {
        if (!pendingHandoff_.confirm(true, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(normFgNow)), nowQpc)) {
            SD_LOG_INFO("handoff", "ExternalForeground reason=await_mismatch tx=%llu target=0x%llX fg=0x%llX fgBefore=0x%llX",
                static_cast<unsigned long long>(pendingHandoff_.transaction()),
                static_cast<unsigned long long>(target->hwnd),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(fgNow)),
                static_cast<unsigned long long>(pendingHandoff_.fgBefore()));
            endPendingHandoff(HandoffEnd::ExternalForeground);
            return;
        }
        if (pendingHandoff_.confirmed()) {
            SD_LOG_INFO("handoff", "Foreground confirmed (poll) transaction=%llu qpc=%lld",
                static_cast<unsigned long long>(pendingHandoff_.transaction()),
                static_cast<long long>(handoffNow()));
        }
    } else if (pendingHandoff_.confirmed() && normFgNow != targetHw) {
        SD_LOG_INFO("handoff", "ExternalForeground reason=fg_mismatch tx=%llu target=0x%llX fg=0x%llX observed=%d",
            static_cast<unsigned long long>(pendingHandoff_.transaction()),
            static_cast<unsigned long long>(target->hwnd),
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(fgNow)),
            pendingHandoff_.observed() ? 1 : 0);
        endPendingHandoff(HandoffEnd::ExternalForeground);
    }
}

bool StageDeckApp::deferPendingForeground(HWND target) {
    servicePendingHandoff();
    const auto* entry = pendingHandoff_.target();
    if (!entry) return false;
    const HWND entryHw = toHwnd(entry->hwnd);
    const HWND normTarget = (target && isSameOrOwnedBy(target, entryHw)) ? entryHw : target;
    // Identity was verified inside servicePendingHandoff() when busy_ == 0; re-check only if busy_ skipped it.
    bool sameIdentity = true;
    if (busy_ > 0) {
        sameIdentity = win::safe::checkIdentity(*entry) == win::safe::IdentityCheck::Same;
    }
#ifdef STAGEDECK_TEST_HOOKS
    sameIdentity = sameIdentity && !testPendingIdentityMismatch_;
#endif
    if (!pendingHandoff_.allows(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(normTarget)),
        pendingHandoff_.transaction(), sameIdentity, handoffNow())) return false;
    const HWND fgNow = GetForegroundWindow();
    if (fgNow == entryHw || (fgNow && isSameOrOwnedBy(fgNow, entryHw))) return true;
    return pendingHandoff_.awaitingConfirm() &&
        (fgNow == nullptr || static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fgNow)) == pendingHandoff_.fgBefore());
}

DWORD StageDeckApp::pendingHandoffWaitMs() const {
    if (!pendingHandoff_.active()) return INFINITE;
    const int64_t left = pendingHandoff_.deadline() - handoffNow();
    if (left <= 0) return 0;
    return static_cast<DWORD>(std::ceil(static_cast<double>(left) * 1000.0 /
        static_cast<double>(handoffFrequency())));
}
// The event queue alone is not enough: a foreground event may have been handled before the window was hidden.
void StageDeckApp::drainTracker() {
    servicePendingHandoff();
    tracker_.drain();
    if (stripDirty_ && stripOverlay_ && !shuttingDown_) {
        stripDirty_ = false;
        syncStrip();
    }
    if (busy_ > 0 || shuttingDown_) return;
    const HWND fg = GetForegroundWindow();
    if (fg && !win::WindowTracker::isCurrentProcessElevated()) {
        const WindowId fgWid = static_cast<WindowId>(reinterpret_cast<uintptr_t>(fg));
        if (!model_.findWindow(fgWid) && !isDesktopForegroundWindow(fg) && fg != hwnd_) {
            DWORD fgPid = 0;
            GetWindowThreadProcessId(fg, &fgPid);
            if (fgPid != 0 && fgPid != GetCurrentProcessId() && win::WindowTracker::isProcessElevated(fgPid)) {
                lastExternalElevatedPid_ = fgPid;
                lastExternalElevatedTick_ = GetTickCount64();
            }
        }
    }
    if (deferPendingForeground(fg)) return;
    if (!fg || fg == fgAtHide_) return;
    fgAtHide_ = nullptr;
    int ownerDepth = 0;
    for (HWND h = fg; h != nullptr && ownerDepth < 16; h = GetWindow(h, GW_OWNER), ++ownerDepth) {
        if (dragController_.active() && h == dragWindowHwnd_) return;
        if (mover_.isHidden(h)) {
            // A window that just refused to come back is left to the retry timer instead of blocking every loop turn.
            if (retryHwnds_.find(h) == retryHwnds_.end()) restoreOne(h);
            return;
        }
    }
}

void StageDeckApp::onForegroundChanged(const win::TrackerEvent& ev) {
    const HWND hw = toHwnd(ev.item.hwnd);
    const HWND fgNow = GetForegroundWindow();
    if (deferPendingForeground(hw)) return;
    if (flightController_.active() && activeIncomingTx_ == 0 && !flightController_.isWindowWaitingHandoff(ev.item.hwnd)) {
        // User externally switched focus while an outgoing/stow animation or non-pending state was running.
        // Outgoing cards may continue smoothly unless user switched onto a hidden/flying window.
    }
    bool skipFgGate = false;
#ifdef STAGEDECK_TEST_HOOKS
    skipFgGate = opts_.testIsolatedNoFg;
#endif
    const bool sameStageIncoming = !activeIncomingHasPending_ &&
        model_.stage().groupId.has_value() &&
        model_.groupOfWindow(ev.item.hwnd) == model_.stage().groupId;
    if (!skipFgGate && !sameStageIncoming && flightController_.active() &&
        pendingHandoff_.active() == false && activeIncomingTx_ != 0) {
        cancelActiveFlight("external foreground switch", 3);
    }
    const bool hidden = mover_.isHidden(hw);
    if (dragController_.active() && hw == dragWindowHwnd_ && (dragHiddenByUs_ || hidden)) return;
    if (hidden && fgNow && !isSameOrOwnedBy(fgNow, hw)) return; // Stale: the user already moved on.

    if (!hideAllMode()) model_.focusWindow(ev.item.hwnd);
    if (topBarOverlay_) topBarOverlay_->onForegroundWindowChanged(hw);
    syncStripDesktopContext();
    applyDesktopIconsVisibility();
    if (hidden) restoreOne(hw);
    if (hideAllMode()) return;

    if (const auto stageGroup = model_.stage().groupId) {
        if (const Group* grp = model_.findGroup(*stageGroup)) {
            const std::vector<WindowId> members = grp->windows;
            bool restoredAny = false;
            for (WindowId wid : members) {
                const HWND mhw = toHwnd(wid);
                if (dragController_.active() && mhw == dragWindowHwnd_) continue;
                if (mover_.isHidden(mhw)) {
                    restoreOne(mhw);
                    restoredAny = true;
                }
            }
            if ((restoredAny || hidden) && members.size() > 1) {
                mover_.applyGroupZOrderNoActivate(members);
            }
        }
    }
    if (started_) hideWindows(false);
}

void StageDeckApp::onTrackerEvent(const win::TrackerEvent& ev) {
    const HWND hw = toHwnd(ev.item.hwnd);
    switch (ev.kind) {
    case win::TrackerEventKind::Added: {
        refreshCachedVisualInfo(hw, &ev.item);
        const HWND fgNow = GetForegroundWindow();
        const bool onStage = !hideAllMode() && fgNow && isSameOrOwnedBy(fgNow, hw);
        model_.addWindowAsNewGroup(ev.item, onStage, true);
        SD_LOG_INFO("tracker", "Added: %s onStage=%d",
            win::WindowTracker::describeSafe(ev.item).c_str(), onStage ? 1 : 0);
        if (started_) {
            if (onStage && topBarOverlay_) {
                topBarOverlay_->onForegroundWindowChanged(hw);
            }
            syncStripDesktopContext();
            applyDesktopIconsVisibility();
            if (!flightController_.active() && !dragController_.active() && !pendingHandoff_.active()) {
                hideWindows(false);
            }
        }
        break;
    }
    case win::TrackerEventKind::Updated:
    case win::TrackerEventKind::Minimized:
    case win::TrackerEventKind::RestoredFromMinimize: {
        WindowItem updatedItem = ev.item;
        if (dragController_.active() && hw == dragWindowHwnd_) {
            updatedItem.originalRect = dragStartRawRect_;
        }
        model_.updateWindowMetadata(updatedItem);
        if (!dragController_.active() || hw != dragWindowHwnd_) {
            refreshCachedVisualInfo(hw, &updatedItem);
        }
        break;
    }
    case win::TrackerEventKind::Removed:
        if (pendingHandoff_.target() && toHwnd(pendingHandoff_.target()->hwnd) == hw) {
            clearPendingHandoff();
            lastHandoffEnd_ = HandoffEnd::Identity;
            activeIncomingTx_ = 0;
            activeIncomingHasPending_ = false;
        }
        chromiumWatches_.erase(hw);
        cachedVisualInfo_.erase(hw);
        if (dragController_.active() && dragWindowHwnd_ == hw) {
            abortActiveDragCleanup(false);
        } else if (dragController_.onWindowRemoved(ev.item.hwnd)) {
            abortActiveDragCleanup(false);
        }
        if (flightController_.isWindowTracked(ev.item.hwnd)) {
            flightController_.removeWindow(ev.item.hwnd);
        }
        pendingPulledRawRects_.erase(ev.item.hwnd);
        if (stripPull_.phase != StripPullState::Phase::Idle) {
            bool hitPull = false;
            for (const auto& lyr : stripPull_.layers) {
                if (lyr.hwnd == ev.item.hwnd) { hitPull = true; break; }
            }
            if (hitPull) {
                if (stripOverlay_) stripOverlay_->releaseCardPressWithoutCallback();
                clearStripPullState();
            }
        }
        if (mover_.isHidden(hw)) restoreOne(hw);
        if (!mover_.isHidden(hw)) retryHwnds_.erase(hw);
        model_.removeWindow(ev.item.hwnd);
        syncStripDesktopContext();
        applyDesktopIconsVisibility();
        syncFlightOverlayAndCaptures();
        SD_LOG_INFO("tracker", "Removed: hwnd=0x%llX", static_cast<unsigned long long>(ev.item.hwnd));
        break;
    case win::TrackerEventKind::ForegroundChanged:
        onForegroundChanged(ev);
        break;
    }
    if (stripOverlay_) stripDirty_ = true;
}

void StageDeckApp::onDisplayTimer() {
    KillTimer(hwnd_, kTimerDisplay);
    if (shuttingDown_) return;
    if (busy_ > 0) {
        SetTimer(hwnd_, kTimerDisplay, kDisplayDebounceMs, nullptr);
        return;
    }
    endPendingHandoff(HandoffEnd::Cancelled);
    cancelActiveFlight("display change", 4);
    mover_.restoreSnapAfterDrag();
    cachedMonitors_ = win::safe::enumerateMonitors();
    tracker_.refreshAll();
    if (stripOverlay_) {
        stripOverlay_->onDisplayChanged();
        const RECT mon = stripOverlay_->monitorRect();
        const float dpi = stripOverlay_->dpiScale();
        core::DragControllerConfig dcfg = dragController_.config();
        dcfg.dpiScale = dpi;
        dcfg.screenWidthPx = static_cast<int>(std::max<LONG>(1, mon.right - mon.left));
        dcfg.screenHeightPx = static_cast<int>(std::max<LONG>(1, mon.bottom - mon.top));
        dragController_.setConfig(dcfg);
        if (topBarOverlay_) {
            applyTopBarSettingsToOverlay(*topBarOverlay_, mon, dpi);
            stripOverlay_->setTopBarWindows(topBarOverlay_->barHwnd(), topBarOverlay_->popupHwnd());
        }
        if (flightOverlay_) {
            flightOverlay_->onDisplayMetricsChanged(mon, dpi);
        }
        if (desktopDrawer_) {
            MONITORINFO mi{ sizeof(mi) };
            RECT wa = mon;
            if (HMONITOR hm = MonitorFromRect(&wa, MONITOR_DEFAULTTONEAREST); hm && GetMonitorInfoW(hm, &mi)) {
                wa = mi.rcWork;
            }
            desktopDrawer_->onDisplayMetricsChanged(mon, wa, dpi);
        }
        if (rightDock_) {
            MONITORINFO mi{ sizeof(mi) };
            RECT wa = mon;
            if (HMONITOR hm = MonitorFromRect(&wa, MONITOR_DEFAULTTONEAREST); hm && GetMonitorInfoW(hm, &mi)) {
                wa = mi.rcWork;
            }
            rightDock_->onDisplayMetricsChanged(mon, wa, dpi);
        }
        syncSecondaryMonitorHosts();
        syncStrip();
    }
    if (opts_.dryRun || stagingPaused()) return;

    std::vector<WindowItem> visible;
    for (WindowItem& item : tracker_.snapshotWindows()) {
        if (!mover_.isHidden(toHwnd(item.hwnd))) visible.push_back(std::move(item));
    }
    BusyGuard guard(*this);
    const int clamped = mover_.clampWindowsToVisibleMonitors(visible);
    SD_LOG_INFO("app", "Display change handled: %d window(s) moved back into view", clamped);
}

#ifdef STAGEDECK_TEST_HOOKS
LRESULT StageDeckApp::testCycle(int count) {
    int done = 0;
    for (int i = 0; i < count && !stagingPaused(); ++i) {
        hideWindows(true);
        bool allHidden = model_.windowCount() > 0;
        for (WindowId wid : model_.allWindowIds()) allHidden = allHidden && mover_.isHidden(toHwnd(wid));
        const bool restored = restoreEverything("test cycle") && mover_.hiddenCount() == 0;
        if (!allHidden || !restored) break;
        ++done;
    }
    return done;
}

LRESULT StageDeckApp::testQuery(int key) const {
    switch (key) {
    case 1: return static_cast<LRESULT>(tracker_.trackedCount());
    case 2: return static_cast<LRESULT>(mover_.hiddenCount());
    case 3: return static_cast<LRESULT>(mover_.dryRunPlannedCount());
    case 4: return watchdogAlive() ? 1 : 0;
    case 5: return trayAdded_ ? 1 : 0;
    case 6: return stagingPaused() ? 1 : 0;
    case 7: return lastRestoreFailed_;
    default: return -1;
    }
}

LRESULT StageDeckApp::testStripQuery(int key) const {
    if (!stripOverlay_) return 0;
    const visual::StripPerfStats s = stripOverlay_->perfStats();
    switch (key) {
    case 1: return static_cast<LRESULT>(s.frames);
    case 2: return static_cast<LRESULT>(std::llround(s.avgDrawCpuMs * 1000.0));
    case 3: return static_cast<LRESULT>(std::llround(s.maxDrawCpuMs * 1000.0));
    case 4: return static_cast<LRESULT>(std::llround(s.avgPresentWaitMs * 1000.0));
    case 5: return static_cast<LRESULT>(std::llround(s.maxPresentWaitMs * 1000.0));
    case 6: return reinterpret_cast<LRESULT>(stripOverlay_->hwnd());
    case 7: return static_cast<LRESULT>(stripOverlay_->controller().state());
    case 8: return static_cast<LRESULT>(stripOverlay_->drawCount());
    case 9: return static_cast<LRESULT>(stripOverlay_->pacerWakeCount());
    default: return -1;
    }
}
#endif

// ---------------------------------------------------------------------------------------------------------------------
// Messages
// ---------------------------------------------------------------------------------------------------------------------

LRESULT CALLBACK StageDeckApp::mainWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        // DefWindowProc stores the title; without it FindWindow cannot locate us.
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    auto* self = reinterpret_cast<StageDeckApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) {
        return self->handleMessage(hwnd, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT StageDeckApp::handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msgTaskbarCreated_ != 0 && msg == msgTaskbarCreated_) {
        findDesktopIconsListView(true);
        installTrayIcon();
        return 0;
    }

    switch (msg) {
    case kMsgTrayIcon:
        if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_CONTEXTMENU) {
            showTrayContextMenu();
        } else if (LOWORD(lp) == WM_LBUTTONDBLCLK) {
            onRescueTriggered(win::RescueTriggerSource::TrayMenu);
        }
        return 0;
    case kMsgPendingForeground:
        servicePendingHandoff();
        return 0;
    case kMsgDragHookEvent:
        onMoveSizeHookMessage(wp, lp);
        return 0;
    case kMsgDeferredRescue:
        onRescueTriggered(static_cast<win::RescueTriggerSource>(wp));
        return 0;
    case kMsgDeferredRestore:
        if (stagingPaused()) restoreEverything("deferred");
        return 0;
    case kMsgVramSleep:
        enterVramSleep();
        return 1;
    case kMsgVramWake:
        exitVramSleep();
        return 1;
    case kMsgVramQuery:
        return vramSleepMode_ ? 1 : 0;
    case WM_HOTKEY:
        if (static_cast<int>(wp) == kHotkeyToggleStrip && stripOverlay_ && !shuttingDown_) {
            stripOverlay_->toggleHotkeyReveal();
            for (auto& host : secondaryHosts_) {
                if (host && host->stripOverlay) host->stripOverlay->toggleHotkeyReveal();
            }
            return 0;
        }
        break;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case kIdmRescue:
            if (vramSleepMode_) exitVramSleep();
            onRescueTriggered(win::RescueTriggerSource::TrayMenu);
            return 0;
        case kIdmToggleStaging:
            if (vramSleepMode_) exitVramSleep();
            toggleStaging();
            return 0;
        case kIdmToggleStripMode: {
            opts_.stripAlwaysVisible = !opts_.stripAlwaysVisible;
            config::AppSettings next = settings_;
            next.stripMode = opts_.stripAlwaysVisible
                ? core::StripDisplayMode::AlwaysVisible
                : core::StripDisplayMode::AutoHide;
            applyRuntimeSettings(next, shellChangesAllowed());
            return 0;
        }
        case kIdmCycleTopBarMode:
            if (topBarOverlay_) {
                const auto cur = topBarOverlay_->controller().displayMode();
                const auto nextMode = (cur == core::TopBarDisplayMode::AlwaysVisible)
                    ? core::TopBarDisplayMode::AutoHide
                    : (cur == core::TopBarDisplayMode::AutoHide)
                        ? core::TopBarDisplayMode::HideOnFullscreen
                        : core::TopBarDisplayMode::AlwaysVisible;
                config::AppSettings next = settings_;
                next.topBarMode = nextMode;
                applyRuntimeSettings(next, shellChangesAllowed());
            }
            return 0;
        case kIdmOpenSettings:
            openSettingsDialog();
            return 0;
        case kIdmRestartElevated:
            relaunchElevated();
            return 0;
        case kIdmExit:
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return 0;
        default:
            break;
        }
        break;
#ifdef STAGEDECK_TEST_HOOKS
    case kMsgTestPendingBegin:
        if (wp == 0) return registerPendingHandoff(reinterpret_cast<HWND>(lp), ++nextHandoffTransaction_) ? 1 : 0;
        if (wp == 1) return beginPendingHandoff(reinterpret_cast<HWND>(lp), ++nextHandoffTransaction_) ? 1 : 0;
        return 0;
    case kMsgTestPendingAction:
        if (wp == 1) endPendingHandoff(HandoffEnd::Cancelled);
        else if (wp == 2) endPendingHandoff(HandoffEnd::Complete);
        else if (wp == 3) { testPendingIdentityMismatch_ = true; servicePendingHandoff(); }
        else if (wp == 4) endPendingHandoff(HandoffEnd::Error);
        return 1;
    case kMsgTestPendingQuery:
        servicePendingHandoff();
        if (wp == 1) return pendingHandoff_.active() ? 1 : 0;
        if (wp == 2) return static_cast<LRESULT>(lastHandoffEnd_);
        if (wp == 3) return pendingHandoff_.observed() ? 1 : 0;
        if (wp == 4) return pendingHandoff_.confirmed() ? 1 : 0;
        return 0;
    case kMsgTestClickGroup:
        return testClickGroup(wp, lp);
    case kMsgTestStowStage:
        return onStowStageRequested() ? 1 : 0;
    case kMsgTestFlightQuery:
        return testFlightQuery(static_cast<int>(wp), lp);
    case kMsgTestDragBegin: {
        const float gx = static_cast<float>(static_cast<short>(LOWORD(wp)));
        const float gy = static_cast<float>(static_cast<short>(HIWORD(wp)));
        return beginWindowDrag(reinterpret_cast<HWND>(lp), gx, gy, true) ? 1 : 0;
    }
    case kMsgTestDragMove:
        return updateWindowDragMove(
            static_cast<float>(static_cast<int>(wp)),
            static_cast<float>(static_cast<int>(lp))) ? 1 : 0;
    case kMsgTestDragEnd:
        if (static_cast<int>(wp) < 0) {
            return cancelWindowDrag() ? 1 : 0;
        }
        return endWindowDrag(
            static_cast<float>(static_cast<int>(wp)),
            static_cast<float>(static_cast<int>(lp))) ? 1 : 0;
    case kMsgTestDragQuery:
        return testDragQuery(static_cast<int>(wp), lp);
    case kMsgTestStripPull:
        if (wp == 1 && stripOverlay_) {
            const GroupId gid = static_cast<GroupId>(lp);
            std::vector<visual::CardLayerGeometry> layers;
            if (!stripOverlay_->snapshotGroupCardGeometry(gid, layers) || layers.empty()) {
                // Mirror injectTestClickGroup fallback when AutoHide strip is currently hidden.
                const auto slotOpt = model_.stripIndexOfGroup(gid);
                const Group* grp = model_.findGroup(gid);
                if (!slotOpt.has_value() || !grp || grp->windows.empty()) return 0;
                std::vector<visual::CaptureSource> srcs;
                srcs.reserve(grp->windows.size());
                for (WindowId wid : grp->windows) {
                    const WindowItem* item = model_.findWindow(wid);
                    if (!item) continue;
                    srcs.push_back(visual::CaptureSource{ toHwnd(wid), item->pid, !item->flags.protectedContent });
                }
                const int visSlot = std::max(0, static_cast<int>(*slotOpt) - stripOverlay_->controller().targetScroll());
                const float tilt = stripOverlay_->controller().isVisible() ? stripOverlay_->controller().tilt() : 1.0f;
                const float sx = stripOverlay_->controller().isVisible() ? stripOverlay_->controller().slideX() : 0.0f;
                if (!stripOverlay_->computeSlotCardGeometry(srcs, visSlot, layers, tilt, sx) || layers.empty()) {
                    return 0;
                }
            }
            const RectF& r = layers.back().screenRect;
            return beginStripCardPull(gid, std::move(layers),
                static_cast<int>(std::lround((r.left + r.right) * 0.5f)),
                static_cast<int>(std::lround((r.top + r.bottom) * 0.5f))) ? 1 : 0;
        }
        if (wp == 2) {
            return updateStripCardPullMove(
                static_cast<int>(static_cast<short>(LOWORD(lp))),
                static_cast<int>(static_cast<short>(HIWORD(lp)))) ? 1 : 0;
        }
        if (wp == 3) {
            return endStripCardPull(
                static_cast<int>(static_cast<short>(LOWORD(lp))),
                static_cast<int>(static_cast<short>(HIWORD(lp))), false) ? 1 : 0;
        }
        if (wp == 4) {
            return endStripCardPull(0, 0, true) ? 1 : 0;
        }
        if (wp == 5) {
            return static_cast<LRESULT>(stripPull_.phase);
        }
        return 0;
    case kMsgTestTopBarClick:
        if (!topBarOverlay_) return 0;
        return topBarOverlay_->injectTestClick(
            static_cast<float>(static_cast<int>(wp)),
            static_cast<float>(static_cast<int>(lp))).handled ? 1 : 0;
    case kMsgTestTopBarMove:
        if (!topBarOverlay_) return 0;
        topBarOverlay_->injectTestCursorMove(
            static_cast<float>(static_cast<int>(wp)),
            static_cast<float>(static_cast<int>(lp)));
        return 1;
    case kMsgTestTopBarAction:
        if (!topBarOverlay_) return 0;
        if (wp == 1) return topBarOverlay_->injectTestEscape() ? 1 : 0;
        if (wp == 2) { topBarOverlay_->injectTestForeground(true, L"资源管理器", false); return 1; }
        if (wp == 3) { topBarOverlay_->onForegroundWindowChanged(reinterpret_cast<HWND>(lp)); return 1; }
        if (wp == 4) {
            topBarOverlay_->controller().setDisplayMode(static_cast<core::TopBarDisplayMode>(lp));
            topBarOverlay_->refreshNow();
            return 1;
        }
        if (wp == 5) {
            const uint8_t lum = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(lp), 0, 255));
            topBarOverlay_->controller().setWallpaperSampleColor(lum, lum, lum);
            topBarOverlay_->renderBar();
            return 1;
        }
        if (wp == 6) { topBarOverlay_->injectTestForeground(false, L"全屏应用", true); return 1; }
        if (wp == 7) {
            auto m = topBarOverlay_->controller().metrics();
            m.cpuPercent = std::clamp<int>(static_cast<int>(lp), 0, 100);
            topBarOverlay_->controller().setMetrics(m);
            topBarOverlay_->renderBar();
            return 1;
        }
        if (wp == 8) { topBarOverlay_->onStageEmptied(); return 1; }
        return 0;
    case kMsgTestTopBarQuery:
        return testTopBarQuery(static_cast<int>(wp), lp);
    case kMsgTestHideAllowed:
        return hideWindows(true);
    case kMsgTestRestoreAll:
        onRescueTriggered(win::RescueTriggerSource::TrayMenu);
        return 0;
    case kMsgTestCycle:
        return testCycle(static_cast<int>(wp));
    case kMsgTestQuery:
        return testQuery(static_cast<int>(wp));
    case kMsgTestStripPointer:
        if (stripOverlay_) {
            stripOverlay_->injectTestPointer(
                static_cast<float>(static_cast<int>(wp)),
                static_cast<float>(static_cast<int>(lp)));
            return 1;
        }
        return 0;
    case kMsgTestStripWheel:
        if (stripOverlay_) {
            stripOverlay_->injectTestWheel(static_cast<int>(static_cast<intptr_t>(wp)));
            return 1;
        }
        return 0;
    case kMsgTestStripReveal:
        if (stripOverlay_) {
            stripOverlay_->injectTestRevealNow();
            return 1;
        }
        return 0;
    case kMsgTestStripResetPerf:
        if (stripOverlay_) {
            stripOverlay_->resetPerfStats();
            return 1;
        }
        return 0;
    case kMsgTestStripQuery:
        return testStripQuery(static_cast<int>(wp));
#endif
    case WM_TIMER:
        if (wp == kTimerDisplay) onDisplayTimer();
        else if (wp == kTimerMenuPoll) serviceKernelObjects();
        else if (wp == kTimerRestoreRetry) onRestoreRetryTimer();
        else if (wp == kTimerStowVerify) onStowVerifyTimer();
        return 0;
    case WM_SETTINGCHANGE:
        if (wp == SPI_SETWORKAREA) SetTimer(hwnd, kTimerDisplay, kDisplayDebounceMs, nullptr);
        break;
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED:
        // These arrive in bursts while the desktop is still settling.
        SetTimer(hwnd, kTimerDisplay, kDisplayDebounceMs, nullptr);
        return 0;
    case WM_QUERYENDSESSION:
        // Another application may still veto the log-off, so the watchdog stays alive until WM_ENDSESSION confirms it.
        sessionEnding_ = true;
        ShutdownBlockReasonCreate(hwnd, L"StageDeck is restoring desktop windows...");
        restoreForEndSession();
        ShutdownBlockReasonDestroy(hwnd);
        return TRUE;
    case WM_ENDSESSION:
        onEndSession(wp != FALSE);
        return 0;
    case WM_CLOSE:
        if (busy_ > 0) {
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }
        finishShutdown(false);
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    case WM_NCDESTROY:
        g_ctrlHwnd.store(nullptr);
        hwnd_ = nullptr;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        break;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------------------------------------------------------------
// Startup and main loop
// ---------------------------------------------------------------------------------------------------------------------

int StageDeckApp::runRescueOnly() {
    win::RescueRequest req{};
    req.source = win::RescueTriggerSource::Cli;
    req.journalPath = opts_.journalPath;
    req.rescueEventName = win::buildSessionObjectName(L"Rescue", opts_.instanceTag);
    const int code = win::executeRescue(req).exitCode();
    if (code == 0) removeEmptyJournalDirectory();
    return code;
}

// Fills the tracker allow list. An empty allow list means "everything" to the tracker, so in hide mode it must never
// end up empty or contain a target whose owner could not be pinned to a process start time.
bool StageDeckApp::checkHideAuthorization(win::WindowTrackerConfig& tcfg, int& exitCode) {
    const bool hide = !opts_.dryRun;
    // The start times are recorded for both kinds of target, while --allow-proc enables runtime-launched apps.
    exitCode = kExitHideRefused;
    // --hwnd always means a real window, so it is only honoured together with --real-windows, even next to --allow-pid.
    const bool hwndsRefused = !opts_.allowedHwnds.empty() && !opts_.realWindows;
    const bool hasAllow = !opts_.allowedPids.empty() || !opts_.allowedHwnds.empty() ||
        !opts_.allowedProcessNames.empty();
    if (hide && (hwndsRefused || !hasAllow)) {
        printNotice("Refused: --enable-hide needs --allow-pid, --allow-proc, or --real-windows with --hwnd.");
        SD_LOG_ERROR("app", "Hiding refused: no allow list");
        return false;
    }

    const auto pinProcess = [&tcfg](DWORD pid) {
        uint64_t start = 0;
        if (pid == 0 || !win::getProcessCreationTime64(pid, start) || start == 0) return false;
        tcfg.allowedPidStart[pid] = start;
        return true;
    };

    for (DWORD pid : opts_.allowedPids) {
        tcfg.allowedPids.insert(pid);
        if (!pinProcess(pid)) {
            SD_LOG_ERROR("app", "--allow-pid %lu: the process start time cannot be read", pid);
            if (hide) {
                printNotice("Refused: an --allow-pid process does not exist or cannot be verified.");
                return false;
            }
        }
    }
    for (HWND hw : opts_.allowedHwnds) {
        tcfg.allowedHwnds.insert(hw);
        DWORD pid = 0;
        GetWindowThreadProcessId(hw, &pid);
        if (!pinProcess(pid)) {
            SD_LOG_ERROR("app", "--hwnd 0x%llX: not a window, or its process cannot be verified",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hw)));
            if (hide) {
                printNotice("Refused: a --hwnd target does not exist or cannot be verified.");
                return false;
            }
        }
    }
    tcfg.allowedProcessNames = opts_.allowedProcessNames;
    tcfg.excludedProcesses = buildEffectiveExcludedProcesses();
    return true;
}

std::vector<std::wstring> StageDeckApp::buildEffectiveExcludedProcesses() const {
    std::vector<std::wstring> out = opts_.excludedProcesses;
    for (const auto& ex : settings_.excludedProcesses) {
        out.push_back(ex);
    }
    if (settings_.rightQuickDockEnabled && shellChangesAllowed() &&
        opts_.allowedPids.empty() && opts_.allowedHwnds.empty()) {
        out.push_back(L"weixin.exe");
        out.push_back(L"wechat.exe");
    }
    return out;
}

void StageDeckApp::loadAndApplyStartupSettings() {
    settings_ = config::AppSettings::defaults();
    const std::wstring path = !opts_.settingsPath.empty()
        ? opts_.settingsPath
        : config::defaultSettingsFilePath();
    if (!path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::string err;
        config::AppSettings loaded;
        if (config::loadSettingsFromFile(path, loaded, &err)) {
            settings_ = std::move(loaded);
            SD_LOG_INFO("app", "Loaded settings from %s", wideToUtf8(path).c_str());
        } else {
            SD_LOG_WARN("app", "Failed loading settings (%s); using defaults", err.c_str());
        }
    }
    if (opts_.stripAlwaysVisible) {
        settings_.stripMode = core::StripDisplayMode::AlwaysVisible;
    } else if (settings_.stripMode == core::StripDisplayMode::AlwaysVisible) {
        opts_.stripAlwaysVisible = true;
    }
    if (opts_.reducedMotion) settings_.reducedMotionMode = config::ReducedMotionMode::AlwaysOn;
    if (opts_.enableDesktopBlankStow) settings_.clickDesktopToStow = true;
    if (!opts_.dryRun && !settings_.enableStaging) {
        userPaused_ = true;
    }
    if (opts_.hotkeySpecStr == L"Ctrl+Alt+Shift+R" && !settings_.rescueHotkey.empty()) {
        unsigned int m = 0, vk = 0;
        if (config::parseSettingsHotkey(settings_.rescueHotkey, m, vk)) {
            opts_.hotkeySpecStr = settings_.rescueHotkey;
        }
    }
}

void StageDeckApp::onDesktopBlankClicked(int screenX, int screenY) {
    if (opts_.dryRun || shuttingDown_ || menuOpen_ || busy_ > 0 || stagingPaused() || rescuePending()) return;
    if (dragController_.active() || flightController_.active() ||
        stripPull_.phase != StripPullState::Phase::Idle) return;
    if (stripOverlay_ && settings_.multiMonitorMode == config::MultiMonitorMode::PrimaryOnly) {
        const RECT mon = stripOverlay_->monitorRect();
        if (screenX < mon.left || screenX >= mon.right || screenY < mon.top || screenY >= mon.bottom) {
            return;
        }
    }
    // Right-edge "WeChat + AirDrop Folder" workflow protection:
    // Clicking blank desktop next to the right-edge drawer/WeChat must NOT cover, collapse, or stow the workspace.
    if (rightDock_) {
        if (rightDock_->isExpandedOrZoomed()) return;
        const auto pillRc = rightDock_->controller().pillBarRectScreen();
        if (static_cast<float>(screenX) >= pillRc.left - 24.0f) return;
    }
    // Verify the click actually activated desktop (or hit desktop while desktop/own is foreground) so closing a
    // menu/popup/window positioned over wallpaper never misfires blank-desktop stowing.
    const double perfD0 = perfdiag::enabled() ? perfdiag::nowMs() : 0.0;
    struct PerfDesk { double t0; ~PerfDesk() { if (t0 > 0.0) { const double dt = perfdiag::nowMs() - t0; if (dt > 2.0) perfdiag::logLine("desktop click total %.1fms", dt); } } } perfDesk{ perfD0 };
    const HWND fgNow = GetForegroundWindow();
    const bool desktopOrSelfFg = isDesktopForegroundWindow(fgNow) ||
        (fgNow == hwnd_) || (desktopDrawer_ && desktopDrawer_->ownsHwnd(fgNow));
    if (!model_.stage().groupId.has_value()) {
        if (desktopDrawer_ && desktopDrawer_->isExpandedOrAnimating() &&
            !desktopDrawer_->isTileDragging() && isBlankDesktopPoint(screenX, screenY)) {
            desktopDrawer_->dismissManually();
        }
        if (lastExternalElevatedPid_ != 0 && (GetTickCount64() - lastExternalElevatedTick_) <= 10000ULL) {
            maybeNotifyElevatedWindowBlocked(nullptr, lastExternalElevatedPid_);
        }
        return;
    }
    if (settings_.onlyShowListDoNotHide) return;
    if (!settings_.clickDesktopToStow && !opts_.enableDesktopBlankStow) return;
    if (desktopOrSelfFg && isBlankDesktopPoint(screenX, screenY)) {
        SD_LOG_INFO("app", "Blank desktop clicked at (%d,%d); stowing current stage group", screenX, screenY);
        onStowStageRequested();
    }
}

void StageDeckApp::registerToggleHotkey() {
    unregisterToggleHotkey();
    if (!hwnd_ || !opts_.enableHotkey || settings_.toggleHotkey.empty()) return;
#ifdef STAGEDECK_TEST_HOOKS
    if (opts_.testDisableMouseHook) return;
#endif
    if (config::hotkeysConflict(settings_.toggleHotkey, opts_.hotkeySpecStr)) {
        SD_LOG_WARN("app", "Toggle hotkey conflicts with rescue hotkey; skipped");
        return;
    }
    unsigned int mods = 0, vk = 0;
    if (config::parseSettingsHotkey(settings_.toggleHotkey, mods, vk)) {
        toggleHotkeyRegistered_ = (RegisterHotKey(hwnd_, kHotkeyToggleStrip, mods, vk) != FALSE);
        if (!toggleHotkeyRegistered_) {
            SD_LOG_WARN("app", "RegisterHotKey failed for toggle hotkey '%s' err=%lu",
                wideToUtf8(settings_.toggleHotkey).c_str(), GetLastError());
        }
    }
}

void StageDeckApp::unregisterToggleHotkey() {
    if (toggleHotkeyRegistered_ && hwnd_) {
        UnregisterHotKey(hwnd_, kHotkeyToggleStrip);
    }
    toggleHotkeyRegistered_ = false;
}

void StageDeckApp::syncStripDesktopContext() {
    const bool desktopOrEmpty = !model_.stage().groupId.has_value() || isDesktopForegroundWindow(GetForegroundWindow());
    if (stripOverlay_) {
        stripOverlay_->setDesktopVisibleContext(desktopOrEmpty);
    }
    for (auto& host : secondaryHosts_) {
        if (host && host->stripOverlay) {
            host->stripOverlay->setDesktopVisibleContext(desktopOrEmpty);
        }
    }
    syncDesktopDrawerVisibility();
}

void StageDeckApp::syncFullscreenSuppression() {
    const HWND fg = GetForegroundWindow();
    bool fsActive = vramSleepMode_;
    if (!fsActive && topBarOverlay_) {
        fsActive = topBarOverlay_->detectForegroundFullscreenOnMonitor(fg);
    }
    const bool dragBusy = dragController_.active() ||
        (stripPull_.phase != StripPullState::Phase::Idle) ||
        flightController_.active();
    if (dragBusy && !vramSleepMode_) fsActive = false;

    if (stripOverlay_) {
        stripOverlay_->setFullscreenHidden(fsActive);
    }
    for (auto& host : secondaryHosts_) {
        if (host && host->stripOverlay && host->topBarOverlay) {
            const bool secFs = vramSleepMode_ || host->topBarOverlay->detectForegroundFullscreenOnMonitor(fg);
            host->stripOverlay->setFullscreenHidden(secFs && (!dragBusy || vramSleepMode_));
        }
    }
    if (fsActive && flightOverlay_ && !dragBusy && flightOverlay_->isShown()) {
        flightOverlay_->clearAndHide();
    }
    if (desktopDrawer_) {
        desktopDrawer_->setFullscreenHidden(fsActive);
    }
    if (rightDock_) {
        rightDock_->setFullscreenHidden(fsActive);
    }
}

void StageDeckApp::enterVramSleep() {
    if (shuttingDown_) return;
    if (vramSleepMode_) {
        visual::LiquidGlassSurface::releaseSharedGpuForSleep();
        return;
    }
    vramSleepMode_ = true;
    if (flightController_.active()) {
        cancelActiveFlight("vram_sleep", 0);
    }
    if (flightOverlay_) {
        flightOverlay_->suspendGpu();
    }
    if (stripOverlay_) {
        stripOverlay_->setVramSleep(true);
    }
    for (auto& host : secondaryHosts_) {
        if (!host) continue;
        if (host->stripOverlay) host->stripOverlay->setVramSleep(true);
        if (host->topBarOverlay) host->topBarOverlay->setVramSleep(true);
    }
    if (topBarOverlay_) {
        topBarOverlay_->setVramSleep(true);
    }
    if (desktopDrawer_) {
        desktopDrawer_->setVramSleep(true);
    }
    if (rightDock_) {
        rightDock_->setVramSleep(true);
    }
    visual::LiquidGlassSurface::releaseSharedGpuForSleep();
    SD_LOG_INFO("app", "Entered Game-Mode VRAM sleep (windows & groups intact; GPU swapchains/WGC/textures released)");
}

void StageDeckApp::exitVramSleep() {
    if (!vramSleepMode_) return;
    vramSleepMode_ = false;
    if (flightOverlay_) {
        flightOverlay_->resumeGpu();
    }
    if (stripOverlay_) {
        stripOverlay_->setVramSleep(false);
    }
    for (auto& host : secondaryHosts_) {
        if (!host) continue;
        if (host->stripOverlay) host->stripOverlay->setVramSleep(false);
        if (host->topBarOverlay) host->topBarOverlay->setVramSleep(false);
    }
    if (topBarOverlay_) {
        topBarOverlay_->setVramSleep(false);
    }
    if (desktopDrawer_) {
        desktopDrawer_->setVramSleep(false);
    }
    if (rightDock_) {
        rightDock_->setVramSleep(false);
    }
    if (!shuttingDown_) {
        syncStrip();
        seedStartupSnapshots();
        syncStripDesktopContext();
        syncFullscreenSuppression();
    }
    SD_LOG_INFO("app", "Exited Game-Mode VRAM sleep (GPU resources & previews restored)");
}

void StageDeckApp::syncDesktopDrawerVisibility() {
    syncFullscreenSuppression();
    if (rightDock_) {
        if (topBarOverlay_) {
            rightDock_->setDarkWallpaperTheme(!topBarOverlay_->controller().useDarkForeground());
        }
        rightDock_->syncZOrderBelow(
            topBarOverlay_ ? topBarOverlay_->barHwnd() : nullptr,
            topBarOverlay_ ? topBarOverlay_->popupHwnd() : nullptr,
            stripOverlay_ ? stripOverlay_->hwnd() : nullptr,
            flightOverlay_ ? flightOverlay_->hwnd() : nullptr);
    }
    if (!desktopDrawer_) return;
    if (topBarOverlay_) {
        desktopDrawer_->setDarkWallpaperTheme(!topBarOverlay_->controller().useDarkForeground());
    }
    const HWND fg = GetForegroundWindow();
    const bool ownOrDesktopFg = !fg || !IsWindow(fg) || isDesktopForegroundWindow(fg) ||
        (fg == hwnd_) || (stripOverlay_ && fg == stripOverlay_->hwnd()) ||
        (flightOverlay_ && fg == flightOverlay_->hwnd()) ||
        (topBarOverlay_ && (fg == topBarOverlay_->barHwnd() || fg == topBarOverlay_->popupHwnd())) ||
        desktopDrawer_->ownsHwnd(fg) || (rightDock_ && rightDock_->ownsHwnd(fg));
    const bool busyAnim = dragController_.active() ||
        (stripPull_.phase != StripPullState::Phase::Idle) ||
        flightController_.active() ||
        (activeIncomingTx_ != 0);
    const bool rightPanelOpen = (rightDock_ && rightDock_->isExpandedOrZoomed());
    bool allowed = !opts_.dryRun && shellChangesAllowed() && !shuttingDown_ &&
        !stagingPaused() && !rescuePending() && settings_.desktopDrawerOnEmptyStage && !hideAllMode();
#ifdef STAGEDECK_TEST_HOOKS
    if (opts_.testDisableMouseHook) allowed = false;
#endif
    bool showDrawer = allowed && !rightPanelOpen && !model_.stage().groupId.has_value() && ownOrDesktopFg && !busyAnim;
    if (showDrawer && stripOverlay_) {
        const RECT mon = stripOverlay_->monitorRect();
        const HMONITOR hm = MonitorFromRect(&mon, MONITOR_DEFAULTTONEAREST);
        if (hasVisibleUnmanagedAppWindowOnMonitor(hm, GetCurrentProcessId(), mover_)) {
            showDrawer = false;
        }
    }
    desktopDrawer_->setStageEmptyContext(showDrawer);
    desktopDrawer_->syncZOrderBelow(
        topBarOverlay_ ? topBarOverlay_->barHwnd() : nullptr,
        topBarOverlay_ ? topBarOverlay_->popupHwnd() : nullptr,
        stripOverlay_ ? stripOverlay_->hwnd() : nullptr,
        flightOverlay_ ? flightOverlay_->hwnd() : nullptr);
}

void StageDeckApp::applyDesktopIconsVisibility(bool forceRestore) {
    if (opts_.dryRun || !shellChangesAllowed()) return;
#ifdef STAGEDECK_TEST_HOOKS
    if (opts_.testDisableMouseHook) return;
#endif
    HWND lv = findDesktopIconsListView();
    if (!lv || !IsWindow(lv)) return;
    if (!desktopIconsOriginalSaved_) {
        desktopIconsOriginalSaved_ = true;
        desktopIconsOriginallyVisible_ = (IsWindowVisible(lv) != FALSE);
    }
    bool wantVisible = desktopIconsOriginallyVisible_;
    if (!forceRestore) {
        if (settings_.desktopIconsMode == config::DesktopIconsMode::AlwaysShow) {
            wantVisible = true;
        } else if (settings_.desktopIconsMode == config::DesktopIconsMode::AlwaysHide) {
            wantVisible = false;
        } else {
            // Auto: hide cluttered native desktop icons throughout active staging when the Apple bottom
            // desktop drawer serves empty-stage desktop browsing; restore them cleanly on pause/exit.
            if (settings_.desktopDrawerOnEmptyStage && !stagingPaused()) {
                wantVisible = false;
            } else {
                wantVisible = !model_.stage().groupId.has_value() || isDesktopForegroundWindow(GetForegroundWindow());
            }
        }
    }
    const bool currentlyVisible = (IsWindowVisible(lv) != FALSE);
    if (wantVisible != currentlyVisible) {
        ShowWindow(lv, wantVisible ? SW_SHOWNOACTIVATE : SW_HIDE);
    }
}

void StageDeckApp::onStripCardContextMenu(GroupId groupId, int screenX, int screenY) {
    if (!hwnd_ || menuOpen_ || opts_.dryRun) return;
    const Group* grp = model_.findGroup(groupId);
    if (!grp || grp->windows.empty()) return;

    const std::vector<WindowId> members = grp->windows;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    constexpr UINT kIdOpen = 2001;
    constexpr UINT kIdOpenOrig = 2002;
    constexpr UINT kIdCloseAll = 2003;
    constexpr UINT kIdExcludeProc = 2004;
    constexpr UINT kIdSplitBase = 2100;

    AppendMenuW(menu, MF_STRING, kIdOpen, L"打开此组");
    AppendMenuW(menu, MF_STRING, kIdOpenOrig, L"以原位置登台");
    if (members.size() > 1) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        for (size_t i = 0; i < members.size() && i < 16; ++i) {
            const WindowItem* wi = model_.findWindow(members[i]);
            std::wstring label = L"移出本组: " + (wi && !wi->title.empty() ? wi->title.substr(0, 28) : L"窗口");
            AppendMenuW(menu, MF_STRING, kIdSplitBase + static_cast<UINT>(i), label.c_str());
        }
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kIdCloseAll, members.size() > 1 ? L"关闭整组窗口" : L"关闭窗口");

    std::wstring procFile;
    if (const WindowItem* topWi = model_.findWindow(members.back()); topWi && !topWi->processPath.empty()) {
        procFile = std::filesystem::path(topWi->processPath).filename().wstring();
    }
    if (!procFile.empty()) {
        std::wstring exLabel = L"将 " + procFile + L" 加入排除名单";
        AppendMenuW(menu, MF_STRING, kIdExcludeProc, exLabel.c_str());
    }

    SetForegroundWindow(hwnd_);
    menuOpen_ = true;
    SetTimer(hwnd_, kTimerMenuPoll, kMenuPollMs, nullptr);
    const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(
        menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_TOPALIGN, screenX, screenY, hwnd_, nullptr));
    KillTimer(hwnd_, kTimerMenuPoll);
    menuOpen_ = false;
    PostMessageW(hwnd_, WM_NULL, 0, 0);
    DestroyMenu(menu);

    if (cmd == kIdOpen || cmd == kIdOpenOrig) {
        if (stripOverlay_ && model_.findGroup(groupId)) stripOverlay_->injectTestClickGroup(groupId);
    } else if (cmd == kIdCloseAll) {
        // Restore hidden windows before sending WM_CLOSE so unsaved-changes prompts are never trapped invisibly.
        for (WindowId wid : members) {
            const HWND hw = toHwnd(wid);
            if (hw && IsWindow(hw)) {
                if (mover_.isHidden(hw)) restoreOne(hw);
                PostMessageW(hw, WM_CLOSE, 0, 0);
            }
        }
    } else if (cmd == kIdExcludeProc && !procFile.empty()) {
        std::wstring lower = procFile;
        for (wchar_t& c : lower) {
            if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + 32);
        }
        bool exists = false;
        for (const auto& p : settings_.excludedProcesses) {
            if (p == lower) { exists = true; break; }
        }
        if (!exists) settings_.excludedProcesses.push_back(lower);
        tracker_.updateExcludedProcessesLive(buildEffectiveExcludedProcesses());
        for (WindowId wid : members) {
            const HWND hw = toHwnd(wid);
            if (mover_.isHidden(hw)) restoreOne(hw);
            model_.removeWindow(wid);
        }
        syncStrip();
        syncStripDesktopContext();
        applyDesktopIconsVisibility();
        if (shellChangesAllowed() || !opts_.settingsPath.empty()) {
            const std::wstring sp = !opts_.settingsPath.empty() ? opts_.settingsPath : config::defaultSettingsFilePath();
            if (!sp.empty()) config::saveSettingsToFile(sp, settings_);
        }
    } else if (cmd >= kIdSplitBase && cmd < kIdSplitBase + members.size()) {
        const WindowId wid = members[cmd - kIdSplitBase];
        const Group* liveGrp = model_.findGroup(groupId);
        if (liveGrp && model_.stage().groupId != groupId) {
            model_.splitWindowToNewStripTop(wid);
            syncStrip();
            syncFlightOverlayAndCaptures();
        }
    }
}

void StageDeckApp::syncAutoStartShortcut(bool enabled) {
    if (opts_.dryRun) return;
#ifdef STAGEDECK_TEST_HOOKS
    if (opts_.testDisableMouseHook) return;
#endif
    PWSTR startupRaw = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Startup, 0, nullptr, &startupRaw)) || !startupRaw) {
        return;
    }
    const std::filesystem::path lnkPath = std::filesystem::path(startupRaw) / L"StageDeck.lnk";
    CoTaskMemFree(startupRaw);
    std::error_code ec;
    if (!enabled) {
        std::filesystem::remove(lnkPath, ec);
        return;
    }
    wchar_t exeBuf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    const std::filesystem::path exePath(exeBuf);
    const std::filesystem::path workDir = exePath.parent_path();
    core::InstallerService::createShortcutLnk(
        lnkPath, exePath, L"--enable-hide --strip --allow-proc *", workDir,
        L"StageDeck 台前调度", exePath);
}

void StageDeckApp::stopSecondaryMonitorHosts() {
    for (auto& host : secondaryHosts_) {
        if (!host) continue;
        if (host->topBarOverlay) { host->topBarOverlay->stop(); host->topBarOverlay.reset(); }
        if (host->stripOverlay) { host->stripOverlay->stop(); host->stripOverlay.reset(); }
    }
    secondaryHosts_.clear();
}

void StageDeckApp::autoPauseBackgroundMediaIfEnabled() {
#ifdef STAGEDECK_TEST_HOOKS
    if (opts_.testDisableMouseHook) return;
#endif
    if (!settings_.autoPauseBackgroundMedia || opts_.dryRun) return;
    visual::TopBarOverlay::pauseMediaIfPlayingAsync();
}

bool StageDeckApp::activateManagedAppByPidOrExe(uint32_t pid, const std::wstring& exePath) {
    auto lowerFile = [](const std::wstring& p) {
        std::wstring f = std::filesystem::path(p).filename().wstring();
        for (wchar_t& ch : f) {
            if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch + 32);
        }
        return f;
    };
    const std::wstring targetFile = lowerFile(exePath);
    for (WindowId wid : model_.allWindowIds()) {
        const WindowItem* wi = model_.findWindow(wid);
        if (!wi) continue;
        const bool matchPid = (pid != 0 && wi->pid == pid);
        const bool matchExe = (!targetFile.empty() && lowerFile(wi->processPath) == targetFile);
        if (!matchPid && !matchExe) continue;

        const auto gid = model_.groupOfWindow(wid);
        if (!gid.has_value()) continue;
        if (model_.stage().groupId == *gid) {
            const HWND hw = toHwnd(wid);
            if (hw && IsWindow(hw)) {
                if (IsIconic(hw)) ShowWindow(hw, SW_RESTORE);
                SetForegroundWindow(hw);
                return true;
            }
        } else if (stripOverlay_) {
            stripOverlay_->injectTestClickGroup(*gid);
            return true;
        }
    }
    return false;
}

bool StageDeckApp::activateOrLaunchRightShortcut(const core::RightPinnedShortcut& sc) {
    if (sc.exePath.empty()) return false;
    if (activateManagedAppByPidOrExe(0, sc.exePath)) return true;

    std::wstring targetLeaf = std::filesystem::path(sc.exePath).filename().wstring();
    for (wchar_t& ch : targetLeaf) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch + 32);
    }
    if (!targetLeaf.empty()) {
        struct Search {
            std::wstring leaf;
            HWND found = nullptr;
        } ctx{ targetLeaf, nullptr };
        EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
            if (!hw || !IsWindow(hw) || (!IsWindowVisible(hw) && !IsIconic(hw))) return TRUE;
            const LONG_PTR ex = GetWindowLongPtrW(hw, GWL_EXSTYLE);
            if ((ex & WS_EX_TOOLWINDOW) != 0) return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(hw, &pid);
            if (!pid) return TRUE;
            HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!hp) return TRUE;
            wchar_t buf[1024]{};
            DWORD cap = static_cast<DWORD>(std::size(buf));
            const BOOL ok = QueryFullProcessImageNameW(hp, 0, buf, &cap);
            CloseHandle(hp);
            if (!ok || cap == 0) return TRUE;
            std::wstring l = std::filesystem::path(std::wstring(buf, cap)).filename().wstring();
            for (wchar_t& ch : l) {
                if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch + 32);
            }
            auto* s = reinterpret_cast<Search*>(lp);
            if (l == s->leaf) {
                s->found = hw;
                return FALSE;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
        if (ctx.found && IsWindow(ctx.found)) {
            if (IsIconic(ctx.found)) ShowWindow(ctx.found, SW_RESTORE);
            SetForegroundWindow(ctx.found);
            return true;
        }
    }

    return win::safe::shellExecuteDeElevated(sc.exePath, {}, {}, L"open", SW_SHOWNORMAL);
}

void StageDeckApp::persistRightPinnedShortcuts(std::vector<core::RightPinnedShortcut> shortcuts) {
    settings_.rightPinnedShortcuts = std::move(shortcuts);
    bool persist = !opts_.dryRun;
#ifdef STAGEDECK_TEST_HOOKS
    if (opts_.testDisableMouseHook || opts_.testIsolatedNoFg || !opts_.instanceTag.empty()) {
        persist = false;
    }
#endif
    if (persist) {
        const std::wstring path = !opts_.settingsPath.empty()
            ? opts_.settingsPath
            : config::defaultSettingsFilePath();
        config::saveSettingsToFile(path, settings_);
    }
}

void StageDeckApp::persistDesktopDrawerItemOrder(std::vector<std::wstring> orderedIds) {
    settings_.desktopDrawerItemOrder = std::move(orderedIds);
    bool persist = !opts_.dryRun;
#ifdef STAGEDECK_TEST_HOOKS
    if (opts_.testDisableMouseHook || opts_.testIsolatedNoFg || !opts_.instanceTag.empty()) {
        persist = false;
    }
#endif
    if (persist) {
        const std::wstring path = !opts_.settingsPath.empty()
            ? opts_.settingsPath
            : config::defaultSettingsFilePath();
        config::saveSettingsToFile(path, settings_);
    }
}

bool StageDeckApp::pinWindowToRightDockShortcut(HWND hw) {
    if (!rightDock_ || !rightDock_->isEnabled() || !hw || !IsWindow(hw)) return false;
    std::wstring exePath;
    if (const WindowItem* wi = model_.findWindow(static_cast<WindowId>(reinterpret_cast<uintptr_t>(hw)));
        wi && !wi->processPath.empty()) {
        exePath = wi->processPath;
    } else {
        DWORD pid = 0;
        GetWindowThreadProcessId(hw, &pid);
        if (pid != 0) {
            HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (hp) {
                wchar_t buf[1024]{};
                DWORD cap = static_cast<DWORD>(std::size(buf));
                if (QueryFullProcessImageNameW(hp, 0, buf, &cap) && cap > 0) {
                    exePath.assign(buf, cap);
                }
                CloseHandle(hp);
            }
        }
    }
    if (exePath.empty()) return false;
    const std::wstring exeStem = std::filesystem::path(exePath).stem().wstring();
    wchar_t titleBuf[256]{};
    const int tLen = GetWindowTextW(hw, titleBuf, static_cast<int>(std::size(titleBuf)));
    const std::wstring wTitle = (tLen > 0) ? std::wstring(titleBuf, static_cast<size_t>(tLen)) : L"";
    std::wstring friendly = visual::TopBarOverlay::resolveFriendlyAppNameFromMeta(exeStem, L"", L"", wTitle);
    if (friendly.empty()) friendly = exeStem;

    core::RightPinnedShortcut sc{};
    sc.id = exePath;
    for (wchar_t& ch : sc.id) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch + 32);
    }
    sc.displayName = std::move(friendly);
    sc.exePath = std::move(exePath);
    if (!rightDock_->addOrPromoteShortcut(std::move(sc))) return false;
    persistRightPinnedShortcuts(rightDock_->controller().pinnedShortcuts());
    return true;
}

visual::TopBarCallbacks StageDeckApp::buildTopBarCallbacks(bool isPrimary) {
    visual::TopBarCallbacks tbCb{};
    tbCb.onToggleStaging = [this]() { toggleStaging(); };
    tbCb.queryStagingEnabled = [this]() { return !stagingPaused(); };
    tbCb.onToggleStripAlwaysVisible = [this]() {
        auto next = settings_;
        next.stripMode = opts_.stripAlwaysVisible
            ? core::StripDisplayMode::AutoHide
            : core::StripDisplayMode::AlwaysVisible;
        bool persist = !opts_.dryRun;
#ifdef STAGEDECK_TEST_HOOKS
        if (opts_.testDisableMouseHook || opts_.testIsolatedNoFg || !opts_.instanceTag.empty()) {
            persist = false;
        }
#endif
        applyRuntimeSettings(next, persist);
    };
    tbCb.queryStripAlwaysVisible = [this]() { return opts_.stripAlwaysVisible; };
    tbCb.onRescueRestoreAll = [this]() { onRescueTriggered(win::RescueTriggerSource::TrayMenu); };
    tbCb.onActivateAppByPidOrExe = [this](uint32_t pid, const std::wstring& exePath) {
        return activateManagedAppByPidOrExe(pid, exePath);
    };
    tbCb.onOpenStageDeckSettings = [this]() { openSettingsDialog(); };
    tbCb.onDisplayModeCycled = [this](core::TopBarDisplayMode mode) {
        settings_.topBarMode = mode;
        bool persist = !opts_.dryRun;
#ifdef STAGEDECK_TEST_HOOKS
        if (opts_.testDisableMouseHook || opts_.testIsolatedNoFg || !opts_.instanceTag.empty()) {
            persist = false;
        }
#endif
        if (persist) {
            const std::wstring path = !opts_.settingsPath.empty()
                ? opts_.settingsPath
                : config::defaultSettingsFilePath();
            config::saveSettingsToFile(path, settings_);
        }
    };
    tbCb.onForegroundWindowObserved = [this](HWND) {
        syncStripDesktopContext();
        applyDesktopIconsVisibility();
    };
    if (isPrimary) {
        tbCb.onWallpaperThemeChanged = [this](bool useDarkForeground) {
            const bool darkWallpaper = !useDarkForeground;
            if (desktopDrawer_) desktopDrawer_->setDarkWallpaperTheme(darkWallpaper);
            if (rightDock_) rightDock_->setDarkWallpaperTheme(darkWallpaper);
        };
    }
    tbCb.queryManagedGroups = [this]() {
        std::vector<core::TopBarManagedGroupEntry> out;
        const auto activeGid = model_.stage().groupId;
        if (activeGid.has_value()) {
            if (const Group* grp = model_.findGroup(*activeGid); grp && !grp->windows.empty()) {
                const WindowItem* wi = model_.findWindow(grp->windows.back());
                core::TopBarManagedGroupEntry e{};
                e.groupId = *activeGid;
                e.isOnStage = true;
                e.title = wi ? wi->title : L"当前舞台";
                if (grp->windows.size() > 1) {
                    e.title += L" (+" + std::to_wstring(grp->windows.size() - 1) + L")";
                }
                out.push_back(std::move(e));
            }
        }
        for (GroupId gid : model_.strip().orderedGroupIds) {
            if (const Group* grp = model_.findGroup(gid); grp && !grp->windows.empty()) {
                const WindowItem* wi = model_.findWindow(grp->windows.back());
                core::TopBarManagedGroupEntry e{};
                e.groupId = gid;
                e.isOnStage = false;
                e.title = wi ? wi->title : L"已收纳窗口";
                if (grp->windows.size() > 1) {
                    e.title += L" (+" + std::to_wstring(grp->windows.size() - 1) + L")";
                }
                out.push_back(std::move(e));
            }
        }
        return out;
    };
    tbCb.onSwitchManagedGroup = [this](uint64_t groupId) {
        const GroupId gid = static_cast<GroupId>(groupId);
        if (gid == 0) return;
        if (model_.stage().groupId == gid) {
            if (const Group* grp = model_.findGroup(gid); grp && !grp->windows.empty()) {
                const HWND hw = toHwnd(grp->windows.back());
                if (hw && IsWindow(hw)) SetForegroundWindow(hw);
            }
            return;
        }
        if (stripOverlay_) {
            stripOverlay_->injectTestClickGroup(gid);
        }
    };
    return tbCb;
}

void StageDeckApp::applyTopBarSettingsToOverlay(visual::TopBarOverlay& tb, const RECT& monRect, float dpiScale) {
    tb.updateMonitorMetrics(monRect, dpiScale);
    core::TopBarConfig tbCfg = tb.controller().config();
    tbCfg.displayMode = settings_.topBarMode;
    tbCfg.fullscreenImmersive = settings_.topBarFullscreenImmersive;
    tbCfg.showLunarCalendar = settings_.topBarShowLunarCalendar;
    tbCfg.showHolidays = settings_.topBarShowHolidays;
    tbCfg.iconOrder = settings_.topBarIconOrder;
    tbCfg.hiddenIcons = settings_.topBarHiddenIcons;
    tb.controller().setConfig(tbCfg,
        static_cast<float>(std::max<LONG>(640, monRect.right - monRect.left)),
        static_cast<float>(std::max<LONG>(480, monRect.bottom - monRect.top)),
        dpiScale);
    tb.setReserveWorkArea(!opts_.dryRun && shellChangesAllowed() && settings_.topBarReserveWorkArea);
    tb.refreshNow();
}

void StageDeckApp::syncSecondaryMonitorHosts() {
    if (!opts_.enableStrip || settings_.multiMonitorMode != config::MultiMonitorMode::PerMonitor) {
        stopSecondaryMonitorHosts();
        return;
    }
#ifdef STAGEDECK_TEST_HOOKS
    if (opts_.testDisableMouseHook) {
        stopSecondaryMonitorHosts();
        return;
    }
#endif
    const HMONITOR primaryMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    struct EnumCtx {
        HMONITOR primary = nullptr;
        std::vector<std::pair<HMONITOR, RECT>> secondaries;
    } ctx{ primaryMon, {} };

    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hMon, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<EnumCtx*>(lp);
        if (hMon != c->primary) {
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hMon, &mi)) {
                c->secondaries.emplace_back(hMon, mi.rcMonitor);
            }
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    bool sameMonitors = (ctx.secondaries.size() == secondaryHosts_.size());
    for (size_t i = 0; sameMonitors && i < ctx.secondaries.size(); ++i) {
        const auto& [hMon, rcMon] = ctx.secondaries[i];
        const auto& host = secondaryHosts_[i];
        if (!host || host->hMon != hMon || !EqualRect(&host->rcMonitor, &rcMon)) {
            sameMonitors = false;
        }
    }

    auto makeSecStripCfg = [&]() {
        core::StripControllerConfig scfg{};
        scfg.mode = opts_.stripAlwaysVisible ? core::StripDisplayMode::AlwaysVisible : settings_.stripMode;
        scfg.layout = settings_.toLayoutTokens();
        scfg.motion = settings_.toMotionTokens();
        scfg.reducedMotion = opts_.reducedMotion || settings_.resolveReducedMotion();
        return scfg;
    };

    if (sameMonitors) {
        const core::StripControllerConfig scfg = makeSecStripCfg();
        for (auto& host : secondaryHosts_) {
            if (host->stripOverlay) {
                host->stripOverlay->setControllerConfig(scfg);
                host->stripOverlay->setHoverShowTitle(settings_.hoverShowTitle);
                host->stripOverlay->syncFromModel(model_);
            }
            if (host->topBarOverlay) {
                const RECT mon = host->stripOverlay ? host->stripOverlay->monitorRect() : host->rcMonitor;
                const float dpi = host->stripOverlay ? host->stripOverlay->dpiScale() : host->dpiScale;
                applyTopBarSettingsToOverlay(*host->topBarOverlay, mon, dpi);
            }
        }
        return;
    }

    stopSecondaryMonitorHosts();
    for (const auto& [hMon, rcMon] : ctx.secondaries) {
        auto host = std::make_unique<SecondaryMonitorHost>();
        host->hMon = hMon;
        host->rcMonitor = rcMon;
        host->stripOverlay = std::make_unique<visual::StripOverlay>();
        host->stripOverlay->setTargetMonitor(hMon);

        if (!host->stripOverlay->start(makeSecStripCfg(), true, false)) continue;
        host->dpiScale = host->stripOverlay->dpiScale();

        host->stripOverlay->setHoverShowTitle(settings_.hoverShowTitle);
        host->stripOverlay->setCardClickCallback(
            [this](GroupId gid, int slotIdx, std::vector<visual::CardLayerGeometry> layers) {
                onCardClicked(gid, slotIdx, std::move(layers));
            });
        host->stripOverlay->setCardPullCallbacks(
            [this](GroupId gid, std::vector<visual::CardLayerGeometry> layers, int sx, int sy) {
                beginStripCardPull(gid, std::move(layers), sx, sy);
            },
            [this](int sx, int sy) {
                updateStripCardPullMove(sx, sy);
            },
            [this](int sx, int sy, bool cancelled) {
                endStripCardPull(sx, sy, cancelled);
            });
        host->stripOverlay->setCardContextMenuCallback(
            [this](GroupId gid, int sx, int sy) { onStripCardContextMenu(gid, sx, sy); });
        host->stripOverlay->syncFromModel(model_);

        host->topBarOverlay = std::make_unique<visual::TopBarOverlay>();
        if (host->topBarOverlay->start(rcMon, host->dpiScale, buildTopBarCallbacks(false), false)) {
            applyTopBarSettingsToOverlay(*host->topBarOverlay, rcMon, host->dpiScale);
            host->stripOverlay->setTopBarWindows(host->topBarOverlay->barHwnd(), host->topBarOverlay->popupHwnd());
        }
        secondaryHosts_.push_back(std::move(host));
    }
}

void StageDeckApp::restartWatchdogForHotkeyChange() {
    if (!opts_.enableWatchdog || opts_.dryRun || shuttingDown_ || sessionEnding_) return;
    if (phase_ != WatchdogPhase::Ready && phase_ != WatchdogPhase::Starting) return;
    SD_LOG_INFO("app", "Restarting watchdog to apply new rescue hotkey '%s'",
        wideToUtf8(opts_.hotkeySpecStr).c_str());
    // Gracefully retire current watchdog (stopEvent -> normal exit without rescuing) then respawn with new --hotkey.
    if (stopEvent_) SetEvent(stopEvent_);
    if (watchdogProcess_) {
        WaitForSingleObject(watchdogProcess_, 1200);
    }
    closeWatchdogHandles();
    if (stopEvent_) ResetEvent(stopEvent_);
    respawnTimes_.clear();
    startWatchdog();
}

void StageDeckApp::applyRuntimeSettings(const config::AppSettings& next, bool persistToDisk) {
    const bool prevAutoStart = settings_.autoStart;
    const bool prevOnlyShowList = settings_.onlyShowListDoNotHide;
    const std::wstring prevRescueHotkey = opts_.hotkeySpecStr;

    settings_ = next;
    settings_.clampAll();

    const bool autoStartChanged = persistToDisk && (settings_.autoStart != prevAutoStart);
    opts_.stripAlwaysVisible = (settings_.stripMode == core::StripDisplayMode::AlwaysVisible);
    if (!settings_.rescueHotkey.empty()) {
        unsigned int m = 0, vk = 0;
        if (config::parseSettingsHotkey(settings_.rescueHotkey, m, vk)) {
            opts_.hotkeySpecStr = settings_.rescueHotkey;
        }
    }

    const bool effReduced = opts_.reducedMotion || settings_.resolveReducedMotion();
    if (stripOverlay_) {
        core::StripControllerConfig scfg{};
        scfg.mode = settings_.stripMode;
        scfg.layout = settings_.toLayoutTokens();
        scfg.motion = settings_.toMotionTokens();
        scfg.reducedMotion = effReduced;
        stripOverlay_->setControllerConfig(scfg);
        stripOverlay_->setHoverShowTitle(settings_.hoverShowTitle);

        bool wantDeskClick = !opts_.dryRun && (settings_.clickDesktopToStow || settings_.desktopDrawerOnEmptyStage);
#ifdef STAGEDECK_TEST_HOOKS
        if (opts_.testDisableMouseHook) wantDeskClick = false;
#endif
        stripOverlay_->setCaptureDesktopClicks(wantDeskClick);

        core::FlightControllerConfig fcfg = flightController_.config();
        fcfg.layout = scfg.layout;
        fcfg.launchSpec = scfg.motion.launch;
        fcfg.speedMultiplier = scfg.motion.speedMultiplier;
        fcfg.reducedMotion = effReduced;
        flightController_.setConfig(fcfg);

        core::DragControllerConfig dcfg = dragController_.config();
        dcfg.layout = scfg.layout;
        dcfg.motion = scfg.motion;
        dcfg.reducedMotion = effReduced;
        dcfg.smoothGapInsert = settings_.smoothGapShiftAndInsertAtGap;
        dragController_.setConfig(dcfg);
    }

    if (topBarOverlay_) {
        const RECT mon = stripOverlay_ ? stripOverlay_->monitorRect() : RECT{ 0, 0, 1920, 1080 };
        applyTopBarSettingsToOverlay(*topBarOverlay_, mon, stripOverlay_ ? stripOverlay_->dpiScale() : 1.0f);
    }
    if (desktopDrawer_) {
        core::DrawerConfig dCfg = desktopDrawer_->controller().config();
        dCfg.autoShowOnEmptyStage = settings_.desktopDrawerOnEmptyStage;
        dCfg.reducedMotion = effReduced;
        dCfg.speedMultiplier = settings_.animationSpeed;
        desktopDrawer_->setConfig(dCfg);
        desktopDrawer_->setCustomItemOrder(settings_.desktopDrawerItemOrder);
        if (settings_.rightQuickDockEnabled) {
            desktopDrawer_->setExcludedDesktopNames({ settings_.rightQuickFolderName, L"隔空传送", L"微信" });
        } else {
            desktopDrawer_->setExcludedDesktopNames({});
        }
    }
    if (rightDock_) {
        core::RightDockConfig rCfg = rightDock_->controller().config();
        rCfg.enabled = settings_.rightQuickDockEnabled;
        rCfg.folderTitle = settings_.rightQuickFolderName;
        rCfg.reducedMotion = effReduced;
        rCfg.speedMultiplier = settings_.animationSpeed;
        rightDock_->setConfig(rCfg);
    }

    if (opts_.hotkeySpecStr != prevRescueHotkey && started_) {
        restartWatchdogForHotkeyChange();
    }
    registerToggleHotkey();
    tracker_.updateExcludedProcessesLive(buildEffectiveExcludedProcesses());

    if (!prevOnlyShowList && settings_.onlyShowListDoNotHide && !opts_.dryRun) {
        cancelActiveFlight("only-show-list enabled", 12);
        restoreEverything("only-show-list enabled");
    }

    if (settings_.enableStaging == stagingPaused() && !opts_.dryRun) {
        toggleStaging();
    }

    syncStripDesktopContext();
    applyDesktopIconsVisibility();
    syncSecondaryMonitorHosts();
    if (stripOverlay_) syncStrip();

    if (persistToDisk) {
        const std::wstring path = !opts_.settingsPath.empty()
            ? opts_.settingsPath
            : config::defaultSettingsFilePath();
        config::saveSettingsToFile(path, settings_);
        if (autoStartChanged) syncAutoStartShortcut(settings_.autoStart);
    }
}

void StageDeckApp::relaunchElevated() {
    if (opts_.dryRun || shuttingDown_ || win::WindowTracker::isCurrentProcessElevated()) return;
    wchar_t exeBuf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return;

    auto quoteArg = [](const std::wstring& s) -> std::wstring {
        if (s.find_first_of(L" \t\"") == std::wstring::npos) return s;
        return L"\"" + s + L"\"";
    };

    std::wstring args = L"--enable-hide";
    if (opts_.enableStrip) args += L" --strip";
    if (opts_.stripAlwaysVisible) args += L" --strip-mode always";
    if (opts_.reducedMotion) args += L" --reduced-motion";
    if (opts_.enableDesktopBlankStow) args += L" --enable-desktop-blank-stow";
    if (!opts_.settingsPath.empty()) args += L" --settings " + quoteArg(opts_.settingsPath);
    if (!opts_.instanceTag.empty()) args += L" --instance-tag " + quoteArg(opts_.instanceTag);
    if (!opts_.allowedProcessNames.empty()) {
        for (const auto& p : opts_.allowedProcessNames) {
            args += L" --allow-proc " + quoteArg(p);
        }
    } else {
        args += L" --allow-proc *";
    }
    for (const auto& ex : opts_.excludedProcesses) {
        args += L" --exclude-proc " + quoteArg(ex);
    }
    args += L" --wait-pid " + std::to_wstring(GetCurrentProcessId());

    const std::wstring workDir = std::filesystem::path(exeBuf).parent_path().wstring();
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.hwnd = hwnd_;
    sei.lpVerb = L"runas";
    sei.lpFile = exeBuf;
    sei.lpParameters = args.c_str();
    sei.lpDirectory = workDir.c_str();
    sei.nShow = SW_SHOWNORMAL;

    if (ShellExecuteExW(&sei)) {
        if (sei.hProcess) CloseHandle(sei.hProcess);
        SD_LOG_INFO("app", "Elevated StageDeck relaunch approved; closing current instance cleanly");
        PostMessageW(hwnd_, WM_CLOSE, 0, 0);
    } else {
        SD_LOG_WARN("app", "Elevated relaunch cancelled or failed err=%lu", GetLastError());
    }
}

void StageDeckApp::maybeNotifyElevatedWindowBlocked(HWND hw, DWORD fallbackPid) {
    if (opts_.dryRun || shuttingDown_ || win::WindowTracker::isCurrentProcessElevated()) return;
    DWORD pid = fallbackPid;
    if (hw && IsWindow(hw)) {
        const WindowId wid = static_cast<WindowId>(reinterpret_cast<uintptr_t>(hw));
        if (model_.findWindow(wid)) return;
        GetWindowThreadProcessId(hw, &pid);
    }
    if (pid == 0 || pid == GetCurrentProcessId()) return;
    if (elevatedHintedPids_.contains(pid)) return;
    if (!win::WindowTracker::isProcessElevated(pid)) return;
    elevatedHintedPids_.insert(pid);
    if (elevatedHintedPids_.size() > 64) elevatedHintedPids_.clear();
    notifyUser(L"该窗口以管理员权限运行（如游戏启动器），右键托盘点击「以管理员身份重启」即可收纳到左侧栏");
}

void StageDeckApp::openSettingsDialog() {
    if (!settingsWindow_) {
        settingsWindow_ = std::make_unique<visual::SettingsWindow>();
    }
    visual::SettingsCallbacks cb{};
    cb.onApplySettings = [this](const config::AppSettings& next) {
        applyRuntimeSettings(next, true);
    };
    cb.queryRunningProcesses = [this]() -> std::vector<std::wstring> {
        std::vector<std::wstring> out;
        auto appendFromHwnd = [&out](HWND hw) {
            if (!hw || !IsWindow(hw)) return;
            DWORD pid = 0;
            GetWindowThreadProcessId(hw, &pid);
            if (pid == 0) return;
            if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                wchar_t buf[MAX_PATH]{};
                DWORD len = MAX_PATH;
                if (QueryFullProcessImageNameW(hp, 0, buf, &len) && len > 0) {
                    std::wstring fn = std::filesystem::path(buf).filename().wstring();
                    for (wchar_t& c : fn) {
                        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + 32);
                    }
                    if (!fn.empty() && std::find(out.begin(), out.end(), fn) == out.end()) {
                        out.push_back(std::move(fn));
                    }
                }
                CloseHandle(hp);
            }
        };
        if (const auto gid = model_.stage().groupId) {
            if (const Group* grp = model_.findGroup(*gid)) {
                for (WindowId wid : grp->windows) appendFromHwnd(toHwnd(wid));
            }
        }
        for (WindowId wid : model_.allWindowIds()) appendFromHwnd(toHwnd(wid));
        return out;
    };
    settingsWindow_->show(settings_, std::move(cb));
}

bool StageDeckApp::dryRunLeftoverCheck() {
    const win::JournalReadResult r = win::JournalStore(opts_.journalPath).read();
    const bool clean = r.status == win::JournalStatus::NotFound || (r.isIntact() && r.entries.empty());
    if (clean) return true;
    SD_LOG_WARN("app", "dry-run: leftover recovery journal (status=%d entries=%zu); nothing was modified",
        static_cast<int>(r.status), r.entries.size());
    printNotice("dry-run: 发现上次残留的恢复日志（或日志损坏/读取失败），未改动任何窗口。请用 --recover 恢复。");
    return false;
}

void StageDeckApp::signalReadyEvent() {
    if (opts_.readyEventName.empty()) return;
    HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, opts_.readyEventName.c_str());
    if (!h) {
        SD_LOG_WARN("app", "The ready event could not be opened err=%lu", GetLastError());
        return;
    }
    SetEvent(h);
    CloseHandle(h);
}

int StageDeckApp::startUp() {
    loadAndApplyStartupSettings();
    win::WindowTrackerConfig tcfg{};
    int refused = kExitHideRefused;
    if (!checkHideAuthorization(tcfg, refused)) return refused;

    if (opts_.waitForExitPid != 0 && opts_.waitForExitPid != GetCurrentProcessId()) {
        if (HANDLE prevProc = OpenProcess(SYNCHRONIZE, FALSE, opts_.waitForExitPid)) {
            WaitForSingleObject(prevProc, 6000);
            CloseHandle(prevProc);
        }
    }

    bool alreadyRunning = false;
    if (!win::acquireSessionMutex(L"Main", opts_.instanceTag, singleInstanceMutex_, alreadyRunning)) {
        SD_LOG_ERROR("app", "Failed to create single-instance mutex err=%lu", GetLastError());
        return kExitInternal;
    }
    if (alreadyRunning) {
        SD_LOG_WARN("app", "Another StageDeck instance is already running in this user session.");
        return kExitAlreadyRunning;
    }

    // Configured before anything can call restoreAll(), which would otherwise fall back to the default journal.
    win::WindowMoverConfig mcfg{};
    mcfg.dryRun = opts_.dryRun;
    mcfg.journalPath = opts_.journalPath;
    mcfg.canHide = [this]() { return canHide(); };
#ifdef STAGEDECK_TEST_HOOKS
    mcfg.testShiftAfterStylePx = opts_.testShiftAfterStylePx;
#endif
    mover_.setConfig(mcfg);

    // Created before the recovery and not reset afterwards: a rescue requested meanwhile is then still seen.
    rescueEventName_ = win::buildSessionObjectName(L"Rescue", opts_.instanceTag);
    rescueEvent_ = CreateEventW(nullptr, TRUE, FALSE, rescueEventName_.c_str());
    if (!rescueEvent_) {
        SD_LOG_ERROR("app", "Failed to create the rescue event err=%lu", GetLastError());
        return kExitInternal;
    }
    ResetEvent(rescueEvent_);

    if (opts_.dryRun) {
        if (!dryRunLeftoverCheck()) return kExitDryRunLeftover;
    } else {
        tryStartupRecovery();
    }
#ifdef STAGEDECK_TEST_HOOKS
    // Only now: the startup recovery above must not trip a mid_restore injection.
    if (opts_.crashPoint != win::CrashInjectionPoint::None) {
        mover_.setCrashInjection(opts_.crashPoint, [](win::CrashInjectionPoint pt) {
            SD_LOG_WARN("app", "Fault injection triggered at point=%d; terminating process!", static_cast<int>(pt));
            TerminateProcess(GetCurrentProcess(), 99);
        });
    }
#endif

    const DWORD selfPid = GetCurrentProcessId();
    win::getProcessCreationTime64(selfPid, selfStart_);
    stopEventName_ = win::buildProcessObjectName(L"WatchdogStop", opts_.instanceTag, selfPid, selfStart_);
    readyEventNameInternal_ = win::buildProcessObjectName(L"WatchdogReady", opts_.instanceTag, selfPid, selfStart_);
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, stopEventName_.c_str());
    watchdogReadyEvent_ = CreateEventW(nullptr, TRUE, FALSE, readyEventNameInternal_.c_str());
    if (!stopEvent_ || !watchdogReadyEvent_) {
        SD_LOG_ERROR("app", "Failed to create kernel sync events err=%lu", GetLastError());
        return kExitInternal;
    }
    // CreateEvent may hand back an existing object that somebody already signaled.
    ResetEvent(stopEvent_);
    ResetEvent(watchdogReadyEvent_);

    msgTaskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");
    g_shutdownDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_shutdownDone || !createMainWindow()) {
        SD_LOG_ERROR("app", "Failed to create main window err=%lu", GetLastError());
        return kExitInternal;
    }
    g_ctrlHwnd.store(hwnd_);
    SetConsoleCtrlHandler(&consoleCtrlHandler, TRUE);
    installTrayIcon();

    tracker_.setConfig(tcfg);
    if (!tracker_.start([this](const win::TrackerEvent& ev) { onTrackerEvent(ev); })) {
        SD_LOG_ERROR("app", "WindowTracker failed to start");
        return kExitTrackerFailed;
    }
    SD_LOG_INFO("app", "StageDeck started (dryRun=%s strip=%s tracked=%zu)",
        opts_.dryRun ? "TRUE" : "FALSE", opts_.enableStrip ? "TRUE" : "FALSE", tracker_.trackedCount());
    if (opts_.enableStrip) {
        stripOverlay_ = std::make_unique<visual::StripOverlay>();
        core::StripControllerConfig scfg{};
        scfg.mode = opts_.stripAlwaysVisible
            ? core::StripDisplayMode::AlwaysVisible
            : settings_.stripMode;
        scfg.layout = settings_.toLayoutTokens();
        scfg.motion = settings_.toMotionTokens();
        scfg.reducedMotion = opts_.reducedMotion || settings_.resolveReducedMotion();
#ifdef STAGEDECK_TEST_HOOKS
        const bool explicitTestCurveOverride = opts_.testDurationScale != 1.0f ||
            opts_.testLinearCurves || opts_.testFlightLinear ||
            opts_.testFlightDurationScale != 1.0f || opts_.testDisableMouseHook;
        if (explicitTestCurveOverride) {
            scfg.reducedMotion = opts_.reducedMotion;
        }
        if (opts_.testDurationScale != 1.0f) {
            const float s = opts_.testDurationScale;
            scfg.motion.slideIn.durationMs *= s;
            scfg.motion.tilt.durationMs *= s;
            scfg.motion.slideOut.durationMs *= s;
            scfg.motion.hover.durationMs *= s;
            scfg.motion.scroll.durationMs *= s;
        }
        if (opts_.testLinearCurves) {
            auto makeLin = [](float dur) {
                return motion::MotionSpec{ dur, { 0.0f, 0.0f, 1.0f, 1.0f }, false, 1.0f };
            };
            scfg.motion.slideIn = makeLin(scfg.motion.slideIn.durationMs);
            scfg.motion.tilt = makeLin(scfg.motion.tilt.durationMs);
            scfg.motion.slideOut = makeLin(scfg.motion.slideOut.durationMs);
            scfg.motion.hover = makeLin(scfg.motion.hover.durationMs);
            scfg.motion.scroll = makeLin(scfg.motion.scroll.durationMs);
        }
        if (opts_.testTiltAngleDeg >= 0.0f) {
            scfg.layout.tiltAngleDeg = opts_.testTiltAngleDeg;
        }
        if (stripOverlay_->start(scfg, !opts_.testDisableMouseHook, opts_.testAllowOverlayCapture)) {
#else
        if (stripOverlay_->start(scfg, true)) {
#endif
            core::FlightControllerConfig fcfg{};
            fcfg.layout = scfg.layout;
            fcfg.launchSpec = scfg.motion.launch;
            fcfg.speedMultiplier = scfg.motion.speedMultiplier;
            fcfg.reducedMotion = scfg.reducedMotion;
#ifdef STAGEDECK_TEST_HOOKS
            fcfg.faults.linearCurve = opts_.testFlightLinear;
            fcfg.faults.durationScale = opts_.testFlightDurationScale;
            fcfg.faults.delayOutgoingOneFrame = opts_.testFlightDelayOutgoing;
            fcfg.faults.dropVelocityOnRetarget = opts_.testFlightDropVelocity;
            fcfg.faults.keepShadowAtT1 = opts_.testFlightKeepShadow;
            fcfg.faults.earlyDropBeforeTwoFlushes = opts_.testFlightEarlyDrop;
            fcfg.faults.landingOffsetPx = opts_.testFlightOffsetPx;
            fcfg.faults.doubleBlendTranslucentAtT1 = opts_.testFlightDoubleBlend;
            testMidFlightCrashArmed_ = (opts_.testFlightCrashPoint == 1);
            testAfterRestoreCrashArmed_ = (opts_.testFlightCrashPoint == 2);
#endif
            flightController_.setConfig(fcfg);
            cachedMonitors_ = win::safe::enumerateMonitors();
            core::DragControllerConfig dcfg{};
            dcfg.layout = scfg.layout;
            dcfg.motion = scfg.motion;
            dcfg.dpiScale = stripOverlay_->dpiScale();
            dcfg.screenWidthPx = static_cast<int>(std::max<LONG>(1,
                stripOverlay_->monitorRect().right - stripOverlay_->monitorRect().left));
            dcfg.screenHeightPx = static_cast<int>(std::max<LONG>(1,
                stripOverlay_->monitorRect().bottom - stripOverlay_->monitorRect().top));
            dcfg.reducedMotion = scfg.reducedMotion;
            dcfg.smoothGapInsert = settings_.smoothGapShiftAndInsertAtGap;
            dragController_.setConfig(dcfg);
            if (!moveSizeHook_) {
                g_moveSizeObserver = this;
                moveSizeHook_ = SetWinEventHook(
                    EVENT_SYSTEM_MOVESIZESTART, EVENT_SYSTEM_MOVESIZEEND,
                    nullptr, moveSizeEventProc, 0, 0,
                    WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
            }
            flightOverlay_ = std::make_unique<visual::FlightOverlay>();
            bool allowFlightCapture = false;
#ifdef STAGEDECK_TEST_HOOKS
            allowFlightCapture = opts_.testAllowOverlayCapture;
#endif
            if (!flightOverlay_->start(stripOverlay_->d3dDevice(), stripOverlay_->captureService(),
                    stripOverlay_->monitorRect(), stripOverlay_->dpiScale(), allowFlightCapture)) {
                SD_LOG_ERROR("app", "Flight overlay failed to start");
                flightOverlay_.reset();
                stripOverlay_->stop();
                stripOverlay_.reset();
                return kExitInternal;
            }
            stripOverlay_->setAnimTickCallback([this](double nowMs, uint64_t dwmFlush) {
                onFlightTick(nowMs, dwmFlush);
            });
            stripOverlay_->setCaptureDirtyCallback([this]() {
                onFlightCaptureDirty();
            });
            stripOverlay_->setCardClickCallback(
                [this](GroupId gid, int slotIdx, std::vector<visual::CardLayerGeometry> layers) {
                    onCardClicked(gid, slotIdx, std::move(layers));
                });
            stripOverlay_->setCardPullCallbacks(
                [this](GroupId gid, std::vector<visual::CardLayerGeometry> layers, int sx, int sy) {
                    beginStripCardPull(gid, std::move(layers), sx, sy);
                },
                [this](int sx, int sy) {
                    updateStripCardPullMove(sx, sy);
                },
                [this](int sx, int sy, bool cancelled) {
                    endStripCardPull(sx, sy, cancelled);
                });
            stripOverlay_->setDesktopClickCallback([this](int sx, int sy) {
                onDesktopBlankClicked(sx, sy);
            });
            stripOverlay_->setCardContextMenuCallback([this](GroupId gid, int sx, int sy) {
                onStripCardContextMenu(gid, sx, sy);
            });
            stripOverlay_->setHoverChangedCallback([this](GroupId) {
                if (!flightController_.active() && !dragController_.active() && settings_.hoverFullscreenPreview) {
                    syncFlightOverlayAndCaptures();
                }
            });
            stripOverlay_->setScrollChangedCallback([this](int newScroll) {
                model_.setScrollIndex(newScroll);
            });
            stripOverlay_->setDeviceRecoveredCallback([this](ID3D11Device* newDev, visual::CaptureService* newCaps) {
                if (flightOverlay_ && newDev && newCaps) {
                    flightOverlay_->rebindDevice(newDev, newCaps);
                }
                for (auto& host : secondaryHosts_) {
                    if (host && host->stripOverlay && host->stripOverlay->isDeviceLost()) {
                        host->stripOverlay->recoverFromDeviceLost();
                    }
                }
            });
            stripOverlay_->setHoverShowTitle(settings_.hoverShowTitle);
            bool wantDesktopHook = !opts_.dryRun &&
                (settings_.clickDesktopToStow || opts_.enableDesktopBlankStow || settings_.desktopDrawerOnEmptyStage);
#ifdef STAGEDECK_TEST_HOOKS
            if (opts_.testDisableMouseHook) wantDesktopHook = false;
#endif
            stripOverlay_->setCaptureDesktopClicks(wantDesktopHook);
            registerToggleHotkey();
            topBarOverlay_ = std::make_unique<visual::TopBarOverlay>();
            topBarOverlay_->start(stripOverlay_->monitorRect(), stripOverlay_->dpiScale(),
                buildTopBarCallbacks(), allowFlightCapture);
#ifdef STAGEDECK_TEST_HOOKS
            if (opts_.testDisableMouseHook) {
                topBarOverlay_->setTestIsolateExternalActions(true);
            }
#endif
            applyTopBarSettingsToOverlay(*topBarOverlay_, stripOverlay_->monitorRect(), stripOverlay_->dpiScale());
            stripOverlay_->setTopBarWindows(topBarOverlay_->barHwnd(), topBarOverlay_->popupHwnd());

            bool allowDrawerStart = !opts_.dryRun && shellChangesAllowed();
#ifdef STAGEDECK_TEST_HOOKS
            if (opts_.testDisableMouseHook) allowDrawerStart = false;
#endif
            if (allowDrawerStart) {
                desktopDrawer_ = std::make_unique<visual::DesktopDrawerOverlay>();
                RECT ddMon = stripOverlay_->monitorRect();
                RECT ddWa = ddMon;
                MONITORINFO mi{ sizeof(mi) };
                if (HMONITOR hm = MonitorFromRect(&ddMon, MONITOR_DEFAULTTONEAREST); hm && GetMonitorInfoW(hm, &mi)) {
                    ddWa = mi.rcWork;
                }
                visual::DesktopDrawerCallbacks ddCb{};
                ddCb.onItemOpened = [this](const core::DesktopDrawerItem&) {
                    syncDesktopDrawerVisibility();
                };
                ddCb.onOrderChanged = [this](const std::vector<std::wstring>& order) {
                    persistDesktopDrawerItemOrder(order);
                };
                if (desktopDrawer_->start(ddMon, ddWa, stripOverlay_->dpiScale(), std::move(ddCb), allowFlightCapture)) {
                    core::DrawerConfig dCfg = desktopDrawer_->controller().config();
                    dCfg.autoShowOnEmptyStage = settings_.desktopDrawerOnEmptyStage;
                    dCfg.reducedMotion = scfg.reducedMotion;
                    dCfg.speedMultiplier = scfg.motion.speedMultiplier;
                    desktopDrawer_->setConfig(dCfg);
                    desktopDrawer_->setCustomItemOrder(settings_.desktopDrawerItemOrder);
                    if (settings_.rightQuickDockEnabled) {
                        desktopDrawer_->setExcludedDesktopNames({ settings_.rightQuickFolderName, L"隔空传送", L"微信" });
                    }
                    desktopDrawer_->setDarkWallpaperTheme(!topBarOverlay_->controller().useDarkForeground());
                } else {
                    desktopDrawer_.reset();
                }

                rightDock_ = std::make_unique<visual::RightDockOverlay>();
                visual::RightDockCallbacks rdCb{};
                rdCb.onExpandedStateChanged = [this]() {
                    syncDesktopDrawerVisibility();
                };
                rdCb.onActivateShortcut = [this](const core::RightPinnedShortcut& sc) {
                    activateOrLaunchRightShortcut(sc);
                };
                rdCb.onPinnedShortcutsChanged = [this](const std::vector<core::RightPinnedShortcut>& list) {
                    persistRightPinnedShortcuts(list);
                };
                if (rightDock_->start(ddMon, ddWa, stripOverlay_->dpiScale(), std::move(rdCb), allowFlightCapture)) {
                    core::RightDockConfig rCfg = rightDock_->controller().config();
                    rCfg.enabled = settings_.rightQuickDockEnabled;
                    rCfg.folderTitle = settings_.rightQuickFolderName;
                    rCfg.reducedMotion = scfg.reducedMotion;
                    rCfg.speedMultiplier = scfg.motion.speedMultiplier;
                    rightDock_->setConfig(rCfg);
                    rightDock_->setPinnedShortcuts(settings_.rightPinnedShortcuts);
                    rightDock_->setDarkWallpaperTheme(!topBarOverlay_->controller().useDarkForeground());
                } else {
                    rightDock_.reset();
                }
            }
            syncStrip();
        } else {
            SD_LOG_ERROR("app", "Strip overlay failed to start");
            stripOverlay_.reset();
            return kExitInternal;
        }
    }
    refreshStowedMarks();
    if (startupRecoveryBlock_ != win::StartupRecoveryBlock::None) scheduleRestoreRetry();

    if (opts_.enableWatchdog) {
        startWatchdog();
        if (!waitForWatchdog(true)) {
            if (!opts_.dryRun) return kExitWatchdogNotReady;
            SD_LOG_WARN("app", "dry-run continues without a ready watchdog");
        }
    }

    seedStartupSnapshots();
    hideWindows(hideAllMode());
    syncStripDesktopContext();
    applyDesktopIconsVisibility();
    syncSecondaryMonitorHosts();
    if (stripOverlay_) {
        syncStrip();
        stripOverlay_->forceRedrawNow();
    }
    started_ = true;
    signalReadyEvent();

#ifdef STAGEDECK_TEST_HOOKS
    if (opts_.testHangAfterHideMs > 0) {
        SD_LOG_WARN("app", "Simulating frozen UI thread for %d ms (test mode)", opts_.testHangAfterHideMs);
        Sleep(static_cast<DWORD>(opts_.testHangAfterHideMs));
    }
#endif

    if (opts_.runDurationMs > 0) runDeadline_ = GetTickCount64() + static_cast<ULONGLONG>(opts_.runDurationMs);
    return kExitOk;
}

void StageDeckApp::serviceRescueEvent() {
    if (!rescuePending()) return;
    SD_LOG_INFO("app", "Rescue event signaled externally; restoring and disabling staging.");
    onRescueTriggered(win::RescueTriggerSource::GlobalHotkey);
    ResetEvent(rescueEvent_);
}

// Everything the main loop waits for, also reachable from the tray menu's modal loop.
void StageDeckApp::serviceKernelObjects() {
    if (shuttingDown_) return;
    servicePendingHandoff();
    serviceRescueEvent();
    stepWatchdog();
    drainTracker();
    if (runDeadline_ != 0 && GetTickCount64() >= runDeadline_) {
        runDeadline_ = 0;
        PostMessageW(hwnd_, WM_CLOSE, 0, 0);
    }
}

void StageDeckApp::messageLoop() {
    while (hwnd_) {
        HANDLE hs[4]{};
        DWORD n = 0;
        hs[n++] = rescueEvent_;
        if (watchdogProcess_) hs[n++] = watchdogProcess_;
        if (phase_ == WatchdogPhase::Starting) hs[n++] = watchdogReadyEvent_;
        if (tracker_.pendingEvent()) hs[n++] = tracker_.pendingEvent();

        DWORD timeout = std::min(watchdogWaitMs(), pendingHandoffWaitMs());
        if (runDeadline_ != 0) {
            const ULONGLONG now = GetTickCount64();
            const DWORD left = now >= runDeadline_ ? 0 : static_cast<DWORD>(runDeadline_ - now);
            timeout = std::min(timeout, left);
        }

        const DWORD res = MsgWaitForMultipleObjectsEx(n, hs, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (res == WAIT_FAILED) {
            SD_LOG_ERROR("app", "MsgWaitForMultipleObjectsEx failed err=%lu", GetLastError());
            exitCode_ = kExitInternal;
            return;
        }
        // Before the queue, so that a pending hide request cannot get in front of a rescue.
        serviceRescueEvent();
        const bool perf = perfdiag::enabled();
        MSG msg{};
        double perfT0 = perf ? perfdiag::nowMs() : 0.0;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (perf) {
                // PeekMessage also runs sent messages and WinEvent/hook callbacks; time those separately.
                const double t = perfdiag::nowMs();
                if (t - perfT0 > 8.0) perfdiag::logLine("SLOW peek/sent/hooks %.1fms", t - perfT0);
                perfT0 = t;
            }
            if (msg.message == WM_QUIT) return;
            if (pendingHandoff_.active() &&
                (msg.message == kMsgPendingForeground || pendingForegroundCount_ > 0 || pendingForegroundOverflow_)) {
                servicePendingHandoff();
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (pendingHandoff_.active()) {
                servicePendingHandoff();
            }
            if (perf) {
                const double t = perfdiag::nowMs();
                if (t - perfT0 > 8.0) {
                    wchar_t cls[64]{};
                    if (msg.hwnd) GetClassNameW(msg.hwnd, cls, 64);
                    perfdiag::logLine("SLOW dispatch %.1fms msg=0x%04X wp=%llu class=%ls", t - perfT0, msg.message,
                        static_cast<unsigned long long>(msg.wParam), cls);
                }
                perfT0 = t;
            }
        }
        if (perf) {
            const double t = perfdiag::nowMs();
            if (t - perfT0 > 8.0) perfdiag::logLine("SLOW final peek %.1fms", t - perfT0);
        }
        const double perfK = perf ? perfdiag::nowMs() : 0.0;
        serviceKernelObjects();
        if (perf) {
            const double t = perfdiag::nowMs();
            if (t - perfK > 8.0) perfdiag::logLine("SLOW serviceKernelObjects %.1fms", t - perfK);
        }
    }
}

int StageDeckApp::run() {
    const bool echoConsole = (GetConsoleWindow() != nullptr);
    Logger::instance().init(opts_.logPath, echoConsole, LogLevel::Info);
    SetUnhandledExceptionFilter(&fatalExceptionFilter);

    if (opts_.rescueOnly) {
        const int code = runRescueOnly();
        Logger::instance().shutdown();
        return code;
    }

    const int startCode = startUp();
    if (startCode == kExitOk) {
        messageLoop();
    } else {
        exitCode_ = startCode;
    }

    // Only reached un-shut-down on a failed start or a broken wait; normal exits finish in WM_CLOSE / WM_ENDSESSION.
    if (hwnd_) {
        finishShutdown(false);
        DestroyWindow(hwnd_);
    }
    SetConsoleCtrlHandler(&consoleCtrlHandler, FALSE);
    if (g_shutdownDone) SetEvent(g_shutdownDone);
    Logger::instance().shutdown();
    return exitCode_;
}

// ---------------------------------------------------------------------------------------------------------------------
// Phase 4 flight & same-frame handoff
// ---------------------------------------------------------------------------------------------------------------------

void StageDeckApp::refreshCachedVisualInfo(HWND hw, const WindowItem* item) {
    if (!hw || !IsWindow(hw)) return;
    CachedVisualInfo info = cachedVisualInfo_[hw];

    const bool hidden = mover_.isHidden(hw);
    if (item) {
        info.isUlw = item->flags.isUlw;
        if (info.extRect.width() <= 0 || info.extRect.height() <= 0) {
            info.extRect = RectF{
                static_cast<float>(item->originalRect.left),
                static_cast<float>(item->originalRect.top),
                static_cast<float>(item->originalRect.right),
                static_cast<float>(item->originalRect.bottom),
            };
        }
    }

    if (!hidden && IsWindowVisible(hw) && !IsIconic(hw)) {
        info.isMaximized = (IsZoomed(hw) != FALSE);
        RECT wr{};
        RECT ext{};
        const bool gotExt = SUCCEEDED(DwmGetWindowAttribute(hw, DWMWA_EXTENDED_FRAME_BOUNDS, &ext, sizeof(ext))) &&
            ext.right > ext.left && ext.bottom > ext.top;
        if (gotExt) {
            info.extRect = RectF{
                static_cast<float>(ext.left),
                static_cast<float>(ext.top),
                static_cast<float>(ext.right),
                static_cast<float>(ext.bottom),
            };
        } else if (GetWindowRect(hw, &wr) && wr.right > wr.left && wr.bottom > wr.top) {
            info.extRect = RectF{
                static_cast<float>(wr.left),
                static_cast<float>(wr.top),
                static_cast<float>(wr.right),
                static_cast<float>(wr.bottom),
            };
        }

        const LONG_PTR style = GetWindowLongPtrW(hw, GWL_STYLE);
        const LONG_PTR ex = GetWindowLongPtrW(hw, GWL_EXSTYLE);
        COLORREF key = 0;
        BYTE alpha = 255;
        DWORD lwaFlags = 0;
        const bool isLayered = (ex & WS_EX_LAYERED) != 0;
        const bool gotLwa = isLayered && GetLayeredWindowAttributes(hw, &key, &alpha, &lwaFlags) && lwaFlags != 0;
        info.isUlw = (isLayered && !gotLwa) || (item && item->flags.isUlw);
        info.hasLwa = gotLwa;
        info.lwaAlpha = (gotLwa && (lwaFlags & LWA_ALPHA)) ? alpha : 255;
        info.hasColorKey = gotLwa && ((lwaFlags & LWA_COLORKEY) != 0);
        info.colorKeyRgb = static_cast<uint32_t>(key);

        const float dpi = stripOverlay_ ? stripOverlay_->dpiScale() : 1.5f;
        DWM_WINDOW_CORNER_PREFERENCE pref = DWMWCP_DEFAULT;
        const bool gotPref = SUCCEEDED(DwmGetWindowAttribute(hw, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref)));
        if (info.isMaximized || info.isUlw) {
            info.cornerRadius = 0.0f;
        } else if (gotPref && pref == DWMWCP_DONOTROUND) {
            info.cornerRadius = 0.0f;
        } else if (gotPref && pref == DWMWCP_ROUNDSMALL) {
            info.cornerRadius = 4.0f * dpi;
        } else if ((gotPref && pref == DWMWCP_ROUND) || (style & (WS_CAPTION | WS_THICKFRAME)) != 0) {
            info.cornerRadius = 8.0f * dpi;
        } else {
            info.cornerRadius = 0.0f;
        }
        const bool translucent = info.isUlw || info.hasColorKey || (info.lwaAlpha < 255);
        info.hasDwmShadow = !info.isMaximized && !translucent && ((style & (WS_CAPTION | WS_THICKFRAME)) != 0);
    }

    cachedVisualInfo_[hw] = info;
}

StageDeckApp::CachedVisualInfo StageDeckApp::resolveVisualInfo(HWND hw, bool allowRefresh) const {
    CachedVisualInfo info{};
    if (const auto it = cachedVisualInfo_.find(hw); it != cachedVisualInfo_.end()) {
        info = it->second;
    }
    if (const win::WindowJournalEntry* entry = mover_.findHidden(hw)) {
        info.isMaximized = (entry->placement.showCmd == SW_SHOWMAXIMIZED);
        info.isUlw = entry->isUlw();
        info.hasLwa = entry->hasLwa != 0;
        info.lwaAlpha = (info.hasLwa && (entry->lwaFlags & LWA_ALPHA)) ? static_cast<uint8_t>(entry->lwaAlpha) : 255;
        info.hasColorKey = info.hasLwa && ((entry->lwaFlags & LWA_COLORKEY) != 0);
        info.colorKeyRgb = static_cast<uint32_t>(entry->lwaColorKey);
        if (info.isUlw) {
            info.extRect = RectF{
                static_cast<float>(entry->origRect.left),
                static_cast<float>(entry->origRect.top),
                static_cast<float>(entry->origRect.right),
                static_cast<float>(entry->origRect.bottom),
            };
            info.cornerRadius = 0.0f;
            info.hasDwmShadow = false;
        } else if (info.extRect.width() <= 0 || info.extRect.height() <= 0) {
            RECT ext{};
            // Hidden windows may be parked off-screen: live DWM bounds are only trustworthy if we did not move it.
            const bool parkedMoved = entry->hiddenRect.left != entry->origRect.left ||
                entry->hiddenRect.top != entry->origRect.top;
            if (!parkedMoved &&
                SUCCEEDED(DwmGetWindowAttribute(hw, DWMWA_EXTENDED_FRAME_BOUNDS, &ext, sizeof(ext))) &&
                ext.right > ext.left && ext.bottom > ext.top) {
                info.extRect = RectF{
                    static_cast<float>(ext.left),
                    static_cast<float>(ext.top),
                    static_cast<float>(ext.right),
                    static_cast<float>(ext.bottom),
                };
            } else {
                info.extRect = RectF{
                    static_cast<float>(entry->origRect.left),
                    static_cast<float>(entry->origRect.top),
                    static_cast<float>(entry->origRect.right),
                    static_cast<float>(entry->origRect.bottom),
                };
            }
        }
        if (info.isMaximized || info.isUlw || info.hasColorKey || info.lwaAlpha < 255) {
            if (info.isMaximized || info.isUlw) info.cornerRadius = 0.0f;
            info.hasDwmShadow = false;
        }
    } else if (allowRefresh) {
        if (const WindowItem* item = model_.findWindow(static_cast<WindowId>(reinterpret_cast<uintptr_t>(hw)))) {
            const_cast<StageDeckApp*>(this)->refreshCachedVisualInfo(hw, item);
            if (const auto it2 = cachedVisualInfo_.find(hw); it2 != cachedVisualInfo_.end()) {
                info = it2->second;
            }
        }
    }
    return info;
}

void StageDeckApp::resolveFlightTranslucentParams(
    const CachedVisualInfo& vis,
    const visual::CaptureService* captures,
    HWND hw,
    float& outContentOpacity,
    bool& outEffColorKey) noexcept {
    outContentOpacity = 1.0f;
    outEffColorKey = false;
    if (vis.isUlw || !captures) return;
    const bool translucent = vis.hasColorKey || (vis.lwaAlpha < 255);
    if (!translucent) return;
    const auto stats = captures->frameStats(hw);
    const bool alphaBaked = (vis.lwaAlpha >= 255) || (stats.hasFrame && stats.maxAlpha <= vis.lwaAlpha + 4);
    const bool keyBaked = !vis.hasColorKey || (stats.hasFrame && stats.hasTransparent);
    if (!alphaBaked) {
        outContentOpacity = static_cast<float>(vis.lwaAlpha) / 255.0f;
    }
    if (!keyBaked) {
        outEffColorKey = true;
    }
}

RectF StageDeckApp::visibleExtRectForWindow(HWND hw, const CachedVisualInfo& info) const {
    // A window we hid may be parked off-screen (past the virtual-screen right edge) or docked at y=0, so its live
    // DWM bounds are NOT where it will reappear. Always use the cached/original rect for any window we hold hidden;
    // otherwise flights start from / land at the parked spot (window flies off to the right, then pops in).
    const bool hiddenByUs = mover_.isHidden(hw);
    if (hiddenByUs || IsIconic(hw)) {
        if (info.extRect.width() > 0 && info.extRect.height() > 0) {
            return info.extRect;
        }
        if (hiddenByUs) {
            if (const win::WindowJournalEntry* entry = mover_.findHidden(hw);
                entry && entry->origRect.right > entry->origRect.left && entry->origRect.bottom > entry->origRect.top) {
                return RectF{
                    static_cast<float>(entry->origRect.left),
                    static_cast<float>(entry->origRect.top),
                    static_cast<float>(entry->origRect.right),
                    static_cast<float>(entry->origRect.bottom),
                };
            }
        }
        WINDOWPLACEMENT wp{};
        wp.length = sizeof(wp);
        if (GetWindowPlacement(hw, &wp) &&
            wp.rcNormalPosition.right > wp.rcNormalPosition.left &&
            wp.rcNormalPosition.bottom > wp.rcNormalPosition.top) {
            return RectF{
                static_cast<float>(wp.rcNormalPosition.left),
                static_cast<float>(wp.rcNormalPosition.top),
                static_cast<float>(wp.rcNormalPosition.right),
                static_cast<float>(wp.rcNormalPosition.bottom),
            };
        }
        return RectF{ 0.0f, 0.0f, 400.0f, 300.0f };
    }
    RECT ext{};
    if (!info.isUlw &&
        SUCCEEDED(DwmGetWindowAttribute(hw, DWMWA_EXTENDED_FRAME_BOUNDS, &ext, sizeof(ext))) &&
        ext.right > ext.left && ext.bottom > ext.top) {
        return RectF{
            static_cast<float>(ext.left),
            static_cast<float>(ext.top),
            static_cast<float>(ext.right),
            static_cast<float>(ext.bottom),
        };
    }
    if (info.extRect.width() > 0 && info.extRect.height() > 0) {
        return info.extRect;
    }
    RECT wr{};
    if (GetWindowRect(hw, &wr) && wr.right > wr.left && wr.bottom > wr.top) {
        return RectF{
            static_cast<float>(wr.left),
            static_cast<float>(wr.top),
            static_cast<float>(wr.right),
            static_cast<float>(wr.bottom),
        };
    }
    return RectF{ 0.0f, 0.0f, 400.0f, 300.0f };
}

void StageDeckApp::seedStartupSnapshots() {
    if (opts_.dryRun || !stripOverlay_ || !stripOverlay_->captureService()) return;
    auto* captures = stripOverlay_->captureService();
    for (WindowId wid : model_.allWindowIds()) {
        const WindowItem* item = model_.findWindow(wid);
        if (!item || item->flags.protectedContent) continue;
        const HWND hw = toHwnd(wid);
        refreshCachedVisualInfo(hw, item);
        if (IsWindowVisible(hw) && !IsIconic(hw) && !captures->frame(hw)) {
            captures->captureSnapshotNow(hw, item->pid, 60);
        }
    }
}

bool StageDeckApp::hideGroupForFlight(GroupId groupId, std::vector<HWND>& outHiddenHere) {
    outHiddenHere.clear();
    const Group* grp = model_.findGroup(groupId);
    if (!grp) return false;
    const std::vector<WindowId> wids = grp->windows;
    for (WindowId wid : wids) {
        const WindowItem* found = model_.findWindow(wid);
        if (!found) continue;
        const WindowItem item = *found;
        const HWND hw = toHwnd(wid);
        if (mover_.isHidden(hw) && !isPrematurelyExposed(hw)) continue;

        refreshCachedVisualInfo(hw, &item);
        if (stripOverlay_ && stripOverlay_->captureService() && !item.flags.protectedContent) {
            auto* captures = stripOverlay_->captureService();
            if (!captures->frame(hw)) {
                captures->captureSnapshotNow(hw, item.pid, 50);
            }
        }

        if (!opts_.dryRun) tracker_.markStowed(hw, true);
        std::string reason;
        win::MoveStatus st = win::MoveStatus::Ok;
        {
            BusyGuard guard(*this);
            st = mover_.hideWindow(item, &reason);
        }
        if (!opts_.dryRun) tracker_.markStowed(hw, mover_.isHidden(hw));
        if (st != win::MoveStatus::Ok) {
            SD_LOG_WARN("flight", "Hide failed for outgoing hwnd=0x%llX status=%d: %s",
                static_cast<unsigned long long>(wid), static_cast<int>(st), reason.c_str());
            if (st == win::MoveStatus::RollbackFailed) {
                retryHwnds_.insert(hw);
                scheduleRestoreRetry();
            }
            for (HWND alreadyHidden : outHiddenHere) {
                restoreOne(alreadyHidden);
            }
            outHiddenHere.clear();
            return false;
        }
        outHiddenHere.push_back(hw);
    }
    if (!outHiddenHere.empty() && !opts_.dryRun) {
        scheduleStowVerifyBurst();
    }
    return true;
}

std::vector<core::FlightWindowSpec> StageDeckApp::buildOutgoingFlightSpecs(
    GroupId groupId,
    const std::vector<GroupId>& orderedAfterCommit,
    int scrollIndexAfterCommit,
    bool stripVisibleNow) {
    std::vector<core::FlightWindowSpec> specs;
    if (!stripOverlay_) return specs;
    const Group* grp = model_.findGroup(groupId);
    if (!grp || grp->windows.empty()) return specs;

    const auto itOrder = std::find(orderedAfterCommit.begin(), orderedAfterCommit.end(), groupId);
    if (itOrder == orderedAfterCommit.end()) return specs;
    const int absIdx = static_cast<int>(itOrder - orderedAfterCommit.begin());
    const int visSlotIdx = absIdx - scrollIndexAfterCommit;

    std::vector<visual::CaptureSource> srcs;
    srcs.reserve(grp->windows.size());
    for (WindowId wid : grp->windows) {
        const WindowItem* item = model_.findWindow(wid);
        if (!item) continue;
        srcs.push_back(visual::CaptureSource{ toHwnd(wid), item->pid, !item->flags.protectedContent });
    }
    const float targetTilt = stripVisibleNow ? stripOverlay_->controller().tilt() : 1.0f;
    const float targetSlideX = stripVisibleNow ? stripOverlay_->controller().slideX() : 0.0f;
    std::vector<visual::CardLayerGeometry> destLayers;
    stripOverlay_->computeSlotCardGeometry(srcs, visSlotIdx, destLayers, targetTilt, targetSlideX);

    const int layerCount = static_cast<int>(grp->windows.size());
    const auto* captures = stripOverlay_->captureService();
    for (int i = 0; i < layerCount; ++i) {
        const WindowId wid = grp->windows[static_cast<size_t>(i)];
        const HWND hw = toHwnd(wid);
        const CachedVisualInfo vis = resolveVisualInfo(hw);
        const RectF stageExt = visibleExtRectForWindow(hw, vis);
        RectF cardRect = stageExt;
        float pivotOffX = 0.0f;
        float destRadius = vis.cornerRadius;
        for (const auto& dl : destLayers) {
            if (dl.hwnd == hw) {
                cardRect = dl.screenRect;
                pivotOffX = dl.pivotOffsetX;
                destRadius = dl.radius;
                break;
            }
        }
        const bool translucent = vis.isUlw || vis.hasColorKey || (vis.lwaAlpha < 255);
        float contentOpacity = 1.0f;
        bool effColorKey = false;
        resolveFlightTranslucentParams(vis, captures, hw, contentOpacity, effColorKey);

        core::FlightWindowSpec s{};
        s.hwnd = wid;
        s.groupId = groupId;
        s.layerIndex = i;
        s.layerCount = layerCount;
        s.isTopOfGroup = (i + 1 == layerCount);
        s.isTranslucent = translucent;
        s.isUlw = vis.isUlw;
        s.isMaximized = vis.isMaximized;
        s.hasDwmShadow = vis.hasDwmShadow;
        s.activateOnLand = (i + 1 == layerCount);
        s.contentOpacity = contentOpacity;
        s.hasColorKey = effColorKey;
        s.colorKeyRgb = vis.colorKeyRgb;
        s.startRect = stageExt;
        s.destRect = cardRect;
        s.startTilt = 0.0f;
        s.destTilt = targetTilt;
        s.startRadius = vis.cornerRadius;
        s.destRadius = destRadius;
        s.startSlideX = 0.0f;
        s.destSlideX = targetSlideX;
        s.startPivotOffsetX = 0.0f;
        s.destPivotOffsetX = pivotOffX;
        specs.push_back(s);
    }
    return specs;
}

void StageDeckApp::syncFlightOverlayAndCaptures() {
    if (!stripOverlay_) return;
    std::unordered_set<GroupId> excluded;
    std::vector<visual::CaptureSource> extraCaptures;

    std::vector<core::FlightRenderItem> renderItems = flightController_.buildRenderList();
    for (const auto& item : renderItems) {
        excluded.insert(item.groupId);
        if (item.role == core::FlightRole::Incoming) {
            const HWND hw = toHwnd(item.hwnd);
            const WindowItem* wItem = model_.findWindow(item.hwnd);
            if (wItem && !wItem->flags.protectedContent) {
                const bool canLiveCapture = !mover_.isHidden(hw) && wItem->flags.isChromium;
                extraCaptures.push_back(visual::CaptureSource{ hw, wItem->pid, canLiveCapture });
            }
        }
    }
    // Also exclude groups currently waiting for T1->T2 flush completion even if quad is omitted.
    if (flightController_.active()) {
        if (const auto sgid = model_.stage().groupId; sgid && flightController_.isGroupTracked(*sgid)) {
            excluded.insert(*sgid);
        }
        for (GroupId gid : model_.strip().orderedGroupIds) {
            if (flightController_.isGroupTracked(gid)) {
                excluded.insert(gid);
            }
        }
    }

    const auto dragRenderItem = dragController_.buildRenderItem();
    if (dragController_.phase() == core::DragPhase::FlyingToNewSlot0 && dragNewSlot0GroupId_ != 0) {
        excluded.insert(dragNewSlot0GroupId_);
    }
    if (stripPull_.phase != StripPullState::Phase::Idle && stripPull_.groupId != 0) {
        excluded.insert(stripPull_.groupId);
        for (const auto& lyr : stripPull_.layers) {
            const HWND hw = toHwnd(lyr.hwnd);
            if (const WindowItem* wItem = model_.findWindow(lyr.hwnd); wItem && !wItem->flags.protectedContent) {
                extraCaptures.push_back(visual::CaptureSource{ hw, wItem->pid, !mover_.isHidden(hw) });
            }
        }
    }
    if (dragRenderItem.has_value()) {
        const HWND hw = toHwnd(dragRenderItem->hwnd);
        if (const WindowItem* wItem = model_.findWindow(dragRenderItem->hwnd)) {
            if (!wItem->flags.protectedContent) {
                // Keep capturing until hidden; once hidden, freeze last crisp texture instead of blank/offscreen frames.
                extraCaptures.push_back(visual::CaptureSource{ hw, wItem->pid, !mover_.isHidden(hw) });
            }
        }
    } else if (dragController_.isDragging() && dragWindowHwnd_) {
        if (const WindowItem* wItem = model_.findWindow(dragController_.draggedWindow())) {
            if (!wItem->flags.protectedContent) {
                // Warm async WGC while dragging outside strip so shrink on strip entry has zero capture stall.
                extraCaptures.push_back(visual::CaptureSource{ dragWindowHwnd_, wItem->pid, !mover_.isHidden(dragWindowHwnd_) });
            }
        }
    }

    for (auto& host : secondaryHosts_) {
        if (host && host->stripOverlay) {
            host->stripOverlay->setExcludedGroups(excluded);
        }
    }
    stripOverlay_->setExcludedGroups(std::move(excluded));
    stripOverlay_->setExtraCaptureSources(std::move(extraCaptures));
    stripOverlay_->setExternalAnimating(
        flightController_.isAnimating() || dragController_.active() || stripPull_.phase != StripPullState::Phase::Idle);

    if (flightOverlay_) {
        if (dragRenderItem.has_value()) {
            renderItems.push_back(*dragRenderItem);
        }
        if (stripPull_.phase != StripPullState::Phase::Idle) {
            auto pullItems = buildStripPullRenderItems();
            renderItems.insert(renderItems.end(), pullItems.begin(), pullItems.end());
        }
        if (renderItems.empty() && settings_.hoverFullscreenPreview) {
            const GroupId hovGid = stripOverlay_->controller().isVisible()
                ? stripOverlay_->controller().hoveredGroupId() : 0;
            if (hovGid != 0) {
                if (const Group* hGrp = model_.findGroup(hovGid); hGrp && !hGrp->windows.empty()) {
                    const WindowId topWid = hGrp->windows.back();
                    const HWND hHw = toHwnd(topWid);
                    if (const WindowItem* wi = model_.findWindow(topWid); wi && hHw && IsWindow(hHw)) {
                        const CachedVisualInfo vis = resolveVisualInfo(hHw);
                        core::FlightRenderItem pv{};
                        pv.hwnd = topWid;
                        pv.groupId = hovGid;
                        pv.layerIndex = 0;
                        pv.layerCount = 1;
                        pv.role = core::FlightRole::Outgoing;
                        pv.rect = visibleExtRectForWindow(hHw, vis);
                        pv.radius = vis.cornerRadius;
                        pv.opacity = 0.42f;
                        pv.contentOpacity = 1.0f;
                        pv.hasDwmShadow = vis.hasDwmShadow;
                        pv.shadowRamp = 0.25f;
                        renderItems.push_back(pv);
                    }
                }
            }
        }
        if (!renderItems.empty()) {
            const bool flightOk = flightOverlay_->render(
                renderItems,
                stripOverlay_->hwnd(),
                stripOverlay_->controller().config().layout,
                topBarOverlay_ ? topBarOverlay_->barHwnd() : nullptr,
                topBarOverlay_ ? topBarOverlay_->popupHwnd() : nullptr);
            if (!flightOk && flightOverlay_->isDeviceLost() && stripOverlay_) {
                if (stripOverlay_->recoverFromDeviceLost()) {
                    flightOverlay_->render(
                        renderItems,
                        stripOverlay_->hwnd(),
                        stripOverlay_->controller().config().layout,
                        topBarOverlay_ ? topBarOverlay_->barHwnd() : nullptr,
                        topBarOverlay_ ? topBarOverlay_->popupHwnd() : nullptr);
                }
            }
        } else {
            flightOverlay_->clearAndHide();
        }
    }
}

void StageDeckApp::cancelActiveFlight(const char* why, int reasonCode) {
    mover_.restoreSnapAfterDrag();
    if (!flightController_.active() && !dragController_.active() &&
        stripPull_.phase == StripPullState::Phase::Idle && (!flightOverlay_ || !flightOverlay_->isShown())) return;
    SD_LOG_INFO("flight", "Cancelled active flight (%s code=%d)", why ? why : "none", reasonCode);
    lastFlightCancelReason_ = reasonCode;
    activeIncomingTx_ = 0;
    activeIncomingHasPending_ = false;
    chromiumWatches_.clear();
    pendingPulledRawRects_.clear();
    if (stripPull_.phase != StripPullState::Phase::Idle) {
        if (stripOverlay_) stripOverlay_->releaseCardPressWithoutCallback();
        clearStripPullState();
    }
    flightController_.clear();
    if (dragController_.active()) {
        abortActiveDragCleanup(true);
    }
    if (flightOverlay_) flightOverlay_->clearAndHide();
    if (stripOverlay_) {
        stripOverlay_->setExcludedGroups({});
        stripOverlay_->setHideTopBadgeGroups({});
        stripOverlay_->setExtraCaptureSources({});
        stripOverlay_->setExternalAnimating(false);
        stripOverlay_->forceRedrawNow();
    }
    for (auto& host : secondaryHosts_) {
        if (host && host->stripOverlay) {
            host->stripOverlay->setExcludedGroups({});
        }
    }
}

bool StageDeckApp::isPrematurelyExposed(HWND hw) const {
    if (!hw || !IsWindow(hw)) return false;
    const win::WindowJournalEntry* e = mover_.findHidden(hw);
    if (!e) return false;
    if (e->hideMethod == HideMethod::OffscreenSharedThumb) {
        RectPx now{};
        if (!win::safe::readWindowRect(hw, now)) return false;
        if (!cachedMonitors_.empty()) {
            return win::safe::intersectsAnyMonitor(now, cachedMonitors_);
        }
        const auto mons = win::safe::enumerateMonitors();
        return !mons.empty() && win::safe::intersectsAnyMonitor(now, mons);
    }
    return !win::safe::looksHiddenByUs(hw);
}

bool StageDeckApp::hasExternalDragOrResize(HWND hw) const {
    if (!hw || !IsWindow(hw)) return false;
    const DWORD tid = GetWindowThreadProcessId(hw, nullptr);
    if (tid == 0) return false;
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    if (!GetGUIThreadInfo(tid, &gti)) return false;
    return (gti.flags & GUI_INMOVESIZE) != 0 && (gti.hwndMoveSize == hw || isSameOrOwnedBy(gti.hwndMoveSize, hw));
}

void StageDeckApp::checkChromiumWakeFrames(const char* sourceTag) {
    if (!stripOverlay_ || !stripOverlay_->captureService() || chromiumWatches_.empty()) return;
    auto* captures = stripOverlay_->captureService();
    const int64_t nowQ = handoffNow();
    const double freqMs = static_cast<double>(handoffFrequency()) / 1000.0;
    for (auto& [hw, w] : chromiumWatches_) {
        if (w.logged) continue;
        const auto stats = captures->frameStats(hw);
        if (stats.hasFrame && stats.frameSeq > w.baselineSeq) {
            w.logged = true;
            const int64_t fgQ = w.fgQpc > 0 ? w.fgQpc : w.clickQpc;
            lastChromiumNewFrameLatencyMs_ = static_cast<int64_t>(
                std::llround(static_cast<double>(nowQ - w.clickQpc) / freqMs));
            lastChromiumFgToNewFrameMs_ = static_cast<int64_t>(
                std::llround(static_cast<double>(nowQ - fgQ) / freqMs));
            SD_LOG_INFO("flight",
                "Chromium first new frame (%s) hwnd=0x%llX seq=%llu clickToNewFrameMs=%lld fgToNewFrameMs=%lld",
                sourceTag,
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hw)),
                static_cast<unsigned long long>(stats.frameSeq),
                static_cast<long long>(lastChromiumNewFrameLatencyMs_),
                static_cast<long long>(lastChromiumFgToNewFrameMs_));
        }
    }
}

void StageDeckApp::onCardClicked(
    GroupId targetGroupId,
    int slotIndex,
    std::vector<visual::CardLayerGeometry> startLayers) {
    (void)slotIndex;
    if (!stripOverlay_ || !flightOverlay_) return;

    const int64_t clickQpc = handoffNow();
    const double perfClick0 = perfdiag::enabled() ? perfdiag::nowMs() : 0.0;
    double perfMark = perfClick0;
    auto perfStep = [&](const char* what) {
        if (!perfdiag::enabled()) return;
        const double t = perfdiag::nowMs();
        if (t - perfMark > 2.0) perfdiag::logLine("click step %s %.1fms", what, t - perfMark);
        perfMark = t;
    };
    if (opts_.dryRun) {
        SD_LOG_INFO("flight", "[dry-run] card click planned group=%llu slot=%d (zero real changes)",
            static_cast<unsigned long long>(targetGroupId), slotIndex);
        return;
    }

    if (busy_ > 0 || shuttingDown_ || stagingPaused() || rescuePending() || !canHide() ||
        startupRecoveryBlock_ != win::StartupRecoveryBlock::None) {
        SD_LOG_WARN("flight", "Card click blocked (busy=%d paused=%d canHide=%d)",
            busy_, stagingPaused() ? 1 : 0, canHide() ? 1 : 0);
        return;
    }
    if (model_.stage().groupId == targetGroupId || !model_.stripIndexOfGroup(targetGroupId).has_value()) {
        return;
    }
    const Group* inGrp = model_.findGroup(targetGroupId);
    if (!inGrp || inGrp->windows.empty()) return;

    finalizePendingDragTail();

    // Validate all incoming members before touching foreground or stage model.
    for (WindowId wid : inGrp->windows) {
        const HWND hw = toHwnd(wid);
        const WindowItem* item = model_.findWindow(wid);
        if (!item || !hw || !IsWindow(hw) || IsHungAppWindow(hw) || item->flags.elevated || item->flags.excluded) {
            SD_LOG_WARN("flight", "Click target invalid/unresponsive group=%llu hwnd=0x%llX",
                static_cast<unsigned long long>(targetGroupId), static_cast<unsigned long long>(wid));
            return;
        }
    }

    const HWND inTopHwnd = toHwnd(inGrp->windows.back());
    // List-only mode: focus & raise the clicked group without hiding or flying away any other window.
    if (settings_.onlyShowListDoNotHide) {
        const std::vector<WindowId> inWids = inGrp->windows;
        for (WindowId wid : inWids) {
            const HWND hw = toHwnd(wid);
            if (mover_.isHidden(hw)) restoreOne(hw);
            if (IsIconic(hw)) ShowWindowAsync(hw, SW_RESTORE);
        }
        SetForegroundWindow(resolveEffectiveActivationTarget(inTopHwnd));
        model_.activateGroup(targetGroupId);
        if (inWids.size() > 1) mover_.applyGroupZOrderNoActivate(inWids);
        if (topBarOverlay_) topBarOverlay_->onForegroundWindowChanged(inTopHwnd);
        syncStripDesktopContext();
        applyDesktopIconsVisibility();
        syncStrip();
        return;
    }

    const uint64_t tx = ++nextHandoffTransaction_;
    const std::optional<GroupId> outGroupId = model_.stage().groupId;

    // If reversing a still-flying stage group that holds an unlanded pending handoff, preserve its
    // hidden state without calling endPendingHandoff (which would synchronously restore it and flash).
    HWND carriedOverPendingHwnd = nullptr;
    if (pendingHandoff_.active() && pendingHandoff_.target() && outGroupId.has_value()) {
        const HWND pendingHw = toHwnd(pendingHandoff_.target()->hwnd);
        const WindowId pendingWid = pendingHandoff_.target()->hwnd;
        const auto pendingGrp = model_.groupOfWindow(pendingWid);
        const auto activeInWids = flightController_.trackedWindowsForRole(core::FlightRole::Incoming);
        bool trackedAsIncoming = false;
        for (WindowId wid : activeInWids) {
            if (wid == pendingWid) {
                trackedAsIncoming = true;
                break;
            }
        }
        if (mover_.isHidden(pendingHw) &&
            pendingGrp.has_value() && *pendingGrp == *outGroupId &&
            trackedAsIncoming) {
            carriedOverPendingHwnd = pendingHw;
            clearPendingHandoff();
            activeIncomingHasPending_ = false;
        }
    }

    auto rollbackCarriedPending = [&]() {
        if (!carriedOverPendingHwnd) return;
        cancelActiveFlight("click switch failed", 4);
        if (outGroupId.has_value()) {
            if (const Group* og = model_.findGroup(*outGroupId)) {
                const std::vector<WindowId> wids = og->windows;
                for (WindowId wid : wids) {
                    const HWND hw = toHwnd(wid);
                    if (mover_.isHidden(hw)) restoreOne(hw);
                }
            }
        }
    };

    // Clean up any incoming member that stripped WS_EX_LAYERED while stowed so stuck WS_EX_TRANSPARENT is cleared
    // before activation instead of aborting the incoming flight with premature exposure.
    for (WindowId wid : inGrp->windows) {
        const HWND hw = toHwnd(wid);
        if (mover_.isHidden(hw) && isPrematurelyExposed(hw)) {
            restoreOne(hw);
        }
    }

    // Synchronous SetForegroundWindow + PendingHandoff registration in this click handler.
    bool skipFgGate = false;
#ifdef STAGEDECK_TEST_HOOKS
    skipFgGate = opts_.testIsolatedNoFg;
#endif
    const bool inTopWasHidden = mover_.isHidden(inTopHwnd);
    const HWND curFgBeforeClick = GetForegroundWindow();
    const bool alreadyFgHidden = inTopWasHidden && curFgBeforeClick && isSameOrOwnedBy(curFgBeforeClick, inTopHwnd);
    bool usePendingHandoff = false;
    if (!skipFgGate) {
        if (inTopWasHidden && !alreadyFgHidden) {
            if (!beginPendingHandoff(inTopHwnd, tx)) {
                SD_LOG_WARN("flight", "Foreground handoff refused on click tx=%llu target=0x%llX reason=%d",
                    static_cast<unsigned long long>(tx),
                    static_cast<unsigned long long>(inGrp->windows.back()),
                    static_cast<int>(lastHandoffEnd_));
                rollbackCarriedPending();
                notifyUser(L"没能切到这个窗口，请再点一次");
                return;
            }
            usePendingHandoff = true;
        } else if (!inTopWasHidden) {
            SetLastError(0);
            if (!SetForegroundWindow(resolveEffectiveActivationTarget(inTopHwnd))) {
                SD_LOG_WARN("flight", "SetForegroundWindow refused for visible target=0x%llX err=%lu",
                    static_cast<unsigned long long>(inGrp->windows.back()), GetLastError());
                rollbackCarriedPending();
                notifyUser(L"没能切到这个窗口，请再点一次");
                return;
            }
        }
    }

    perfStep("validate+foreground");
    // Prepare incoming window specs BEFORE modifying model_.
    const std::vector<WindowId> inWids = inGrp->windows;
    const int inCount = static_cast<int>(inWids.size());
    const auto* captures = stripOverlay_->captureService();
    std::vector<core::FlightWindowSpec> incomingSpecs;
    incomingSpecs.reserve(inWids.size());

    chromiumWatches_.clear();
    const int64_t fgQpcNow = pendingHandoff_.confirmed() ? handoffNow() : 0;

    for (int i = 0; i < inCount; ++i) {
        const WindowId wid = inWids[static_cast<size_t>(i)];
        const HWND hw = toHwnd(wid);
        const WindowItem* item = model_.findWindow(wid);
        const CachedVisualInfo vis = resolveVisualInfo(hw);
        const RectF destExt = visibleExtRectForWindow(hw, vis);

        RectF startRect = destExt;
        float startTilt = stripOverlay_->controller().isVisible() ? stripOverlay_->controller().tilt() : 1.0f;
        float startSlideX = stripOverlay_->controller().isVisible() ? stripOverlay_->controller().slideX() : 0.0f;
        float startPivotOffX = 0.0f;
        float startRadius = stripOverlay_->controller().config().layout.cardCornerRadiusDip * stripOverlay_->dpiScale();
        for (const auto& lg : startLayers) {
            if (lg.hwnd == hw) {
                startRect = lg.screenRect;
                startTilt = lg.tilt;
                startSlideX = lg.slideX;
                startPivotOffX = lg.pivotOffsetX;
                startRadius = lg.radius;
                break;
            }
        }

        const bool translucent = vis.isUlw || vis.hasColorKey || (vis.lwaAlpha < 255);
        float contentOpacity = 1.0f;
        bool effColorKey = false;
        resolveFlightTranslucentParams(vis, captures, hw, contentOpacity, effColorKey);

        core::FlightWindowSpec spec{};
        spec.hwnd = wid;
        spec.groupId = targetGroupId;
        spec.layerIndex = i;
        spec.layerCount = inCount;
        spec.isTopOfGroup = (i + 1 == inCount);
        spec.isTranslucent = translucent;
        spec.isUlw = vis.isUlw;
        spec.isMaximized = vis.isMaximized;
        spec.hasDwmShadow = vis.hasDwmShadow;
        spec.activateOnLand = (i + 1 == inCount);
        spec.contentOpacity = contentOpacity;
        spec.hasColorKey = effColorKey;
        spec.colorKeyRgb = vis.colorKeyRgb;
        spec.startRect = startRect;
        spec.destRect = destExt;
        spec.startTilt = startTilt;
        spec.destTilt = 0.0f;
        spec.startRadius = startRadius;
        spec.destRadius = vis.cornerRadius;
        spec.startSlideX = startSlideX;
        spec.destSlideX = 0.0f;
        spec.startPivotOffsetX = startPivotOffX;
        spec.destPivotOffsetX = 0.0f;
        incomingSpecs.push_back(spec);

        if (item && item->flags.isChromium && captures) {
            const auto stats = captures->frameStats(hw);
            chromiumWatches_[hw] = ChromiumWakeWatch{ stats.frameSeq, clickQpc, fgQpcNow, false };
        }
    }

    perfStep("incomingSpecs");
    // Hide outgoing stage group via WindowMover (re-hiding if already restored in T1->T2 handoff).
    // For opaque visible stage windows, pre-cover exact stageExt on FlightOverlay before hiding to prevent
    // a 1-frame empty-backdrop gap. For translucent LWA/ULW, sync at start of VSync and swap cleanly.
    const bool emptyStageBefore = !outGroupId.has_value();
    std::vector<HWND> hiddenHere;
    if (outGroupId.has_value()) {
        bool anyVisibleTranslucent = false;
        bool anyVisibleOpaque = false;
        std::vector<core::FlightRenderItem> preCover = flightController_.buildRenderList();
        if (const Group* og = model_.findGroup(*outGroupId)) {
            for (size_t i = 0; i < og->windows.size(); ++i) {
                const HWND hw = toHwnd(og->windows[i]);
                if (mover_.isHidden(hw) || flightController_.isWindowTracked(og->windows[i])) continue;
                const WindowItem* wItem = model_.findWindow(og->windows[i]);
                refreshCachedVisualInfo(hw, wItem);
                if (wItem && stripOverlay_->captureService() && !wItem->flags.protectedContent) {
                    auto* cap = stripOverlay_->captureService();
                    if (!cap->frame(hw)) {
                        cap->captureSnapshotNow(hw, wItem->pid, 50);
                    }
                }
                const CachedVisualInfo vis = resolveVisualInfo(hw, false);
                if (vis.isUlw || vis.hasColorKey || vis.lwaAlpha < 255) {
                    anyVisibleTranslucent = true;
                } else {
                    anyVisibleOpaque = true;
                    core::FlightRenderItem cov{};
                    cov.hwnd = og->windows[i];
                    cov.groupId = *outGroupId;
                    cov.layerIndex = static_cast<int>(i);
                    cov.layerCount = static_cast<int>(og->windows.size());
                    cov.role = core::FlightRole::Outgoing;
                    cov.rect = visibleExtRectForWindow(hw, vis);
                    cov.radius = vis.cornerRadius;
                    cov.shadowSuppressed = true;
                    cov.opacity = 1.0f;
                    cov.contentOpacity = 1.0f;
                    preCover.push_back(cov);
                }
            }
        }
        if (anyVisibleTranslucent) {
            DwmFlush();
        } else if (anyVisibleOpaque) {
            flightOverlay_->render(
                preCover,
                stripOverlay_->hwnd(),
                stripOverlay_->controller().config().layout,
                topBarOverlay_ ? topBarOverlay_->barHwnd() : nullptr,
                topBarOverlay_ ? topBarOverlay_->popupHwnd() : nullptr);
        }

        perfStep("precover(snapshot/flush/render)");
        if (!hideGroupForFlight(*outGroupId, hiddenHere)) {
            if (!flightController_.active()) flightOverlay_->clearAndHide();
            if (usePendingHandoff) {
                endPendingHandoff(HandoffEnd::Error);
            }
            rollbackCarriedPending();
            notifyUser(L"没能切到这个窗口，请再点一次");
            return;
        }
    }

    // Commit StageModel swap/activation atomically.
    if (!model_.activateGroup(targetGroupId)) {
        for (HWND h : hiddenHere) restoreOne(h);
        if (usePendingHandoff) endPendingHandoff(HandoffEnd::Error);
        rollbackCarriedPending();
        return;
    }
    syncStripDesktopContext();
    applyDesktopIconsVisibility();
    if (outGroupId.has_value()) {
        autoPauseBackgroundMediaIfEnabled();
    }

    // Keep all still-flying groups + incoming/outgoing excluded from StripOverlay before syncing groups.
    const bool stripVisibleNow = stripOverlay_->controller().isVisible();
    std::unordered_set<GroupId> preExcluded;
    preExcluded.insert(targetGroupId);
    if (outGroupId.has_value()) preExcluded.insert(*outGroupId);
    for (const auto& item : flightController_.buildRenderList()) preExcluded.insert(item.groupId);
    stripOverlay_->setExcludedGroups(preExcluded);
    syncStrip();

    const int liveScroll = stripOverlay_->controller().targetScroll();
    std::vector<core::FlightWindowSpec> outgoingSpecs;
    if (outGroupId.has_value()) {
        outgoingSpecs = buildOutgoingFlightSpecs(
            *outGroupId,
            model_.strip().orderedGroupIds,
            liveScroll,
            stripVisibleNow);
    }

    const double startNowMs = stripOverlay_->currentClockMs();
    if (emptyStageBefore) {
        // When stage was empty, other still-flying strip groups below the deleted slot may shift up by 1 slot.
        std::unordered_set<GroupId> activeOutgoingGroups;
        for (WindowId wid : flightController_.trackedWindowsForRole(core::FlightRole::Outgoing)) {
            if (auto g = model_.groupOfWindow(wid)) activeOutgoingGroups.insert(*g);
        }
        for (WindowId wid : flightController_.trackedWindowsForRole(core::FlightRole::Stowing)) {
            if (auto g = model_.groupOfWindow(wid)) activeOutgoingGroups.insert(*g);
        }
        for (GroupId ogid : activeOutgoingGroups) {
            if (outGroupId && ogid == *outGroupId) continue;
            const auto retargetSpecs = buildOutgoingFlightSpecs(
                ogid, model_.strip().orderedGroupIds, liveScroll, stripVisibleNow);
            if (!retargetSpecs.empty()) {
                flightController_.retargetGroup(ogid, tx, startNowMs, core::FlightRole::Outgoing, retargetSpecs);
            }
        }
    }

    perfStep("hideOutgoing+outSpecs");
    flightController_.startTransition(tx, startNowMs, incomingSpecs, outgoingSpecs);
    activeIncomingTx_ = tx;
    activeIncomingHasPending_ = usePendingHandoff;
    lastFlightCancelReason_ = 0;
    syncFlightOverlayAndCaptures();
    perfStep("syncFlightOverlayAndCaptures");
    stripOverlay_->forceRedrawNow();
    perfStep("forceRedrawNow");
    if (perfdiag::enabled()) perfdiag::logLine("click total %.1fms", perfdiag::nowMs() - perfClick0);

    SD_LOG_INFO("flight", "Started tx=%llu incomingGroup=%llu outgoingGroup=%llu",
        static_cast<unsigned long long>(tx),
        static_cast<unsigned long long>(targetGroupId),
        static_cast<unsigned long long>(outGroupId.value_or(0)));
}

bool StageDeckApp::onStowStageRequested() {
    if (!stripOverlay_ || !flightOverlay_) return false;
    const auto outGroupId = model_.stage().groupId;
    if (!outGroupId.has_value()) return false;

    if (opts_.dryRun) {
        SD_LOG_INFO("flight", "[dry-run] stow stage group=%llu planned (scroll=%d)",
            static_cast<unsigned long long>(*outGroupId), stripOverlay_->controller().targetScroll());
        return true;
    }

    if (settings_.onlyShowListDoNotHide) return false;
    if (busy_ > 0 || shuttingDown_ || stagingPaused() || rescuePending() || !canHide() ||
        startupRecoveryBlock_ != win::StartupRecoveryBlock::None) {
        return false;
    }

    double perfMark = perfdiag::enabled() ? perfdiag::nowMs() : 0.0;
    const double perfStow0 = perfMark;
    auto perfStep = [&](const char* what) {
        if (!perfdiag::enabled()) return;
        const double t = perfdiag::nowMs();
        if (t - perfMark > 2.0) perfdiag::logLine("stow step %s %.1fms", what, t - perfMark);
        perfMark = t;
    };
    finalizePendingDragTail();
    HWND stowedTopHw = nullptr;
    if (const Group* og = model_.findGroup(*outGroupId); og && !og->windows.empty()) {
        stowedTopHw = toHwnd(og->windows.back());
    }

    std::vector<HWND> hiddenHere;
    if (!hideGroupForFlight(*outGroupId, hiddenHere)) return false;
    perfStep("hideGroupForFlight");

    clearPendingHandoff();
    activeIncomingTx_ = 0;
    activeIncomingHasPending_ = false;

    if (!model_.stowStageToStrip()) {
        for (HWND h : hiddenHere) restoreOne(h);
        return false;
    }
    transferForegroundAfterStow(stowedTopHw);
    perfStep("transferForeground");
    model_.setScrollIndex(0);
    stripOverlay_->setTargetScroll(0, true);
    if (topBarOverlay_) topBarOverlay_->onStageEmptied();
    perfStep("topBarStageEmptied");
    syncStripDesktopContext();
    perfStep("syncStripDesktopContext");
    applyDesktopIconsVisibility();
    perfStep("applyDesktopIconsVisibility");
    autoPauseBackgroundMediaIfEnabled();
    perfStep("autoPauseMedia");

    const bool stripVisibleNow = stripOverlay_->controller().isVisible();
    std::unordered_set<GroupId> preExcluded{ *outGroupId };
    for (const auto& item : flightController_.buildRenderList()) preExcluded.insert(item.groupId);
    stripOverlay_->setExcludedGroups(preExcluded);
    syncStrip();

    const int liveScroll = stripOverlay_->controller().targetScroll();
    const auto stowSpecs = buildOutgoingFlightSpecs(
        *outGroupId,
        model_.strip().orderedGroupIds,
        liveScroll,
        stripVisibleNow);

    const uint64_t tx = ++nextHandoffTransaction_;
    const double nowMs = stripOverlay_->currentClockMs();
    perfStep("syncStrip+specs");
    flightController_.startStow(tx, nowMs, stowSpecs);
    syncFlightOverlayAndCaptures();
    perfStep("syncFlightOverlayAndCaptures");
    stripOverlay_->forceRedrawNow();
    perfStep("forceRedrawNow");
    if (perfdiag::enabled()) perfdiag::logLine("stow total %.1fms", perfdiag::nowMs() - perfStow0);

    SD_LOG_INFO("flight", "Started stow tx=%llu group=%llu scroll=%d",
        static_cast<unsigned long long>(tx),
        static_cast<unsigned long long>(*outGroupId),
        liveScroll);
    return true;
}

void StageDeckApp::onFlightTick(double nowMs, uint64_t dwmFlushCount) {
    struct PerfTickScope {
        double t0 = perfdiag::enabled() ? perfdiag::nowMs() : 0.0;
        ~PerfTickScope() {
            if (t0 > 0.0) {
                const double dt = perfdiag::nowMs() - t0;
                if (dt > 5.0) perfdiag::logLine("flight tick slow %.1fms", dt);
            }
        }
    } perfTickScope;
    if ((!flightController_.active() && !dragController_.active() && stripPull_.phase == StripPullState::Phase::Idle) ||
        !stripOverlay_) return;

    servicePendingHandoff();

    if (stripPull_.phase != StripPullState::Phase::Idle) {
        bool anyMissing = !model_.findGroup(stripPull_.groupId);
        for (const auto& lyr : stripPull_.layers) {
            if (!IsWindow(toHwnd(lyr.hwnd))) { anyMissing = true; break; }
        }
        if (anyMissing) {
            if (stripOverlay_) stripOverlay_->releaseCardPressWithoutCallback();
            clearStripPullState();
            syncFlightOverlayAndCaptures();
            stripOverlay_->forceRedrawNow();
        } else if (stripPull_.phase == StripPullState::Phase::Dragging) {
            if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) {
                if (stripOverlay_) stripOverlay_->releaseCardPressWithoutCallback();
                endStripCardPull(static_cast<int>(std::lround(stripPull_.cursorX)),
                    static_cast<int>(std::lround(stripPull_.cursorY)), true);
            } else {
                updateStripPullMergeTarget(nowMs);
                stripPull_.expandAnim.advance(nowMs);
                stripPull_.mergeHoverAnim.advance(nowMs);
                syncFlightOverlayAndCaptures();
            }
        } else if (stripPull_.phase == StripPullState::Phase::ReturningToStrip) {
            const bool active = stripPull_.returnAnim.advance(nowMs);
            if (!active) {
                clearStripPullState();
                syncStrip();
                syncFlightOverlayAndCaptures();
                stripOverlay_->forceRedrawNow();
            } else {
                syncFlightOverlayAndCaptures();
            }
        }
        if (!flightController_.active() && !dragController_.active()) return;
    }

    if (dragController_.active()) {
        if (dragWindowHwnd_ && !IsWindow(dragWindowHwnd_)) {
            abortActiveDragCleanup(false);
            syncFlightOverlayAndCaptures();
            stripOverlay_->forceRedrawNow();
            return;
        }

        if (dragController_.isDragging() && !dragSimulatedByTest_) {
            if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) {
                dragEscSawDuringMove_ = true;
                cancelWindowDrag();
                return;
            }
            POINT pt{};
            if (GetCursorPos(&pt)) {
                const int dragBtnVk = (GetSystemMetrics(SM_SWAPBUTTON) != 0) ? VK_RBUTTON : VK_LBUTTON;
                const bool dragBtnDown = (GetAsyncKeyState(dragBtnVk) & 0x8000) != 0;
                const bool stillInMoveLoop = hasExternalDragOrResize(dragWindowHwnd_) || dragBtnDown;
                if (stillInMoveLoop) {
                    if (!updateWindowDragMove(static_cast<float>(pt.x), static_cast<float>(pt.y), false)) {
                        return;
                    }
                    if (dragController_.inStripZone() && dragWindowHwnd_ &&
                        mover_.isHidden(dragWindowHwnd_) && isPrematurelyExposed(dragWindowHwnd_)) {
                        if (const WindowItem* item = model_.findWindow(dragController_.draggedWindow())) {
                            std::string reason;
                            win::MoveStatus st = win::MoveStatus::Ok;
                            {
                                BusyGuard g(*this);
                                st = mover_.hideWindow(*item, &reason);
                            }
                            tracker_.markStowed(dragWindowHwnd_, mover_.isHidden(dragWindowHwnd_));
                            const win::WindowJournalEntry* he = mover_.findHidden(dragWindowHwnd_);
                            if (st == win::MoveStatus::Ok && he &&
                                he->hideMethod == HideMethod::OffscreenSharedThumb && !dragOsMoveCancelled_) {
                                SendMessageTimeoutW(dragWindowHwnd_, WM_CANCELMODE, 0, 0,
                                    SMTO_ABORTIFHUNG | SMTO_NORMAL, 15, nullptr);
                                dragOsMoveCancelled_ = true;
                            }
                        }
                    }
                } else {
                    if (!dragMovedPastThreshold_) {
                        abortActiveDragCleanup(false);
                        syncFlightOverlayAndCaptures();
                        return;
                    }
                    RECT nowRc{};
                    const bool snappedBackToStart = !dragOsMoveCancelled_ && dragWindowHwnd_ &&
                        !mover_.isHidden(dragWindowHwnd_) &&
                        GetWindowRect(dragWindowHwnd_, &nowRc) &&
                        std::abs(nowRc.left - dragStartRawRect_.left) <= 2 &&
                        std::abs(nowRc.top - dragStartRawRect_.top) <= 2 &&
                        dragController_.inStripZone();
                    if (snappedBackToStart || dragEscSawDuringMove_) {
                        cancelWindowDrag();
                    } else {
                        endWindowDrag(static_cast<float>(pt.x), static_cast<float>(pt.y));
                    }
                }
            }
        }

        if (dragController_.phase() == core::DragPhase::FlyingToNewSlot0) {
            const auto& stripCtrl = stripOverlay_->controller();
            const RECT mon = stripOverlay_->monitorRect();
            const int monW = static_cast<int>(std::max<LONG>(1, mon.right - mon.left));
            const int monH = static_cast<int>(mon.bottom - mon.top);
            const int curGroups = std::max(1, static_cast<int>(model_.strip().orderedGroupIds.size()));
            const auto geom = core::computeSlotGeometry(monH, stripOverlay_->dpiScale(), curGroups, stripCtrl.config().layout, monW);
            int targetSlot = dragTargetVisSlot_;
            if (dragNewSlot0GroupId_ != 0) {
                if (auto absIdx = model_.stripIndexOfGroup(dragNewSlot0GroupId_)) {
                    targetSlot = *absIdx - stripCtrl.targetScroll();
                }
            }
            targetSlot = std::clamp(targetSlot, 0, std::max(0, geom.visibleCount - 1));
            const RectF s0Local = core::computeCardLayer(
                core::computeSlotBox(geom, targetSlot),
                dragController_.startSpec().startWindowRect.width(),
                dragController_.startSpec().startWindowRect.height(),
                0, 1, stripCtrl.config().layout);
            const RectF s0Screen{
                s0Local.left + static_cast<float>(mon.left),
                s0Local.top + static_cast<float>(mon.top),
                s0Local.right + static_cast<float>(mon.left),
                s0Local.bottom + static_cast<float>(mon.top),
            };
            dragController_.retargetNewCardSlot0(
                s0Screen,
                stripCtrl.isVisible() ? stripCtrl.tilt() : 1.0f,
                stripCtrl.isVisible() ? stripCtrl.slideX() : 0.0f,
                nowMs);
        }

        const core::DragTickEvents dev = dragController_.tick(nowMs);
        if (dev.mergeIconReady) {
            stripOverlay_->setHideTopBadgeGroups({});
            stripOverlay_->forceRedrawNow();
            SD_LOG_INFO("drag", "Merge +33ms icon revealed group=%llu",
                static_cast<unsigned long long>(dev.mergeTargetGroupId));
        }
        if (dev.mergeGhostFinished) {
            dragWindowHwnd_ = nullptr;
            dragHiddenByUs_ = false;
            dragOsMoveCancelled_ = false;
            dragEscSawDuringMove_ = false;
            SD_LOG_INFO("drag", "Merge +140ms ghost removed group=%llu",
                static_cast<unsigned long long>(dev.mergeTargetGroupId));
        }
        if (dev.newCardLandedAtSlot0) {
            if (dragNewSlot0GroupId_ != 0 && stripOverlay_->controller().isVisible()) {
                stripOverlay_->triggerBadgeFadeIn(dragNewSlot0GroupId_);
            }
            SD_LOG_INFO("drag", "New card landed at Slot 0 group=%llu",
                static_cast<unsigned long long>(dragNewSlot0GroupId_));
            dragNewSlot0GroupId_ = 0;
            dragWindowHwnd_ = nullptr;
            dragHiddenByUs_ = false;
            dragOsMoveCancelled_ = false;
            dragEscSawDuringMove_ = false;
            stripOverlay_->forceRedrawNow();
        }
        if (dev.cancelRestoredToOrigin) {
            if (dragWindowHwnd_ && IsWindow(dragWindowHwnd_)) {
                if (mover_.isHidden(dragWindowHwnd_)) restoreOne(dragWindowHwnd_);
                SetWindowPos(dragWindowHwnd_, nullptr,
                    dragStartRawRect_.left, dragStartRawRect_.top,
                    dragStartRawRect_.width(), dragStartRawRect_.height(),
                    SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
                if (WindowItem* mut = model_.findWindowMutable(dev.landedWindowId)) {
                    mut->originalRect = dragStartRawRect_;
                }
            }
            if (fgAtHide_ == dragWindowHwnd_) fgAtHide_ = nullptr;
            SD_LOG_INFO("drag", "Drag cancel restored window to origin");
            dragWindowHwnd_ = nullptr;
            dragHiddenByUs_ = false;
            dragOsMoveCancelled_ = false;
            dragEscSawDuringMove_ = false;
        }
        syncFlightOverlayAndCaptures();
        if (!flightController_.active()) return;
    }

    // 1. Check whether active incoming flight lost its pending foreground exception prematurely.
    if (activeIncomingTx_ != 0) {
        const auto inWids = flightController_.trackedWindowsForRole(core::FlightRole::Incoming);
        if (!inWids.empty()) {
            bool anyStillFlying = false;
            for (WindowId wid : inWids) {
                if (!flightController_.isWindowWaitingHandoff(wid)) {
                    anyStillFlying = true;
                    break;
                }
            }
            if (anyStillFlying) {
                if (activeIncomingHasPending_ &&
                    (!pendingHandoff_.active() || pendingHandoff_.transaction() != activeIncomingTx_)) {
                    SD_LOG_WARN("flight", "Incoming flight cancelled because pending handoff ended (end=%d)",
                        static_cast<int>(lastHandoffEnd_));
                    cancelActiveFlight("pending handoff ended", 5);
                    for (WindowId wid : inWids) {
                        const HWND hw = toHwnd(wid);
                        if (mover_.isHidden(hw)) restoreOne(hw);
                    }
                    return;
                }
                for (WindowId wid : inWids) {
                    if (flightController_.isWindowWaitingHandoff(wid)) continue;
                    const HWND hw = toHwnd(wid);
                    if (!IsWindow(hw) || IsIconic(hw)) {
                        SD_LOG_WARN("flight", "Incoming window vanished/minimized mid-flight hwnd=0x%llX",
                            static_cast<unsigned long long>(wid));
                        endPendingHandoff(HandoffEnd::Identity);
                        cancelActiveFlight("incoming window invalid", 6);
                        return;
                    }
                    if (isPrematurelyExposed(hw)) {
                        SD_LOG_ERROR("flight", "Premature window exposure during pending flight hwnd=0x%llX",
                            static_cast<unsigned long long>(wid));
                        endPendingHandoff(HandoffEnd::Error);
                        cancelActiveFlight("premature exposure", 7);
                        return;
                    }
                    if (hasExternalDragOrResize(hw)) {
                        SD_LOG_WARN("flight", "External drag/resize detected on incoming hwnd=0x%llX",
                            static_cast<unsigned long long>(wid));
                        endPendingHandoff(HandoffEnd::Cancelled);
                        cancelActiveFlight("external move/size", 8);
                        return;
                    }
                }
            }
        }
    }

    // 2. Test-hook crash point mid-flight (after incoming + outgoing are hidden and pending handoff is active).
#ifdef STAGEDECK_TEST_HOOKS
    if (testMidFlightCrashArmed_ && flightController_.active()) {
        for (const auto& item : flightController_.buildRenderList()) {
            if (item.role == core::FlightRole::Incoming && item.stage == core::FlightTrackStage::Flying) {
                testMidFlightCrashArmed_ = false;
                SD_LOG_WARN("flight", "Fault injection: terminating process mid-flight!");
                TerminateProcess(GetCurrentProcess(), 99);
            }
        }
    }
#endif

    // 3. Keep outgoing tracks synced to live strip tilt/slide, advance flight tracks, and handle landing.
    const auto& stripCtrlForFlight = stripOverlay_->controller();
    flightController_.retargetOutgoingStripMotion(
        nowMs,
        stripCtrlForFlight.tilt(),
        stripCtrlForFlight.slideX(),
        stripCtrlForFlight.isVisible());
    const core::FlightTickEvents ev = flightController_.tick(nowMs, dwmFlushCount);

    for (const auto& landed : ev.outgoingLanded) {
        if (stripOverlay_->controller().isVisible()) {
            stripOverlay_->triggerBadgeFadeIn(landed.groupId);
        }
        SD_LOG_INFO("flight", "Outgoing group landed group=%llu tx=%llu",
            static_cast<unsigned long long>(landed.groupId),
            static_cast<unsigned long long>(landed.transactionId));
    }

    std::vector<GroupId> restoredGroups;
    for (const auto& req : ev.incomingReadyToRestore) {
        const HWND hw = toHwnd(req.hwnd);
        if (req.transactionId != flightController_.latestTransactionId()) continue;

        if (pendingHandoff_.active() && pendingHandoff_.target() && toHwnd(pendingHandoff_.target()->hwnd) == hw) {
            const HWND fgNow = GetForegroundWindow();
            if (!pendingHandoff_.confirmed() && !(fgNow && isSameOrOwnedBy(fgNow, hw))) {
                SD_LOG_WARN("flight", "Landing with unconfirmed foreground tx=%llu hwnd=0x%llX",
                    static_cast<unsigned long long>(req.transactionId), static_cast<unsigned long long>(req.hwnd));
                endPendingHandoff(HandoffEnd::Error);
                cancelActiveFlight("unconfirmed foreground at landing", 9);
                notifyUser(L"没能切到这个窗口，请再点一次");
                return;
            }
            clearPendingHandoff();
            lastHandoffEnd_ = HandoffEnd::Complete;
            activeIncomingHasPending_ = false;
        }

        if (mover_.isHidden(hw)) {
            if (const auto pit = pendingPulledRawRects_.find(req.hwnd); pit != pendingPulledRawRects_.end()) {
                mover_.updateHiddenOriginalRect(hw, pit->second);
            }
            std::string reason;
            win::MoveStatus st = win::MoveStatus::Ok;
            {
                BusyGuard guard(*this);
                st = mover_.restoreWindow(hw, &reason);
            }
            tracker_.markStowed(hw, mover_.isHidden(hw));
            if (st != win::MoveStatus::Ok || mover_.isHidden(hw)) {
                SD_LOG_ERROR("flight", "T1 restore failed hwnd=0x%llX status=%d: %s",
                    static_cast<unsigned long long>(req.hwnd), static_cast<int>(st), reason.c_str());
                retryHwnds_.insert(hw);
                scheduleRestoreRetry();
                flightController_.removeWindow(req.hwnd);
                pendingPulledRawRects_.erase(req.hwnd);
                notifyUser(L"有窗口还在恢复，可从托盘打开救援");
                continue;
            }
        }
        if (const auto pit = pendingPulledRawRects_.find(req.hwnd); pit != pendingPulledRawRects_.end()) {
            const RectPx pr = pit->second;
            pendingPulledRawRects_.erase(pit);
            if (!IsZoomed(hw) && IsWindow(hw)) {
                RECT curW{};
                if (!GetWindowRect(hw, &curW) ||
                    std::abs(curW.left - pr.left) > 1 || std::abs(curW.top - pr.top) > 1) {
                    SetWindowPos(hw, nullptr, pr.left, pr.top, pr.width(), pr.height(),
                        SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
                }
                if (WindowItem* mut = model_.findWindowMutable(req.hwnd)) {
                    mut->originalRect = pr;
                    refreshCachedVisualInfo(hw, mut);
                }
            }
        }
        if (const auto gid = model_.groupOfWindow(req.hwnd); gid &&
            std::find(restoredGroups.begin(), restoredGroups.end(), *gid) == restoredGroups.end()) {
            restoredGroups.push_back(*gid);
        }
        flightController_.markIncomingRestored(req.hwnd, req.transactionId, dwmFlushCount);
        SD_LOG_INFO("flight", "T1 restored real window hwnd=0x%llX tx=%llu flush=%llu",
            static_cast<unsigned long long>(req.hwnd),
            static_cast<unsigned long long>(req.transactionId),
            static_cast<unsigned long long>(dwmFlushCount));
    }
    if (activeIncomingTx_ != 0) {
        bool anyStillFlying = false;
        for (WindowId wid : flightController_.trackedWindowsForRole(core::FlightRole::Incoming)) {
            if (!flightController_.isWindowWaitingHandoff(wid)) {
                anyStillFlying = true;
                break;
            }
        }
        if (!anyStillFlying) {
            activeIncomingTx_ = 0;
            activeIncomingHasPending_ = false;
        }
    }
    for (GroupId gid : restoredGroups) {
        if (const Group* grp = model_.findGroup(gid)) {
            mover_.applyGroupZOrderNoActivate(grp->windows);
        }
    }

    for (const auto& drop : ev.handoffReadyToDrop) {
        lastHandoffCompletedTx_ = drop.transactionId;
        chromiumWatches_.erase(toHwnd(drop.hwnd));
        SD_LOG_INFO("flight", "T2 dropped flight overlay hwnd=0x%llX tx=%llu flush=%llu",
            static_cast<unsigned long long>(drop.hwnd),
            static_cast<unsigned long long>(drop.transactionId),
            static_cast<unsigned long long>(dwmFlushCount));
    }

    syncFlightOverlayAndCaptures();
    if (!flightController_.active() && !dragController_.active() && stripPull_.phase == StripPullState::Phase::Idle) {
        syncDesktopDrawerVisibility();
    }

#ifdef STAGEDECK_TEST_HOOKS
    if (testAfterRestoreCrashArmed_ && !ev.incomingReadyToRestore.empty()) {
        testAfterRestoreCrashArmed_ = false;
        SD_LOG_WARN("flight", "Fault injection: terminating process after T1 restore while overlay active!");
        TerminateProcess(GetCurrentProcess(), 99);
    }
#endif
}

void StageDeckApp::onFlightCaptureDirty() {
    if ((!flightController_.active() && !dragController_.active() && stripPull_.phase == StripPullState::Phase::Idle) ||
        !flightOverlay_ || !stripOverlay_) return;
    checkChromiumWakeFrames("flight");
    // When the VSync pacer is already driving flight/drag/pull ticks, avoid a duplicate mid-VSync Present().
    if (flightController_.isAnimating() || dragController_.active() || stripPull_.phase != StripPullState::Phase::Idle) {
        return;
    }
    std::vector<core::FlightRenderItem> renderItems = flightController_.buildRenderList();
    if (!renderItems.empty()) {
        flightOverlay_->render(
            renderItems,
            stripOverlay_->hwnd(),
            stripOverlay_->controller().config().layout,
            topBarOverlay_ ? topBarOverlay_->barHwnd() : nullptr,
            topBarOverlay_ ? topBarOverlay_->popupHwnd() : nullptr);
    }
}

void CALLBACK StageDeckApp::moveSizeEventProc(
    HWINEVENTHOOK hook,
    DWORD event,
    HWND target,
    LONG object,
    LONG child,
    DWORD,
    DWORD) {
    StageDeckApp* app = g_moveSizeObserver;
    if (!app || hook != app->moveSizeHook_ || !target || object != OBJID_WINDOW || child != CHILDID_SELF) return;
    if (event == EVENT_SYSTEM_MOVESIZESTART) {
        PostMessageW(app->hwnd_, kMsgDragHookEvent, 1, reinterpret_cast<LPARAM>(target));
    } else if (event == EVENT_SYSTEM_MOVESIZEEND) {
        PostMessageW(app->hwnd_, kMsgDragHookEvent, 2, reinterpret_cast<LPARAM>(target));
    }
}

void StageDeckApp::onMoveSizeHookMessage(WPARAM wp, LPARAM lp) {
    const HWND target = reinterpret_cast<HWND>(lp);
    if (!target) return;
    if (wp == 1) {
        POINT pt{};
        if (!GetCursorPos(&pt)) {
            RECT r{};
            GetWindowRect(target, &r);
            pt.x = (r.left + r.right) / 2;
            pt.y = r.top + 20;
        }
        // Distinguish window resizing from titlebar dragging so grabbing a left/right resize border never shrinks or stows the window.
        if (!IsHungAppWindow(target)) {
            DWORD_PTR htRes = 0;
            if (SendMessageTimeoutW(target, WM_NCHITTEST, 0, MAKELPARAM(pt.x, pt.y),
                    SMTO_ABORTIFHUNG | SMTO_NORMAL, 15, &htRes)) {
                if (isResizeHitTest(static_cast<LRESULT>(htRes))) {
                    return;
                }
            }
        }
        beginWindowDrag(target, static_cast<float>(pt.x), static_cast<float>(pt.y), false);
        if (!dragController_.isDragging() && !win::WindowTracker::isCurrentProcessElevated()) {
            maybeNotifyElevatedWindowBlocked(target);
        }
    } else if (wp == 2) {
        if (!dragController_.isDragging() || dragWindowHwnd_ != target || dragSimulatedByTest_) return;
        const int dragBtnVk = (GetSystemMetrics(SM_SWAPBUTTON) != 0) ? VK_RBUTTON : VK_LBUTTON;
        if (dragOsMoveCancelled_ && ((GetAsyncKeyState(dragBtnVk) & 0x8000) != 0)) {
            // Our own WM_CANCELMODE ended OS SC_MOVE so DComp proxy tracks cursor without Windows Snap.
            return;
        }
        if (!dragMovedPastThreshold_) {
            abortActiveDragCleanup(false);
            syncFlightOverlayAndCaptures();
            return;
        }
        const bool escDown = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0 || dragEscSawDuringMove_;
        POINT pt{};
        GetCursorPos(&pt);
        RECT nowRc{};
        const bool snappedBackToStart = !dragOsMoveCancelled_ && !mover_.isHidden(target) &&
            GetWindowRect(target, &nowRc) &&
            std::abs(nowRc.left - dragStartRawRect_.left) <= 2 &&
            std::abs(nowRc.top - dragStartRawRect_.top) <= 2 &&
            dragController_.inStripZone();
        if (escDown || snappedBackToStart) {
            cancelWindowDrag();
        } else {
            endWindowDrag(static_cast<float>(pt.x), static_cast<float>(pt.y));
        }
    }
}

void StageDeckApp::abortActiveDragCleanup(bool restoreWindow) {
    mover_.restoreSnapAfterDrag();
    if (rightDock_) rightDock_->setDragDropHover(false);
    model_.setDragTarget(std::nullopt);
    const HWND dragHw = dragWindowHwnd_;
    const bool wasDragShown = dragController_.isDragging();
    dragController_.clear();
    dragWindowHwnd_ = nullptr;
    dragHiddenByUs_ = false;
    dragOsMoveCancelled_ = false;
    dragEscSawDuringMove_ = false;
    dragMovedPastThreshold_ = false;
    dragTargetVisSlot_ = 0;
    dragNewSlot0GroupId_ = 0;
    if (fgAtHide_ == dragHw) fgAtHide_ = nullptr;
    if (stripOverlay_) {
        stripOverlay_->setHideTopBadgeGroups({});
        if (wasDragShown) {
            stripOverlay_->notifyDragEnd(
                core::StripInputGate::kOutside, core::StripInputGate::kOutside,
                stripOverlay_->currentClockMs());
        }
    }
    if (restoreWindow && dragHw && IsWindow(dragHw) && mover_.isHidden(dragHw)) {
        restoreOne(dragHw);
    }
}

void StageDeckApp::transferForegroundAfterStow(HWND stowedHwnd) {
    if (opts_.dryRun) return;
    if (const auto stageGid = model_.stage().groupId) {
        if (const Group* grp = model_.findGroup(*stageGid); grp && !grp->windows.empty()) {
            const HWND remTop = toHwnd(grp->windows.back());
            if (remTop && remTop != stowedHwnd && IsWindow(remTop) && !mover_.isHidden(remTop)) {
                SetForegroundWindow(resolveEffectiveActivationTarget(remTop));
                if (topBarOverlay_) topBarOverlay_->onForegroundWindowChanged(remTop);
                if (fgAtHide_ == stowedHwnd) fgAtHide_ = nullptr;
                return;
            }
        }
    }
    // Stage is now empty: move OS foreground cleanly off the stowed window onto the desktop shell so
    // keyboard input never leaks to an invisible window and clicking the stowed card later never deadlocks.
    HWND desk = GetShellWindow();
    if (!desk || !IsWindow(desk)) desk = FindWindowW(L"Progman", nullptr);
    if (desk && IsWindow(desk)) {
        SetForegroundWindow(desk);
    }
    const HWND fgAfter = GetForegroundWindow();
    if (stowedHwnd && fgAfter && isSameOrOwnedBy(fgAfter, stowedHwnd)) {
        fgAtHide_ = fgAfter;
    } else if (fgAtHide_ == stowedHwnd) {
        fgAtHide_ = nullptr;
    }
}

void StageDeckApp::finalizePendingDragTail() {
    if (!dragController_.active()) return;
    if (stripOverlay_) {
        stripOverlay_->setHideTopBadgeGroups({});
    }
    dragNewSlot0GroupId_ = 0;
    dragTargetVisSlot_ = 0;
    dragWindowHwnd_ = nullptr;
    dragHiddenByUs_ = false;
    dragOsMoveCancelled_ = false;
    dragEscSawDuringMove_ = false;
    dragMovedPastThreshold_ = false;
    dragController_.clear();
}

void StageDeckApp::stowDraggedWindowAtPreDragRect(HWND hw, WindowId wid) {
    if (!hw || !IsWindow(hw) || opts_.dryRun) return;
    if (const win::WindowJournalEntry* hiddenEntry = mover_.findHidden(hw);
        hiddenEntry && hiddenEntry->hideMethod == HideMethod::OffscreenSharedThumb &&
        !(!dragWasMaximized_ && IsZoomed(hw))) {
        // Already safely hidden off-screen: update its recorded restore rect in-place to avoid flashing on drop.
        mover_.updateHiddenOriginalRect(hw, dragStartRawRect_);
        if (WindowItem* mut = model_.findWindowMutable(wid)) {
            mut->originalRect = dragStartRawRect_;
            refreshCachedVisualInfo(hw, mut);
        }
        if (GetForegroundWindow() == hw) {
            fgAtHide_ = hw;
        }
        return;
    }
    if (mover_.isHidden(hw)) {
        std::string r;
        BusyGuard g(*this);
        mover_.restoreWindow(hw, &r);
        tracker_.markStowed(hw, mover_.isHidden(hw));
    }
    if (!dragWasMaximized_ && IsZoomed(hw)) {
        ShowWindow(hw, SW_RESTORE);
    }
    SetWindowPos(hw, nullptr,
        dragStartRawRect_.left, dragStartRawRect_.top,
        dragStartRawRect_.width(), dragStartRawRect_.height(),
        SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    if (WindowItem* mut = model_.findWindowMutable(wid)) {
        mut->originalRect = dragStartRawRect_;
        refreshCachedVisualInfo(hw, mut);
    }
    if (const WindowItem* item = model_.findWindow(wid)) {
        tracker_.markStowed(hw, true);
        std::string reason;
        win::MoveStatus st = win::MoveStatus::Ok;
        {
            BusyGuard g(*this);
            st = mover_.hideWindow(*item, &reason);
        }
        tracker_.markStowed(hw, mover_.isHidden(hw));
        if (st == win::MoveStatus::Ok && mover_.isHidden(hw)) {
            if (GetForegroundWindow() == hw) {
                fgAtHide_ = hw;
            }
            scheduleStowVerifyBurst();
        } else if (st != win::MoveStatus::Ok) {
            SD_LOG_WARN("drag", "Hide failed for stowed dragged window hwnd=0x%llX status=%d: %s",
                static_cast<unsigned long long>(wid), static_cast<int>(st), reason.c_str());
        }
    }
}

bool StageDeckApp::beginWindowDrag(HWND target, float grabX, float grabY, bool simulatedByTest) {
    if (!stripOverlay_ || !flightOverlay_ || !target || !IsWindow(target)) return false;
    if (opts_.dryRun || (!simulatedByTest && settings_.onlyShowListDoNotHide) ||
        busy_ > 0 || shuttingDown_ || stagingPaused() || rescuePending() || !canHide() ||
        startupRecoveryBlock_ != win::StartupRecoveryBlock::None) {
        return false;
    }

    const WindowId wid = static_cast<WindowId>(reinterpret_cast<uintptr_t>(target));
    const WindowItem* item = model_.findWindow(wid);
    if (!item || item->flags.elevated || item->flags.excluded || IsIconic(target) || IsHungAppWindow(target)) {
        return false;
    }
    const auto stageGid = model_.stage().groupId;
    const auto winGid = model_.groupOfWindow(wid);
    if (!stageGid.has_value() || !winGid.has_value() || *stageGid != *winGid) {
        return false;
    }

    finalizePendingDragTail();
    if (flightController_.active()) {
        cancelActiveFlight("drag started", 10);
    }

    RECT rawRc{};
    if (!GetWindowRect(target, &rawRc) || rawRc.right <= rawRc.left || rawRc.bottom <= rawRc.top) {
        return false;
    }
    dragWindowHwnd_ = target;
    dragStartRawRect_ = RectPx{ rawRc.left, rawRc.top, rawRc.right, rawRc.bottom };
    dragWasMaximized_ = (IsZoomed(target) != FALSE);
    dragSimulatedByTest_ = simulatedByTest;
    dragHiddenByUs_ = false;
    dragOsMoveCancelled_ = false;
    dragEscSawDuringMove_ = false;
    dragGrabX_ = grabX;
    dragGrabY_ = grabY;
    dragMovedPastThreshold_ = simulatedByTest;
    dragTargetVisSlot_ = 0;
    dragNewSlot0GroupId_ = 0;

    if (settings_.disableSnapDuringDrag && !simulatedByTest && !opts_.dryRun) {
        bool allowSnapMut = true;
#ifdef STAGEDECK_TEST_HOOKS
        allowSnapMut = !opts_.testDisableMouseHook;
#endif
        if (allowSnapMut) mover_.disableSnapForDrag();
    }

    refreshCachedVisualInfo(target, item);
    if (stripOverlay_->captureService() && !item->flags.protectedContent) {
        auto* cap = stripOverlay_->captureService();
        if (!cap->frame(target)) {
            cap->captureSnapshotNow(target, item->pid, 20);
        }
    }

    const CachedVisualInfo vis = resolveVisualInfo(target, false);
    const RectF startExt = visibleExtRectForWindow(target, vis);
    const auto& scfg = stripOverlay_->controller().config();
    const float dpi = stripOverlay_->dpiScale();
    const RECT mon = stripOverlay_->monitorRect();
    const int monW = static_cast<int>(std::max<LONG>(1, mon.right - mon.left));
    const int monH = static_cast<int>(std::max<LONG>(1, mon.bottom - mon.top));
    const int nextGroupCount = std::max(1, static_cast<int>(model_.strip().orderedGroupIds.size()) + 1);
    const auto nextGeom = core::computeSlotGeometry(monH, dpi, nextGroupCount, scfg.layout, monW);
    const RectF slot0Local = core::computeCardLayer(
        core::computeSlotBox(nextGeom, 0),
        startExt.width(),
        startExt.height(),
        0, 1, scfg.layout);
    const RectF slot0Screen{
        slot0Local.left + static_cast<float>(mon.left),
        slot0Local.top + static_cast<float>(mon.top),
        slot0Local.right + static_cast<float>(mon.left),
        slot0Local.bottom + static_cast<float>(mon.top),
    };

    const bool translucent = vis.isUlw || vis.hasColorKey || (vis.lwaAlpha < 255);
    float contentOpacity = 1.0f;
    bool effColorKey = false;
    resolveFlightTranslucentParams(vis, stripOverlay_->captureService(), target, contentOpacity, effColorKey);

    core::DragControllerConfig dcfg{};
    dcfg.layout = scfg.layout;
    dcfg.motion = scfg.motion;
    dcfg.dpiScale = dpi;
    dcfg.screenWidthPx = monW;
    dcfg.screenHeightPx = monH;
    dcfg.reducedMotion = scfg.reducedMotion;
    dcfg.smoothGapInsert = settings_.smoothGapShiftAndInsertAtGap;
    dragController_.setConfig(dcfg);

    core::DragStartSpec dspec{};
    dspec.hwnd = wid;
    dspec.sourceGroupId = *winGid;
    dspec.startWindowRect = startExt;
    dspec.startCornerRadius = vis.cornerRadius;
    dspec.grabCursorX = grabX;
    dspec.grabCursorY = grabY;
    dspec.stdCardRect = slot0Screen;
    dspec.cardCornerRadius = scfg.layout.cardCornerRadiusDip * dpi;
    dspec.isTranslucent = translucent;
    dspec.isUlw = vis.isUlw;
    dspec.hasDwmShadow = vis.hasDwmShadow;
    dspec.contentOpacity = contentOpacity;
    dspec.hasColorKey = effColorKey;
    dspec.colorKeyRgb = vis.colorKeyRgb;

    dragController_.beginDrag(dspec, stripOverlay_->currentClockMs());
    SD_LOG_INFO("drag", "Begin drag hwnd=0x%llX group=%llu grab=(%.1f,%.1f) anchor=(%.3f,%.3f)",
        static_cast<unsigned long long>(wid),
        static_cast<unsigned long long>(*winGid),
        grabX, grabY,
        dragController_.anchorRatioX(), dragController_.anchorRatioY());

    if (simulatedByTest) {
        updateWindowDragMove(grabX, grabY);
    } else {
        syncFlightOverlayAndCaptures();
    }
    return true;
}

bool StageDeckApp::updateWindowDragMove(float screenX, float screenY, bool syncOverlay) {
    if (!dragController_.isDragging() || !stripOverlay_) return false;
    if (!dragSimulatedByTest_ && !dragMovedPastThreshold_) {
        // Detect frameless/custom-chrome resize (dimensions changed while cursor near border) and abort cleanly.
        RECT curRc{};
        if (dragWindowHwnd_ && IsWindow(dragWindowHwnd_) && !mover_.isHidden(dragWindowHwnd_) &&
            GetWindowRect(dragWindowHwnd_, &curRc)) {
            const int curW = curRc.right - curRc.left;
            const int curH = curRc.bottom - curRc.top;
            if (std::abs(curW - dragStartRawRect_.width()) > 2 ||
                std::abs(curH - dragStartRawRect_.height()) > 2) {
                abortActiveDragCleanup(false);
                syncFlightOverlayAndCaptures();
                return false;
            }
        }
        const float threshPx = 10.0f * stripOverlay_->dpiScale();
        const float dx = screenX - dragGrabX_;
        const float dy = screenY - dragGrabY_;
        if ((dx * dx + dy * dy) < (threshPx * threshPx)) {
            return true;
        }
        dragMovedPastThreshold_ = true;
    }
    const double nowMs = stripOverlay_->currentClockMs();
    stripOverlay_->notifyDragMove(screenX, screenY, nowMs);
    if (rightDock_ && rightDock_->isEnabled()) {
        rightDock_->setDragDropHover(rightDock_->controller().isScreenPointInDropZone(screenX, screenY));
    }
    const GroupId hov = stripOverlay_->controller().hoveredGroupId();
    const std::optional<GroupId> hovOpt = (hov != 0) ? std::optional<GroupId>(hov) : std::nullopt;
    dragController_.updateDragMove(screenX, screenY, hovOpt, nowMs);
    model_.setDragTarget(dragController_.hoveredCardGroup());

    if (dragController_.inStripZone() && dragWindowHwnd_ && !mover_.isHidden(dragWindowHwnd_)) {
        if (stripOverlay_->captureService()) {
            auto* cap = stripOverlay_->captureService();
            if (!cap->frame(dragWindowHwnd_)) {
                if (const WindowItem* wItem = model_.findWindow(dragController_.draggedWindow());
                    wItem && !wItem->flags.protectedContent) {
                    cap->captureSnapshotNow(dragWindowHwnd_, wItem->pid, 20);
                }
            }
        }
        // Always render proxy above real window BEFORE hiding so there is zero 1-frame gap on strip entry.
        syncFlightOverlayAndCaptures();
        if (const WindowItem* item = model_.findWindow(dragController_.draggedWindow())) {
            tracker_.markStowed(dragWindowHwnd_, true);
            std::string reason;
            win::MoveStatus st = win::MoveStatus::Ok;
            {
                BusyGuard g(*this);
                st = mover_.hideWindow(*item, &reason);
            }
            if (st != win::MoveStatus::Ok && !dragSimulatedByTest_ && !dragOsMoveCancelled_) {
                // Stop OS SC_MOVE synchronously so window rect stabilizes cleanly and Windows Snap cannot trigger.
                SendMessageTimeoutW(dragWindowHwnd_, WM_CANCELMODE, 0, 0,
                    SMTO_ABORTIFHUNG | SMTO_NORMAL, 15, nullptr);
                dragOsMoveCancelled_ = true;
                BusyGuard g(*this);
                st = mover_.hideWindow(*item, &reason);
            }
            tracker_.markStowed(dragWindowHwnd_, mover_.isHidden(dragWindowHwnd_));
            if (st == win::MoveStatus::Ok) {
                dragHiddenByUs_ = true;
                if (GetForegroundWindow() == dragWindowHwnd_) {
                    fgAtHide_ = dragWindowHwnd_;
                }
                if (!dragSimulatedByTest_ && !dragOsMoveCancelled_) {
                    const win::WindowJournalEntry* he = mover_.findHidden(dragWindowHwnd_);
                    if (he && he->hideMethod == HideMethod::OffscreenSharedThumb) {
                        // Cancel OS SC_MOVE synchronously so an off-screen window (e.g. WPF) cannot be dragged back
                        // onto the monitor by one trailing mouse-move message.
                        SendMessageTimeoutW(dragWindowHwnd_, WM_CANCELMODE, 0, 0,
                            SMTO_ABORTIFHUNG | SMTO_NORMAL, 15, nullptr);
                        dragOsMoveCancelled_ = true;
                        if (isPrematurelyExposed(dragWindowHwnd_)) {
                            BusyGuard g(*this);
                            st = mover_.hideWindow(*item, &reason);
                            tracker_.markStowed(dragWindowHwnd_, mover_.isHidden(dragWindowHwnd_));
                        }
                    } else {
                        PostMessageW(dragWindowHwnd_, WM_CANCELMODE, 0, 0);
                        dragOsMoveCancelled_ = true;
                    }
                }
            } else {
                // Hide failed: abort drag cleanly rather than rendering a duplicate shrinking proxy over the real window.
                SD_LOG_WARN("drag", "Aborting drag because hideWindow failed (status=%d): %s",
                    static_cast<int>(st), reason.c_str());
                abortActiveDragCleanup(false);
                syncFlightOverlayAndCaptures();
                return false;
            }
        }
    } else if (!dragOsMoveCancelled_ && !dragController_.inStripZone() && dragWindowHwnd_ &&
               mover_.isHidden(dragWindowHwnd_) && dragController_.shrinkProgress() <= 0.01f) {
        const RectF curR = dragController_.currentDragRect();
        restoreOne(dragWindowHwnd_);
        dragHiddenByUs_ = false;
        if (fgAtHide_ == dragWindowHwnd_) fgAtHide_ = nullptr;
        const RectF& startExt = dragController_.startSpec().startWindowRect;
        const int dL = dragStartRawRect_.left - static_cast<int>(std::lround(startExt.left));
        const int dT = dragStartRawRect_.top - static_cast<int>(std::lround(startExt.top));
        SetWindowPos(dragWindowHwnd_, nullptr,
            static_cast<int>(std::lround(curR.left)) + dL,
            static_cast<int>(std::lround(curR.top)) + dT,
            dragStartRawRect_.width(), dragStartRawRect_.height(),
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        RECT updatedRc{};
        if (GetWindowRect(dragWindowHwnd_, &updatedRc)) {
            if (WindowItem* mut = model_.findWindowMutable(dragController_.draggedWindow())) {
                mut->originalRect = RectPx{ updatedRc.left, updatedRc.top, updatedRc.right, updatedRc.bottom };
            }
        }
    }

    if (syncOverlay) syncFlightOverlayAndCaptures();
    return true;
}

bool StageDeckApp::endWindowDrag(float screenX, float screenY) {
    if (!dragController_.isDragging() || !stripOverlay_) return false;
    mover_.restoreSnapAfterDrag();
    const double nowMs = stripOverlay_->currentClockMs();
    const bool droppedOnRightDock = rightDock_ && rightDock_->isEnabled() &&
        rightDock_->controller().isScreenPointInDropZone(screenX, screenY);
    if (rightDock_) rightDock_->setDragDropHover(false);
    if (droppedOnRightDock && dragWindowHwnd_ && IsWindow(dragWindowHwnd_)) {
        const HWND pinnedHwnd = dragWindowHwnd_;
        if (mover_.isHidden(pinnedHwnd)) restoreOne(pinnedHwnd);
        if (!dragWasMaximized_ && IsZoomed(pinnedHwnd)) ShowWindow(pinnedHwnd, SW_RESTORE);
        SetWindowPos(pinnedHwnd, nullptr,
            dragStartRawRect_.left, dragStartRawRect_.top,
            dragStartRawRect_.width(), dragStartRawRect_.height(),
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        if (WindowItem* mut = model_.findWindowMutable(dragController_.draggedWindow())) {
            mut->originalRect = dragStartRawRect_;
            refreshCachedVisualInfo(pinnedHwnd, mut);
        }
        const bool pinnedOk = pinWindowToRightDockShortcut(pinnedHwnd);
        dragController_.clear();
        model_.setDragTarget(std::nullopt);
        stripOverlay_->notifyDragEnd(screenX, screenY, nowMs);
        if (fgAtHide_ == pinnedHwnd) fgAtHide_ = nullptr;
        dragWindowHwnd_ = nullptr;
        dragHiddenByUs_ = false;
        dragOsMoveCancelled_ = false;
        dragEscSawDuringMove_ = false;
        dragMovedPastThreshold_ = false;
        dragTargetVisSlot_ = 0;
        lastDragOutcome_ = pinnedOk ? 5 : 3;
        syncFlightOverlayAndCaptures();
        if (pinnedOk) notifyUser(L"已保存到右侧快捷栏，点击图标即可一键打开或置前");
        return true;
    }
    stripOverlay_->notifyDragMove(screenX, screenY, nowMs);
    const GroupId hov = stripOverlay_->controller().hoveredGroupId();
    const std::optional<GroupId> hovOpt = (hov != 0) ? std::optional<GroupId>(hov) : std::nullopt;

    const auto& tokens = stripOverlay_->controller().config().layout;
    const float dpi = stripOverlay_->dpiScale();
    const RECT mon = stripOverlay_->monitorRect();
    const int monW = static_cast<int>(std::max<LONG>(1, mon.right - mon.left));
    const int monH = static_cast<int>(mon.bottom - mon.top);
    const int nextGroupCount = std::max(1, static_cast<int>(model_.strip().orderedGroupIds.size()) + 1);
    const auto nextGeom = core::computeSlotGeometry(monH, dpi, nextGroupCount, tokens, monW);
    const int liveScroll = stripOverlay_->controller().targetScroll();
    int insertIdx = 0;
    if (settings_.smoothGapShiftAndInsertAtGap) {
        const float relY = screenY - static_cast<float>(mon.top);
        insertIdx = core::DragController::computeGapInsertIndex(
            relY, nextGeom.top0, nextGeom.pitch,
            static_cast<int>(model_.strip().orderedGroupIds.size()),
            liveScroll);
    }
    const int visSlot = std::clamp(insertIdx - (insertIdx == 0 ? 0 : liveScroll),
        0, std::max(0, nextGeom.visibleCount - 1));
    dragTargetVisSlot_ = visSlot;
    const RectF adjustedSlotLocal = core::computeCardLayer(
        core::computeSlotBox(nextGeom, visSlot),
        dragController_.startSpec().startWindowRect.width(),
        dragController_.startSpec().startWindowRect.height(),
        0, 1, tokens);
    const RectF slot0Screen{
        adjustedSlotLocal.left + static_cast<float>(mon.left),
        adjustedSlotLocal.top + static_cast<float>(mon.top),
        adjustedSlotLocal.right + static_cast<float>(mon.left),
        adjustedSlotLocal.bottom + static_cast<float>(mon.top),
    };

    const RectF startExtBeforeEnd = dragController_.startSpec().startWindowRect;
    const bool stripVisForDrop = stripOverlay_->controller().isVisible();
    const float dropSlot0Tilt = stripVisForDrop ? stripOverlay_->controller().tilt() : 1.0f;
    const float dropSlot0SlideX = stripVisForDrop ? stripOverlay_->controller().slideX() : 0.0f;
    const core::DragDropDecision dec = dragController_.endDrag(
        screenX, screenY, hovOpt, slot0Screen, dropSlot0Tilt, nowMs, dropSlot0SlideX);
    model_.setDragTarget(std::nullopt);
    stripOverlay_->notifyDragEnd(screenX, screenY, nowMs);

    if (dec.action == core::DragDropAction::MergeIntoCard) {
        const HWND stowedHw = dragWindowHwnd_;
        stowDraggedWindowAtPreDragRect(stowedHw, dec.hwnd);
        model_.mergeWindowIntoGroup(dec.hwnd, dec.targetGroupId);
        transferForegroundAfterStow(stowedHw);
        if (!model_.stage().groupId.has_value()) {
            if (topBarOverlay_) topBarOverlay_->onStageEmptied();
        }
        lastDragOutcome_ = 1;
        stripOverlay_->setHideTopBadgeGroups({ dec.targetGroupId });
        syncStripDesktopContext();
        applyDesktopIconsVisibility();
        syncStrip();
        syncFlightOverlayAndCaptures();
        stripOverlay_->forceRedrawNow();
        SD_LOG_INFO("drag", "Drop merged hwnd=0x%llX into group=%llu",
            static_cast<unsigned long long>(dec.hwnd),
            static_cast<unsigned long long>(dec.targetGroupId));
        return true;
    }

    if (dec.action == core::DragDropAction::InsertNewCardAtSlot0) {
        const HWND stowedHw = dragWindowHwnd_;
        stowDraggedWindowAtPreDragRect(stowedHw, dec.hwnd);
        model_.splitWindowToNewStripAt(dec.hwnd, insertIdx);
        transferForegroundAfterStow(stowedHw);
        if (!model_.stage().groupId.has_value()) {
            if (topBarOverlay_) topBarOverlay_->onStageEmptied();
        }
        if (insertIdx == 0) {
            model_.setScrollIndex(0);
            stripOverlay_->setTargetScroll(0, true);
        }
        lastDragOutcome_ = 2;
        dragNewSlot0GroupId_ = model_.groupOfWindow(dec.hwnd).value_or(0);
        syncStripDesktopContext();
        applyDesktopIconsVisibility();
        syncStrip();
        syncFlightOverlayAndCaptures();
        stripOverlay_->forceRedrawNow();
        SD_LOG_INFO("drag", "Drop inserted new card at slot %d hwnd=0x%llX newGroup=%llu",
            insertIdx,
            static_cast<unsigned long long>(dec.hwnd),
            static_cast<unsigned long long>(dragNewSlot0GroupId_));
        return true;
    }

    if (dec.action == core::DragDropAction::MoveWindowOutside) {
        lastDragOutcome_ = 3;
        if (dragWindowHwnd_ && IsWindow(dragWindowHwnd_)) {
            if (mover_.isHidden(dragWindowHwnd_)) {
                restoreOne(dragWindowHwnd_);
            }
            if (dragSimulatedByTest_ || dragOsMoveCancelled_) {
                if (IsZoomed(dragWindowHwnd_)) {
                    ShowWindow(dragWindowHwnd_, SW_RESTORE);
                }
                const int dL = dragStartRawRect_.left - static_cast<int>(std::lround(startExtBeforeEnd.left));
                const int dT = dragStartRawRect_.top - static_cast<int>(std::lround(startExtBeforeEnd.top));
                SetWindowPos(dragWindowHwnd_, nullptr,
                    static_cast<int>(std::lround(dec.finalWindowRect.left)) + dL,
                    static_cast<int>(std::lround(dec.finalWindowRect.top)) + dT,
                    dragStartRawRect_.width(), dragStartRawRect_.height(),
                    SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            RECT newRc{};
            if (GetWindowRect(dragWindowHwnd_, &newRc)) {
                if (WindowItem* mut = model_.findWindowMutable(dec.hwnd)) {
                    mut->originalRect = RectPx{ newRc.left, newRc.top, newRc.right, newRc.bottom };
                    refreshCachedVisualInfo(dragWindowHwnd_, mut);
                }
            }
        }
        if (fgAtHide_ == dragWindowHwnd_) fgAtHide_ = nullptr;
        dragWindowHwnd_ = nullptr;
        dragHiddenByUs_ = false;
        dragOsMoveCancelled_ = false;
        dragEscSawDuringMove_ = false;
        dragMovedPastThreshold_ = false;
        dragTargetVisSlot_ = 0;
        syncFlightOverlayAndCaptures();
        SD_LOG_INFO("drag", "Drop outside moved window hwnd=0x%llX",
            static_cast<unsigned long long>(dec.hwnd));
        return true;
    }

    return false;
}

bool StageDeckApp::cancelWindowDrag() {
    if (!dragController_.isDragging() || !stripOverlay_) return false;
    mover_.restoreSnapAfterDrag();
    if (rightDock_) rightDock_->setDragDropHover(false);
    const double nowMs = stripOverlay_->currentClockMs();
    model_.setDragTarget(std::nullopt);
    stripOverlay_->notifyDragEnd(core::StripInputGate::kOutside, core::StripInputGate::kOutside, nowMs);

    if (dragWindowHwnd_ && IsWindow(dragWindowHwnd_) && !mover_.isHidden(dragWindowHwnd_)) {
        if (const WindowItem* item = model_.findWindow(dragController_.draggedWindow())) {
            tracker_.markStowed(dragWindowHwnd_, true);
            std::string reason;
            BusyGuard g(*this);
            mover_.hideWindow(*item, &reason);
            tracker_.markStowed(dragWindowHwnd_, mover_.isHidden(dragWindowHwnd_));
        }
    }

    const core::DragDropDecision dec = dragController_.cancelDrag(nowMs);
    lastDragOutcome_ = 4;
    syncFlightOverlayAndCaptures();
    SD_LOG_INFO("drag", "Drag cancelled hwnd=0x%llX returning to origin",
        static_cast<unsigned long long>(dec.hwnd));
    return true;
}

visual::StripOverlay* StageDeckApp::stripOverlayForStripZone(int screenX, int screenY) const noexcept {
    auto matchesOverlay = [&](visual::StripOverlay* ov) -> bool {
        if (!ov) return false;
        const RECT mon = ov->monitorRect();
        if (screenY < mon.top - 4 || screenY > mon.bottom + 4) return false;
        const auto& lay = ov->controller().config().layout;
        const float dpi = ov->dpiScale();
        const float zonePx = lay.stripZoneWidthDip * dpi;
        const float fx = static_cast<float>(screenX);
        if (lay.rightSide) {
            return fx >= static_cast<float>(mon.right) - zonePx && fx <= static_cast<float>(mon.right) + 4.0f;
        }
        return fx >= static_cast<float>(mon.left) - 4.0f && fx <= static_cast<float>(mon.left) + zonePx;
    };
    if (matchesOverlay(stripOverlay_.get())) return stripOverlay_.get();
    for (const auto& host : secondaryHosts_) {
        if (host && matchesOverlay(host->stripOverlay.get())) {
            return host->stripOverlay.get();
        }
    }
    return nullptr;
}

bool StageDeckApp::isCursorInsideStripZone(int screenX, int screenY) const noexcept {
    return stripOverlayForStripZone(screenX, screenY) != nullptr;
}

GroupId StageDeckApp::resolveStripCardMergeTarget(int screenX, int screenY, GroupId draggedGroupId) const {
    if (draggedGroupId == 0) return 0;
    visual::StripOverlay* ov = stripOverlayForStripZone(screenX, screenY);
    if (!ov || !ov->controller().isVisible()) return 0;

    auto isValidTarget = [&](GroupId gid) -> bool {
        if (gid == 0 || gid == draggedGroupId) return false;
        if (model_.stage().groupId == gid) return false;
        if (!model_.stripIndexOfGroup(gid).has_value()) return false;
        const Group* g = model_.findGroup(gid);
        return g && !g->windows.empty();
    };

    if (const auto hit = ov->hitTestCardAtScreenPoint(screenX, screenY); hit && isValidTarget(*hit)) {
        return *hit;
    }
    const GroupId hov = ov->controller().hoveredGroupId();
    if (isValidTarget(hov)) {
        return hov;
    }
    return 0;
}

void StageDeckApp::updateStripPullMergeTarget(double nowMs) {
    if (stripPull_.phase != StripPullState::Phase::Dragging || !stripOverlay_) return;
    const int sx = static_cast<int>(std::lround(stripPull_.cursorX));
    const int sy = static_cast<int>(std::lround(stripPull_.cursorY));
    const GroupId nextMergeTarget = stripPull_.insideStripZone
        ? resolveStripCardMergeTarget(sx, sy, stripPull_.groupId)
        : 0;
    if (nextMergeTarget == stripPull_.mergeTargetGroupId) return;
    stripPull_.mergeTargetGroupId = nextMergeTarget;
    model_.setDragTarget(nextMergeTarget != 0 ? std::optional<GroupId>(nextMergeTarget) : std::nullopt);
    const motion::MotionSpec mergeSpec = stripOverlay_->controller().config().reducedMotion
        ? motion::MotionSpec{ stripOverlay_->controller().config().motion.reducedMotionFadeMs,
            { 0.25f, 0.1f, 0.25f, 1.0f }, false, 1.0f }
        : motion::MotionSpec{ 120.0, { 0.20f, 0.90f, 0.30f, 1.0f }, false, 1.0f };
    stripPull_.mergeHoverAnim.animateTo(nextMergeTarget != 0 ? 1.0f : 0.0f, nowMs,
        mergeSpec, stripOverlay_->controller().config().motion.speedMultiplier);
}

RectF StageDeckApp::computePulledTopRectAt(
    float cursorX,
    float cursorY,
    float expandProgress,
    float mergeHoverProgress) const noexcept {
    if (stripPull_.layers.empty() || !stripOverlay_) return RectF{};
    const auto& topL = stripPull_.layers.back();
    const RECT mon = stripOverlay_->monitorRect();
    const float monW = static_cast<float>(std::max<LONG>(1, mon.right - mon.left));
    const float monH = static_cast<float>(std::max<LONG>(1, mon.bottom - mon.top));
    const float cardW = std::max(16.0f, topL.startCardRect.width());
    const float cardH = std::max(16.0f, topL.startCardRect.height());
    const float previewScale =
        (topL.destStageRect.width() > monW * 0.78f || topL.destStageRect.height() > monH * 0.78f) ? 0.62f : 1.0f;
    const float stagePrevW = std::max(cardW, topL.destStageRect.width() * previewScale);
    const float stagePrevH = std::max(cardH, topL.destStageRect.height() * previewScale);
    const float m = std::clamp(mergeHoverProgress, 0.0f, 1.0f);
    const float liftScale = 1.06f * (1.0f - m) + 0.94f * m;
    const float liftW = cardW * liftScale;
    const float liftH = cardH * liftScale;
    const float t = std::clamp(expandProgress, 0.0f, 1.0f);
    const float curW = liftW * (1.0f - t) + stagePrevW * t;
    const float curH = liftH * (1.0f - t) + stagePrevH * t;
    const float left = cursorX - curW * stripPull_.grabAnchorU;
    const float top = cursorY - curH * stripPull_.grabAnchorV;
    return RectF{ left, top, left + curW, top + curH };
}

std::vector<core::FlightRenderItem> StageDeckApp::buildStripPullRenderItems() const {
    std::vector<core::FlightRenderItem> out;
    if (stripPull_.phase == StripPullState::Phase::Idle || stripPull_.layers.empty()) return out;

    const int n = static_cast<int>(stripPull_.layers.size());
    const auto& topL = stripPull_.layers.back();
    RectF curTop{};
    float tExp = 0.0f;
    float mergeT = 0.0f;
    float curTilt = 0.0f;
    float curRadius = topL.startRadius;
    if (stripPull_.phase == StripPullState::Phase::Dragging) {
        tExp = std::clamp(stripPull_.expandAnim.value(), 0.0f, 1.0f);
        mergeT = std::clamp(stripPull_.mergeHoverAnim.value(), 0.0f, 1.0f) * (1.0f - tExp);
        curTop = computePulledTopRectAt(stripPull_.cursorX, stripPull_.cursorY, tExp, mergeT);
        curTilt = topL.startTilt * 0.25f * (1.0f - tExp);
        curRadius = topL.startRadius * (1.0f - tExp) + topL.destRadius * tExp;
    } else {
        const float rt = std::clamp(stripPull_.returnAnim.value(), 0.0f, 1.0f);
        const auto lerp = [](float a, float b, float k) { return a + (b - a) * k; };
        curTop = RectF{
            lerp(stripPull_.returnStartTopRect.left, topL.startCardRect.left, rt),
            lerp(stripPull_.returnStartTopRect.top, topL.startCardRect.top, rt),
            lerp(stripPull_.returnStartTopRect.right, topL.startCardRect.right, rt),
            lerp(stripPull_.returnStartTopRect.bottom, topL.startCardRect.bottom, rt),
        };
        curTilt = lerp(stripPull_.returnStartTilt, topL.startTilt, rt);
        curRadius = lerp(stripPull_.returnStartRadius, topL.startRadius, rt);
        tExp = 1.0f - rt;
    }

    const float baseCardW = std::max(1.0f, topL.startCardRect.width());
    const float baseCardH = std::max(1.0f, topL.startCardRect.height());
    const float sx = curTop.width() / baseCardW;
    const float sy = curTop.height() / baseCardH;
    const float topCx = (curTop.left + curTop.right) * 0.5f;
    const float topCy = (curTop.top + curTop.bottom) * 0.5f;
    const float origTopCx = (topL.startCardRect.left + topL.startCardRect.right) * 0.5f;
    const float origTopCy = (topL.startCardRect.top + topL.startCardRect.bottom) * 0.5f;

    out.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        const auto& lyr = stripPull_.layers[static_cast<size_t>(i)];
        RectF r = curTop;
        if (i + 1 < n) {
            const float relDx = ((lyr.startCardRect.left + lyr.startCardRect.right) * 0.5f - origTopCx) * sx;
            const float relDy = ((lyr.startCardRect.top + lyr.startCardRect.bottom) * 0.5f - origTopCy) * sy;
            const float lw = lyr.startCardRect.width() * sx;
            const float lh = lyr.startCardRect.height() * sy;
            r = RectF{
                topCx + relDx - lw * 0.5f,
                topCy + relDy - lh * 0.5f,
                topCx + relDx + lw * 0.5f,
                topCy + relDy + lh * 0.5f,
            };
        }
        core::FlightRenderItem it{};
        it.hwnd = lyr.hwnd;
        it.groupId = stripPull_.groupId;
        it.layerIndex = i;
        it.layerCount = n;
        it.role = core::FlightRole::Incoming;
        it.stage = core::FlightTrackStage::Flying;
        it.rect = r;
        it.tilt = curTilt;
        it.radius = curRadius;
        it.slideX = 0.0f;
        it.pivotOffsetX = 0.0f;
        it.opacity = 1.0f - 0.14f * mergeT;
        it.contentOpacity = lyr.contentOpacity;
        it.hasColorKey = lyr.hasColorKey;
        it.colorKeyRgb = lyr.colorKeyRgb;
        it.hasDwmShadow = lyr.hasDwmShadow;
        it.activateOnLand = (i + 1 == n);
        it.shadowRamp = 0.25f + 0.55f * tExp;
        out.push_back(it);
    }
    return out;
}

void StageDeckApp::clearStripPullState() {
    model_.setDragTarget(std::nullopt);
    stripPull_ = StripPullState{};
}

bool StageDeckApp::beginStripCardPull(
    GroupId groupId,
    std::vector<visual::CardLayerGeometry> startLayers,
    int screenX,
    int screenY) {
    if (!stripOverlay_ || !flightOverlay_) return false;
    if (opts_.dryRun || busy_ > 0 || shuttingDown_ || stagingPaused() || rescuePending() || !canHide() ||
        startupRecoveryBlock_ != win::StartupRecoveryBlock::None) {
        return false;
    }
    if (groupId == 0 || model_.stage().groupId == groupId || !model_.stripIndexOfGroup(groupId).has_value()) {
        return false;
    }
    const Group* grp = model_.findGroup(groupId);
    if (!grp || grp->windows.empty()) return false;

    for (WindowId wid : grp->windows) {
        const HWND hw = toHwnd(wid);
        const WindowItem* item = model_.findWindow(wid);
        if (!item || !hw || !IsWindow(hw) || IsHungAppWindow(hw) || item->flags.elevated || item->flags.excluded) {
            return false;
        }
    }

    clearStripPullState();
    if (flightController_.active() || dragController_.active()) {
        cancelActiveFlight("strip card pull started", 11);
    }

    auto* captures = stripOverlay_->captureService();
    const float defaultRadius = stripOverlay_->controller().config().layout.cardCornerRadiusDip * stripOverlay_->dpiScale();
    const int n = static_cast<int>(grp->windows.size());
    stripPull_.layers.reserve(grp->windows.size());
    for (int i = 0; i < n; ++i) {
        const WindowId wid = grp->windows[static_cast<size_t>(i)];
        const HWND hw = toHwnd(wid);
        const WindowItem* item = model_.findWindow(wid);
        if (captures && item && !item->flags.protectedContent && !captures->frame(hw)) {
            captures->captureSnapshotNow(hw, item->pid, 20);
        }
        const CachedVisualInfo vis = resolveVisualInfo(hw);
        const RectF destExt = visibleExtRectForWindow(hw, vis);

        RectF startRect = destExt;
        float startTilt = stripOverlay_->controller().isVisible() ? stripOverlay_->controller().tilt() : 1.0f;
        float startSlideX = stripOverlay_->controller().isVisible() ? stripOverlay_->controller().slideX() : 0.0f;
        float startPivotOffX = 0.0f;
        float startRadius = defaultRadius;
        for (const auto& lg : startLayers) {
            if (lg.hwnd == hw) {
                startRect = lg.screenRect;
                startTilt = lg.tilt;
                startSlideX = lg.slideX;
                startPivotOffX = lg.pivotOffsetX;
                startRadius = lg.radius;
                break;
            }
        }

        const bool translucent = vis.isUlw || vis.hasColorKey || (vis.lwaAlpha < 255);
        float contentOpacity = 1.0f;
        bool effColorKey = false;
        resolveFlightTranslucentParams(vis, captures, hw, contentOpacity, effColorKey);

        StripPullLayer lyr{};
        lyr.hwnd = wid;
        lyr.startCardRect = startRect;
        lyr.destStageRect = destExt;
        lyr.startRadius = startRadius;
        lyr.destRadius = vis.cornerRadius;
        lyr.startTilt = startTilt;
        lyr.startSlideX = startSlideX;
        lyr.startPivotOffsetX = startPivotOffX;
        lyr.contentOpacity = contentOpacity;
        lyr.hasColorKey = effColorKey;
        lyr.colorKeyRgb = vis.colorKeyRgb;
        lyr.hasDwmShadow = vis.hasDwmShadow;
        lyr.isTranslucent = translucent;
        lyr.isUlw = vis.isUlw;
        lyr.isMaximized = vis.isMaximized;
        stripPull_.layers.push_back(lyr);
    }

    stripPull_.phase = StripPullState::Phase::Dragging;
    stripPull_.groupId = groupId;
    stripPull_.cursorX = static_cast<float>(screenX);
    stripPull_.cursorY = static_cast<float>(screenY);
    const RectF& topR = stripPull_.layers.back().startCardRect;
    stripPull_.grabAnchorU = std::clamp((stripPull_.cursorX - topR.left) / std::max(1.0f, topR.width()), 0.12f, 0.88f);
    stripPull_.grabAnchorV = std::clamp((stripPull_.cursorY - topR.top) / std::max(1.0f, topR.height()), 0.12f, 0.88f);
    stripPull_.insideStripZone = isCursorInsideStripZone(screenX, screenY);
    stripPull_.expandAnim.snap(stripPull_.insideStripZone ? 0.0f : 1.0f);
    stripPull_.mergeTargetGroupId = 0;
    stripPull_.mergeHoverAnim.snap(0.0f);

    syncFlightOverlayAndCaptures();
    stripOverlay_->forceRedrawNow();
    SD_LOG_INFO("drag", "Begin strip pull group=%llu windows=%zu at (%d,%d)",
        static_cast<unsigned long long>(groupId), stripPull_.layers.size(), screenX, screenY);
    return true;
}

bool StageDeckApp::updateStripCardPullMove(int screenX, int screenY) {
    if (stripPull_.phase != StripPullState::Phase::Dragging || !stripOverlay_) return false;
    const double nowMs = stripOverlay_->currentClockMs();
    stripPull_.cursorX = static_cast<float>(screenX);
    stripPull_.cursorY = static_cast<float>(screenY);
    stripOverlay_->notifyStripPullPointer(screenX, screenY);
    for (auto& host : secondaryHosts_) {
        if (host && host->stripOverlay) {
            host->stripOverlay->notifyStripPullPointer(screenX, screenY);
        }
    }
    if (rightDock_ && rightDock_->isEnabled()) {
        rightDock_->setDragDropHover(rightDock_->controller().isScreenPointInDropZone(
            static_cast<float>(screenX), static_cast<float>(screenY)));
    }

    const bool nowInside = isCursorInsideStripZone(screenX, screenY);
    if (nowInside != stripPull_.insideStripZone) {
        stripPull_.insideStripZone = nowInside;
        const motion::MotionSpec pullSpec = stripOverlay_->controller().config().reducedMotion
            ? motion::MotionSpec{ stripOverlay_->controller().config().motion.reducedMotionFadeMs,
                { 0.25f, 0.1f, 0.25f, 1.0f }, false, 1.0f }
            : motion::MotionSpec{ 230.0, { 0.20f, 0.90f, 0.30f, 1.0f }, false, 1.0f };
        stripPull_.expandAnim.animateTo(nowInside ? 0.0f : 1.0f, nowMs,
            pullSpec, stripOverlay_->controller().config().motion.speedMultiplier);
    }

    updateStripPullMergeTarget(nowMs);

    syncFlightOverlayAndCaptures();
    return true;
}

bool StageDeckApp::endStripCardPull(int screenX, int screenY, bool cancelled) {
    if (stripPull_.phase != StripPullState::Phase::Dragging || !stripOverlay_ || !flightOverlay_) return false;
    const double nowMs = stripOverlay_->currentClockMs();
    stripPull_.cursorX = static_cast<float>(screenX);
    stripPull_.cursorY = static_cast<float>(screenY);
    stripOverlay_->notifyStripPullPointer(screenX, screenY);
    for (auto& host : secondaryHosts_) {
        if (host && host->stripOverlay) {
            host->stripOverlay->notifyStripPullPointer(screenX, screenY);
        }
    }

    auto startReturnToStrip = [&]() {
        const float curT = std::clamp(stripPull_.expandAnim.value(), 0.0f, 1.0f);
        const float curM = std::clamp(stripPull_.mergeHoverAnim.value(), 0.0f, 1.0f) * (1.0f - curT);
        stripPull_.returnStartTopRect = computePulledTopRectAt(stripPull_.cursorX, stripPull_.cursorY, curT, curM);
        stripPull_.mergeTargetGroupId = 0;
        model_.setDragTarget(std::nullopt);
        const auto& topL = stripPull_.layers.back();
        stripPull_.returnStartTilt = topL.startTilt * 0.25f * (1.0f - curT);
        stripPull_.returnStartRadius = topL.startRadius * (1.0f - curT) + topL.destRadius * curT;
        if (stripOverlay_->controller().config().reducedMotion) {
            clearStripPullState();
            syncStrip();
            syncFlightOverlayAndCaptures();
            stripOverlay_->forceRedrawNow();
            return true;
        }
        stripPull_.phase = StripPullState::Phase::ReturningToStrip;
        stripPull_.returnAnim.snap(0.0f);
        const motion::MotionSpec retSpec{ 190.0, { 0.22f, 1.0f, 0.36f, 1.0f }, false, 1.0f };
        stripPull_.returnAnim.animateTo(1.0f, nowMs, retSpec,
            stripOverlay_->controller().config().motion.speedMultiplier);
        syncFlightOverlayAndCaptures();
        return true;
    };

    const bool droppedOnRightDock = !cancelled && rightDock_ && rightDock_->isEnabled() &&
        rightDock_->controller().isScreenPointInDropZone(static_cast<float>(screenX), static_cast<float>(screenY));
    if (rightDock_) rightDock_->setDragDropHover(false);
    if (droppedOnRightDock) {
        if (const Group* pGrp = model_.findGroup(stripPull_.groupId); pGrp && !pGrp->windows.empty()) {
            if (pinWindowToRightDockShortcut(toHwnd(pGrp->windows.back()))) {
                notifyUser(L"已保存到右侧快捷栏，点击图标即可一键打开或置前");
            }
        }
        return startReturnToStrip();
    }

    const bool droppedInStrip = isCursorInsideStripZone(screenX, screenY);
    if (!cancelled && droppedInStrip) {
        const GroupId srcGid = stripPull_.groupId;
        const GroupId targetGid = resolveStripCardMergeTarget(screenX, screenY, srcGid);
        if (targetGid != 0) {
            const Group* srcGrp = model_.findGroup(srcGid);
            const Group* tgtGrp = model_.findGroup(targetGid);
            if (srcGrp && tgtGrp && !srcGrp->windows.empty()) {
                const std::vector<WindowId> srcWids = srcGrp->windows;
                size_t mergedCount = 0;
                for (WindowId wid : srcWids) {
                    if (model_.mergeWindowIntoGroup(wid, targetGid)) {
                        ++mergedCount;
                    }
                }
                if (mergedCount > 0) {
                    clearStripPullState();
                    lastDragOutcome_ = 1;
                    syncStripDesktopContext();
                    applyDesktopIconsVisibility();
                    syncStrip();
                    stripOverlay_->triggerBadgeFadeIn(targetGid);
                    for (auto& host : secondaryHosts_) {
                        if (host && host->stripOverlay) {
                            host->stripOverlay->triggerBadgeFadeIn(targetGid);
                        }
                    }
                    syncFlightOverlayAndCaptures();
                    stripOverlay_->forceRedrawNow();
                    for (auto& host : secondaryHosts_) {
                        if (host && host->stripOverlay) {
                            host->stripOverlay->forceRedrawNow();
                        }
                    }
                    SD_LOG_INFO("drag", "Strip card merge: group=%llu (%zu windows) -> targetGroup=%llu",
                        static_cast<unsigned long long>(srcGid),
                        mergedCount,
                        static_cast<unsigned long long>(targetGid));
                    return true;
                }
            }
        }
    }

    if (cancelled || droppedInStrip) {
        SD_LOG_INFO("drag", "Strip pull returning to strip group=%llu cancelled=%d",
            static_cast<unsigned long long>(stripPull_.groupId), cancelled ? 1 : 0);
        return startReturnToStrip();
    }

    const GroupId pulledGroupId = stripPull_.groupId;
    const Group* grp = model_.findGroup(pulledGroupId);
    if (!grp || grp->windows.empty()) {
        clearStripPullState();
        syncFlightOverlayAndCaptures();
        return false;
    }

    for (WindowId wid : grp->windows) {
        const HWND hw = toHwnd(wid);
        const WindowItem* item = model_.findWindow(wid);
        if (!item || !hw || !IsWindow(hw) || IsHungAppWindow(hw) || item->flags.elevated || item->flags.excluded) {
            return startReturnToStrip();
        }
    }

    const HWND inTopHwnd = toHwnd(grp->windows.back());
    const uint64_t tx = ++nextHandoffTransaction_;
    bool skipFgGate = false;
#ifdef STAGEDECK_TEST_HOOKS
    skipFgGate = opts_.testIsolatedNoFg;
#endif
    const bool inTopWasHidden = mover_.isHidden(inTopHwnd);
    const HWND curFgBeforePull = GetForegroundWindow();
    const bool alreadyFgHidden = inTopWasHidden && curFgBeforePull && isSameOrOwnedBy(curFgBeforePull, inTopHwnd);
    bool usePendingHandoff = false;
    if (!skipFgGate) {
        if (inTopWasHidden && !alreadyFgHidden) {
            if (!beginPendingHandoff(inTopHwnd, tx)) {
                SD_LOG_WARN("drag", "Strip pull foreground handoff refused tx=%llu target=0x%llX reason=%d",
                    static_cast<unsigned long long>(tx),
                    static_cast<unsigned long long>(grp->windows.back()),
                    static_cast<int>(lastHandoffEnd_));
                notifyUser(L"没能把这个窗口拖到前台，请再试一次");
                return startReturnToStrip();
            }
            usePendingHandoff = true;
        } else if (!inTopWasHidden && !SetForegroundWindow(resolveEffectiveActivationTarget(inTopHwnd))) {
            SD_LOG_WARN("drag", "Strip pull SetForegroundWindow refused target=0x%llX",
                static_cast<unsigned long long>(grp->windows.back()));
            notifyUser(L"没能把这个窗口拖到前台，请再试一次");
            return startReturnToStrip();
        }
    }

    // Build floating start rects matching current cursor preview cleanly for C0 handoff into FlightController.
    const auto curRenderItems = buildStripPullRenderItems();
    const std::optional<GroupId> curStageGid = model_.stage().groupId;
    const bool mergingIntoActiveStage = curStageGid.has_value() && (*curStageGid != pulledGroupId);

    // Work area on target monitor for clamping dropped non-maximized window at cursor drop position.
    RECT monWork = stripOverlay_->monitorRect();
    if (HMONITOR hm = MonitorFromPoint(POINT{ screenX, screenY }, MONITOR_DEFAULTTONEAREST)) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hm, &mi)) {
            monWork = mi.rcWork;
        }
    }

    const std::vector<WindowId> pulledWids = grp->windows;
    const int n = static_cast<int>(pulledWids.size());
    std::vector<core::FlightWindowSpec> incomingSpecs;
    incomingSpecs.reserve(pulledWids.size());
    std::unordered_map<HWND, ChromiumWakeWatch> nextWatches;
    std::unordered_map<WindowId, RectPx> nextPulledRects;
    const int64_t clickQpc = handoffNow();
    const int64_t fgQpcNow = pendingHandoff_.confirmed() ? clickQpc : 0;
    const auto* captures = stripOverlay_->captureService();
    const GroupId targetGroupId = mergingIntoActiveStage ? *curStageGid : pulledGroupId;

    for (int i = 0; i < n; ++i) {
        const WindowId wid = pulledWids[static_cast<size_t>(i)];
        const HWND hw = toHwnd(wid);
        const WindowItem* item = model_.findWindow(wid);
        const StripPullLayer& lyr = stripPull_.layers[static_cast<size_t>(std::min<int>(i, static_cast<int>(stripPull_.layers.size()) - 1))];

        RectF startRect = lyr.startCardRect;
        float startTilt = lyr.startTilt * 0.25f;
        float startRadius = lyr.startRadius;
        for (const auto& ri : curRenderItems) {
            if (ri.hwnd == wid) {
                startRect = ri.rect;
                startTilt = ri.tilt;
                startRadius = ri.radius;
                break;
            }
        }

        RectF destExt = lyr.destStageRect;
        if (mergingIntoActiveStage && (i + 1 == n) && !lyr.isMaximized && item) {
            // Place pulled non-maximized top window right where the user dropped it, clamped within work area.
            const float extW = std::max(120.0f, lyr.destStageRect.width());
            const float extH = std::max(80.0f, lyr.destStageRect.height());
            const float workW = static_cast<float>(std::max<LONG>(1, monWork.right - monWork.left));
            const float workH = static_cast<float>(std::max<LONG>(1, monWork.bottom - monWork.top));
            float newLeft = static_cast<float>(screenX) - extW * stripPull_.grabAnchorU;
            float newTop = static_cast<float>(screenY) - extH * stripPull_.grabAnchorV;
            newLeft = (extW >= workW)
                ? static_cast<float>(monWork.left)
                : std::clamp(newLeft, static_cast<float>(monWork.left), static_cast<float>(monWork.right) - extW);
            newTop = (extH >= workH)
                ? static_cast<float>(monWork.top)
                : std::clamp(newTop, static_cast<float>(monWork.top), static_cast<float>(monWork.bottom) - extH);
            destExt = RectF{ newLeft, newTop, newLeft + extW, newTop + extH };

            const int dL = item->originalRect.left - static_cast<int>(std::lround(lyr.destStageRect.left));
            const int dT = item->originalRect.top - static_cast<int>(std::lround(lyr.destStageRect.top));
            const int rawW = item->originalRect.width();
            const int rawH = item->originalRect.height();
            if (rawW > 0 && rawH > 0) {
                const int rawL = static_cast<int>(std::lround(destExt.left)) + dL;
                const int rawT = static_cast<int>(std::lround(destExt.top)) + dT;
                nextPulledRects[wid] = RectPx{ rawL, rawT, rawL + rawW, rawT + rawH };
            }
        }

        core::FlightWindowSpec spec{};
        spec.hwnd = wid;
        spec.groupId = targetGroupId;
        spec.layerIndex = i;
        spec.layerCount = n;
        spec.isTopOfGroup = (i + 1 == n);
        spec.isTranslucent = lyr.isTranslucent;
        spec.isUlw = lyr.isUlw;
        spec.isMaximized = lyr.isMaximized;
        spec.hasDwmShadow = lyr.hasDwmShadow;
        spec.activateOnLand = (i + 1 == n);
        spec.contentOpacity = lyr.contentOpacity;
        spec.hasColorKey = lyr.hasColorKey;
        spec.colorKeyRgb = lyr.colorKeyRgb;
        spec.startRect = startRect;
        spec.destRect = destExt;
        spec.startTilt = startTilt;
        spec.destTilt = 0.0f;
        spec.startRadius = startRadius;
        spec.destRadius = lyr.destRadius;
        spec.startSlideX = 0.0f;
        spec.destSlideX = 0.0f;
        spec.startPivotOffsetX = 0.0f;
        spec.destPivotOffsetX = 0.0f;
        incomingSpecs.push_back(spec);

        if (item && item->flags.isChromium && captures) {
            const auto stats = captures->frameStats(hw);
            nextWatches[hw] = ChromiumWakeWatch{ stats.frameSeq, clickQpc, fgQpcNow, false };
        }
    }

    if (mergingIntoActiveStage) {
        if (!model_.findGroup(*curStageGid)) {
            if (usePendingHandoff) endPendingHandoff(HandoffEnd::Error);
            return startReturnToStrip();
        }
        for (WindowId wid : pulledWids) {
            if (!model_.mergeWindowIntoGroup(wid, *curStageGid)) {
                if (usePendingHandoff) endPendingHandoff(HandoffEnd::Error);
                return startReturnToStrip();
            }
        }
    } else {
        if (!model_.activateGroup(pulledGroupId)) {
            if (usePendingHandoff) endPendingHandoff(HandoffEnd::Error);
            return startReturnToStrip();
        }
    }

    chromiumWatches_ = std::move(nextWatches);
    pendingPulledRawRects_ = std::move(nextPulledRects);

    clearStripPullState();
    syncStripDesktopContext();
    applyDesktopIconsVisibility();

    std::unordered_set<GroupId> preExcluded{ targetGroupId };
    for (const auto& item : flightController_.buildRenderList()) preExcluded.insert(item.groupId);
    stripOverlay_->setExcludedGroups(preExcluded);
    syncStrip();

    flightController_.startTransition(tx, nowMs, incomingSpecs, {});
    activeIncomingTx_ = tx;
    activeIncomingHasPending_ = usePendingHandoff;
    lastFlightCancelReason_ = 0;
    syncFlightOverlayAndCaptures();
    stripOverlay_->forceRedrawNow();

    SD_LOG_INFO("drag", "Pulled strip group=%llu into %s (targetGroup=%llu, windows=%zu, tx=%llu)",
        static_cast<unsigned long long>(pulledGroupId),
        mergingIntoActiveStage ? "current_stage" : "empty_stage",
        static_cast<unsigned long long>(targetGroupId),
        pulledWids.size(),
        static_cast<unsigned long long>(tx));
    return true;
}

#ifdef STAGEDECK_TEST_HOOKS
LRESULT StageDeckApp::testClickGroup(WPARAM wp, LPARAM lp) {
    if (!stripOverlay_) return 0;
    GroupId gid = static_cast<GroupId>(wp);
    if (gid == 0 && lp != 0) {
        const auto found = model_.groupOfWindow(static_cast<WindowId>(reinterpret_cast<uintptr_t>(reinterpret_cast<HWND>(lp))));
        if (!found) return 0;
        gid = *found;
    }
    if (gid == 0) return 0;
    return stripOverlay_->injectTestClickGroup(gid) ? 1 : 0;
}

LRESULT StageDeckApp::testFlightQuery(int key, LPARAM lp) const {
    switch (key) {
    case 1: return flightController_.active() ? 1 : 0;
    case 2: return static_cast<LRESULT>(flightController_.trackCount());
    case 3: return reinterpret_cast<LRESULT>(flightOverlay_ ? flightOverlay_->hwnd() : nullptr);
    case 4: return (flightOverlay_ && flightOverlay_->isShown()) ? 1 : 0;
    case 5: return static_cast<LRESULT>(lastHandoffCompletedTx_);
    case 6: return static_cast<LRESULT>(lastFlightCancelReason_);
    case 7: return static_cast<LRESULT>(model_.stage().groupId.value_or(0));
    case 8: return static_cast<LRESULT>(model_.strip().orderedGroupIds.size());
    case 9: return static_cast<LRESULT>(model_.strip().scrollIndex);
    case 10: return static_cast<LRESULT>(flightOverlay_ ? flightOverlay_->drawCount() : 0);
    case 11: return static_cast<LRESULT>(lastChromiumNewFrameLatencyMs_);
    case 12: return static_cast<LRESULT>(lastChromiumFgToNewFrameMs_);
    case 13: {
        const auto g = model_.groupOfWindow(static_cast<WindowId>(reinterpret_cast<uintptr_t>(reinterpret_cast<HWND>(lp))));
        return static_cast<LRESULT>(g.value_or(0));
    }
    case 14: return flightController_.isWindowWaitingHandoff(
        static_cast<WindowId>(reinterpret_cast<uintptr_t>(reinterpret_cast<HWND>(lp)))) ? 1 : 0;
    default: return -1;
    }
}

LRESULT StageDeckApp::testDragQuery(int key, LPARAM lp) const {
    (void)lp;
    switch (key) {
    case 1: return static_cast<LRESULT>(dragController_.phase());
    case 2: return dragController_.inStripZone() ? 1 : 0;
    case 3: return static_cast<LRESULT>(std::lround(dragController_.shrinkProgress() * 1000.0f));
    case 4: return static_cast<LRESULT>(std::lround(dragController_.currentDragRect().left));
    case 5: return static_cast<LRESULT>(std::lround(dragController_.currentDragRect().top));
    case 6: return static_cast<LRESULT>(std::lround(dragController_.currentDragRect().width()));
    case 7: return static_cast<LRESULT>(std::lround(dragController_.currentDragRect().height()));
    case 8: return static_cast<LRESULT>(dragController_.hoveredCardGroup().value_or(0));
    case 9: return static_cast<LRESULT>(lastDragOutcome_);
    case 10: return dragController_.isMergeIconHidden() ? 1 : 0;
    case 11: {
        const GroupId gid = static_cast<GroupId>(lp);
        if (const Group* g = model_.findGroup(gid)) return static_cast<LRESULT>(g->windows.size());
        return 0;
    }
    case 12: {
        if (!model_.strip().orderedGroupIds.empty()) {
            return static_cast<LRESULT>(model_.strip().orderedGroupIds.front());
        }
        return 0;
    }
    case 13: {
        if (!stripOverlay_) return 200;
        const auto& g = stripOverlay_->controller().slotGeometry();
        const RectF box = core::computeSlotBox(g, static_cast<int>(lp));
        return static_cast<LRESULT>(std::lround(
            static_cast<float>(stripOverlay_->monitorRect().top) + (box.top + box.bottom) * 0.5f));
    }
    case 14: return static_cast<LRESULT>(stripPull_.mergeTargetGroupId);
    case 15: {
        if (!stripOverlay_) return 180;
        const auto& g = stripOverlay_->controller().slotGeometry();
        return static_cast<LRESULT>(std::lround(
            static_cast<float>(stripOverlay_->monitorRect().left) + g.leftPx + g.cardMaxW * 0.5f));
    }
    default: return -1;
    }
}

LRESULT StageDeckApp::testTopBarQuery(int key, LPARAM lp) const {
    if (!topBarOverlay_) return -1;
    const auto& ctrl = topBarOverlay_->controller();
    switch (key) {
    case 1: return reinterpret_cast<LRESULT>(topBarOverlay_->barHwnd());
    case 2: return reinterpret_cast<LRESULT>(topBarOverlay_->popupHwnd());
    case 3: return ctrl.isBarVisible() ? 1 : 0;
    case 4: return static_cast<LRESULT>(ctrl.openPopup());
    case 5: return static_cast<LRESULT>(ctrl.pendingConfirmAction());
    case 6: return static_cast<LRESULT>(topBarOverlay_->lastExecutedAction());
    case 7: return static_cast<LRESULT>(topBarOverlay_->lastExecutedActionParam());
    case 8: return ctrl.useDarkForeground() ? 1 : 0;
    case 9: return ctrl.foregroundIsDesktop() ? 1 : 0;
    case 10: return static_cast<LRESULT>(ctrl.leftItems().size());
    case 11: return static_cast<LRESULT>(ctrl.rightItems().size());
    case 12:
    case 13: {
        const auto targetId = static_cast<core::TopBarHitId>(lp);
        for (const auto& item : ctrl.leftItems()) {
            if (item.id == targetId) {
                const float v = (key == 12)
                    ? (item.rect.left + item.rect.right) * 0.5f
                    : (item.rect.top + item.rect.bottom) * 0.5f;
                return static_cast<LRESULT>(std::lround(v));
            }
        }
        for (const auto& item : ctrl.rightItems()) {
            if (item.id == targetId) {
                const float v = (key == 12)
                    ? (item.rect.left + item.rect.right) * 0.5f
                    : (item.rect.top + item.rect.bottom) * 0.5f;
                return static_cast<LRESULT>(std::lround(v));
            }
        }
        return -1;
    }
    case 14: {
        const auto& rows = ctrl.popupLayout().rows;
        const size_t idx = static_cast<size_t>(lp);
        if (idx >= rows.size()) return -1;
        const int cx = static_cast<int>(std::lround((rows[idx].rect.left + rows[idx].rect.right) * 0.5f));
        const int cy = static_cast<int>(std::lround((rows[idx].rect.top + rows[idx].rect.bottom) * 0.5f));
        return static_cast<LRESULT>((cx << 16) | (cy & 0xFFFF));
    }
    case 15: return static_cast<LRESULT>(ctrl.popupLayout().rows.size());
    case 16: return static_cast<LRESULT>(ctrl.popupLayout().calendarCells.size());
    case 17: return static_cast<LRESULT>(topBarOverlay_->barPaintCount());
    case 18: return static_cast<LRESULT>(topBarOverlay_->popupPaintCount());
    case 19: {
        for (const auto& item : ctrl.rightItems()) {
            if (item.id == core::TopBarHitId::ResourceMonitor) {
                return item.alertHighlight ? 1 : 0;
            }
        }
        return 0;
    }
    case 20: return static_cast<LRESULT>(ctrl.metrics().volumePercent);
    case 21: return ctrl.metrics().volumeMuted ? 1 : 0;
    case 22: return ctrl.metrics().isChineseIme ? 1 : 0;
    case 23: return static_cast<LRESULT>(ctrl.popupLayout().calYear * 100 + ctrl.popupLayout().calMonth);
    default: return -1;
    }
}
#endif

} // namespace stagedeck::app
