#include "visual/CaptureService.h"

#include <commctrl.h>
#include <commoncontrols.h>
#include <dwmapi.h>
#include <dxgi1_3.h>
#include <shellapi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace stagedeck::visual {
namespace {

using Microsoft::WRL::ComPtr;
namespace capture = winrt::Windows::Graphics::Capture;
namespace directx = winrt::Windows::Graphics::DirectX;
namespace direct3d = winrt::Windows::Graphics::DirectX::Direct3D11;
using Clock = std::chrono::steady_clock;

bool matchesSource(const CaptureSource& source) {
    DWORD pid = 0;
    return source.hwnd && source.pid && IsWindow(source.hwnd) &&
        GetWindowThreadProcessId(source.hwnd, &pid) && pid == source.pid;
}

struct Notifications {
    HWND window = nullptr;
    UINT message = 0;
    std::mutex mutex;
    std::condition_variable wake;
    bool stopped = false;
    bool dirty = false;
    bool posted = false;
    Clock::time_point nextNotification{};

    void changed() {
        {
            std::lock_guard lock(mutex);
            if (stopped) return;
            dirty = true;
        }
        wake.notify_one();
    }

    void dispatch() {
        std::unique_lock lock(mutex);
        while (!stopped) {
            wake.wait(lock, [&] { return stopped || (dirty && !posted); });
            if (stopped) break;
            if (wake.wait_until(lock, nextNotification, [&] { return stopped; })) break;
            posted = true;
            dirty = false;
            nextNotification = Clock::now() + std::chrono::microseconds(33334);
            const HWND target = window;
            const UINT msg = message;
            lock.unlock();
            const bool sent = PostMessageW(target, msg, 0, 0) != FALSE;
            lock.lock();
            if (!sent) posted = false;
        }
    }
};

struct PendingFrame {
    std::mutex mutex;
    capture::Direct3D11CaptureFrame frame{ nullptr };
    bool stopped = false;
    bool recreating = false;
    bool paused = false;
    std::shared_ptr<Notifications> notifications;
    std::shared_ptr<void> readyEvent;
};

struct CaptureSession {
    capture::Direct3D11CaptureFramePool pool{ nullptr };
    capture::GraphicsCaptureSession session{ nullptr };
    winrt::event_token token{};
    bool subscribed = false;
    bool paused = false;
    std::shared_ptr<PendingFrame> pending;
    winrt::Windows::Graphics::SizeInt32 size{};

    ~CaptureSession() { stop(); }

    void setPaused(bool value) noexcept {
        paused = value;
        if (pending) {
            std::lock_guard lock(pending->mutex);
            pending->paused = value;
            if (value && pending->frame) {
                try { pending->frame.Close(); } catch (...) {}
                pending->frame = nullptr;
            }
        }
        if (session) {
            try {
                session.MinUpdateInterval(value
                    ? std::chrono::seconds(60)
                    : std::chrono::microseconds(33334));
            } catch (...) {}
        }
    }

    void stop() noexcept {
        if (pending) {
            std::lock_guard lock(pending->mutex);
            pending->stopped = true;
            pending->readyEvent.reset();
            try { if (pending->frame) pending->frame.Close(); } catch (...) {}
            pending->frame = nullptr;
        }
        try { if (pool && subscribed) pool.FrameArrived(token); } catch (...) {}
        subscribed = false;
        try { if (session) session.Close(); } catch (...) {}
        try {
            if (pool) {
                while (auto f = pool.TryGetNextFrame()) f.Close();
                pool.Close();
            }
        } catch (...) {}
        session = nullptr;
        pool = nullptr;
    }

    bool start(const direct3d::IDirect3DDevice& device, HWND hwnd,
        const std::shared_ptr<Notifications>& notifications,
        std::shared_ptr<void> readyEvent = nullptr) {
        try {
            auto factory = winrt::get_activation_factory<capture::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
            capture::GraphicsCaptureItem item{ nullptr };
            winrt::check_hresult(factory->CreateForWindow(hwnd,
                winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(), winrt::put_abi(item)));
            size = item.Size();
            if (size.Width <= 0 || size.Height <= 0) return false;
            pool = capture::Direct3D11CaptureFramePool::CreateFreeThreaded(device,
                directx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 1, size);
            session = pool.CreateCaptureSession(item);
            try { session.IsCursorCaptureEnabled(false); } catch (...) {}
            try { session.IsBorderRequired(false); } catch (...) {}
            try {
                session.MinUpdateInterval(notifications ? std::chrono::microseconds(33334) : std::chrono::microseconds(0));
            } catch (...) {}
            // ReportOnly preserves complete frame contents. The compositor supplies frames when dirty.
            try { session.DirtyRegionMode(capture::GraphicsCaptureDirtyRegionMode::ReportOnly); } catch (...) {}
            pending = std::make_shared<PendingFrame>();
            pending->notifications = notifications;
            pending->readyEvent = std::move(readyEvent);
            const auto state = pending;
            token = pool.FrameArrived([state](const auto& sender, const auto&) {
                try {
                    auto next = sender.TryGetNextFrame();
                    if (!next) return;
                    std::shared_ptr<Notifications> notify;
                    {
                        std::lock_guard lock(state->mutex);
                        if (state->stopped || state->recreating || state->paused) { next.Close(); return; }
                        if (state->frame) state->frame.Close();
                        state->frame = std::move(next);
                        if (state->readyEvent) {
                            SetEvent(state->readyEvent.get());
                        }
                        notify = state->notifications;
                    }
                    if (notify) notify->changed();
                } catch (...) {}
            });
            subscribed = true;
            paused = false;
            session.StartCapture();
            return true;
        } catch (...) {
            stop();
            return false;
        }
    }
};

int iconPixelSize(HICON icon) noexcept {
    if (!icon) return 0;
    ICONINFO ii{};
    if (!GetIconInfo(icon, &ii)) return 0;
    int sizePx = 0;
    BITMAP bmp{};
    if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bmp), &bmp)) {
        sizePx = std::max(std::abs(bmp.bmWidth), std::abs(bmp.bmHeight));
    } else if (ii.hbmMask && GetObjectW(ii.hbmMask, sizeof(bmp), &bmp)) {
        sizePx = std::max(std::abs(bmp.bmWidth), std::abs(bmp.bmHeight) / (ii.hbmColor ? 1 : 2));
    }
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    return sizePx;
}

DWORD resolveTargetIconPid(HWND hwnd, DWORD pid) noexcept {
    wchar_t cls[128]{};
    if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) > 0 &&
        wcscmp(cls, L"ApplicationFrameWindow") == 0) {
        if (HWND core = FindWindowExW(hwnd, nullptr, L"Windows.UI.Core.CoreWindow", nullptr)) {
            DWORD childPid = 0;
            GetWindowThreadProcessId(core, &childPid);
            if (childPid != 0 && childPid != pid) return childPid;
        }
    }
    return pid;
}

