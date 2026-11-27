#include "common/LayoutTokens.h"
#include "common/Utf8.h"
#include "core/CardLayout.h"
#include "phase2_pixels.h"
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
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace stagedeck;
using namespace stagedeck::core;
using namespace stagedeck::visual;

constexpr UINT kMsgCaptureNotify = WM_APP + 60;
constexpr wchar_t kSolidClass[] = L"StageDeckP2SolidWindow";
constexpr wchar_t kOverlayClass[] = L"StageDeckP2VerifyOverlay";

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
        px.bgra.size() != static_cast<size_t>(px.width) * px.height * 4) {
        return false;
    }
    std::ofstream out(path, std::ios::binary);
    if (!out.is_open()) return false;

    const uint32_t imgBytes = static_cast<uint32_t>(px.bgra.size());
    BITMAPFILEHEADER bfh{};
    bfh.bfType = 0x4D42; // 'BM'
    bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    bfh.bfSize = bfh.bfOffBits + imgBytes;

    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = static_cast<LONG>(px.width);
    bih.biHeight = -static_cast<LONG>(px.height); // top-down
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
    const size_t total = static_cast<size_t>(side) * side;
    for (size_t i = 0; i < total; ++i) bits[i] = argb;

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
    SolidWindow(SolidWindow&& o) noexcept : hwnd(o.hwnd), icon(o.icon), colorRef(o.colorRef) {
        o.hwnd = nullptr;
        o.icon = nullptr;
        if (hwnd) SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    }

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

    bool create(int x, int y, int w, int h, uint32_t fillRgbHex, uint32_t iconRgbHex, bool excludeFromCapture = false) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &SolidWindow::proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kSolidClass;
        RegisterClassExW(&wc);

        colorRef = RGB((fillRgbHex >> 16) & 255, (fillRgbHex >> 8) & 255, fillRgbHex & 255);
        hwnd = CreateWindowExW(
            WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            kSolidClass,
            L"StageDeckP2Solid",
            WS_POPUP,
            x, y, w, h,
            nullptr, nullptr, wc.hInstance, this);
        if (!hwnd) return false;

        // Disable Windows 11 automatic corner rounding so WGC captures exact solid RGB bounds.
        const DWM_WINDOW_CORNER_PREFERENCE pref = DWMWCP_DONOTROUND;
        DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref));

        icon = createSolidIcon(iconRgbHex, 128);
        if (icon) {
            SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon));
        }
        if (excludeFromCapture) {
            SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
        }
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        UpdateWindow(hwnd);
        return true;
    }

    void setColor(uint32_t fillRgbHex) {
        colorRef = RGB((fillRgbHex >> 16) & 255, (fillRgbHex >> 8) & 255, fillRgbHex & 255);
        if (hwnd) {
            InvalidateRect(hwnd, nullptr, FALSE);
            UpdateWindow(hwnd);
        }
    }

    void destroy() {
        if (hwnd) {
            DestroyWindow(hwnd);
            hwnd = nullptr;
        }
        if (icon) {
            DestroyIcon(icon);
            icon = nullptr;
        }
    }
};

struct OverlayHost {
    HWND hwnd = nullptr;
    int notifyCount = 0;

    ~OverlayHost() {
        if (hwnd) DestroyWindow(hwnd);
    }

    static LRESULT CALLBACK proc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hw, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return DefWindowProcW(hw, msg, wp, lp);
        }
        auto* self = reinterpret_cast<OverlayHost*>(GetWindowLongPtrW(hw, GWLP_USERDATA));
        if (msg == kMsgCaptureNotify && self) {
            ++self->notifyCount;
            return 0;
        }
        return DefWindowProcW(hw, msg, wp, lp);
    }

    bool create(int w, int h) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &OverlayHost::proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kOverlayClass;
        RegisterClassExW(&wc);

        hwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kOverlayClass,
            L"StageDeckP2Overlay",
            WS_POPUP,
            0, 0, w, h,
            nullptr, nullptr, wc.hInstance, this);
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

