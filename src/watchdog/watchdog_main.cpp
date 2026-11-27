#include "common/Logger.h"
#include "common/Utf8.h"
#include "window/RecoveryJournal.h"
#include "window/RescueService.h"

#include <windows.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

using stagedeck::win::RescueReport;
using stagedeck::win::RescueRequest;
using stagedeck::win::RescueTriggerSource;

constexpr int kRescueHotkeyId = 1;
constexpr int kExitOk = 0;
constexpr int kExitInternal = 1;
constexpr int kExitAlreadyRunning = 2;
constexpr int kExitMissingArguments = 3;
constexpr int kExitWindowFailed = 4;

constexpr int kFastRetries = 30;
constexpr DWORD kFastRetryMs = 1000;
constexpr DWORD kSlowRetryMs = 10000;
constexpr ULONGLONG kRetryTotalMs = 10 * 60 * 1000;

#ifdef STAGEDECK_TEST_HOOKS
constexpr UINT kMsgTestTriggerHotkey = WM_APP + 42;
constexpr UINT kMsgTestQueryHotkey = WM_APP + 43;
#endif

struct WatchdogState {
    std::wstring journalPath;
    std::wstring rescueEventName;
    stagedeck::win::HotkeySpec hotkey{};
    HANDLE mainProcess = nullptr;
    bool hotkeyRegistered = false;
    DWORD hotkeyErr = 0;
    bool dryRun = false;
};

RescueReport runRescue(const WatchdogState& st, RescueTriggerSource source, bool notifyMain) {
    RescueRequest req{};
    req.source = source;
    req.journalPath = st.journalPath;
    if (notifyMain) req.rescueEventName = st.rescueEventName;
    req.dryRun = st.dryRun;
    return stagedeck::win::executeRescue(req);
}

bool needsRetry(const RescueReport& rep) {
    return rep.stillHidden > 0 || rep.exitCode() == 21;
}

bool mainIsDead(const WatchdogState& st) {
    return !st.mainProcess || WaitForSingleObject(st.mainProcess, 0) == WAIT_OBJECT_0;
}

void onHotkey(const WatchdogState& st) {
    SD_LOG_INFO("watchdog", "Global hotkey triggered rescue");
    runRescue(st, RescueTriggerSource::GlobalHotkey, true);
    if (st.dryRun && !st.rescueEventName.empty()) {
        // A dry-run rescue signals nothing by itself, but the main process has to tell the user that nothing changed.
        if (HANDLE evt = OpenEventW(EVENT_MODIFY_STATE, FALSE, st.rescueEventName.c_str())) {
            SetEvent(evt);
            CloseHandle(evt);
        }
    }
}

LRESULT CALLBACK WatchdogWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<WatchdogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_NCCREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        break; // DefWindowProc must still store the title.
    }
    case WM_HOTKEY:
        if (st && static_cast<int>(wp) == kRescueHotkeyId) {
            onHotkey(*st);
            return 0;
        }
        break;
#ifdef STAGEDECK_TEST_HOOKS
    case kMsgTestTriggerHotkey:
        if (!st || !st->hotkeyRegistered) return 0;
        onHotkey(*st);
        return 1;
    case kMsgTestQueryHotkey:
        return st && st->hotkeyRegistered ? 1 : 0;
#endif
    case WM_CLOSE:
        return 0; // Only the stop event, a takeover or the end of the main process may end the protection.
    case WM_QUERYENDSESSION:
        // While the main process lives it restores by itself; a second writer during log-off would only race with it.
        if (st && mainIsDead(*st)) runRescue(*st, RescueTriggerSource::WatchdogCrashRecovery, false);
        return TRUE;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool createWatchdogWindow(WatchdogState& st, const std::wstring& instanceTag, HWND& outHwnd) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WatchdogWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"StageDeckWatchdogWindow";
    RegisterClassExW(&wc);

    std::wstring title = L"StageDeckWatchdog";
    if (!instanceTag.empty()) title += L"_" + instanceTag;

    outHwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName,
        title.c_str(),
        WS_POPUP,
        0, 0, 0, 0,
        nullptr, nullptr, wc.hInstance, &st);
    return outHwnd != nullptr;
}

// Returns false when WM_QUIT was seen.
bool pumpMessages() {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) return false;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return true;
}

// Sleeps while staying responsive to the hotkey. Returns false when a takeover was requested or the thread should quit.
bool waitBeforeRetry(HANDLE takeoverEvent, DWORD ms) {
    const ULONGLONG until = GetTickCount64() + ms;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        if (now >= until) return true;
        const DWORD n = takeoverEvent ? 1 : 0;
        const DWORD r = MsgWaitForMultipleObjectsEx(
            n, n ? &takeoverEvent : nullptr, static_cast<DWORD>(until - now), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (n && r == WAIT_OBJECT_0) {
            SD_LOG_INFO("watchdog", "Takeover requested; leaving the remaining entries to the new main process");
            return false;
        }
        if (r == WAIT_FAILED) {
            Sleep(static_cast<DWORD>(until - now));
        } else if (!pumpMessages()) {
            return false;
        }
    }
}

