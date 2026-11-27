#include "spike_common.h"
#include "common/LayoutTokens.h"

#include <d3d11.h>
#include <dxgi1_4.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#include <wrl/client.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;
namespace wgd3d = winrt::Windows::Graphics::DirectX::Direct3D11;

namespace spike {

namespace {

wgd3d::IDirect3DDevice createWinRtD3DDevice(ID3D11Device* d3dDevice) {
    ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(d3dDevice->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) {
        return nullptr;
    }
    winrt::com_ptr<::IInspectable> inspectable;
    HRESULT hr = CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(), inspectable.put());
    if (FAILED(hr) || !inspectable) return nullptr;
    return inspectable.as<wgd3d::IDirect3DDevice>();
}

ComPtr<ID3D11Texture2D> surfaceToTexture(const wgd3d::IDirect3DSurface& surface) {
    auto access = surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    ComPtr<ID3D11Texture2D> tex;
    if (SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&tex)))) {
        return tex;
    }
    return nullptr;
}

wgc::GraphicsCaptureItem createCaptureItemForWindow(HWND hwnd, HRESULT* outHr = nullptr) {
    auto factory = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    wgc::GraphicsCaptureItem item{ nullptr };
    HRESULT hr = factory->CreateForWindow(
        hwnd,
        winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
        winrt::put_abi(item));
    if (outHr) *outHr = hr;
    return item;
}

bool detectYellowCaptureBorder(HWND hwnd, int& outYellowPixels) {
    outYellowPixels = 0;
    RECT rc{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
        GetWindowRect(hwnd, &rc);
    }
    RECT probe{ rc.left - 4, rc.top - 4, rc.right + 4, rc.bottom + 4 };
    std::vector<uint8_t> bgra;
    int w = 0, h = 0;
    if (!captureScreenRectBgra(probe, bgra, w, h) || w <= 8 || h <= 8) return false;

    auto isYellow = [](uint8_t b, uint8_t g, uint8_t r) {
        return (r > 215 && g > 175 && b < 80);
    };
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (x >= 6 && x < w - 6 && y >= 6 && y < h - 6) continue;
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
            if (isYellow(bgra[idx + 0], bgra[idx + 1], bgra[idx + 2])) {
                outYellowPixels++;
            }
        }
    }
    return outYellowPixels > 80;
}

bool readbackTextureBgra(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* src,
    std::vector<uint8_t>& outBgra,
    int& outW,
    int& outH) {
    D3D11_TEXTURE2D_DESC desc{};
    src->GetDesc(&desc);
    outW = static_cast<int>(desc.Width);
    outH = static_cast<int>(desc.Height);

    D3D11_TEXTURE2D_DESC stDesc = desc;
    stDesc.Usage = D3D11_USAGE_STAGING;
    stDesc.BindFlags = 0;
    stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stDesc.MiscFlags = 0;
    stDesc.MipLevels = 1;
    stDesc.ArraySize = 1;

    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&stDesc, nullptr, &staging))) return false;
    context->CopyResource(staging.Get(), src);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    outBgra.resize(static_cast<size_t>(outW) * outH * 4);
    for (int y = 0; y < outH; ++y) {
        std::memcpy(
            outBgra.data() + static_cast<size_t>(y) * outW * 4,
            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
            static_cast<size_t>(outW) * 4);
    }
    context->Unmap(staging.Get(), 0);
    return true;
}

void computeFrameStatsRoi(
    const std::vector<uint8_t>& firstFrame,
    const std::vector<uint8_t>& lastFrame,
    int w, int h,
    RECT roi,
    FrameMetrics& m,
    int* outRedBarX1 = nullptr,
    int* outRedBarX2 = nullptr) {
    m.width = w;
    m.height = h;
    if (lastFrame.empty() || w <= 0 || h <= 0) return;

    int x0 = std::clamp(static_cast<int>(roi.left), 0, w);
    int y0 = std::clamp(static_cast<int>(roi.top), 0, h);
    int x1 = std::clamp(static_cast<int>(roi.right), x0, w);
    int y1 = std::clamp(static_cast<int>(roi.bottom), y0, h);
    if (x1 <= x0 || y1 <= y0) return;

    const bool hasFirst = (firstFrame.size() == lastFrame.size());
    size_t total = 0;
    size_t nonBlack = 0;
    double lumaSum = 0.0;
    size_t diffCount = 0;

    double redSumX1 = 0.0, redCnt1 = 0.0;
    double redSumX2 = 0.0, redCnt2 = 0.0;

    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            size_t idx = (static_cast<size_t>(y) * w + x) * 4;
            uint8_t b = lastFrame[idx + 0];
            uint8_t g = lastFrame[idx + 1];
            uint8_t r = lastFrame[idx + 2];
            total++;
            lumaSum += 0.114 * b + 0.587 * g + 0.299 * r;
            if (r > 3 || g > 3 || b > 3) nonBlack++;
            if (r > 180 && g < 100 && b < 80) {
                redSumX2 += x;
                redCnt2 += 1.0;
            }
            if (hasFirst) {
                uint8_t fb = firstFrame[idx + 0];
                uint8_t fg = firstFrame[idx + 1];
                uint8_t fr = firstFrame[idx + 2];
                if (fr > 180 && fg < 100 && fb < 80) {
                    redSumX1 += x;
                    redCnt1 += 1.0;
                }
                int diff = std::abs(int(b) - int(fb)) + std::abs(int(g) - int(fg)) + std::abs(int(r) - int(fr));
                if (diff > 18) diffCount++;
            }
        }
    }

    m.nonBlackRatio = static_cast<double>(nonBlack) / static_cast<double>(std::max<size_t>(1, total));
    m.meanLuma = lumaSum / static_cast<double>(std::max<size_t>(1, total));
    m.temporalDiffRatio = hasFirst ? (static_cast<double>(diffCount) / static_cast<double>(std::max<size_t>(1, total))) : 0.0;
    if (outRedBarX1) *outRedBarX1 = (redCnt1 > 20.0) ? static_cast<int>(std::round(redSumX1 / redCnt1)) : -1;
    if (outRedBarX2) *outRedBarX2 = (redCnt2 > 20.0) ? static_cast<int>(std::round(redSumX2 / redCnt2)) : -1;
}

D3DMATRIX mulMat4(const D3DMATRIX& a, const D3DMATRIX& b) {
    D3DMATRIX r{};
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += a.m[i][k] * b.m[k][j];
            r.m[i][j] = sum;
        }
    }
    return r;
}

D3DMATRIX makeTranslation(float tx, float ty, float tz = 0.0f) {
    D3DMATRIX m{};
    m._11 = 1; m._22 = 1; m._33 = 1; m._44 = 1;
    m._41 = tx; m._42 = ty; m._43 = tz;
    return m;
}

D3DMATRIX makeSharedCameraTiltMatrix(float axisX, float screenMidY, float thetaRad, float dPx) {
    const float c = std::cos(thetaRad);
    const float s = std::sin(thetaRad);
    D3DMATRIX persp{};
    persp._11 = c;  persp._12 = 0; persp._13 = -s; persp._14 = s / dPx;
    persp._21 = 0;  persp._22 = 1; persp._23 = 0;  persp._24 = 0;
    persp._31 = s;  persp._32 = 0; persp._33 = c;  persp._34 = 0;
    persp._41 = 0;  persp._42 = 0; persp._43 = 0;  persp._44 = 1;
    return mulMat4(mulMat4(makeTranslation(-axisX, -screenMidY), persp), makeTranslation(axisX, screenMidY));
}

using PFN_DwmpCreateSharedThumbnailVisual = HRESULT(WINAPI*)(
    HWND hwndDestination,
    HWND hwndSource,
    DWORD dwThumbnailFlags,
    DWM_THUMBNAIL_PROPERTIES* pThumbnailProperties,
    VOID* pDCompDevice,
    VOID** ppVisual,
    PHTHUMBNAIL phThumbnailId);

