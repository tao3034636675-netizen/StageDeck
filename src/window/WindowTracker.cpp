#include "window/WindowTracker.h"

#include "common/LayoutTokens.h"
#include "common/Logger.h"
#include "common/Utf8.h"
#include "window/RecoveryJournal.h"

#include <dwmapi.h>
#include <objbase.h>
#include <psapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <propsys.h>
#include <propkey.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <mutex>

namespace stagedeck::win {

namespace {

// Thread-local dispatch pointer for SetWinEventHook callback on tracker thread.
thread_local WindowTracker* g_activeTracker = nullptr;

std::wstring toLower(std::wstring s) {
    for (auto& ch : s) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return s;
}

std::wstring extractFilenameLower(const std::wstring& path) {
    if (path.empty()) return {};
    const size_t pos = path.find_last_of(L"\\/");
    return toLower((pos == std::wstring::npos) ? path : path.substr(pos + 1));
}

struct TokenPrivilegeInfo {
    bool elevated = false;
    DWORD integrityRid = SECURITY_MANDATORY_MEDIUM_RID;
    bool accessDenied = false;
};

TokenPrivilegeInfo queryTokenPrivilegeFromHandle(HANDLE hProc) noexcept {
    TokenPrivilegeInfo out{};
    HANDLE hTok = nullptr;
    if (OpenProcessToken(hProc, TOKEN_QUERY, &hTok)) {
        TOKEN_ELEVATION te{};
        DWORD cb = 0;
        if (GetTokenInformation(hTok, TokenElevation, &te, sizeof(te), &cb)) {
            out.elevated = (te.TokenIsElevated != 0);
        }
        BYTE ilBuf[sizeof(TOKEN_MANDATORY_LABEL) + 64]{};
        DWORD ilCb = sizeof(ilBuf);
        if (GetTokenInformation(hTok, TokenIntegrityLevel, ilBuf, ilCb, &ilCb)) {
            auto* tml = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(ilBuf);
            const DWORD count = *GetSidSubAuthorityCount(tml->Label.Sid);
            if (count > 0) {
                out.integrityRid = *GetSidSubAuthority(tml->Label.Sid, count - 1);
                if (out.integrityRid >= SECURITY_MANDATORY_HIGH_RID) {
                    out.elevated = true;
                }
            }
        }
        CloseHandle(hTok);
    } else if (GetLastError() == ERROR_ACCESS_DENIED) {
        out.elevated = true;
        out.integrityRid = SECURITY_MANDATORY_SYSTEM_RID;
        out.accessDenied = true;
    }
    return out;
}

const TokenPrivilegeInfo& selfPrivilegeInfo() noexcept {
    static const TokenPrivilegeInfo kSelf = queryTokenPrivilegeFromHandle(GetCurrentProcess());
    return kSelf;
}

bool queryElevationFromHandle(HANDLE hProc) noexcept {
    const TokenPrivilegeInfo info = queryTokenPrivilegeFromHandle(hProc);
    return info.elevated || info.accessDenied;
}

bool queryRequiresHigherPrivilegeThanSelf(HANDLE hProc) noexcept {
    const TokenPrivilegeInfo target = queryTokenPrivilegeFromHandle(hProc);
    if (target.accessDenied) return true;
    const TokenPrivilegeInfo& self = selfPrivilegeInfo();
    return WindowTracker::isPrivilegeBlocked(
        target.elevated, target.integrityRid, self.elevated, self.integrityRid);
}

std::wstring queryImagePathFromHandle(HANDLE hProc) {
    wchar_t stackBuf[1024];
    DWORD len = static_cast<DWORD>(std::size(stackBuf));
    if (QueryFullProcessImageNameW(hProc, 0, stackBuf, &len)) {
        return std::wstring(stackBuf, len);
    }
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        std::wstring path(32768, L'\0');
        len = static_cast<DWORD>(path.size());
        if (QueryFullProcessImageNameW(hProc, 0, path.data(), &len)) {
            path.resize(len);
            return path;
        }
    }
    return {};
}

struct ProcessInfo {
    uint64_t start = 0;
    std::wstring path;
    std::wstring fileLower;
    bool elevated = false;
};

struct ProcessCache {
    std::mutex mtx;
    std::unordered_map<DWORD, ProcessInfo> byPid;
};

ProcessCache& processCache() {
    static ProcessCache c;
    return c;
}

// Path and elevation never change during a process lifetime, so they are cached; the start time is compared on every
// lookup because Windows recycles PIDs. A process whose start time or path cannot be read is never cached.
ProcessInfo lookupProcess(DWORD pid) {
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) {
        ProcessInfo info{};
        info.elevated = (GetLastError() == ERROR_ACCESS_DENIED);
        return info;
    }