bool readCenterRgb(ID3D11Device* dev, const PreviewImage& img, uint8_t& outR, uint8_t& outG, uint8_t& outB, uint8_t& outA) {
    if (!dev || !img) return false;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    dev->GetImmediateContext(&ctx);
    D3D11_TEXTURE2D_DESC desc{};
    img.texture->GetDesc(&desc);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (FAILED(dev->CreateTexture2D(&desc, nullptr, &staging))) return false;
    ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, img.texture.Get(), 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    const uint32_t cx = img.width / 2;
    const uint32_t cy = img.height / 2;
    const uint8_t* p = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(cy) * mapped.RowPitch + cx * 4;
    outB = p[0];
    outG = p[1];
    outR = p[2];
    outA = p[3];
    ctx->Unmap(staging.Get(), 0);
    return true;
}

bool closeRgb(uint8_t r, uint8_t g, uint8_t b, uint32_t targetHex, int tol = 4) {
    const int tr = static_cast<int>((targetHex >> 16) & 255);
    const int tg = static_cast<int>((targetHex >> 8) & 255);
    const int tb = static_cast<int>(targetHex & 255);
    return std::abs(static_cast<int>(r) - tr) <= tol &&
           std::abs(static_cast<int>(g) - tg) <= tol &&
           std::abs(static_cast<int>(b) - tb) <= tol;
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
    return a.exStyle == b.exStyle &&
           a.visible == b.visible &&
           a.rect.left == b.rect.left &&
           a.rect.top == b.rect.top &&
           a.rect.right == b.rect.right &&
           a.rect.bottom == b.rect.bottom;
}