HICON extractJumboShellIcon(const wchar_t* exePath) noexcept {
    using SHGetImageListFn = HRESULT (WINAPI*)(int, REFIID, void**);
    static auto fn = reinterpret_cast<SHGetImageListFn>(
        GetProcAddress(GetModuleHandleW(L"shell32.dll"), "SHGetImageList"));
    if (!fn) return nullptr;
    SHFILEINFOW sfi{};
    if (!SHGetFileInfoW(exePath, 0, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX)) return nullptr;
    IImageList* iml = nullptr;
    // SHIL_JUMBO (4) provides 256x256 system icons when available.
    if (FAILED(fn(4, IID_PPV_ARGS(&iml))) || !iml) return nullptr;
    HICON icon = nullptr;
    iml->GetIcon(sfi.iIcon, ILD_TRANSPARENT, &icon);
    iml->Release();
    return icon;
}

std::wstring toLowerPath(const wchar_t* s, size_t len) {
    std::wstring out(s, len);
    for (wchar_t& ch : out) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return out;
}

bool queryProcessImagePath(DWORD pid, std::wstring& outPath) {
    outPath.clear();
    if (pid == 0) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    wchar_t stackBuf[1024]{};
    DWORD length = static_cast<DWORD>(std::size(stackBuf));
    if (QueryFullProcessImageNameW(process, 0, stackBuf, &length) && length > 0) {
        CloseHandle(process);
        outPath.assign(stackBuf, length);
        return true;
    }
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        std::wstring dynBuf(32768, L'\0');
        length = static_cast<DWORD>(dynBuf.size());
        if (QueryFullProcessImageNameW(process, 0, dynBuf.data(), &length) && length > 0) {
            CloseHandle(process);
            dynBuf.resize(length);
            outPath = std::move(dynBuf);
            return true;
        }
    }
    CloseHandle(process);
    return false;
}

struct CachedExeIcon {
    PreviewImage image;
    int sourcePx = 0;
};

PreviewImage uploadIconBitmapToGpu(ID3D11Device* device, HICON icon);

PreviewImage makeIconImage(
    ID3D11Device* device,
    HWND hwnd,
    DWORD pid,
    std::unordered_map<std::wstring, CachedExeIcon>& exeIconCache) {
    HICON fallbackSmall = nullptr;
    int fallbackSize = 0;
    auto keepBest = [&](HICON& candidate) {
        if (!candidate) return;
        const int sz = iconPixelSize(candidate);
        if (!fallbackSmall || sz > fallbackSize) {
            if (fallbackSmall) DestroyIcon(fallbackSmall);
            fallbackSmall = candidate;
            fallbackSize = sz;
            candidate = nullptr;
        } else {
            DestroyIcon(candidate);
            candidate = nullptr;
        }
    };
    for (const WPARAM kind : { static_cast<WPARAM>(ICON_BIG), static_cast<WPARAM>(ICON_SMALL2) }) {
        DWORD_PTR result = 0;
        if (SendMessageTimeoutW(hwnd, WM_GETICON, kind, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 30, &result) && result) {
            if (HICON icon = CopyIcon(reinterpret_cast<HICON>(result))) {
                if (iconPixelSize(icon) >= 128) {
                    if (fallbackSmall) DestroyIcon(fallbackSmall);
                    PreviewImage img = uploadIconBitmapToGpu(device, icon);
                    DestroyIcon(icon);
                    return img;
                }
                keepBest(icon);
            }
        }
    }
    if (const auto value = GetClassLongPtrW(hwnd, GCLP_HICON)) {
        if (HICON icon = CopyIcon(reinterpret_cast<HICON>(value))) {
            if (iconPixelSize(icon) >= 128) {
                if (fallbackSmall) DestroyIcon(fallbackSmall);
                PreviewImage img = uploadIconBitmapToGpu(device, icon);
                DestroyIcon(icon);
                return img;
            }
            keepBest(icon);
        }
    }

    const DWORD resolvedPid = resolveTargetIconPid(hwnd, pid);
    std::wstring exePath;
    if (queryProcessImagePath(resolvedPid, exePath)) {
        const std::wstring cacheKey = toLowerPath(exePath.data(), exePath.size());
        if (auto it = exeIconCache.find(cacheKey); it != exeIconCache.end()) {
            if (it->second.image && it->second.sourcePx >= fallbackSize) {
                if (fallbackSmall) DestroyIcon(fallbackSmall);
                return it->second.image;
            }
        } else {
            HICON exeBest = nullptr;
            int exeBestSize = 0;
            auto keepExe = [&](HICON& cand) {
                if (!cand) return;
                const int sz = iconPixelSize(cand);
                if (!exeBest || sz > exeBestSize) {
                    if (exeBest) DestroyIcon(exeBest);
                    exeBest = cand;
                    exeBestSize = sz;
                    cand = nullptr;
                } else {
                    DestroyIcon(cand);
                    cand = nullptr;
                }
            };
            for (int desired : { 256, 128 }) {
                HICON extracted = nullptr;
                UINT iconId = 0;
                if (PrivateExtractIconsW(exePath.c_str(), 0, desired, desired, &extracted, &iconId, 1, LR_DEFAULTCOLOR) > 0 && extracted) {
                    keepExe(extracted);
                    if (exeBestSize >= 96) break;
                }
            }
            if (exeBestSize < 96) {
                if (HICON jumbo = extractJumboShellIcon(exePath.c_str())) {
                    keepExe(jumbo);
                }
            }
            if (exeBestSize < 96) {
                SHFILEINFOW info{};
                if (SHGetFileInfoW(exePath.c_str(), 0, &info, sizeof(info), SHGFI_ICON | SHGFI_LARGEICON) && info.hIcon) {
                    keepExe(info.hIcon);
                }
            }
            if (exeBest) {
                PreviewImage exeImg = uploadIconBitmapToGpu(device, exeBest);
                DestroyIcon(exeBest);
                if (exeImg) {
                    if (exeIconCache.size() >= 128) exeIconCache.clear();
                    exeIconCache.emplace(cacheKey, CachedExeIcon{ exeImg, exeBestSize });
                    if (exeBestSize >= fallbackSize) {
                        if (fallbackSmall) DestroyIcon(fallbackSmall);
                        return exeImg;
                    }
                }
            } else {
                if (exeIconCache.size() >= 128) exeIconCache.clear();
                exeIconCache.emplace(cacheKey, CachedExeIcon{ {}, 0 });
            }
        }
    }

    HICON chosen = fallbackSmall ? fallbackSmall : CopyIcon(LoadIconW(nullptr, IDI_APPLICATION));
    if (!chosen) return {};
    PreviewImage result = uploadIconBitmapToGpu(device, chosen);
    DestroyIcon(chosen);
    return result;
}

std::vector<uint8_t> drawIconPixels(HICON icon, int side, uint8_t background) {
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = side;
    info.bmiHeader.biHeight = -side;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    HDC dc = CreateCompatibleDC(nullptr);
    if (!bitmap || !dc || !pixels) {
        if (bitmap) DeleteObject(bitmap);
        if (dc) DeleteDC(dc);
        return {};
    }
    const size_t count = static_cast<size_t>(side) * side * 4;
    std::memset(pixels, background, count);
    HGDIOBJ old = SelectObject(dc, bitmap);
    const bool drawn = DrawIconEx(dc, 0, 0, icon, side, side, 0, nullptr, DI_NORMAL) != FALSE;
    std::vector<uint8_t> result;
    if (drawn) result.assign(static_cast<uint8_t*>(pixels), static_cast<uint8_t*>(pixels) + count);
    SelectObject(dc, old);
    DeleteDC(dc);
    DeleteObject(bitmap);
    return result;
}