    uint64_t start = 0;
    FILETIME ct{}, et{}, kt{}, ut{};
    if (GetProcessTimes(hProc, &ct, &et, &kt, &ut)) {
        ULARGE_INTEGER u{};
        u.LowPart = ct.dwLowDateTime;
        u.HighPart = ct.dwHighDateTime;
        start = u.QuadPart;
    }
    const bool haveStart = (start != 0);
    ProcessCache& cache = processCache();
    if (haveStart) {
        std::lock_guard<std::mutex> lock(cache.mtx);
        auto it = cache.byPid.find(pid);
        if (it != cache.byPid.end() && it->second.start == start) {
            CloseHandle(hProc);
            return it->second;
        }
    }

    ProcessInfo info{};
    info.start = start;
    info.path = queryImagePathFromHandle(hProc);
    info.fileLower = extractFilenameLower(info.path);
    info.elevated = queryRequiresHigherPrivilegeThanSelf(hProc);
    CloseHandle(hProc);

    if (haveStart && !info.path.empty()) {
        std::lock_guard<std::mutex> lock(cache.mtx);
        if (cache.byPid.size() > 512) cache.byPid.clear();
        cache.byPid[pid] = info;
    }
    return info;
}

// The allow-list admits windows matching explicit HWND/PID (with start-time check) or dynamic process names / "*".
bool isOutsideAllowList(const WindowTrackerConfig& cfg, HWND hwnd, DWORD pid, bool* outNeedsProcMatch = nullptr) {
    if (outNeedsProcMatch) *outNeedsProcMatch = false;
    if (cfg.allowedHwnds.empty() && cfg.allowedPids.empty() && cfg.allowedProcessNames.empty()) return false;
    const bool inExplicit = (cfg.allowedHwnds.find(hwnd) != cfg.allowedHwnds.end()) ||
        (cfg.allowedPids.find(pid) != cfg.allowedPids.end());
    if (inExplicit) {
        auto it = cfg.allowedPidStart.find(pid);
        if (it == cfg.allowedPidStart.end() || it->second == 0) return true;
        uint64_t start = 0;
        return !getProcessCreationTime64(pid, start) || start != it->second;
    }
    if (!cfg.allowedProcessNames.empty()) {
        if (outNeedsProcMatch) *outNeedsProcMatch = true;
        return false;
    }
    return true;
}

bool matchesAllowedProcessName(const WindowTrackerConfig& cfg, const std::wstring& procFileLower) {
    for (const auto& allowed : cfg.allowedProcessNames) {
        if (allowed == L"*") return true;
        if (procFileLower == allowed) return true;
        if (procFileLower.size() == allowed.size() + 4 &&
            procFileLower.compare(0, allowed.size(), allowed) == 0 &&
            procFileLower.compare(allowed.size(), 4, L".exe") == 0) {
            return true;
        }
    }
    return false;
}

struct FlagScope {
    bool& flag;
    explicit FlagScope(bool& f) : flag(f) { flag = true; }
    ~FlagScope() { flag = false; }
    FlagScope(const FlagScope&) = delete;
    FlagScope& operator=(const FlagScope&) = delete;
};

std::wstring queryWindowAumid(HWND hwnd) {
    IPropertyStore* rawStore = nullptr;
    if (FAILED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&rawStore))) || !rawStore) {
        return {};
    }
    std::wstring result;
    PROPVARIANT pv{};
    PropVariantInit(&pv);
    if (SUCCEEDED(rawStore->GetValue(PKEY_AppUserModel_ID, &pv))) {
        if (pv.vt == VT_LPWSTR && pv.pwszVal) {
            result = pv.pwszVal;
        }
        PropVariantClear(&pv);
    }
    rawStore->Release();
    return result;
}

bool isBuiltinExcludedProcess(const std::wstring& filenameLower) {
    static const wchar_t* const kSysProcs[] = {
        L"searchhost.exe",
        L"searchapp.exe",
        L"startmenuexperiencehost.exe",
        L"shellexperiencehost.exe",
        L"textinputhost.exe",
        L"lockapp.exe",
        L"screenclippinghost.exe",
        L"ctfmon.exe",
        L"tabtip.exe",
        L"sihost.exe",
        L"dwm.exe",
        L"widgets.exe",
        L"widgetservice.exe",
    };
    for (const auto* p : kSysProcs) {
        if (filenameLower == p) return true;
    }
    return false;
}