HRESULT callSharedThumbGuarded(
    PFN_DwmpCreateSharedThumbnailVisual fn,
    HWND dst, HWND src, DWORD flags,
    DWM_THUMBNAIL_PROPERTIES* props,
    VOID* dcompDev, VOID** ppVis, PHTHUMBNAIL phThumb) {
    __try {
        return fn(dst, src, flags, props, dcompDev, ppVis, phThumb);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return HRESULT_FROM_WIN32(GetExceptionCode());
    }
}

void testDwmPublicThumbnail(HWND targetHwnd) {
    printf("\n--- [1A] Public DwmRegisterThumbnail Probe ---\n");
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"StageDeckDwmThumbHost";
        RegisterClassExW(&wc);
        reg = true;
    }

    HWND host = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"StageDeckDwmThumbHost", L"DwmThumbTest",
        WS_POPUP | WS_VISIBLE,
        600, 40, 400, 260,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    HTHUMBNAIL thumb = nullptr;
    HRESULT hr = DwmRegisterThumbnail(host, targetHwnd, &thumb);
    SIZE sz{};
    HRESULT hrSz = SUCCEEDED(hr) ? DwmQueryThumbnailSourceSize(thumb, &sz) : E_FAIL;
    if (SUCCEEDED(hr)) {
        DWM_THUMBNAIL_PROPERTIES p{};
        p.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_RECTDESTINATION | DWM_TNP_OPACITY;
        p.fVisible = TRUE;
        p.opacity = 255;
        p.rcDestination = RECT{ 0, 0, 347, 217 };
        HRESULT hrUpd = DwmUpdateThumbnailProperties(thumb, &p);
        Sleep(80);
        printf("  DwmRegisterThumbnail hr=0x%08X srcSizeHr=0x%08X srcSize=%ldx%ld updateHr=0x%08X\n",
            (unsigned)hr, (unsigned)hrSz, sz.cx, sz.cy, (unsigned)hrUpd);
        printf("  API capability check: DWM_THUMBNAIL_PROPERTIES only supports 2D rect/opacity/visibility (NO 3D perspective, NO rounded clip).\n");
        DwmUnregisterThumbnail(thumb);
    } else {
        printf("  DwmRegisterThumbnail failed hr=0x%08X\n", (unsigned)hr);
    }
    DestroyWindow(host);
}

struct SystemPerfSnapshot {
    double dwmCpuPct = -1.0;
    double dwmWorkingSetMb = -1.0;
    double gpuDedicatedTotalMb = -1.0;
};

struct PdhMonitor {
    PDH_HQUERY query = nullptr;
    PDH_HCOUNTER dwmCpu = nullptr;
    PDH_HCOUNTER dwmWs = nullptr;
    PDH_HCOUNTER gpuDed = nullptr;
    int numCores = 1;

    bool init() {
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        numCores = std::max(1, static_cast<int>(si.dwNumberOfProcessors));
        if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS) return false;
        PdhAddEnglishCounterW(query, L"\\Process(dwm)\\% Processor Time", 0, &dwmCpu);
        PdhAddEnglishCounterW(query, L"\\Process(dwm)\\Working Set - Private", 0, &dwmWs);
        PdhAddEnglishCounterW(query, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &gpuDed);
        PdhCollectQueryData(query);
        return true;
    }

    SystemPerfSnapshot sample() {
        SystemPerfSnapshot snap{};
        if (!query) return snap;
        if (PdhCollectQueryData(query) != ERROR_SUCCESS) return snap;

        PDH_FMT_COUNTERVALUE v{};
        if (dwmCpu && PdhGetFormattedCounterValue(dwmCpu, PDH_FMT_DOUBLE, nullptr, &v) == ERROR_SUCCESS) {
            snap.dwmCpuPct = v.doubleValue / static_cast<double>(numCores);
        }
        if (dwmWs && PdhGetFormattedCounterValue(dwmWs, PDH_FMT_DOUBLE, nullptr, &v) == ERROR_SUCCESS) {
            snap.dwmWorkingSetMb = v.doubleValue / (1024.0 * 1024.0);
        }
        if (gpuDed) {
            DWORD bufSize = 0, itemCount = 0;
            PDH_STATUS st = PdhGetFormattedCounterArrayW(gpuDed, PDH_FMT_DOUBLE, &bufSize, &itemCount, nullptr);
            if (st == PDH_MORE_DATA && bufSize > 0) {
                std::vector<uint8_t> buf(bufSize);
                auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buf.data());
                if (PdhGetFormattedCounterArrayW(gpuDed, PDH_FMT_DOUBLE, &bufSize, &itemCount, items) == ERROR_SUCCESS) {
                    double sumBytes = 0.0;
                    for (DWORD i = 0; i < itemCount; ++i) {
                        if (items[i].FmtValue.CStatus == ERROR_SUCCESS) sumBytes += items[i].FmtValue.doubleValue;
                    }
                    snap.gpuDedicatedTotalMb = sumBytes / (1024.0 * 1024.0);
                }
            }
        }
        return snap;
    }

    void close() {
        if (query) { PdhCloseQuery(query); query = nullptr; }
    }
};

// Corner measurement for [1E]. Coordinates are continuous screen coordinates (pixel i spans [i, i+1)), the same
// convention DComp and projectTiltPoint use; comparing raw pixel indices against them costs up to 1 px on right/bottom edges.
struct PerspImage {
    const uint8_t* bgra = nullptr;
    int w = 0;
    int h = 0;
    double refG = 0.0;
    double refB = 0.0;
};

struct PerspEdgeFit {
    bool ok = false;
    double a = 0.0; // top/bottom: y = a + b*x; left/right: x = a + b*y
    double b = 0.0;
    double rms = 0.0;
    int valid = 0;
    int total = 0;
    int partial = 0;
};

struct PerspQuad {
    bool ok = false;
    const char* badEdge = "interior";
    double x[4]{}; // TL, TR, BL, BR
    double y[4]{};
    int validMin = 0;
    int partial = 0;
    double rmsMax = 0.0;
};

// Returns -1 for a pixel that is not a black/lime mix, so foreign windows reject the sample instead of shifting the edge.
double perspCoverage(const PerspImage& img, int x, int y) {
    const uint8_t* p = img.bgra + (static_cast<size_t>(y) * img.w + x) * 4;
    const double g = p[1];
    if (p[2] > 40 || std::abs(p[0] - g * img.refB / img.refG) > 24.0) return -1.0;
    return std::min(1.0, g / img.refG);
}