PreviewImage uploadIconBitmapToGpu(ID3D11Device* device, HICON icon) {
    if (!device || !icon) return {};
    const uint32_t side = (iconPixelSize(icon) >= 160) ? 256u : 128u;
    auto black = drawIconPixels(icon, static_cast<int>(side), 0);
    const auto white = drawIconPixels(icon, static_cast<int>(side), 255);
    if (black.empty() || white.size() != black.size()) return {};
    // Black/white compositing recovers alpha cleanly, clamping premultiplied RGB <= alpha to avoid gray edge halos.
    for (size_t i = 0; i < black.size(); i += 4) {
        const int transmitted = std::max({ static_cast<int>(white[i]) - black[i],
            static_cast<int>(white[i + 1]) - black[i + 1], static_cast<int>(white[i + 2]) - black[i + 2] });
        const uint8_t a = static_cast<uint8_t>(255 - std::clamp(transmitted, 0, 255));
        black[i + 3] = a;
        if (a == 0) {
            black[i + 0] = black[i + 1] = black[i + 2] = 0;
        } else {
            black[i + 0] = std::min(black[i + 0], a);
            black[i + 1] = std::min(black[i + 1], a);
            black[i + 2] = std::min(black[i + 2], a);
        }
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = side;
    desc.MipLevels = 0;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    PreviewImage result;
    if (SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &result.texture)) &&
        SUCCEEDED(device->CreateShaderResourceView(result.texture.Get(), nullptr, &result.srv))) {
        ComPtr<ID3D11DeviceContext> ctx;
        device->GetImmediateContext(&ctx);
        if (ctx) {
            ctx->UpdateSubresource(result.texture.Get(), 0, nullptr, black.data(), side * 4, 0);
            ctx->GenerateMips(result.srv.Get());
        }
        result.width = result.height = side;
    }
    return result;
}

struct SourceState {
    DWORD pid = 0;
    bool allowed = false;
    bool desiredAllowed = false;
    bool printWindowPreferred = true;
    bool printWindowFailed = false;
    Clock::time_point lastPrintWindowAt{};
    PreviewImage last;
    PreviewImage icon;
    std::unique_ptr<CaptureSession> capture;
    ComPtr<ID3D11Texture2D> staging;
    uint32_t stagingWidth = 0;
    uint32_t stagingHeight = 0;
    uint64_t pixelsHash = 0;
    bool hasPixelsHash = false;
    CaptureFrameStats stats{};
    bool gpuFastPathConfirmed = false;
    uint32_t retryBackoffMs = 500;
    Clock::time_point nextRetryAt{};

    void releaseStagingBuffers() noexcept {
        staging.Reset();
        stagingWidth = 0;
        stagingHeight = 0;
    }
};

uint64_t hashBgraPixels(const std::vector<uint8_t>& pixels) noexcept {
    // Fast 64-bit FNV-1a over 64-bit words (~0.2 ms for a 1080p frame) so we don't retain a per-window CPU copy.
    uint64_t h = 14695981039346656037ULL;
    const size_t n = pixels.size();
    const uint8_t* p = pixels.data();
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w = 0;
        std::memcpy(&w, p + i, 8);
        h ^= w;
        h *= 1099511628211ULL;
    }
    for (; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

CaptureFrameStats computeAlphaStats(
    const std::vector<uint8_t>& pixels,
    uint32_t width,
    uint32_t height,
    uint64_t nextSeq) noexcept {
    CaptureFrameStats st{};
    st.hasFrame = true;
    st.frameSeq = nextSeq;
    st.width = width;
    st.height = height;
    uint8_t minA = 255;
    uint8_t maxA = 0;
    bool hasZero = false;
    bool hasPartial = false;
    const uint32_t stepX = std::max(1u, width / 64u);
    const uint32_t stepY = std::max(1u, height / 64u);
    for (uint32_t y = 0; y < height; y += stepY) {
        const size_t rowOff = static_cast<size_t>(y) * static_cast<size_t>(width) * 4u;
        for (uint32_t x = 0; x < width; x += stepX) {
            const uint8_t a = pixels[rowOff + static_cast<size_t>(x) * 4u + 3u];
            if (a < minA) minA = a;
            if (a > maxA) maxA = a;
            if (a == 0) hasZero = true;
            else if (a < 255) hasPartial = true;
        }
    }
    st.minAlpha = minA;
    st.maxAlpha = maxA;
    st.hasTransparent = hasZero;
    st.hasPartialAlpha = hasPartial;
    return st;
}

bool queryWindowLwaInfo(HWND hwnd, bool& outIsUlw, bool& outHasColorKey, COLORREF& outKey, BYTE& outLwaAlpha) noexcept {
    outIsUlw = false;
    outHasColorKey = false;
    outKey = 0;
    outLwaAlpha = 255;
    if (!hwnd || !IsWindow(hwnd)) return false;
    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_LAYERED) == 0) return true;
    COLORREF key = 0;
    BYTE alpha = 255;
    DWORD flags = 0;
    if (!GetLayeredWindowAttributes(hwnd, &key, &alpha, &flags) || flags == 0) {
        outIsUlw = true;
        return true;
    }
    if ((flags & LWA_COLORKEY) != 0) {
        outHasColorKey = true;
        outKey = key;
    }
    if ((flags & LWA_ALPHA) != 0) {
        outLwaAlpha = alpha;
    }
    return true;
}

void fixupNonUlwGdiPixels(std::vector<uint8_t>& pixels, bool isUlw, bool hasAlpha, bool hasColorKey, COLORREF keyColor) noexcept {
    if (isUlw) return;
    const uint8_t kr = GetRValue(keyColor);
    const uint8_t kg = GetGValue(keyColor);
    const uint8_t kb = GetBValue(keyColor);
    if (!hasAlpha) {
        for (size_t i = 0; i + 3 < pixels.size(); i += 4) {
            if (hasColorKey && pixels[i + 0] == kb && pixels[i + 1] == kg && pixels[i + 2] == kr) {
                pixels[i + 0] = pixels[i + 1] = pixels[i + 2] = pixels[i + 3] = 0;
            } else {
                pixels[i + 3] = 255;
            }
        }
    } else if (hasColorKey) {
        for (size_t i = 0; i + 3 < pixels.size(); i += 4) {
            if (pixels[i + 0] == kb && pixels[i + 1] == kg && pixels[i + 2] == kr) {
                pixels[i + 0] = pixels[i + 1] = pixels[i + 2] = pixels[i + 3] = 0;
            }
        }
    }
}

struct ReusableDib {
    HDC memDc = nullptr;
    HBITMAP dib = nullptr;
    void* bits = nullptr;
    int width = 0;
    int height = 0;

    ~ReusableDib() { release(); }

    void release() noexcept {
        if (dib) { DeleteObject(dib); dib = nullptr; }
        if (memDc) { DeleteDC(memDc); memDc = nullptr; }
        bits = nullptr;
        width = 0;
        height = 0;
    }