bool isBuiltinExcludedClass(const std::wstring& cls) {
    static const wchar_t* const kSysClasses[] = {
        L"Progman",
        L"WorkerW",
        L"Shell_TrayWnd",
        L"Shell_SecondaryTrayWnd",
        L"NotifyIconOverflowWindow",
        L"TopLevelWindowForOverflowXamlIsland",
        L"XamlExplorerHostIslandWindow",
        L"Shell_InputSwitchTopLevelWindow",
        L"ControlCenterWindow",
        L"TaskSwitcherWnd",
        L"TaskListThumbnailWnd",
        L"MultitaskingViewFrame",
        L"ForegroundStaging",
        L"Windows.UI.Core.CoreWindow",
        L"IME",
        L"MSCTFIME UI",
        L"EdgeUiInputTopWndClass",
        L"EdgeUiInputWndClass",
        L"WindowsScreenSaverClass",
    };
    for (const auto* c : kSysClasses) {
        if (cls == c) return true;
    }
    if (cls.rfind(L"StageDeck", 0) == 0) return true;
    return false;
}

bool checkFullscreenCoverage(HWND hwnd, const RECT& frameRect, DWORD style) {
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!mon) return false;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;

    const bool coversMonitor =
        frameRect.left <= mi.rcMonitor.left &&
        frameRect.top <= mi.rcMonitor.top &&
        frameRect.right >= mi.rcMonitor.right &&
        frameRect.bottom >= mi.rcMonitor.bottom;
    if (!coversMonitor) return false;

    QUERY_USER_NOTIFICATION_STATE quns{};
    if (SUCCEEDED(SHQueryUserNotificationState(&quns))) {
        if (quns == QUNS_RUNNING_D3D_FULL_SCREEN && GetForegroundWindow() == hwnd) {
            return true;
        }
    }

    const bool zoomed = (IsZoomed(hwnd) != FALSE);
    const bool hasCaption = (style & WS_CAPTION) == WS_CAPTION;
    const bool workSmallerThanMonitor =
        (mi.rcWork.left > mi.rcMonitor.left) ||
        (mi.rcWork.top > mi.rcMonitor.top) ||
        (mi.rcWork.right < mi.rcMonitor.right) ||
        (mi.rcWork.bottom < mi.rcMonitor.bottom);

    if (!zoomed) {
        return true;
    }
    // Maximized window on a monitor with auto-hide taskbar or no taskbar (rcWork == rcMonitor):
    // frameless apps (WeChat/QQ/Electron) lack WS_CAPTION but still keep WS_SYSMENU/WS_THICKFRAME/WS_MINIMIZEBOX.
    if (!hasCaption) {
        if (workSmallerThanMonitor) return true;
        const bool looksLikeNormalApp = (style & (WS_SYSMENU | WS_MINIMIZEBOX | WS_THICKFRAME)) != 0;
        return !looksLikeNormalApp;
    }
    return false;
}

} // namespace

WindowTracker::~WindowTracker() {
    stop();
}

void WindowTracker::setConfig(WindowTrackerConfig config) {
    for (auto& p : config.excludedProcesses) p = toLower(p);
    for (auto& p : config.allowedProcessNames) p = toLower(p);
    config_ = std::move(config);
}

void WindowTracker::updateExcludedProcessesLive(std::vector<std::wstring> excludedLower) {
    for (auto& p : excludedLower) p = toLower(p);
    config_.excludedProcesses = std::move(excludedLower);
    if (running_ && !draining_) refreshAll();
}

bool WindowTracker::isProcessElevated(DWORD pid) {
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    const bool elevated = queryElevationFromHandle(hProc);
    CloseHandle(hProc);
    return elevated;
}

bool WindowTracker::isCurrentProcessElevated() noexcept {
    const TokenPrivilegeInfo& self = selfPrivilegeInfo();
    return self.elevated && self.integrityRid >= SECURITY_MANDATORY_HIGH_RID;
}

bool WindowTracker::isPrivilegeBlocked(
    bool targetElevated, DWORD targetIntegrityRid,
    bool selfElevated, DWORD selfIntegrityRid) noexcept {
    if (!selfElevated || selfIntegrityRid < SECURITY_MANDATORY_HIGH_RID) {
        return targetElevated || targetIntegrityRid >= SECURITY_MANDATORY_HIGH_RID;
    }
    // Elevated StageDeck (High Integrity) can safely manage standard + admin (High) windows
    // such as game launchers and Task Manager, while still rejecting strictly higher SYSTEM/PPL processes.
    return targetIntegrityRid > selfIntegrityRid;
}

std::string WindowTracker::describeSafe(const WindowItem& item) {
    std::wstring procName = item.processPath.empty()
        ? L"<unknown>"
        : std::filesystem::path(item.processPath).filename().wstring();
    char buf[512]{};
    snprintf(
        buf, sizeof(buf),
        "hwnd=0x%llX pid=%u proc=%s class=%s rect=(%d,%d,%d,%d) flags=[%s%s%s%s%s%s%s%s]",
        static_cast<unsigned long long>(item.hwnd),
        item.pid,
        wideToUtf8(procName).c_str(),
        wideToUtf8(item.className).c_str(),
        item.originalRect.left, item.originalRect.top,
        item.originalRect.right, item.originalRect.bottom,
        item.flags.elevated ? "ELEV " : "",
        item.flags.isUlw ? "ULW " : "",
        item.flags.hasLwa ? "LWA " : "",
        item.flags.isChromium ? "CHROMIUM " : "",
        item.flags.isUwp ? "UWP " : "",
        item.flags.protectedContent ? "PROTECTED " : "",
        item.flags.fullscreenGame ? "FULLSCREEN " : "",
        item.flags.topmost ? "TOPMOST" : "");
    return buf;
}

