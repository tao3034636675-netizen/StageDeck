#include "spike_common.h"
#include "spike_journal.h"

#include <dwmapi.h>
#include <wrl/client.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace wcap = winrt::Windows::Graphics::Capture;
namespace wdx = winrt::Windows::Graphics::DirectX;
namespace wd3d = winrt::Windows::Graphics::DirectX::Direct3D11;

namespace spike {

namespace {

bool isVisibleOnDesktopPoint(HWND hwnd, POINT pt) {
    HWND top = WindowFromPoint(pt);
    if (!top) return false;
    return (top == hwnd || GetAncestor(top, GA_ROOT) == hwnd);
}

// Compare Candidate X (Layered alpha=0 + WGC), Candidate Y (Off-screen + SharedThumb),
// AND Candidate Z (Item 5: WS_EX_LAYERED alpha=255 + Off-screen -> WGC & SharedThumb!).
// ALWAYS writes recovery journal to disk BEFORE modifying window style/position!
void compareHideStrategiesOnTarget(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    const char* label,
    const std::wstring& tag,
    HWND hwnd,
    bool isAnimatedHelper,
    bool allowSaveBmp) {
    printf("\n=== [2-Compare] Target: %s (%s) ===\n", label, describeWindowSafe(hwnd).c_str());
    if (!hwnd || !IsWindow(hwnd)) {
        printf("  (target unavailable)\n");
        return;
    }

    WindowJournalEntry origEntry{};
    captureWindowJournalEntry(hwnd, origEntry);
    const bool origIsUlw = (origEntry.wasLayered && !origEntry.hasLwa);
    const std::wstring journalPath = getOutputDir() + L"\\recovery_journal_" + tag + L".txt";
    POINT centerPt{ (origEntry.origRect.left + origEntry.origRect.right) / 2,
                    (origEntry.origRect.top + origEntry.origRect.bottom) / 2 };

    printf("  Pre-state: rect=(%ld,%ld,%ld,%ld) isZoomed=%d wasLayered=%d hasLWA=%d (alpha=%u flags=0x%X) suspectedULW=%d\n",
        origEntry.origRect.left, origEntry.origRect.top, origEntry.origRect.right, origEntry.origRect.bottom,
        IsZoomed(hwnd) ? 1 : 0, origEntry.wasLayered, origEntry.hasLwa,
        origEntry.lwaAlpha, origEntry.lwaFlags, origIsUlw ? 1 : 0);

    // ------------------------------------------------------------------------
    // Candidate X: Layered (WS_EX_LAYERED alpha=0 + WS_EX_TRANSPARENT) + WGC
    // Note: Per design decision #12, NEVER call SetLayeredWindowAttributes on a ULW window!
    // ------------------------------------------------------------------------
    if (origIsUlw) {
        printf("  [Candidate X: Layered alpha=0 + WGC] SKIPPED for ULW window (must not overwrite ULW via SetLayeredWindowAttributes)\n");
    } else {
        writeRecoveryJournalAtomic(journalPath, { origEntry });
        SetLastError(0);
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, static_cast<LONG_PTR>(origEntry.exStyle) | WS_EX_LAYERED | WS_EX_TRANSPARENT);
        DWORD errStyle = GetLastError();
        BOOL okAlpha = SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA);
        DWORD errAlpha = okAlpha ? 0 : GetLastError();
        Sleep(120);

        uint32_t tk0 = isAnimatedHelper ? getHelperTick(hwnd) : 0;
        std::wstring bmpPath = allowSaveBmp ? (getOutputDir() + L"\\hide_layered_wgc_" + tag + L".bmp") : L"";
        auto wgc = probeWindowWgc(device, context, hwnd, 500, true, bmpPath);
        uint32_t tk1 = isAnimatedHelper ? getHelperTick(hwnd) : 0;
        bool hitStillWindow = isVisibleOnDesktopPoint(hwnd, centerPt);

        // Restore via recovery journal!
        std::string reason;
        restoreSingleJournalEntry(origEntry, &reason);
        DeleteFileW(journalPath.c_str());
        Sleep(120);

        LONG_PTR postEx = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        BYTE postAlpha = 0; COLORREF postKey = 0; DWORD postFlags = 0;
        BOOL postHadLwa = (postEx & WS_EX_LAYERED) ? GetLayeredWindowAttributes(hwnd, &postKey, &postAlpha, &postFlags) : FALSE;
        auto postWgc = probeWindowWgc(device, context, hwnd, 250, true);

        printf("  [Candidate X: Layered alpha=0 + WGC]\n");
        printf("    apply: styleErr=%lu lwaOk=%d(err=%lu) clickThrough=%s\n",
            errStyle, okAlpha, errAlpha, hitStillWindow ? "NO(still blocks)" : "YES");
        printf("    capture: frames=%d size=%dx%d nonBlack=%.3f meanLuma=%.1f temporalDiff=%.4f tickDelta=%u hr=0x%08X\n",
            wgc.framesReceived, wgc.width, wgc.height, wgc.nonBlackRatio, wgc.meanLuma,
            wgc.temporalDiffRatio, tk1 - tk0, (unsigned)wgc.hr);
        printf("    restore: journal=%s exStyleMatch=%s postLwaMatch=%s postRestoreWgcNonBlack=%.3f\n",
            reason.c_str(),
            (postEx == static_cast<LONG_PTR>(origEntry.exStyle)) ? "YES" : "NO",
            (!origEntry.wasLayered || (origEntry.hasLwa && postHadLwa && postAlpha == origEntry.lwaAlpha)) ? "YES" : "NO",
            postWgc.nonBlackRatio);
    }

    // ------------------------------------------------------------------------
    // Candidate Y: Off-screen (SetWindowPos) + SharedThumbnailVisual
    // ------------------------------------------------------------------------
    {
        writeRecoveryJournalAtomic(journalPath, { origEntry });
        const int offX = GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) + 2000;
        const int offY = origEntry.origRect.top;
        BOOL okMove = SetWindowPos(hwnd, nullptr, offX, offY, 0, 0,
            SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
        Sleep(150);

        RECT actualOff{};
        GetWindowRect(hwnd, &actualOff);
        bool hitStillWindow = isVisibleOnDesktopPoint(hwnd, centerPt);
        bool movedOffScreen = (actualOff.left >= GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN));

        uint32_t tk0 = isAnimatedHelper ? getHelperTick(hwnd) : 0;
        std::wstring bmpPrefix = allowSaveBmp ? (L"hide_offscreen_shared_" + tag) : L"";
        auto st = probeSharedThumbnailOnOpaqueBackdrop(device, hwnd, 300, bmpPrefix, true);
        uint32_t tk1 = isAnimatedHelper ? getHelperTick(hwnd) : 0;

        restoreSingleJournalEntry(origEntry);
        DeleteFileW(journalPath.c_str());
        Sleep(120);

        RECT restored{};
        GetWindowRect(hwnd, &restored);
        int restoreErr = std::max({
            std::abs(restored.left - origEntry.origRect.left),
            std::abs(restored.top - origEntry.origRect.top),
            std::abs(restored.right - origEntry.origRect.right),
            std::abs(restored.bottom - origEntry.origRect.bottom)
        });

        printf("  [Candidate Y: Off-screen + SharedThumbnailVisual]\n");
        printf("    apply: swpOk=%d actualOff=(%ld,%ld) trulyOffScreen=%s onScreenHit=%s\n",
            okMove, actualOff.left, actualOff.top, movedOffScreen ? "YES" : "NO(clamped!)",
            hitStillWindow ? "YES" : "NO");
        printf("    sharedThumb: createHr=0x%08X src=%ldx%ld ROI nonBlack=%.3f meanLuma=%.1f temporalDiff=%.4f redBarX=%d->%d tickDelta=%u\n",
            (unsigned)st.createHr, st.srcSize.cx, st.srcSize.cy, st.nonBlackRatio, st.meanLuma,
            st.temporalDiffRatio, st.barCenterX1, st.barCenterX2, tk1 - tk0);
        printf("    restore: restoreErr=%dpx isZoomed=%d\n", restoreErr, IsZoomed(hwnd) ? 1 : 0);
    }

    // ------------------------------------------------------------------------
    // Candidate Z (Requirement #5): Set WS_EX_LAYERED alpha=255 FIRST, THEN move off-screen!
    // Check if BOTH WGC and SharedThumbnailVisual regain live updates off-screen!
    // ------------------------------------------------------------------------
    if (!origIsUlw) {
        writeRecoveryJournalAtomic(journalPath, { origEntry });
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, static_cast<LONG_PTR>(origEntry.exStyle) | WS_EX_LAYERED);
        BOOL okAlpha255 = SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
        const int offX = GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) + 2000;
        const int offY = origEntry.origRect.top;
        BOOL okMove = SetWindowPos(hwnd, nullptr, offX, offY, 0, 0,
            SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
        Sleep(180);

        uint32_t tkW0 = isAnimatedHelper ? getHelperTick(hwnd) : 0;
        auto wgcZ = probeWindowWgc(device, context, hwnd, 500, true, L"");
        uint32_t tkW1 = isAnimatedHelper ? getHelperTick(hwnd) : 0;

        uint32_t tkS0 = isAnimatedHelper ? getHelperTick(hwnd) : 0;
        std::wstring bmpPrefixZ = allowSaveBmp ? (L"hide_layered255_offscreen_" + tag) : L"";
        auto stZ = probeSharedThumbnailOnOpaqueBackdrop(device, hwnd, 300, bmpPrefixZ, true);
        uint32_t tkS1 = isAnimatedHelper ? getHelperTick(hwnd) : 0;

        restoreSingleJournalEntry(origEntry);
        DeleteFileW(journalPath.c_str());
        Sleep(120);

        LONG_PTR postEx = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        RECT restored{};
        GetWindowRect(hwnd, &restored);
        int restoreErr = std::max({
            std::abs(restored.left - origEntry.origRect.left),
            std::abs(restored.top - origEntry.origRect.top),
            std::abs(restored.right - origEntry.origRect.right),
            std::abs(restored.bottom - origEntry.origRect.bottom)
        });

        printf("  [Candidate Z (Req #5): WS_EX_LAYERED(alpha=255) + Off-screen]\n");
        printf("    apply: lwa255Ok=%d swpOk=%d\n", okAlpha255, okMove);
        printf("    WGC off-screen: frames=%d size=%dx%d nonBlack=%.3f temporalDiff=%.4f tickDelta=%u\n",
            wgcZ.framesReceived, wgcZ.width, wgcZ.height, wgcZ.nonBlackRatio, wgcZ.temporalDiffRatio, tkW1 - tkW0);
        printf("    SharedThumb off-screen: createHr=0x%08X ROI nonBlack=%.3f temporalDiff=%.4f redBarX=%d->%d tickDelta=%u\n",
            (unsigned)stZ.createHr, stZ.nonBlackRatio, stZ.temporalDiffRatio, stZ.barCenterX1, stZ.barCenterX2, tkS1 - tkS0);
        printf("    restore: restoreErr=%dpx exStyleMatch=%s\n",
            restoreErr, (postEx == static_cast<LONG_PTR>(origEntry.exStyle)) ? "YES" : "NO");
    }
}

// Raw observations of one kill/recover cycle; each caller applies its own pass criteria.
struct KillCycleObs {
    bool victimStarted = false;
    DWORD waitRes = WAIT_FAILED;
    DWORD victimExit = STILL_ACTIVE; // Meaningful only when the victim quit by itself before signalling ready.
    LONG_PTR hiddenEx = 0;
    bool hiddenHasLwa = false;
    BYTE hiddenAlpha = 255;
    RECT hiddenRc{};
    bool hitAtOrigCenter = false;
    DWORD recExit = 999;
};

// Returns the exit code of `--recover`; 999 = could not start, 998 = hung and was terminated.
DWORD runRecoverProcess(const std::wstring& journalPath) {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstringstream recCmd;
    recCmd << L"\"" << exePath << L"\" --recover \"" << journalPath << L"\"";
    std::wstring recStr = recCmd.str();
    STARTUPINFOW rsi{}; rsi.cb = sizeof(rsi);
    PROCESS_INFORMATION rpi{};
    DWORD recExit = 999;
    if (CreateProcessW(nullptr, recStr.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &rsi, &rpi)) {
        if (WaitForSingleObject(rpi.hProcess, 3000) == WAIT_OBJECT_0) {
            GetExitCodeProcess(rpi.hProcess, &recExit);
        } else {
            // A hung recovery process could still move the window later and spoil the next round.
            TerminateProcess(rpi.hProcess, 998);
            WaitForSingleObject(rpi.hProcess, 1000);
            recExit = 998;
        }
        CloseHandle(rpi.hProcess);
        CloseHandle(rpi.hThread);
    }
    return recExit;
}

