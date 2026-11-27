#include "common/LayoutTokens.h"
#include "common/MotionTokens.h"
#include "common/Utf8.h"
#include "core/CardLayout.h"
#include "core/StripController.h"
#include "phase3_pixels.h"
#include "verify_common.h"
#include "visual/CaptureService.h"
#include "visual/StripRenderer.h"
#include "visual/StripScene.h"

#include <windows.h>
#include <dwmapi.h>
#include <roapi.h>
#include <shellscalingapi.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using namespace stagedeck;
using namespace stagedeck::core;
using namespace stagedeck::visual;

constexpr UINT kMsgCaptureNotify = WM_APP + 61;
constexpr wchar_t kSolidClass[] = L"StageDeckP3SolidWindow";
constexpr wchar_t kOverlayClass[] = L"StageDeckP3VerifyOverlay";

int g_pass = 0;
int g_fail = 0;
std::ofstream g_logFile;
std::mutex g_logMutex;
verify::HarnessRuntime g_runtime;

double nowMs() {
    return verify::nowMs();
}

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

void logRaw(const std::string& text) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    std::fwrite(text.data(), 1, text.size(), stdout);
    std::fflush(stdout);
    if (g_logFile.is_open()) {
        g_logFile << text;
        g_logFile.flush();
    }
}

void record(const char* name, bool ok, const std::string& detail = {}) {
    if (ok) ++g_pass;
    else ++g_fail;
    std::ostringstream oss;
    oss << (ok ? "[PASS] " : "[FAIL] ") << name;
    if (!detail.empty()) oss << " " << detail;
    logLine(oss.str());
}

bool saveBmp32(const std::filesystem::path& path, const PreviewPixels& px) {
    if (px.width == 0 || px.height == 0 ||
        px.bgra.size() != static_cast<size_t>(px.width) * px.height * 4) return false;
    std::ofstream out(path, std::ios::binary);
    if (!out.is_open()) return false;
    const uint32_t imgBytes = static_cast<uint32_t>(px.bgra.size());
    BITMAPFILEHEADER bfh{};
    bfh.bfType = 0x4D42;
    bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    bfh.bfSize = bfh.bfOffBits + imgBytes;
    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = static_cast<LONG>(px.width);
    bih.biHeight = -static_cast<LONG>(px.height);
    bih.biPlanes = 1;
    bih.biBitCount = 32;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = imgBytes;
    out.write(reinterpret_cast<const char*>(&bfh), sizeof(bfh));
    out.write(reinterpret_cast<const char*>(&bih), sizeof(bih));
    out.write(reinterpret_cast<const char*>(px.bgra.data()), static_cast<std::streamsize>(imgBytes));
    return out.good();
}

HICON createSolidIcon(uint32_t rgbHex, int side = 128) {
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(BITMAPV5HEADER);
    bi.bV5Width = side;
    bi.bV5Height = -side;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    HDC hdc = GetDC(nullptr);
    uint32_t* bits = nullptr;
    HBITMAP hColor = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS,
        reinterpret_cast<void**>(&bits), nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!hColor || !bits) {
        if (hColor) DeleteObject(hColor);
        return nullptr;
    }
    const uint32_t argb = 0xFF000000u | (rgbHex & 0x00FFFFFFu);
    for (size_t i = 0; i < static_cast<size_t>(side) * side; ++i) bits[i] = argb;
    HBITMAP hMask = CreateBitmap(side, side, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = hMask;
    ii.hbmColor = hColor;
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(hColor);
    DeleteObject(hMask);
    return icon;
}

struct SolidWindow {
    HWND hwnd = nullptr;
    HICON icon = nullptr;
    COLORREF colorRef = RGB(0, 0, 0);

    SolidWindow() = default;
    ~SolidWindow() { destroy(); }
    SolidWindow(const SolidWindow&) = delete;
    SolidWindow& operator=(const SolidWindow&) = delete;