    bool ensure(int w, int h) noexcept {
        if (w <= 0 || h <= 0) return false;
        if (dib && memDc && bits && width == w && height == h) {
            return true;
        }
        if (dib) { DeleteObject(dib); dib = nullptr; bits = nullptr; }
        if (!memDc) memDc = CreateCompatibleDC(nullptr);
        if (!memDc) {
            release();
            return false;
        }
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        dib = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!dib || !bits) {
            release();
            return false;
        }
        width = w;
        height = h;
        return true;
    }
};

struct PwCaptureResult {
    bool ok = false;
    bool unchanged = false;
    bool unsupported = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t hash = 0;
    std::vector<uint8_t> pixels;
};

PwCaptureResult capturePrintWindowToCpu(
    HWND hwnd,
    ReusableDib& dib,
    std::vector<uint8_t>& scratch,
    bool hasPrevHash,
    uint64_t prevHash,
    uint32_t prevW,
    uint32_t prevH) {
    PwCaptureResult out{};
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd) || IsHungAppWindow(hwnd)) {
        return out;
    }
    DWORD affinity = WDA_NONE;
    if (GetWindowDisplayAffinity(hwnd, &affinity) && affinity != WDA_NONE) {
        out.unsupported = true;
        return out;
    }
    // Hung-window isolation: probe responsiveness before calling PrintWindow.
    DWORD_PTR pingRes = 0;
    if (!SendMessageTimeoutW(hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 30, &pingRes)) {
        return out;
    }
    bool isUlw = false;
    bool hasColorKey = false;
    COLORREF keyColor = 0;
    BYTE lwaAlpha = 255;
    queryWindowLwaInfo(hwnd, isUlw, hasColorKey, keyColor, lwaAlpha);
    if (isUlw) {
        out.unsupported = true;
        return out;
    }

    RECT wr{};
    if (!GetWindowRect(hwnd, &wr) || wr.right <= wr.left || wr.bottom <= wr.top) return out;
    const int fullW = wr.right - wr.left;
    const int fullH = wr.bottom - wr.top;

    RECT ext = wr;
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &ext, sizeof(ext))) ||
        ext.right <= ext.left || ext.bottom <= ext.top) {
        ext = wr;
    }
    const int cropX = std::clamp<int>(ext.left - wr.left, 0, fullW - 1);
    const int cropY = std::clamp<int>(ext.top - wr.top, 0, fullH - 1);
    const int cropW = std::clamp<int>(ext.right - ext.left, 1, fullW - cropX);
    const int cropH = std::clamp<int>(ext.bottom - ext.top, 1, fullH - cropY);

    if (!dib.ensure(fullW, fullH)) return out;

    std::memset(dib.bits, 0, static_cast<size_t>(fullW) * static_cast<size_t>(fullH) * 4u);
    HGDIOBJ oldBmp = SelectObject(dib.memDc, dib.dib);
    const BOOL pwOk = PrintWindow(hwnd, dib.memDc, 0x00000002 /*PW_RENDERFULLCONTENT*/);
    SelectObject(dib.memDc, oldBmp);

    if (!pwOk) {
        out.unsupported = true;
        return out;
    }

    const auto* srcBytes = static_cast<const uint8_t*>(dib.bits);
    const size_t dstStride = static_cast<size_t>(cropW) * 4u;
    scratch.resize(dstStride * static_cast<size_t>(cropH));
    for (int y = 0; y < cropH; ++y) {
        const uint8_t* srcRow = srcBytes +
            (static_cast<size_t>(cropY + y) * static_cast<size_t>(fullW) + static_cast<size_t>(cropX)) * 4u;
        std::memcpy(scratch.data() + static_cast<size_t>(y) * dstStride, srcRow, dstStride);
    }
    bool anyNonZero = false;
    const size_t step = std::max<size_t>(4u, (scratch.size() / 4096u) & ~size_t(3u));
    for (size_t i = 0; i + 3 < scratch.size(); i += step) {
        if (scratch[i + 0] != 0 || scratch[i + 1] != 0 ||
            scratch[i + 2] != 0 || scratch[i + 3] != 0) {
            anyNonZero = true;
            break;
        }
    }
    if (!anyNonZero) {
        out.unsupported = true;
        return out;
    }

    // PrintWindow renders GDI surfaces with un-premultiplied/zero alpha in solid FillRect regions even if a title bar sets alpha=255.
    fixupNonUlwGdiPixels(scratch, false, false, hasColorKey, keyColor);
    const uint64_t h = hashBgraPixels(scratch);
    const uint32_t w32 = static_cast<uint32_t>(cropW);
    const uint32_t h32 = static_cast<uint32_t>(cropH);
    out.ok = true;
    out.width = w32;
    out.height = h32;
    out.hash = h;
    if (hasPrevHash && h == prevHash && w32 == prevW && h32 == prevH) {
        out.unchanged = true;
        return out;
    }
    out.pixels = scratch;
    return out;
}

struct PwTarget {
    DWORD pid = 0;
    bool hasFrame = false;
    bool hasHash = false;
    uint64_t lastHash = 0;
    uint32_t lastW = 0;
    uint32_t lastH = 0;
    Clock::time_point nextDue{};
};

struct PwReadyFrame {
    DWORD pid = 0;
    bool failed = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t hash = 0;
    std::vector<uint8_t> pixels;
};

} // namespace

struct CaptureService::Impl {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    direct3d::IDirect3DDevice rtDevice{ nullptr };
    std::unordered_map<HWND, SourceState> sources;
    std::unordered_map<std::wstring, CachedExeIcon> exeIconCache;
    std::vector<uint8_t> sharedScratch;
    std::shared_ptr<Notifications> notifications = std::make_shared<Notifications>();
    std::thread dispatcher;
    bool sourcesChanged = false;

    std::mutex pwMutex;
    std::condition_variable pwCv;
    bool pwStop = false;
    uint64_t pwTargetsGen = 0;
    std::atomic<bool> interactionBusy{ false };
    std::unordered_map<HWND, PwTarget> pwTargets;
    std::unordered_map<HWND, PwReadyFrame> pwReady;
    std::thread pwWorker;