// p0/p1: model-predicted edge end points. insidePositive: the card lies towards +y (top edge) or +x (left edge).
PerspEdgeFit fitPerspEdge(
    const PerspImage& img,
    stagedeck::layout::Point2F p0,
    stagedeck::layout::Point2F p1,
    bool horizontal,
    bool insidePositive) {
    // 14 px either side is far below the >= 80 px gap to the next card, so a neighbour can never enter the window.
    constexpr int kHalfWindow = 14;
    // Keeps the scan lines clear of the two adjacent edges that meet at the corner.
    constexpr int kCornerInset = 16;

    PerspEdgeFit fit;
    double u0 = horizontal ? p0.x : p0.y, v0 = horizontal ? p0.y : p0.x;
    double u1 = horizontal ? p1.x : p1.y, v1 = horizontal ? p1.y : p1.x;
    if (u0 > u1) {
        std::swap(u0, u1);
        std::swap(v0, v1);
    }
    const int tBegin = static_cast<int>(std::ceil(u0)) + kCornerInset;
    const int tEnd = static_cast<int>(std::floor(u1)) - kCornerInset;
    const int limU = horizontal ? img.w : img.h;
    const int limV = horizontal ? img.h : img.w;

    std::vector<double> us, vs;
    constexpr int n = 2 * kHalfWindow + 1;
    double cov[n]{};
    for (int t = tBegin; t < tEnd; ++t) {
        fit.total++;
        const double u = t + 0.5;
        const double pred = v0 + (v1 - v0) * (u - u0) / (u1 - u0);
        const int lo = static_cast<int>(std::floor(pred)) - kHalfWindow;
        const int hi = lo + 2 * kHalfWindow;
        if (lo < 0 || hi >= limV || t < 0 || t >= limU) continue;

        bool clean = true;
        for (int i = 0; i < n && clean; ++i) {
            const int v = insidePositive ? (lo + i) : (hi - i); // always ordered outside -> inside
            cov[i] = horizontal ? perspCoverage(img, t, v) : perspCoverage(img, v, t);
            if (cov[i] < 0.0 || (i > 0 && cov[i] < cov[i - 1] - 0.05)) clean = false;
        }
        // An edge is only present if the window really runs from background into card.
        if (!clean || cov[0] > 0.1 || cov[n - 1] < 0.9) continue;

        double sum = 0.0;
        for (double c : cov) {
            sum += c;
            if (c > 0.02 && c < 0.98) fit.partial++;
        }
        us.push_back(u);
        vs.push_back(insidePositive ? (hi + 1 - sum) : (lo + sum));
    }

    fit.valid = static_cast<int>(us.size());
    if (fit.valid < std::max(40, static_cast<int>(std::ceil(0.6 * fit.total)))) return fit;

    double mu = 0.0, mv = 0.0;
    for (int i = 0; i < fit.valid; ++i) {
        mu += us[i];
        mv += vs[i];
    }
    mu /= fit.valid;
    mv /= fit.valid;
    double suu = 0.0, suv = 0.0;
    for (int i = 0; i < fit.valid; ++i) {
        suu += (us[i] - mu) * (us[i] - mu);
        suv += (us[i] - mu) * (vs[i] - mv);
    }
    fit.b = suv / suu;
    fit.a = mv - fit.b * mu;
    double ss = 0.0;
    for (int i = 0; i < fit.valid; ++i) {
        const double r = vs[i] - fit.a - fit.b * us[i];
        ss += r * r;
    }
    fit.rms = std::sqrt(ss / fit.valid);
    // A hard-edged straight line quantises to 0.29 px rms; well above that it is not one straight edge.
    fit.ok = fit.rms <= 0.6;
    return fit;
}

PerspQuad measurePerspQuad(PerspImage img, const stagedeck::layout::Point2F (&expected)[4]) {
    PerspQuad q;
    const int cx = static_cast<int>((expected[0].x + expected[1].x + expected[2].x + expected[3].x) * 0.25f);
    const int cy = static_cast<int>((expected[0].y + expected[1].y + expected[2].y + expected[3].y) * 0.25f);
    if (cx < 0 || cx >= img.w || cy < 0 || cy >= img.h) return q;
    const uint8_t* c = img.bgra + (static_cast<size_t>(cy) * img.w + cx) * 4;
    if (c[1] <= 140 || c[2] >= 80) return q;
    img.refG = c[1];
    img.refB = c[0];

    const PerspEdgeFit top = fitPerspEdge(img, expected[0], expected[1], true, true);
    const PerspEdgeFit bottom = fitPerspEdge(img, expected[2], expected[3], true, false);
    const PerspEdgeFit left = fitPerspEdge(img, expected[0], expected[2], false, true);
    const PerspEdgeFit right = fitPerspEdge(img, expected[1], expected[3], false, false);
    q.badEdge = !top.ok ? "top" : !bottom.ok ? "bottom" : !left.ok ? "left" : !right.ok ? "right" : nullptr;
    if (q.badEdge) return q;

    const PerspEdgeFit* pairs[4][2] = { { &top, &left }, { &top, &right }, { &bottom, &left }, { &bottom, &right } };
    for (int i = 0; i < 4; ++i) {
        const PerspEdgeFit& hz = *pairs[i][0];
        const PerspEdgeFit& vt = *pairs[i][1];
        q.x[i] = (vt.a + vt.b * hz.a) / (1.0 - vt.b * hz.b);
        q.y[i] = hz.a + hz.b * q.x[i];
    }
    q.ok = true;
    q.validMin = std::min({ top.valid, bottom.valid, left.valid, right.valid });
    q.partial = top.partial + bottom.partial + left.partial + right.partial;
    q.rmsMax = std::max({ top.rms, bottom.rms, left.rms, right.rms });
    return q;
}