bool WindowTracker::isProcessExcluded(const std::wstring& procFilenameLower) const {
    if (isBuiltinExcludedProcess(procFilenameLower)) return true;
    for (const auto& ex : config_.excludedProcesses) {
        if (procFilenameLower == ex) return true;
    }
    return false;
}

bool WindowTracker::isClassExcluded(const std::wstring& className) const {
    if (isBuiltinExcludedClass(className)) return true;
    for (const auto& ex : config_.excludedClasses) {
        if (className == ex) return true;
    }
    return false;
}

WindowEvaluation WindowTracker::inspectWindow(HWND hwnd) const {
    WindowEvaluation ev{};
    if (!hwnd || !IsWindow(hwnd)) {
        ev.rejectReason = "not a valid window";
        return ev;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) {
        ev.rejectReason = "own process or zero pid";
        return ev;
    }
    bool needsProcAllowCheck = false;
    if (isOutsideAllowList(config_, hwnd, pid, &needsProcAllowCheck)) {
        ev.rejectReason = "outside allow list";
        return ev;
    }

    if (!IsWindowVisible(hwnd)) {
        ev.rejectReason = "not visible";
        return ev;
    }

    const bool stowed = isStowed(hwnd);
    if (IsIconic(hwnd) && !stowed) {
        ev.rejectReason = "minimized";
        return ev;
    }

    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (style & WS_CHILD) {
        ev.rejectReason = "child window";
        return ev;
    }

    HWND owner = GetWindow(hwnd, GW_OWNER);
    if (owner != nullptr) {
        ev.rejectReason = "owned window";
        return ev;
    }

    // Section 2.3: reject tool windows and non-activating overlays/IMEs unless WS_EX_APPWINDOW is explicitly set.
    if ((exStyle & WS_EX_TOOLWINDOW) && !(exStyle & WS_EX_APPWINDOW)) {
        ev.rejectReason = "tool window";
        return ev;
    }
    if ((exStyle & WS_EX_NOACTIVATE) && !(exStyle & WS_EX_APPWINDOW)) {
        ev.rejectReason = "non-activating overlay";
        return ev;
    }
    // Exclude always-on-top overlays (PiP, Snipaste, pinned tools) during normal wildcard/process staging.
    if ((exStyle & WS_EX_TOPMOST) && config_.allowedPids.empty() && config_.allowedHwnds.empty()) {
        ev.rejectReason = "topmost overlay";
        return ev;
    }

    int cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        ev.rejectReason = "cloaked by OS";
        return ev;
    }

    wchar_t clsBuf[257]{};
    GetClassNameW(hwnd, clsBuf, static_cast<int>(std::size(clsBuf)));
    std::wstring className = clsBuf;
    if (isClassExcluded(className)) {
        ev.rejectReason = "builtin/configured excluded class";
        return ev;
    }

    // For UWP ApplicationFrameWindow, reject ghost frames without a CoreWindow child and resolve
    // the real child CoreWindow process for allow/exclude matching while keeping the frame HWND/PID.
    ProcessInfo proc = lookupProcess(pid);
    if (className == L"ApplicationFrameWindow") {
        HWND coreChild = FindWindowExW(hwnd, nullptr, L"Windows.UI.Core.CoreWindow", nullptr);
        if (!coreChild) {
            ev.rejectReason = "uwp frame without corewindow";
            return ev;
        }
        DWORD corePid = 0;
        GetWindowThreadProcessId(coreChild, &corePid);
        if (corePid != 0 && corePid != pid) {
            ProcessInfo coreProc = lookupProcess(corePid);
            if (!coreProc.fileLower.empty()) {
                proc.path = std::move(coreProc.path);
                proc.fileLower = std::move(coreProc.fileLower);
                proc.elevated = proc.elevated || coreProc.elevated;
            }
        }
    }
    std::wstring procPath = std::move(proc.path);
    const std::wstring& procFileLower = proc.fileLower;
    if (needsProcAllowCheck && (procFileLower.empty() || !matchesAllowedProcessName(config_, procFileLower))) {
        ev.rejectReason = "outside dynamic process allow list";
        return ev;
    }
    if (procFileLower.empty() && !config_.excludedProcesses.empty()) {
        ev.rejectReason = "excluded process unknown";
        return ev;
    }
    if (!procFileLower.empty() && isProcessExcluded(procFileLower)) {
        ev.rejectReason = "excluded process";
        return ev;
    }

    RECT rawRect{};
    if (!GetWindowRect(hwnd, &rawRect)) {
        ev.rejectReason = "GetWindowRect failed";
        return ev;
    }
    RECT frameRect = rawRect;
    DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frameRect, sizeof(frameRect));

    UINT dpi = GetDpiForWindow(hwnd);
    if (dpi == 0) dpi = 96;
    const float dpiScale = static_cast<float>(dpi) / 96.0f;
    const float wDip = static_cast<float>(frameRect.right - frameRect.left) / dpiScale;
    const float hDip = static_cast<float>(frameRect.bottom - frameRect.top) / dpiScale;
    if (wDip <= layout::kDefaultLayout.minWindowWidthDip || hDip <= layout::kDefaultLayout.minWindowHeightDip) {
        ev.rejectReason = "too small";
        return ev;
    }

    WindowItem item{};
    item.hwnd = reinterpret_cast<uintptr_t>(hwnd);
    item.pid = pid;
    item.processPath = std::move(procPath);
    item.className = std::move(className);
    item.originalRect = RectPx{ rawRect.left, rawRect.top, rawRect.right, rawRect.bottom };
    item.ownerHwnd = 0;
    item.dpi = dpi;

    item.flags.elevated = proc.elevated;
    item.flags.topmost = (exStyle & WS_EX_TOPMOST) != 0;
    item.flags.hungSuspected = (IsHungAppWindow(hwnd) != FALSE);
    item.flags.isChromium = (item.className.rfind(L"Chrome_WidgetWin_", 0) == 0);
    item.flags.isUwp = (item.className == L"ApplicationFrameWindow");
    item.flags.fullscreenGame = checkFullscreenCoverage(hwnd, frameRect, static_cast<DWORD>(style));

    if (exStyle & WS_EX_LAYERED) {
        COLORREF k = 0; BYTE a = 255; DWORD f = 0;
        // Success with flags 0 is not an LWA window: calling SetLayeredWindowAttributes on one breaks its later
        // UpdateLayeredWindow calls (measured on 26200), so it must take the ULW path.
        if (GetLayeredWindowAttributes(hwnd, &k, &a, &f) && f != 0) {
            item.flags.hasLwa = true;
        } else {
            item.flags.isUlw = true;
        }
    }

    DWORD affinity = WDA_NONE;
    if (GetWindowDisplayAffinity(hwnd, &affinity)) {
        item.flags.protectedContent = (affinity != WDA_NONE);
    }

    // Rejected windows stop here, before the title/AUMID/placement queries, so a hung target is never queried further.
    const char* reject = nullptr;
    if (item.flags.elevated) reject = "elevated";
    else if (item.flags.hungSuspected) reject = "hung";
    else if (item.flags.protectedContent) reject = "protected content";
    else if (item.flags.fullscreenGame) reject = "fullscreen";
    item.flags.excluded = (reject != nullptr);
    if (reject) {
        ev.rejectReason = reject;
        ev.item = std::move(item);
        return ev;
    }

    item.aumid = queryWindowAumid(hwnd);

    // Keep title strictly in memory (used only by future UI phases, never written to logs/journals).
    const int titleLen = GetWindowTextLengthW(hwnd);
    if (titleLen > 0) {
        item.title.resize(static_cast<size_t>(titleLen) + 1);
        const int copied = GetWindowTextW(hwnd, item.title.data(), titleLen + 1);
        item.title.resize(static_cast<size_t>(std::max(0, copied)));
    }

    WINDOWPLACEMENT wp{};
    wp.length = sizeof(WINDOWPLACEMENT);
    if (GetWindowPlacement(hwnd, &wp)) {
        item.placement.flags = wp.flags;
        item.placement.showCmd = wp.showCmd;
        item.placement.ptMinX = wp.ptMinPosition.x;
        item.placement.ptMinY = wp.ptMinPosition.y;
        item.placement.ptMaxX = wp.ptMaxPosition.x;
        item.placement.ptMaxY = wp.ptMaxPosition.y;
        item.placement.rcNormalPosition = RectPx{
            wp.rcNormalPosition.left, wp.rcNormalPosition.top,
            wp.rcNormalPosition.right, wp.rcNormalPosition.bottom
        };
    }

    ev.item = std::move(item);
    ev.eligible = true;
    return ev;
}

