#include "app/StageDeckApp.h"

#include <windows.h>

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

using stagedeck::app::AppOptions;

bool parseUint(const std::wstring& text, unsigned long long& out) {
    if (text.empty() || text[0] == L'-' || text[0] == L'+') return false;
    wchar_t* end = nullptr;
    errno = 0;
    const bool hex = text.size() > 2 && text[0] == L'0' && (text[1] == L'x' || text[1] == L'X');
    out = wcstoull(text.c_str(), &end, hex ? 16 : 10);
    return errno == 0 && end && *end == L'\0' && end != text.c_str();
}

bool parseInt(const std::wstring& text, int& out) {
    unsigned long long v = 0;
    const bool negative = !text.empty() && text[0] == L'-';
    if (!parseUint(negative ? text.substr(1) : text, v) || v > 0x7FFFFFFFull) return false;
    out = negative ? -static_cast<int>(v) : static_cast<int>(v);
    return true;
}

#ifdef STAGEDECK_TEST_HOOKS
bool parseFloat(const std::wstring& text, float& out) {
    if (text.empty()) return false;
    wchar_t* end = nullptr;
    errno = 0;
    const float v = wcstof(text.c_str(), &end);
    if (errno != 0 || !end || *end != L'\0' || end == text.c_str() || !std::isfinite(v)) return false;
    out = v;
    return true;
}
#endif

