#include "spike_common.h"
#include "common/LayoutTokens.h"
#include "common/MotionTokens.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <dcomp.h>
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
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;
namespace wgd3d = winrt::Windows::Graphics::DirectX::Direct3D11;

namespace spike {

namespace {

// Fix 3: Analytical separable 2D Gaussian box shadow (erf-based) matching Windows 11 DWM drop shadow!
// - Two layers (key + ambient) because DWM's falloff is tight at the edge yet has a long tail; one Gaussian cannot fit both.
// - Matches Active and Inactive Win11 shadow profiles to MAE <= 3 (out of 255) across outer 20px ring.
// - At T1 (when real window is underlaid beneath overlay), uShadowAlpha is switched to 0.0 so the
//   real window's own DWM shadow shows cleanly with ZERO double shadow and ZERO T1 luma dip!
const char* kShaderSrc = R"(
cbuffer QuadCB : register(b0) {
    float2 uWinSizePx;
    float2 uPadPx;
    float  uRadiusPx;
    float  uOpacity;
    float  uShadowAlpha;
    float  uShadowSigmaPx;
    float  uShadowOffsetY;
    float  uShadowInsetX;
    float  uShadowInsetY;
    float  uShadow2Alpha;
    float  uShadow2SigmaPx;
    float  uShadow2OffsetY;
    float  uShadow2InsetX;
    float  uShadow2InsetY;
};

struct VSIn {
    float2 posNdc  : POSITION;
    float2 localPx : TEXCOORD0;
};

struct VSOut {
    float4 pos     : SV_POSITION;
    float2 localPx : TEXCOORD0;
};

VSOut VSMain(VSIn input) {
    VSOut o;
    o.pos = float4(input.posNdc, 0.0, 1.0);
    o.localPx = input.localPx;
    return o;
}

Texture2D gTex : register(t0);
SamplerState gSamp : register(s0);

float roundedBoxSdf(float2 p, float2 halfSize, float r) {
    float2 q = abs(p) - halfSize + float2(r, r);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

// Abramowitz & Stegun 7.1.26 erf approximation (max error < 1.5e-7).
float erfApprox(float x) {
    float s = sign(x);
    float a = abs(x);
    float t = 1.0 / (1.0 + 0.3275911 * a);
    float y = 1.0 - (((((1.061405429 * t - 1.453152027) * t) + 1.421413741) * t - 0.284496736) * t + 0.254829592) * t * exp(-a * a);
    return s * y;
}

float gaussianBoxShadow(float2 p, float2 halfBox, float sigma) {
    float inv = 1.0 / (1.41421356 * max(sigma, 1.0));
    float gx = 0.5 * (erfApprox((halfBox.x - p.x) * inv) + erfApprox((halfBox.x + p.x) * inv));
    float gy = 0.5 * (erfApprox((halfBox.y - p.y) * inv) + erfApprox((halfBox.y + p.y) * inv));
    return saturate(gx * gy);
}

float shadowLayer(float2 p, float2 halfWin, float alpha, float sigma, float offsetY, float2 inset) {
    float2 shadowHalf = max(halfWin - inset, float2(4.0, 4.0));
    return gaussianBoxShadow(p - float2(0.0, offsetY), shadowHalf, sigma) * alpha;
}

float4 PSMain(VSOut input) : SV_TARGET {
    float2 halfWin = uWinSizePx * 0.5;
    float2 p = input.localPx - halfWin;
    float d = roundedBoxSdf(p, halfWin, uRadiusPx);

    // Analytical 2D Gaussian drop shadow (zero outer shadow when both layer alphas are 0 at T1!).
    float shadow = 0.0;
    if (uShadowAlpha > 0.0001 || uShadow2Alpha > 0.0001) {
        float s1 = shadowLayer(p, halfWin, uShadowAlpha, uShadowSigmaPx, uShadowOffsetY, float2(uShadowInsetX, uShadowInsetY));
        float s2 = shadowLayer(p, halfWin, uShadow2Alpha, uShadow2SigmaPx, uShadow2OffsetY, float2(uShadow2InsetX, uShadow2InsetY));
        shadow = 1.0 - (1.0 - s1) * (1.0 - s2);
        // Fade only in the outermost 6px of the pad so the 20px probe ring is 100% undistorted.
        float fadeX = saturate((min(input.localPx.x + uPadPx.x, (uWinSizePx.x + uPadPx.x) - input.localPx.x)) / 6.0);
        float fadeY = saturate((min(input.localPx.y + uPadPx.y, (uWinSizePx.y + uPadPx.y) - input.localPx.y)) / 6.0);
        shadow *= fadeX * fadeY * uOpacity;
    }
    float4 shadowPremul = float4(0.0, 0.0, 0.0, shadow);

    // Window texture inside [0, uWinSizePx], preserving native WGC tex.a!
    float2 uv = input.localPx / uWinSizePx;
    float insideBounds = step(0.0, uv.x) * step(uv.x, 1.0) * step(0.0, uv.y) * step(uv.y, 1.0);
    float4 tex = gTex.Sample(gSamp, saturate(uv));
    float sdfMask = 1.0 - smoothstep(-0.75, 0.75, d);
    float winAlpha = saturate(sdfMask * tex.a * insideBounds * uOpacity);
    float3 winRgb = (tex.a > 0.001) ? min(tex.rgb / tex.a, 1.0) : float3(0.0, 0.0, 0.0);
    float4 winPremul = float4(winRgb * winAlpha, winAlpha);

    return winPremul + shadowPremul * (1.0 - winPremul.a);
}
)";

struct Vertex {
    float x, y;
    float lx, ly;
};

struct alignas(16) QuadCB {
    float winSizePx[2];
    float padPx[2];
    float radiusPx;
    float opacity;
    float shadowAlpha;
    float shadowSigmaPx;
    float shadowOffsetY;
    float shadowInsetX;
    float shadowInsetY;
    float shadow2Alpha;
    float shadow2SigmaPx;
    float shadow2OffsetY;
    float shadow2InsetX;
    float shadow2InsetY;
};
static_assert(sizeof(QuadCB) == 64, "QuadCB must match the HLSL cbuffer packing");

struct ShadowLayer {
    float alpha;
    float sigma150;
    float offsetY150;
    float insetX150;
    float insetY150;
};

struct ShadowPreset {
    ShadowLayer key;
    ShadowLayer ambient;
};

// Calibrated from measured Windows 11 DWM drop shadows at 150% DPI (scaled proportionally by dpiScale/1.5).
// Card ambient alpha is 0 but its geometry stays near the landing presets' so the layer fades in without a visible size jump.
constexpr ShadowPreset kCardFlightShadow   { { 0.160f, 12.0f,  4.0f,  4.0f,  4.0f }, { 0.000f, 9.0f, 9.0f,  0.0f,   0.0f } };
constexpr ShadowPreset kWin11ActiveShadow  { { 0.281f, 45.0f, 36.0f,  7.4f,  0.6f }, { 0.085f, 9.6f, 9.5f, -4.7f, -12.0f } };
constexpr ShadowPreset kWin11InactiveShadow{ { 0.140f, 40.0f, 36.0f,  9.3f, 10.5f }, { 0.111f, 8.5f, 9.3f, -2.0f,  -8.2f } };

// Another experiment in the same process may already have put this thread in an apartment; init_apartment throws on a mode clash.
bool ensureApartment() {
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (winrt::hresult_error const& e) {
        if (e.code() != RPC_E_CHANGED_MODE) {
            printf("ERROR: init_apartment failed hr=0x%08X\n", static_cast<unsigned>(e.code().value));
            return false;
        }
    }
    return true;
}

// RAII so the foreground thread's input queue is released on every exit path.
class ScopedThreadInputAttach {
public:
    explicit ScopedThreadInputAttach(HWND foreground) {
        // Sharing input with a hung thread could block our own activation calls.
        if (!foreground || IsHungAppWindow(foreground)) return;
        self_ = GetCurrentThreadId();
        other_ = GetWindowThreadProcessId(foreground, nullptr);
        if (other_ != 0 && other_ != self_) attached_ = AttachThreadInput(self_, other_, TRUE) != FALSE;
    }
    ~ScopedThreadInputAttach() {
        if (attached_) AttachThreadInput(self_, other_, FALSE);
    }
    ScopedThreadInputAttach(const ScopedThreadInputAttach&) = delete;
    ScopedThreadInputAttach& operator=(const ScopedThreadInputAttach&) = delete;

private:
    DWORD self_ = 0;
    DWORD other_ = 0;
    bool attached_ = false;
};

// Best effort only: Windows may refuse, so callers must re-check GetForegroundWindow() instead of trusting this.
void requestForeground(HWND hwnd) {
    if (!hwnd || GetForegroundWindow() == hwnd) return;
    // When one of our own helpers is in front, let it pass the foreground on: Windows always permits that direction.
    wchar_t cls[64]{};
    const HWND fg = GetForegroundWindow();
    if (fg && GetClassNameW(fg, cls, 64) && wcscmp(cls, L"StageDeckSpikeHelper") == 0) {
        DWORD_PTR ignored = 0;
        SendMessageTimeoutW(fg, kHelperMsgGiveForeground, reinterpret_cast<WPARAM>(hwnd), 0, SMTO_ABORTIFHUNG, 500, &ignored);
    }
    if (GetForegroundWindow() != hwnd) {
        ScopedThreadInputAttach attach(GetForegroundWindow());
        SetForegroundWindow(hwnd);
    }
    // Activating another process's window completes asynchronously.
    const double deadline = nowMs() + 400.0;
    while (GetForegroundWindow() != hwnd && nowMs() < deadline) Sleep(10);
}

enum class HandoffVerdict { Error, Unverified, Pass, Fail };

struct HandoffResult {
    const char* label = "";
    HandoffVerdict verdict = HandoffVerdict::Error;
    std::string note;
    bool measured = false;
    bool fgBefore = false;
    bool fgAtT2 = false;
    double ringMae = 0.0;
    double ringMaxDiff = 0.0;
    int edgeJumpPx = 0;
    double lumaT1MinusT0 = 0.0;
};

std::string verdictText(const HandoffResult& r) {
    switch (r.verdict) {
    case HandoffVerdict::Pass: return "PASS";
    case HandoffVerdict::Fail: return "FAIL";
    case HandoffVerdict::Unverified: return "未验证（" + r.note + "）";
    default: return "ERROR";
    }
}

bool captureSingleFrameToTexture(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    HWND hwnd,
    ComPtr<ID3D11Texture2D>& outTex,
    int& outW,
    int& outH) {
    ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) return false;
    winrt::com_ptr<::IInspectable> insp;
    if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(), insp.put()))) return false;
    auto winrtDev = insp.as<wgd3d::IDirect3DDevice>();

    auto factory = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    wgc::GraphicsCaptureItem item{ nullptr };
    HRESULT hr = factory->CreateForWindow(
        hwnd,
        winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
        winrt::put_abi(item));
    if (FAILED(hr) || !item) return false;

    auto sz = item.Size();
    if (sz.Width <= 0 || sz.Height <= 0) return false;
    auto pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
        winrtDev, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, sz);
    auto sess = pool.CreateCaptureSession(item);
    try { sess.IsBorderRequired(false); } catch (...) {}
    try { sess.IsCursorCaptureEnabled(false); } catch (...) {}

    HANDLE gotFrame = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    auto tok = pool.FrameArrived([&](wgc::Direct3D11CaptureFramePool const& s, auto const&) {
        auto frame = s.TryGetNextFrame();
        if (!frame) return;
        auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        ComPtr<ID3D11Texture2D> src;
        if (SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&src)))) {
            D3D11_TEXTURE2D_DESC d{};
            src->GetDesc(&d);
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            d.CPUAccessFlags = 0;
            d.MiscFlags = 0;
            if (SUCCEEDED(device->CreateTexture2D(&d, nullptr, &outTex))) {
                context->CopyResource(outTex.Get(), src.Get());
                outW = static_cast<int>(d.Width);
                outH = static_cast<int>(d.Height);
                SetEvent(gotFrame);
            }
        }
    });
    sess.StartCapture();
    WaitForSingleObject(gotFrame, 1500);
    pool.FrameArrived(tok);
    sess.Close();
    pool.Close();
    CloseHandle(gotFrame);
    return outTex != nullptr;
}