KillCycleObs runKillCycle(
    HWND target,
    const std::wstring& journalPath,
    const std::wstring& evtName,
    const wchar_t* hideMode,
    POINT origCenter,
    DWORD settleBeforeObserveMs) {
    KillCycleObs obs{};
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);

    HANDLE hEvt = CreateEventW(nullptr, TRUE, FALSE, evtName.c_str());
    if (!hEvt) return obs;

    std::wstringstream cmd;
    cmd << L"\"" << exePath << L"\" --kill-victim "
        << std::hex << reinterpret_cast<uintptr_t>(target) << std::dec
        << L" \"" << journalPath << L"\" \"" << evtName << L"\" " << hideMode;
    std::wstring cmdStr = cmd.str();

    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdStr.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(hEvt);
        return obs;
    }
    obs.victimStarted = true;

    // Also wait on the process: a victim that refuses (e.g. exit 12) would otherwise cost the full timeout.
    HANDLE waits[2] = { hEvt, pi.hProcess };
    obs.waitRes = WaitForMultipleObjects(2, waits, FALSE, 3000);
    CloseHandle(hEvt);
    if (obs.waitRes == WAIT_OBJECT_0 + 1) GetExitCodeProcess(pi.hProcess, &obs.victimExit);
    if (settleBeforeObserveMs > 0) Sleep(settleBeforeObserveMs);

    // Verify the window really was hidden BEFORE killing the victim process!
    obs.hiddenEx = GetWindowLongPtrW(target, GWL_EXSTYLE);
    COLORREF curKey = 0; DWORD curFlags = 0;
    obs.hiddenHasLwa = (GetLayeredWindowAttributes(target, &curKey, &obs.hiddenAlpha, &curFlags) != FALSE);
    GetWindowRect(target, &obs.hiddenRc);
    obs.hitAtOrigCenter = isVisibleOnDesktopPoint(target, origCenter);

    // Hard-kill the worker process (simulating sudden crash / Task Manager kill)!
    TerminateProcess(pi.hProcess, 9);
    WaitForSingleObject(pi.hProcess, 1000);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    // Run independent recovery process --recover <journalPath>
    obs.recExit = runRecoverProcess(journalPath);
    Sleep(80);
    return obs;
}

int maxRectErrorPx(const RECT& a, const RECT& b) {
    return static_cast<int>(std::max({
        std::abs(a.left - b.left),
        std::abs(a.top - b.top),
        std::abs(a.right - b.right),
        std::abs(a.bottom - b.bottom)
    }));
}

// Requirement #4: 10x Crash-Kill Recovery Stress Test (journal -> transparent+moved -> TerminateProcess -> --recover)
void runCrashKillRecoveryTest(ID3D11Device* device, ID3D11DeviceContext* context) {
    printf("\n--- [2F] 10x Crash-Kill Recovery Stress Test (Req #4) ---\n");
    HelperProcess target{};
    if (!launchHelperWindow(L"standard", 1100, 300, 720, 480, L"SpikeCrashRecoveryTarget", target)) {
        printf("  ERROR: Failed to launch target window for crash-kill test.\n");
        return;
    }

    RECT origRect{};
    GetWindowRect(target.hwnd, &origRect);
    LONG_PTR origEx = GetWindowLongPtrW(target.hwnd, GWL_EXSTYLE);
    POINT centerPt{ (origRect.left + origRect.right) / 2, (origRect.top + origRect.bottom) / 2 };
    std::wstring journalPath = getOutputDir() + L"\\crash_kill_journal.txt";

    int passCount = 0;
    for (int round = 1; round <= 10; ++round) {
        std::wstring evtName = L"StageDeckSpikeKillReady_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(round);
        KillCycleObs obs = runKillCycle(target.hwnd, journalPath, evtName, L"transparent", centerPt, 0);
        if (!obs.victimStarted) {
            printf("  Round %2d: FAIL (CreateProcess victim failed)\n", round);
            continue;
        }
        bool wasHiddenBeforeKill = (obs.waitRes == WAIT_OBJECT_0 && obs.hiddenHasLwa && obs.hiddenAlpha == 0 &&
            obs.hiddenRc.left != origRect.left);

        // Verify 100% restoration!
        LONG_PTR postEx = GetWindowLongPtrW(target.hwnd, GWL_EXSTYLE);
        RECT postRc{};
        GetWindowRect(target.hwnd, &postRc);
        int rectErr = maxRectErrorPx(postRc, origRect);
        bool hitOk = isVisibleOnDesktopPoint(target.hwnd, centerPt);
        bool visOk = (IsWindowVisible(target.hwnd) != FALSE);
        bool roundOk = wasHiddenBeforeKill && (obs.recExit == 0) && (postEx == origEx) && (rectErr == 0) && visOk;

        if (round == 10) {
            auto wgcCheck = probeWindowWgc(device, context, target.hwnd, 250, true);
            roundOk = roundOk && (wgcCheck.nonBlackRatio > 0.9);
            printf("  Round 10 final WGC check: nonBlack=%.3f hitVisible=%s\n",
                wgcCheck.nonBlackRatio, hitOk ? "YES" : "NO");
        }
        if (roundOk) passCount++;
        else {
            printf("  Round %2d: FAIL (wasHidden=%d recExit=%lu exMatch=%d rectErr=%d vis=%d)\n",
                round, wasHiddenBeforeKill ? 1 : 0, obs.recExit, (postEx == origEx) ? 1 : 0, rectErr, visOk ? 1 : 0);
        }
    }
    printf("  10x Crash-Kill Recovery Result: %d/10 PASS (style + LWA + placement + 0px rect restored)\n", passCount);
    target.close();
}

// Requirement #6: Elevated window check ONLY tests WGC capture (in Exp 1) and whether style/pos can be modified (NO elevation!).
void probeElevatedStyleAccess(HWND elevatedHwnd) {
    printf("\n--- [2G] Elevated Window Style Access Check (No Elevation, Req #6) ---\n");
    if (!elevatedHwnd || !IsWindow(elevatedHwnd)) {
        printf("  未验证 (需启用 --real-windows 并显式传入 --elevated-hwnd)\n");
        return;
    }
    printf("  Target: %s\n", describeWindowSafe(elevatedHwnd).c_str());
    LONG_PTR origEx = GetWindowLongPtrW(elevatedHwnd, GWL_EXSTYLE);
    SetLastError(0);
    LONG_PTR prev = SetWindowLongPtrW(elevatedHwnd, GWL_EXSTYLE, origEx | WS_EX_LAYERED);
    DWORD errStyle = GetLastError();
    if (prev != 0 && errStyle == 0) {
        // Restore immediately if it unexpectedly succeeded!
        SetWindowLongPtrW(elevatedHwnd, GWL_EXSTYLE, origEx);
    }
    RECT rc{};
    GetWindowRect(elevatedHwnd, &rc);
    SetLastError(0);
    BOOL okSwp = SetWindowPos(elevatedHwnd, nullptr, rc.left, rc.top, 0, 0,
        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    DWORD errSwp = okSwp ? 0 : GetLastError();
    printf("  SetWindowLongPtrW(GWL_EXSTYLE): ret=0x%llX GetLastError=%lu (5=ERROR_ACCESS_DENIED)\n",
        static_cast<unsigned long long>(prev), errStyle);
    printf("  SetWindowPos(no-op move):       ok=%d GetLastError=%lu (5=ERROR_ACCESS_DENIED)\n",
        okSwp, errSwp);
}

// ============================================================================
// Recheck: occlusion liveness + extended crash-kill recovery
// ============================================================================

constexpr double kLiveDiffThreshold = 0.0005;

struct ScopedHelper {
    HelperProcess p{};
    ScopedHelper() = default;
    ScopedHelper(const ScopedHelper&) = delete;
    ScopedHelper& operator=(const ScopedHelper&) = delete;
    ~ScopedHelper() { p.close(); }
};

struct WinState {
    LONG_PTR ex = 0;
    bool hasLwa = false;
    COLORREF key = 0;
    BYTE alpha = 255;
    DWORD flags = 0;
    RECT rc{};
    UINT showCmd = 0;
    bool zoomed = false;
    bool visible = false;
};

WinState readWinState(HWND hwnd) {
    WinState s{};
    s.ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (s.ex & WS_EX_LAYERED) {
        s.hasLwa = (GetLayeredWindowAttributes(hwnd, &s.key, &s.alpha, &s.flags) != FALSE);
    }
    GetWindowRect(hwnd, &s.rc);
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (GetWindowPlacement(hwnd, &wp)) s.showCmd = wp.showCmd;
    s.zoomed = (IsZoomed(hwnd) != FALSE);
    int cloaked = 0;
    DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    s.visible = IsWindowVisible(hwnd) && !IsIconic(hwnd) && cloaked == 0;
    return s;
}

bool lwaMatches(const WindowJournalEntry& e, const WinState& s) {
    if ((e.hasLwa != 0) != s.hasLwa) return false;
    if (!s.hasLwa) return true;
    return s.key == static_cast<COLORREF>(e.lwaColorKey) &&
        s.alpha == static_cast<BYTE>(e.lwaAlpha) &&
        s.flags == static_cast<DWORD>(e.lwaFlags);
}

bool sameWinState(const WinState& a, const WinState& b) {
    return a.ex == b.ex && a.hasLwa == b.hasLwa &&
        (!a.hasLwa || (a.key == b.key && a.alpha == b.alpha && a.flags == b.flags)) &&
        maxRectErrorPx(a.rc, b.rc) == 0 && a.showCmd == b.showCmd;
}

bool isUlwEntry(const WindowJournalEntry& e) {
    return e.wasLayered && !e.hasLwa;
}

// Every path that hides a window goes through this guard, so an early return or exception still restores it.
class HideGuard {
public:
    HideGuard(const WindowJournalEntry& entry, std::wstring journalPath)
        : entry_(entry), journalPath_(std::move(journalPath)) {}
    HideGuard(const HideGuard&) = delete;
    HideGuard& operator=(const HideGuard&) = delete;
    ~HideGuard() {
        try {
            if (armed_) {
                printf("    [guard] 提前退出，执行恢复\n");
                restoreNow();
            }
        } catch (...) {
        }
    }

    HWND hwnd() const { return reinterpret_cast<HWND>(static_cast<uintptr_t>(entry_.hwnd)); }
    const WindowJournalEntry& entry() const { return entry_; }
    double restoredAtMs() const { return restoredAtMs_; }

    // The journal must be on disk before the first style change, otherwise a crash leaves nothing to recover from.
    bool arm() {
        if (isUlwEntry(entry_)) {
            printf("    拒绝：ULW 窗口不得调用 SetLayeredWindowAttributes\n");
            return false;
        }
        if (!writeRecoveryJournalAtomic(journalPath_, { entry_ })) {
            printf("    写恢复日志失败，未改动窗口: %s\n", wideToUtf8(journalPath_).c_str());
            return false;
        }
        armed_ = true;
        printf("    恢复日志: %s\n", wideToUtf8(journalPath_).c_str());
        return true;
    }

    bool applyTransparent() {
        if (!armed_) return false;
        SetLastError(0);
        LONG_PTR prev = SetWindowLongPtrW(hwnd(), GWL_EXSTYLE,
            static_cast<LONG_PTR>(entry_.exStyle) | WS_EX_LAYERED | WS_EX_TRANSPARENT);
        const DWORD errStyle = GetLastError();
        if (prev == 0 && errStyle != 0) {
            printf("    SetWindowLongPtrW 失败 err=%lu\n", errStyle);
            return false;
        }
        if (!SetLayeredWindowAttributes(hwnd(), 0, 0, LWA_ALPHA)) {
            printf("    SetLayeredWindowAttributes 失败 err=%lu\n", GetLastError());
            return false;
        }
        // Some windows silently refuse style changes, so read the state back instead of trusting the return values.
        WinState s = readWinState(hwnd());
        if (!(s.ex & WS_EX_LAYERED) || !(s.ex & WS_EX_TRANSPARENT) || !s.hasLwa || s.alpha != 0) {
            printf("    设置后回读不符 ex=0x%llX hasLwa=%d alpha=%u\n",
                static_cast<unsigned long long>(s.ex), s.hasLwa ? 1 : 0, s.alpha);
            return false;
        }
        return true;
    }

    // restoreSingleJournalEntry ignores API failures, so success is decided by reading the state back.
    bool restoreNow() {
        if (!armed_) return true;
        armed_ = false;
        std::string reason;
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (attempt > 0) Sleep(100);
            bool called = restoreSingleJournalEntry(entry_, &reason);
            restoredAtMs_ = nowMs();
            if (called && stateMatches()) {
                if (!DeleteFileW(journalPath_.c_str())) {
                    printf("    恢复成功，但删除日志失败 err=%lu: %s\n", GetLastError(), wideToUtf8(journalPath_).c_str());
                }
                return true;
            }
        }
        printf("    恢复失败 (%s)，日志已保留: %s\n", reason.c_str(), wideToUtf8(journalPath_).c_str());
        return false;
    }

    // For a change that was already undone by the caller: drop the journal without touching the window again.
    bool disarmIfMatching() {
        if (!armed_) return true;
        if (!stateMatches()) return false;
        armed_ = false;
        DeleteFileW(journalPath_.c_str());
        return true;
    }

    bool stateMatches(std::string* detail = nullptr) const {
        if (!IsWindow(hwnd())) {
            if (detail) *detail = "窗口已不存在";
            return false;
        }
        WinState s = readWinState(hwnd());
        const bool exOk = (s.ex == static_cast<LONG_PTR>(entry_.exStyle));
        const bool lwaOk = lwaMatches(entry_, s);
        const int rectErr = maxRectErrorPx(s.rc, entry_.origRect);
        if (detail) {
            char buf[160]{};
            snprintf(buf, sizeof(buf), "exStyle=%s LWA=%s 矩形误差=%dpx",
                exOk ? "一致" : "不一致", lwaOk ? "一致" : "不一致", rectErr);
            *detail = buf;
        }
        return exOk && lwaOk && rectErr == 0;
    }

private:
    WindowJournalEntry entry_{};
    std::wstring journalPath_;
    bool armed_ = false;
    double restoredAtMs_ = 0.0;
};