// [1E] Section 4.2 shared-camera 3D perspective on Slots 0, 1, 3, 6: strict worst corner error <= 2.0 px.
// The card rasterises without anti-aliasing, so on slanted edges the staircase is what carries the sub-pixel position;
// an exactly vertical edge is only known to +-0.5 px. Same fit offline (2026-11-22 capture): 0.28 px against the 36 deg
// model, but 8.50 px against 34 deg, 2.30 px at 35.5 deg and 4.01 px at 37 deg, so a wrong transform cannot pass.
void testSharedCameraPerspectiveGeometry(ID3D11Device* device) {
    printf("\n--- [1E] Section 4.2 Shared-Camera 3D Perspective Verification (Strict <= 2.0 px) ---\n");
    const int screenH = GetSystemMetrics(SM_CYSCREEN);
    const float dpiScale = static_cast<float>(GetDpiForSystem()) / 96.0f;
    const float cardW = std::round(stagedeck::layout::kDefaultLayout.cardMaxWidthDip() * dpiScale);
    const float cardH = std::round(stagedeck::layout::kDefaultLayout.cardMaxHeightDip * dpiScale);
    const float gap = std::round(stagedeck::layout::kDefaultLayout.cardGapDip * dpiScale);
    const float pitch = cardH + gap;
    const float listH = 7.0f * cardH + 6.0f * gap;
    const float top0 = (screenH - listH) * 0.5f;
    const float axisX = std::round(stagedeck::layout::kDefaultLayout.cardLeftDip * dpiScale);
    const float midY = screenH * 0.5f;
    const float dPx = stagedeck::layout::kDefaultLayout.perspectiveDistanceDip * dpiScale;
    const float thetaRad = stagedeck::layout::kDefaultLayout.tiltAngleDeg * 3.14159265f / 180.0f;

    const int hostW = 460;
    const int hostH = screenH;
    HWND backdrop = createSolidBackdropWindow(0, 0, hostW, hostH, RGB(0, 0, 0), true);

    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"StageDeckPerspHost";
        RegisterClassExW(&wc);
        reg = true;
    }

    HWND host = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"StageDeckPerspHost", L"PerspTest",
        WS_POPUP | WS_VISIBLE,
        0, 0, hostW, hostH,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    SetWindowPos(host, HWND_TOPMOST, 0, 0, hostW, hostH, SWP_NOACTIVATE);

    ComPtr<IDXGIDevice> dxgiDev;
    device->QueryInterface(IID_PPV_ARGS(&dxgiDev));
    ComPtr<IDCompositionDesktopDevice> dcompDesktop;
    ComPtr<IDCompositionDevice> dcompDevice;
    DCompositionCreateDevice2(dxgiDev.Get(), IID_PPV_ARGS(&dcompDesktop));
    dcompDesktop.As(&dcompDevice);

    ComPtr<IDCompositionTarget> target;
    dcompDesktop->CreateTargetForHwnd(host, TRUE, &target);
    ComPtr<IDCompositionVisual2> rootVis;
    ComPtr<IDCompositionVisual2> cameraGroupVis;
    dcompDesktop->CreateVisual(&rootVis);
    dcompDesktop->CreateVisual(&cameraGroupVis);
    target->SetRoot(rootVis.Get());

    ComPtr<IDCompositionEffectGroup> fx;
    ComPtr<IDCompositionMatrixTransform3D> m3d;
    dcompDevice->CreateEffectGroup(&fx);
    dcompDevice->CreateMatrixTransform3D(&m3d);
    D3DMATRIX sharedMat = makeSharedCameraTiltMatrix(axisX, midY, thetaRad, dPx);
    m3d->SetMatrix(sharedMat);
    fx->SetTransform3D(m3d.Get());
    cameraGroupVis->SetEffect(fx.Get());
    rootVis->AddVisual(cameraGroupVis.Get(), FALSE, nullptr);

    ComPtr<IDCompositionSurface> cardSurf;
    dcompDevice->CreateSurface(static_cast<UINT>(cardW), static_cast<UINT>(cardH),
        DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, &cardSurf);
    {
        ComPtr<ID3D11Texture2D> surfTex;
        POINT off{};
        if (SUCCEEDED(cardSurf->BeginDraw(nullptr, IID_PPV_ARGS(&surfTex), &off))) {
            ComPtr<ID3D11DeviceContext> ctx;
            device->GetImmediateContext(&ctx);
            ComPtr<ID3D11RenderTargetView> rtv;
            device->CreateRenderTargetView(surfTex.Get(), nullptr, &rtv);
            float lime[4] = { 0.0f, 0.95f, 0.25f, 1.0f };
            ctx->ClearRenderTargetView(rtv.Get(), lime);
            cardSurf->EndDraw();
        }
    }

    const int testSlots[] = { 0, 1, 3, 6 };
    std::vector<ComPtr<IDCompositionVisual2>> cardVisuals;
    for (int slot : testSlots) {
        ComPtr<IDCompositionVisual2> cv;
        dcompDesktop->CreateVisual(&cv);
        cv->SetContent(cardSurf.Get());
        cv->SetOffsetX(axisX);
        cv->SetOffsetY(top0 + pitch * slot);
        cameraGroupVis->AddVisual(cv.Get(), FALSE, nullptr);
        cardVisuals.push_back(cv);
    }

    dcompDesktop->Commit();
    DwmFlush();
    Sleep(120);

    std::vector<uint8_t> shot;
    int sw = 0, sh = 0;
    if (!captureScreenRectBgra(RECT{ 0, 0, hostW, hostH }, shot, sw, sh)) {
        printf("  Screen capture failed => UNVERIFIED (未验证)\n");
        DestroyWindow(host);
        DestroyWindow(backdrop);
        return;
    }
    saveBgraToBmp(getOutputDir() + L"\\perspective_shared_camera.bmp", sw, sh, shot.data(), sw * 4);

    auto isLime = [&](int x, int y) {
        if (x < 0 || x >= sw || y < 0 || y >= sh) return false;
        size_t idx = (static_cast<size_t>(y) * sw + x) * 4;
        return shot[idx + 1] > 140 && shot[idx + 2] < 80;
    };

    const PerspImage img{ shot.data(), sw, sh };
    static const char* const kCornerNames[4] = { "TL", "TR", "BL", "BR" };
    double worstErrPx = 0.0;
    double worstLegacyErrPx = 0.0;
    int measuredSlots = 0;
    int partialPixels = 0;
    const int totalSlots = static_cast<int>(std::size(testSlots));
    for (int slot : testSlots) {
        float slotTop = top0 + pitch * slot;
        float slotBot = slotTop + cardH;
        auto expTL = stagedeck::layout::projectTiltPoint(0.0f, slotTop, axisX, midY, thetaRad, dPx);
        auto expTR = stagedeck::layout::projectTiltPoint(cardW, slotTop, axisX, midY, thetaRad, dPx);
        auto expBL = stagedeck::layout::projectTiltPoint(0.0f, slotBot, axisX, midY, thetaRad, dPx);
        auto expBR = stagedeck::layout::projectTiltPoint(cardW, slotBot, axisX, midY, thetaRad, dPx);

        const stagedeck::layout::Point2F expected[4] = { expTL, expTR, expBL, expBR };
        const PerspQuad quad = measurePerspQuad(img, expected);
        if (!quad.ok) {
            printf("  Slot %d: UNVERIFIED (未验证): not enough clean samples on the %s edge\n", slot, quad.badEdge);
            continue;
        }

        // Legacy pixel-index method, kept only so the log shows how much of its error was measurement artefact.
        // Locate left/right edges around predicted horizontal positions at vertical midpoints (never touches adjacent slots).
        int midLY = static_cast<int>(std::round(0.5f * (expTL.y + expBL.y)));
        int midRY = static_cast<int>(std::round(0.5f * (expTR.y + expBR.y)));
        int measLeftX = -1, measRightX = -1;
        for (int x = std::max(0, static_cast<int>(expTL.x) - 12); x <= std::min(sw - 1, static_cast<int>(expTL.x) + 12); ++x) {
            if (isLime(x, midLY)) { measLeftX = x; break; }
        }
        for (int x = std::min(sw - 1, static_cast<int>(expTR.x) + 12); x >= std::max(0, static_cast<int>(expTR.x) - 12); --x) {
            if (isLime(x, midRY)) { measRightX = x; break; }
        }

        // Locate top/bottom corners strictly within +-18 px of each model-predicted corner (adjacent slots are >82 px away).
        auto findTopY = [&](int colX, float predY) {
            int y0 = std::max(0, static_cast<int>(std::round(predY)) - 18);
            int y1 = std::min(sh - 1, static_cast<int>(std::round(predY)) + 18);
            for (int y = y0; y <= y1; ++y) {
                if (isLime(colX, y)) return y;
            }
            return -1;
        };
        auto findBotY = [&](int colX, float predY) {
            int y0 = std::max(0, static_cast<int>(std::round(predY)) - 18);
            int y1 = std::min(sh - 1, static_cast<int>(std::round(predY)) + 18);
            for (int y = y1; y >= y0; --y) {
                if (isLime(colX, y)) return y;
            }
            return -1;
        };

        int lxProbe = (measLeftX >= 0) ? (measLeftX + 1) : static_cast<int>(expTL.x) + 1;
        int rxProbe = (measRightX >= 0) ? (measRightX - 1) : static_cast<int>(expTR.x) - 1;
        int measTL_y = findTopY(lxProbe, expTL.y);
        int measBL_y = findBotY(lxProbe, expBL.y);
        int measTR_y = findTopY(rxProbe, expTR.y);
        int measBR_y = findBotY(rxProbe, expBR.y);

        const int legacyX[4] = { measLeftX, measRightX, measLeftX, measRightX };
        const int legacyY[4] = { measTL_y, measTR_y, measBL_y, measBR_y };
        double slotErr = 0.0;
        double slotLegacyErr = 0.0;
        printf("  Slot %d:\n", slot);
        for (int i = 0; i < 4; ++i) {
            const double err = std::hypot(quad.x[i] - expected[i].x, quad.y[i] - expected[i].y);
            const double legacyErr = (legacyX[i] >= 0 && legacyY[i] >= 0)
                ? std::hypot(legacyX[i] - expected[i].x, legacyY[i] - expected[i].y) : 999.0;
            slotErr = std::max(slotErr, err);
            slotLegacyErr = std::max(slotLegacyErr, legacyErr);
            printf("    %s theory=(%.2f,%.2f) measured=(%.2f,%.2f) newErr=%.2fpx | legacy=(%d,%d) oldErr=%.2fpx\n",
                kCornerNames[i], expected[i].x, expected[i].y, quad.x[i], quad.y[i], err, legacyX[i], legacyY[i], legacyErr);
        }
        const double ratio = (quad.y[3] - quad.y[1]) / (quad.y[2] - quad.y[0]);
        const double theoryRatio = static_cast<double>(expBR.y - expTR.y) / (expBL.y - expTL.y);
        printf("    R/L height ratio=%.4f (theory %.4f) | maxErr new=%.2fpx old=%.2fpx | samples/edge>=%d fitRms<=%.2fpx\n",
            ratio, theoryRatio, slotErr, slotLegacyErr, quad.validMin, quad.rmsMax);
        worstErrPx = std::max(worstErrPx, slotErr);
        worstLegacyErrPx = std::max(worstLegacyErrPx, slotLegacyErr);
        partialPixels += quad.partial;
        measuredSlots++;
    }

    if (measuredSlots > 0) {
        printf("  Anti-aliased edge pixels=%d%s\n", partialPixels,
            (partialPixels == 0) ? " (hard-edged raster: exactly vertical edges resolved to +-0.50 px only)" : "");
    }
    // A slot that could not be measured must not let the rest report a clean PASS, but a measured violation is still a FAIL.
    const char* verdict = (worstErrPx > 2.0) ? "FAIL" : (measuredSlots < totalSlots) ? "UNVERIFIED (未验证)" : "PASS";
    if (measuredSlots == 0) {
        printf("  Shared-camera: 0/%d slots measured => %s\n", totalSlots, verdict);
    } else {
        printf("  Shared-camera %d/%d slots measured, worst corner error = %.2f px (old method %.2f px; strict requirement <= 2.0 px) => %s | margin <= 0.75 px: %s\n",
            measuredSlots, totalSlots, worstErrPx, worstLegacyErrPx, verdict,
            (measuredSlots == totalSlots && worstErrPx <= 0.75) ? "YES (余量充足)" : "NO");
    }

    DestroyWindow(host);
    DestroyWindow(backdrop);
}

} // namespace