struct ImageMetrics {
    double meanLuma = 0.0;
    int limeLeft = -1;
    int limeTop = -1;
    int limeRight = -1;
    int limeBottom = -1;
};

ImageMetrics analyzeHandoffImage(const std::vector<uint8_t>& bgra, int w, int h) {
    ImageMetrics im{};
    double sum = 0.0;
    int minX = w, minY = h, maxX = -1, maxY = -1;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t idx = (static_cast<size_t>(y) * w + x) * 4;
            uint8_t b = bgra[idx + 0];
            uint8_t g = bgra[idx + 1];
            uint8_t r = bgra[idx + 2];
            sum += 0.114 * b + 0.587 * g + 0.299 * r;
            if (g > 170 && r < 80 && b < 110) {
                minX = std::min(minX, x);
                minY = std::min(minY, y);
                maxX = std::max(maxX, x);
                maxY = std::max(maxY, y);
            }
        }
    }
    im.meanLuma = sum / static_cast<double>(std::max(1, w * h));
    if (maxX >= minX) {
        im.limeLeft = minX;
        im.limeTop = minY;
        im.limeRight = maxX;
        im.limeBottom = maxY;
    }
    return im;
}

double computeMeanAbsDiffRect(
    const std::vector<uint8_t>& a,
    const std::vector<uint8_t>& b,
    int w, int h, RECT r,
    double* outMaxChannelDiff = nullptr) {
    int x0 = std::clamp(static_cast<int>(r.left), 0, w);
    int y0 = std::clamp(static_cast<int>(r.top), 0, h);
    int x1 = std::clamp(static_cast<int>(r.right), x0, w);
    int y1 = std::clamp(static_cast<int>(r.bottom), y0, h);
    double sum = 0.0;
    double maxD = 0.0;
    size_t cnt = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            size_t i = (static_cast<size_t>(y) * w + x) * 4;
            int db = std::abs(int(a[i + 0]) - int(b[i + 0]));
            int dg = std::abs(int(a[i + 1]) - int(b[i + 1]));
            int dr = std::abs(int(a[i + 2]) - int(b[i + 2]));
            sum += (db + dg + dr) / 3.0;
            maxD = std::max(maxD, static_cast<double>(std::max({ db, dg, dr })));
            cnt++;
        }
    }
    if (outMaxChannelDiff) *outMaxChannelDiff = maxD;
    return cnt > 0 ? (sum / static_cast<double>(cnt)) : 0.0;
}

