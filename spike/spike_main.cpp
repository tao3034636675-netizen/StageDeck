#include "spike_common.h"
#include "spike_journal.h"

#include <d3d11.h>
#include <dxgi1_4.h>
#include <psapi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <sstream>

namespace spike {

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int need = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (need <= 0) return {};
    std::string out(static_cast<size_t>(need), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), need, nullptr, nullptr);
    return out;
}

double nowMs() {
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return (static_cast<double>(counter.QuadPart) * 1000.0) / static_cast<double>(freq.QuadPart);
}

std::wstring getOutputDir() {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::filesystem::path dir = std::filesystem::path(exePath).parent_path() / L"spike_output";
    std::filesystem::create_directories(dir);
    return dir.wstring();
}

uint32_t getHelperTick(HWND hwnd) {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(GetPropW(hwnd, L"StageDeckTick")));
}

bool isProcessElevated(DWORD pid) {
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    HANDLE hTok = nullptr;
    bool elevated = false;
    if (OpenProcessToken(hProc, TOKEN_QUERY, &hTok)) {
        TOKEN_ELEVATION te{};
        DWORD cb = 0;
        if (GetTokenInformation(hTok, TokenElevation, &te, sizeof(te), &cb)) {
            elevated = (te.TokenIsElevated != 0);
        }
        CloseHandle(hTok);
    } else if (GetLastError() == ERROR_ACCESS_DENIED) {
        elevated = true;
    }
    CloseHandle(hProc);
    return elevated;
}

std::string describeWindowSafe(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return "(invalid HWND)";
    wchar_t cls[128]{};
    GetClassNameW(hwnd, cls, 128);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    std::wstring procName = L"<unknown>";
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hProc) {
        wchar_t path[MAX_PATH]{};
        DWORD sz = MAX_PATH;
        if (QueryFullProcessImageNameW(hProc, 0, path, &sz)) {
            procName = std::filesystem::path(path).filename().wstring();
        }
        CloseHandle(hProc);
    } else if (GetLastError() == ERROR_ACCESS_DENIED) {
        procName = L"<elevated/denied>";
    }
    char buf[384]{};
    snprintf(buf, sizeof(buf), "hwnd=0x%llX pid=%lu proc=%s class=%s",
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hwnd)),
        static_cast<unsigned long>(pid),
        wideToUtf8(procName).c_str(),
        wideToUtf8(cls).c_str());
    return buf;
}

int listDesktopWindowsSafe() {
    printf("Visible top-level desktop windows (privacy-safe: NO titles printed):\n");
    printf("%-12s %-7s %-24s %-28s %-22s %s\n",
        "HWND", "PID", "Process", "Class", "Rect(L,T,R,B)", "Flags");
    EnumWindows([](HWND hw, LPARAM) -> BOOL {
        if (!IsWindowVisible(hw) || IsIconic(hw)) return TRUE;
        int cloaked = 0;
        DwmGetWindowAttribute(hw, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
        if (cloaked != 0) return TRUE;
        RECT rc{};
        GetWindowRect(hw, &rc);
        if ((rc.right - rc.left) < 120 || (rc.bottom - rc.top) < 80) return TRUE;

        wchar_t cls[128]{};
        GetClassNameW(hw, cls, 128);
        DWORD pid = 0;
        GetWindowThreadProcessId(hw, &pid);
        std::wstring procName = L"<access_denied>";
        HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hProc) {
            wchar_t path[MAX_PATH]{};
            DWORD sz = MAX_PATH;
            if (QueryFullProcessImageNameW(hProc, 0, path, &sz)) {
                procName = std::filesystem::path(path).filename().wstring();
            }
            CloseHandle(hProc);
        }
        LONG_PTR ex = GetWindowLongPtrW(hw, GWL_EXSTYLE);
        bool elev = isProcessElevated(pid);
        bool layered = (ex & WS_EX_LAYERED) != 0;
        char rectStr[64]{};
        snprintf(rectStr, sizeof(rectStr), "(%ld,%ld,%ld,%ld)", rc.left, rc.top, rc.right, rc.bottom);
        printf("0x%-10llX %-7lu %-24s %-28s %-22s %s%s\n",
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hw)),
            static_cast<unsigned long>(pid),
            wideToUtf8(procName).c_str(),
            wideToUtf8(cls).c_str(),
            rectStr,
            elev ? "[ELEVATED] " : "",
            layered ? "[LAYERED]" : "");
        return TRUE;
    }, 0);
    return 0;
}