    Impl(ID3D11Device* gpu, HWND window, UINT message) : device(gpu) {
        if (!gpu) throw std::invalid_argument("CaptureService requires a D3D11 device");
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(device.As(&mt)) && mt) {
            mt->SetMultithreadProtected(TRUE);
        }
        device->GetImmediateContext(&context);
        ComPtr<IDXGIDevice> dxgi;
        winrt::check_hresult(device.As(&dxgi));
        winrt::com_ptr<IInspectable> inspectable;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), inspectable.put()));
        rtDevice = inspectable.as<direct3d::IDirect3DDevice>();
        notifications->window = window;
        notifications->message = message;
        dispatcher = std::thread([state = notifications] { state->dispatch(); });
        pwWorker = std::thread([this] { pwWorkerMain(); });
    }

    ~Impl() {
        {
            std::lock_guard lock(pwMutex);
            pwStop = true;
            pwTargets.clear();
            pwReady.clear();
            ++pwTargetsGen;
        }
        pwCv.notify_all();
        if (pwWorker.joinable()) pwWorker.join();
        {
            std::lock_guard lock(notifications->mutex);
            notifications->stopped = true;
        }
        notifications->wake.notify_one();
        sources.clear();
        exeIconCache.clear();
        std::vector<uint8_t>().swap(sharedScratch);
        if (dispatcher.joinable()) dispatcher.join();
    }

    void pwWorkerMain() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        ReusableDib dib;
        std::vector<uint8_t> scratch;
        Clock::time_point nextGlobalSlot{};

        while (true) {
            HWND pickHwnd = nullptr;
            PwTarget pickTarget{};
            size_t targetCount = 0;
            {
                std::unique_lock lock(pwMutex);
                for (;;) {
                    if (pwStop) {
                        lock.unlock();
                        dib.release();
                        std::vector<uint8_t>().swap(scratch);
                        return;
                    }
                    if (pwTargets.empty()) {
                        lock.unlock();
                        dib.release();
                        if (scratch.capacity() > 4u * 1024u * 1024u) {
                            std::vector<uint8_t>().swap(scratch);
                        }
                        lock.lock();
                        pwCv.wait(lock, [&] { return pwStop || !pwTargets.empty(); });
                        continue;
                    }

                    const bool busy = interactionBusy.load(std::memory_order_acquire);
                    const auto now = Clock::now();
                    targetCount = pwTargets.size();

                    HWND firstMissing = nullptr;
                    Clock::time_point bestMissingDue = Clock::time_point::max();
                    HWND earliestDue = nullptr;
                    Clock::time_point bestRefreshDue = Clock::time_point::max();

                    for (const auto& [hw, tgt] : pwTargets) {
                        if (!tgt.hasFrame) {
                            if (!firstMissing || tgt.nextDue < bestMissingDue) {
                                firstMissing = hw;
                                bestMissingDue = tgt.nextDue;
                            }
                        } else if (!busy) {
                            if (!earliestDue || tgt.nextDue < bestRefreshDue) {
                                earliestDue = hw;
                                bestRefreshDue = tgt.nextDue;
                            }
                        }
                    }

                    const uint64_t waitGen = pwTargetsGen;
                    if (firstMissing) {
                        if (now >= bestMissingDue) {
                            pickHwnd = firstMissing;
                            pickTarget = pwTargets[firstMissing];
                            break;
                        }
                        pwCv.wait_until(lock, bestMissingDue, [&] {
                            return pwStop || pwTargets.empty() || pwTargetsGen != waitGen;
                        });
                        continue;
                    }

                    if (busy) {
                        // All visible cards already have a cached frame and the user is actively scrolling/animating:
                        // stay parked until the animation finishes so DWM/GPU never contend with 160 Hz scroll.
                        pwCv.wait(lock, [&] {
                            return pwStop || pwTargets.empty() || pwTargetsGen != waitGen ||
                                !interactionBusy.load(std::memory_order_acquire);
                        });
                        continue;
                    }

                    if (earliestDue) {
                        const auto wakeAt = std::max(bestRefreshDue, nextGlobalSlot);
                        if (now >= wakeAt) {
                            pickHwnd = earliestDue;
                            pickTarget = pwTargets[earliestDue];
                            break;
                        }
                        pwCv.wait_until(lock, wakeAt, [&] {
                            return pwStop || pwTargets.empty() || pwTargetsGen != waitGen ||
                                interactionBusy.load(std::memory_order_acquire);
                        });
                        continue;
                    }

                    pwCv.wait(lock, [&] { return pwStop || pwTargetsGen != waitGen; });
                }
            }

            if (!matchesSource({ pickHwnd, pickTarget.pid, true })) {
                std::lock_guard lock(pwMutex);
                pwTargets.erase(pickHwnd);
                continue;
            }

            PwCaptureResult res = capturePrintWindowToCpu(
                pickHwnd, dib, scratch,
                pickTarget.hasHash, pickTarget.lastHash, pickTarget.lastW, pickTarget.lastH);

            const auto doneNow = Clock::now();
            const int perWindowMs = std::max<int>(500, static_cast<int>(targetCount) * 110);
            nextGlobalSlot = doneNow + std::chrono::milliseconds(55);

            bool shouldNotify = false;
            {
                std::lock_guard lock(pwMutex);
                auto it = pwTargets.find(pickHwnd);
                if (it != pwTargets.end() && it->second.pid == pickTarget.pid) {
                    if (res.ok) {
                        it->second.hasFrame = true;
                        it->second.nextDue = doneNow + std::chrono::milliseconds(perWindowMs);
                        if (!res.unchanged) {
                            it->second.hasHash = true;
                            it->second.lastHash = res.hash;
                            it->second.lastW = res.width;
                            it->second.lastH = res.height;
                            PwReadyFrame rf{};
                            rf.pid = pickTarget.pid;
                            rf.failed = false;
                            rf.width = res.width;
                            rf.height = res.height;
                            rf.hash = res.hash;
                            rf.pixels = std::move(res.pixels);
                            pwReady[pickHwnd] = std::move(rf);
                            shouldNotify = true;
                        }
                    } else if (res.unsupported && !it->second.hasFrame) {
                        PwReadyFrame rf{};
                        rf.pid = pickTarget.pid;
                        rf.failed = true;
                        pwReady[pickHwnd] = std::move(rf);
                        pwTargets.erase(it);
                        shouldNotify = true;
                    } else {
                        it->second.nextDue = doneNow + std::chrono::milliseconds(perWindowMs);
                    }
                }
            }

            if (shouldNotify && notifications) {
                notifications->changed();
            }
        }
    }

    bool uploadTextureToSource(SourceState& source, uint32_t width, uint32_t height, const std::vector<uint8_t>& pixels, uint64_t hash) {
        const bool canReuse = source.last.texture && source.last.srv &&
            source.last.width == width && source.last.height == height;
        if (canReuse) {
            context->UpdateSubresource(source.last.texture.Get(), 0, nullptr, pixels.data(), width * 4, 0);
            context->GenerateMips(source.last.srv.Get());
            source.pixelsHash = hash;
            source.hasPixelsHash = true;
            source.stats = computeAlphaStats(pixels, width, height, source.stats.frameSeq + 1);
            return true;
        }
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 0;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
        PreviewImage image;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &image.texture))) return false;
        context->UpdateSubresource(image.texture.Get(), 0, nullptr, pixels.data(), width * 4, 0);
        if (FAILED(device->CreateShaderResourceView(image.texture.Get(), nullptr, &image.srv))) return false;
        context->GenerateMips(image.srv.Get());
        image.width = width;
        image.height = height;
        source.last = std::move(image);
        source.pixelsHash = hash;
        source.hasPixelsHash = true;
        source.stats = computeAlphaStats(pixels, width, height, source.stats.frameSeq + 1);
        return true;
    }

    bool captureViaPrintWindow(HWND hwnd, SourceState& source, bool* outCaptureOk = nullptr) {
        if (outCaptureOk) *outCaptureOk = false;
        ReusableDib localDib;
        const bool hasPrev = source.hasPixelsHash && source.last.texture && source.last.srv;
        PwCaptureResult res = capturePrintWindowToCpu(
            hwnd, localDib, sharedScratch,
            hasPrev, source.pixelsHash, source.last.width, source.last.height);
        localDib.release();
        bool uploaded = false;
        if (res.ok) {
            source.gpuFastPathConfirmed = false;
            if (res.unchanged) {
                if (outCaptureOk) *outCaptureOk = true;
            } else {
                uploaded = uploadTextureToSource(source, res.width, res.height, res.pixels, res.hash);
                if (outCaptureOk) *outCaptureOk = uploaded;
            }
        }
        // Release large 4K scratch memory right after one-shot PrintWindow upload so idle RAM stays lean.
        if (sharedScratch.capacity() > 4u * 1024u * 1024u) {
            std::vector<uint8_t>().swap(sharedScratch);
        }
        return uploaded;
    }

    bool consume(HWND hwnd, SourceState& source) {
        if (!source.capture || !source.capture->pending) return false;
        capture::Direct3D11CaptureFrame frame{ nullptr };
        {
            std::lock_guard lock(source.capture->pending->mutex);
            frame = std::move(source.capture->pending->frame);
        }
        if (!frame) return false;
        bool changed = false;
        try {
            const auto size = frame.ContentSize();
            if (size.Width <= 0 || size.Height <= 0) { frame.Close(); return false; }
            const uint32_t width = static_cast<uint32_t>(size.Width);
            const uint32_t height = static_cast<uint32_t>(size.Height);
            bool fitsSurface = false;
            {
                auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                ComPtr<ID3D11Texture2D> captured;
                winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(&captured)));
                D3D11_TEXTURE2D_DESC incoming{};
                captured->GetDesc(&incoming);
                // The first resized frame may still use the old pool surface.
                fitsSurface = width <= incoming.Width && height <= incoming.Height;
                if (fitsSurface) {
                    bool isUlw = false;
                    bool hasColorKey = false;
                    COLORREF keyColor = 0;
                    BYTE lwaAlpha = 255;
                    queryWindowLwaInfo(hwnd, isUlw, hasColorKey, keyColor, lwaAlpha);

                    const bool sizeMatches = source.last.texture && source.last.srv &&
                        source.last.width == width && source.last.height == height;
                    if (!sizeMatches) {
                        source.gpuFastPathConfirmed = false;
                    }
                    const bool fastGpuCopy = source.gpuFastPathConfirmed && !isUlw && !hasColorKey &&
                        lwaAlpha == 255 && sizeMatches &&
                        incoming.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
                    if (fastGpuCopy) {
                        const D3D11_BOX box{ 0, 0, 0, width, height, 1 };
                        context->CopySubresourceRegion(source.last.texture.Get(), 0, 0, 0, 0, captured.Get(), 0, &box);
                        context->GenerateMips(source.last.srv.Get());
                        ++source.stats.frameSeq;
                        changed = true;
                    } else {
                        if (!source.staging || source.stagingWidth != width || source.stagingHeight != height) {
                            D3D11_TEXTURE2D_DESC desc{};
                            desc.Width = width;
                            desc.Height = height;
                            desc.MipLevels = desc.ArraySize = 1;
                            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                            desc.SampleDesc.Count = 1;
                            desc.Usage = D3D11_USAGE_STAGING;
                            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                            source.staging.Reset();
                            source.stagingWidth = 0;
                            source.stagingHeight = 0;
                            winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, &source.staging));
                            source.stagingWidth = width;
                            source.stagingHeight = height;
                        }
                        const D3D11_BOX box{ 0, 0, 0, width, height, 1 };
                        context->CopySubresourceRegion(source.staging.Get(), 0, 0, 0, 0, captured.Get(), 0, &box);
                        D3D11_MAPPED_SUBRESOURCE mapped{};
                        winrt::check_hresult(context->Map(source.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));
                        const size_t stride = static_cast<size_t>(width) * 4;
                        sharedScratch.resize(stride * height);
                        for (uint32_t y = 0; y < height; ++y)
                            std::memcpy(sharedScratch.data() + y * stride,
                                static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch, stride);
                        context->Unmap(source.staging.Get(), 0);

                        // Reject an empty transparent frame, but preserve valid opaque black content and non-ULW GDI/LWA frames.
                        bool hasAlpha = false;
                        bool hasRgb = false;
                        bool needsCpuFixup = false;
                        const size_t step = std::max<size_t>(4u, (sharedScratch.size() / 4096u) & ~size_t(3u));
                        for (size_t i = 0; i + 3 < sharedScratch.size(); i += step) {
                            const uint8_t a = sharedScratch[i + 3];
                            if (a != 0) hasAlpha = true;
                            if (sharedScratch[i + 0] != 0 || sharedScratch[i + 1] != 0 || sharedScratch[i + 2] != 0) {
                                hasRgb = true;
                            }
                        }
                        if (!isUlw && (!hasAlpha && hasRgb)) {
                            fixupNonUlwGdiPixels(sharedScratch, false, false, hasColorKey, keyColor);
                            hasAlpha = true;
                            needsCpuFixup = true;
                        } else if (!isUlw && hasColorKey) {
                            fixupNonUlwGdiPixels(sharedScratch, false, true, true, keyColor);
                            needsCpuFixup = true;
                        }
                        if (hasAlpha) {
                            const uint64_t nextHash = hashBgraPixels(sharedScratch);
                            if (!source.hasPixelsHash || nextHash != source.pixelsHash ||
                                source.last.width != width || source.last.height != height) {
                                changed = uploadTextureToSource(source, width, height, sharedScratch, nextHash);
                                if (changed) {
                                    // On Windows 11, rounded DWM corners have alpha=0 at (0,0), so check maxAlpha==255
                                    // and !needsCpuFixup rather than minAlpha==255 to enable the zero-stall GPU fast path.
                                    if (!isUlw && !hasColorKey && lwaAlpha == 255 && !needsCpuFixup &&
                                        incoming.Format == DXGI_FORMAT_B8G8R8A8_UNORM &&
                                        source.stats.maxAlpha == 255) {
                                        source.gpuFastPathConfirmed = true;
                                        source.releaseStagingBuffers();
                                    }
                                }
                            }
                        }
                    }
                }
            }
            frame.Close();
            frame = nullptr;
            // Only Recreate the WGC pool when content actually grew larger than the backing surface;
            // shrinking/same-size frames are already cropped cleanly by CopySubresourceRegion and avoiding
            // unnecessary Recreate() eliminates AMD WDDM shared-surface Dedicated VRAM accumulation.
            if (!fitsSurface && (size.Width > source.capture->size.Width || size.Height > source.capture->size.Height)) {
                winrt::Windows::Graphics::SizeInt32 nextSize{
                    std::max(source.capture->size.Width, size.Width),
                    std::max(source.capture->size.Height, size.Height)
                };
                // Release a callback's queued old-pool frame before rebuilding the pool.
                {
                    std::lock_guard lock(source.capture->pending->mutex);
                    source.capture->pending->recreating = true;
                    if (source.capture->pending->frame) source.capture->pending->frame.Close();
                    source.capture->pending->frame = nullptr;
                }
                source.capture->pool.Recreate(rtDevice, directx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 1, nextSize);
                source.capture->size = nextSize;
                {
                    std::lock_guard lock(source.capture->pending->mutex);
                    source.capture->pending->recreating = false;
                }
            }
            return changed;
        } catch (...) {
            // Keep the last good texture when capture or the device becomes unavailable, and allow retry after backoff.
            try { if (frame) frame.Close(); } catch (...) {}
            source.capture.reset();
            source.allowed = false;
            source.nextRetryAt = Clock::now() + std::chrono::milliseconds(source.retryBackoffMs);
            source.retryBackoffMs = std::min<uint32_t>(source.retryBackoffMs * 2u, 4000u);
            return changed;
        }
    }
};