void pumpFor(double ms) {
    const double endT = nowMs() + ms;
    do {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(5);
    } while (nowMs() < endT);
}

// Same per-pixel criterion as probeWindowWgc, so the numbers stay comparable with earlier runs.
double pixelDiffRatio(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.empty() || a.size() != b.size()) return 0.0;
    const size_t total = a.size() / 4;
    size_t diffCount = 0;
    for (size_t i = 0; i < total; ++i) {
        const size_t k = i * 4;
        int d = std::abs(int(a[k]) - int(b[k])) + std::abs(int(a[k + 1]) - int(b[k + 1])) + std::abs(int(a[k + 2]) - int(b[k + 2]));
        if (d > 18) ++diffCount;
    }
    return static_cast<double>(diffCount) / static_cast<double>(std::max<size_t>(1, total));
}

// Shared by the frame callback through shared_ptr: a callback may still be running after the event is revoked.
struct RecheckCapState {
    std::mutex mtx;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> first;
    ComPtr<ID3D11Texture2D> last;
    int bucketFrames = 0;
    int totalFrames = 0;
    bool stopped = false;
    HRESULT copyHr = S_OK;
    bool trackChanges = false;
    std::vector<uint8_t> refPixels;
    std::vector<double> changeTimes;

    bool ensureTextures(ID3D11Texture2D* src) {
        D3D11_TEXTURE2D_DESC d{};
        src->GetDesc(&d);
        if (first && last) {
            D3D11_TEXTURE2D_DESC have{};
            last->GetDesc(&have);
            if (have.Width == d.Width && have.Height == d.Height) return true;
            first.Reset();
            last.Reset();
            bucketFrames = 0;
        }
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        d.MiscFlags = 0;
        d.MipLevels = 1;
        d.ArraySize = 1;
        copyHr = device->CreateTexture2D(&d, nullptr, &first);
        if (SUCCEEDED(copyHr)) copyHr = device->CreateTexture2D(&d, nullptr, &last);
        return SUCCEEDED(copyHr);
    }

    bool readPixels(ID3D11Texture2D* tex, std::vector<uint8_t>& out) {
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        D3D11_MAPPED_SUBRESOURCE m{};
        copyHr = context->Map(tex, 0, D3D11_MAP_READ, 0, &m);
        if (FAILED(copyHr)) return false;
        const size_t stride = static_cast<size_t>(d.Width) * 4;
        out.resize(stride * d.Height);
        for (UINT y = 0; y < d.Height; ++y) {
            std::memcpy(out.data() + y * stride, static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch, stride);
        }
        context->Unmap(tex, 0);
        return true;
    }

    void onFrame(ID3D11Texture2D* tex, double arrivedMs) {
        std::lock_guard<std::mutex> lock(mtx);
        if (stopped || !ensureTextures(tex)) return;
        if (bucketFrames == 0) context->CopyResource(first.Get(), tex);
        context->CopyResource(last.Get(), tex);
        ++bucketFrames;
        ++totalFrames;
        if (trackChanges) {
            std::vector<uint8_t> cur;
            if (!readPixels(last.Get(), cur)) return;
            if (refPixels.empty()) {
                refPixels = std::move(cur);
            } else if (pixelDiffRatio(refPixels, cur) > kLiveDiffThreshold) {
                // The reference only advances on a real change, so slow drifts still add up to a detection.
                changeTimes.push_back(arrivedMs);
                refPixels = std::move(cur);
            }
        }
    }
};

class RecheckWgcSession {
public:
    RecheckWgcSession() = default;
    RecheckWgcSession(const RecheckWgcSession&) = delete;
    RecheckWgcSession& operator=(const RecheckWgcSession&) = delete;
    ~RecheckWgcSession() { stop(); }

    HRESULT start(ID3D11Device* device, ID3D11DeviceContext* context, HWND hwnd, bool trackChanges) {
        try {
            state_ = std::make_shared<RecheckCapState>();
            state_->device = device;
            state_->context = context;
            state_->trackChanges = trackChanges;

            ComPtr<IDXGIDevice> dxgi;
            HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&dxgi));
            if (FAILED(hr)) return hr;
            winrt::com_ptr<::IInspectable> insp;
            hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), insp.put());
            if (FAILED(hr)) return hr;
            auto rtDevice = insp.as<wd3d::IDirect3DDevice>();

            auto interop = winrt::get_activation_factory<wcap::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
            wcap::GraphicsCaptureItem item{ nullptr };
            hr = interop->CreateForWindow(hwnd,
                winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(), winrt::put_abi(item));
            if (FAILED(hr)) return hr;
            const auto sz = item.Size();
            if (sz.Width <= 0 || sz.Height <= 0) return E_INVALIDARG;

            pool_ = wcap::Direct3D11CaptureFramePool::CreateFreeThreaded(
                rtDevice, wdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, sz);
            session_ = pool_.CreateCaptureSession(item);
            try { session_.IsBorderRequired(false); } catch (...) {}
            try { session_.IsCursorCaptureEnabled(false); } catch (...) {}

            auto st = state_;
            token_ = pool_.FrameArrived([st](wcap::Direct3D11CaptureFramePool const& sender, auto const&) {
                const double arrived = nowMs();
                try {
                    auto frame = sender.TryGetNextFrame();
                    if (!frame) return;
                    auto access = frame.Surface().template as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                    ComPtr<ID3D11Texture2D> tex;
                    if (SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&tex)))) st->onFrame(tex.Get(), arrived);
                } catch (...) {
                }
            });
            hasToken_ = true;
            session_.StartCapture();
            return S_OK;
        } catch (winrt::hresult_error const& e) {
            return e.code();
        } catch (...) {
            return E_FAIL;
        }
    }

    void stop() noexcept {
        try {
            if (state_) {
                std::lock_guard<std::mutex> lock(state_->mtx);
                state_->stopped = true;
            }
            if (pool_ && hasToken_) pool_.FrameArrived(token_);
            hasToken_ = false;
            if (session_) session_.Close();
            if (pool_) pool_.Close();
            session_ = nullptr;
            pool_ = nullptr;
        } catch (...) {
        }
    }

    // Closes the current one-second bucket. diff compares its first and last frame.
    HRESULT takeBucket(int& frames, double& diff) {
        std::vector<uint8_t> a, b;
        HRESULT hr = S_OK;
        {
            std::lock_guard<std::mutex> lock(state_->mtx);
            frames = state_->bucketFrames;
            state_->bucketFrames = 0;
            hr = state_->copyHr;
            if (frames >= 2 && SUCCEEDED(hr)) {
                if (!state_->readPixels(state_->first.Get(), a) || !state_->readPixels(state_->last.Get(), b)) hr = state_->copyHr;
            }
        }
        diff = (frames >= 2) ? pixelDiffRatio(a, b) : 0.0;
        return hr;
    }

    int totalFrames() {
        std::lock_guard<std::mutex> lock(state_->mtx);
        return state_->totalFrames;
    }

    std::vector<double> changesSince(double t0) {
        std::lock_guard<std::mutex> lock(state_->mtx);
        std::vector<double> out;
        for (double t : state_->changeTimes) {
            if (t >= t0) out.push_back(t);
        }
        return out;
    }

private:
    std::shared_ptr<RecheckCapState> state_;
    wcap::Direct3D11CaptureFramePool pool_{ nullptr };
    wcap::GraphicsCaptureSession session_{ nullptr };
    winrt::event_token token_{};
    bool hasToken_ = false;
};

// ---- Occlusion checks ----

RECT frameBounds(HWND hwnd) {
    RECT rc{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) GetWindowRect(hwnd, &rc);
    return rc;
}

RECT virtualScreenRect() {
    const int x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    return RECT{ x, y, x + GetSystemMetrics(SM_CXVIRTUALSCREEN), y + GetSystemMetrics(SM_CYVIRTUALSCREEN) };
}

bool isAboveInZOrder(HWND upper, HWND lower) {
    int guard = 0;
    for (HWND h = GetWindow(upper, GW_HWNDNEXT); h && guard < 5000; h = GetWindow(h, GW_HWNDNEXT), ++guard) {
        if (h == lower) return true;
    }
    return false;
}

// "Covered" must be proven, otherwise a FROZEN/LIVE verdict would describe a partially visible window.
bool isFullyCoveredBy(HWND occluder, HWND target) {
    if (!IsWindow(occluder) || !IsWindowVisible(occluder) || IsIconic(occluder)) return false;
    RECT tgt = frameBounds(target);
    RECT screen = virtualScreenRect();
    RECT tgtOnScreen{};
    if (!IntersectRect(&tgtOnScreen, &tgt, &screen)) return false;
    RECT occ = frameBounds(occluder);
    const bool contains = occ.left <= tgtOnScreen.left && occ.top <= tgtOnScreen.top &&
        occ.right >= tgtOnScreen.right && occ.bottom >= tgtOnScreen.bottom;
    return contains && isAboveInZOrder(occluder, target);
}

double visibleFraction(HWND hwnd) {
    RECT rc = frameBounds(hwnd);
    int hit = 0, total = 0;
    for (int iy = 1; iy <= 5; ++iy) {
        for (int ix = 1; ix <= 5; ++ix) {
            POINT pt{ rc.left + (rc.right - rc.left) * ix / 6, rc.top + (rc.bottom - rc.top) * iy / 6 };
            ++total;
            if (isVisibleOnDesktopPoint(hwnd, pt)) ++hit;
        }
    }
    return static_cast<double>(hit) / total;
}

// ---- Per-second environment measurement ----

enum class SecondVerdict { Live, Frozen, SourceStalled };

struct EnvResult {
    bool valid = false;
    HRESULT hr = S_OK;
    std::string invalidReason;
    std::vector<SecondVerdict> seconds;

    int count(SecondVerdict v) const {
        return static_cast<int>(std::count(seconds.begin(), seconds.end(), v));
    }
    bool allLive() const {
        return valid && !seconds.empty() && count(SecondVerdict::Live) == static_cast<int>(seconds.size());
    }
    // First second (1-based) after which nothing was LIVE again; 0 = not frozen.
    int frozenFrom() const {
        int start = 0;
        for (size_t i = 0; i < seconds.size(); ++i) {
            if (seconds[i] == SecondVerdict::Frozen) {
                if (start == 0) start = static_cast<int>(i) + 1;
            } else if (seconds[i] == SecondVerdict::Live) {
                start = 0;
            }
        }
        return start;
    }
    std::string summary() const {
        if (!valid) return "无效(" + invalidReason + ")";
        char buf[200]{};
        const int from = frozenFrom();
        snprintf(buf, sizeof(buf), "LIVE %d/%d 秒, FROZEN %d 秒%s, %s",
            count(SecondVerdict::Live), static_cast<int>(seconds.size()), count(SecondVerdict::Frozen),
            count(SecondVerdict::SourceStalled) > 0 ? ", 有源头停更秒" : "",
            from == 0 ? (count(SecondVerdict::Frozen) > 0 ? "未持续冻结(有间歇无变化)" : "未冻结") : "");
        std::string s = buf;
        if (from > 0) s += "从第 " + std::to_string(from) + " 秒开始冻结";
        return s;
    }
};