void runLiveFallbackAndIdleTests(StripRenderer& renderer, CaptureService& captures,
    const std::filesystem::path& evDir) {
    logLine("\n=== [P2-1 & P2-2] Real-Time WGC Update + Fallback Chain + Idle Zero-Redraw ===");
    const DWORD selfPid = GetCurrentProcessId();

    SolidWindow liveWin;
    constexpr uint32_t kColorA = 0x3A88E0;
    constexpr uint32_t kColorB = 0xE2583E;
    constexpr uint32_t kIconCol = 0xF6C125;
    if (!liveWin.create(2100, 300, 640, 400, kColorA, kIconCol)) {
        record("P2-1 Launch live test window", false);
        return;
    }

    const std::array<CaptureSource, 1> src1{ CaptureSource{ liveWin.hwnd, selfPid, true } };
    captures.setSources(src1);

    const bool gotA = pumpUntil(2500.0, [&] {
        captures.update();
        const PreviewImage f = captures.frame(liveWin.hwnd);
        if (!f) return false;
        uint8_t r = 0, g = 0, b = 0, a = 0;
        return readCenterRgb(renderer.device(), f, r, g, b, a) && closeRgb(r, g, b, kColorA);
    });
    record("P2-1a WGC captures initial live frame (color A)", gotA);

    // Repaint to color B and confirm real-time update.
    liveWin.setColor(kColorB);
    const bool gotB = gotA && pumpUntil(2500.0, [&] {
        if (!captures.update()) return false;
        const PreviewImage f = captures.frame(liveWin.hwnd);
        if (!f) return false;
        uint8_t r = 0, g = 0, b = 0, a = 0;
        return readCenterRgb(renderer.device(), f, r, g, b, a) && closeRgb(r, g, b, kColorB);
    });
    record("P2-1b WGC detects real-time repaint update (color A -> color B)", gotB);

    // Idle zero-redraw check: settle 200 ms, then monitor 1200 ms with static window -> must produce 0 updates.
    pumpUntil(200.0, [&] { captures.update(); return false; });
    int idleUpdates = 0;
    const double idleEnd = nowMs() + 1200.0;
    while (nowMs() < idleEnd) {
        g_runtime.checkDeadline();
        pumpMessagesOnce();
        if (captures.update()) ++idleUpdates;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 20, QS_ALLINPUT);
    }
    record("P2-2a Idle static window triggers 0 redraws over 1200 ms", idleUpdates == 0,
        "(idleUpdates=" + std::to_string(idleUpdates) + ")");

    // Fallback #1: Last-good frame retained when window becomes minimized / non-capturable.
    ShowWindow(liveWin.hwnd, SW_MINIMIZE);
    pumpUntil(150.0, [] { return false; });
    captures.setSources(src1);
    captures.update();
    const PreviewImage retained = captures.frame(liveWin.hwnd);
    uint8_t rr = 0, rg = 0, rb = 0, ra = 0;
    const bool lastGoodOk = retained &&
        readCenterRgb(renderer.device(), retained, rr, rg, rb, ra) &&
        closeRgb(rr, rg, rb, kColorB);
    record("P2-2b Fallback #1: lastGoodFrame retained after minimize", lastGoodOk);

    // Fallback #2: Protected (WDA_EXCLUDEFROMCAPTURE) window -> 0 frames -> icon placeholder card rendered.
    SolidWindow protectedWin;
    constexpr uint32_t kProtIcon = 0x12CFD3;
    const bool okProt = protectedWin.create(2100, 800, 640, 400, 0xFF00FF, kProtIcon, true);
    const std::array<CaptureSource, 1> srcProt{ CaptureSource{ protectedWin.hwnd, selfPid, true } };
    captures.setSources(srcProt);
    pumpUntil(500.0, [&] { captures.update(); return false; });

    const PreviewImage protFrame = captures.frame(protectedWin.hwnd);
    const PreviewImage protIcon = captures.icon(protectedWin.hwnd);
    const bool noFrameHasIcon = okProt && !protFrame && static_cast<bool>(protIcon);
    record("P2-2c Fallback #2: protected window yields 0 frames + valid icon", noFrameHasIcon);

    // Render placeholder card and verify placeholder background + centered icon + badge pixels.
    StripGroups groups(1);
    groups[0].push_back({ srcProt[0], 640.0f, 400.0f });
    const SlotGeometry geom = computeSlotGeometry(2160, 1.5f, 1);
    const std::vector<DrawCard> cards = buildStripCards(groups, captures, geom, 1.5f);
    PreviewPixels px{};
    const bool drew = renderer.draw(cards, 1.5f, layout::kDefaultLayout, &px);
    if (drew) saveBmp32(evDir / L"phase2_placeholder.bmp", px);

    bool placeholderVisualOk = false;
    if (drew && !cards.empty() && !cards[0].layers.empty()) {
        const RectF r = cards[0].layers[0].rect;
        // Sample card interior corner away from centered icon (placeholder dark background ~alpha 224).
        const int bgX = static_cast<int>(r.left + 30);
        const int bgY = static_cast<int>(r.top + 30);
        const size_t bgIdx = (static_cast<size_t>(bgY) * px.width + static_cast<size_t>(bgX)) * 4;
        const bool bgOk = px.bgra[bgIdx + 3] >= 200 && px.bgra[bgIdx + 2] < 50 && px.bgra[bgIdx + 1] < 50 && px.bgra[bgIdx + 0] < 60;
        // Sample center of card (centered app icon placeholder).
        const int cx = static_cast<int>((r.left + r.right) * 0.5f);
        const int cy = static_cast<int>((r.top + r.bottom) * 0.5f);
        const size_t cIdx = (static_cast<size_t>(cy) * px.width + static_cast<size_t>(cx)) * 4;
        const bool centerIconOk = closeRgb(px.bgra[cIdx + 2], px.bgra[cIdx + 1], px.bgra[cIdx + 0], kProtIcon, 6);
        // Sample badge center.
        const RectF br = cards[0].badges[0].rect;
        const int bx = static_cast<int>((br.left + br.right) * 0.5f);
        const int by = static_cast<int>((br.top + br.bottom) * 0.5f);
        const size_t bIdx = (static_cast<size_t>(by) * px.width + static_cast<size_t>(bx)) * 4;
        const bool badgeOk = closeRgb(px.bgra[bIdx + 2], px.bgra[bIdx + 1], px.bgra[bIdx + 0], kProtIcon, 6);
        placeholderVisualOk = bgOk && centerIconOk && badgeOk;
    }
    record("P2-2d Placeholder card renders dark rounded panel + centered icon + badge", placeholderVisualOk);
    captures.clear();
}