CaptureService::CaptureService(ID3D11Device* device, HWND window, UINT message)
    : impl_(std::make_unique<Impl>(device, window, message)) {}

CaptureService::~CaptureService() = default;

void CaptureService::setSources(std::span<const CaptureSource> sources) {
    std::unordered_set<HWND> keep;
    keep.reserve(sources.size());
    const auto now = Clock::now();
    for (const auto& requested : sources) {
        if (!matchesSource(requested)) continue;
        keep.insert(requested.hwnd);
        auto [position, inserted] = impl_->sources.try_emplace(requested.hwnd);
        auto& state = position->second;
        if (inserted || state.pid != requested.pid) {
            state = SourceState{};
            state.pid = requested.pid;
            state.icon = makeIconImage(impl_->device.Get(), requested.hwnd, requested.pid, impl_->exeIconCache);
            impl_->sourcesChanged = true;
        }
        const bool allowed = requested.captureAllowed && IsWindowVisible(requested.hwnd) && !IsIconic(requested.hwnd);
        state.desiredAllowed = allowed;
        if (!allowed) {
            // Park any fallback WGC session instead of destroying/recreating its frame pool on every strip hide/show
            // (Windows 11 + AMD WDDM leaks ~32-64 MB Dedicated VRAM per WGC pool Close/Recreate).
            if (state.capture) {
                state.capture->setPaused(true);
            }
            state.releaseStagingBuffers();
            state.allowed = false;
            state.retryBackoffMs = 500;
            state.nextRetryAt = Clock::time_point{};
            continue;
        }
        if (state.capture) {
            state.capture->setPaused(false);
            state.allowed = true;
            continue;
        }
        if (state.printWindowPreferred && !state.printWindowFailed) {
            // Never run synchronous PrintWindow on the UI animation thread: hand off to pwWorker_ below.
            state.allowed = true;
            continue;
        }
        if (!state.capture && (!state.allowed || inserted || now >= state.nextRetryAt)) {
            auto session = std::make_unique<CaptureSession>();
            if (session->start(impl_->rtDevice, requested.hwnd, impl_->notifications)) {
                state.capture = std::move(session);
                state.allowed = true;
                state.retryBackoffMs = 500;
                state.nextRetryAt = Clock::time_point{};
            } else {
                state.allowed = false;
                state.nextRetryAt = now + std::chrono::milliseconds(state.retryBackoffMs);
                state.retryBackoffMs = std::min<uint32_t>(state.retryBackoffMs * 2u, 4000u);
            }
        }
    }
    for (auto it = impl_->sources.begin(); it != impl_->sources.end();) {
        if (!keep.contains(it->first)) {
            it = impl_->sources.erase(it);
            impl_->sourcesChanged = true;
        } else ++it;
    }

    bool anyActiveSession = false;
    bool anyActivePrintWindow = false;
    bool pwChanged = false;
    {
        std::lock_guard lock(impl_->pwMutex);
        std::unordered_set<HWND> activePw;
        activePw.reserve(impl_->sources.size());
        int staggerIdx = 0;
        for (const auto& [hwnd, state] : impl_->sources) {
            if (state.capture && !state.capture->paused) {
                anyActiveSession = true;
            }
            if (state.desiredAllowed && !state.capture && state.printWindowPreferred && !state.printWindowFailed) {
                anyActivePrintWindow = true;
                activePw.insert(hwnd);
                auto it = impl_->pwTargets.find(hwnd);
                if (it == impl_->pwTargets.end() || it->second.pid != state.pid) {
                    PwTarget tgt{};
                    tgt.pid = state.pid;
                    tgt.hasFrame = static_cast<bool>(state.last);
                    tgt.hasHash = state.hasPixelsHash && static_cast<bool>(state.last);
                    tgt.lastHash = state.pixelsHash;
                    tgt.lastW = state.last.width;
                    tgt.lastH = state.last.height;
                    tgt.nextDue = tgt.hasFrame
                        ? (now + std::chrono::milliseconds(180 + staggerIdx * 60))
                        : now;
                    ++staggerIdx;
                    impl_->pwTargets[hwnd] = tgt;
                    pwChanged = true;
                }
            }
        }
        for (auto it = impl_->pwTargets.begin(); it != impl_->pwTargets.end();) {
            if (!activePw.contains(it->first)) {
                impl_->pwReady.erase(it->first);
                it = impl_->pwTargets.erase(it);
                pwChanged = true;
            } else {
                ++it;
            }
        }
        if (pwChanged) {
            ++impl_->pwTargetsGen;
        }
    }
    if (pwChanged) {
        impl_->pwCv.notify_one();
    }

    if (!anyActiveSession && !anyActivePrintWindow) {
        if (impl_->sharedScratch.capacity() > 4u * 1024u * 1024u) {
            std::vector<uint8_t>().swap(impl_->sharedScratch);
        }
        if (impl_->context) impl_->context->Flush();
        ComPtr<IDXGIDevice3> dxgi3;
        if (impl_->device && SUCCEEDED(impl_->device.As(&dxgi3)) && dxgi3) {
            dxgi3->Trim();
        }
    }
}