// The main process is gone without a clean stop: restore now and keep retrying while a live window is still hidden.
void recoverUntilDone(const WatchdogState& st, HANDLE takeoverEvent) {
    const ULONGLONG started = GetTickCount64();
    RescueReport rep = runRescue(st, RescueTriggerSource::WatchdogCrashRecovery, false);
    if (st.dryRun) {
        SD_LOG_INFO("watchdog", "Dry-run crash recovery check finished");
        return;
    }
    for (int attempt = 0; needsRetry(rep); ++attempt) {
        if (GetTickCount64() - started >= kRetryTotalMs) {
            SD_LOG_ERROR("watchdog", "Giving up: %d window(s) are still hidden; entries stay in the journal",
                rep.stillHidden);
            return;
        }
        if (!waitBeforeRetry(takeoverEvent, attempt < kFastRetries ? kFastRetryMs : kSlowRetryMs)) return;
        SD_LOG_WARN("watchdog", "Retrying recovery (attempt %d, stillHidden=%d)", attempt + 1, rep.stillHidden);
        rep = runRescue(st, RescueTriggerSource::WatchdogCrashRecovery, false);
    }
    SD_LOG_INFO("watchdog", "Crash recovery finished");
}

bool parseU64(const wchar_t* text, uint64_t& out) {
    if (!text || *text < L'0' || *text > L'9') return false;
    wchar_t* end = nullptr;
    errno = 0;
    out = wcstoull(text, &end, 10);
    return errno == 0 && end && end != text && *end == L'\0';
}