void runGeometryAndCounterexampleTests(StripRenderer& renderer, CaptureService& captures,
    const std::filesystem::path& evDir) {
    logLine("\n=== [P2-3, P2-4, P2-5, P2-6] Section 13 Pixel Geometry, Corners/Shadow, Aspect & Counterexamples ===");
    const DWORD selfPid = GetCurrentProcessId();

    // 10 real self-launched windows: 7 slot bases + 3 upper layers for slot 3 (all placed in x >= 1600, non-overlapping).
    std::vector<std::unique_ptr<SolidWindow>> windows;
    std::vector<CaptureSource> sources;
    constexpr int winW = 694;
    constexpr int winH = 434;

    auto addWin = [&](int idx, uint32_t fillHex, uint32_t iconHex) -> HWND {
        const int col = idx % 3;
        const int row = idx / 3;
        const int x = 1660 + col * 710;
        const int y = 60 + row * 460;
        auto w = std::make_unique<SolidWindow>();
        if (!w->create(x, y, winW, winH, fillHex, iconHex)) return nullptr;
        HWND hw = w->hwnd;
        windows.push_back(std::move(w));
        sources.push_back(CaptureSource{ hw, selfPid, true });
        return hw;
    };

    std::array<HWND, 7> slotHwnds{};
    std::array<HWND, 3> upperHwnds{};
    bool allCreated = true;
    for (int s = 0; s < 7; ++s) {
        slotHwnds[static_cast<size_t>(s)] = addWin(s, phase2test::kSlotColors[static_cast<size_t>(s)], phase2test::kBadgeColors[0]);
        allCreated = allCreated && (slotHwnds[static_cast<size_t>(s)] != nullptr);
    }
    for (int u = 0; u < 3; ++u) {
        upperHwnds[static_cast<size_t>(u)] = addWin(7 + u, phase2test::kUpperColors[static_cast<size_t>(u)], phase2test::kBadgeColors[static_cast<size_t>(u + 1)]);
        allCreated = allCreated && (upperHwnds[static_cast<size_t>(u)] != nullptr);
    }
    record("P2-3a Launch 10 self-owned color-coded test windows", allCreated);
    if (!allCreated) return;

    captures.setSources(sources);
    const bool allCaptured = pumpUntil(4000.0, [&] {
        captures.update();
        for (const auto& s : sources) {
            if (!captures.frame(s.hwnd) || !captures.icon(s.hwnd)) return false;
        }
        return true;
    });
    record("P2-3b WGC captures all 10 live test windows + icons", allCaptured);
    if (!allCaptured) {
        captures.clear();
        return;
    }

    StripGroups gridGroups(7);
    for (int s = 0; s < 7; ++s) {
        gridGroups[static_cast<size_t>(s)].push_back({ CaptureSource{ slotHwnds[static_cast<size_t>(s)], selfPid, true }, static_cast<float>(winW), static_cast<float>(winH) });
        if (s == 3) {
            for (int u = 0; u < 3; ++u) {
                gridGroups[3].push_back({ CaptureSource{ upperHwnds[static_cast<size_t>(u)], selfPid, true }, static_cast<float>(winW), static_cast<float>(winH) });
            }
        }
    }

    const SlotGeometry gridGeom = computeSlotGeometry(2160, 1.5f, 7);
    const std::vector<DrawCard> gridCards = buildStripCards(gridGroups, captures, gridGeom, 1.5f);
    PreviewPixels gridPixels{};
    const bool drewGrid = renderer.draw(gridCards, 1.5f, layout::kDefaultLayout, &gridPixels);
    if (drewGrid) saveBmp32(evDir / L"phase2_grid_7slots_4layers.bmp", gridPixels);

    std::ostringstream gridReport;
    const unsigned gridMask = drewGrid ? phase2test::measureGrid(gridPixels, gridReport) : 0xFFu;
    logRaw(gridReport.str());
    record("P2-3c Section 13 Pixel Geometry (7 slots <=2px, left 36+-1, icon 58+-1, pitch 43+-1, 4-layer <=2%)",
        drewGrid && gridMask == 0, "(mask=" + std::to_string(gridMask) + ")");

    // [P2-4] Rounded corners & soft shadow checks on real rendered Slot 0 (x=[36,383), y=[50.5,267.5)).
    if (drewGrid && gridPixels.width >= 420 && gridPixels.height == 2160) {
        auto alphaAt = [&](int x, int y) -> uint8_t {
            return gridPixels.bgra[(static_cast<size_t>(y) * gridPixels.width + static_cast<size_t>(x)) * 4 + 3];
        };
        const uint8_t cornerA = alphaAt(36, 51);     // Cut off by 16 px rounded corner
        const uint8_t interiorA = alphaAt(60, 80);   // Inside opaque card
        const uint8_t shadowLeftA = alphaAt(32, 159);
        const uint8_t shadowTopA = alphaAt(209, 46);
        const uint8_t shadowBottomA = alphaAt(209, 272);
        const uint8_t farBgA = alphaAt(10, 159);     // Transparent desktop background, no strip border

        const bool roundedOk = (cornerA < 128 && interiorA == 255);
        const bool shadowOk = (shadowLeftA > 0 && shadowLeftA <= 64) &&
                              (shadowBottomA > 0 && shadowBottomA <= 64) &&
                              (shadowBottomA >= shadowTopA) &&
                              (farBgA == 0);

        std::ostringstream d;
        d << "(cornerA=" << static_cast<int>(cornerA)
          << " interiorA=" << static_cast<int>(interiorA)
          << " shadowL=" << static_cast<int>(shadowLeftA)
          << " shadowT=" << static_cast<int>(shadowTopA)
          << " shadowB=" << static_cast<int>(shadowBottomA)
          << " farBgA=" << static_cast<int>(farBgA) << ")";
        record("P2-4a Rounded corners present on rendered card", roundedOk, d.str());
        record("P2-4b Soft bottom-weighted shadow + transparent borderless background", shadowOk, d.str());
    } else {
        record("P2-4a Rounded corners & soft shadow", false, "(grid draw failed)");
    }

    // [P2-6 part 1] 5 Grid Counterexamples rendered through REAL StripRenderer with the live WGC textures!
    struct GridCounterexample {
        const char* name;
        unsigned expectedBit;
        void (*mutate)(layout::LayoutTokens&);
    };
    const GridCounterexample gridCexs[] = {
        { "P2-6a Counterexample: cardLeft +3px -> CardLeft bit", phase2test::CardLeft, [](layout::LayoutTokens& t) { t.cardLeftDip += 2.0f; } },
        { "P2-6b Counterexample: cardGap +6px -> Slots bit", phase2test::Slots, [](layout::LayoutTokens& t) { t.cardGapDip += 4.0f; } },
        { "P2-6c Counterexample: iconSize +3px -> IconSize bit", phase2test::IconSize, [](layout::LayoutTokens& t) { t.iconSizeDip += 2.0f; } },
        { "P2-6d Counterexample: iconStep +3px -> IconPitch bit", phase2test::IconPitch, [](layout::LayoutTokens& t) { t.iconStepDip += 2.0f; } },
        { "P2-6e Counterexample: layerScaleStep 0.14 -> Layers bit", phase2test::Layers, [](layout::LayoutTokens& t) { t.layerScaleStep = 0.14f; } },
    };
    for (const auto& cex : gridCexs) {
        layout::LayoutTokens bad = layout::kDefaultLayout;
        cex.mutate(bad);
        const SlotGeometry badGeom = computeSlotGeometry(2160, 1.5f, 7, bad);
        const std::vector<DrawCard> badCards = buildStripCards(gridGroups, captures, badGeom, 1.5f, bad);
        PreviewPixels badPx{};
        const bool okDraw = renderer.draw(badCards, 1.5f, bad, &badPx);
        std::ostringstream sink;
        const unsigned mask = okDraw ? phase2test::measureGrid(badPx, sink) : 0u;
        record(cex.name, okDraw && ((mask & cex.expectedBit) != 0),
            "(detectedMask=" + std::to_string(mask) + ")");
    }

    // Release 10 grid windows before Aspect test.
    captures.clear();
    windows.clear();

    // [P2-5] Wide (880x440, 2:1) & Tall (360x840, 3:7) real WGC windows -> 2-card centered strip.
    SolidWindow wideWin, tallWin;
    const bool aspectCreated =
        wideWin.create(1800, 200, 880, 440, phase2test::kSlotColors[0], phase2test::kBadgeColors[0]) &&
        tallWin.create(2800, 200, 360, 840, phase2test::kSlotColors[1], phase2test::kBadgeColors[0]);
    record("P2-5a Launch wide (880x440) & tall (360x840) test windows", aspectCreated);
    if (!aspectCreated) return;

    const std::array<CaptureSource, 2> aspectSources{
        CaptureSource{ wideWin.hwnd, selfPid, true },
        CaptureSource{ tallWin.hwnd, selfPid, true },
    };
    captures.setSources(aspectSources);
    const bool aspectCaptured = pumpUntil(3000.0, [&] {
        captures.update();
        return captures.frame(wideWin.hwnd) && captures.frame(tallWin.hwnd);
    });
    record("P2-5b WGC captures wide & tall live windows", aspectCaptured);
    if (!aspectCaptured) {
        captures.clear();
        return;
    }

    StripGroups aspectGroups(2);
    aspectGroups[0].push_back({ aspectSources[0], 880.0f, 440.0f });
    aspectGroups[1].push_back({ aspectSources[1], 360.0f, 840.0f });
    const SlotGeometry aspectGeom = computeSlotGeometry(2160, 1.5f, 2);
    const std::vector<DrawCard> aspectCards = buildStripCards(aspectGroups, captures, aspectGeom, 1.5f);
    PreviewPixels aspectPx{};
    const bool drewAspect = renderer.draw(aspectCards, 1.5f, layout::kDefaultLayout, &aspectPx);
    if (drewAspect) saveBmp32(evDir / L"phase2_aspect_wide_tall.bmp", aspectPx);

    std::ostringstream aspectReport;
    const unsigned aspectMask = drewAspect ? phase2test::measureAspect(aspectPx, aspectReport) : 0xFFu;
    logRaw(aspectReport.str());
    record("P2-5c Wide 2:1 (347x173.5) & Tall 3:7 (93x217) aspect-preserved fit",
        drewAspect && aspectMask == 0, "(mask=" + std::to_string(aspectMask) + ")");

    // [P2-6f] Counterexample: stretch wide card vertically to full 347x217 -> Aspect bit MUST trigger.
    std::vector<DrawCard> stretchedCards = aspectCards;
    if (!stretchedCards.empty() && !stretchedCards[0].layers.empty()) {
        stretchedCards[0].layers[0].rect = computeSlotBox(aspectGeom, 0);
    }
    PreviewPixels stretchedPx{};
    const bool drewStretch = renderer.draw(stretchedCards, 1.5f, layout::kDefaultLayout, &stretchedPx);
    std::ostringstream stretchSink;
    const unsigned stretchMask = drewStretch ? phase2test::measureAspect(stretchedPx, stretchSink) : 0u;
    record("P2-6f Counterexample: stretched wide card -> Aspect bit",
        drewStretch && ((stretchMask & phase2test::Aspect) != 0),
        "(detectedMask=" + std::to_string(stretchMask) + ")");

    captures.clear();
}

