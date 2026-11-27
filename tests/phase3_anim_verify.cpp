#include "common/LayoutTokens.h"
#include "common/MotionTokens.h"
#include "common/Utf8.h"
#include "phase3_anim_analysis.h"
#include "phase3_anim_measure.h"
#include "phase3_pixels.h"
#include "phase3_video_writer.h"
#include "verify_common.h"

#include <windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <psapi.h>
#include <roapi.h>
#include <shellscalingapi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace stagedeck;
using namespace stagedeck::animtest;
using Microsoft::WRL::ComPtr;

namespace capture = winrt::Windows::Graphics::Capture;
namespace directx = winrt::Windows::Graphics::DirectX;
namespace direct3d = winrt::Windows::Graphics::DirectX::Direct3D11;

// Must match StageDeckApp.h STAGEDECK_TEST_HOOKS messages
constexpr UINT kMsgTestStripPointer   = WM_APP + 22;
constexpr UINT kMsgTestStripWheel     = WM_APP + 23;
constexpr UINT kMsgTestStripReveal    = WM_APP + 24;
constexpr UINT kMsgTestStripResetPerf = WM_APP + 25;
constexpr UINT kMsgTestStripQuery     = WM_APP + 26;

constexpr wchar_t kAnimHelperClass[] = L"SDAnimHelperWnd";

int g_pass = 0;
int g_fail = 0;
int g_unverified = 0;
std::ofstream g_logFile;
std::mutex g_logMutex;
verify::HarnessRuntime g_runtime;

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

void record(const char* name, Verdict v, const std::string& detail = {}) {
    if (v == Verdict::Pass) ++g_pass;
    else if (v == Verdict::Fail) ++g_fail;
    else ++g_unverified;
    std::ostringstream oss;
    oss << "[" << verdictStr(v) << "] " << name;
    if (!detail.empty()) oss << " " << detail;
    logLine(oss.str());
}

void recordBool(const char* name, bool ok, const std::string& detail = {}) {
    record(name, ok ? Verdict::Pass : Verdict::Fail, detail);
}

// ===========================================================================================================
// Helper window child process (--anim-helper): 9 solid self-owned windows on right half of screen
// ===========================================================================================================
namespace helper {

struct HelperWindow {
    HWND hwnd = nullptr;
    HICON icon = nullptr;
    COLORREF color = RGB(0, 0, 0);
};

std::vector<HelperWindow> g_windows;

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    auto* hw = reinterpret_cast<HelperWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT && hw) {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        HBRUSH br = CreateSolidBrush(hw->color);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        FillRect(dc, &rc, br);
        DeleteObject(br);
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_CLOSE) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

HICON makeSolidIcon(uint32_t rgbHex) {
    constexpr int side = 128;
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

int run() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kAnimHelperClass;
    if (!RegisterClassExW(&wc)) return 3;

    constexpr std::array<uint32_t, 9> kColors{
        0x49A6D9, 0xB96BD3, 0x4AC192, 0xD28648, 0x768FEB, 0xD86678, 0x8CBF55, 0xE8D828, 0x227038
    };
    g_windows.resize(kColors.size());
    for (size_t i = 0; i < kColors.size(); ++i) {
        auto& w = g_windows[i];
        const uint32_t c = kColors[i];
        w.color = RGB((c >> 16) & 255, (c >> 8) & 255, c & 255);
        const int col = static_cast<int>(i % 3);
        const int row = static_cast<int>(i / 3);
        const int x = 1660 + col * 710;
        const int y = 60 + row * 460;
        w.hwnd = CreateWindowExW(
            WS_EX_APPWINDOW | WS_EX_NOACTIVATE,
            kAnimHelperClass,
            L"SDAnimSolid",
            WS_POPUP,
            x, y, 694, 434,
            nullptr, nullptr, wc.hInstance, &w);
        if (!w.hwnd) return 4;
        const DWM_WINDOW_CORNER_PREFERENCE pref = DWMWCP_DONOTROUND;
        DwmSetWindowAttribute(w.hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref));
        // Give each helper window its own unique icon color matching its fill color so
        // every slot stays uniquely identifiable even when rendered as a placeholder card.
        w.icon = makeSolidIcon(c);
        if (w.icon) {
            SendMessageW(w.hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(w.icon));
            SendMessageW(w.hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(w.icon));
        }
        ShowWindow(w.hwnd, SW_SHOWNOACTIVATE);
        UpdateWindow(w.hwnd);
    }
    SetPropW(g_windows.back().hwnd, L"SDAnimHelperReady", reinterpret_cast<HANDLE>(1));

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    for (auto& w : g_windows) {
        if (w.hwnd) DestroyWindow(w.hwnd);
        if (w.icon) DestroyIcon(w.icon);
    }
    g_windows.clear();
    return 0;
}

} // namespace helper

// ===========================================================================================================
// Captured per-frame measurements (from tests/phase3_anim_measure.h; no controller internals read)
// ===========================================================================================================
struct CapturedSample {
    double timestampMs = 0.0; // From WGC Direct3D11CaptureFrame::SystemRelativeTime()
    uint8_t maxShadowAlpha = 0;
    double rightX1080 = -27.734;
    double width466 = 0.0;
    double slot3TopY = -1000.0;
    bool slot3Found = false;
};

// ===========================================================================================================
// External WGC Recorder on StageDeckStripOverlay (with optional async MP4 writer)
// ===========================================================================================================
class OverlayWgcRecorder {
public:
    ~OverlayWgcRecorder() { stop(); }

    bool start(HWND targetHwnd, const std::filesystem::path& mp4Path, std::string& outErr) {
        stop();
        if (!targetHwnd || !IsWindow(targetHwnd)) {
            outErr = "invalid overlay HWND";
            return false;
        }

        constexpr D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0 };
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 1, D3D11_SDK_VERSION,
            &device_, nullptr, &context_);
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 1, D3D11_SDK_VERSION,
                &device_, nullptr, &context_);
        }
        if (FAILED(hr) || !device_) {
            outErr = "D3D11CreateDevice failed";
            return false;
        }

        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(device_.As(&mt))) mt->SetMultithreadProtected(TRUE);

        ComPtr<IDXGIDevice> dxgi;
        if (FAILED(device_.As(&dxgi))) { outErr = "Query IDXGIDevice failed"; return false; }
        winrt::com_ptr<IInspectable> insp;
        if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), insp.put()))) {
            outErr = "CreateDirect3D11DeviceFromDXGIDevice failed";
            return false;
        }
        rtDevice_ = insp.as<direct3d::IDirect3DDevice>();

        try {
            auto factory = winrt::get_activation_factory<capture::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
            capture::GraphicsCaptureItem item{ nullptr };
            winrt::check_hresult(factory->CreateForWindow(targetHwnd,
                winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(), winrt::put_abi(item)));
            itemSize_ = item.Size();
            if (itemSize_.Width <= 0 || itemSize_.Height <= 0) {
                outErr = "GraphicsCaptureItem empty size";
                return false;
            }

            pool_ = capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
                rtDevice_, directx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 4, itemSize_);
            session_ = pool_.CreateCaptureSession(item);
            try { session_.IsCursorCaptureEnabled(false); } catch (...) {}
            try { session_.IsBorderRequired(false); } catch (...) {}
            try { session_.MinUpdateInterval(std::chrono::microseconds(0)); } catch (...) {}
            try { session_.DirtyRegionMode(capture::GraphicsCaptureDirtyRegionMode::ReportOnly); } catch (...) {}

            if (!mp4Path.empty()) {
                mp4Path_ = mp4Path;
                const uint32_t encW = (static_cast<uint32_t>(itemSize_.Width) + 1u) & ~1u;
                const uint32_t encH = (static_cast<uint32_t>(itemSize_.Height) + 1u) & ~1u;
                std::string mp4Err;
                if (mp4Writer_.open(mp4Path_, encW, encH, 160, mp4Err)) {
                    mp4Ready_ = true;
                    mp4EncW_ = encW;
                    mp4EncH_ = encH;
                    mp4Stop_ = false;
                    mp4Thread_ = std::thread([this]() { encoderLoop(); });
                } else {
                    mp4OpenError_ = mp4Err;
                }
            }

            stopped_ = false;
            token_ = pool_.FrameArrived([this](const auto& sender, const auto&) { onFrameArrived(sender); });
            subscribed_ = true;
            session_.StartCapture();
            return true;
        } catch (const winrt::hresult_error& e) {
            outErr = "WGC start failed hr=" + std::to_string(static_cast<long>(e.code()));
            stop();
            return false;
        } catch (...) {
            outErr = "WGC start threw exception";
            stop();
            return false;
        }
    }

    void stop() noexcept {
        {
            std::lock_guard<std::mutex> lk(capMutex_);
            stopped_ = true;
        }
        try { if (pool_ && subscribed_) pool_.FrameArrived(token_); } catch (...) {}
        subscribed_ = false;
        try { if (session_) session_.Close(); } catch (...) {}
        try { if (pool_) pool_.Close(); } catch (...) {}
        session_ = nullptr;
        pool_ = nullptr;

        if (mp4Thread_.joinable()) {
            {
                std::lock_guard<std::mutex> lk(mp4Mutex_);
                mp4Stop_ = true;
            }
            mp4Cv_.notify_all();
            mp4Thread_.join();
        }
        if (mp4Ready_) {
            mp4Writer_.finalize();
            mp4Ready_ = false;
        }
        staging_.Reset();
        context_.Reset();
        device_.Reset();
        rtDevice_ = nullptr;
    }

    void setRecordingEnabled(bool enabled) {
        std::lock_guard<std::mutex> lk(capMutex_);
        recordingEnabled_ = enabled && mp4Ready_;
    }

    void finishRecording() {
        setRecordingEnabled(false);
        if (mp4Thread_.joinable()) {
            {
                std::lock_guard<std::mutex> lk(mp4Mutex_);
                mp4Stop_ = true;
            }
            mp4Cv_.notify_all();
            mp4Thread_.join();
        }
        if (mp4Ready_) {
            mp4Writer_.finalize();
            mp4Ready_ = false;
        }
    }

    void clearSamples() {
        std::lock_guard<std::mutex> lk(dataMutex_);
        samples_.clear();
    }

    std::vector<CapturedSample> takeSamples() {
        std::lock_guard<std::mutex> lk(dataMutex_);
        std::vector<CapturedSample> out = std::move(samples_);
        samples_.clear();
        return out;
    }

    size_t sampleCount() {
        std::lock_guard<std::mutex> lk(dataMutex_);
        return samples_.size();
    }

    bool detectColorsFromLatestFrame(std::string& outDetail) {
        std::lock_guard<std::mutex> lk(dataMutex_);
        if (latestFrame_.empty() || latestW_ <= 220 || latestH_ <= 1100) {
            outDetail = "latest WGC frame empty or too small";
            return false;
        }
        const uint32_t stride = latestW_ * 4;
        const Rgb s1Card = samplePixelAt(latestFrame_.data(), latestW_, latestH_, stride, 120, 466, 180);
        const Rgb s3Card = samplePixelAt(latestFrame_.data(), latestW_, latestH_, stride, 120, 1080, 180);
        const Rgb s1Center = samplePixelAt(latestFrame_.data(), latestW_, latestH_, stride, 209, 466, 220);
        const Rgb s3Center = samplePixelAt(latestFrame_.data(), latestW_, latestH_, stride, 209, 1080, 220);
        if (!s1Card.valid || !s3Card.valid || !s1Center.valid || !s3Center.valid) {
            outDetail = "invalid sampled card/center pixel";
            return false;
        }
        if (l1Rgb(s1Center, s3Center) < 40) {
            outDetail = "slot1 and slot3 identity colors not distinct (L1 < 40)";
            return false;
        }
        const bool isLive = (s3Card.a >= 245 && l1Rgb(s3Card, s3Center) <= 24);
        slot1CardRgb_ = s1Card;
        slot3CardRgb_ = s3Card;
        slot3TrackRgb_ = s3Center;
        slot3TrackXMin_ = isLive ? 116 : 205;
        slot3TrackXMax_ = isLive ? 124 : 213;

        std::ostringstream os;
        os << "mode=" << (isLive ? "live" : "placeholder")
           << " s3Card=(" << int(s3Card.r) << "," << int(s3Card.g) << "," << int(s3Card.b) << ",a=" << int(s3Card.a) << ")"
           << " s1Center=(" << int(s1Center.r) << "," << int(s1Center.g) << "," << int(s1Center.b) << ")"
           << " s3Center=(" << int(s3Center.r) << "," << int(s3Center.g) << "," << int(s3Center.b) << ")"
           << " trackX=[" << slot3TrackXMin_ << ".." << slot3TrackXMax_ << "]";
        outDetail = os.str();
        return true;
    }

    uint32_t mp4Width() const noexcept { return mp4EncW_; }
    uint32_t mp4Height() const noexcept { return mp4EncH_; }
    bool mp4WasOpened() const noexcept { return !mp4Path_.empty() && mp4OpenError_.empty(); }
    const std::string& mp4Error() const noexcept { return mp4OpenError_; }
    uint64_t mp4FramesWritten() const noexcept { return mp4FramesWritten_.load(); }
    std::vector<double> mp4Timestamps() {
        std::lock_guard<std::mutex> lk(dataMutex_);
        return mp4Timestamps_;
    }