bool createD3D11Device(ID3D11Device** outDevice, ID3D11DeviceContext** outContext) {
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL chosen{};
    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        flags,
        levels,
        ARRAYSIZE(levels),
        D3D11_SDK_VERSION,
        outDevice,
        &chosen,
        outContext);
    if (SUCCEEDED(hr) && outDevice && *outDevice) {
        ID3D10Multithread* mt = nullptr;
        if (SUCCEEDED((*outDevice)->QueryInterface(IID_PPV_ARGS(&mt))) && mt) {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
        }
    }
    return SUCCEEDED(hr);
}

namespace {

LRESULT CALLBACK BackdropWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        COLORREF col = static_cast<COLORREF>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        HBRUSH br = CreateSolidBrush(col);
        FillRect(hdc, &ps.rcPaint, br);
        DeleteObject(br);
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

HWND createSolidBackdropWindow(int x, int y, int w, int h, COLORREF color, bool topmost) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = BackdropWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"StageDeckSpikeBackdrop";
        RegisterClassExW(&wc);
        registered = true;
    }
    DWORD ex = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | (topmost ? WS_EX_TOPMOST : 0);
    HWND hw = CreateWindowExW(
        ex, L"StageDeckSpikeBackdrop", L"",
        WS_POPUP | WS_VISIBLE,
        x, y, w, h,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (hw) {
        SetWindowLongPtrW(hw, GWLP_USERDATA, static_cast<LONG_PTR>(color));
        DWM_WINDOW_CORNER_PREFERENCE pref = DWMWCP_DONOTROUND;
        DwmSetWindowAttribute(hw, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref));
        InvalidateRect(hw, nullptr, TRUE);
        UpdateWindow(hw);
    }
    return hw;
}

bool saveBgraToBmp(const std::wstring& path, int width, int height, const uint8_t* bgra, int rowPitch) {
    if (!bgra || width <= 0 || height <= 0) return false;
    const int dstStride = ((width * 3 + 3) / 4) * 4;
    const uint32_t imageSize = static_cast<uint32_t>(dstStride * height);

    BITMAPFILEHEADER bfh{};
    bfh.bfType = 0x4D42;
    bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    bfh.bfSize = bfh.bfOffBits + imageSize;

    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = width;
    bih.biHeight = -height;
    bih.biPlanes = 1;
    bih.biBitCount = 24;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = imageSize;

    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) return false;
    fwrite(&bfh, sizeof(bfh), 1, f);
    fwrite(&bih, sizeof(bih), 1, f);

    std::vector<uint8_t> row(dstStride, 0);
    for (int y = 0; y < height; ++y) {
        const uint8_t* src = bgra + y * rowPitch;
        for (int x = 0; x < width; ++x) {
            row[x * 3 + 0] = src[x * 4 + 0];
            row[x * 3 + 1] = src[x * 4 + 1];
            row[x * 3 + 2] = src[x * 4 + 2];
        }
        fwrite(row.data(), 1, dstStride, f);
    }
    fclose(f);
    return true;
}

bool captureScreenRectBgra(RECT rc, std::vector<uint8_t>& outBgra, int& outW, int& outH) {
    outW = rc.right - rc.left;
    outH = rc.bottom - rc.top;
    if (outW <= 0 || outH <= 0) return false;

    HDC hScreen = GetDC(nullptr);
    HDC hMem = CreateCompatibleDC(hScreen);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = outW;
    bmi.bmiHeader.biHeight = -outH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP hBmp = CreateDIBSection(hMem, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!hBmp || !bits) {
        DeleteDC(hMem);
        ReleaseDC(nullptr, hScreen);
        return false;
    }

    HGDIOBJ old = SelectObject(hMem, hBmp);
    BitBlt(hMem, 0, 0, outW, outH, hScreen, rc.left, rc.top, SRCCOPY | CAPTUREBLT);
    SelectObject(hMem, old);

    outBgra.resize(static_cast<size_t>(outW) * outH * 4);
    std::memcpy(outBgra.data(), bits, outBgra.size());

    DeleteObject(hBmp);
    DeleteDC(hMem);
    ReleaseDC(nullptr, hScreen);
    return true;
}