void runDryRunStripSafetyTest(const std::filesystem::path& evDir, const std::filesystem::path& stageDeckExe) {
    logLine("\n=== [P2-7] StageDeck.exe --strip Dry-Run Zero-Modification Check ===");

    // Snapshot all visible top-level windows (read-only: NO titles logged, NO real screenshots saved).
    std::vector<WinSnap> before;
    EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        if (IsWindowVisible(hw) && GetWindow(hw, GW_OWNER) == nullptr &&
            !(GetWindowLongPtrW(hw, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) {
            reinterpret_cast<std::vector<WinSnap>*>(lp)->push_back(captureWinSnap(hw));
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&before));

    const std::filesystem::path tempJournal = evDir / L"p2_dryrun_check_journal.txt";
    const std::filesystem::path tempLog = evDir / L"p2_dryrun_app.log";

    std::wstringstream cmd;
    cmd << L"\"" << stageDeckExe.wstring() << L"\""
        << L" --strip --dry-run --run-ms 1500 --no-watchdog --no-tray --no-hotkey"
        << L" --instance-tag p2_verify_dry"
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
        const WinSnap post = captureWinSnap(pre.hwnd);
        if (!sameWinSnap(pre, post)) {
            ++diffs;
            std::ostringstream oss;
            oss << "  [DRY-RUN DIFF] hwnd=0x" << std::hex << reinterpret_cast<uintptr_t>(pre.hwnd) << std::dec;
            logLine(oss.str());
        }
    }
    const bool noJournal = (GetFileAttributesW(tempJournal.c_str()) == INVALID_FILE_ATTRIBUTES);

    bool stripStartedInLog = false;
    {
        std::ifstream lf(tempLog);
        std::ostringstream buf;
        buf << lf.rdbuf();
        const std::string text = buf.str();
        stripStartedInLog = (text.find("dryRun=TRUE strip=TRUE") != std::string::npos) &&
                            (text.find("Strip overlay started") != std::string::npos);
    }

    record("P2-7a StageDeck.exe --strip --dry-run started overlay & exited cleanly (code=0)",
        created && waitRes == verify::WaitProcessResult::Exited && exitCode == 0 && stripStartedInLog,
        "(exitCode=" + std::to_string(exitCode) + " stripStarted=" + std::to_string(stripStartedInLog ? 1 : 0) + ")");
    record("P2-7b StageDeck.exe --strip --dry-run caused 0 window modifications & 0 journal writes",
        diffs == 0 && noJournal,
        "(checked=" + std::to_string(checked) + " diffs=" + std::to_string(diffs) + ")");
}

} // namespace