private:
    struct PendingVideoFrame {
        std::vector<uint8_t> bgra;
        uint32_t width = 0;
        uint32_t height = 0;
        double timestampMs = 0.0;
    };

    void onFrameArrived(const capture::Direct3D11CaptureFramePool& sender) {
        for (;;) {
            capture::Direct3D11CaptureFrame frame{ nullptr };
            try {
                frame = sender.TryGetNextFrame();
            } catch (...) {
                return;
            }
            if (!frame) return;

            std::unique_lock<std::mutex> capLock(capMutex_);
            if (stopped_) {
                try { frame.Close(); } catch (...) {}
                return;
            }
            try {
                const auto sz = frame.ContentSize();
                const double tsMs = std::chrono::duration<double, std::milli>(frame.SystemRelativeTime()).count();
                if (sz.Width > 0 && sz.Height > 0) {
                    const uint32_t w = static_cast<uint32_t>(sz.Width);
                    const uint32_t h = static_cast<uint32_t>(sz.Height);
                    auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                    ComPtr<ID3D11Texture2D> tex;
                    winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(&tex)));
                    D3D11_TEXTURE2D_DESC inc{};
                    tex->GetDesc(&inc);
                    if (w <= inc.Width && h <= inc.Height) {
                        if (!staging_ || stagingW_ != w || stagingH_ != h) {
                            D3D11_TEXTURE2D_DESC desc{};
                            desc.Width = w;
                            desc.Height = h;
                            desc.MipLevels = 1;
                            desc.ArraySize = 1;
                            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                            desc.SampleDesc.Count = 1;
                            desc.Usage = D3D11_USAGE_STAGING;
                            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                            staging_.Reset();
                            stagingW_ = 0;
                            stagingH_ = 0;
                            winrt::check_hresult(device_->CreateTexture2D(&desc, nullptr, &staging_));
                            stagingW_ = w;
                            stagingH_ = h;
                        }
                        const D3D11_BOX box{ 0, 0, 0, w, h, 1 };
                        context_->CopySubresourceRegion(staging_.Get(), 0, 0, 0, 0, tex.Get(), 0, &box);
                        D3D11_MAPPED_SUBRESOURCE mapped{};
                        if (SUCCEEDED(context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                            const size_t rowBytes = static_cast<size_t>(w) * 4;
                            scratchFrame_.resize(rowBytes * h);
                            for (uint32_t y = 0; y < h; ++y) {
                                std::memcpy(
                                    scratchFrame_.data() + static_cast<size_t>(y) * rowBytes,
                                    static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
                                    rowBytes);
                            }
                            context_->Unmap(staging_.Get(), 0);

                            const bool doRecord = recordingEnabled_;
                            capLock.unlock();

                            Rgb s1Card, s3Card, s3Track;
                            int trackXMin = 205;
                            int trackXMax = 213;
                            {
                                std::lock_guard<std::mutex> dl(dataMutex_);
                                s1Card = slot1CardRgb_;
                                s3Card = slot3CardRgb_;
                                s3Track = slot3TrackRgb_;
                                trackXMin = slot3TrackXMin_;
                                trackXMax = slot3TrackXMax_;
                                latestFrame_ = scratchFrame_;
                                latestW_ = w;
                                latestH_ = h;
                            }

                            CapturedSample cs{};
                            cs.timestampMs = tsMs;
                            cs.rightX1080 = measureRightEdgeBand(scratchFrame_.data(), w, h, w * 4, 1080, s3Card, cs.maxShadowAlpha);
                            cs.width466 = measureWidthBand(scratchFrame_.data(), w, h, w * 4, 466, s1Card);
                            cs.slot3Found = measureSlotTopY(scratchFrame_.data(), w, h, w * 4, s3Track, trackXMin, trackXMax, cs.slot3TopY);

                            {
                                std::lock_guard<std::mutex> dl(dataMutex_);
                                samples_.push_back(cs);
                                if (doRecord) mp4Timestamps_.push_back(tsMs);
                            }

                            if (doRecord) {
                                PendingVideoFrame pf;
                                pf.width = w;
                                pf.height = h;
                                pf.timestampMs = tsMs;
                                pf.bgra = scratchFrame_;
                                {
                                    std::lock_guard<std::mutex> ml(mp4Mutex_);
                                    if (mp4Queue_.size() < 240) {
                                        mp4Queue_.push_back(std::move(pf));
                                    }
                                }
                                mp4Cv_.notify_one();
                            }
                        }
                    }
                }
                if (itemSize_.Width != sz.Width || itemSize_.Height != sz.Height) {
                    if (sz.Width > 0 && sz.Height > 0) {
                        pool_.Recreate(rtDevice_, directx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 4, sz);
                        itemSize_ = sz;
                    }
                }
            } catch (...) {}
            try { frame.Close(); } catch (...) {}
        }
    }

    void encoderLoop() {
        double firstTsMs = -1.0;
        bool hasPrev = false;
        PendingVideoFrame prev{};
        std::vector<uint8_t> padded;
        for (;;) {
            PendingVideoFrame next{};
            bool gotNext = false;
            {
                std::unique_lock<std::mutex> lk(mp4Mutex_);
                mp4Cv_.wait(lk, [&] { return mp4Stop_ || !mp4Queue_.empty(); });
                if (!mp4Queue_.empty()) {
                    next = std::move(mp4Queue_.front());
                    mp4Queue_.pop_front();
                    gotNext = true;
                } else if (mp4Stop_) {
                    break;
                }
            }
            if (!gotNext) continue;

            if (!hasPrev) {
                firstTsMs = next.timestampMs;
                prev = std::move(next);
                hasPrev = true;
                continue;
            }

            const double durMs = std::clamp(next.timestampMs - prev.timestampMs, 1.0, 200.0);
            writeOneVideoFrame(prev, prev.timestampMs - firstTsMs, durMs, padded);
            prev = std::move(next);
        }
        if (hasPrev) {
            writeOneVideoFrame(prev, prev.timestampMs - firstTsMs, 8.0, padded);
        }
    }

    void writeOneVideoFrame(const PendingVideoFrame& pf, double relMs, double durMs, std::vector<uint8_t>& padded) {
        const uint32_t copyW = std::min(pf.width, mp4EncW_);
        const uint32_t copyH = std::min(pf.height, mp4EncH_);
        const uint8_t* ptr = pf.bgra.data();
        uint32_t srcStride = pf.width * 4;
        if (pf.width != mp4EncW_ || pf.height != mp4EncH_) {
            padded.assign(static_cast<size_t>(mp4EncW_) * mp4EncH_ * 4, 0);
            for (uint32_t y = 0; y < copyH; ++y) {
                std::memcpy(
                    padded.data() + static_cast<size_t>(y) * mp4EncW_ * 4,
                    pf.bgra.data() + static_cast<size_t>(y) * pf.width * 4,
                    static_cast<size_t>(copyW) * 4);
            }
            ptr = padded.data();
            srcStride = mp4EncW_ * 4;
        }
        std::string err;
        if (mp4Writer_.writePremultipliedFrame(ptr, srcStride, relMs, durMs, err)) {
            mp4FramesWritten_.fetch_add(1);
        } else if (mp4OpenError_.empty()) {
            mp4OpenError_ = err;
        }
    }

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    direct3d::IDirect3DDevice rtDevice_{ nullptr };
    capture::Direct3D11CaptureFramePool pool_{ nullptr };
    capture::GraphicsCaptureSession session_{ nullptr };
    winrt::Windows::Graphics::SizeInt32 itemSize_{};
    winrt::event_token token_{};
    bool subscribed_ = false;
    bool stopped_ = true;

    ComPtr<ID3D11Texture2D> staging_;
    uint32_t stagingW_ = 0;
    uint32_t stagingH_ = 0;
    std::vector<uint8_t> scratchFrame_;

    std::mutex capMutex_;
    bool recordingEnabled_ = false;

    std::mutex dataMutex_;
    Rgb slot1CardRgb_{};
    Rgb slot3CardRgb_{};
    Rgb slot3TrackRgb_{};
    int slot3TrackXMin_ = 205;
    int slot3TrackXMax_ = 213;
    std::vector<uint8_t> latestFrame_;
    uint32_t latestW_ = 0;
    uint32_t latestH_ = 0;
    std::vector<CapturedSample> samples_;
    std::vector<double> mp4Timestamps_;

    std::filesystem::path mp4Path_;
    std::string mp4OpenError_;
    bool mp4Ready_ = false;
    uint32_t mp4EncW_ = 0;
    uint32_t mp4EncH_ = 0;
    Mp4VideoWriter mp4Writer_;
    std::mutex mp4Mutex_;
    std::condition_variable mp4Cv_;
    std::deque<PendingVideoFrame> mp4Queue_;
    bool mp4Stop_ = false;
    std::thread mp4Thread_;
    std::atomic<uint64_t> mp4FramesWritten_{ 0 };
};