void WindowTracker::markStowed(HWND hwnd, bool stowed) {
    if (stowed) stowedHwnds_.insert(hwnd);
    else stowedHwnds_.erase(hwnd);
}

bool WindowTracker::isStowed(HWND hwnd) const noexcept {
    return stowedHwnds_.find(hwnd) != stowedHwnds_.end();
}

bool WindowTracker::start(Callback cb) {
    if (running_) return true;

    pendingEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!pendingEvent_) {
        SD_LOG_ERROR("tracker", "CreateEvent for the pending queue failed err=%lu", GetLastError());
        return false;
    }

    callback_ = std::move(cb);
    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    comInitialized_ = SUCCEEDED(hrCom);
    g_activeTracker = this;

    struct HookRange { DWORD minEv; DWORD maxEv; const char* name; };
    const HookRange ranges[] = {
        { EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, "foreground" },
        { EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, "minimize" },
        { EVENT_OBJECT_CREATE, EVENT_OBJECT_HIDE, "create/destroy/show/hide" },
        { EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_NAMECHANGE, "location/name" },
        { EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED, "cloak" },
    };

    for (const auto& r : ranges) {
        HWINEVENTHOOK h = SetWinEventHook(
            r.minEv, r.maxEv, nullptr, &WindowTracker::winEventThunk,
            0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        if (!h) {
            // Running with a partial hook set would silently miss e.g. foreground changes onto a hidden window.
            SD_LOG_ERROR("tracker", "SetWinEventHook failed for required range '%s' err=%lu", r.name, GetLastError());
            stop();
            return false;
        }
        hooks_.push_back(h);
    }

    running_ = true;
    refreshAll();
    return true;
}