void computeCornerAndRingDiffs(
    const std::vector<uint8_t>& a,
    const std::vector<uint8_t>& b,
    int w, int h,
    RECT winInProbe,
    double& outCornersMae,
    double& outCornersMaxDiff,
    double& outOuterRingMae,
    double& outOuterRingMaxDiff,
    double& outOuterRingLumaDiff) {
    const int cs = 24;
    RECT corners[4] = {
        { winInProbe.left, winInProbe.top, winInProbe.left + cs, winInProbe.top + cs },
        { winInProbe.right - cs, winInProbe.top, winInProbe.right, winInProbe.top + cs },
        { winInProbe.left, winInProbe.bottom - cs, winInProbe.left + cs, winInProbe.bottom },
        { winInProbe.right - cs, winInProbe.bottom - cs, winInProbe.right, winInProbe.bottom },
    };
    double cSum = 0.0, cMax = 0.0;
    for (int k = 0; k < 4; ++k) {
        double m = 0.0;
        cSum += computeMeanAbsDiffRect(a, b, w, h, corners[k], &m);
        cMax = std::max(cMax, m);
    }
    outCornersMae = cSum / 4.0;
    outCornersMaxDiff = cMax;

    double ringSum = 0.0, ringMax = 0.0;
    double lumaA = 0.0, lumaB = 0.0;
    size_t ringCnt = 0;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            bool inside = (x >= winInProbe.left && x < winInProbe.right && y >= winInProbe.top && y < winInProbe.bottom);
            if (inside) continue;
            size_t i = (static_cast<size_t>(y) * w + x) * 4;
            int db = std::abs(int(a[i + 0]) - int(b[i + 0]));
            int dg = std::abs(int(a[i + 1]) - int(b[i + 1]));
            int dr = std::abs(int(a[i + 2]) - int(b[i + 2]));
            ringSum += (db + dg + dr) / 3.0;
            ringMax = std::max(ringMax, static_cast<double>(std::max({ db, dg, dr })));
            lumaA += 0.114 * a[i + 0] + 0.587 * a[i + 1] + 0.299 * a[i + 2];
            lumaB += 0.114 * b[i + 0] + 0.587 * b[i + 1] + 0.299 * b[i + 2];
            ringCnt++;
        }
    }
    outOuterRingMae = ringCnt > 0 ? (ringSum / static_cast<double>(ringCnt)) : 0.0;
    outOuterRingMaxDiff = ringMax;
    outOuterRingLumaDiff = ringCnt > 0 ? std::fabs((lumaB - lumaA) / static_cast<double>(ringCnt)) : 0.0;
}