EnvResult measureEnvironment(
    ID3D11Device* device, ID3D11DeviceContext* context,
    HWND target, const char* envTag, int seconds, bool isHelper, HWND occluder) {
    EnvResult r{};
    if (occluder && !isFullyCoveredBy(occluder, target)) {
        r.invalidReason = "遮挡窗口未能完全盖住目标";
        printf("    [%s] 无效：%s\n", envTag, r.invalidReason.c_str());
        return r;
    }
    RecheckWgcSession sess;
    r.hr = sess.start(device, context, target, false);
    if (FAILED(r.hr)) {
        char buf[64]{};
        snprintf(buf, sizeof(buf), "WGC 启动失败 hr=0x%08X", static_cast<unsigned>(r.hr));
        r.invalidReason = buf;
        printf("    [%s] 无效：%s\n", envTag, buf);
        return r;
    }

    uint32_t prevTick = isHelper ? getHelperTick(target) : 0;
    double nextBoundary = nowMs();
    for (int s = 1; s <= seconds; ++s) {
        nextBoundary += 1000.0;
        const double remain = nextBoundary - nowMs();
        if (remain > 0.0) pumpFor(remain);
        if (!IsWindow(target)) {
            r.invalidReason = "目标窗口中途消失";
            printf("    [%s] 无效：%s\n", envTag, r.invalidReason.c_str());
            return r;
        }
        int frames = 0;
        double diff = 0.0;
        HRESULT hr = sess.takeBucket(frames, diff);
        if (FAILED(hr)) {
            r.hr = hr;
            r.invalidReason = "帧回读失败";
            printf("    [%s] 无效：%s hr=0x%08X\n", envTag, r.invalidReason.c_str(), static_cast<unsigned>(hr));
            return r;
        }
        SecondVerdict v = (frames >= 2 && diff > kLiveDiffThreshold) ? SecondVerdict::Live : SecondVerdict::Frozen;
        char tickStr[48] = "";
        if (isHelper) {
            const uint32_t tick = getHelperTick(target);
            const uint32_t delta = tick - prevTick;
            prevTick = tick;
            snprintf(tickStr, sizeof(tickStr), " 源头tick增量=%u", delta);
            // Without proof that the source kept changing, "no change captured" says nothing about capture.
            if (v == SecondVerdict::Frozen && delta == 0) v = SecondVerdict::SourceStalled;
        }
        r.seconds.push_back(v);
        printf("    [%s] 第 %2d 秒: 帧=%d diff=%.5f%s => %s\n", envTag, s, frames, diff, tickStr,
            v == SecondVerdict::Live ? "LIVE" : (v == SecondVerdict::Frozen ? "FROZEN" : "源头停更(不计)"));
    }
    if (occluder && !isFullyCoveredBy(occluder, target)) {
        r.invalidReason = "测量期间遮挡失效";
        printf("    [%s] 无效：%s\n", envTag, r.invalidReason.c_str());
        return r;
    }
    r.valid = true;
    printf("    [%s] 小结：%s\n", envTag, r.summary().c_str());
    return r;
}

struct SummaryRow {
    std::string item;
    std::string result;
};

bool launchFullCover(HWND target, ScopedHelper& occ) {
    RECT rc{};
    GetWindowRect(target, &rc);
    const int x = rc.left - 40, y = rc.top - 40;
    const int w = (rc.right - rc.left) + 80, h = (rc.bottom - rc.top) + 80;
    if (!launchHelperWindow(L"standard", x, y, w, h, L"SpikeRecheckOccluder", occ.p)) return false;
    // NOSENDCHANGING keeps DefWindowProc from clamping the occluder to the screen-sized track limit.
    SetWindowPos(occ.p.hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_NOSENDCHANGING);
    pumpFor(300);
    return true;
}

bool launchMaximizedCover(HWND target, ScopedHelper& occ) {
    RECT rc{};
    GetWindowRect(target, &rc);
    if (!launchHelperWindow(L"standard", rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
            L"SpikeRecheckMaxOccluder", occ.p)) return false;
    ShowWindow(occ.p.hwnd, SW_MAXIMIZE);
    SetWindowPos(occ.p.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    pumpFor(400);
    return IsZoomed(occ.p.hwnd) != FALSE;
}

// Returns false only when the window could not be put back exactly as it was.
bool runOcclusionTarget(
    ID3D11Device* device, ID3D11DeviceContext* context,
    const char* label, const std::wstring& tag,
    HWND hwnd, bool isHelper,
    std::vector<SummaryRow>& rows) {
    printf("\n=== [A] %s (%s) ===\n", label, describeWindowSafe(hwnd).c_str());
    auto unverified = [&](const char* why) {
        printf("  未验证：%s\n", why);
        rows.push_back({ std::string("A ") + label, std::string("未验证 (") + why + ")" });
        return true;
    };
    if (!IsWindow(hwnd)) return unverified("HWND 无效");
    if (GetAncestor(hwnd, GA_ROOT) != hwnd) return unverified("不是顶层窗口");
    WinState pre = readWinState(hwnd);
    if (!pre.visible) return unverified("窗口不可见、最小化或被 cloak");

    WindowJournalEntry entry{};
    if (!captureWindowJournalEntry(hwnd, entry)) return unverified("读取原始状态失败");
    if (isUlwEntry(entry)) return unverified("ULW 窗口不允许设 alpha");

    // Told apart from "hiding froze it": without a visible baseline a static page would look like a freeze.
    const double visFrac = visibleFraction(hwnd);
    printf("  收纳前基线（可见点比例 %.0f%%%s）\n", visFrac * 100.0, visFrac < 0.5 ? "，多数被遮挡" : "");
    EnvResult base = measureEnvironment(device, context, hwnd, "基线", 1, isHelper, nullptr);

    const std::wstring journalPath = getOutputDir() + L"\\recheck_journal_" + tag + L".txt";
    EnvResult a{}, b{}, c{};
    bool proven = false;
    const char* skipReason = "(a) 未证明 LIVE";
    ScopedHelper occ;
    HideGuard guard(entry, journalPath);
    if (!guard.arm()) {
        rows.push_back({ std::string("A ") + label, "未验证 (写日志失败)" });
        return true;
    }
    if (!guard.applyTransparent()) {
        const bool okRestore = guard.restoreNow();
        rows.push_back({ std::string("A ") + label, okRestore ? "未验证 (无法设透明，已恢复)" : "恢复失败(日志保留)" });
        return okRestore;
    }
    pumpFor(150);

    printf("  (a) 不遮挡 3 秒\n");
    a = measureEnvironment(device, context, hwnd, "a 不遮挡", 3, isHelper, nullptr);
    // A helper's own tick proves the source moves; other windows must be LIVE in every second of (a).
    proven = isHelper ? (a.valid && a.count(SecondVerdict::SourceStalled) < static_cast<int>(a.seconds.size())) : a.allLive();
    if (!isHelper && a.valid && !proven) {
        skipReason = (base.valid && base.allLive()) ? "(a) 不 LIVE，但收纳前为 LIVE：收纳动作本身可能导致停更" : "(a) 不 LIVE，且收纳前也不 LIVE：源头可能没有变化";
    } else if (!a.valid) {
        skipReason = "(a) 测量无效";
    }

    double occRemovedMs = 0.0;
    bool restoreOk = true;
    std::string restageText;
    bool occUp = false;
    if (proven) {
        printf("  (b) 不透明窗口完全盖住 10 秒\n");
        {
            ScopedHelper cover;
            if (launchFullCover(hwnd, cover)) {
                b = measureEnvironment(device, context, hwnd, "b 完全盖住", 10, isHelper, cover.p.hwnd);
            } else {
                b.invalidReason = "遮挡窗口启动失败";
                printf("    [b] 无效：%s\n", b.invalidReason.c_str());
            }
        }
        printf("  (c) 最大化窗口盖住 10 秒\n");
        occUp = launchMaximizedCover(hwnd, occ);
        if (occUp) {
            c = measureEnvironment(device, context, hwnd, "c 最大化盖住", 10, isHelper, occ.p.hwnd);
        } else {
            c.invalidReason = "最大化遮挡窗口启动失败";
            printf("    [c] 无效：%s\n", c.invalidReason.c_str());
        }
    } else {
        printf("  (b)(c) 未验证：%s\n", skipReason);
    }

    // Restore + how long until the picture moves again. The session is warm beforehand, so its start-up is not counted.
    printf("  恢复与重新登台\n");
    RecheckWgcSession restage;
    HRESULT rhr = restage.start(device, context, hwnd, true);
    if (SUCCEEDED(rhr)) {
        const double deadline = nowMs() + 800.0;
        while (nowMs() < deadline && restage.totalFrames() == 0) pumpFor(10);
    } else {
        printf("    登台测量会话启动失败 hr=0x%08X\n", static_cast<unsigned>(rhr));
    }
    const uint32_t tick0 = isHelper ? getHelperTick(hwnd) : 0;
    restoreOk = guard.restoreNow();
    const double t0 = guard.restoredAtMs();
    if (occ.p.hwnd) ShowWindow(occ.p.hwnd, SW_HIDE);
    occRemovedMs = nowMs();
    if (SUCCEEDED(rhr)) {
        // Discard frames from before the restore so the follow-up verdict only covers the time after it.
        int dropFrames = 0;
        double dropDiff = 0.0;
        restage.takeBucket(dropFrames, dropDiff);
        const double liveStart = nowMs();
        std::vector<double> changes;
        while (nowMs() < t0 + 3000.0) {
            pumpFor(25);
            changes = restage.changesSince(t0);
            if (changes.size() >= 3 && nowMs() >= liveStart + 1500.0) break;
        }
        int frames = 0;
        double diff = 0.0;
        HRESULT bhr = restage.takeBucket(frames, diff);
        const bool live = SUCCEEDED(bhr) && frames >= 2 && diff > kLiveDiffThreshold;
        const uint32_t tickDelta = isHelper ? getHelperTick(hwnd) - tick0 : 0;
        char buf[320]{};
        if (changes.empty()) {
            snprintf(buf, sizeof(buf), "3 秒内未见内容变化 (帧=%d)", frames);
        } else {
            // The first change may be the restore redraw itself; the third one shows that motion really resumed.
            snprintf(buf, sizeof(buf), "首个变化帧 %.1fms (距移除遮挡 %+.1fms), 第3个变化帧 %s, 恢复后%s",
                changes[0] - t0, changes[0] - occRemovedMs,
                changes.size() >= 3 ? (std::to_string(static_cast<int>(changes[2] - t0)) + "ms").c_str() : "未出现",
                live ? "LIVE" : "FROZEN");
        }
        restageText = buf;
        if (isHelper) restageText += ", tick增量=" + std::to_string(tickDelta);
        if (!proven) restageText = "未验证(源头未证明): " + restageText;
        printf("    %s\n", restageText.c_str());
    } else {
        restageText = "未测(会话启动失败)";
    }
    restage.stop();
    occ.p.close();

    std::string detail;
    const bool finalOk = guard.stateMatches(&detail);
    restoreOk = restoreOk && finalOk;
    printf("  restore 结果: %s (%s, 日志%s)\n", restoreOk ? "OK" : "FAIL", detail.c_str(),
        GetFileAttributesW(journalPath.c_str()) == INVALID_FILE_ATTRIBUTES ? "已删除" : "仍在");

    const std::string name = std::string("A ") + label;
    rows.push_back({ name + " 基线", base.summary() });
    rows.push_back({ name + " (a)不遮挡", a.summary() });
    rows.push_back({ name + " (b)完全盖住", proven ? b.summary() : std::string("未验证 (") + skipReason + ")" });
    rows.push_back({ name + " (c)最大化盖住", proven ? c.summary() : std::string("未验证 (") + skipReason + ")" });
    rows.push_back({ name + " 重新登台", restageText });
    rows.push_back({ name + " 恢复", std::string(restoreOk ? "PASS " : "FAIL ") + detail });
    return restoreOk;
}

// ---- Extended crash-kill recovery ----

struct KillCase {
    const char* label;
    const wchar_t* tag;
    const wchar_t* helperMode;
    const wchar_t* hideMode;
    bool maximize;
    int expectAlpha;   // -1 = no LWA expected.
    bool expectUlw;
};

bool runKillCase(
    ID3D11Device* device, ID3D11DeviceContext* context,
    const KillCase& kc, std::vector<SummaryRow>& rows) {
    constexpr int kRounds = 5;
    constexpr int kExtraAttempts = 3;
    const std::string name = std::string("B ") + kc.label;
    printf("\n=== [B] %s (hideMode=%s) ===\n", kc.label, wideToUtf8(kc.hideMode).c_str());

    ScopedHelper target;
    if (!launchHelperWindow(kc.helperMode, 1000, 260, 680, 440, std::wstring(L"SpikeRecheckKill_") + kc.tag, target.p)) {
        printf("  目标窗口启动失败\n");
        rows.push_back({ name, "未验证 (目标启动失败)" });
        return false;
    }
    HWND hwnd = target.p.hwnd;
    if (kc.maximize) {
        ShowWindow(hwnd, SW_MAXIMIZE);
        Sleep(400);
    }

    WindowJournalEntry base{};
    const bool captured = captureWindowJournalEntry(hwnd, base);
    const WinState basis = readWinState(hwnd);
    printf("  基线: rect=(%ld,%ld,%ld,%ld) ex=0x%llX wasLayered=%d hasLwa=%d alpha=%u flags=0x%X showCmd=%u zoomed=%d\n",
        base.origRect.left, base.origRect.top, base.origRect.right, base.origRect.bottom,
        static_cast<unsigned long long>(base.exStyle), base.wasLayered, base.hasLwa, base.lwaAlpha, base.lwaFlags,
        static_cast<unsigned>(base.placement.showCmd), basis.zoomed ? 1 : 0);
    bool baselineOk = captured && basis.visible;
    baselineOk = baselineOk && (!kc.maximize || (basis.zoomed && base.placement.showCmd == SW_SHOWMAXIMIZED));
    if (kc.expectAlpha >= 0) baselineOk = baselineOk && base.hasLwa && static_cast<int>(base.lwaAlpha) == kc.expectAlpha;
    baselineOk = baselineOk && (isUlwEntry(base) == kc.expectUlw);
    if (baselineOk && kc.expectUlw) {
        auto m = probeWindowWgc(device, context, hwnd, 250, true);
        printf("  基线 WGC nonBlack=%.3f\n", m.nonBlackRatio);
        baselineOk = (m.nonBlackRatio > 0.9);
    }
    if (!baselineOk) {
        printf("  未验证：基线状态与预期不符\n");
        rows.push_back({ name, "未验证 (基线不符)" });
        return false;
    }

    const bool offscreen = (wcscmp(kc.hideMode, L"offscreen") == 0);
    const POINT center{ (base.origRect.left + base.origRect.right) / 2, (base.origRect.top + base.origRect.bottom) / 2 };
    const std::wstring journal = getOutputDir() + L"\\recheck_kill_" + kc.tag + L".txt";
    const RECT screen = virtualScreenRect();

    int pass = 0, done = 0, invalid = 0;
    for (int attempt = 1; done < kRounds && attempt <= kRounds + kExtraAttempts; ++attempt) {
        const std::wstring evt = L"StageDeckSpikeRecheckKill_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
            kc.tag + L"_" + std::to_wstring(attempt);
        // The ULW helper repaints with a rect it read earlier, so give a possible jump-back time to show up.
        KillCycleObs obs = runKillCycle(hwnd, journal, evt, kc.hideMode, center, offscreen ? 60 : 0);

        const bool ready = obs.victimStarted && obs.waitRes == WAIT_OBJECT_0;
        bool hidden = false;
        if (offscreen) {
            RECT inter{};
            const bool outside = !IntersectRect(&inter, &obs.hiddenRc, &screen) &&
                MonitorFromRect(&obs.hiddenRc, MONITOR_DEFAULTTONULL) == nullptr;
            hidden = ready && outside && !obs.hitAtOrigCenter &&
                obs.hiddenEx == static_cast<LONG_PTR>(base.exStyle) && !obs.hiddenHasLwa;
        } else {
            // Whole rect instead of only left: a maximized window may move along one edge only.
            hidden = ready && obs.hiddenHasLwa && obs.hiddenAlpha == 0 && (obs.hiddenEx & WS_EX_TRANSPARENT) &&
                maxRectErrorPx(obs.hiddenRc, base.origRect) > 0;
        }

        const WinState post = readWinState(hwnd);
        const bool exOk = (post.ex == static_cast<LONG_PTR>(base.exStyle));
        const bool lwaOk = lwaMatches(base, post);
        const bool showOk = (post.showCmd == static_cast<UINT>(base.placement.showCmd)) && (!kc.maximize || post.zoomed);
        const int rectErr = maxRectErrorPx(post.rc, base.origRect);
        double nonBlack = -1.0;
        bool contentOk = true;
        if (kc.expectUlw) {
            nonBlack = probeWindowWgc(device, context, hwnd, 250, true).nonBlackRatio;
            contentOk = (nonBlack > 0.9);
        }
        const bool restored = obs.recExit == 0 && exOk && lwaOk && showOk && rectErr == 0 && post.visible && contentOk;

        char contentStr[40] = "";
        if (kc.expectUlw) snprintf(contentStr, sizeof(contentStr), " nonBlack=%.3f", nonBlack);
        printf("  尝试 %d: 强杀前已隐藏=%d (ready=%d ex=0x%llX hasLwa=%d alpha=%u rect=(%ld,%ld,%ld,%ld) 命中原位=%d victimExit=%lu) "
            "recExit=%lu | ex=%d LWA=%d(alpha=%u) showCmd=%u zoomed=%d 矩形误差=%dpx 可见=%d%s",
            attempt, hidden ? 1 : 0, ready ? 1 : 0, static_cast<unsigned long long>(obs.hiddenEx),
            obs.hiddenHasLwa ? 1 : 0, obs.hiddenAlpha,
            obs.hiddenRc.left, obs.hiddenRc.top, obs.hiddenRc.right, obs.hiddenRc.bottom, obs.hitAtOrigCenter ? 1 : 0, obs.victimExit,
            obs.recExit, exOk ? 1 : 0, lwaOk ? 1 : 0, post.hasLwa ? post.alpha : 255u, post.showCmd, post.zoomed ? 1 : 0,
            rectErr, post.visible ? 1 : 0, contentStr);

        if (offscreen && ready && !hidden && restored) {
            // Nothing to recover from, so this round proves neither success nor failure.
            ++invalid;
            printf(" => 无效(强杀前未在屏幕外，疑为 ULW 窗口自己用旧坐标重绘跳回；不计入，补测)\n");
        } else {
            ++done;
            const bool ok = hidden && restored;
            if (ok) ++pass;
            printf(" => %s%s\n", ok ? "PASS" : "FAIL",
                (!ok && kc.expectUlw && rectErr > 0 && maxRectErrorPx(post.rc, obs.hiddenRc) == 0)
                    ? " (矩形等于隐藏位置：疑为 ULW 窗口自己用旧坐标重绘，需与恢复逻辑区分)" : "");
        }

        // A leftover hidden window would make every following round meaningless.
        if (!restored) {
            restoreSingleJournalEntry(base);
            Sleep(120);
        }
        DeleteFileW(journal.c_str());
        if (!sameWinState(readWinState(hwnd), basis)) {
            printf("  无法把目标恢复到基线，终止本项\n");
            break;
        }
    }
    char buf[128]{};
    snprintf(buf, sizeof(buf), "%s %d/%d PASS (无效轮 %d)", (pass == kRounds) ? "PASS" : "FAIL", pass, kRounds, invalid);
    printf("  结果: %s\n", buf);
    rows.push_back({ name, buf });
    return pass == kRounds;
}

bool readWholeFile(const std::wstring& path, std::string& out) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return false;
    char buf[1024]{};
    size_t n = 0;
    out.clear();
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f);
    return true;
}