int runWatchdog(int argc, wchar_t** argv) {
    uint64_t mainPid64 = 0;
    uint64_t mainStart = 0;
    std::wstring journalPath;
    std::wstring stopEventName;
    std::wstring rescueEventName;
    std::wstring readyEventName;
    std::wstring instanceTag;
    std::wstring logPath;
    std::wstring hotkeyStr = L"Ctrl+Alt+Shift+R";
    bool recoverOnly = false;
    bool noHotkey = false;
    bool dryRun = false;

    bool argsOk = true;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--recover-only") {
            recoverOnly = true;
        } else if (a == L"--no-hotkey") {
            noHotkey = true;
        } else if (a == L"--dry-run") {
            dryRun = true;
        } else {
            const bool known = a == L"--main-pid" || a == L"--main-start" || a == L"--journal" ||
                a == L"--stop-event" || a == L"--rescue-event" || a == L"--ready-event" ||
                a == L"--instance-tag" || a == L"--log" || a == L"--hotkey";
            if (!known || i + 1 >= argc || std::wstring(argv[i + 1]).rfind(L"--", 0) == 0) {
                argsOk = false;
                break;
            }
            const std::wstring v = argv[++i];
            if (a == L"--main-pid") argsOk = parseU64(v.c_str(), mainPid64) && argsOk;
            else if (a == L"--main-start") argsOk = parseU64(v.c_str(), mainStart) && argsOk;
            else if (a == L"--journal") journalPath = v;
            else if (a == L"--stop-event") stopEventName = v;
            else if (a == L"--rescue-event") rescueEventName = v;
            else if (a == L"--ready-event") readyEventName = v;
            else if (a == L"--instance-tag") instanceTag = v;
            else if (a == L"--log") logPath = v;
            else if (a == L"--hotkey") hotkeyStr = v;
        }
    }
    if (journalPath.empty()) journalPath = stagedeck::win::getDefaultJournalPath(instanceTag);

    stagedeck::Logger::instance().init(logPath, false, stagedeck::LogLevel::Info);
    if (!argsOk) {
        SD_LOG_ERROR("watchdog", "Unknown argument, or a missing or invalid value");
        return kExitMissingArguments;
    }

    WatchdogState state{};
    state.journalPath = journalPath;
    state.rescueEventName = rescueEventName;
    state.dryRun = dryRun;

    if (recoverOnly) {
        return runRescue(state, RescueTriggerSource::Cli, true).exitCode();
    }
    if (mainPid64 == 0 || mainPid64 > 0xFFFFFFFFull || mainStart == 0) {
        SD_LOG_ERROR("watchdog", "Missing or invalid --main-pid / --main-start");
        return kExitMissingArguments;
    }
    const DWORD mainPid = static_cast<DWORD>(mainPid64);

    HANDLE mutex = nullptr;
    bool alreadyExists = false;
    if (!stagedeck::win::acquireSessionMutex(L"Watchdog", instanceTag, mutex, alreadyExists)) {
        SD_LOG_ERROR("watchdog", "Failed to acquire session mutex err=%lu", GetLastError());
        return kExitInternal;
    }
    if (alreadyExists) {
        SD_LOG_WARN("watchdog", "Another StageDeckWatchdog instance is already running in this session; exiting.");
        CloseHandle(mutex);
        return kExitAlreadyRunning;
    }

    // Auto-reset and created right after the mutex, so a takeover request sent while recovery is still running is kept.
    HANDLE takeover = CreateEventW(nullptr, FALSE, FALSE,
        stagedeck::win::buildSessionObjectName(L"WatchdogTakeover", instanceTag).c_str());
    if (!takeover) SD_LOG_ERROR("watchdog", "Failed to create the takeover event err=%lu", GetLastError());

    HANDLE stopEvent = nullptr;
    if (!stopEventName.empty()) {
        stopEvent = OpenEventW(SYNCHRONIZE, FALSE, stopEventName.c_str());
        if (!stopEvent) SD_LOG_WARN("watchdog", "The stop event could not be opened err=%lu", GetLastError());
    }

    state.mainProcess = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, mainPid);
    bool mainGone = (state.mainProcess == nullptr);
    if (state.mainProcess) {
        uint64_t actualStart = 0;
        FILETIME ct{}, et{}, kt{}, ut{};
        if (GetProcessTimes(state.mainProcess, &ct, &et, &kt, &ut)) {
            ULARGE_INTEGER u{};
            u.LowPart = ct.dwLowDateTime;
            u.HighPart = ct.dwHighDateTime;
            actualStart = u.QuadPart;
        }
        if (actualStart == 0 || actualStart != mainStart) {
            mainGone = true; // The PID already belongs to somebody else.
            CloseHandle(state.mainProcess);
            state.mainProcess = nullptr;
        }
    }

    int exitCode = kExitOk;
    HWND hwnd = nullptr;
    const auto isStopRequested = [&]() {
        return stopEvent && WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0;
    };

    if (!stagedeck::win::parseHotkeySpec(hotkeyStr, state.hotkey)) {
        state.hotkey = stagedeck::win::HotkeySpec{};
        SD_LOG_WARN("watchdog", "Invalid --hotkey; using the default");
    }

    // Before any recovery, so that the hotkey also works while a recovery keeps retrying.
    if (!createWatchdogWindow(state, instanceTag, hwnd)) {
        SD_LOG_ERROR("watchdog", "Failed to create hotkey window err=%lu", GetLastError());
        exitCode = kExitWindowFailed;
    } else if (!noHotkey) {
        state.hotkeyRegistered = stagedeck::win::registerRescueHotkey(
            hwnd, kRescueHotkeyId, state.hotkey, &state.hotkeyErr);
        const std::string name = stagedeck::wideToUtf8(stagedeck::win::formatHotkeySpec(state.hotkey));
        if (!state.hotkeyRegistered) {
            SD_LOG_WARN("watchdog", "Rescue hotkey %s registration conflict/failed err=%lu",
                name.c_str(), state.hotkeyErr);
        } else {
            SD_LOG_INFO("watchdog", "Registered global rescue hotkey: %s", name.c_str());
        }
    }

    if (mainGone) {
        SD_LOG_WARN("watchdog", "Main process %lu was already gone before the watchdog attached; recovering.", mainPid);
        recoverUntilDone(state, takeover);
    } else if (hwnd) {
        // Last: everything above must be in place before the main process is told that hiding is safe.
        if (!readyEventName.empty()) {
            HANDLE ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, readyEventName.c_str());
            if (ready) {
                SetEvent(ready);
                CloseHandle(ready);
            } else {
                SD_LOG_ERROR("watchdog", "The ready event could not be opened err=%lu", GetLastError());
            }
        }
        SD_LOG_INFO("watchdog", "Monitoring mainPid=%lu via kernel wait (no polling)", mainPid);

        for (;;) {
            HANDLE hs[2]{ state.mainProcess, stopEvent };
            const DWORD n = stopEvent ? 2 : 1;
            const DWORD res = MsgWaitForMultipleObjectsEx(n, hs, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (res < WAIT_OBJECT_0 + n) {
                if (isStopRequested()) {
                    SD_LOG_INFO("watchdog", "Observed graceful stop event from main; exiting.");
                    break;
                }
                DWORD code = 0;
                GetExitCodeProcess(state.mainProcess, &code);
                SD_LOG_ERROR("watchdog", "Main process %lu ended without a clean stop (exit code 0x%lX); recovering.",
                    mainPid, code);
                recoverUntilDone(state, takeover);
                break;
            }
            if (res == WAIT_OBJECT_0 + n) {
                if (!pumpMessages()) break;
                continue;
            }
            SD_LOG_ERROR("watchdog", "MsgWaitForMultipleObjectsEx unexpected res=%lu err=%lu", res, GetLastError());
            exitCode = kExitInternal;
            break;
        }
    }

    if (hwnd) {
        if (state.hotkeyRegistered) UnregisterHotKey(hwnd, kRescueHotkeyId);
        DestroyWindow(hwnd);
    }
    if (stopEvent) CloseHandle(stopEvent);
    if (takeover) CloseHandle(takeover);
    if (state.mainProcess) CloseHandle(state.mainProcess);
    CloseHandle(mutex);
    return exitCode;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    SetConsoleOutputCP(CP_UTF8);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const int code = runWatchdog(argc, argv);
    stagedeck::Logger::instance().shutdown();
    return code;
}