HandoffResult runHandoffCase(const char* label, const std::wstring& mode, const std::wstring& fileTag, bool activateOnLand) {
    printf("\n--- [4] Handoff Case: %s (requestedActive=%s) ---\n", label, activateOnLand ? "YES" : "NO");
    HandoffResult result{};
    result.label = label;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (!createD3D11Device(&device, &context)) {
        printf("ERROR: Failed to create D3D11 device.\n");
        return result;
    }

    const int screenW = GetSystemMetrics(SM_CXSCREEN);
    const int screenH = GetSystemMetrics(SM_CYSCREEN);
    const float dpiScale = static_cast<float>(GetDpiForSystem()) / 96.0f;
    const float shadowScale = dpiScale / 1.5f;

    const int targetX = std::min(1200, screenW - 860);
    const int targetY = std::min(400, screenH - 600);
    const int targetW = 800;
    const int targetH = 550;

    // Neutral light-gray backdrop isolates shadow and edges cleanly.
    HWND backdrop = createSolidBackdropWindow(targetX - 100, targetY - 100, targetW + 200, targetH + 200, RGB(210, 212, 216), false);

    // Off-area focus keeper window used for INACTIVE case so helper deterministically renders inactive DWM shadow!
    HelperProcess focusKeeper{};
    if (!activateOnLand) {
        launchHelperWindow(L"standard", 60, 60, 260, 180, L"SpikeFocusKeeper", focusKeeper);
    }

    HelperProcess helper{};
    if (!launchHelperWindow(mode, targetX, targetY, targetW, targetH, L"SpikeHandoffWin", helper)) {
        printf("ERROR: Failed to launch helper window.\n");
        focusKeeper.close();
        DestroyWindow(backdrop);
        return result;
    }

    // Set exact initial activation state matching what will land at T2 so captured WGC titlebar matches T2!
    SetWindowPos(backdrop, helper.hwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (activateOnLand) {
        requestForeground(helper.hwnd);
        SetWindowPos(helper.hwnd, HWND_TOP, targetX, targetY, targetW, targetH, SWP_SHOWWINDOW);
    } else {
        SetWindowPos(helper.hwnd, HWND_TOP, targetX, targetY, targetW, targetH, SWP_SHOWWINDOW | SWP_NOACTIVATE);
        requestForeground(focusKeeper.hwnd);
    }
    DwmFlush();
    Sleep(120);

    RECT origRect{};
    GetWindowRect(helper.hwnd, &origRect);
    RECT extRect{};
    if (FAILED(DwmGetWindowAttribute(helper.hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &extRect, sizeof(extRect)))) {
        extRect = origRect;
    }

    // The activation request may have been refused, so the shadow preset has to follow the real state, not the parameter.
    result.fgBefore = (GetForegroundWindow() == helper.hwnd);

    ComPtr<ID3D11Texture2D> winTex;
    int texW = 0, texH = 0;
    if (!captureSingleFrameToTexture(device.Get(), context.Get(), helper.hwnd, winTex, texW, texH)) {
        printf("ERROR: Failed to capture WGC texture.\n");
        helper.close(); focusKeeper.close(); DestroyWindow(backdrop); return result;
    }
    printf("  Captured WGC texture: %dx%d | origRect=(%ld,%ld,%ld,%ld) extBounds=(%ld,%ld,%ld,%ld)\n",
        texW, texH,
        origRect.left, origRect.top, origRect.right, origRect.bottom,
        extRect.left, extRect.top, extRect.right, extRect.bottom);

    int offX = GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) + 2000;
    SetWindowPos(helper.hwnd, nullptr, offX, targetY, 0, 0,
        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
    DwmFlush();

    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"StageDeckHandoffOverlayV3";
        RegisterClassExW(&wc);
        reg = true;
    }

    HWND overlay = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"StageDeckHandoffOverlayV3", L"StageDeckOverlay",
        WS_POPUP | WS_VISIBLE,
        0, 0, screenW, screenH,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);

    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    device.As(&dxgiDev);
    dxgiDev->GetAdapter(&adapter);
    adapter->GetParent(IID_PPV_ARGS(&factory));

    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = static_cast<UINT>(screenW);
    scd.Height = static_cast<UINT>(screenH);
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

    ComPtr<IDXGISwapChain1> swapChain;
    factory->CreateSwapChainForComposition(device.Get(), &scd, nullptr, &swapChain);

    ComPtr<IDCompositionDesktopDevice> dcompDev;
    ComPtr<IDCompositionTarget> dcompTarget;
    ComPtr<IDCompositionVisual2> rootVisual;
    DCompositionCreateDevice2(dxgiDev.Get(), IID_PPV_ARGS(&dcompDev));
    dcompDev->CreateTargetForHwnd(overlay, TRUE, &dcompTarget);
    dcompDev->CreateVisual(&rootVisual);
    rootVisual->SetContent(swapChain.Get());
    dcompTarget->SetRoot(rootVisual.Get());
    dcompDev->Commit();

    ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    if (FAILED(D3DCompile(kShaderSrc, std::strlen(kShaderSrc), nullptr, nullptr, nullptr,
            "VSMain", "vs_5_0", 0, 0, &vsBlob, &errBlob)) ||
        FAILED(D3DCompile(kShaderSrc, std::strlen(kShaderSrc), nullptr, nullptr, nullptr,
            "PSMain", "ps_5_0", 0, 0, &psBlob, &errBlob))) {
        printf("ERROR: Shader compile: %s\n", errBlob ? (const char*)errBlob->GetBufferPointer() : "");
        DestroyWindow(overlay); helper.close(); focusKeeper.close(); DestroyWindow(backdrop); return result;
    }

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs);
    device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps);

    D3D11_INPUT_ELEMENT_DESC layoutDesc[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    ComPtr<ID3D11InputLayout> inputLayout;
    device->CreateInputLayout(layoutDesc, 2, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &inputLayout);

    ComPtr<ID3D11ShaderResourceView> srv;
    device->CreateShaderResourceView(winTex.Get(), nullptr, &srv);

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_ANISOTROPIC;
    sampDesc.MaxAnisotropy = 8;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    ComPtr<ID3D11SamplerState> sampler;
    device->CreateSamplerState(&sampDesc, &sampler);

    D3D11_BUFFER_DESC vbDesc{ sizeof(Vertex) * 4, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
    ComPtr<ID3D11Buffer> vb;
    device->CreateBuffer(&vbDesc, nullptr, &vb);

    D3D11_BUFFER_DESC cbDesc{ sizeof(QuadCB), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
    ComPtr<ID3D11Buffer> cb;
    device->CreateBuffer(&cbDesc, nullptr, &cb);

    const float win11CornerPx = 8.0f * dpiScale;
    // Offset 36 + ~2.7 sigma(45) at 150% DPI: a smaller quad clips the soft tail into a visible edge outside the 20px probe ring.
    const float shadowPadPx = 160.0f * shadowScale;
    const ShadowPreset targetShadow = result.fgBefore ? kWin11ActiveShadow : kWin11InactiveShadow;

    auto lerp = [](float a, float b, float t) { return a + (b - a) * t; };
    auto lerpLayerToPx = [&](const ShadowLayer& a, const ShadowLayer& b, float t) {
        return ShadowLayer{
            lerp(a.alpha, b.alpha, t),
            lerp(a.sigma150, b.sigma150, t) * shadowScale,
            lerp(a.offsetY150, b.offsetY150, t) * shadowScale,
            lerp(a.insetX150, b.insetX150, t) * shadowScale,
            lerp(a.insetY150, b.insetY150, t) * shadowScale };
    };

    auto renderFrame = [&](float left, float top, float width, float height, float tilt, float radiusPx,
                           float shadowProgress, bool suppressShadowForT1, bool clearOnly) {
        ComPtr<ID3D11Texture2D> backBuf;
        swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuf));
        ComPtr<ID3D11RenderTargetView> rtv;
        device->CreateRenderTargetView(backBuf.Get(), nullptr, &rtv);

        float clearColor[4] = { 0, 0, 0, 0 };
        context->ClearRenderTargetView(rtv.Get(), clearColor);

        if (!clearOnly) {
            D3D11_VIEWPORT vp{ 0, 0, static_cast<float>(screenW), static_cast<float>(screenH), 0, 1 };
            context->RSSetViewports(1, &vp);
            context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);

            const float pad = suppressShadowForT1 ? 0.0f : shadowPadPx;
            const float angleRad = (36.0f * tilt) * 3.14159265f / 180.0f;
            const float dPx = 2345.0f;
            const float midY = screenH * 0.5f;
            auto proj = [&](float s, float y) -> stagedeck::layout::Point2F {
                if (tilt <= 1e-4f) return { left + s, y };
                return stagedeck::layout::projectTiltPoint(s, y, left, midY, angleRad, dPx);
            };
            auto pTL = proj(-pad, top - pad);
            auto pTR = proj(width + pad, top - pad);
            auto pBL = proj(-pad, top + height + pad);
            auto pBR = proj(width + pad, top + height + pad);

            auto toNdcX = [&](float x) { return (x / screenW) * 2.0f - 1.0f; };
            auto toNdcY = [&](float y) { return 1.0f - (y / screenH) * 2.0f; };

            Vertex verts[4] = {
                { toNdcX(pTL.x), toNdcY(pTL.y), -pad,        -pad },
                { toNdcX(pTR.x), toNdcY(pTR.y), width + pad, -pad },
                { toNdcX(pBL.x), toNdcY(pBL.y), -pad,        height + pad },
                { toNdcX(pBR.x), toNdcY(pBR.y), width + pad, height + pad },
            };
            D3D11_MAPPED_SUBRESOURCE mv{};
            context->Map(vb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mv);
            std::memcpy(mv.pData, verts, sizeof(verts));
            context->Unmap(vb.Get(), 0);

            QuadCB qcb{};
            qcb.winSizePx[0] = width;
            qcb.winSizePx[1] = height;
            qcb.padPx[0] = pad;
            qcb.padPx[1] = pad;
            qcb.radiusPx = radiusPx;
            qcb.opacity = 1.0f;
            if (suppressShadowForT1) {
                // T1 interior-only cover: let the underlaid real window's own DWM shadow show cleanly (zero double shadow!).
                qcb.shadowAlpha = 0.0f;
                qcb.shadowSigmaPx = 1.0f;
                qcb.shadow2Alpha = 0.0f;
                qcb.shadow2SigmaPx = 1.0f;
            } else {
                const ShadowLayer key = lerpLayerToPx(kCardFlightShadow.key, targetShadow.key, shadowProgress);
                const ShadowLayer ambient = lerpLayerToPx(kCardFlightShadow.ambient, targetShadow.ambient, shadowProgress);
                qcb.shadowAlpha    = key.alpha;
                qcb.shadowSigmaPx  = key.sigma150;
                qcb.shadowOffsetY  = key.offsetY150;
                qcb.shadowInsetX   = key.insetX150;
                qcb.shadowInsetY   = key.insetY150;
                qcb.shadow2Alpha   = ambient.alpha;
                qcb.shadow2SigmaPx = ambient.sigma150;
                qcb.shadow2OffsetY = ambient.offsetY150;
                qcb.shadow2InsetX  = ambient.insetX150;
                qcb.shadow2InsetY  = ambient.insetY150;
            }

            D3D11_MAPPED_SUBRESOURCE mc{};
            context->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mc);
            std::memcpy(mc.pData, &qcb, sizeof(qcb));
            context->Unmap(cb.Get(), 0);

            UINT stride = sizeof(Vertex), offset = 0;
            context->IASetInputLayout(inputLayout.Get());
            context->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &offset);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            context->VSSetShader(vs.Get(), nullptr, 0);
            context->PSSetShader(ps.Get(), nullptr, 0);
            context->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
            context->PSSetShaderResources(0, 1, srv.GetAddressOf());
            context->PSSetSamplers(0, 1, sampler.GetAddressOf());
            context->Draw(4, 0);
        }

        swapChain->Present(1, 0);
    };

    const float startL = 36.0f, startT = 50.5f, startW = 347.0f, startH = 217.0f;
    const float endL = static_cast<float>(extRect.left);
    const float endT = static_cast<float>(extRect.top);
    const float endW = static_cast<float>(extRect.right - extRect.left);
    const float endH = static_cast<float>(extRect.bottom - extRect.top);

    const double animStart = nowMs();
    int renderedFrames = 0;
    while (true) {
        double elapsed = nowMs() - animStart;
        float t = static_cast<float>(std::clamp(elapsed / 430.0, 0.0, 1.0));
        float p = stagedeck::motion::kDefaultMotion.launch.sample(t);
        float curL = lerp(startL, endL, p);
        float curT = lerp(startT, endT, p);
        float curW = lerp(startW, endW, p);
        float curH = lerp(startH, endH, p);
        float curTilt = 1.0f - p;
        float curRad = lerp(16.0f, win11CornerPx, p);
        // Smoothly ramp shadow into exact Win11 system shadow during the final landing half of flight!
        float shadowRamp = std::clamp((p - 0.5f) * 2.0f, 0.0f, 1.0f);
        renderFrame(curL, curT, curW, curH, curTilt, curRad, shadowRamp, false, false);
        renderedFrames++;
        if (t >= 1.0f) break;
    }

    // T0: Landed frame with matched Win11 Gaussian shadow, real window still off-screen.
    renderFrame(endL, endT, endW, endH, 0.0f, win11CornerPx, 1.0f, false, false);
    DwmFlush();

    const int ringPad = 20;
    RECT probeRc{ extRect.left - ringPad, extRect.top - ringPad, extRect.right + ringPad, extRect.bottom + ringPad };
    RECT winInProbe{ ringPad, ringPad, ringPad + (extRect.right - extRect.left), ringPad + (extRect.bottom - extRect.top) };
    std::vector<uint8_t> imgT0, imgT1, imgT2, imgT3;
    int pw = 0, ph = 0;

    bool probesOk = captureScreenRectBgra(probeRc, imgT0, pw, ph);
    // Evidence only (never judged): the 20px ring cannot show how the shadow behaves further out.
    const int widePad = 90;
    const RECT wideRc{ extRect.left - widePad, extRect.top - widePad, extRect.right + widePad, extRect.bottom + widePad };
    std::vector<uint8_t> wideT0, wideT2;
    int ww = 0, wh = 0;
    const bool wideT0Ok = captureScreenRectBgra(wideRc, wideT0, ww, wh);

    // T1: Restore real window underneath topmost overlay AND switch overlay to interior-only cover (no double shadow!).
    SetWindowPos(helper.hwnd, HWND_TOP, origRect.left, origRect.top,
        origRect.right - origRect.left, origRect.bottom - origRect.top,
        SWP_SHOWWINDOW | (activateOnLand ? 0 : SWP_NOACTIVATE));
    if (activateOnLand) {
        SetForegroundWindow(helper.hwnd);
    } else if (focusKeeper.hwnd) {
        SetForegroundWindow(focusKeeper.hwnd);
    }
    SetWindowPos(backdrop, helper.hwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(overlay, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    renderFrame(endL, endT, endW, endH, 0.0f, win11CornerPx, 1.0f, /*suppressShadowForT1=*/true, false);
    DwmFlush();
    DwmFlush();

    probesOk = captureScreenRectBgra(probeRc, imgT1, pw, ph) && probesOk;

    // T2: Drop overlay cleanly in a single Commit + DwmFlush.
    renderFrame(0, 0, 0, 0, 0, 0, 0, false, true);
    rootVisual->SetContent(nullptr);
    dcompDev->Commit();
    DwmFlush();

    // Sampled on both sides of the T2 grab: a focus change in between leaves the shadow state of that image unknown.
    const bool fgBeforeT2Grab = (GetForegroundWindow() == helper.hwnd);
    probesOk = captureScreenRectBgra(probeRc, imgT2, pw, ph) && probesOk;
    const bool fgAfterT2Grab = (GetForegroundWindow() == helper.hwnd);
    result.fgAtT2 = fgAfterT2Grab;
    const bool wideT2Ok = captureScreenRectBgra(wideRc, wideT2, ww, wh);
    DwmFlush();
    probesOk = captureScreenRectBgra(probeRc, imgT3, pw, ph) && probesOk;

    printf("  requestedActive=%s fgBefore=%s fgAtT2=%s%s\n",
        activateOnLand ? "YES" : "NO", result.fgBefore ? "YES" : "NO", result.fgAtT2 ? "YES" : "NO",
        (fgBeforeT2Grab != fgAfterT2Grab) ? " (changed during T2 grab)" : "");

    const size_t probeBytes = static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4;
    if (!probesOk || probeBytes == 0 || imgT0.size() < probeBytes || imgT1.size() < probeBytes ||
        imgT2.size() < probeBytes || imgT3.size() < probeBytes) {
        printf("ERROR: Screen probe capture failed.\n");
        DestroyWindow(overlay); helper.close(); focusKeeper.close(); DestroyWindow(backdrop);
        return result;
    }

    if (wideT0Ok && wideT2Ok && wideT0.size() == wideT2.size()) {
        saveBgraToBmp(getOutputDir() + L"\\handoff_" + fileTag + L"_wide_t0.bmp", ww, wh, wideT0.data(), ww * 4);
        saveBgraToBmp(getOutputDir() + L"\\handoff_" + fileTag + L"_wide_t2.bmp", ww, wh, wideT2.data(), ww * 4);
    }

    auto m0 = analyzeHandoffImage(imgT0, pw, ph);
    auto m1 = analyzeHandoffImage(imgT1, pw, ph);
    auto m2 = analyzeHandoffImage(imgT2, pw, ph);
    auto m3 = analyzeHandoffImage(imgT3, pw, ph);

    int jumpL = std::abs(m2.limeLeft - m0.limeLeft);
    int jumpT = std::abs(m2.limeTop - m0.limeTop);
    int jumpR = std::abs(m2.limeRight - m0.limeRight);
    int jumpB = std::abs(m2.limeBottom - m0.limeBottom);
    int maxJumpPx = std::max({ jumpL, jumpT, jumpR, jumpB });

    double cornersMae = 0.0, cornersMax = 0.0, ringMae = 0.0, ringMax = 0.0, ringLumaDiff = 0.0;
    computeCornerAndRingDiffs(imgT0, imgT2, pw, ph, winInProbe, cornersMae, cornersMax, ringMae, ringMax, ringLumaDiff);

    double ringMaeT1T2 = 0.0, ringMaxT1T2 = 0.0, ringLumaT1T2 = 0.0, c1 = 0.0, cm1 = 0.0;
    computeCornerAndRingDiffs(imgT1, imgT2, pw, ph, winInProbe, c1, cm1, ringMaeT1T2, ringMaxT1T2, ringLumaT1T2);

    result.measured = true;
    result.ringMae = ringMae;
    result.ringMaxDiff = ringMax;
    result.edgeJumpPx = maxJumpPx;
    result.lumaT1MinusT0 = m1.meanLuma - m0.meanLuma;

    // With mismatched states the MAE only measures active-vs-inactive shadow, so it must not become a PASS or FAIL.
    if (fgBeforeT2Grab != fgAfterT2Grab) {
        result.note = "T2 截图期间前台状态变化";
    } else if (result.fgBefore != result.fgAtT2) {
        result.note = std::string("前台状态不一致：捕获前") + (result.fgBefore ? "活动" : "非活动") +
            "，T2 " + (result.fgAtT2 ? "活动" : "非活动");
    } else if (activateOnLand != result.fgAtT2) {
        result.note = activateOnLand ? "请求活动但未拿到焦点" : "请求非活动但窗口仍是前台";
    } else if (m0.limeRight < 0 || m2.limeRight < 0) {
        result.note = "T0/T2 未检测到窗口边缘，跳位无法测量";
    }
    const bool verified = result.note.empty();
    const bool ringOk = ringMae <= 3.0;
    result.verdict = !verified ? HandoffVerdict::Unverified
        : (ringOk && maxJumpPx <= 1) ? HandoffVerdict::Pass : HandoffVerdict::Fail;

    std::wstring outDir = getOutputDir();
    saveBgraToBmp(outDir + L"\\handoff_" + fileTag + L"_t0_overlay.bmp", pw, ph, imgT0.data(), pw * 4);
    saveBgraToBmp(outDir + L"\\handoff_" + fileTag + L"_t1_underlaid.bmp", pw, ph, imgT1.data(), pw * 4);
    saveBgraToBmp(outDir + L"\\handoff_" + fileTag + L"_t2_real.bmp", pw, ph, imgT2.data(), pw * 4);

    printf("  430ms launch rendered %d frames.\n", renderedFrames);
    printf("  Luma: T0=%.2f  T1=%.2f (T1-T0=%+.2f)  T2=%.2f  T3=%.2f\n",
        m0.meanLuma, m1.meanLuma, m1.meanLuma - m0.meanLuma, m2.meanLuma, m3.meanLuma);
    printf("  Edge jump (T0->T2): dL=%d dT=%d dR=%d dB=%d => MAX JUMP = %d px (req <= 1 px)\n",
        jumpL, jumpT, jumpR, jumpB, maxJumpPx);
    printf("  4-Corners (24x24x4) T0->T2: MAE=%.2f maxDiff=%.1f\n", cornersMae, cornersMax);
    printf("  Outer 20px ring T0->T2: MAE=%.2f (req <= 3.0 => %s) maxDiff=%.1f lumaDiff=%.2f\n",
        ringMae, !verified ? "未验证" : (ringOk ? "PASS" : "FAIL"), ringMax, ringLumaDiff);
    printf("  Outer 20px ring T1->T2: MAE=%.2f maxDiff=%.1f lumaDiff=%.2f (verifies zero T1 double-shadow)\n",
        ringMaeT1T2, ringMaxT1T2, ringLumaT1T2);
    printf("  Result: %s\n", verdictText(result).c_str());

    DestroyWindow(overlay);
    helper.close();
    focusKeeper.close();
    DestroyWindow(backdrop);
    return result;
}

std::vector<HandoffResult> runAllHandoffCases() {
    std::vector<HandoffResult> results;
    results.push_back(runHandoffCase("Standard Win32 (ACTIVE)", L"standard", L"std_active", true));
    results.push_back(runHandoffCase("Standard Win32 (INACTIVE)", L"standard", L"std_inactive", false));
    results.push_back(runHandoffCase("Custom NC Frameless (ACTIVE)", L"custom_nc", L"custom_nc_active", true));
    results.push_back(runHandoffCase("Custom NC Frameless (INACTIVE)", L"custom_nc", L"custom_nc_inactive", false));
    return results;
}

void printHandoffSummary(const std::vector<HandoffResult>& results) {
    printf("\n--- Handoff 汇总 ---\n");
    printf("用例 | 真实激活状态 | 外圈 MAE | maxDiff | 边缘跳位(px) | T1-T0 亮度差 | 结论\n");
    for (const auto& r : results) {
        if (!r.measured) {
            printf("%s | - | - | - | - | - | %s\n", r.label, verdictText(r).c_str());
            continue;
        }
        const char* state = r.fgBefore != r.fgAtT2 ? (r.fgBefore ? "活动->非活动" : "非活动->活动")
            : (r.fgAtT2 ? "活动" : "非活动");
        printf("%s | %s | %.2f | %.1f | %d | %+.2f | %s\n",
            r.label, state, r.ringMae, r.ringMaxDiff, r.edgeJumpPx, r.lumaT1MinusT0, verdictText(r).c_str());
    }
}

} // namespace

int runExperimentHandoff(const SpikeOptions&) {
    printf("\n============================================================\n");
    printf(" EXPERIMENT 4: D3D11 + DirectComposition Same-Frame Handoff (Rev 4)\n");
    printf("============================================================\n");
    if (!ensureApartment()) return 1;
    int rc = 0;
    for (const auto& r : runAllHandoffCases()) {
        if (r.verdict == HandoffVerdict::Error) rc = 1;
    }
    return rc;
}

int runRecheckHandoff(const SpikeOptions&) {
    printf("\n============================================================\n");
    printf(" RECHECK: Same-Frame Handoff (standard/custom_nc x active/inactive)\n");
    printf("============================================================\n");
    if (!ensureApartment()) return 1;
    const std::vector<HandoffResult> results = runAllHandoffCases();
    printHandoffSummary(results);
    int rc = 0;
    for (const auto& r : results) {
        if (r.verdict == HandoffVerdict::Fail || r.verdict == HandoffVerdict::Error) rc |= 1;
        // Own bit: an unverified case must read as neither success nor measured failure.
        if (r.verdict == HandoffVerdict::Unverified) rc |= 2;
    }
    return rc;
}

} // namespace spike