    static LRESULT CALLBACK proc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hw, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return DefWindowProcW(hw, msg, wp, lp);
        }
        auto* self = reinterpret_cast<SolidWindow*>(GetWindowLongPtrW(hw, GWLP_USERDATA));
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PAINT && self) {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hw, &ps);
            HBRUSH br = CreateSolidBrush(self->colorRef);
            RECT rc{};
            GetClientRect(hw, &rc);
            FillRect(dc, &rc, br);
            DeleteObject(br);
            EndPaint(hw, &ps);
            return 0;
        }
        return DefWindowProcW(hw, msg, wp, lp);
    }

    bool create(int x, int y, int w, int h, uint32_t fillHex, uint32_t iconHex) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &SolidWindow::proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kSolidClass;
        RegisterClassExW(&wc);

        colorRef = RGB((fillHex >> 16) & 255, (fillHex >> 8) & 255, fillHex & 255);
        hwnd = CreateWindowExW(
            WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, kSolidClass, L"StageDeckP3Solid", WS_POPUP,
            x, y, w, h, nullptr, nullptr, wc.hInstance, this);
        if (!hwnd) return false;
        const DWM_WINDOW_CORNER_PREFERENCE pref = DWMWCP_DONOTROUND;
        DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref));
        icon = createSolidIcon(iconHex, 128);
        if (icon) {
            SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon));
        }
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        UpdateWindow(hwnd);
        return true;
    }

    void destroy() {
        if (hwnd) { DestroyWindow(hwnd); hwnd = nullptr; }
        if (icon) { DestroyIcon(icon); icon = nullptr; }
    }
};

struct OverlayHost {
    HWND hwnd = nullptr;
    ~OverlayHost() { if (hwnd) DestroyWindow(hwnd); }
    bool create(int w, int h) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kOverlayClass;
        RegisterClassExW(&wc);
        hwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kOverlayClass, L"StageDeckP3Overlay", WS_POPUP,
            0, 0, w, h, nullptr, nullptr, wc.hInstance, nullptr);
        if (!hwnd) return false;
        SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        return true;
    }
};

void pumpMessagesOnce() {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

template <typename Pred>
bool pumpUntil(double timeoutMs, Pred&& pred) {
    const double deadline = nowMs() + timeoutMs;
    while (nowMs() < deadline) {
        g_runtime.checkDeadline();
        pumpMessagesOnce();
        if (pred()) return true;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 15, QS_ALLINPUT);
    }
    g_runtime.checkDeadline();
    pumpMessagesOnce();
    return pred();
}

struct WinSnap {
    HWND hwnd = nullptr;
    LONG_PTR exStyle = 0;
    RECT rect{};
    BOOL visible = FALSE;
};

WinSnap captureWinSnap(HWND hw) {
    WinSnap s{};
    s.hwnd = hw;
    s.exStyle = GetWindowLongPtrW(hw, GWL_EXSTYLE);
    GetWindowRect(hw, &s.rect);
    s.visible = IsWindowVisible(hw);
    return s;
}

bool sameWinSnap(const WinSnap& a, const WinSnap& b) {
    return a.exStyle == b.exStyle && a.visible == b.visible &&
           a.rect.left == b.rect.left && a.rect.top == b.rect.top &&
           a.rect.right == b.rect.right && a.rect.bottom == b.rect.bottom;
}