void HelperProcess::close() {
    if (hwnd && IsWindow(hwnd)) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        WaitForSingleObject(pi.hProcess, 1500);
    }
    if (pi.hProcess) {
        DWORD exitCode = 0;
        if (GetExitCodeProcess(pi.hProcess, &exitCode) && exitCode == STILL_ACTIVE) {
            TerminateProcess(pi.hProcess, 0);
            WaitForSingleObject(pi.hProcess, 1000);
        }
        CloseHandle(pi.hProcess);
        pi.hProcess = nullptr;
    }
    if (pi.hThread) {
        CloseHandle(pi.hThread);
        pi.hThread = nullptr;
    }
    hwnd = nullptr;
    pid = 0;
}

bool launchHelperWindow(
    const std::wstring& mode,
    int x, int y, int w, int h,
    const std::wstring& title,
    HelperProcess& out) {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);

    std::wstringstream cmd;
    cmd << L"\"" << exePath << L"\" --helper-window "
        << mode << L" " << x << L" " << y << L" " << w << L" " << h
        << L" \"" << title << L"\"";
    std::wstring cmdStr = cmd.str();

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    if (!CreateProcessW(nullptr, cmdStr.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &out.pi)) {
        return false;
    }
    out.pid = out.pi.dwProcessId;

    const double deadline = nowMs() + 3000.0;
    while (nowMs() < deadline) {
        struct FindCtx { DWORD pid; HWND found; };
        FindCtx ctx{ out.pid, nullptr };
        EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<FindCtx*>(lp);
            DWORD p = 0;
            GetWindowThreadProcessId(hw, &p);
            if (p == c->pid && IsWindowVisible(hw)) {
                wchar_t cls[64]{};
                GetClassNameW(hw, cls, 64);
                if (wcscmp(cls, L"StageDeckSpikeHelper") == 0) {
                    c->found = hw;
                    return FALSE;
                }
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
        if (ctx.found) {
            out.hwnd = ctx.found;
            Sleep(150);
            return true;
        }
        Sleep(20);
    }
    out.close();
    return false;
}

// ============================================================================
// Helper window implementation
// ============================================================================
namespace {

struct HelperState {
    std::wstring mode;
    uint32_t frameTick = 0;
    bool manualDragging = false;
    POINT dragStartCursor{};
    RECT dragStartRect{};
};

void paintContentToDC(HDC hdc, int w, int h, const HelperState* st) {
    RECT full{ 0, 0, w, h };
    HBRUSH borderBr = CreateSolidBrush(RGB(0, 235, 60));
    FillRect(hdc, &full, borderBr);
    DeleteObject(borderBr);

    RECT inner{ 12, 12, std::max(13, w - 12), std::max(13, h - 12) };
    HBRUSH whiteBr = CreateSolidBrush(RGB(242, 244, 248));
    FillRect(hdc, &inner, whiteBr);
    DeleteObject(whiteBr);

    if (st && (st->mode == L"custom_nc" || st->mode == L"manual_drag")) {
        RECT tb{ 12, 12, std::max(13, w - 12), std::min(h - 12, 54) };
        HBRUSH tbBr = CreateSolidBrush(RGB(42, 48, 60));
        FillRect(hdc, &tb, tbBr);
        DeleteObject(tbBr);
    }

    uint32_t tick = st ? st->frameTick : 0;
    int barW = std::max(60, w / 4);
    int span = std::max(1, w - 40 - barW);
    int bx = 20 + static_cast<int>((tick * 11) % span);
    RECT bar{ bx, h / 2 - 40, bx + barW, h / 2 + 40 };
    HBRUSH accent = CreateSolidBrush(RGB(240, 50, 30));
    FillRect(hdc, &bar, accent);
    DeleteObject(accent);

    HFONT font = CreateFontW(30, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    HGDIOBJ oldFont = SelectObject(hdc, font);
    wchar_t label[128]{};
    swprintf_s(label, L"mode=%s | tick=%u", st ? st->mode.c_str() : L"?", tick);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(15, 15, 15));
    RECT textRc{ 24, 68, w - 24, 120 };
    DrawTextW(hdc, label, -1, &textRc, DT_LEFT | DT_SINGLELINE);
    SelectObject(hdc, oldFont);
    DeleteObject(font);
}

void renderUlwWindow(HWND hwnd, HelperState* st) {
    RECT rc{};
    GetWindowRect(hwnd, &rc);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    HDC hScreen = GetDC(nullptr);
    HDC hMem = CreateCompatibleDC(hScreen);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    uint8_t* bits = nullptr;
    HBITMAP hBmp = CreateDIBSection(hMem, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&bits), nullptr, 0);
    if (hBmp && bits) {
        HGDIOBJ old = SelectObject(hMem, hBmp);
        paintContentToDC(hMem, w, h, st);
        const int total = w * h;
        for (int i = 0; i < total; ++i) {
            bits[i * 4 + 0] = static_cast<uint8_t>((bits[i * 4 + 0] * 230) / 255);
            bits[i * 4 + 1] = static_cast<uint8_t>((bits[i * 4 + 1] * 230) / 255);
            bits[i * 4 + 2] = static_cast<uint8_t>((bits[i * 4 + 2] * 230) / 255);
            bits[i * 4 + 3] = 230;
        }
        POINT ptSrc{ 0, 0 };
        SIZE sz{ w, h };
        POINT ptDst{ rc.left, rc.top };
        BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        UpdateLayeredWindow(hwnd, hScreen, &ptDst, &sz, hMem, &ptSrc, 0, &bf, ULW_ALPHA);
        SelectObject(hMem, old);
        DeleteObject(hBmp);
    }
    DeleteDC(hMem);
    ReleaseDC(nullptr, hScreen);
}