// Fix 2: Separate inner rounded-rect clip visual from outer 3D perspective transform visual!
// Clipping in local pre-transform space guarantees all 4 edges AND all 4 rounded corners tilt cleanly.
SharedThumbProbeResult probeSharedThumbnailOnOpaqueBackdrop(
    ID3D11Device* device,
    HWND targetHwnd,
    int waitBetweenFramesMs,
    const std::wstring& bmpPrefix,
    bool applyTiltAndClip) {
    SharedThumbProbeResult res{};
    HMODULE dwm = GetModuleHandleW(L"dwmapi.dll");
    if (!dwm) dwm = LoadLibraryW(L"dwmapi.dll");
    auto fnCreate = reinterpret_cast<PFN_DwmpCreateSharedThumbnailVisual>(
        GetProcAddress(dwm, MAKEINTRESOURCEA(147)));
    if (!fnCreate) return res;

    // Enlarged 460x400 host so tilted bottom-right corner (~340px down) is never clipped by the host HWND!
    const int hostX = 40, hostY = 40, hostW = 460, hostH = 400;
    HWND backdrop = createSolidBackdropWindow(hostX, hostY, hostW, hostH, RGB(70, 72, 78), true);

    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"StageDeckSharedThumbHostV3";
        RegisterClassExW(&wc);
        reg = true;
    }
    HWND host = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"StageDeckSharedThumbHostV3", L"SharedThumbTestV3",
        WS_POPUP | WS_VISIBLE,
        hostX, hostY, hostW, hostH,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    SetWindowPos(host, HWND_TOPMOST, hostX, hostY, hostW, hostH, SWP_NOACTIVATE);

    ComPtr<IDXGIDevice> dxgiDev;
    device->QueryInterface(IID_PPV_ARGS(&dxgiDev));
    ComPtr<IDCompositionDesktopDevice> dcompDesktop;
    ComPtr<IDCompositionDevice> dcompDevice;
    DCompositionCreateDevice2(dxgiDev.Get(), IID_PPV_ARGS(&dcompDesktop));
    dcompDesktop.As(&dcompDevice);

    ComPtr<IDCompositionTarget> target;
    dcompDesktop->CreateTargetForHwnd(host, TRUE, &target);
    ComPtr<IDCompositionVisual2> rootVis;
    ComPtr<IDCompositionVisual2> outerTiltVis;
    dcompDesktop->CreateVisual(&rootVis);
    dcompDesktop->CreateVisual(&outerTiltVis);
    target->SetRoot(rootVis.Get());

    DWM_THUMBNAIL_PROPERTIES props{};
    props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_RECTDESTINATION | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
    props.fVisible = TRUE;
    props.fSourceClientAreaOnly = FALSE;
    props.opacity = 255;
    props.rcDestination = RECT{ 0, 0, 347, 217 };

    VOID* rawVis = nullptr;
    HTHUMBNAIL hThumb = nullptr;
    res.createHr = callSharedThumbGuarded(fnCreate, host, targetHwnd, 2, &props, dcompDevice.Get(), &rawVis, &hThumb);
    if (SUCCEEDED(res.createHr) && rawVis) {
        if (hThumb) DwmQueryThumbnailSourceSize(hThumb, &res.srcSize);
        ComPtr<IDCompositionVisual> thumbVis;
        thumbVis.Attach(reinterpret_cast<IDCompositionVisual*>(rawVis));

        const float offX = 36.0f;
        const float offY = 30.0f;
        // Inner thumbVis stays at (0,0) with local rounded-rectangle clip!
        thumbVis->SetOffsetX(0.0f);
        thumbVis->SetOffsetY(0.0f);
        // Outer wrapper visual holds the offset AND 3D perspective transform!
        outerTiltVis->SetOffsetX(offX);
        outerTiltVis->SetOffsetY(offY);

        if (applyTiltAndClip) {
            ComPtr<IDCompositionRectangleClip> rclip;
            res.clipHr = dcompDevice->CreateRectangleClip(&rclip);
            if (SUCCEEDED(res.clipHr)) {
                rclip->SetLeft(0.0f); rclip->SetTop(0.0f);
                rclip->SetRight(347.0f); rclip->SetBottom(217.0f);
                rclip->SetTopLeftRadiusX(16.0f); rclip->SetTopLeftRadiusY(16.0f);
                rclip->SetTopRightRadiusX(16.0f); rclip->SetTopRightRadiusY(16.0f);
                rclip->SetBottomLeftRadiusX(16.0f); rclip->SetBottomLeftRadiusY(16.0f);
                rclip->SetBottomRightRadiusX(16.0f); rclip->SetBottomRightRadiusY(16.0f);
                res.clipHr = thumbVis->SetClip(rclip.Get());
            }

            ComPtr<IDCompositionEffectGroup> fx;
            ComPtr<IDCompositionMatrixTransform3D> m3d;
            res.transformHr = dcompDevice->CreateEffectGroup(&fx);
            if (SUCCEEDED(res.transformHr)) res.transformHr = dcompDevice->CreateMatrixTransform3D(&m3d);
            if (SUCCEEDED(res.transformHr)) {
                const float screenMidY = GetSystemMetrics(SM_CYSCREEN) * 0.5f;
                const float localMidY = screenMidY - (hostY + offY);
                const float theta = 36.0f * 3.14159265f / 180.0f;
                D3DMATRIX mat = makeSharedCameraTiltMatrix(0.0f, localMidY, theta, 2345.0f);
                m3d->SetMatrix(mat);
                fx->SetTransform3D(m3d.Get());
                // Transform on OUTER visual so inner rounded clip is transformed cleanly in 3D!
                res.transformHr = outerTiltVis->SetEffect(fx.Get());
            }
        }

        outerTiltVis->AddVisual(thumbVis.Get(), FALSE, nullptr);
        rootVis->AddVisual(outerTiltVis.Get(), FALSE, nullptr);
        res.commitHr = dcompDesktop->Commit();
        DwmFlush();
        Sleep(120);

        RECT hostRc{ hostX, hostY, hostX + hostW, hostY + hostH };
        std::vector<uint8_t> f1, f2;
        int w1 = 0, h1 = 0, w2 = 0, h2 = 0;
        captureScreenRectBgra(hostRc, f1, w1, h1);
        Sleep(waitBetweenFramesMs);
        captureScreenRectBgra(hostRc, f2, w2, h2);

        RECT interiorRoi{ 36 + 18, 30 + 60, 36 + 250, 30 + 210 };
        FrameMetrics fm{};
        computeFrameStatsRoi(f1, f2, w2, h2, interiorRoi, fm, &res.barCenterX1, &res.barCenterX2);
        res.nonBlackRatio = fm.nonBlackRatio;
        res.meanLuma = fm.meanLuma;
        res.temporalDiffRatio = fm.temporalDiffRatio;

        if (!bmpPrefix.empty()) {
            saveBgraToBmp(getOutputDir() + L"\\" + bmpPrefix + L"_t1.bmp", w1, h1, f1.data(), w1 * 4);
            saveBgraToBmp(getOutputDir() + L"\\" + bmpPrefix + L"_t2.bmp", w2, h2, f2.data(), w2 * 4);
        }

        if (hThumb) DwmUnregisterThumbnail(hThumb);
    }

    DestroyWindow(host);
    DestroyWindow(backdrop);
    return res;
}