// Unknown options are fatal: a mistyped safety switch must never silently fall back to another behaviour.
bool parseOptions(int argc, wchar_t** argv, AppOptions& opts, std::wstring& error) {
    bool explicitDryRun = false;
    bool enableHide = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        std::wstring v;
        unsigned long long num = 0;
        const auto needValue = [&]() {
            if (i + 1 >= argc) {
                error = L"missing value for " + a;
                return false;
            }
            v = argv[++i];
            if (v.rfind(L"--", 0) == 0) {
                // Otherwise a forgotten value would swallow the next switch.
                error = L"missing value for " + a;
                return false;
            }
            return true;
        };
        const auto bad = [&]() {
            error = L"invalid value for " + a + L": " + v;
            return false;
        };

        if (a == L"--dry-run") {
            explicitDryRun = true;
        } else if (a == L"--strip") {
            opts.enableStrip = true;
        } else if (a == L"--strip-mode") {
            if (!needValue()) return false;
            if (v == L"auto") opts.stripAlwaysVisible = false;
            else if (v == L"always") opts.stripAlwaysVisible = true;
            else return bad();
        } else if (a == L"--reduced-motion") {
            opts.reducedMotion = true;
        } else if (a == L"--enable-desktop-blank-stow") {
            opts.enableDesktopBlankStow = true;
        } else if (a == L"--enable-hide") {
            enableHide = true;
        } else if (a == L"--real-windows") {
            opts.realWindows = true;
        } else if (a == L"--rescue" || a == L"--recover") {
            opts.rescueOnly = true;
        } else if (a == L"--no-watchdog") {
            opts.enableWatchdog = false;
        } else if (a == L"--no-tray") {
            opts.enableTray = false;
        } else if (a == L"--no-hotkey") {
            opts.enableHotkey = false;
        } else if (a == L"--run-ms") {
            if (!needValue()) return false;
            if (!parseInt(v, opts.runDurationMs) || opts.runDurationMs < 0) return bad();
        } else if (a == L"--allow-pid") {
            if (!needValue()) return false;
            if (!parseUint(v, num) || num == 0 || num > 0xFFFFFFFFull) return bad();
            opts.allowedPids.push_back(static_cast<DWORD>(num));
        } else if (a == L"--allow-proc") {
            if (!needValue()) return false;
            if (v.empty()) return bad();
            opts.allowedProcessNames.push_back(v);
        } else if (a == L"--settings") {
            if (!needValue()) return false;
            opts.settingsPath = v;
        } else if (a == L"--hwnd") {
            if (!needValue()) return false;
            if (!parseUint(v, num) || num == 0) return bad();
            opts.allowedHwnds.push_back(reinterpret_cast<HWND>(static_cast<uintptr_t>(num)));
        } else if (a == L"--exclude-proc") {
            if (!needValue()) return false;
            if (v.empty()) return bad();
            opts.excludedProcesses.push_back(v);
        } else if (a == L"--hotkey") {
            if (!needValue()) return false;
            stagedeck::win::HotkeySpec spec{};
            if (!stagedeck::win::parseHotkeySpec(v, spec)) return bad();
            opts.hotkeySpecStr = v;
        } else if (a == L"--journal") {
            if (!needValue()) return false;
            opts.journalPath = v;
        } else if (a == L"--log") {
            if (!needValue()) return false;
            opts.logPath = v;
        } else if (a == L"--watchdog-log") {
            if (!needValue()) return false;
            opts.watchdogLogPath = v;
        } else if (a == L"--instance-tag") {
            if (!needValue()) return false;
            opts.instanceTag = v;
        } else if (a == L"--ready-event") {
            if (!needValue()) return false;
            opts.readyEventName = v;
        } else if (a == L"--wait-pid") {
            if (!needValue()) return false;
            if (!parseUint(v, num) || num == 0 || num > 0xFFFFFFFFull) return bad();
            opts.waitForExitPid = static_cast<DWORD>(num);
#ifdef STAGEDECK_TEST_HOOKS
        } else if (a == L"--hide-all-allowed") {
            opts.hideAllAllowedTestMode = true;
        } else if (a == L"--test-shift-px") {
            if (!needValue()) return false;
            if (!parseInt(v, opts.testShiftAfterStylePx)) return bad();
        } else if (a == L"--test-hang-after-hide-ms") {
            if (!needValue()) return false;
            if (!parseInt(v, opts.testHangAfterHideMs) || opts.testHangAfterHideMs < 0) return bad();
        } else if (a == L"--crash-point") {
            if (!needValue()) return false;
            if (v == L"after_journal") opts.crashPoint = stagedeck::win::CrashInjectionPoint::AfterJournalWriteBeforeStyle;
            else if (v == L"after_style") opts.crashPoint = stagedeck::win::CrashInjectionPoint::AfterStyleBeforeMove;
            else if (v == L"mid_restore") opts.crashPoint = stagedeck::win::CrashInjectionPoint::MidRestoreHalfway;
            else if (v == L"mid_flight") opts.testFlightCrashPoint = 1;
            else if (v == L"after_restore_overlay") opts.testFlightCrashPoint = 2;
            else return bad();
        } else if (a == L"--test-allow-overlay-capture") {
            opts.testAllowOverlayCapture = true;
        } else if (a == L"--test-no-mouse-hook") {
            opts.testDisableMouseHook = true;
        } else if (a == L"--test-duration-scale") {
            if (!needValue()) return false;
            if (!parseFloat(v, opts.testDurationScale) || opts.testDurationScale <= 0.05f || opts.testDurationScale > 10.0f) return bad();
        } else if (a == L"--test-linear-curves") {
            opts.testLinearCurves = true;
        } else if (a == L"--test-tilt-deg") {
            if (!needValue()) return false;
            if (!parseFloat(v, opts.testTiltAngleDeg) || opts.testTiltAngleDeg < 0.0f || opts.testTiltAngleDeg > 85.0f) return bad();
        } else if (a == L"--test-flight-linear") {
            opts.testFlightLinear = true;
        } else if (a == L"--test-flight-duration-scale") {
            if (!needValue()) return false;
            if (!parseFloat(v, opts.testFlightDurationScale) || opts.testFlightDurationScale <= 0.05f || opts.testFlightDurationScale > 10.0f) return bad();
        } else if (a == L"--test-flight-delay-outgoing") {
            opts.testFlightDelayOutgoing = true;
        } else if (a == L"--test-flight-drop-velocity") {
            opts.testFlightDropVelocity = true;
        } else if (a == L"--test-flight-keep-shadow") {
            opts.testFlightKeepShadow = true;
        } else if (a == L"--test-flight-early-drop") {
            opts.testFlightEarlyDrop = true;
        } else if (a == L"--test-flight-offset-px") {
            if (!needValue()) return false;
            if (!parseFloat(v, opts.testFlightOffsetPx)) return bad();
        } else if (a == L"--test-flight-double-blend") {
            opts.testFlightDoubleBlend = true;
        } else if (a == L"--test-isolated-no-fg") {
            opts.testIsolatedNoFg = true;
#endif
        } else {
            error = L"unknown option " + a;
            return false;
        }
    }

    // When both are given the harmless one wins.
    opts.dryRun = explicitDryRun || !enableHide;
#ifndef STAGEDECK_TEST_HOOKS
    if (!opts.dryRun && !opts.rescueOnly && !opts.enableWatchdog) {
        error = L"--enable-hide cannot be combined with --no-watchdog";
        return false;
    }
#endif
    return true;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    SetConsoleOutputCP(CP_UTF8);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    AppOptions opts{};
    std::wstring error;
    if (!parseOptions(argc, argv, opts, error)) {
        fwprintf(stderr, L"StageDeck: %ls\n", error.c_str());
        return stagedeck::app::kExitBadArguments;
    }

    stagedeck::app::StageDeckApp app(std::move(opts));
    return app.run();
}