void WindowTracker::stop() {
    for (HWINEVENTHOOK h : hooks_) {
        if (h) UnhookWinEvent(h);
    }
    hooks_.clear();
    if (g_activeTracker == this) g_activeTracker = nullptr;
    running_ = false;
    queue_.clear();
    tracked_.clear();
    stowedHwnds_.clear();
    {
        ProcessCache& cache = processCache();
        std::lock_guard<std::mutex> lock(cache.mtx);
        cache.byPid.clear();
    }
    if (pendingEvent_) {
        CloseHandle(pendingEvent_);
        pendingEvent_ = nullptr;
    }
    if (comInitialized_) {
        CoUninitialize();
        comInitialized_ = false;
    }
}

void WindowTracker::refreshAll() {
    if (draining_) {
        SD_LOG_WARN("tracker", "refreshAll ignored: called from inside an event callback");
        return;
    }
    FlagScope scope(draining_);

    std::vector<HWND> all;
    EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        reinterpret_cast<std::vector<HWND>*>(lp)->push_back(hw);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&all));

    for (HWND hw : all) {
        if (!running_) return;
        evaluateAndDispatch(hw, false, false, false, false);
    }

    // Remove windows that disappeared while not observed.
    const std::unordered_set<HWND> seen(all.begin(), all.end());
    std::vector<HWND> gone;
    for (const auto& kv : tracked_) {
        if (seen.find(kv.first) == seen.end()) gone.push_back(kv.first);
    }
    for (HWND hw : gone) {
        if (!running_) return;
        evaluateAndDispatch(hw, !IsWindow(hw), false, false, false);
    }

    HWND fg = GetForegroundWindow();
    for (int depth = 0; fg && depth < 16 && tracked_.find(fg) == tracked_.end(); ++depth) {
        fg = GetWindow(fg, GW_OWNER);
    }
    if (running_ && fg && tracked_.find(fg) != tracked_.end() && callback_) {
        const WindowItem item = tracked_.at(fg);
        callback_(TrackerEvent{ TrackerEventKind::ForegroundChanged, item });
    }
}

std::vector<WindowItem> WindowTracker::snapshotWindows() const {
    std::vector<WindowItem> out;
    out.reserve(tracked_.size());
    for (const auto& kv : tracked_) {
        out.push_back(kv.second);
        // Snapshots feed diagnostics, so titles never leave the tracker this way.
        out.back().title.clear();
    }
    return out;
}

void CALLBACK WindowTracker::winEventThunk(
    HWINEVENTHOOK,
    DWORD event,
    HWND hwnd,
    LONG idObject,
    LONG idChild,
    DWORD,
    DWORD) {
    if (g_activeTracker) {
        g_activeTracker->onWinEvent(event, hwnd, idObject, idChild);
    }
}

// Runs inside USER32 event delivery, where hiding or restoring windows would re-enter the hook. So it only queues.
void WindowTracker::onWinEvent(DWORD event, HWND hwnd, LONG idObject, LONG idChild) {
    if (!hwnd || idObject != OBJID_WINDOW || idChild != CHILDID_SELF) return;

    const bool knownTracked = (tracked_.find(hwnd) != tracked_.end());
    if (!knownTracked) {
        // Title changes alone never make an untracked window eligible.
        if (event == EVENT_OBJECT_NAMECHANGE) return;
        // Drop child-window noise early (except FOREGROUND/DESTROY which may walk GW_OWNER).
        if (event != EVENT_SYSTEM_FOREGROUND && event != EVENT_OBJECT_DESTROY) {
            if ((GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) != 0) return;
        }
    }

    if (event == EVENT_OBJECT_LOCATIONCHANGE || event == EVENT_OBJECT_NAMECHANGE) {
        // Dragging / tab updates produce bursts of these; drain() reads current state anyway, so one is enough.
        for (const RawEvent& q : queue_) {
            if (q.hwnd == hwnd && q.event == event) return;
        }
    }
    queue_.push_back(RawEvent{ event, hwnd });
    if (pendingEvent_) SetEvent(pendingEvent_);
}