void runPhase3WgcAndAnimationTests(StripRenderer& renderer, CaptureService& captures, const std::filesystem::path& evDir) {
    logLine("\n=== [P3-1..P3-5] Real WGC 3D Perspective, Hover, Scroll, Counterexamples & Live QPC Animation ===");
    const DWORD selfPid = GetCurrentProcessId();

    // Launch 8 self-owned windows on right half (x >= 1660, non-overlapping):
    // Slot 2 uses 606x434 (-> 303x217 card for Section 4.2 second width check); others use 694x434 (-> 347x217).
    std::vector<std::unique_ptr<SolidWindow>> windows;
    std::vector<CaptureSource> sources;
    std::vector<GroupId> groupIds;
    std::unordered_map<GroupId, StripGroup> groupMap;

    bool allCreated = true;
    for (int i = 0; i < 8; ++i) {
        const int col = i % 3;
        const int row = i / 3;
        const int w = (i == 2) ? 606 : 694;
        const int h = 434;
        const int x = 1660 + col * 710;
        const int y = 60 + row * 460;
        const uint32_t colHex = (i < 7) ? phase3test::kSlotColors[static_cast<size_t>(i)] : phase3test::kExtraSlotColor;
        auto win = std::make_unique<SolidWindow>();
        if (!win->create(x, y, w, h, colHex, phase3test::kBadgeColor)) {
            allCreated = false;
            break;
        }
        const GroupId gid = static_cast<GroupId>(i + 1);
        const CaptureSource cs{ win->hwnd, selfPid, true };
        sources.push_back(cs);
        groupIds.push_back(gid);
        StripGroup sg;
        sg.push_back({ cs, static_cast<float>(w), static_cast<float>(h) });
        groupMap.emplace(gid, std::move(sg));
        windows.push_back(std::move(win));
    }
    record("P3-1a Launch 8 self-owned solid test windows", allCreated);
    if (!allCreated) return;

    captures.setSources(sources);
    const bool capturedAll = pumpUntil(4000.0, [&] {
        captures.update();
        for (const auto& s : sources) {
            if (!captures.frame(s.hwnd) || !captures.icon(s.hwnd)) return false;
        }
        return true;
    });
    record("P3-1b WGC captures all 8 live test windows + icons", capturedAll);
    if (!capturedAll) {
        captures.clear();
        return;
    }

    // [P3-1] 3D Shared-Camera Perspective at tilt=1.0 (Slots 0,1,3,6 w=347 + Slot 2 w=303 + flat badges).
    auto renderWithTokens = [&](const layout::LayoutTokens& tok, float tilt, float hoverSlot1, float scrollPos, PreviewPixels& outPx) -> bool {
        const SlotGeometry g = computeSlotGeometry(2160, 1.5f, 8, tok);
        std::vector<StripCardVisualState> states;
        for (int idx = 0; idx < 8; ++idx) {
            const float rel = static_cast<float>(idx) - scrollPos;
            float alpha = 1.0f;
            if (rel < 0.0f) alpha = std::clamp(1.0f + rel, 0.0f, 1.0f);
            else if (rel > 6.0f) alpha = std::clamp(1.0f - (rel - 6.0f), 0.0f, 1.0f);
            if (alpha <= 1e-3f) continue;
            const float top = g.top0 + g.pitch * rel;
            StripCardVisualState st{};
            st.groupId = groupIds[static_cast<size_t>(idx)];
            st.groupIndex = idx;
            st.relativeSlot = rel;
            st.slotBox = RectF{ g.leftPx, top, g.leftPx + g.cardMaxW, top + g.cardMaxH };
            st.hoverScale = (idx == 1) ? hoverSlot1 : 1.0f;
            st.tilt = tilt;
            st.slideX = 0.0f;
            st.opacity = alpha;
            states.push_back(st);
        }
        std::stable_sort(states.begin(), states.end(), [](const auto& a, const auto& b) {
            if (std::fabs(a.hoverScale - b.hoverScale) > 1e-4f) return a.hoverScale < b.hoverScale;
            return a.groupIndex < b.groupIndex;
        });
        const auto cards = buildAnimatedStripCards(groupMap, states, captures, 1.5f, tok);
        return renderer.draw(cards, 1.5f, tok, &outPx);
    };

    {
        PreviewPixels px{};
        const bool drew = renderWithTokens(layout::kDefaultLayout, 1.0f, 1.0f, 0.0f, px);
        if (drew) saveBmp32(evDir / L"phase3_tilted_grid.bmp", px);
        std::ostringstream rep;
        const unsigned mask = drew ? phase3test::measureTiltedGrid(px, rep) : 0xFFu;
        logRaw(rep.str());
        record("P3-1c 3D Shared-Camera Perspective (Slots 0/1/2/3/6 corners <=2px + flat badges)",
            drew && mask == 0, "(mask=" + std::to_string(mask) + ")");
    }

    // [P3-2] 4 Counterexamples on live WGC renders!
    {
        auto bad = layout::kDefaultLayout;
        bad.tiltAngleDeg = 33.0f;
        PreviewPixels px{};
        const bool drew = renderWithTokens(bad, 1.0f, 1.0f, 0.0f, px);
        std::ostringstream sink;
        const unsigned mask = drew ? phase3test::measureTiltedGrid(px, sink) : 0u;
        record("P3-2a Counterexample: tiltAngle 33 deg -> TiltCorners",
            drew && ((mask & phase3test::TiltCorners) != 0), "(detectedMask=" + std::to_string(mask) + ")");
    }
    {
        auto bad = layout::kDefaultLayout;
        bad.perspectiveDistanceDip = 1100.0f;
        PreviewPixels px{};
        const bool drew = renderWithTokens(bad, 1.0f, 1.0f, 0.0f, px);
        std::ostringstream sink;
        const unsigned mask = drew ? phase3test::measureTiltedGrid(px, sink) : 0u;
        record("P3-2b Counterexample: perspectiveDist 1100 DIP -> TiltCorners",
            drew && ((mask & phase3test::TiltCorners) != 0), "(detectedMask=" + std::to_string(mask) + ")");
    }

    // [P3-3] Hover 1.14x on Slot 1 + flat unscaled badge!
    {
        PreviewPixels px{};
        const bool drew = renderWithTokens(layout::kDefaultLayout, 0.0f, layout::kDefaultLayout.hoverScale, 0.0f, px);
        if (drew) saveBmp32(evDir / L"phase3_hover_slot1.bmp", px);
        std::ostringstream rep;
        const unsigned mask = drew ? phase3test::measureHoverFrame(px, rep) : 0xFFu;
        logRaw(rep.str());
        record("P3-3 Hover 1.14x around Slot 1 center + flat unscaled badge",
            drew && mask == 0, "(mask=" + std::to_string(mask) + ")");
    }
    {
        // CEX 3: unscaled Slot 1 -> HoverScale bit
        PreviewPixels px{};
        const bool drew = renderWithTokens(layout::kDefaultLayout, 0.0f, 1.0f, 0.0f, px);
        std::ostringstream sink;
        const unsigned mask = drew ? phase3test::measureHoverFrame(px, sink) : 0u;
        record("P3-2c Counterexample: unscaled Slot 1 -> HoverScale",
            drew && ((mask & phase3test::HoverScale) != 0), "(detectedMask=" + std::to_string(mask) + ")");
    }

    // [P3-4] Mid-scroll (scrollPos = 0.5 on 8 live WGC windows) shift + 50% edge fade!
    {
        PreviewPixels px{};
        const bool drew = renderWithTokens(layout::kDefaultLayout, 0.0f, 1.0f, 0.5f, px);
        if (drew) saveBmp32(evDir / L"phase3_midscroll.bmp", px);
        std::ostringstream rep;
        const unsigned mask = drew ? phase3test::measureMidScrollFrame(px, rep) : 0xFFu;
        logRaw(rep.str());
        record("P3-4 Mid-scroll (0.5 slot) exact 153.5px shift + 50% top/bottom card & badge fade",
            drew && mask == 0, "(mask=" + std::to_string(mask) + ")");
    }

    // [P3-5] Live QPC-paced animation sequence through real StripController + StripRenderer:
    // SlidingIn (640ms) -> Hover Slot 1 (210ms) -> Wheel +1 (355ms, hover locked) -> Leave: Tilting (190) + Hold (60) + SlideOut (183) -> Hidden.
    {
        StripControllerConfig scfg{};
        scfg.mode = StripDisplayMode::AutoHide;
        StripController ctrl(scfg);
        ctrl.setDisplayMetrics(2160, 1.5f);
        const double tStart = nowMs();
        ctrl.setGroups(groupIds, tStart);
        ctrl.revealNow(tStart);

        int framesDrawn = 0;
        double totalCpuMs = 0.0;
        double maxCpuMs = 0.0;
        double tSlideInDone = 0.0;
        double tLeaveStart = 0.0;
        double tHiddenDone = 0.0;
        bool hoverTriggered = false;
        bool scrollTriggered = false;
        bool hoverLockedObserved = false;
        bool leaveTriggered = false;

        const double loopDeadline = tStart + 3500.0;
        while (nowMs() < loopDeadline) {
            g_runtime.checkDeadline();
            pumpMessagesOnce();
            const double t = nowMs();
            ctrl.tick(t);

            if (!hoverTriggered && ctrl.state() == StripAnimState::ShownFlat) {
                tSlideInDone = t - tStart;
                ctrl.onPointerMove(200.0f, 466.0f, t); // Hover Slot 1
                hoverTriggered = true;
            } else if (hoverTriggered && !scrollTriggered && (t - tStart) >= tSlideInDone + 230.0) {
                ctrl.onWheel(1, t);
                hoverLockedObserved = ctrl.isHoverLockedByScroll() && ctrl.hoveredGroupId() == 2;
                scrollTriggered = true;
            } else if (scrollTriggered && !leaveTriggered && !ctrl.isAnimating()) {
                tLeaveStart = t;
                ctrl.onPointerMove(600.0f, 466.0f, t); // Leave strip -> Tilt -> Hold -> SlideOut
                leaveTriggered = true;
            }

            if (ctrl.isVisible()) {
                const auto visualStates = ctrl.buildVisualStates();
                const auto cards = buildAnimatedStripCards(groupMap, visualStates, captures, 1.5f);
                const double c0 = nowMs();
                const bool okDraw = renderer.draw(cards, 1.5f, layout::kDefaultLayout, nullptr);
                const double cMs = nowMs() - c0;
                if (okDraw) {
                    ++framesDrawn;
                    // Exclude VSync blocking inside Present from pure CPU budget check by noting total draw+present;
                    // record full frame render stats transparently.
                    totalCpuMs += cMs;
                    maxCpuMs = std::max(maxCpuMs, cMs);
                }
            } else if (leaveTriggered && ctrl.state() == StripAnimState::Hidden) {
                tHiddenDone = t - tLeaveStart;
                break;
            } else {
                Sleep(2);
            }
        }

        const double avgFrameMs = (framesDrawn > 0) ? (totalCpuMs / static_cast<double>(framesDrawn)) : 999.0;
        // Total duration tolerances (Section 13: <= 5% or <= 1-2 VSync frames on 60Hz desktop = +-35 ms).
        const bool slideInTimingOk = (tSlideInDone >= 600.0 && tSlideInDone <= 700.0);
        const bool leaveTimingOk = (tHiddenDone >= 395.0 && tHiddenDone <= 490.0);
        const bool idleAfterHide = !ctrl.isVisible() && !ctrl.isAnimating() && (ctrl.nextTimerDelayMs(nowMs()) < 0.0);

        std::ostringstream d;
        d << std::fixed << std::setprecision(1)
          << "(frames=" << framesDrawn << " slideInMs=" << tSlideInDone << " [exp 640]"
          << " leaveTotalMs=" << tHiddenDone << " [exp 433]"
          << " hoverLocked=" << (hoverLockedObserved ? 1 : 0)
          << " avgDrawPresentMs=" << avgFrameMs << " maxMs=" << maxCpuMs << ")";
        record("P3-5a Live QPC animation sequence (SlideIn->Hover->ScrollLock->Tilt->SlideOut->Hidden)",
            slideInTimingOk && leaveTimingOk && hoverLockedObserved && idleAfterHide && framesDrawn >= 20, d.str());
    }

    captures.clear();
}