FrameMetrics probeWindowWgc(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    HWND hwnd,
    int durationMs,
    bool disableBorder,
    const std::wstring& saveBmpPath,
    bool* outBorderSetOk) {
    FrameMetrics m{};
    try {
        auto winrtDevice = createWinRtD3DDevice(device);
        if (!winrtDevice) {
            m.hr = E_FAIL;
            m.note = "CreateDirect3D11DeviceFromDXGIDevice failed";
            return m;
        }
        HRESULT hrItem = S_OK;
        auto item = createCaptureItemForWindow(hwnd, &hrItem);
        if (FAILED(hrItem) || !item) {
            m.hr = hrItem;
            m.note = "CreateForWindow failed";
            return m;
        }

        auto sz = item.Size();
        if (sz.Width <= 0 || sz.Height <= 0) {
            m.hr = E_INVALIDARG;
            m.note = "Item size is 0x0";
            return m;
        }

        auto pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            winrtDevice, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, sz);
        auto session = pool.CreateCaptureSession(item);

        bool borderApiOk = false;
        try {
            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired")) {
                session.IsBorderRequired(!disableBorder);
                borderApiOk = (session.IsBorderRequired() == !disableBorder);
            }
        } catch (...) { borderApiOk = false; }
        if (outBorderSetOk) *outBorderSetOk = borderApiOk;

        try {
            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled")) {
                session.IsCursorCaptureEnabled(false);
            }
        } catch (...) {}

        std::mutex mtx;
        std::vector<uint8_t> firstFrame, lastFrame;
        int fw = 0, fh = 0;
        std::atomic<int> count{ 0 };

        auto token = pool.FrameArrived([&](wgc::Direct3D11CaptureFramePool const& sender, auto const&) {
            auto frame = sender.TryGetNextFrame();
            if (!frame) return;
            auto tex = surfaceToTexture(frame.Surface());
            if (!tex) return;
            std::lock_guard<std::mutex> lock(mtx);
            int c = ++count;
            std::vector<uint8_t> buf;
            int w = 0, h = 0;
            if (readbackTextureBgra(device, context, tex.Get(), buf, w, h)) {
                fw = w; fh = h;
                if (c == 1) firstFrame = buf;
                lastFrame = std::move(buf);
            }
        });

        session.StartCapture();
        const double endT = nowMs() + durationMs;
        while (nowMs() < endT) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            Sleep(10);
        }

        pool.FrameArrived(token);
        session.Close();
        pool.Close();

        std::lock_guard<std::mutex> lock(mtx);
        m.framesReceived = count.load();
        computeFrameStatsRoi(firstFrame, lastFrame, fw, fh, RECT{ 0, 0, fw, fh }, m);
        if (!saveBmpPath.empty() && !lastFrame.empty()) {
            saveBgraToBmp(saveBmpPath, fw, fh, lastFrame.data(), fw * 4);
        }
    } catch (winrt::hresult_error const& e) {
        m.hr = e.code();
        m.note = winrt::to_string(e.message());
    }
    return m;
}