void WindowTracker::drain() {
    if (!running_ || draining_) return;
    FlagScope scope(draining_);

    std::vector<RawEvent> batch;
    batch.swap(queue_);
    for (const RawEvent& raw : batch) {
        if (!running_) return; // A callback stopped the tracker.

        HWND target = raw.hwnd;
        const bool isForeground = (raw.event == EVENT_SYSTEM_FOREGROUND);
        if (isForeground) {
            // A dialog follows its owner: activating the dialog of a hidden window must bring the owner back.
            HWND owner = target;
            for (int depth = 0; owner && depth < 16 && tracked_.find(owner) == tracked_.end(); ++depth) {
                owner = GetWindow(owner, GW_OWNER);
            }
            if (owner && tracked_.find(owner) != tracked_.end()) target = owner;
        }
        // HIDE and CLOAKED go through the normal evaluation: they only mean removal if the window is really gone now.
        evaluateAndDispatch(
            target,
            raw.event == EVENT_OBJECT_DESTROY,
            raw.event == EVENT_SYSTEM_MINIMIZESTART,
            raw.event == EVENT_SYSTEM_MINIMIZEEND,
            isForeground,
            raw.event == EVENT_OBJECT_NAMECHANGE,
            raw.event == EVENT_OBJECT_LOCATIONCHANGE);
    }
}