bool writeWholeFile(const std::wstring& path, const std::string& data) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) return false;
    const bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    return (fclose(f) == 0) && ok;
}

bool runCorruptJournalTest(std::vector<SummaryRow>& rows) {
    printf("\n=== [B] 损坏日志：--recover 不得崩溃、不得误改窗口 ===\n");
    ScopedHelper target;
    if (!launchHelperWindow(L"standard", 1000, 260, 680, 440, L"SpikeRecheckCorrupt", target.p)) {
        printf("  目标窗口启动失败\n");
        rows.push_back({ "B 损坏日志", "未验证 (目标启动失败)" });
        return false;
    }
    HWND hwnd = target.p.hwnd;
    WindowJournalEntry entry{};
    if (!captureWindowJournalEntry(hwnd, entry)) {
        rows.push_back({ "B 损坏日志", "未验证 (读取原始状态失败)" });
        return false;
    }
    // Hide through the guard: its own intact journal stays the safety net while the test damages a separate file.
    HideGuard guard(entry, getOutputDir() + L"\\recheck_corrupt_safety.txt");
    if (!guard.arm() || !guard.applyTransparent()) {
        const bool okRestore = guard.restoreNow();
        rows.push_back({ "B 损坏日志", okRestore ? "未验证 (无法隐藏目标)" : "恢复失败(日志保留)" });
        return false;
    }
    SetWindowPos(hwnd, nullptr, entry.origRect.left + 80, entry.origRect.top + 40, 0, 0,
        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);

    const std::wstring path = getOutputDir() + L"\\recheck_corrupt_journal.txt";
    std::string full;
    bool ok = writeRecoveryJournalAtomic(path, { entry }) && readWholeFile(path, full);
    std::string two;
    ok = ok && writeRecoveryJournalAtomic(path, { entry, entry }) && readWholeFile(path, two);
    const size_t headerLen = full.find('\n') + 1;
    if (!ok || full.size() < headerLen + 10) {
        printf("  生成测试日志失败\n");
        rows.push_back({ "B 损坏日志", "未验证 (生成测试日志失败)" });
        DeleteFileW(path.c_str());
        guard.restoreNow();
        return false;
    }

    struct CorruptCase { const char* label; std::string data; bool expectRestored; };
    const CorruptCase cases[] = {
        { "截断一半", full.substr(0, full.size() / 2), false },
        { "只截掉末尾数字一位(字段数仍够)", full.substr(0, full.size() - 2), false },
        { "只剩文件头(0 条)", full.substr(0, headerLen), false },
        { "空文件", std::string(), false },
        { "第二条被截断", two.substr(0, two.size() - 20), true },
    };
    bool allOk = true;
    for (const auto& cc : cases) {
        if (!writeWholeFile(path, cc.data)) {
            printf("  [%s] 写测试文件失败\n", cc.label);
            allOk = false;
            continue;
        }
        std::vector<WindowJournalEntry> parsed;
        const bool readOk = readRecoveryJournal(path, parsed);
        const WinState before = readWinState(hwnd);
        const DWORD rc = runRecoverProcess(path);
        Sleep(80);
        const WinState after = readWinState(hwnd);
        const bool untouched = sameWinState(before, after);
        const bool crashed = (rc >= 0xC0000000u) || rc == 998 || rc == 999;
        // The surviving first record must still be applied; every other case has no usable record and must not touch the window.
        const bool restored = (after.ex == static_cast<LONG_PTR>(entry.exStyle)) && lwaMatches(entry, after) &&
            maxRectErrorPx(after.rc, entry.origRect) == 0;
        const bool windowOk = cc.expectRestored ? (restored && !untouched) : untouched;
        const bool caseOk = !readOk && !crashed && rc != 0 && windowOk;
        printf("  [%s] 大小=%zu readRecoveryJournal=%d 有效条目=%zu | --recover 返回码=%lu(0x%lX) 崩溃/未运行=%d 窗口未被改动=%d(应%s) 日志保留=%d => %s\n",
            cc.label, cc.data.size(), readOk ? 1 : 0, parsed.size(), rc, rc, crashed ? 1 : 0, untouched ? 1 : 0, cc.expectRestored ? "恢复" : "不动",
            GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES ? 0 : 1, caseOk ? "PASS" : "FAIL");
        allOk = allOk && caseOk;
    }
    DeleteFileW(path.c_str());

    const bool restoreOk = guard.restoreNow();
    printf("  目标恢复: %s\n", restoreOk ? "OK" : "FAIL(日志保留)");
    allOk = allOk && restoreOk;
    rows.push_back({ "B 损坏日志", allOk ? "PASS" : "FAIL" });
    return allOk;
}

// ============================================================================
// Recheck: Chromium wake-up after re-stage, and ways to keep it painting while stowed
// ============================================================================

constexpr int kStripHeight = 36;

// Holds our own opaque bar window; it must disappear on every path because it is topmost.
struct ScopedWindow {
    HWND hwnd = nullptr;
    ScopedWindow() = default;
    ScopedWindow(const ScopedWindow&) = delete;
    ScopedWindow& operator=(const ScopedWindow&) = delete;
    ~ScopedWindow() { if (hwnd) DestroyWindow(hwnd); }
};

struct ChromiumCtx {
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    HWND hwnd = nullptr;
    WindowJournalEntry entry{};
    std::wstring journalPath;
    double startMs = 0.0;
    bool passiveWakeWorks = false; // Some round came back without any action, so waiting is worth it.

    double elapsedSec() const { return (nowMs() - startMs) / 1000.0; }
};

// How tall the part of `target` is that stays unoccluded under Chromium's rule: windows that are layered with alpha<255,
// WS_EX_TRANSPARENT or WS_EX_TOOLWINDOW do not occlude. Foreign windows count too, so a user's own maximized window
// above the strip cannot pass off as "our occluder left a gap".
int modelExposedHeight(HWND target, RECT* outBox = nullptr) {
    RECT tgt = frameBounds(target);
    RECT screen = virtualScreenRect();
    RECT onScreen{};
    if (outBox) *outBox = RECT{};
    if (!IntersectRect(&onScreen, &tgt, &screen)) return 0;
    HRGN rgn = CreateRectRgnIndirect(&onScreen);
    if (!rgn) return 0;
    int guard = 0;
    for (HWND h = GetTopWindow(nullptr); h && h != target && guard < 5000; h = GetWindow(h, GW_HWNDNEXT), ++guard) {
        if (!IsWindowVisible(h) || IsIconic(h)) continue;
        int cloaked = 0;
        DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
        if (cloaked) continue;
        const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        if (ex & (WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW)) continue;
        if (ex & WS_EX_LAYERED) {
            COLORREF key = 0; BYTE alpha = 255; DWORD flags = 0;
            const bool opaque = GetLayeredWindowAttributes(h, &key, &alpha, &flags) &&
                !(flags & LWA_COLORKEY) && (!(flags & LWA_ALPHA) || alpha == 255);
            if (!opaque) continue;
        }
        RECT rc = frameBounds(h);
        HRGN sub = CreateRectRgnIndirect(&rc);
        if (sub) {
            CombineRgn(rgn, rgn, sub, RGN_DIFF);
            DeleteObject(sub);
        }
    }
    RECT box{};
    const int kind = GetRgnBox(rgn, &box);
    DeleteObject(rgn);
    if (kind == NULLREGION || kind == 0) return 0;
    if (outBox) *outBox = box;
    return box.bottom - box.top;
}

bool isOwnHelperWindow(HWND hwnd) {
    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, 64);
    return wcscmp(cls, L"StageDeckSpikeHelper") == 0;
}