// ===========================================================================================================
// Process launch & helper utilities
// ===========================================================================================================
bool waitSleep(double ms) {
    const double end = verify::nowMs() + ms;
    while (verify::nowMs() < end) {
        g_runtime.checkDeadline();
        const double left = end - verify::nowMs();
        Sleep(static_cast<DWORD>(std::clamp(left, 1.0, 20.0)));
    }
    g_runtime.checkDeadline();
    return true;
}

template <class Pred>
bool waitUntil(double timeoutMs, Pred&& pred, DWORD pollMs = 15) {
    const double end = verify::nowMs() + timeoutMs;
    for (;;) {
        g_runtime.checkDeadline();
        if (pred()) return true;
        if (verify::nowMs() >= end) return pred();
        Sleep(pollMs);
    }
}

struct FoundHelper {
    DWORD pid = 0;
    HWND readyHwnd = nullptr;
};

bool launchHelper(const std::filesystem::path& selfExe, verify::ScopedChildProcess& outProc, DWORD& outPid) {
    std::wstring cmd = L"\"" + selfExe.wstring() + L"\" --anim-helper";
    if (!outProc.spawn(cmd, CREATE_NO_WINDOW)) return false;
    outPid = GetProcessId(outProc.processHandle());
    return waitUntil(5000.0, [&] {
        FoundHelper fh{ outPid, nullptr };
        EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
            auto* f = reinterpret_cast<FoundHelper*>(lp);
            DWORD p = 0;
            GetWindowThreadProcessId(hw, &p);
            if (p != f->pid || !IsWindowVisible(hw)) return TRUE;
            wchar_t cls[64]{};
            GetClassNameW(hw, cls, static_cast<int>(std::size(cls)));
            if (std::wcscmp(cls, kAnimHelperClass) == 0 && GetPropW(hw, L"SDAnimHelperReady") != nullptr) {
                f->readyHwnd = hw;
                return FALSE;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&fh));
        return fh.readyHwnd != nullptr;
    });
}

HWND findMainWindowByTag(const std::wstring& tag) {
    return FindWindowW(L"StageDeckMainWindow", (L"StageDeckMain_" + tag).c_str());
}

HWND findOverlayWindowByPid(DWORD pid) {
    struct Ctx { DWORD pid; HWND found; } ctx{ pid, nullptr };
    EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        DWORD p = 0;
        GetWindowThreadProcessId(hw, &p);
        if (p != c->pid) return TRUE;
        wchar_t cls[64]{};
        GetClassNameW(hw, cls, static_cast<int>(std::size(cls)));
        if (std::wcscmp(cls, L"StageDeckStripOverlay") == 0) {
            c->found = hw;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

bool launchStageDeckApp(
    const std::filesystem::path& exePath,
    DWORD helperPid,
    const std::wstring& tag,
    const std::filesystem::path& journalPath,
    const std::filesystem::path& logPath,
    const std::wstring& extraArgs,
    verify::ScopedChildProcess& outProc,
    HWND& outMainHwnd) {
    const std::wstring readyName = L"Local\\SDAnimReady_" + tag;
    HANDLE evt = CreateEventW(nullptr, TRUE, FALSE, readyName.c_str());
    if (!evt) return false;

    std::wstringstream cmd;
    cmd << L"\"" << exePath.wstring() << L"\""
        << L" --strip --dry-run --no-watchdog --no-tray --no-hotkey"
        << L" --allow-pid " << helperPid
        << L" --instance-tag " << tag
        << L" --journal \"" << journalPath.wstring() << L"\""
        << L" --log \"" << logPath.wstring() << L"\""
        << L" --ready-event \"" << readyName << L"\""
        << L" " << extraArgs;

    if (!outProc.spawn(cmd.str(), CREATE_NO_WINDOW)) {
        CloseHandle(evt);
        return false;
    }

    bool ready = false;
    HANDLE hs[2]{ evt, outProc.processHandle() };
    const double end = verify::nowMs() + 10000.0;
    while (verify::nowMs() < end) {
        g_runtime.checkDeadline();
        const DWORD rc = WaitForMultipleObjects(2, hs, FALSE, 50);
        if (rc == WAIT_OBJECT_0) { ready = true; break; }
        if (rc == WAIT_OBJECT_0 + 1) break;
    }
    CloseHandle(evt);
    if (!ready) return false;
    outMainHwnd = findMainWindowByTag(tag);
    return outMainHwnd != nullptr;
}

void shutdownStageDeckApp(verify::ScopedChildProcess& proc, HWND mainHwnd) {
    if (mainHwnd && IsWindow(mainHwnd)) {
        PostMessageW(mainHwnd, WM_CLOSE, 0, 0);
        DWORD exitCode = 0;
        verify::waitProcessWithDeadline(proc.processHandle(), 4000.0, g_runtime, exitCode);
    }
    proc.terminateAndClose();
}

// ===========================================================================================================
// Case 1: Release build excludes test hooks & keeps WDA_EXCLUDEFROMCAPTURE intact
// ===========================================================================================================
void runReleaseExclusionTest(
    const std::filesystem::path& releaseExe,
    const std::filesystem::path& selfExe,
    const std::filesystem::path& evDir) {
    logLine("\n=== [A3-ReleaseExclusion] Verify StageDeck.exe rejects test switches & retains WDA_EXCLUDEFROMCAPTURE ===");
    const std::array<std::wstring, 4> forbiddenFlags{
        L"--test-allow-overlay-capture",
        L"--test-linear-curves",
        L"--test-duration-scale 1.2",
        L"--test-tilt-deg 30.0",
    };

    bool allRejected = true;
    for (const auto& flag : forbiddenFlags) {
        verify::ScopedChildProcess p;
        std::wstring cmd = L"\"" + releaseExe.wstring() + L"\" " + flag;
        DWORD code = 999;
        bool ok = p.spawn(cmd, CREATE_NO_WINDOW);
        if (ok) {
            const auto res = verify::waitProcessWithDeadline(p.processHandle(), 5000.0, g_runtime, code);
            ok = (res == verify::WaitProcessResult::Exited && code == 64);
        }
        allRejected = allRejected && ok;
        logLine("  release flag '" + wideToUtf8(flag) + "' -> exitCode=" + std::to_string(code));
    }
    recordBool("A3-1a Release StageDeck.exe rejects all test switches with exit code 64", allRejected);

    verify::ScopedChildProcess helperProc;
    DWORD helperPid = 0;
    const bool helperOk = launchHelper(selfExe, helperProc, helperPid);
    recordBool("A3-1b Launch solid helper windows for release affinity check", helperOk);
    if (!helperOk) return;

    verify::ScopedChildProcess relProc;
    HWND mainHwnd = nullptr;
    const std::filesystem::path relLog = evDir / L"p3_rel_app.log";
    const std::filesystem::path relJournal = evDir / L"p3_rel_j.txt";
    const bool started = launchStageDeckApp(
        releaseExe, helperPid, L"p3_rel_check", relJournal, relLog,
        L"--strip-mode always", relProc, mainHwnd);
    const DWORD relPid = started ? GetProcessId(relProc.processHandle()) : 0;
    const HWND overlayHwnd = relPid ? findOverlayWindowByPid(relPid) : nullptr;

    DWORD affinity = 0;
    const BOOL gotAff = overlayHwnd ? GetWindowDisplayAffinity(overlayHwnd, &affinity) : FALSE;
    shutdownStageDeckApp(relProc, mainHwnd);
    helperProc.terminateAndClose();

    recordBool("A3-1c Release StageDeck.exe overlay keeps WDA_EXCLUDEFROMCAPTURE (0x11)",
        started && overlayHwnd != nullptr && gotAff && affinity == 0x11,
        "(affinity=0x" + ([&] { std::ostringstream s; s << std::hex << affinity; return s.str(); })() + ")");
}

// ===========================================================================================================
// Case 2: Real WGC screen animation verification (5 rounds) + 60+ fps MP4 + Section 11.8 perf
// ===========================================================================================================
// 150% (DPI 144 is a precondition): shadow pad ceil((8 + 2) * 1.5) = 15 px, so the flat right edge 383 starts at -15.
constexpr double kSlidePadPx = 15.0;
constexpr double kSlideInStartX = 383.0 - (36.0 + 347.0 + kSlidePadPx);

std::vector<FrameSample> mapRightX1080(const std::vector<CapturedSample>& raw) {
    std::vector<FrameSample> out;
    out.reserve(raw.size());
    for (const auto& r : raw) out.push_back({ r.timestampMs, r.rightX1080 });
    return out;
}

std::vector<FrameSample> mapWidth466(const std::vector<CapturedSample>& raw) {
    std::vector<FrameSample> out;
    out.reserve(raw.size());
    for (const auto& r : raw) out.push_back({ r.timestampMs, r.width466 });
    return out;
}

std::vector<FrameSample> mapSlot3TopY(const std::vector<CapturedSample>& raw) {
    std::vector<FrameSample> out;
    out.reserve(raw.size());
    for (const auto& r : raw) {
        if (r.slot3Found) out.push_back({ r.timestampMs, r.slot3TopY });
    }
    return out;
}

void appendCsvPhase(
    std::ofstream& csv, int runIdx, const char* phase,
    const std::vector<CapturedSample>& samples) {
    if (!csv.is_open()) return;
    csv << std::fixed << std::setprecision(4);
    for (const auto& s : samples) {
        csv << runIdx << ',' << phase << ',' << s.timestampMs << ','
            << s.rightX1080 << ',' << s.width466 << ','
            << (s.slot3Found ? s.slot3TopY : -1000.0) << ','
            << static_cast<int>(s.maxShadowAlpha) << '\n';
    }
}

void logCurveDetails(const char* label, int runIdx, const CurveAnalysisResult& c) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2)
        << "  [Run " << (runIdx + 1) << "] " << label << ": verdict=" << verdictStr(c.verdict)
        << " failKind=" << failKindStr(c.failKind)
        << " (" << c.reason << ")"
        << " val=" << c.measuredStartValue << "->" << c.measuredEndValue
        << " dur=" << c.measuredDurationMs << "/" << c.expectedDurationMs
        << "ms (" << (c.durationErrorPct >= 0 ? "+" : "") << c.durationErrorPct << "%)"
        << " fps=" << c.effectiveFps
        << " avgIv=" << c.avgIntervalMs << "ms"
        << " maxIv=" << c.maxIntervalMs << "ms"
        << " startFit=" << c.startFitOffsetMs << "ms(n=" << c.startFitSamples << ")"
        << " >16.7ms=" << c.intervalsOver16_7ms
        << " drops=" << c.droppedFrames
        << " maxCpErr=" << c.maxAbsCheckpointErrMs << "ms"
        << " cpErrs=[" << c.errorMs[0] << "," << c.errorMs[1] << "," << c.errorMs[2]
        << "," << c.errorMs[3] << "," << c.errorMs[4] << "]";
    logLine(oss.str());
}