void WindowTracker::evaluateAndDispatch(
    HWND hwnd,
    bool isDestroy,
    bool isMinimizeEvent,
    bool isRestoreEvent,
    bool isForeground,
    bool isNameChange,
    bool isLocationChange) {
    // Every callback gets a copy and no iterator survives a callback, because callbacks may stop() or markStowed().
    const auto emit = [this](TrackerEventKind kind, const WindowItem& item) {
        if (running_ && callback_) callback_(TrackerEvent{ kind, item });
    };
    const auto removeTracked = [this, &emit, hwnd]() {
        auto it = tracked_.find(hwnd);
        if (it == tracked_.end()) return;
        const WindowItem old = it->second;
        tracked_.erase(it);
        emit(TrackerEventKind::Removed, old);
        stowedHwnds_.erase(hwnd);
    };

    auto existing = tracked_.find(hwnd);
    if (existing != tracked_.end()) {
        DWORD pidNow = 0;
        if (IsWindow(hwnd)) GetWindowThreadProcessId(hwnd, &pidNow);
        const bool recycled = (pidNow != 0 && pidNow != existing->second.pid);
        if (isDestroy || recycled || !IsWindow(hwnd)) {
            removeTracked();
            if (!recycled) return;
        } else if (isStowed(hwnd)) {
            // Location/style events here are our own doing. Foreground changes, external minimize, and self-hiding are not.
            if (!IsWindowVisible(hwnd)) {
                removeTracked();
            } else if (isMinimizeEvent || IsIconic(hwnd)) {
                const WindowItem item = existing->second;
                emit(TrackerEventKind::Minimized, item);
            } else if (isForeground) {
                const WindowItem item = existing->second;
                emit(TrackerEventKind::ForegroundChanged, item);
            }
            return;
        } else if (isMinimizeEvent) {
            const WindowItem item = existing->second;
            emit(TrackerEventKind::Minimized, item);
        } else if (isNameChange && !isRestoreEvent && !isForeground) {
            // Fast path: title-only update on an already-tracked non-stowed window (skips COM AUMID/DWM/OpenProcess).
            std::wstring newTitle;
            const int titleLen = GetWindowTextLengthW(hwnd);
            if (titleLen > 0) {
                newTitle.resize(static_cast<size_t>(titleLen) + 1);
                const int copied = GetWindowTextW(hwnd, newTitle.data(), titleLen + 1);
                newTitle.resize(static_cast<size_t>(std::max(0, copied)));
            }
            if (newTitle != existing->second.title) {
                existing->second.title = std::move(newTitle);
                const WindowItem copy = existing->second;
                emit(TrackerEventKind::Updated, copy);
            }
            return;
        } else if (isLocationChange && !isRestoreEvent && !isForeground) {
            // Fast path during window drag/resize: skip immutable OpenProcess/ClassName/COM AUMID/GetWindowTextW.
            if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
                removeTracked();
                return;
            }
            int cloaked = 0;
            if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
                removeTracked();
                return;
            }
            RECT rawRect{};
            if (!GetWindowRect(hwnd, &rawRect)) {
                removeTracked();
                return;
            }
            RECT frameRect = rawRect;
            DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frameRect, sizeof(frameRect));
            UINT dpi = GetDpiForWindow(hwnd);
            if (dpi == 0) dpi = 96;
            const float dpiScale = static_cast<float>(dpi) / 96.0f;
            const float wDip = static_cast<float>(frameRect.right - frameRect.left) / dpiScale;
            const float hDip = static_cast<float>(frameRect.bottom - frameRect.top) / dpiScale;
            if (wDip <= layout::kDefaultLayout.minWindowWidthDip || hDip <= layout::kDefaultLayout.minWindowHeightDip) {
                removeTracked();
                return;
            }
            const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
            const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if ((style & WS_CHILD) || GetWindow(hwnd, GW_OWNER) != nullptr ||
                ((exStyle & WS_EX_TOOLWINDOW) && !(exStyle & WS_EX_APPWINDOW)) ||
                ((exStyle & WS_EX_NOACTIVATE) && !(exStyle & WS_EX_APPWINDOW)) ||
                ((exStyle & WS_EX_TOPMOST) && config_.allowedPids.empty() && config_.allowedHwnds.empty())) {
                removeTracked();
                return;
            }
            DWORD affinity = WDA_NONE;
            const bool protectedNow = GetWindowDisplayAffinity(hwnd, &affinity) && (affinity != WDA_NONE);
            if (protectedNow || IsHungAppWindow(hwnd) || checkFullscreenCoverage(hwnd, frameRect, static_cast<DWORD>(style))) {
                removeTracked();
                return;
            }

            WindowItem updated = existing->second;
            updated.originalRect = RectPx{ rawRect.left, rawRect.top, rawRect.right, rawRect.bottom };
            updated.dpi = dpi;
            updated.flags.topmost = (exStyle & WS_EX_TOPMOST) != 0;
            updated.flags.hasLwa = false;
            updated.flags.isUlw = false;
            if (exStyle & WS_EX_LAYERED) {
                COLORREF k = 0; BYTE a = 255; DWORD f = 0;
                if (GetLayeredWindowAttributes(hwnd, &k, &a, &f) && f != 0) updated.flags.hasLwa = true;
                else updated.flags.isUlw = true;
            }
            WINDOWPLACEMENT wp{};
            wp.length = sizeof(WINDOWPLACEMENT);
            if (GetWindowPlacement(hwnd, &wp)) {
                updated.placement.flags = wp.flags;
                updated.placement.showCmd = wp.showCmd;
                updated.placement.ptMinX = wp.ptMinPosition.x;
                updated.placement.ptMinY = wp.ptMinPosition.y;
                updated.placement.ptMaxX = wp.ptMaxPosition.x;
                updated.placement.ptMaxY = wp.ptMaxPosition.y;
                updated.placement.rcNormalPosition = RectPx{
                    wp.rcNormalPosition.left, wp.rcNormalPosition.top,
                    wp.rcNormalPosition.right, wp.rcNormalPosition.bottom
                };
            }
            const bool changed = !(updated.originalRect == existing->second.originalRect) ||
                !(updated.placement == existing->second.placement) ||
                updated.dpi != existing->second.dpi ||
                updated.flags.topmost != existing->second.flags.topmost ||
                updated.flags.hasLwa != existing->second.flags.hasLwa ||
                updated.flags.isUlw != existing->second.flags.isUlw;
            if (changed) {
                existing->second = updated;
                emit(TrackerEventKind::Updated, updated);
            }
            return;
        }
    } else if (isDestroy || isNameChange) {
        return;
    }

    if (!running_) return;
    WindowEvaluation ev = inspectWindow(hwnd);
    existing = tracked_.find(hwnd);
    const bool wasTracked = (existing != tracked_.end());
    if (!ev.eligible) {
        if (wasTracked) removeTracked();
        return;
    }

    if (!wasTracked) {
        tracked_.emplace(hwnd, ev.item);
        emit(TrackerEventKind::Added, ev.item);
    } else {
        // Preserve previous stowed/runtime resource handles.
        ev.item.icon = existing->second.icon;
        ev.item.captureSource = existing->second.captureSource;
        ev.item.lastGoodFrame = existing->second.lastGoodFrame;
        ev.item.zOrderInGroup = existing->second.zOrderInGroup;
        existing->second = ev.item;
        emit(isRestoreEvent ? TrackerEventKind::RestoredFromMinimize : TrackerEventKind::Updated, ev.item);
    }
    if (isForeground) {
        emit(TrackerEventKind::ForegroundChanged, ev.item);
    }
}

} // namespace stagedeck::win