// What a real re-stage does: raise + foreground. Returns whether the foreground was actually obtained.
bool bringToFront(HWND hwnd) {
    SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    HWND fg = GetForegroundWindow();
    if (fg == hwnd) return true;
    if (fg && isOwnHelperWindow(fg)) {
        DWORD_PTR ignored = 0;
        SendMessageTimeoutW(fg, kHelperMsgGiveForeground, reinterpret_cast<WPARAM>(hwnd), 0, SMTO_ABORTIFHUNG, 500, &ignored);
    }
    if (GetForegroundWindow() != hwnd) {
        // Windows refuses SetForegroundWindow from a background process unless it shares the foreground's input queue.
        fg = GetForegroundWindow();
        const DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
        const DWORD me = GetCurrentThreadId();
        const bool attached = fgTid != 0 && fgTid != me && AttachThreadInput(me, fgTid, TRUE);
        SetForegroundWindow(hwnd);
        if (attached) AttachThreadInput(me, fgTid, FALSE);
    }
    const double deadline = nowMs() + 400.0;
    while (GetForegroundWindow() != hwnd && nowMs() < deadline) Sleep(10);
    return GetForegroundWindow() == hwnd;
}

// Waits until the window is LIVE in some 500 ms slice.
bool waitUntilLive(ChromiumCtx& cx, double timeoutMs) {
    RecheckWgcSession s;
    if (FAILED(s.start(cx.device, cx.context, cx.hwnd, false))) return false;
    const double endT = nowMs() + timeoutMs;
    do {
        int frames = 0;
        double diff = 0.0;
        pumpFor(500);
        if (SUCCEEDED(s.takeBucket(frames, diff)) && frames >= 2 && diff > kLiveDiffThreshold) return true;
    } while (nowMs() < endT);
    return false;
}

// Precondition for every round: original state and provably painting, otherwise the round would measure leftovers.
bool ensureReady(ChromiumCtx& cx, double passiveMs, std::string& why) {
    {
        HideGuard g(cx.entry, cx.journalPath);
        if (!g.stateMatches()) {
            if (!g.arm() || !g.restoreNow()) {
                why = "起始状态与原始状态不符且无法恢复";
                return false;
            }
        }
    }
    if (waitUntilLive(cx, passiveMs)) return true;
    const bool gotFg = bringToFront(cx.hwnd);
    printf("    未自行恢复 LIVE，改用置前唤醒 (取得前台=%d)\n", gotFg ? 1 : 0);
    if (waitUntilLive(cx, 2000.0)) return true;
    why = "无法唤醒";
    return false;
}

// ---- Experiment 1: wake-up ----

enum class WakeMethod { W0, W1, W2, W3, W4 };

const char* wakeMethodLabel(WakeMethod m) {
    switch (m) {
    case WakeMethod::W0: return "W0 先关遮挡再恢复样式，不做别的";
    case WakeMethod::W1: return "W1 恢复->移除遮挡->HWND_TOP";
    case WakeMethod::W2: return "W2 恢复->移除遮挡->HWND_TOP+前台";
    case WakeMethod::W3: return "W3 先恢复样式再移除遮挡，不做别的";
    default: return "W4 恢复->移除遮挡->1px 尺寸抖动";
    }
}