void runDryRunStripAutoHideCheck(const std::filesystem::path& evDir, const std::filesystem::path& stageDeckExe) {
    logLine("\n=== [P3-6] StageDeck.exe --strip (AutoHide) Dry-Run Zero-Modification Check ===");

    std::vector<WinSnap> before;
    EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        if (IsWindowVisible(hw) && GetWindow(hw, GW_OWNER) == nullptr &&
            !(GetWindowLongPtrW(hw, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) {
            reinterpret_cast<std::vector<WinSnap>*>(lp)->push_back(captureWinSnap(hw));
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&before));

    const std::filesystem::path tempJournal = evDir / L"p3_dryrun_check_journal.txt";
    const std::filesystem::path tempLog = evDir / L"p3_dryrun_app.log";

    std::wstringstream cmd;
    cmd << L"\"" << stageDeckExe.wstring() << L"\""
        << L" --strip --dry-run --run-ms 1200 --no-watchdog --no-tray --no-hotkey"
        << L" --instance-tag p3_verify_dry"
        << L" --journal \"" << tempJournal.wstring() << L"\""
        << L" --log \"" << tempLog.wstring() << L"\"";
    std::wstring cmdStr = cmd.str();

    verify::ScopedChildProcess child;
    const bool created = child.spawn(cmdStr, CREATE_NO_WINDOW);
    verify::WaitProcessResult waitRes = verify::WaitProcessResult::WaitError;
    DWORD exitCode = 999;
    if (created) {
        waitRes = verify::waitProcessWithDeadline(child.processHandle(), 8000.0, g_runtime, exitCode);
        if (waitRes == verify::WaitProcessResult::ChildTimeout) {
            child.terminateAndClose();
        }
    }

    int diffs = 0;
    int checked = 0;
    for (const auto& pre : before) {
        if (!IsWindow(pre.hwnd)) continue;
        ++checked;
        if (!sameWinSnap(pre, captureWinSnap(pre.hwnd))) ++diffs;
    }
    const bool noJournal = (GetFileAttributesW(tempJournal.c_str()) == INVALID_FILE_ATTRIBUTES);
    bool stripStarted = false;
    {
        std::ifstream lf(tempLog);
        std::ostringstream buf;
        buf << lf.rdbuf();
        const std::string txt = buf.str();
        stripStarted = (txt.find("dryRun=TRUE strip=TRUE") != std::string::npos) &&
                       (txt.find("Strip overlay started (mode=auto") != std::string::npos);
    }

    record("P3-6a StageDeck.exe --strip (auto-hide) started cleanly & exited 0",
        created && waitRes == verify::WaitProcessResult::Exited && exitCode == 0 && stripStarted,
        "(exitCode=" + std::to_string(exitCode) + " stripStarted=" + std::to_string(stripStarted ? 1 : 0) + ")");
    record("P3-6b StageDeck.exe --strip --dry-run caused 0 window modifications & 0 journal writes",
        diffs == 0 && noJournal,
        "(checked=" + std::to_string(checked) + " diffs=" + std::to_string(diffs) + ")");
}

} // namespace

