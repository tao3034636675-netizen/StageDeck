#include "spike_common.h"

#include <cstdio>
#include <string>
#include <vector>

namespace spike {

namespace {

struct DragMonitor {
    HWND targetHwnd = nullptr;
    int startCount = 0;
    int endCount = 0;
    int locCount = 0;
    bool fallbackDetected = false;
    bool hasInitialRect = false;
    RECT initialRect{};
    int totalDeltaX = 0;
};

DragMonitor* g_mon = nullptr;

void CALLBACK WinEventProc(
    HWINEVENTHOOK,
    DWORD event,
    HWND hwnd,
    LONG idObject,
    LONG idChild,
    DWORD,
    DWORD) {
    if (!g_mon || idObject != OBJID_WINDOW || idChild != CHILDID_SELF) return;
    if (hwnd != g_mon->targetHwnd) return;

    if (event == EVENT_SYSTEM_MOVESIZESTART) {
        g_mon->startCount++;
    } else if (event == EVENT_SYSTEM_MOVESIZEEND) {
        g_mon->endCount++;
    } else if (event == EVENT_OBJECT_LOCATIONCHANGE) {
        g_mon->locCount++;
        RECT rc{};
        if (GetWindowRect(hwnd, &rc)) {
            if (!g_mon->hasInitialRect) {
                g_mon->initialRect = rc;
                g_mon->hasInitialRect = true;
            } else {
                int w0 = g_mon->initialRect.right - g_mon->initialRect.left;
                int h0 = g_mon->initialRect.bottom - g_mon->initialRect.top;
                int w1 = rc.right - rc.left;
                int h1 = rc.bottom - rc.top;
                int dx = std::abs(rc.left - g_mon->initialRect.left);
                g_mon->totalDeltaX = dx;
                bool lmbDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
                if (lmbDown && w0 == w1 && h0 == h1 && dx >= 8) {
                    g_mon->fallbackDetected = true;
                }
            }
        }
    }
}

void sendMouseAbs(int x, int y, DWORD flags) {
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = static_cast<LONG>(((x - vx) * 65535.0) / (vw - 1));
    in.mi.dy = static_cast<LONG>(((y - vy) * 65535.0) / (vh - 1));
    in.mi.dwFlags = MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | flags;
    SendInput(1, &in, sizeof(in));
}

void pumpForMs(int ms) {
    double end = nowMs() + ms;
    while (nowMs() < end) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(5);
    }
}

void runDragCase(const char* label, const std::wstring& mode) {
    HelperProcess helper{};
    if (!launchHelperWindow(mode, 1200, 300, 640, 420, L"SpikeDragTarget", helper)) {
        printf("  [%s] ERROR launching helper.\n", label);
        return;
    }

    SetWindowPos(helper.hwnd, HWND_TOPMOST, 1200, 300, 640, 420, SWP_SHOWWINDOW);
    pumpForMs(150);

    RECT startRc{};
    GetWindowRect(helper.hwnd, &startRc);
    RECT clientRc{};
    GetClientRect(helper.hwnd, &clientRc);
    {
        RECT capRc{ startRc.left - 10, startRc.top - 10, startRc.right + 10, startRc.bottom + 10 };
        std::vector<uint8_t> bmp;
        int bw = 0, bh = 0;
        if (captureScreenRectBgra(capRc, bmp, bw, bh)) {
            saveBgraToBmp(getOutputDir() + L"\\drag_" + mode + L".bmp", bw, bh, bmp.data(), bw * 4);
        }
    }

    DragMonitor mon{};
    mon.targetHwnd = helper.hwnd;
    g_mon = &mon;

    HWINEVENTHOOK hMoveSize = SetWinEventHook(
        EVENT_SYSTEM_MOVESIZESTART, EVENT_SYSTEM_MOVESIZEEND,
        nullptr, WinEventProc, helper.pid, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    HWINEVENTHOOK hLoc = SetWinEventHook(
        EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE,
        nullptr, WinEventProc, helper.pid, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

    POINT savedCursor{};
    GetCursorPos(&savedCursor);

    int gx = (startRc.left + startRc.right) / 2;
    int gy = startRc.top + 24;

    sendMouseAbs(gx, gy, MOUSEEVENTF_MOVE);
    pumpForMs(40);
    sendMouseAbs(gx, gy, MOUSEEVENTF_LEFTDOWN);
    pumpForMs(60);
    for (int i = 1; i <= 12; ++i) {
        sendMouseAbs(gx - i * 16, gy + (i % 2), MOUSEEVENTF_MOVE);
        pumpForMs(20);
    }
    sendMouseAbs(gx - 192, gy, MOUSEEVENTF_LEFTUP);
    pumpForMs(120);

    RECT endRc{};
    GetWindowRect(helper.hwnd, &endRc);
    int movedX = endRc.left - startRc.left;

    sendMouseAbs(savedCursor.x, savedCursor.y, MOUSEEVENTF_MOVE);

    if (hMoveSize) UnhookWinEvent(hMoveSize);
    if (hLoc) UnhookWinEvent(hLoc);
    g_mon = nullptr;

    printf("  [%-18s] win=%ldx%ld client=%ldx%ld | movedX=%4dpx | MOVESIZESTART=%d MOVESIZEEND=%d LOC_CHANGE=%2d | fallback=%s\n",
        label,
        startRc.right - startRc.left, startRc.bottom - startRc.top,
        clientRc.right - clientRc.left, clientRc.bottom - clientRc.top,
        movedX, mon.startCount, mon.endCount, mon.locCount,
        mon.fallbackDetected ? "YES" : "NO");

    helper.close();
}

} // namespace

int runExperimentDrag(const SpikeOptions&) {
    printf("\n============================================================\n");
    printf(" EXPERIMENT 3: Drag Takeover & Reversible Snap Suppression\n");
    printf("============================================================\n");

    runDragCase("Standard Win32", L"standard");
    runDragCase("Custom NC/HTCAP", L"custom_nc");
    runDragCase("Manual SWP Drag", L"manual_drag");

    printf("\n--- [3B] Reversible Windows Snap Toggle (SPI_SETWINARRANGING) ---\n");
    BOOL origArrange = FALSE;
    BOOL getOk = SystemParametersInfoW(SPI_GETWINARRANGING, 0, &origArrange, 0);
    BOOL setOffOk = SystemParametersInfoW(SPI_SETWINARRANGING, 0, reinterpret_cast<PVOID>(0), 0);
    BOOL afterOff = TRUE;
    SystemParametersInfoW(SPI_GETWINARRANGING, 0, &afterOff, 0);
    BOOL restoreOk = SystemParametersInfoW(
        SPI_SETWINARRANGING,
        static_cast<UINT>(origArrange ? 1 : 0),
        reinterpret_cast<PVOID>(static_cast<uintptr_t>(origArrange ? 1 : 0)),
        0);
    BOOL afterRestore = FALSE;
    SystemParametersInfoW(SPI_GETWINARRANGING, 0, &afterRestore, 0);

    printf("  SPI_GETWINARRANGING ok=%d orig=%d -> setOffOk=%d val=%d -> restoreOk=%d val=%d\n",
        getOk, origArrange, setOffOk, afterOff, restoreOk, afterRestore);

    return 0;
}

} // namespace spike