int runExperimentCapture(const SpikeOptions& opt) {
    printf("\n============================================================\n");
    printf(" EXPERIMENT 1: Capture Sources, 3D Shared Camera & 20-Win Bench\n");
    printf("============================================================\n");

    winrt::init_apartment(winrt::apartment_type::multi_threaded);

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (!createD3D11Device(&device, &context)) {
        printf("ERROR: Failed to create D3D11 hardware device.\n");
        return 1;
    }

    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIAdapter3> adapter3;
    device.As(&dxgiDev);
    dxgiDev->GetAdapter(&adapter);
    adapter.As(&adapter3);
    DXGI_ADAPTER_DESC adesc{};
    adapter->GetDesc(&adesc);
    printf("GPU: %s (DedicatedVRAM=%.0f MB)\n",
        wideToUtf8(adesc.Description).c_str(), adesc.DedicatedVideoMemory / (1024.0 * 1024.0));

    HelperProcess helper{}, occluder{}, protectedWin{};
    if (!launchHelperWindow(L"standard", 900, 260, 720, 480, L"SpikeCaptureTarget", helper)) {
        printf("ERROR: Failed to launch helper window.\n");
        return 1;
    }

    // [1A] Public DwmRegisterThumbnail
    testDwmPublicThumbnail(helper.hwnd);

    // [1B] Windows.Graphics.Capture matrix (self-launched test windows)
    printf("\n--- [1B] Windows.Graphics.Capture (WGC) Matrix ---\n");
    printf("  GraphicsCaptureSession::IsSupported = %s\n",
        wgc::GraphicsCaptureSession::IsSupported() ? "TRUE" : "FALSE");

    {
        bool borderSetOk = false;
        int yellowPx = 0;
        bool hasYellow = false;
        try {
            auto winrtDev = createWinRtD3DDevice(device.Get());
            auto item = createCaptureItemForWindow(helper.hwnd);
            if (item && item.Size().Width > 0) {
                auto pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
                    winrtDev, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, item.Size());
                auto sess = pool.CreateCaptureSession(item);
                try { sess.IsBorderRequired(false); borderSetOk = !sess.IsBorderRequired(); } catch (...) {}
                sess.StartCapture();
                Sleep(250);
                hasYellow = detectYellowCaptureBorder(helper.hwnd, yellowPx);
                sess.Close();
                pool.Close();
            }
        } catch (...) {}

        auto m = probeWindowWgc(device.Get(), context.Get(), helper.hwnd, 500, true,
            getOutputDir() + L"\\wgc_normal.bmp");
        printf("  [Normal visible] frames=%d size=%dx%d nonBlack=%.3f temporalDiff=%.4f borderSetFalse=%s yellowBorder=%s(%dpx)\n",
            m.framesReceived, m.width, m.height, m.nonBlackRatio, m.temporalDiffRatio,
            borderSetOk ? "TRUE" : "FALSE", hasYellow ? "YES" : "NO", yellowPx);
    }

    if (launchHelperWindow(L"standard", 850, 220, 820, 560, L"SpikeOccluder", occluder)) {
        SetWindowPos(occluder.hwnd, HWND_TOPMOST, 850, 220, 820, 560, SWP_NOACTIVATE);
        Sleep(100);
        auto m = probeWindowWgc(device.Get(), context.Get(), helper.hwnd, 500, true);
        printf("  [Occluded]       frames=%d size=%dx%d nonBlack=%.3f temporalDiff=%.4f\n",
            m.framesReceived, m.width, m.height, m.nonBlackRatio, m.temporalDiffRatio);
        occluder.close();
    }

    {
        RECT orig{};
        GetWindowRect(helper.hwnd, &orig);
        SetWindowPos(helper.hwnd, nullptr, 5000, 260, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
        Sleep(120);
        auto m = probeWindowWgc(device.Get(), context.Get(), helper.hwnd, 500, true);
        printf("  [Off-screen +5000] frames=%d size=%dx%d nonBlack=%.3f temporalDiff=%.4f\n",
            m.framesReceived, m.width, m.height, m.nonBlackRatio, m.temporalDiffRatio);
        SetWindowPos(helper.hwnd, nullptr, orig.left, orig.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }

    {
        ShowWindow(helper.hwnd, SW_SHOWMINNOACTIVE);
        Sleep(700);
        auto m = probeWindowWgc(device.Get(), context.Get(), helper.hwnd, 500, true);
        printf("  [Minimized 700ms] frames=%d size=%dx%d nonBlack=%.3f temporalDiff=%.4f hr=0x%08X\n",
            m.framesReceived, m.width, m.height, m.nonBlackRatio, m.temporalDiffRatio, (unsigned)m.hr);
        ShowWindow(helper.hwnd, SW_RESTORE);
        Sleep(200);
    }

    if (launchHelperWindow(L"protected", 920, 280, 600, 400, L"SpikeProtected", protectedWin)) {
        auto m = probeWindowWgc(device.Get(), context.Get(), protectedWin.hwnd, 400, true);
        printf("  [Protected WDA]  frames=%d size=%dx%d nonBlack=%.3f meanLuma=%.1f\n",
            m.framesReceived, m.width, m.height, m.nonBlackRatio, m.meanLuma);
        protectedWin.close();
    }

    // Explicit opt-in real desktop windows ONLY (privacy-safe: NO titles, NO screenshots by default!)
    auto reportExplicitReal = [&](const char* tag, HWND hw, int durationMs) {
        if (!opt.allowRealWindows || !hw) {
            printf("  [%s] 未验证 (需启用 --real-windows 并显式传入对应 --*-hwnd)\n", tag);
            return;
        }
        if (!IsWindow(hw)) {
            printf("  [%s] 未验证 (指定 HWND 无效)\n", tag);
            return;
        }
        auto m = probeWindowWgc(device.Get(), context.Get(), hw, durationMs, true, L"");
        const char* status = (m.framesReceived >= 2 && m.temporalDiffRatio > 0.0002)
            ? "LIVE_UPDATING"
            : (m.framesReceived >= 1 ? "STATIC_FRAME_ONLY (实时更新未验证)" : "NO_FRAME");
        printf("  [%s] %s | frames=%d size=%dx%d nonBlack=%.3f temporalDiff=%.4f hr=0x%08X => %s\n",
            tag, describeWindowSafe(hw).c_str(),
            m.framesReceived, m.width, m.height, m.nonBlackRatio, m.temporalDiffRatio, (unsigned)m.hr, status);
    };
    reportExplicitReal("Real UWP", opt.uwpHwnd, 1200);
    reportExplicitReal("Real Chromium", opt.chromiumHwnd, 800);
    reportExplicitReal("Real Elevated", opt.elevatedHwnd, 600);
    if (opt.allowRealWindows && opt.targetHwnd) {
        reportExplicitReal("Real Target", opt.targetHwnd, 800);
    }

    // [1C] SharedThumbnailVisual (inner clip + outer 3D transform on opaque backdrop)
    printf("\n--- [1C] SharedThumbnailVisual (Inner Rounded Clip + Outer 3D Tilt on Opaque Backdrop) ---\n");
    {
        uint32_t tk0 = getHelperTick(helper.hwnd);
        auto rNorm = probeSharedThumbnailOnOpaqueBackdrop(device.Get(), helper.hwnd, 280, L"shared_normal", true);
        uint32_t tk1 = getHelperTick(helper.hwnd);
        printf("  [Normal]    createHr=0x%08X clipHr=0x%08X 3dHr=0x%08X src=%ldx%ld\n",
            (unsigned)rNorm.createHr, (unsigned)rNorm.clipHr, (unsigned)rNorm.transformHr,
            rNorm.srcSize.cx, rNorm.srcSize.cy);
        printf("              helperTick=%u->%u | ROI nonBlack=%.3f temporalDiff=%.4f redBarX=%d->%d (moved=%s)\n",
            tk0, tk1, rNorm.nonBlackRatio, rNorm.temporalDiffRatio,
            rNorm.barCenterX1, rNorm.barCenterX2,
            (rNorm.barCenterX1 >= 0 && rNorm.barCenterX2 >= 0 && rNorm.barCenterX1 != rNorm.barCenterX2) ? "YES" : "NO");

        RECT orig{};
        GetWindowRect(helper.hwnd, &orig);
        SetWindowPos(helper.hwnd, nullptr, 5840, 260, 0, 0,
            SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
        Sleep(200);
        uint32_t tkOff0 = getHelperTick(helper.hwnd);
        auto rOff = probeSharedThumbnailOnOpaqueBackdrop(device.Get(), helper.hwnd, 320, L"shared_offscreen", true);
        uint32_t tkOff1 = getHelperTick(helper.hwnd);
        printf("  [Off-screen] helperTick=%u->%u | ROI nonBlack=%.3f temporalDiff=%.4f redBarX=%d->%d (moved=%s)\n",
            tkOff0, tkOff1, rOff.nonBlackRatio, rOff.temporalDiffRatio,
            rOff.barCenterX1, rOff.barCenterX2,
            (rOff.barCenterX1 >= 0 && rOff.barCenterX2 >= 0 && rOff.barCenterX1 != rOff.barCenterX2) ? "YES" : "NO");

        SetWindowPos(helper.hwnd, nullptr, orig.left, orig.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        Sleep(100);
        ShowWindow(helper.hwnd, SW_SHOWMINNOACTIVE);
        Sleep(700);
        uint32_t tkMin0 = getHelperTick(helper.hwnd);
        auto rMin = probeSharedThumbnailOnOpaqueBackdrop(device.Get(), helper.hwnd, 320, L"shared_minimized", true);
        uint32_t tkMin1 = getHelperTick(helper.hwnd);
        printf("  [Minimized 700ms] helperTick=%u->%u | ROI nonBlack=%.3f temporalDiff=%.4f redBarX=%d->%d (moved=%s)\n",
            tkMin0, tkMin1, rMin.nonBlackRatio, rMin.temporalDiffRatio,
            rMin.barCenterX1, rMin.barCenterX2,
            (rMin.barCenterX1 >= 0 && rMin.barCenterX2 >= 0 && rMin.barCenterX1 != rMin.barCenterX2) ? "YES" : "NO");

        ShowWindow(helper.hwnd, SW_RESTORE);
        SetWindowPos(helper.hwnd, nullptr, orig.left, orig.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }

    // [1E] Section 4.2 Shared-Camera 3D Perspective Verification (strict <= 2.0 px)
    testSharedCameraPerspectiveGeometry(device.Get());

    // [1D] 20-Window WGC Benchmark (+ 7-Card <=30fps Steady State)
    printf("\n--- [1D] 20-Window WGC Benchmark (+ 7-Card <=30fps Steady State) ---\n");
    PdhMonitor pdh{};
    pdh.init();
    Sleep(400);
    auto perfIdle = pdh.sample();
    printf("  [Baseline before 20-win] dwm.exe CPU=%.2f%% WS=%.1f MB | System GPU Dedicated=%.1f MB\n",
        perfIdle.dwmCpuPct, perfIdle.dwmWorkingSetMb, perfIdle.gpuDedicatedTotalMb);

    std::vector<HelperProcess> poolWins(20);
    int launched = 0;
    for (int i = 0; i < 20; ++i) {
        int gx = 100 + (i % 5) * 320;
        int gy = 100 + (i / 5) * 220;
        if (launchHelperWindow(L"standard", gx, gy, 640, 420, L"BenchWin_" + std::to_wstring(i), poolWins[i])) {
            launched++;
        }
    }
    Sleep(300);
    auto perfWindowsOnly = pdh.sample();
    DXGI_QUERY_VIDEO_MEMORY_INFO vramBefore{};
    if (adapter3) adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vramBefore);
    printf("  Launched %d/20 helper windows (640x420) | Pre-capture dwm CPU=%.2f%% WS=%.1f MB | SysVRAM=%.1f MB | ProcLocalVRAM=%.1f MB\n",
        launched, perfWindowsOnly.dwmCpuPct, perfWindowsOnly.dwmWorkingSetMb,
        perfWindowsOnly.gpuDedicatedTotalMb, vramBefore.CurrentUsage / (1024.0 * 1024.0));

    struct ActiveCap {
        wgc::Direct3D11CaptureFramePool pool{ nullptr };
        wgc::GraphicsCaptureSession session{ nullptr };
        winrt::event_token token{};
        ComPtr<ID3D11Texture2D> cachedTex;
        ComPtr<ID3D11ShaderResourceView> cachedSrv;
        std::atomic<int> frames{ 0 };
        std::atomic<int> copiedFrames{ 0 };
        double lastCopyMs = 0.0;
        double minIntervalMs = 0.0;
    };

    auto runBench = [&](int count, double throttleMs, const char* label) {
        auto winrtDev = createWinRtD3DDevice(device.Get());
        std::vector<std::unique_ptr<ActiveCap>> caps;
        std::vector<uint32_t> ticksStart(count, 0);

        for (int i = 0; i < count; ++i) {
            if (!poolWins[i].hwnd) continue;
            ticksStart[i] = getHelperTick(poolWins[i].hwnd);
            try {
                auto item = createCaptureItemForWindow(poolWins[i].hwnd);
                if (!item || item.Size().Width <= 0) continue;
                auto sz = item.Size();
                auto c = std::make_unique<ActiveCap>();
                c->minIntervalMs = throttleMs;

                D3D11_TEXTURE2D_DESC td{};
                td.Width = static_cast<UINT>(sz.Width);
                td.Height = static_cast<UINT>(sz.Height);
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                if (SUCCEEDED(device->CreateTexture2D(&td, nullptr, &c->cachedTex))) {
                    device->CreateShaderResourceView(c->cachedTex.Get(), nullptr, &c->cachedSrv);
                }

                c->pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
                    winrtDev, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, sz);
                c->session = c->pool.CreateCaptureSession(item);
                try { c->session.IsBorderRequired(false); } catch (...) {}
                try { c->session.IsCursorCaptureEnabled(false); } catch (...) {}

                ActiveCap* raw = c.get();
                ID3D11DeviceContext* rawCtx = context.Get();
                c->token = c->pool.FrameArrived([raw, rawCtx](wgc::Direct3D11CaptureFramePool const& s, auto const&) {
                    auto f = s.TryGetNextFrame();
                    if (!f) return;
                    raw->frames.fetch_add(1, std::memory_order_relaxed);
                    double now = nowMs();
                    if (raw->minIntervalMs <= 0.0 || (now - raw->lastCopyMs) >= raw->minIntervalMs) {
                        raw->lastCopyMs = now;
                        auto tex = surfaceToTexture(f.Surface());
                        if (tex && raw->cachedTex) {
                            rawCtx->CopyResource(raw->cachedTex.Get(), tex.Get());
                            raw->copiedFrames.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                });
                c->session.StartCapture();
                caps.push_back(std::move(c));
            } catch (...) {}
        }

        pdh.sample();
        FILETIME ct0{}, et0{}, kt0{}, ut0{}, ct1{}, et1{}, kt1{}, ut1{};
        GetProcessTimes(GetCurrentProcess(), &ct0, &et0, &kt0, &ut0);
        double t0 = nowMs();
        Sleep(3000);
        double elapsedMs = nowMs() - t0;
        GetProcessTimes(GetCurrentProcess(), &ct1, &et1, &kt1, &ut1);

        auto perfDuring = pdh.sample();
        DXGI_QUERY_VIDEO_MEMORY_INFO vramNow{};
        if (adapter3) adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vramNow);
        PROCESS_MEMORY_COUNTERS_EX pmcNow{};
        GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmcNow), sizeof(pmcNow));

        uint64_t totalHelperTicks = 0;
        for (int i = 0; i < count; ++i) {
            if (poolWins[i].hwnd) totalHelperTicks += (getHelperTick(poolWins[i].hwnd) - ticksStart[i]);
        }

        auto ftToMs = [](FILETIME ft) {
            ULARGE_INTEGER u{}; u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime;
            return static_cast<double>(u.QuadPart) / 10000.0;
        };
        SYSTEM_INFO si{}; GetSystemInfo(&si);
        double cpuMs = (ftToMs(kt1) - ftToMs(kt0)) + (ftToMs(ut1) - ftToMs(ut0));
        double cpuPct = (cpuMs / elapsedMs) * 100.0 / si.dwNumberOfProcessors;

        int totalFrames = 0, totalCopied = 0;
        for (auto& c : caps) {
            totalFrames += c->frames.load();
            totalCopied += c->copiedFrames.load();
            c->pool.FrameArrived(c->token);
            c->session.Close();
            c->pool.Close();
        }
        caps.clear();

        double avgWgcFps = (static_cast<double>(totalFrames) / count) / (elapsedMs / 1000.0);
        double avgCopiedFps = (static_cast<double>(totalCopied) / count) / (elapsedMs / 1000.0);
        double avgHelperFps = (static_cast<double>(totalHelperTicks) / count) / (elapsedMs / 1000.0);
        double procVramDeltaMb = (static_cast<double>(vramNow.CurrentUsage) - static_cast<double>(vramBefore.CurrentUsage)) / (1024.0 * 1024.0);
        double sysVramDeltaMb = perfDuring.gpuDedicatedTotalMb - perfWindowsOnly.gpuDedicatedTotalMb;

        printf("  [%s] (%.0fms): helperPaint=%.1f fps/win | WGC arrived=%.1f fps/win | GPU copied=%.1f fps/win\n",
            label, elapsedMs, avgHelperFps, avgWgcFps, avgCopiedFps);
        printf("    Self CPU=%.2f%% (%.1fms) | Self WS=%.1f MB | Self LocalVRAM=%.1f MB (delta %+.1f MB)\n",
            cpuPct, cpuMs, pmcNow.WorkingSetSize / (1024.0 * 1024.0),
            vramNow.CurrentUsage / (1024.0 * 1024.0), procVramDeltaMb);
        printf("    dwm.exe CPU=%.2f%% (delta %+.2f%%) | dwm.exe WS=%.1f MB (delta %+.1f MB) | SysGPU VRAM=%.1f MB (delta %+.1f MB)\n",
            perfDuring.dwmCpuPct, perfDuring.dwmCpuPct - perfWindowsOnly.dwmCpuPct,
            perfDuring.dwmWorkingSetMb, perfDuring.dwmWorkingSetMb - perfWindowsOnly.dwmWorkingSetMb,
            perfDuring.gpuDedicatedTotalMb, sysVramDeltaMb);
    };

    runBench(20, 0.0, "20-Win Unthrottled");
    runBench(7, 33.3, "7-Card <=30fps Steady");

    pdh.close();
    for (auto& w : poolWins) w.close();
    helper.close();
    return 0;
}

// No winrt::init_apartment here: [1E] uses no WinRT, and other rechecks in the same process set up the apartment themselves.
int runRecheckPerspective() {
    printf("\n============================================================\n");
    printf(" RECHECK: Shared-Camera 3D Perspective Geometry\n");
    printf("============================================================\n");

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (!createD3D11Device(&device, &context)) {
        printf("ERROR: Failed to create D3D11 hardware device.\n");
        return 1;
    }
    testSharedCameraPerspectiveGeometry(device.Get());
    return 0;
}

} // namespace spike