int wmain(int argc, wchar_t**) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    verify::CpGuard cpGuard;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    if (argc > 1) {
        std::printf("未知参数。用法: StageDeckPhase2Verify.exe（无参数）\n");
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
                root / L"tests" / L"phase2_desktop_tests.cpp",
                root / L"tests" / L"phase2_pixels.h",
                root / L"tests" / L"phase2_pixels.cpp",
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

    const std::filesystem::path evDir = pre.root / L"evidence" / L"phase2";
    const std::wstring ts = verify::timestamp();
    const std::vector<std::wstring> evidenceFiles = {
        L"phase2_desktop_verify.log",
        L"phase2_placeholder.bmp",
        L"phase2_grid_7slots_4layers.bmp",
        L"phase2_aspect_wide_tall.bmp",
        L"p2_dryrun_app.log",
        L"p2_dryrun_check_journal.txt",
    };
    std::vector<std::pair<std::wstring, std::wstring>> archived;
    if (!verify::archiveExistingEvidence(evDir, evidenceFiles, ts, archived)) {
        return verify::kExitEvidenceError;
    }

    const std::filesystem::path logPath = evDir / L"phase2_desktop_verify.log";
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
            << " StageDeck Phase 2 Desktop Verification Suite\n"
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
            runCase("P2-LiveFallbackIdle", 20.0, [&] {
                CaptureClearGuard guard{ captures };
                runLiveFallbackAndIdleTests(renderer, captures, evDir);
            });
            runCase("P2-GeometryCounterexamples", 25.0, [&] {
                CaptureClearGuard guard{ captures };
                runGeometryAndCounterexampleTests(renderer, captures, evDir);
            });
        }
    }
    runCase("P2-DryRunSafety", 20.0, [&] {
        runDryRunStripSafetyTest(evDir, pre.stageDeckExe);
    });
    const double elapsedSec = (nowMs() - t0) / 1000.0;

    if (roInit) RoUninitialize();

    {
        std::ostringstream sum;
        sum << "\n============================================================\n"
            << " Phase 2 Desktop Verification Summary (" << std::fixed << std::setprecision(1) << elapsedSec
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