// Returns false only when the window could not be put back exactly as it was.
bool runWakeRound(ChromiumCtx& cx, WakeMethod m, std::vector<SummaryRow>& rows) {
    const char* label = wakeMethodLabel(m);
    printf("\n  --- [唤醒] %s ---\n", label);
    std::string why;
    if (!ensureReady(cx, 1000.0, why)) {
        printf("    未验证：%s\n", why.c_str());
        rows.push_back({ label, "未验证 (" + why + ")" });
        return true;
    }

    ScopedHelper occ;
    HideGuard guard(cx.entry, cx.journalPath);
    RecheckWgcSession track;
    auto abortRound = [&](const char* reason) {
        const bool ok = guard.restoreNow();
        printf("    未验证：%s\n", reason);
        rows.push_back({ label, std::string("未验证 (") + reason + ")" + (ok ? "" : " 恢复失败") });
        return ok;
    };
    if (!guard.arm()) return abortRound("写日志失败");
    if (!guard.applyTransparent()) return abortRound("无法设透明");
    pumpFor(100);
    // One session spans hide, cover and restore, so a session that DWM stops meanwhile shows up as such.
    HRESULT hr = track.start(cx.device, cx.context, cx.hwnd, true);
    if (FAILED(hr)) return abortRound("WGC 会话启动失败");
    if (!launchMaximizedCover(cx.hwnd, occ)) return abortRound("遮挡窗口启动失败");
    if (!isFullyCoveredBy(occ.p.hwnd, cx.hwnd)) return abortRound("遮挡窗口未能完全盖住目标");

    int frozenSeconds = 0;
    {
        int f = 0;
        double d = 0.0;
        track.takeBucket(f, d);
    }
    for (int s = 1; s <= 3; ++s) {
        pumpFor(1000);
        int frames = 0;
        double diff = 0.0;
        if (FAILED(track.takeBucket(frames, diff))) return abortRound("帧回读失败");
        const bool live = frames >= 2 && diff > kLiveDiffThreshold;
        if (s >= 2 && !live) ++frozenSeconds;
        printf("    [盖住] 第 %d 秒: 帧=%d diff=%.5f => %s\n", s, frames, diff, live ? "LIVE" : "FROZEN");
    }
    const bool frozenConfirmed = (frozenSeconds == 2);

    bool restored = false;
    double removedAt = 0.0;
    auto removeCover = [&] {
        occ.p.close();
        removedAt = nowMs();
    };
    if (m == WakeMethod::W0) {
        printf("    顺序: 移除遮挡(close) -> 恢复样式\n");
        removeCover();
        restored = guard.restoreNow();
    } else {
        printf("    顺序: 恢复样式 -> 移除遮挡(close)\n");
        restored = guard.restoreNow();
        removeCover();
    }
    const double t0 = guard.restoredAtMs();

    std::string action = "无";
    bool actionOk = true;
    if (m == WakeMethod::W1) {
        const BOOL ok = SetWindowPos(cx.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        action = std::string("HWND_TOP ok=") + (ok ? "1" : "0");
        actionOk = (ok != FALSE);
    } else if (m == WakeMethod::W2) {
        const bool fg = bringToFront(cx.hwnd);
        action = std::string("HWND_TOP+前台, 取得前台=") + (fg ? "1" : "0");
        actionOk = fg;
    } else if (m == WakeMethod::W4) {
        // The style guard is already spent here; the size change gets its own journal so a crash in between is recoverable.
        HideGuard jitter(cx.entry, cx.journalPath);
        if (restored && jitter.arm()) {
            const RECT& r = cx.entry.origRect;
            const BOOL ok1 = SetWindowPos(cx.hwnd, nullptr, 0, 0, r.right - r.left + 1, r.bottom - r.top,
                SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            const BOOL ok2 = SetWindowPos(cx.hwnd, nullptr, 0, 0, r.right - r.left, r.bottom - r.top,
                SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            // Disarm instead of a full restore: SetWindowPlacement would itself poke the window and blur what the jitter did.
            const bool back = jitter.disarmIfMatching() || jitter.restoreNow();
            restored = restored && back;
            action = std::string("1px 抖动 ok=") + (ok1 && ok2 ? "1" : "0") + (back ? "" : " 还原失败");
            actionOk = ok1 && ok2 && back;
        } else {
            action = "1px 抖动未执行";
            actionOk = false;
        }
    }
    const double actionDone = nowMs();

    std::vector<double> changes;
    const double watchEnd = std::max(t0, removedAt) + 5000.0;
    while (nowMs() < watchEnd) {
        pumpFor(25);
        changes = track.changesSince(t0);
        if (changes.size() >= 3 && nowMs() >= actionDone + 800.0) break;
    }
    const size_t totalChanges = changes.size();
    const int oldFrames = track.totalFrames();
    track.stop();

    const double vis = visibleFraction(cx.hwnd);
    EnvResult fresh = measureEnvironment(cx.device, cx.context, cx.hwnd, "新会话", 1, false, nullptr);
    const bool freshLive = fresh.allLive();
    const bool oldLive = totalChanges >= 3;

    std::string detail;
    const bool stateOk = guard.stateMatches(&detail) && restored;

    char timing[160]{};
    if (totalChanges == 0) {
        snprintf(timing, sizeof(timing), "5 秒内无变化帧 (旧会话累计帧=%d)", oldFrames);
    } else {
        snprintf(timing, sizeof(timing), "第1变化帧 %.0fms (距移除遮挡 %+.0fms), 第3变化帧 %s",
            changes[0] - t0, changes[0] - removedAt,
            oldLive ? (std::to_string(static_cast<int>(changes[2] - t0)) + "ms").c_str() : "未出现");
    }
    const char* diagnosis =
        oldLive ? "已恢复实时" :
        freshLive ? "旧会话无变化而新会话 LIVE：旧会话已停" :
        "新旧会话都无变化：Chromium 没有在画";
    std::string verdict;
    if (!frozenConfirmed) verdict = "未验证(盖住期间并未冻结)";
    else if (vis <= 0.0) verdict = "无效(恢复后完全不可见)";
    else if (!actionOk) verdict = "未验证(方法本身未成功执行)";
    else verdict = diagnosis;

    if (m == WakeMethod::W0 || m == WakeMethod::W3) {
        if (frozenConfirmed && oldLive) cx.passiveWakeWorks = true;
    }
    printf("    动作: %s\n", action.c_str());
    printf("    旧会话: %s | 新会话 1 秒: %s | 可见点 %.0f%% | 恢复: %s\n",
        timing, freshLive ? "LIVE" : "FROZEN", vis * 100.0, detail.c_str());
    printf("    结论: %s\n", verdict.c_str());
    char row[420]{};
    snprintf(row, sizeof(row), "%s | 旧会话: %s | 新会话: %s | 可见 %.0f%% | %s%s",
        verdict.c_str(), timing, freshLive ? "LIVE" : "FROZEN", vis * 100.0, action.c_str(), stateOk ? "" : " | 恢复FAIL");
    rows.push_back({ label, row });
    return stateOk;
}

// ---- Experiment 2: keep it painting while stowed ----

struct StripTarget {
    HWND hwnd = nullptr;
    const char* tag = "";
    bool isHelper = false;
    EnvResult result{};
};

// Measures several windows over the same seconds; each has its own session.
bool measureTogether(ChromiumCtx& cx, std::vector<StripTarget>& targets, int seconds, const char* caseTag) {
    std::vector<std::unique_ptr<RecheckWgcSession>> sess;
    std::vector<uint32_t> prevTick;
    for (auto& t : targets) {
        auto s = std::make_unique<RecheckWgcSession>();
        t.result.hr = s->start(cx.device, cx.context, t.hwnd, false);
        if (FAILED(t.result.hr)) {
            t.result.invalidReason = "WGC 启动失败";
            return false;
        }
        sess.push_back(std::move(s));
        prevTick.push_back(t.isHelper ? getHelperTick(t.hwnd) : 0);
    }
    double boundary = nowMs();
    for (int s = 1; s <= seconds; ++s) {
        boundary += 1000.0;
        const double remain = boundary - nowMs();
        if (remain > 0.0) pumpFor(remain);
        for (size_t i = 0; i < targets.size(); ++i) {
            StripTarget& t = targets[i];
            if (!IsWindow(t.hwnd)) {
                t.result.invalidReason = "目标窗口中途消失";
                return false;
            }
            int frames = 0;
            double diff = 0.0;
            if (FAILED(sess[i]->takeBucket(frames, diff))) {
                t.result.invalidReason = "帧回读失败";
                return false;
            }
            SecondVerdict v = (frames >= 2 && diff > kLiveDiffThreshold) ? SecondVerdict::Live : SecondVerdict::Frozen;
            char tickStr[48] = "";
            if (t.isHelper) {
                const uint32_t tick = getHelperTick(t.hwnd);
                const uint32_t delta = tick - prevTick[i];
                prevTick[i] = tick;
                snprintf(tickStr, sizeof(tickStr), " tick增量=%u", delta);
                if (v == SecondVerdict::Frozen && delta == 0) v = SecondVerdict::SourceStalled;
            }
            t.result.seconds.push_back(v);
            printf("    [%s %s] 第 %d 秒%s: 帧=%d diff=%.5f%s => %s\n", caseTag, t.tag, s, s == 1 ? "(过渡)" : "",
                frames, diff, tickStr,
                v == SecondVerdict::Live ? "LIVE" : (v == SecondVerdict::Frozen ? "FROZEN" : "源头停更(不计)"));
        }
    }
    for (auto& t : targets) t.result.valid = true;
    return true;
}

// The first second is the transition; only the rest decides.
std::string stripVerdict(const EnvResult& r) {
    if (!r.valid) return "无效(" + r.invalidReason + ")";
    int live = 0, frozen = 0, total = 0;
    for (size_t i = 1; i < r.seconds.size(); ++i) {
        ++total;
        if (r.seconds[i] == SecondVerdict::Live) ++live;
        else if (r.seconds[i] == SecondVerdict::Frozen) ++frozen;
    }
    char buf[120]{};
    snprintf(buf, sizeof(buf), "%s (第2~%d秒 LIVE %d/%d, FROZEN %d)",
        (live == total && total > 0) ? "LIVE" : (live == 0 && frozen > 0 ? "FROZEN" : "部分LIVE"),
        static_cast<int>(r.seconds.size()), live, total, frozen);
    return buf;
}

enum class StripPlace { None, TopAtZero, TopAtOnePx, BottomAtEight };
enum class CoverKind { Maximized, MaximizedAlpha254, BelowStrip };

struct StripCase {
    const char* label;
    StripPlace place;
    CoverKind cover;
    bool topBar;
    bool withHelper;
    int expectExposed; // Model-visible height; 0 = fully covered, -1 = alpha-254 cover (does not occlude in the model).
};

// Moves by the visible frame, because GetWindowRect includes invisible borders that would spoil a 1 px exposure.
bool placeFrameTop(HWND hwnd, int frameTop) {
    for (int i = 0; i < 2; ++i) {
        RECT wr{};
        GetWindowRect(hwnd, &wr);
        const RECT fb = frameBounds(hwnd);
        if (fb.top == frameTop) return true;
        if (!SetWindowPos(hwnd, nullptr, wr.left, wr.top + (frameTop - fb.top), 0, 0,
                SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING)) return false;
        pumpFor(60);
    }
    return frameBounds(hwnd).top == frameTop;
}

bool moveIntoStrip(HWND hwnd, StripPlace place) {
    if (place == StripPlace::None) return true;
    const RECT fb = frameBounds(hwnd);
    int top = 0;
    if (place == StripPlace::TopAtOnePx) top = kStripHeight - 1;
    else if (place == StripPlace::BottomAtEight) top = 8 - (fb.bottom - fb.top);
    return placeFrameTop(hwnd, top);
}

bool launchCover(const StripCase& sc, HWND target, ScopedHelper& occ) {
    const int sw = GetSystemMetrics(SM_CXSCREEN);
    const int sh = GetSystemMetrics(SM_CYSCREEN);
    if (sc.cover != CoverKind::BelowStrip) {
        if (!launchMaximizedCover(target, occ)) return false;
        if (sc.cover == CoverKind::MaximizedAlpha254) {
            // Allowed here: the occluder is our own helper window, not a real one.
            SetWindowLongPtrW(occ.p.hwnd, GWL_EXSTYLE, GetWindowLongPtrW(occ.p.hwnd, GWL_EXSTYLE) | WS_EX_LAYERED);
            if (!SetLayeredWindowAttributes(occ.p.hwnd, 0, 254, LWA_ALPHA)) return false;
            pumpFor(150);
        }
        return true;
    }
    if (!launchHelperWindow(L"standard", 0, kStripHeight, 800, 600, L"SpikeRecheckStripOccluder", occ.p)) return false;
    SetWindowPos(occ.p.hwnd, HWND_TOPMOST, -20, kStripHeight, sw + 40, sh, SWP_NOACTIVATE | SWP_NOSENDCHANGING);
    pumpFor(200);
    // Its visible frame, not its window rect, must start exactly at the strip edge for a 1 px gap to be 1 px.
    return placeFrameTop(occ.p.hwnd, kStripHeight);
}

bool coverStillValid(const StripCase& sc, HWND target, const ScopedHelper& occ, HWND bar, std::string& why) {
    if (sc.cover != CoverKind::BelowStrip) {
        if (!isFullyCoveredBy(occ.p.hwnd, target)) {
            why = "遮挡窗口未能完全盖住目标";
            return false;
        }
        return true;
    }
    const RECT fb = frameBounds(target);
    const RECT of = frameBounds(occ.p.hwnd);
    RECT screen = virtualScreenRect();
    if (!isAboveInZOrder(occ.p.hwnd, target) || of.top != kStripHeight || of.left > std::max(fb.left, screen.left) ||
        of.right < std::min(fb.right, screen.right) || of.bottom < std::min(fb.bottom, screen.bottom)) {
        why = "条带下方遮挡不完整";
        return false;
    }
    if (bar) {
        const RECT bf = frameBounds(bar);
        if (!isAboveInZOrder(bar, target) || bf.top > 0 || bf.bottom < kStripHeight ||
            bf.left > std::max(fb.left, screen.left) || bf.right < std::min(fb.right, screen.right)) {
            why = "顶栏窗口没有盖住露出部分";
            return false;
        }
    }
    return true;
}

// Returns false only when a window could not be put back exactly as it was.
bool runStripCase(ChromiumCtx& cx, const StripCase& sc, std::vector<SummaryRow>& rows) {
    printf("\n  --- [防冻结] %s ---\n", sc.label);
    auto unverified = [&](const std::string& why) {
        printf("    未验证：%s\n", why.c_str());
        rows.push_back({ sc.label, "未验证 (" + why + ")" });
        return true;
    };
    std::string why;
    if (!ensureReady(cx, cx.passiveWakeWorks ? 5000.0 : 1000.0, why)) return unverified(why);
    // The window was on stage a moment ago in real use; being on top also keeps foreign windows off the strip.
    const bool gotFg = bringToFront(cx.hwnd);

    ScopedHelper second;
    ScopedHelper occ;
    ScopedWindow bar;
    WindowJournalEntry secondEntry{};
    if (sc.withHelper) {
        if (!launchHelperWindow(L"standard", 700, 300, 720, 480, L"SpikeRecheckStripSecond", second.p)) {
            return unverified("第二个窗口启动失败");
        }
        if (!captureWindowJournalEntry(second.p.hwnd, secondEntry)) return unverified("读取第二个窗口状态失败");
    }
    HideGuard guard(cx.entry, cx.journalPath);
    HideGuard secondGuard(secondEntry, cx.journalPath + L".second.txt");
    auto restoreAll = [&] {
        const bool a = guard.restoreNow();
        const bool b = secondGuard.restoreNow();
        return a && b;
    };
    auto abortCase = [&](const std::string& reason) {
        const bool ok = restoreAll();
        printf("    未验证：%s\n", reason.c_str());
        rows.push_back({ sc.label, "未验证 (" + reason + ")" + (ok ? "" : " 恢复失败") });
        return ok;
    };
    if (!guard.arm()) return abortCase("写日志失败");
    if (!guard.applyTransparent()) return abortCase("无法设透明");
    if (!moveIntoStrip(cx.hwnd, sc.place)) return abortCase("目标无法移到条带");
    if (sc.withHelper) {
        if (!secondGuard.arm() || !secondGuard.applyTransparent()) return abortCase("第二个窗口无法设透明");
        if (!moveIntoStrip(second.p.hwnd, sc.place)) return abortCase("第二个窗口无法移到条带");
    }
    if (!launchCover(sc, cx.hwnd, occ)) return abortCase("遮挡窗口启动或定位失败");
    if (sc.topBar) {
        bar.hwnd = createSolidBackdropWindow(0, 0, GetSystemMetrics(SM_CXSCREEN), kStripHeight, RGB(34, 36, 40), true);
        if (!bar.hwnd) return abortCase("顶栏窗口创建失败");
        SetWindowPos(bar.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        pumpFor(100);
    }

    std::vector<StripTarget> targets;
    targets.push_back({ cx.hwnd, "chromium", false, {} });
    if (sc.withHelper) targets.push_back({ second.p.hwnd, "helper", true, {} });

    bool geometryOk = true;
    for (const auto& t : targets) {
        RECT box{};
        const int exposed = modelExposedHeight(t.hwnd, &box);
        const RECT fb = frameBounds(t.hwnd);
        printf("    [%s] 外框=(%ld,%ld,%ld,%ld) 按Chromium规则的可见高度=%d (预期 %s)\n", t.tag,
            fb.left, fb.top, fb.right, fb.bottom, exposed,
            sc.expectExposed >= 0 ? std::to_string(sc.expectExposed).c_str() : "整窗");
        if (!coverStillValid(sc, t.hwnd, occ, bar.hwnd, why)) geometryOk = false;
        if (sc.expectExposed == 0 && exposed != 0) { geometryOk = false; why = "仍有可见区域"; }
        if (sc.expectExposed > 0 && exposed != sc.expectExposed) {
            geometryOk = false;
            why = exposed == 0 ? "条带被其他窗口盖住" : "露出高度与预期不符";
        }
        if (sc.expectExposed < 0 && exposed == 0) { geometryOk = false; why = "被其他不透明窗口盖住"; }
    }
    if (!geometryOk) return abortCase(why);

    const bool measured = measureTogether(cx, targets, 6, sc.label);
    bool stillOk = true;
    for (const auto& t : targets) {
        if (!coverStillValid(sc, t.hwnd, occ, bar.hwnd, why)) stillOk = false;
    }
    if (!stillOk) {
        for (auto& t : targets) {
            t.result.valid = false;
            t.result.invalidReason = "测量期间" + why;
        }
    }

    std::string d1;
    const bool restored = restoreAll();
    const bool stateOk = guard.stateMatches(&d1) && restored;
    occ.p.close();

    std::string text;
    for (const auto& t : targets) {
        if (!text.empty()) text += "; ";
        text += std::string(t.tag) + "=" + stripVerdict(t.result);
    }
    if (!measured) text += " [测量中断]";
    text += std::string(" | 恢复 ") + (stateOk ? "OK " : "FAIL ") + d1 + (gotFg ? "" : " | 未取得前台");
    printf("    结果: %s\n", text.c_str());
    rows.push_back({ sc.label, text });
    return stateOk;
}

template <typename Fn>
void runGuardedItem(const char* what, std::vector<SummaryRow>& rows, bool& allOk, Fn&& fn) {
    // The catch is what forces stack unwinding, i.e. what makes the restore guards run on an exception.
    try {
        if (!fn()) allOk = false;
    } catch (winrt::hresult_error const& e) {
        printf("  [%s] 异常 hr=0x%08X\n", what, static_cast<unsigned>(e.code().value));
        rows.push_back({ what, "FAIL (异常)" });
        allOk = false;
    } catch (std::exception const& e) {
        printf("  [%s] 异常 %s\n", what, e.what());
        rows.push_back({ what, "FAIL (异常)" });
        allOk = false;
    } catch (...) {
        printf("  [%s] 未知异常\n", what);
        rows.push_back({ what, "FAIL (异常)" });
        allOk = false;
    }
}

} // namespace

int runExperimentHide(const SpikeOptions& opt) {
    printf("\n============================================================\n");
    printf(" EXPERIMENT 2: Background Hiding, Req #5 (LWA255+Offscreen) & Req #4 (10x Crash-Kill)\n");
    printf("============================================================\n");

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (!createD3D11Device(&device, &context)) {
        printf("ERROR: Failed to create D3D11 device.\n");
        return 1;
    }

    HelperProcess helper{}, helperLwa{}, helperUlw{};
    if (!launchHelperWindow(L"standard", 1100, 300, 720, 480, L"SpikeHideTarget", helper)) {
        printf("ERROR: Failed to launch helper window.\n");
        return 1;
    }

    RECT origRect{};
    GetWindowRect(helper.hwnd, &origRect);

    // [2A] Cross-process DWMWA_CLOAK
    {
        printf("\n--- [2A] Cross-process DwmSetWindowAttribute(DWMWA_CLOAK) ---\n");
        BOOL cloak = TRUE;
        HRESULT hr = DwmSetWindowAttribute(helper.hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
        int cloakedState = 0;
        DwmGetWindowAttribute(helper.hwnd, DWMWA_CLOAKED, &cloakedState, sizeof(cloakedState));
        printf("  Set DWMWA_CLOAK=TRUE hr=0x%08X (cloakedState=%d)\n", (unsigned)hr, cloakedState);
    }

    // [2B] Maximized window off-screen move & restore precision
    {
        printf("\n--- [2B] Maximized Window Off-Screen Move & Restore Precision ---\n");
        const int offX = GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) + 2000;
        ShowWindow(helper.hwnd, SW_MAXIMIZE);
        Sleep(150);
        RECT maxRect{};
        GetWindowRect(helper.hwnd, &maxRect);
        SetWindowPos(helper.hwnd, nullptr, offX, 100, 0, 0,
            SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
        Sleep(100);
        RECT maxAfterDirect{};
        GetWindowRect(helper.hwnd, &maxAfterDirect);
        bool zoomedOff = (IsZoomed(helper.hwnd) != FALSE);
        SetWindowPos(helper.hwnd, nullptr, maxRect.left, maxRect.top,
            maxRect.right - maxRect.left, maxRect.bottom - maxRect.top,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
        Sleep(100);
        RECT maxRestored{};
        GetWindowRect(helper.hwnd, &maxRestored);
        int maxErrPx = std::max({
            std::abs(maxRestored.left - maxRect.left),
            std::abs(maxRestored.top - maxRect.top),
            std::abs(maxRestored.right - maxRect.right),
            std::abs(maxRestored.bottom - maxRect.bottom)
        });
        printf("  origMax=(%ld,%ld,%ld,%ld) off=(%ld,%ld) zoomedOff=%d restoredErr=%dpx zoomedBack=%d\n",
            maxRect.left, maxRect.top, maxRect.right, maxRect.bottom,
            maxAfterDirect.left, maxAfterDirect.top, zoomedOff ? 1 : 0, maxErrPx, IsZoomed(helper.hwnd) ? 1 : 0);

        ShowWindow(helper.hwnd, SW_RESTORE);
        SetWindowPos(helper.hwnd, nullptr, origRect.left, origRect.top,
            origRect.right - origRect.left, origRect.bottom - origRect.top,
            SWP_NOZORDER | SWP_NOACTIVATE);
        Sleep(100);
    }

    // [2C] Minimize & SW_HIDE baseline
    {
        printf("\n--- [2C] Minimize (700ms settle) & SW_HIDE Baseline ---\n");
        ShowWindow(helper.hwnd, SW_SHOWMINNOACTIVE);
        Sleep(700);
        auto wMin = probeWindowWgc(device.Get(), context.Get(), helper.hwnd, 400, true);
        printf("  [Minimize 700ms] WGC frames=%d size=%dx%d nonBlack=%.3f\n",
            wMin.framesReceived, wMin.width, wMin.height, wMin.nonBlackRatio);
        ShowWindow(helper.hwnd, SW_RESTORE);
        Sleep(150);

        ShowWindow(helper.hwnd, SW_HIDE);
        Sleep(120);
        auto wHide = probeWindowWgc(device.Get(), context.Get(), helper.hwnd, 400, true);
        printf("  [SW_HIDE]        WGC frames=%d size=%dx%d nonBlack=%.3f temporalDiff=%.4f\n",
            wHide.framesReceived, wHide.width, wHide.height, wHide.nonBlackRatio, wHide.temporalDiffRatio);
        ShowWindow(helper.hwnd, SW_SHOWNOACTIVATE);
        Sleep(100);
    }

    // [2D] Self-launched test targets (always safe!)
    compareHideStrategiesOnTarget(device.Get(), context.Get(), "Animated Win32 Helper", L"win32", helper.hwnd, true, true);

    if (launchHelperWindow(L"layered_lwa", 1120, 320, 680, 440, L"SpikeLayeredLWA", helperLwa)) {
        compareHideStrategiesOnTarget(device.Get(), context.Get(), "Already-Layered (LWA alpha=210)", L"lwa", helperLwa.hwnd, true, true);
        helperLwa.close();
    }

    if (launchHelperWindow(L"layered_ulw", 1140, 340, 680, 440, L"SpikeLayeredULW", helperUlw)) {
        compareHideStrategiesOnTarget(device.Get(), context.Get(), "Already-Layered (ULW per-pixel)", L"ulw", helperUlw.hwnd, true, true);
        helperUlw.close();
    }

    // [2F] 10x Crash-Kill Recovery Test (Req #4)
    runCrashKillRecoveryTest(device.Get(), context.Get());

    // Explicit opt-in real windows ONLY (Req #8 & #9: NEVER auto-picked, NO screenshots by default, NO titles!)
    if (opt.allowRealWindows) {
        if (opt.chromiumHwnd) {
            compareHideStrategiesOnTarget(device.Get(), context.Get(), "Explicit Real Chromium", L"real_chromium",
                opt.chromiumHwnd, false, opt.saveRealScreenshots);
        } else {
            printf("\n=== [2-Compare] Real Chromium: 未验证 (未传 --chromium-hwnd) ===\n");
        }
        if (opt.uwpHwnd) {
            compareHideStrategiesOnTarget(device.Get(), context.Get(), "Explicit Real UWP", L"real_uwp",
                opt.uwpHwnd, false, opt.saveRealScreenshots);
        } else {
            printf("\n=== [2-Compare] Real UWP: 未验证 (未传 --uwp-hwnd) ===\n");
        }
        if (opt.targetHwnd) {
            compareHideStrategiesOnTarget(device.Get(), context.Get(), "Explicit Real Target", L"real_target",
                opt.targetHwnd, false, opt.saveRealScreenshots);
        }
        probeElevatedStyleAccess(opt.elevatedHwnd);
    } else {
        printf("\n=== [2-Real] Real Chromium / UWP / Elevated: 未验证 (安全默认关闭；需传 --real-windows 及对应 --*-hwnd) ===\n");
    }

    helper.close();
    return 0;
}

int runRecheckHide(const SpikeOptions& opt) {
    printf("\n============================================================\n");
    printf(" RECHECK: 收纳后被遮挡的实时性 + 强杀恢复扩展\n");
    printf("============================================================\n");
    const double startMs = nowMs();

    // Another experiment may already have chosen an apartment for this thread; the free-threaded pool works in either.
    try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (!createD3D11Device(&device, &context)) {
        printf("ERROR: Failed to create D3D11 device.\n");
        return 1;
    }

    std::vector<SummaryRow> rows;
    bool allOk = true;
    // The catch is what forces stack unwinding, i.e. what makes the restore guards run on an exception.
    auto guarded = [&](const char* what, auto&& fn) {
        try {
            if (!fn()) allOk = false;
        } catch (winrt::hresult_error const& e) {
            printf("  [%s] 异常 hr=0x%08X\n", what, static_cast<unsigned>(e.code().value));
            rows.push_back({ what, "FAIL (异常)" });
            allOk = false;
        } catch (std::exception const& e) {
            printf("  [%s] 异常 %s\n", what, e.what());
            rows.push_back({ what, "FAIL (异常)" });
            allOk = false;
        } catch (...) {
            printf("  [%s] 未知异常\n", what);
            rows.push_back({ what, "FAIL (异常)" });
            allOk = false;
        }
    };

    printf("\n--- A. 遮挡实时性 (LIVE: 某秒帧数>=2 且首末帧变化率>%.4f) ---\n", kLiveDiffThreshold);
    guarded("A 自启动 standard", [&] {
        ScopedHelper helper;
        if (!launchHelperWindow(L"standard", 700, 240, 720, 480, L"SpikeRecheckHideTarget", helper.p)) {
            printf("  目标窗口启动失败\n");
            rows.push_back({ "A 自启动 standard", "未验证 (启动失败)" });
            return false;
        }
        return runOcclusionTarget(device.Get(), context.Get(), "自启动 standard", L"standard", helper.p.hwnd, true, rows);
    });

    auto runReal = [&](const char* label, const wchar_t* tag, HWND hw, const char* flag) {
        if (!opt.allowRealWindows || !hw) {
            printf("\n=== [A] %s: 未验证（需 --real-windows 与 %s） ===\n", label, flag);
            rows.push_back({ std::string("A ") + label, std::string("未验证（需 --real-windows 与 ") + flag + "）" });
            return;
        }
        guarded(label, [&] {
            return runOcclusionTarget(device.Get(), context.Get(), label, tag, hw, false, rows);
        });
    };
    runReal("Chromium", L"real_chromium", opt.chromiumHwnd, "--chromium-hwnd");
    runReal("UWP", L"real_uwp", opt.uwpHwnd, "--uwp-hwnd");

    printf("\n--- B. 强杀恢复扩展 (每项 5 轮) ---\n");
    const KillCase cases[] = {
        { "最大化 + transparent", L"maximized", L"standard", L"transparent", true, -1, false },
        { "layered_lwa(210) + transparent", L"lwa", L"layered_lwa", L"transparent", false, 210, false },
        { "layered_ulw + offscreen", L"ulw", L"layered_ulw", L"offscreen", false, -1, true },
    };
    for (const auto& kc : cases) {
        guarded(kc.label, [&] { return runKillCase(device.Get(), context.Get(), kc, rows); });
    }
    guarded("B 损坏日志", [&] { return runCorruptJournalTest(rows); });

    printf("\n=== RECHECK-HIDE 汇总 (用时 %.1f 秒) ===\n", (nowMs() - startMs) / 1000.0);
    for (const auto& r : rows) {
        printf("  %s | %s\n", r.item.c_str(), r.result.c_str());
    }
    return allOk ? 0 : 1;
}

int runRecheckChromium(const SpikeOptions& opt) {
    printf("\n============================================================\n");
    printf(" RECHECK: Chromium 被遮挡后的唤醒与防冻结\n");
    printf("============================================================\n");
    HWND hwnd = opt.chromiumHwnd;
    auto skip = [](const char* why) {
        printf("  未验证：%s\n", why);
        return 0;
    };
    if (!opt.allowRealWindows || !hwnd) return skip("需 --real-windows 与 --chromium-hwnd");
    if (!IsWindow(hwnd)) return skip("HWND 无效");
    if (GetAncestor(hwnd, GA_ROOT) != hwnd) return skip("不是顶层窗口");
    if (!readWinState(hwnd).visible) return skip("窗口不可见、最小化或被 cloak");

    try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (!createD3D11Device(&device, &context)) {
        printf("ERROR: Failed to create D3D11 device.\n");
        return 1;
    }

    ChromiumCtx cx{};
    cx.device = device.Get();
    cx.context = context.Get();
    cx.hwnd = hwnd;
    cx.startMs = nowMs();
    cx.journalPath = getOutputDir() + L"\\recheck_journal_chromium.txt";
    if (!captureWindowJournalEntry(hwnd, cx.entry)) return skip("读取原始状态失败");
    if (isUlwEntry(cx.entry)) return skip("ULW 窗口不允许设 alpha");
    printf("  目标: %s 可见点 %.0f%%\n", describeWindowSafe(hwnd).c_str(), visibleFraction(hwnd) * 100.0);

    EnvResult base = measureEnvironment(cx.device, cx.context, hwnd, "基线", 1, false, nullptr);
    if (!base.allLive()) return skip("开头 1 秒基线不是 LIVE");

    std::vector<SummaryRow> wakeRows, stripRows;
    bool allOk = true;

    // Start limits keep the whole run under about 100 s even when nothing wakes the window up.
    constexpr double kWakeStartLimitSec = 48.0;
    constexpr double kStripStartLimitSec = 86.0;

    printf("\n--- 实验 1：唤醒 ---\n");
    for (WakeMethod m : { WakeMethod::W0, WakeMethod::W3, WakeMethod::W2, WakeMethod::W1, WakeMethod::W4 }) {
        const char* label = wakeMethodLabel(m);
        if (!allOk) {
            wakeRows.push_back({ label, "未验证 (前一项恢复失败，停止)" });
            continue;
        }
        if (cx.elapsedSec() > kWakeStartLimitSec) {
            wakeRows.push_back({ label, "未验证 (时间预算用完)" });
            continue;
        }
        runGuardedItem(label, wakeRows, allOk, [&] { return runWakeRound(cx, m, wakeRows); });
    }

    printf("\n--- 实验 2：防冻结 ---\n");
    // Ordered by how much each item decides, because the time budget may cut the tail.
    const StripCase cases[] = {
        { "P0 最大化完全盖住(对照)", StripPlace::None, CoverKind::Maximized, false, false, 0 },
        { "P1 条带露出(目标顶边 y=0, 遮挡从 y=36)", StripPlace::TopAtZero, CoverKind::BelowStrip, false, false, kStripHeight },
        { "P4 条带露出但被 TOOLWINDOW 顶栏盖住", StripPlace::TopAtZero, CoverKind::BelowStrip, true, false, kStripHeight },
        { "P2 只露出 1px(目标顶边 y=35)", StripPlace::TopAtOnePx, CoverKind::BelowStrip, false, false, 1 },
        { "P5 两个收纳窗口叠在同一条带", StripPlace::TopAtZero, CoverKind::BelowStrip, false, true, kStripHeight },
        { "P3 遮挡窗口 alpha=254", StripPlace::None, CoverKind::MaximizedAlpha254, false, false, -1 },
        { "P1b 整体上移只剩底部 8px 在 y[0,8)", StripPlace::BottomAtEight, CoverKind::BelowStrip, false, false, 8 },
    };
    bool unwakeable = false;
    for (const auto& sc : cases) {
        if (!allOk) {
            stripRows.push_back({ sc.label, "未验证 (前一项恢复失败，停止)" });
            continue;
        }
        if (unwakeable) {
            stripRows.push_back({ sc.label, "未验证 (无法唤醒)" });
            continue;
        }
        if (cx.elapsedSec() > kStripStartLimitSec) {
            stripRows.push_back({ sc.label, "未验证 (时间预算用完)" });
            continue;
        }
        runGuardedItem(sc.label, stripRows, allOk, [&] { return runStripCase(cx, sc, stripRows); });
        if (!stripRows.empty() && stripRows.back().result.find("无法唤醒") != std::string::npos) unwakeable = true;
    }

    // Last line of defence: whatever happened above, the window must end in its original state.
    {
        HideGuard last(cx.entry, cx.journalPath);
        std::string detail;
        bool ok = last.stateMatches(&detail);
        if (!ok && IsWindow(hwnd) && last.arm()) ok = last.restoreNow() && last.stateMatches(&detail);
        printf("\n  最终状态核对: %s (%s)\n", ok ? "OK" : "FAIL", detail.c_str());
        allOk = allOk && ok;
    }

    printf("\n=== RECHECK-CHROMIUM 汇总 (用时 %.1f 秒) ===\n", cx.elapsedSec());
    printf(" [实验 1 唤醒]\n");
    for (const auto& r : wakeRows) printf("  %s | %s\n", r.item.c_str(), r.result.c_str());
    printf(" [实验 2 防冻结]\n");
    for (const auto& r : stripRows) printf("  %s | %s\n", r.item.c_str(), r.result.c_str());
    return allOk ? 0 : 1;
}

} // namespace spike