void CaptureService::setInteractionBusy(bool busy) noexcept {
    const bool prev = impl_->interactionBusy.exchange(busy, std::memory_order_acq_rel);
    if (prev && !busy) {
        {
            std::lock_guard lock(impl_->pwMutex);
            ++impl_->pwTargetsGen;
        }
        impl_->pwCv.notify_one();
    }
}

bool CaptureService::update() {
    return update(nullptr, nullptr);
}

bool CaptureService::update(std::vector<HWND>* updatedHwnds, bool* outSourcesChanged) {
    if (updatedHwnds) updatedHwnds->clear();
    const bool srcChanged = std::exchange(impl_->sourcesChanged, false);
    if (outSourcesChanged) *outSourcesChanged = srcChanged;
    bool changed = srcChanged;
    const auto now = Clock::now();

    // Drain ready PrintWindow frames produced off the UI thread.
    // While actively scrolling/animating, upload at most 1 ready frame per tick so 4K uploads cannot stall 160 Hz frames.
    std::vector<std::pair<HWND, PwReadyFrame>> readyBatch;
    bool moreReadyPending = false;
    {
        const bool busy = impl_->interactionBusy.load(std::memory_order_acquire);
        std::lock_guard lock(impl_->pwMutex);
        if (!impl_->pwReady.empty()) {
            if (busy && impl_->pwReady.size() > 1) {
                auto it = impl_->pwReady.begin();
                readyBatch.emplace_back(it->first, std::move(it->second));
                impl_->pwReady.erase(it);
                moreReadyPending = !impl_->pwReady.empty();
            } else {
                readyBatch.reserve(impl_->pwReady.size());
                for (auto& [hw, rf] : impl_->pwReady) {
                    readyBatch.emplace_back(hw, std::move(rf));
                }
                impl_->pwReady.clear();
            }
        }
    }

    for (auto& [hw, rf] : readyBatch) {
        auto it = impl_->sources.find(hw);
        if (it == impl_->sources.end() || it->second.pid != rf.pid) continue;
        auto& state = it->second;
        if (rf.failed) {
            if (!state.last) {
                state.printWindowFailed = true;
                state.printWindowPreferred = false;
                state.nextRetryAt = now;
            }
            continue;
        }
        if (!rf.pixels.empty() && rf.width > 0 && rf.height > 0) {
            state.gpuFastPathConfirmed = false;
            if (!state.hasPixelsHash || rf.hash != state.pixelsHash ||
                state.last.width != rf.width || state.last.height != rf.height) {
                if (impl_->uploadTextureToSource(state, rf.width, rf.height, rf.pixels, rf.hash)) {
                    state.lastPrintWindowAt = now;
                    changed = true;
                    if (updatedHwnds) updatedHwnds->push_back(hw);
                }
            }
        }
    }

    bool erasedPwTarget = false;
    for (auto& [hwnd, state] : impl_->sources) {
        if (!matchesSource({ hwnd, state.pid, state.allowed })) {
            state.capture.reset();
            state.allowed = false;
            state.desiredAllowed = false;
            erasedPwTarget = true;
            continue;
        }
        if (state.desiredAllowed && !state.capture && state.printWindowFailed &&
            state.nextRetryAt != Clock::time_point{} && now >= state.nextRetryAt &&
            IsWindowVisible(hwnd) && !IsIconic(hwnd)) {
            auto session = std::make_unique<CaptureSession>();
            if (session->start(impl_->rtDevice, hwnd, impl_->notifications)) {
                state.capture = std::move(session);
                state.allowed = true;
                state.retryBackoffMs = 500;
                state.nextRetryAt = Clock::time_point{};
            } else {
                state.nextRetryAt = now + std::chrono::milliseconds(state.retryBackoffMs);
                state.retryBackoffMs = std::min<uint32_t>(state.retryBackoffMs * 2u, 4000u);
            }
        }
        if (impl_->consume(hwnd, state)) {
            changed = true;
            if (updatedHwnds) updatedHwnds->push_back(hwnd);
        }
    }
    if (erasedPwTarget) {
        std::lock_guard lock(impl_->pwMutex);
        for (auto it = impl_->pwTargets.begin(); it != impl_->pwTargets.end();) {
            auto sIt = impl_->sources.find(it->first);
            if (sIt == impl_->sources.end() || !sIt->second.desiredAllowed) {
                impl_->pwReady.erase(it->first);
                it = impl_->pwTargets.erase(it);
                ++impl_->pwTargetsGen;
            } else {
                ++it;
            }
        }
        impl_->pwCv.notify_one();
    }
    {
        std::lock_guard lock(impl_->notifications->mutex);
        impl_->notifications->posted = false;
        if (moreReadyPending) {
            impl_->notifications->dirty = true;
        }
    }
    impl_->notifications->wake.notify_one();
    return changed;
}