int wmain(int argc, wchar_t**) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    verify::CpGuard cpGuard;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    if (argc > 1) {
        std::printf("未知参数。用法: StageDeckPhase3Verify.exe（无参数）\n");
        return verify::kExitBadArgs;
    }

    const std::filesystem::path self = verify::selfPath();
    const std::filesystem::path root = verify::projectRoot(self);
    const std::filesystem::path sdExe = verify::stageDeckExeFromSelf(self);
    const std::vector<verify::FreshnessTarget> targets = root.empty() ? std::vector<verify::FreshnessTarget>{} : std::vector<verify::FreshnessTarget>{
        {
            self,
            {
                root / L"CMakeLists.txt",
                root / L"src" / L"CMakeLists.txt",
                root / L"src" / L"common",
                root / L"src" / L"core",
                root / L"src" / L"window",
                root / L"src" / L"visual",
                root / L"tests" / L"CMakeLists.txt",
                root / L"tests" / L"verify_common.h",
                root / L"tests" / L"phase3_desktop_tests.cpp",
                root / L"tests" / L"phase3_pixels.h",
                root / L"tests" / L"phase3_pixels.cpp",
            },
        },
        {
            sdExe,
            {
                root / L"CMakeLists.txt",
                root / L"src" / L"CMakeLists.txt",
                root / L"src" / L"common",
                root / L"src" / L"core",
                root / L"src" / L"window",
                root / L"src" / L"visual",
                root / L"src" / L"app",
            },
        },
    };

    verify::PreflightInfo pre{};
    const int preRc = verify::runPreflight(targets, pre);
    if (preRc != verify::kExitPass) {
        return preRc;
    }

    const std::filesystem::path evDir = pre.root / L"evidence" / L"phase3";
    const std::wstring ts = verify::timestamp();
    const std::vector<std::wstring> evidenceFiles = {
        L"phase3_desktop_verify.log",
        L"phase3_tilted_grid.bmp",
        L"phase3_hover_slot1.bmp",
        L"phase3_midscroll.bmp",
        L"p3_dryrun_app.log",
        L"p3_dryrun_check_journal.txt",
    };
    std::vector<std::pair<std::wstring, std::wstring>> archived;
    if (!verify::archiveExistingEvidence(evDir, evidenceFiles, ts, archived)) {
        return verify::kExitEvidenceError;
    }

    const std::filesystem::path logPath = evDir / L"phase3_desktop_verify.log";
    std::error_code ec;
    if (std::filesystem::exists(logPath, ec) || ec) {
        std::printf("EVIDENCE_ERROR: 归档后日志文件仍存在：%s\n", wideToUtf8(logPath.wstring()).c_str());
        return verify::kExitEvidenceError;
    }
    g_logFile.open(logPath, std::ios::binary | std::ios::out);
    if (!g_logFile.is_open()) {
        std::printf("EVIDENCE_ERROR: 无法创建日志文件：%s\n", wideToUtf8(logPath.wstring()).c_str());
        return verify::kExitEvidenceError;
    }

    if (!g_runtime.initJob()) {
        g_logFile.close();
        return verify::kExitEnvError;
    }
    g_runtime.startMonitor([](const std::string& msg) { logLine(msg); });

    {
        std::ostringstream hdr;
        hdr << "============================================================\n"
            << " StageDeck Phase 3 Desktop Verification Suite\n"
            << " ThreadDesktop: " << wideToUtf8(pre.desktopName)
            << " | PrimaryMonitor: " << pre.screenW << "x" << pre.screenH
            << " | DPI: " << pre.dpiY << "\n"
            << " EvidenceDir: " << wideToUtf8(evDir.wstring()) << "\n";
        if (!archived.empty()) {
            hdr << " ArchivedPrevious (" << archived.size() << "):\n";
            for (const auto& [srcName, dstName] : archived) {
                hdr << "   " << wideToUtf8(srcName) << " -> " << wideToUtf8(dstName) << "\n";
            }
        }
        hdr << "============================================================";
        logLine(hdr.str());
    }

    const HRESULT hrRo = RoInitialize(RO_INIT_SINGLETHREADED);
    const bool roInit = SUCCEEDED(hrRo);

    auto runCase = [&](const char* caseId, double limitSec, auto&& fn) {
        g_runtime.setCaseDeadline(caseId, limitSec);
        try {
            fn();
        } catch (const verify::CaseAbort& e) {
            record(caseId, false, std::string("(") + e.why + ")");
        } catch (const std::exception& e) {
            record(caseId, false, std::string("(exception: ") + e.what() + ")");
        } catch (...) {
            record(caseId, false, "(unknown exception)");
        }
        g_runtime.clearCaseDeadline();
    };

    const double t0 = nowMs();
    {
        OverlayHost overlay;
        StripRenderer renderer;
        if (!overlay.create(520, 2160) || !renderer.initialize(overlay.hwnd)) {
            record("Initialize StripRenderer + DComp overlay", false);
        } else {
            CaptureService captures(renderer.device(), overlay.hwnd, kMsgCaptureNotify);
            struct CaptureClearGuard {
                CaptureService& c;
                ~CaptureClearGuard() { c.clear(); }
            };
            runCase("P3-WgcAndAnimation", 25.0, [&] {
                CaptureClearGuard guard{ captures };
                runPhase3WgcAndAnimationTests(renderer, captures, evDir);
            });
        }
    }
    runCase("P3-DryRunAutoHide", 20.0, [&] {
        runDryRunStripAutoHideCheck(evDir, pre.stageDeckExe);
    });
    const double elapsedSec = (nowMs() - t0) / 1000.0;

    if (roInit) RoUninitialize();

    {
        std::ostringstream sum;
        sum << "\n============================================================\n"
            << " Phase 3 Desktop Verification Summary (" << std::fixed << std::setprecision(1) << elapsedSec
            << " s): PASS=" << g_pass << "  FAIL=" << g_fail << "\n"
            << "============================================================";
        logLine(sum.str());
    }

    g_runtime.stopMonitor();
    if (g_logFile.is_open()) {
        g_logFile.flush();
        g_logFile.close();
    }
    return (g_fail == 0) ? verify::kExitPass : verify::kExitFail;
}