LRESULT CALLBACK HelperWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<HelperState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_NCCREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    case WM_CREATE:
        SetTimer(hwnd, 1, 16, nullptr);
        return 0;
    case WM_NCCALCSIZE:
        if (st && (st->mode == L"custom_nc" || st->mode == L"manual_drag")) {
            return 0;
        }
        break;
    case WM_NCACTIVATE:
        if (st && (st->mode == L"custom_nc" || st->mode == L"manual_drag")) {
            // Real frameless apps (Chromium, Electron) still forward this with lParam -1. Swallowing it keeps DWM on the
            // inactive shadow forever, so the "active" handoff case would be compared against the wrong shadow.
            return DefWindowProcW(hwnd, msg, wp, -1);
        }
        break;
    case WM_NCHITTEST:
        if (st && st->mode == L"custom_nc") {
            POINT pt{ static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)) };
            RECT rc{};
            GetWindowRect(hwnd, &rc);
            return (pt.y - rc.top < 54) ? HTCAPTION : HTCLIENT;
        }
        if (st && st->mode == L"manual_drag") {
            return HTCLIENT;
        }
        break;
    case WM_LBUTTONDOWN:
        if (st && st->mode == L"manual_drag") {
            st->manualDragging = true;
            GetCursorPos(&st->dragStartCursor);
            GetWindowRect(hwnd, &st->dragStartRect);
            SetCapture(hwnd);
            return 0;
        }
        break;
    case WM_MOUSEMOVE:
        if (st && st->mode == L"manual_drag" && st->manualDragging) {
            POINT cur{};
            GetCursorPos(&cur);
            int nx = st->dragStartRect.left + (cur.x - st->dragStartCursor.x);
            int ny = st->dragStartRect.top + (cur.y - st->dragStartCursor.y);
            SetWindowPos(hwnd, nullptr, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        break;
    case WM_LBUTTONUP:
        if (st && st->mode == L"manual_drag" && st->manualDragging) {
            st->manualDragging = false;
            ReleaseCapture();
            return 0;
        }
        break;
    case WM_TIMER:
        if (wp == 1 && st) {
            st->frameTick++;
            SetPropW(hwnd, L"StageDeckTick", reinterpret_cast<HANDLE>(static_cast<uintptr_t>(st->frameTick)));
            if (st->mode == L"layered_ulw") {
                renderUlwWindow(hwnd, st);
            } else {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        if (!st || st->mode != L"layered_ulw") {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            paintContentToDC(hdc, rc.right - rc.left, rc.bottom - rc.top, st);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case kHelperMsgGiveForeground:
        return SetForegroundWindow(reinterpret_cast<HWND>(wp)) ? 1 : 0;
    case WM_DESTROY:
        KillTimer(hwnd, 1);
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Child process mode for 10x crash-kill test: writes journal -> makes window transparent -> waits to be TerminateProcess'd!
// hideMode: "transparent" (layered alpha=0 + small shift) or "offscreen" (position only; the ONLY legal mode for ULW windows).
int runKillVictimMode(const wchar_t* hwndHex, const wchar_t* journalPath, const wchar_t* readyEventName, const wchar_t* hideMode) {
    uint64_t rawHwnd = wcstoull(hwndHex, nullptr, 16);
    HWND target = reinterpret_cast<HWND>(static_cast<uintptr_t>(rawHwnd));
    WindowJournalEntry entry{};
    if (!captureWindowJournalEntry(target, entry)) return 10;
    if (!writeRecoveryJournalAtomic(journalPath, { entry })) return 11;

    const bool offscreenOnly = (wcscmp(hideMode, L"offscreen") == 0);
    if (offscreenOnly) {
        // ULW windows lose their per-pixel content if SetLayeredWindowAttributes is ever called, so only the position changes.
        const int offX = GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) + 2000;
        SetWindowPos(target, nullptr, offX, entry.origRect.top, 0, 0,
            SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
    } else {
        // A ULW target reaching this branch would be a caller bug; refuse instead of destroying its content.
        if (entry.wasLayered && !entry.hasLwa) return 12;
        // Apply transparent layered hiding + slight shift to verify BOTH style and rect restoration.
        SetWindowLongPtrW(target, GWL_EXSTYLE, static_cast<LONG_PTR>(entry.exStyle) | WS_EX_LAYERED | WS_EX_TRANSPARENT);
        SetLayeredWindowAttributes(target, 0, 0, LWA_ALPHA);
        SetWindowPos(target, nullptr, entry.origRect.left + 80, entry.origRect.top + 40, 0, 0,
            SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
    }

    HANDLE hEvt = OpenEventW(EVENT_MODIFY_STATE, FALSE, readyEventName);
    if (hEvt) {
        SetEvent(hEvt);
        CloseHandle(hEvt);
    }
    Sleep(30000); // Parent will TerminateProcess() this process before timeout.
    return 0;
}

int runRecoverMode(const wchar_t* journalPath) {
    std::vector<WindowJournalEntry> entries;
    // A damaged journal must still bring back every window whose record survived: giving up on the whole file would
    // leave those windows invisible and unclickable.
    const bool journalIntact = readRecoveryJournal(journalPath, entries);
    if (!journalIntact) {
        printf("Recover: journal unreadable or damaged (%zu usable entries)\n", entries.size());
    }
    int okCount = 0;
    for (const auto& e : entries) {
        std::string reason;
        if (restoreSingleJournalEntry(e, &reason)) {
            okCount++;
        } else {
            printf("Recover: entry 0x%llX failed (%s)\n", static_cast<unsigned long long>(e.hwnd), reason.c_str());
        }
    }
    // Keep a damaged or partly failed journal on disk; only a fully applied one may be discarded.
    if (!journalIntact) return 20;
    if (okCount != static_cast<int>(entries.size())) return 21;
    DeleteFileW(journalPath);
    return 0;
}

HWND parseHwndArg(const wchar_t* s) {
    if (!s || !*s) return nullptr;
    uint64_t v = wcstoull(s, nullptr, 0);
    return reinterpret_cast<HWND>(static_cast<uintptr_t>(v));
}

} // namespace

int runHelperWindow(int argc, wchar_t** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (argc < 8) return 2;

    HelperState state{};
    state.mode = argv[2];
    int x = _wtoi(argv[3]);
    int y = _wtoi(argv[4]);
    int w = _wtoi(argv[5]);
    int h = _wtoi(argv[6]);
    std::wstring title = argv[7];

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HelperWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"StageDeckSpikeHelper";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassExW(&wc);

    DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    DWORD exStyle = WS_EX_APPWINDOW;
    if (state.mode == L"manual_drag") {
        style = WS_POPUP | WS_VISIBLE;
    } else if (state.mode == L"layered_lwa") {
        exStyle |= WS_EX_LAYERED;
    } else if (state.mode == L"layered_ulw") {
        style = WS_POPUP | WS_VISIBLE;
        exStyle |= WS_EX_LAYERED;
    }

    HWND hwnd = CreateWindowExW(
        exStyle, wc.lpszClassName, title.c_str(), style,
        x, y, w, h, nullptr, nullptr, wc.hInstance, &state);
    if (!hwnd) return 3;

    if (state.mode == L"custom_nc" || state.mode == L"manual_drag") {
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        if (state.mode == L"custom_nc") {
            DWM_WINDOW_CORNER_PREFERENCE pref = DWMWCP_ROUND;
            DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref));
        }
    } else if (state.mode == L"protected") {
        SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
    } else if (state.mode == L"layered_lwa") {
        SetLayeredWindowAttributes(hwnd, 0, 210, LWA_ALPHA);
    } else if (state.mode == L"layered_ulw") {
        renderUlwWindow(hwnd, &state);
    }

    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

} // namespace spike

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    if (argc >= 2 && wcscmp(argv[1], L"--helper-window") == 0) {
        return spike::runHelperWindow(argc, argv);
    }
    if (argc >= 5 && wcscmp(argv[1], L"--kill-victim") == 0) {
        return spike::runKillVictimMode(argv[2], argv[3], argv[4], argc >= 6 ? argv[5] : L"transparent");
    }
    if (argc >= 3 && wcscmp(argv[1], L"--recover") == 0) {
        return spike::runRecoverMode(argv[2]);
    }
    if (argc >= 2 && wcscmp(argv[1], L"--list-windows") == 0) {
        return spike::listDesktopWindowsSafe();
    }

    std::wstring which = L"all";
    spike::SpikeOptions opt{};
    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        if (arg == L"all" || arg == L"capture" || arg == L"hide" || arg == L"drag" || arg == L"handoff" ||
            arg == L"recheck" || arg == L"recheck-perspective" || arg == L"recheck-hide" || arg == L"recheck-handoff" ||
            arg == L"recheck-chromium") {
            which = arg;
        } else if (arg == L"--real-windows") {
            opt.allowRealWindows = true;
        } else if (arg == L"--save-real-screenshots") {
            opt.saveRealScreenshots = true;
        } else if (arg == L"--target-hwnd" && i + 1 < argc) {
            opt.targetHwnd = spike::parseHwndArg(argv[++i]);
        } else if (arg == L"--chromium-hwnd" && i + 1 < argc) {
            opt.chromiumHwnd = spike::parseHwndArg(argv[++i]);
        } else if (arg == L"--uwp-hwnd" && i + 1 < argc) {
            opt.uwpHwnd = spike::parseHwndArg(argv[++i]);
        } else if (arg == L"--elevated-hwnd" && i + 1 < argc) {
            opt.elevatedHwnd = spike::parseHwndArg(argv[++i]);
        }
    }

    wchar_t deskName[128]{};
    DWORD need = 0;
    GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, deskName, sizeof(deskName), &need);
    printf("============================================================\n");
    printf(" StageDeck Phase 0 Technical Spike (Windows 11) - Revision 4\n");
    printf(" ThreadDesktop: %s | Screen: %dx%d | DPI: %u\n",
        spike::wideToUtf8(deskName).c_str(),
        GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), GetDpiForSystem());
    printf(" Safety: realWindows=%s saveRealScreenshots=%s\n",
        opt.allowRealWindows ? "ENABLED (explicit HWND only)" : "DISABLED (self-launched test windows only)",
        opt.saveRealScreenshots ? "ON" : "OFF");
    printf("============================================================\n");

    int rc = 0;
    if (which == L"all" || which == L"capture") {
        rc |= spike::runExperimentCapture(opt);
    }
    if (which == L"all" || which == L"hide") {
        rc |= spike::runExperimentHide(opt);
    }
    if (which == L"all" || which == L"drag") {
        rc |= spike::runExperimentDrag(opt);
    }
    if (which == L"all" || which == L"handoff") {
        rc |= spike::runExperimentHandoff(opt);
    }
    if (which == L"recheck" || which == L"recheck-perspective") {
        rc |= spike::runRecheckPerspective();
    }
    if (which == L"recheck" || which == L"recheck-handoff") {
        rc |= spike::runRecheckHandoff(opt);
    }
    if (which == L"recheck" || which == L"recheck-hide") {
        rc |= spike::runRecheckHide(opt);
    }
    if (which == L"recheck-chromium") {
        rc |= spike::runRecheckChromium(opt);
    }
    printf("\n=== Spike completed (rc=%d) ===\n", rc);
    return rc;
}