bool CaptureService::captureSnapshotNow(HWND hwnd, DWORD pid, DWORD timeoutMs) {
    if (!matchesSource({ hwnd, pid, true }) || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;
    auto [position, inserted] = impl_->sources.try_emplace(hwnd);
    auto& state = position->second;
    if (inserted || state.pid != pid) {
        state = SourceState{};
        state.pid = pid;
        state.icon = makeIconImage(impl_->device.Get(), hwnd, pid, impl_->exeIconCache);
        impl_->sourcesChanged = true;
    }
    if (state.capture) {
        impl_->consume(hwnd, state);
        if (state.last) return true;
    }

    // Fast path (< 1.5 ms, 0 WGC VRAM leak): synchronous PrintWindow(PW_RENDERFULLCONTENT) for explicit one-shot snapshots.
    // Works even when the window is stationary or occluded behind the stage window at startup.
    bool pwOk = false;
    impl_->captureViaPrintWindow(hwnd, state, &pwOk);
    if (pwOk && state.last) {
        const auto now = Clock::now();
        state.lastPrintWindowAt = now;
        {
            std::lock_guard lock(impl_->pwMutex);
            auto it = impl_->pwTargets.find(hwnd);
            if (it != impl_->pwTargets.end() && it->second.pid == pid) {
                it->second.hasFrame = true;
                it->second.hasHash = state.hasPixelsHash;
                it->second.lastHash = state.pixelsHash;
                it->second.lastW = state.last.width;
                it->second.lastH = state.last.height;
                it->second.nextDue = now + std::chrono::milliseconds(500);
            }
        }
        return true;
    }

    HANDLE rawReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!rawReady) return static_cast<bool>(state.last);
    std::shared_ptr<void> ready(rawReady, [](void* h) {
        if (h) CloseHandle(static_cast<HANDLE>(h));
    });

    auto tempSession = std::make_unique<CaptureSession>();
    bool captured = false;
    if (tempSession->start(impl_->rtDevice, hwnd, impl_->notifications, ready)) {
        WaitForSingleObject(ready.get(), timeoutMs);
        state.printWindowFailed = true;
        state.printWindowPreferred = false;
        {
            std::lock_guard lock(impl_->pwMutex);
            impl_->pwTargets.erase(hwnd);
            impl_->pwReady.erase(hwnd);
            ++impl_->pwTargetsGen;
        }
        state.capture = std::move(tempSession);
        impl_->consume(hwnd, state);
        // Keep the WGC fallback session parked instead of tearing down & recreating on repeated snapshots.
        if (state.capture && !state.desiredAllowed) {
            state.capture->setPaused(true);
        }
        if (impl_->sharedScratch.capacity() > 4u * 1024u * 1024u) {
            std::vector<uint8_t>().swap(impl_->sharedScratch);
        }
        captured = static_cast<bool>(state.last);
    }
    return captured;
}

PreviewImage CaptureService::frame(HWND hwnd) const {
    const auto found = impl_->sources.find(hwnd);
    return found == impl_->sources.end() ? PreviewImage{} : found->second.last;
}

PreviewImage CaptureService::icon(HWND hwnd) const {
    const auto found = impl_->sources.find(hwnd);
    return found == impl_->sources.end() ? PreviewImage{} : found->second.icon;
}

CaptureFrameStats CaptureService::frameStats(HWND hwnd) const {
    const auto found = impl_->sources.find(hwnd);
    return found == impl_->sources.end() ? CaptureFrameStats{} : found->second.stats;
}

bool CaptureService::hasActiveSession(HWND hwnd) const {
    const auto found = impl_->sources.find(hwnd);
    return found != impl_->sources.end() && found->second.capture && !found->second.capture->paused;
}

void CaptureService::clear() {
    {
        std::lock_guard lock(impl_->pwMutex);
        impl_->pwTargets.clear();
        impl_->pwReady.clear();
        ++impl_->pwTargetsGen;
    }
    impl_->pwCv.notify_one();
    impl_->sources.clear();
    impl_->exeIconCache.clear();
    std::vector<uint8_t>().swap(impl_->sharedScratch);
    impl_->sourcesChanged = true;
}

} // namespace stagedeck::visual