void primeFreshBaseline(HWND mainHwnd, OverlayWgcRecorder& rec) {
    rec.clearSamples();
    SendMessageW(mainHwnd, kMsgTestStripPointer, 200, 10);
    waitUntil(150.0, [&] { return rec.sampleCount() >= 1; }, 2);
}

void appendActiveDeltas(double& curT, std::vector<double>& outTs, const std::vector<double>& activeTs) {
    if (activeTs.size() < 2) return;
    if (outTs.empty()) outTs.push_back(curT);
    for (size_t i = 1; i < activeTs.size(); ++i) {
        const double dt = activeTs[i] - activeTs[i - 1];
        if (dt > 0.0) {
            curT += dt;
            outTs.push_back(curT);
        }
    }
}

void runScreenAnim5xAndPerfTest(
    const std::filesystem::path& testExe,
    const std::filesystem::path& selfExe,
    const std::filesystem::path& evDir,
    int displayRefreshHz,
    bool& outNormalSlideInOk,
    bool& outNormalTiltOk) {
    outNormalSlideInOk = false;
    outNormalTiltOk = false;
    logLine("\n=== [A3-ScreenAnim5xAndPerf] 5-Round Real WGC Overlay Capture + 60+ fps MP4 + Performance ===");
    const double expectedCaptureHz = 60.0;
    logLine("  DisplayRefreshHz=" + std::to_string(displayRefreshHz) + " Hz | ExpectedCaptureFloor=60.0 Hz");
    const motion::MotionTokens tok = motion::kDefaultMotion;
    const double tiltRightExp = 36.0 + 347.0 * std::cos(36.0 * 3.14159265358979323846 / 180.0) *
        (2345.0 / (2345.0 + 347.0 * std::sin(36.0 * 3.14159265358979323846 / 180.0)));
    // Same shadow pad as StripController::flatSlideDistancePx / tiltedSlideDistancePx (15 px at 150%). The old +27 came
    // from the wrong -27.7 reading of the off-screen edge.
    const double slidePadPx = kSlidePadPx;
    const double tiltedSlideSpan = std::ceil(tiltRightExp + slidePadPx);

    verify::ScopedChildProcess helperProc;
    DWORD helperPid = 0;
    if (!launchHelper(selfExe, helperProc, helperPid)) {
        recordBool("A3-2 Launch 9 solid helper windows", false);
        return;
    }

    verify::ScopedChildProcess appProc;
    HWND mainHwnd = nullptr;
    const std::filesystem::path appLog = evDir / L"p3_anim_app.log";
    const std::filesystem::path appJournal = evDir / L"p3_anim_j.txt";
    const bool appOk = launchStageDeckApp(
        testExe, helperPid, L"p3_anim_main", appJournal, appLog,
        L"--test-no-mouse-hook --test-allow-overlay-capture",
        appProc, mainHwnd);
    if (!appOk) {
        recordBool("A3-2 Launch StageDeckTest --strip --test-allow-overlay-capture", false);
        return;
    }

    const HWND overlayHwnd = reinterpret_cast<HWND>(SendMessageW(mainHwnd, kMsgTestStripQuery, 6, 0));
    if (!overlayHwnd || !IsWindow(overlayHwnd)) {
        recordBool("A3-2 Locate StageDeckStripOverlay HWND", false);
        shutdownStageDeckApp(appProc, mainHwnd);
        return;
    }

    // Warm-up reveal once so overlayHwnd is visible for GraphicsCaptureItem creation and color calibration.
    SendMessageW(mainHwnd, kMsgTestStripReveal, 0, 0);
    waitSleep(800.0);

    OverlayWgcRecorder recorder;
    std::string wgcErr;
    const std::filesystem::path mp4Path = evDir / L"phase3_anim_capture.mp4";
    if (!recorder.start(overlayHwnd, mp4Path, wgcErr)) {
        recordBool("A3-2 Attach external WGC recorder to StageDeckStripOverlay", false, wgcErr);
        shutdownStageDeckApp(appProc, mainHwnd);
        return;
    }
    waitSleep(200.0);
    std::string colorDetail;
    const bool gotColors = recorder.detectColorsFromLatestFrame(colorDetail);
    recordBool("A3-2a Attach external WGC recorder & identify card colors purely from pixels",
        gotColors, colorDetail);

    // Hide strip and verify idle zero redraws, zero pacer wakeups & zero WGC frames over 1000 ms.
    SendMessageW(mainHwnd, kMsgTestStripPointer, 900, 500);
    waitSleep(650.0);
    recorder.clearSamples();
    const LRESULT drawBeforeIdle = SendMessageW(mainHwnd, kMsgTestStripQuery, 8, 0);
    const LRESULT pacerBeforeIdle = SendMessageW(mainHwnd, kMsgTestStripQuery, 9, 0);
    waitSleep(1000.0);
    const LRESULT drawAfterIdle = SendMessageW(mainHwnd, kMsgTestStripQuery, 8, 0);
    const LRESULT pacerAfterIdle = SendMessageW(mainHwnd, kMsgTestStripQuery, 9, 0);
    const size_t idleFrames = recorder.sampleCount();
    recordBool("A3-2b Hidden strip triggers 0 redraws, 0 pacer wakeups & 0 WGC overlay frames over 1000 ms",
        drawAfterIdle == drawBeforeIdle && pacerAfterIdle == pacerBeforeIdle && idleFrames == 0,
        "(drawDelta=" + std::to_string(drawAfterIdle - drawBeforeIdle) +
        " pacerWakeDelta=" + std::to_string(pacerAfterIdle - pacerBeforeIdle) +
        " wgcFrames=" + std::to_string(idleFrames) + ")");

    if (!gotColors) {
        recorder.stop();
        shutdownStageDeckApp(appProc, mainHwnd);
        return;
    }

    std::ofstream csv(evDir / L"phase3_anim_frames.csv", std::ios::binary | std::ios::out);
    csv << "run,phase,timestamp_ms,right_x_1080,width_466,slot3_top_y,max_shadow_alpha\n";

    SendMessageW(mainHwnd, kMsgTestStripResetPerf, 0, 0);

    std::vector<CurveAnalysisResult> slideInRuns, tiltRuns, slideOutRuns, hoverRuns, scrollRuns;
    std::vector<IntervalStats> slideInIvs, tiltIvs, slideOutIvs, hoverIvs, scrollIvs;
    std::vector<LeaveSegmentedResult> leaveRuns;
    std::vector<ContinuityAnalysisResult> revRuns, tiltRevRuns, retargetRuns;
    struct ActiveOver16_7Log {
        int run = 0;
        std::string phase;
        size_t intervalIdx = 0;
        double intervalMs = 0.0;
        bool isFirst = false;
    };
    std::vector<ActiveOver16_7Log> allOver16_7;
    auto recordOverEntries = [&](int runNum, const char* phaseName, const IntervalStats& iv) {
        for (const auto& e : iv.over16_7Entries) {
            allOver16_7.push_back(ActiveOver16_7Log{ runNum, phaseName, e.intervalIndex, e.intervalMs, e.isFirst });
        }
    };
    double run1AccumMs = 0.0;
    std::vector<double> run1ActiveTs;

    for (int run = 0; run < 5; ++run) {
        logLine("\n--- Round " + std::to_string(run + 1) + " / 5 ---");
        if (run == 0) recorder.setRecordingEnabled(true);

        // 1) slideIn (640 ms) - start/end derived purely from captured data
        recorder.clearSamples();
        SendMessageW(mainHwnd, kMsgTestStripReveal, 0, 0);
        waitSleep(820.0);
        const auto sSlideIn = recorder.takeSamples();
        appendCsvPhase(csv, run + 1, "slideIn", sSlideIn);
        const auto cSlideIn = analyzeCurveFromData(slideInFromVisible(mapRightX1080(sSlideIn), kSlideInStartX), tok.slideIn, +1.0, 300.0, 0.35, expectedCaptureHz);
        if (run == 0) appendActiveDeltas(run1AccumMs, run1ActiveTs, cSlideIn.activeTimestampsMs);
        recordOverEntries(run + 1, "slideIn", cSlideIn.activeIntervals);
        logCurveDetails("slideIn", run, cSlideIn);
        slideInRuns.push_back(cSlideIn);
        slideInIvs.push_back(cSlideIn.activeIntervals);

        // 2) hover on Slot 1 (210 ms) - start/end widths derived purely from captured data
        primeFreshBaseline(mainHwnd, recorder);
        SendMessageW(mainHwnd, kMsgTestStripPointer, 200, 466);
        waitSleep(340.0);
        const auto sHover = recorder.takeSamples();
        appendCsvPhase(csv, run + 1, "hover", sHover);
        const auto cHover = analyzeCurveFromData(mapWidth466(sHover), tok.hover, +1.0, 35.0, 0.15, expectedCaptureHz);
        if (run == 0) appendActiveDeltas(run1AccumMs, run1ActiveTs, cHover.activeTimestampsMs);
        recordOverEntries(run + 1, "hover", cHover.activeIntervals);
        logCurveDetails("hover", run, cHover);
        hoverRuns.push_back(cHover);
        hoverIvs.push_back(cHover.activeIntervals);

        // Clear Slot 1 hover cleanly before scroll so hover shrink does not overlap scroll setup
        SendMessageW(mainHwnd, kMsgTestStripPointer, 200, 10);
        waitSleep(280.0);

        // 3) scroll +1 slot (355 ms) - start/end derived purely from unique Slot 3 color pixels
        primeFreshBaseline(mainHwnd, recorder);
        SendMessageW(mainHwnd, kMsgTestStripWheel, 1, 0);
        waitSleep(480.0);
        const auto sScroll = recorder.takeSamples();
        appendCsvPhase(csv, run + 1, "scroll", sScroll);
        const auto cScroll = analyzeCurveFromData(mapSlot3TopY(sScroll), tok.scroll, -1.0, 250.0, 0.25, expectedCaptureHz);
        if (run == 0) appendActiveDeltas(run1AccumMs, run1ActiveTs, cScroll.activeTimestampsMs);
        recordOverEntries(run + 1, "scroll", cScroll.activeIntervals);
        logCurveDetails("scroll", run, cScroll);
        scrollRuns.push_back(cScroll);
        scrollIvs.push_back(cScroll.activeIntervals);

        // Reset scroll back to 0 cleanly
        SendMessageW(mainHwnd, kMsgTestStripWheel, static_cast<WPARAM>(-1), 0);
        waitSleep(480.0);

        // 4) midRetarget: scroll +1, wait 110 ms, scroll +1 again
        primeFreshBaseline(mainHwnd, recorder);
        SendMessageW(mainHwnd, kMsgTestStripWheel, 1, 0);
        waitSleep(110.0);
        const size_t idxBeforeRet = recorder.sampleCount();
        SendMessageW(mainHwnd, kMsgTestStripWheel, 1, 0);
        waitSleep(520.0);
        const auto sRet = recorder.takeSamples();
        appendCsvPhase(csv, run + 1, "midRetarget", sRet);
        const double retMs = (idxBeforeRet > 0 && !sRet.empty())
            ? sRet[std::min(idxBeforeRet, sRet.size() - 1)].timestampMs
            : (sRet.empty() ? 0.0 : 0.5 * (sRet.front().timestampMs + sRet.back().timestampMs));
        ContinuityParams retParams{};
        retParams.allowSignFlip = false;
        retParams.maxSpeedPerSec = 6500.0;
        retParams.maxAccelPerSec2 = 110000.0;
        retParams.retargetBackstepTol = 12.0;
        const auto rRet = analyzeContinuity(mapSlot3TopY(sRet), retMs, retParams);
        logLine("  [Run " + std::to_string(run + 1) + "] midRetarget: verdict=" + verdictStr(rRet.verdict) +
            " (" + rRet.reason + ") maxStep=" + std::to_string(rRet.maxStepValueDelta) +
            " maxAccel=" + std::to_string(rRet.maxObservedAccelPerSec2));
        retargetRuns.push_back(rRet);

        // Return scroll to 0 and clear hover before leave
        SendMessageW(mainHwnd, kMsgTestStripWheel, static_cast<WPARAM>(-2), 0);
        SendMessageW(mainHwnd, kMsgTestStripPointer, 200, 10);
        waitSleep(500.0);

        // 5) leave segmented: tilt (190) -> hold (60) -> slideOut (183) = 433 ms
        primeFreshBaseline(mainHwnd, recorder);
        SendMessageW(mainHwnd, kMsgTestStripPointer, 900, 1080);
        waitSleep(640.0);
        const auto sLeaveAll = recorder.takeSamples();
        appendCsvPhase(csv, run + 1, "leave", sLeaveAll);

        const auto leavePts = mapRightX1080(sLeaveAll);
        size_t gapIdx = 0;
        if (!leavePts.empty()) {
            const double leaveStartVal = leavePts[0].value;
            for (size_t i = 3; i < leavePts.size(); ++i) {
                if (leavePts[i].timestampMs - leavePts[i - 1].timestampMs >= 25.0 &&
                    leavePts[i - 1].value < leaveStartVal - 40.0) {
                    gapIdx = i;
                    break;
                }
            }
        }
        std::vector<FrameSample> tiltSeg;
        std::vector<FrameSample> outSeg;
        if (gapIdx > 2 && gapIdx < leavePts.size()) {
            tiltSeg.assign(leavePts.begin(), leavePts.begin() + static_cast<ptrdiff_t>(gapIdx));
            outSeg.assign(leavePts.begin() + static_cast<ptrdiff_t>(gapIdx), leavePts.end());
        } else if (leavePts.size() > 4) {
            size_t slideDepart = leavePts.size() / 2;
            const double leaveStartVal = leavePts[0].value;
            for (size_t i = 2; i < leavePts.size(); ++i) {
                if (leavePts[i].value < leaveStartVal - 92.0) {
                    slideDepart = i;
                    break;
                }
            }
            tiltSeg.assign(leavePts.begin(), leavePts.begin() + static_cast<ptrdiff_t>(slideDepart));
            outSeg.assign(leavePts.begin() + static_cast<ptrdiff_t>(slideDepart - 1), leavePts.end());
        }

        tiltSeg = linearizeTiltRightX(tiltSeg, 347.0, 36.0, 2345.0, 36.0);
        const auto rLeave = analyzeLeaveSegmentedFromData(
            tiltSeg, tok.tilt, tok.leaveHoldDelayMs,
            outSeg, tok.slideOut, tiltedSlideSpan, 0.40, 0.50, expectedCaptureHz, 0.91);
        if (run == 0) {
            appendActiveDeltas(run1AccumMs, run1ActiveTs, rLeave.tilt.activeTimestampsMs);
            appendActiveDeltas(run1AccumMs, run1ActiveTs, rLeave.slideOut.activeTimestampsMs);
        }
        logCurveDetails("leave-tilt(linearized)", run, rLeave.tilt);
        logCurveDetails("leave-slideOut", run, rLeave.slideOut);
        recordOverEntries(run + 1, "leave-tilt", rLeave.tilt.activeIntervals);
        recordOverEntries(run + 1, "leave-slideOut", rLeave.slideOut.activeIntervals);
        {
            std::ostringstream lo;
            lo << std::fixed << std::setprecision(2)
               << "  [Run " << (run + 1) << "] leave: verdict=" << verdictStr(rLeave.verdict)
               << " failKind=" << failKindStr(rLeave.failKind)
               << " (" << rLeave.reason << ")"
               << " tiltVal=" << rLeave.tilt.measuredStartValue << "->" << rLeave.tilt.measuredEndValue
               << " tilt=" << rLeave.tilt.measuredDurationMs << "/190ms(maxIv=" << rLeave.tilt.maxIntervalMs << "ms)"
               << " hold=" << rLeave.holdMeasuredMs << "/60ms"
               << " slideOut=" << rLeave.slideOut.measuredDurationMs << "/183ms(maxIv=" << rLeave.slideOut.maxIntervalMs << "ms)"
               << " total=" << rLeave.totalMeasuredMs << "/433ms ("
               << (rLeave.totalErrorPct >= 0 ? "+" : "") << rLeave.totalErrorPct << "%)";
            logLine(lo.str());
        }
        leaveRuns.push_back(rLeave);
        tiltRuns.push_back(rLeave.tilt);
        slideOutRuns.push_back(rLeave.slideOut);
        tiltIvs.push_back(rLeave.tilt.activeIntervals);
        slideOutIvs.push_back(rLeave.slideOut.activeIntervals);

        // 6) midReversal (ORIGINAL SlidingOut -> reverseToShownFlat): reveal -> leave -> wait for SlidingOut ->
        //    capture 75 ms of SlidingOut -> reverse pointer cleanly to unhovered (200, 10) -> settle 760 ms
        SendMessageW(mainHwnd, kMsgTestStripReveal, 0, 0);
        waitSleep(760.0);
        SendMessageW(mainHwnd, kMsgTestStripPointer, 900, 1080);
        const bool reachedSlideOut = waitUntil(420.0, [&] { return SendMessageW(mainHwnd, kMsgTestStripQuery, 7, 0) == 5; }, 2);
        recorder.clearSamples();
        waitSleep(75.0);
        const size_t revIdx = recorder.sampleCount();
        SendMessageW(mainHwnd, kMsgTestStripPointer, 200, 10);
        waitSleep(760.0);
        const auto sRev = recorder.takeSamples();
        appendCsvPhase(csv, run + 1, "midReversal", sRev);
        const double revMs = (revIdx > 0 && !sRev.empty())
            ? sRev[std::min(revIdx, sRev.size() - 1)].timestampMs
            : (sRev.empty() ? 0.0 : 0.5 * (sRev.front().timestampMs + sRev.back().timestampMs));
        ContinuityParams revParams{};
        revParams.allowSignFlip = true;
        auto rRev = analyzeContinuity(mapRightX1080(sRev), revMs, revParams);
        if (!reachedSlideOut) {
            rRev.verdict = Verdict::Fail;
            rRev.failKind = FailKind::InvalidInput;
            rRev.reason = "did not reach SlidingOut before reversal";
        }
        logLine("  [Run " + std::to_string(run + 1) + "] midReversal(SlidingOut->ShownFlat): verdict=" + verdictStr(rRev.verdict) +
            " failKind=" + failKindStr(rRev.failKind) + " (" + rRev.reason + ")" +
            " maxStep=" + std::to_string(rRev.maxStepValueDelta) +
            " maxFlip=" + std::to_string(rRev.maxSignFlipJumpPerSec) +
            " maxAccel=" + std::to_string(rRev.maxObservedAccelPerSec2));
        revRuns.push_back(rRev);

        // 7) midTiltReversal (Tilting -> ShownFlat): prime unhovered baseline -> leave (Tilting 190ms) ->
        //    at 85 ms move pointer back inside unhovered strip zone (200, 10) -> settle 320 ms
        primeFreshBaseline(mainHwnd, recorder);
        SendMessageW(mainHwnd, kMsgTestStripPointer, 900, 1080);
        waitSleep(85.0);
        const size_t tiltRevIdx = recorder.sampleCount();
        SendMessageW(mainHwnd, kMsgTestStripPointer, 200, 10);
        waitSleep(320.0);
        const auto sTiltRev = recorder.takeSamples();
        appendCsvPhase(csv, run + 1, "midTiltReversal", sTiltRev);
        const double tiltRevMs = (tiltRevIdx > 0 && !sTiltRev.empty())
            ? sTiltRev[std::min(tiltRevIdx, sTiltRev.size() - 1)].timestampMs
            : (sTiltRev.empty() ? 0.0 : 0.5 * (sTiltRev.front().timestampMs + sTiltRev.back().timestampMs));
        const auto rTiltRev = analyzeContinuity(mapRightX1080(sTiltRev), tiltRevMs, revParams);
        logLine("  [Run " + std::to_string(run + 1) + "] midTiltReversal(Tilting->ShownFlat): verdict=" + verdictStr(rTiltRev.verdict) +
            " failKind=" + failKindStr(rTiltRev.failKind) + " (" + rTiltRev.reason + ")" +
            " maxStep=" + std::to_string(rTiltRev.maxStepValueDelta) +
            " maxAccel=" + std::to_string(rTiltRev.maxObservedAccelPerSec2));
        tiltRevRuns.push_back(rTiltRev);

        // Hide strip before next round
        SendMessageW(mainHwnd, kMsgTestStripPointer, 900, 1080);
        waitSleep(600.0);
        if (run == 0) recorder.finishRecording();
    }
    csv.close();

    // Query StageDeckTest.exe split render timing (drawCpuMs vs presentWaitMs) & working set memory
    const double avgDrawMs = static_cast<double>(SendMessageW(mainHwnd, kMsgTestStripQuery, 2, 0)) / 1000.0;
    const double maxDrawMs = static_cast<double>(SendMessageW(mainHwnd, kMsgTestStripQuery, 3, 0)) / 1000.0;
    const double avgWaitMs = static_cast<double>(SendMessageW(mainHwnd, kMsgTestStripQuery, 4, 0)) / 1000.0;
    const double maxWaitMs = static_cast<double>(SendMessageW(mainHwnd, kMsgTestStripQuery, 5, 0)) / 1000.0;
    const uint64_t renderFrames = static_cast<uint64_t>(SendMessageW(mainHwnd, kMsgTestStripQuery, 1, 0));

    PROCESS_MEMORY_COUNTERS_EX pmc{};
    double workingSetMb = 0.0;
    if (GetProcessMemoryInfo(appProc.processHandle(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        workingSetMb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }

    recorder.stop();
    shutdownStageDeckApp(appProc, mainHwnd);
    helperProc.terminateAndClose();

    auto recordFive = [&](const char* name, const std::vector<CurveAnalysisResult>& runs, const std::vector<IntervalStats>& ivs) -> Verdict {
        const FiveRunSummary sum = aggregateFiveRuns(runs, ivs);
        std::ostringstream d;
        d << std::fixed << std::setprecision(2)
          << "(runs=" << sum.runCount << " worstMaxCpErr=" << sum.worstMaxCheckpointErrMs << "ms"
          << " worstDurErr=" << sum.worstAbsDurationErrPct << "% worstMaxInterval=" << sum.worstMaxIntervalMs
          << "ms lowestFps=" << sum.lowestEffectiveFps << " totalDrops=" << sum.totalDroppedFrames << ")";
        record(name, sum.verdict, d.str());
        return sum.verdict;
    };

    outNormalSlideInOk = (recordFive("A3-2c slideIn (5 runs, 10/25/50/75/90% <= 16.7ms, dur <= 5%)", slideInRuns, slideInIvs) == Verdict::Pass);
    recordFive("A3-2d hover (5 runs, 10/25/50/75/90% <= 16.7ms, dur <= 5%)", hoverRuns, hoverIvs);
    recordFive("A3-2e scroll (5 runs, 10/25/50/75/90% <= 16.7ms, dur <= 5%)", scrollRuns, scrollIvs);
    outNormalTiltOk = (recordFive("A3-2f leave-tilt segment (5 runs, exp 190ms)", tiltRuns, tiltIvs) == Verdict::Pass);
    recordFive("A3-2g leave-slideOut segment (5 runs, exp 183ms)", slideOutRuns, slideOutIvs);

    // Absolute pixel geometry checks across 5 runs (worst <= 2.0 px)
    {
        bool allHaveVals = (slideInRuns.size() == 5 && hoverRuns.size() == 5 && scrollRuns.size() == 5 && tiltRuns.size() == 5);
        double wSlideEndErr = 0.0;
        double wHoverStartErr = 0.0;
        double wHoverEndErr = 0.0;
        double wScrollDispErr = 0.0;
        double wTiltEndErr = 0.0;
        if (allHaveVals) {
            for (size_t i = 0; i < 5; ++i) {
                wSlideEndErr = std::max(wSlideEndErr, std::fabs(slideInRuns[i].measuredEndValue - 383.0));
                wHoverStartErr = std::max(wHoverStartErr, std::fabs(hoverRuns[i].measuredStartValue - 347.0));
                wHoverEndErr = std::max(wHoverEndErr, std::fabs(hoverRuns[i].measuredEndValue - 395.58));
                wScrollDispErr = std::max(wScrollDispErr, std::fabs(std::fabs(scrollRuns[i].measuredEndValue - scrollRuns[i].measuredStartValue) - 307.0));
                wTiltEndErr = std::max(wTiltEndErr, std::fabs(tiltRuns[i].measuredEndValue - tiltRightExp));
                if (slideInRuns[i].measuredEndValue <= 300.0 || hoverRuns[i].measuredEndValue <= 350.0 ||
                    tiltRuns[i].measuredEndValue <= 200.0) {
                    allHaveVals = false;
                }
            }
        }
        const double maxGeomErr = std::max({ wSlideEndErr, wHoverStartErr, wHoverEndErr, wScrollDispErr, wTiltEndErr });
        std::ostringstream dg;
        dg << std::fixed << std::setprecision(3)
           << "(worstErr=" << maxGeomErr << "px"
           << " slideEndErr=" << wSlideEndErr << "px[exp 383.0]"
           << " hoverStartErr=" << wHoverStartErr << "px[exp 347.0]"
           << " hoverEndErr=" << wHoverEndErr << "px[exp 395.58]"
           << " scrollDispErr=" << wScrollDispErr << "px[exp 307.0]"
           << " tiltEndErr=" << wTiltEndErr << "px[exp " << tiltRightExp << "])";
        recordBool("A3-2geom Absolute card pixel geometry (5-run worst <= 2.0 px)", allHaveVals && maxGeomErr <= 2.0, dg.str());
    }

    // Leave segmented 433 ms total worst
    {
        Verdict v = Verdict::Pass;
        double worstTotalErrPct = 0.0;
        double worstHoldErrMs = 0.0;
        for (const auto& lr : leaveRuns) {
            worstTotalErrPct = std::max(worstTotalErrPct, std::fabs(lr.totalErrorPct));
            worstHoldErrMs = std::max(worstHoldErrMs, std::fabs(lr.holdMeasuredMs - lr.holdExpectedMs));
            if (lr.verdict == Verdict::Fail) v = Verdict::Fail;
            else if (lr.verdict == Verdict::Unverified && v != Verdict::Fail) v = Verdict::Unverified;
        }
        std::ostringstream d;
        d << std::fixed << std::setprecision(2)
          << "(worstHoldErr=" << worstHoldErrMs << "ms [exp 60ms] worstTotalLeaveErr=" << worstTotalErrPct << "% [exp 433ms])";
        record("A3-2h leave total segmented (190+60+183=433ms, 5 runs <= 5%)", v, d.str());
    }

    auto recordContinuity5 = [&](const char* name, const std::vector<ContinuityAnalysisResult>& rs) {
        Verdict v = Verdict::Pass;
        double worstAccel = 0.0;
        double worstStep = 0.0;
        for (const auto& r : rs) {
            worstAccel = std::max(worstAccel, r.maxObservedAccelPerSec2);
            worstStep = std::max(worstStep, r.maxStepValueDelta);
            if (r.verdict == Verdict::Fail) v = Verdict::Fail;
            else if (r.verdict == Verdict::Unverified && v != Verdict::Fail) v = Verdict::Unverified;
        }
        std::ostringstream d;
        d << std::fixed << std::setprecision(2) << "(runs=" << rs.size()
          << " worstStep=" << worstStep << " worstAccel=" << worstAccel << ")";
        record(name, v, d.str());
    };
    recordContinuity5("A3-2i midReversal (SlidingOut -> ShownFlat) C0/C1 continuity (5 runs)", revRuns);
    recordContinuity5("A3-2m midTiltReversal (Tilting -> ShownFlat) C0/C1 continuity (5 runs)", tiltRevRuns);
    recordContinuity5("A3-2j midRetarget C0/C1 continuity (5 runs)", retargetRuns);

    // Log every single active interval > 16.7 ms across all 5 runs and count non-first violations.
    int totalOver16_7All = static_cast<int>(allOver16_7.size());
    int nonFirstOver16_7All = 0;
    logLine("\n--- Active Intervals > 16.7 ms Across All 5 Runs (only intervalIdx==0 first frame allowed) ---");
    if (allOver16_7.empty()) {
        logLine("  NONE (0 intervals > 16.7 ms across all 5 runs)");
    } else {
        for (const auto& e : allOver16_7) {
            if (!e.isFirst) ++nonFirstOver16_7All;
            std::ostringstream eo;
            eo << std::fixed << std::setprecision(2)
               << "  [>16.7ms] run=" << e.run
               << " phase=" << e.phase
               << " intervalIdx=" << e.intervalIdx
               << " dt=" << e.intervalMs << "ms"
               << " classification=" << (e.isFirst ? "FIRST_FRAME_ALLOWED" : "NON_FIRST_VIOLATION");
            logLine(eo.str());
        }
    }

    // Overall MP4 recording verification (Run 1 active capture intervals + 5-run non-first >16.7ms gate)
    const IntervalStats mp4Stats = analyzeFrameIntervals(run1ActiveTs, expectedCaptureHz, 1.0);
    std::error_code ec;
    const uint64_t mp4Bytes = std::filesystem::exists(mp4Path, ec) ? std::filesystem::file_size(mp4Path, ec) : 0;
    const uint64_t mp4Written = recorder.mp4FramesWritten();
    {
        std::ostringstream d;
        d << std::fixed << std::setprecision(2)
          << "(file=phase3_anim_capture.mp4 bytes=" << mp4Bytes
          << " written=" << mp4Written
          << " activeFps=" << mp4Stats.effectiveFps
          << " avgInterval=" << mp4Stats.avgIntervalMs << "ms"
          << " minInterval=" << mp4Stats.minIntervalMs << "ms"
          << " maxInterval=" << mp4Stats.maxIntervalMs << "ms"
          << " over16.7msTotal=" << totalOver16_7All
          << " over16.7msNonFirst=" << nonFirstOver16_7All
          << " dropped=" << mp4Stats.droppedFrames
          << " dropRate=" << mp4Stats.dropRatePct << "%"
          << " method=WGC+MediaFoundation_H264_" << recorder.mp4Width() << "x" << recorder.mp4Height() << ")";
        if (!recorder.mp4WasOpened() || mp4Bytes < 4096 || mp4Written < 60) {
            record("A3-2k 60+ fps screen capture MP4 recording (non-first >16.7ms == 0)", Verdict::Unverified,
                d.str() + (recorder.mp4Error().empty() ? "" : (" err=" + recorder.mp4Error())));
        } else {
            const Verdict kVerdict = (mp4Stats.verdict == Verdict::Pass && nonFirstOver16_7All > 0)
                ? Verdict::Fail : mp4Stats.verdict;
            record("A3-2k 60+ fps screen capture MP4 recording (non-first >16.7ms == 0)", kVerdict, d.str());
        }
    }

    // Section 11.8 Performance report (split draw CPU vs Present wait, max interval listed separately)
    {
        std::ostringstream p;
        p << std::fixed << std::setprecision(3)
          << "\n--- Performance Summary (Section 11.8) ---\n"
          << "  DisplayRefreshHz: " << displayRefreshHz << " Hz\n"
          << "  RenderFrames: " << renderFrames << "\n"
          << "  DrawCpuMs (excl. VSync): avg=" << avgDrawMs << " ms, max=" << maxDrawMs << " ms (spec < 4 ms)\n"
          << "  PresentWaitMs (syncInterval=0): avg=" << avgWaitMs << " ms, max=" << maxWaitMs << " ms\n"
          << "  ScreenCaptureCadence (Run 1 active): " << mp4Stats.effectiveFps << " fps, avgInterval="
          << mp4Stats.avgIntervalMs << " ms, minInterval=" << mp4Stats.minIntervalMs
          << " ms, over16.7ms(5-run total/nonFirst)=" << totalOver16_7All << "/" << nonFirstOver16_7All
          << ", dropped=" << mp4Stats.droppedFrames << " (" << mp4Stats.dropRatePct << "%)\n"
          << "  60HzCadenceVerification: " << (displayRefreshHz == 60 ? "measured above" : ("未验证（当前屏幕 " + std::to_string(displayRefreshHz) + " Hz）")) << "\n"
          << "  MaxFrameIntervalMs (Run 1 active): " << mp4Stats.maxIntervalMs << " ms\n"
          << "  StageDeckTest WorkingSet: " << workingSetMb << " MB (spec < 300 MB)\n"
          << "  Unmeasured (other phases/duration): click-to-first-frame, drag-follow-latency, 24h-endurance\n";
        logLine(p.str());
        recordBool("A3-2l Section 11.8 CPU draw (< 4 ms avg) & memory (< 300 MB) budgets",
            renderFrames >= 100 && avgDrawMs < 4.0 && workingSetMb > 0.0 && workingSetMb < 300.0,
            "(avgDrawMs=" + std::to_string(avgDrawMs) + " maxDrawMs=" + std::to_string(maxDrawMs) +
            " workingSetMB=" + std::to_string(workingSetMb) + ")");
    }
}

// ===========================================================================================================
// Case 3: Real WGC counterexamples (duration +20%, linear curve, tilt 30 deg -> MUST fail)
// ===========================================================================================================
void runRealCaptureCounterexamples(
    const std::filesystem::path& testExe,
    const std::filesystem::path& selfExe,
    const std::filesystem::path& evDir,
    bool normalSlideInOk,
    bool normalTiltOk) {
    logLine("\n=== [A3-RealCaptureCounterexamples] Real WGC Counterexamples (must detect & FAIL for exact FailKind) ===");
    const motion::MotionTokens tok = motion::kDefaultMotion;

    verify::ScopedChildProcess helperProc;
    DWORD helperPid = 0;
    if (!launchHelper(selfExe, helperProc, helperPid)) {
        recordBool("A3-3 Launch solid helper windows for counterexamples", false);
        return;
    }

    auto runSlideInCex = [&](const char* caseName, const std::wstring& tag,
        const std::wstring& logName, const std::wstring& extraFlag, FailKind expectedKind, bool checkDurWithin5) {
        verify::ScopedChildProcess appProc;
        HWND mainHwnd = nullptr;
        const bool ok = launchStageDeckApp(
            testExe, helperPid, tag, evDir / (tag + L"_j.txt"), evDir / logName,
            L"--test-no-mouse-hook --test-allow-overlay-capture " + extraFlag,
            appProc, mainHwnd);
        if (!ok) {
            recordBool(caseName, false, "failed to launch StageDeckTest");
            return;
        }
        const HWND overlayHwnd = reinterpret_cast<HWND>(SendMessageW(mainHwnd, kMsgTestStripQuery, 6, 0));
        SendMessageW(mainHwnd, kMsgTestStripReveal, 0, 0);
        waitSleep(950.0);

        OverlayWgcRecorder rec;
        std::string err;
        if (!overlayHwnd || !rec.start(overlayHwnd, {}, err)) {
            recordBool(caseName, false, err);
            shutdownStageDeckApp(appProc, mainHwnd);
            return;
        }
        waitSleep(150.0);
        std::string colDetail;
        const bool colOk = rec.detectColorsFromLatestFrame(colDetail);

        SendMessageW(mainHwnd, kMsgTestStripPointer, 900, 1080);
        waitSleep(750.0);
        rec.clearSamples();
        SendMessageW(mainHwnd, kMsgTestStripReveal, 0, 0);
        waitSleep(1000.0);
        const auto samples = rec.takeSamples();
        rec.stop();
        shutdownStageDeckApp(appProc, mainHwnd);

        const auto res = analyzeCurveFromData(slideInFromVisible(mapRightX1080(samples), kSlideInStartX), tok.slideIn, +1.0, 300.0, 0.35, 60.0);
        const bool durMatch = !checkDurWithin5 || (std::fabs(res.durationErrorPct) <= 5.0);
        const bool pass = normalSlideInOk && colOk &&
            res.verdict == Verdict::Fail &&
            res.failKind == expectedKind &&
            res.measuredDurationMs > 0.0 &&
            durMatch;
        recordBool(caseName, pass,
            "(normalPass=" + std::to_string(normalSlideInOk ? 1 : 0) +
            " detected=" + std::string(verdictStr(res.verdict)) +
            " failKind=" + std::string(failKindStr(res.failKind)) +
            " expKind=" + std::string(failKindStr(expectedKind)) +
            " reason=" + res.reason +
            " dur=" + std::to_string(res.measuredDurationMs) +
            " durErrPct=" + std::to_string(res.durationErrorPct) +
            " maxCpErr=" + std::to_string(res.maxAbsCheckpointErrMs) + ")");
    };

    runSlideInCex("A3-3a Real WGC Counterexample: duration +20% (--test-duration-scale 1.2) -> FAIL(DurationOutOfRange)",
        L"p3_cex_a", L"p3_cex_a_app.log", L"--test-duration-scale 1.20", FailKind::DurationOutOfRange, false);
    runSlideInCex("A3-3b Real WGC Counterexample: linear curve (--test-linear-curves) -> FAIL(CheckpointOutOfRange)",
        L"p3_cex_b", L"p3_cex_b_app.log", L"--test-linear-curves", FailKind::CheckpointOutOfRange, true);

    // 3c: tilt angle 30 deg instead of 36 deg
    {
        verify::ScopedChildProcess appProc;
        HWND mainHwnd = nullptr;
        const bool ok = launchStageDeckApp(
            testExe, helperPid, L"p3_cex_c", evDir / L"p3_cex_c_j.txt", evDir / L"p3_cex_c_app.log",
            L"--test-no-mouse-hook --test-allow-overlay-capture --test-tilt-deg 30.0",
            appProc, mainHwnd);
        if (!ok) {
            recordBool("A3-3c Real WGC Counterexample: tilt 30 deg -> FAIL(GeometryOutOfRange)", false, "failed to launch StageDeckTest");
        } else {
            const HWND overlayHwnd = reinterpret_cast<HWND>(SendMessageW(mainHwnd, kMsgTestStripQuery, 6, 0));
            SendMessageW(mainHwnd, kMsgTestStripReveal, 0, 0);
            waitSleep(750.0);

            OverlayWgcRecorder rec;
            std::string err;
            if (!overlayHwnd || !rec.start(overlayHwnd, {}, err)) {
                recordBool("A3-3c Real WGC Counterexample: tilt 30 deg -> FAIL(GeometryOutOfRange)", false, err);
            } else {
                waitSleep(150.0);
                std::string colDetail;
                const bool colOk = rec.detectColorsFromLatestFrame(colDetail);
                rec.clearSamples();
                SendMessageW(mainHwnd, kMsgTestStripPointer, 900, 1080);
                waitSleep(650.0);
                const auto leaveSamples = rec.takeSamples();
                rec.stop();

                double measuredMinTiltedX = 999.0;
                // Identify the frame immediately before the >= 25 ms tilted-hold gap (tilt = 1.0 plateau)
                for (size_t i = 1; i < leaveSamples.size(); ++i) {
                    const double dt = leaveSamples[i].timestampMs - leaveSamples[i - 1].timestampMs;
                    const double prevX = leaveSamples[i - 1].rightX1080;
                    if (dt >= 25.0 && prevX > 260.0 && prevX < 370.0) {
                        measuredMinTiltedX = prevX;
                    }
                }
                if (measuredMinTiltedX > 900.0) {
                    bool enteredTilted = false;
                    for (const auto& s : leaveSamples) {
                        if (s.rightX1080 < 340.0) enteredTilted = true;
                        if (enteredTilted && s.rightX1080 > 290.0 && s.rightX1080 < measuredMinTiltedX) {
                            measuredMinTiltedX = s.rightX1080;
                        }
                    }
                }
                const auto geomRes = analyzeTiltedGeometryFromRightX(measuredMinTiltedX, 347.0, 36.0, 2345.0, 36.0, 2.0);
                const bool pass = normalTiltOk && colOk &&
                    measuredMinTiltedX > 260.0 && measuredMinTiltedX < 370.0 &&
                    geomRes.verdict == Verdict::Fail &&
                    geomRes.failKind == FailKind::GeometryOutOfRange &&
                    std::fabs(geomRes.impliedAngleDeg - 30.0) <= 2.0;
                recordBool("A3-3c Real WGC Counterexample: tilt 30 deg (--test-tilt-deg 30.0) -> FAIL(GeometryOutOfRange)",
                    pass,
                    "(normalPass=" + std::to_string(normalTiltOk ? 1 : 0) +
                    " failKind=" + std::string(failKindStr(geomRes.failKind)) +
                    " measuredRightX=" + std::to_string(measuredMinTiltedX) +
                    " expected36deg=" + std::to_string(geomRes.expectedRightX) +
                    " errPx=" + std::to_string(geomRes.errorPx) +
                    " impliedDeg=" + std::to_string(geomRes.impliedAngleDeg) + ")");
            }
            shutdownStageDeckApp(appProc, mainHwnd);
        }
    }

    helperProc.terminateAndClose();
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (argc == 2 && std::wcscmp(argv[1], L"--anim-helper") == 0) {
        return helper::run();
    }

    verify::CpGuard cpGuard;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    if (argc > 1) {
        std::printf("未知参数。用法: StageDeckPhase3AnimVerify.exe（无参数）\n");
        return verify::kExitBadArgs;
    }

    const std::filesystem::path self = verify::selfPath();
    const std::filesystem::path root = verify::projectRoot(self);
    const std::filesystem::path sdRel = verify::stageDeckExeFromSelf(self);
    const std::filesystem::path sdTest = self.parent_path().parent_path() / L"src" / L"StageDeckTest.exe";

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
                root / L"tests" / L"phase3_anim_verify.cpp",
                root / L"tests" / L"phase3_anim_analysis.h",
                root / L"tests" / L"phase3_anim_analysis.cpp",
                root / L"tests" / L"phase3_anim_measure.h",
                root / L"tests" / L"phase3_video_writer.h",
                root / L"tests" / L"phase3_pixels.h",
            },
        },
        {
            sdRel,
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
        {
            sdTest,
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

    const std::filesystem::path evDir = pre.root / L"evidence" / L"phase3_anim";
    const std::wstring ts = verify::timestamp();
    const std::vector<std::wstring> evidenceFiles = {
        L"phase3_anim_verify.log",
        L"phase3_anim_frames.csv",
        L"phase3_anim_capture.mp4",
        L"p3_anim_app.log",
        L"p3_anim_j.txt",
        L"p3_rel_app.log",
        L"p3_rel_j.txt",
        L"p3_cex_a_app.log",
        L"p3_cex_b_app.log",
        L"p3_cex_c_app.log",
    };
    std::vector<std::pair<std::wstring, std::wstring>> archived;
    if (!verify::archiveExistingEvidence(evDir, evidenceFiles, ts, archived)) {
        return verify::kExitEvidenceError;
    }

    const std::filesystem::path logPath = evDir / L"phase3_anim_verify.log";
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

    int displayRefreshHz = 0;
    {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1) {
            displayRefreshHz = static_cast<int>(dm.dmDisplayFrequency);
        }
    }

    {
        std::ostringstream hdr;
        hdr << "============================================================\n"
            << " StageDeck Phase 3 Screen Animation Verification Suite\n"
            << " ThreadDesktop: " << wideToUtf8(pre.desktopName)
            << " | PrimaryMonitor: " << pre.screenW << "x" << pre.screenH
            << " | DisplayHz: " << displayRefreshHz << " Hz"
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

    const HRESULT hrRo = RoInitialize(RO_INIT_MULTITHREADED);
    const bool roInit = SUCCEEDED(hrRo);

    auto runCase = [&](const char* caseId, double limitSec, auto&& fn) {
        g_runtime.setCaseDeadline(caseId, limitSec);
        try {
            fn();
        } catch (const verify::CaseAbort& e) {
            recordBool(caseId, false, std::string("(") + e.why + ")");
        } catch (const std::exception& e) {
            recordBool(caseId, false, std::string("(exception: ") + e.what() + ")");
        } catch (...) {
            recordBool(caseId, false, "(unknown exception)");
        }
        g_runtime.clearCaseDeadline();
    };

    const double t0 = verify::nowMs();
    bool normalSlideInOk = false;
    bool normalTiltOk = false;
    runCase("A3-ReleaseExclusion", 20.0, [&] {
        runReleaseExclusionTest(pre.stageDeckExe, self, evDir);
    });
    runCase("A3-ScreenAnim5xAndPerf", 90.0, [&] {
        runScreenAnim5xAndPerfTest(sdTest, self, evDir, displayRefreshHz, normalSlideInOk, normalTiltOk);
    });
    runCase("A3-RealCaptureCounterexamples", 45.0, [&] {
        runRealCaptureCounterexamples(sdTest, self, evDir, normalSlideInOk, normalTiltOk);
    });
    const double elapsedSec = (verify::nowMs() - t0) / 1000.0;

    if (roInit) RoUninitialize();

    const int finalExit = (g_fail > 0) ? verify::kExitFail : (g_unverified > 0 ? 2 : verify::kExitPass);
    {
        std::ostringstream sum;
        sum << "\n============================================================\n"
            << " Phase 3 Screen Animation Summary (" << std::fixed << std::setprecision(1) << elapsedSec
            << " s): PASS=" << g_pass << "  FAIL=" << g_fail << "  未验证=" << g_unverified
            << "  退出码=" << finalExit << "\n"
            << "============================================================";
        logLine(sum.str());
    }

    g_runtime.stopMonitor();
    if (g_logFile.is_open()) {
        g_logFile.flush();
        g_logFile.close();
    }
    return finalExit;
}
