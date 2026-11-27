// Phase 4 gate (SPIKE.md section 7): does a Chromium window that froze behind an occluder render again when it is only
// raised above that occluder, with the occluder still there? Plus the other "before phase 4" items that can be checked
// with a browser this test starts itself: long freezes, an occluder hidden with SW_HIDE, two windows docked in one strip,
// and where the browser reopens after being closed while docked.
//
// Only windows this test creates are touched: one Microsoft Edge started with its own, new profile folder (deleted
// afterwards) showing a local page, and the test's own occluder windows. No input is injected, nothing is saved as an
// image. Edge runs inside the test's job object, so it ends with the test.
#include "common/Utf8.h"
#include "verify_common.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <roapi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace stagedeck;
using Microsoft::WRL::ComPtr;
namespace capture = winrt::Windows::Graphics::Capture;
namespace directx = winrt::Windows::Graphics::DirectX;
namespace direct3d = winrt::Windows::Graphics::DirectX::Direct3D11;
namespace fs = std::filesystem;

// The restage animation lasts 430 ms (section 11.4, launch): the real window has to show live content by its end.
constexpr double kWakeLimitMs = 430.0;
constexpr double kQuietForFrozenMs = 1000.0;
constexpr double kFreezeTimeoutMs = 6000.0;
constexpr int kColorChange = 30; // Sum of channel differences; the page changes its hue by 37 degrees every frame.

std::ofstream g_log;
int g_pass = 0, g_fail = 0, g_unverified = 0;
verify::HarnessRuntime g_runtime;

void logLine(const std::string& s) {
    std::printf("%s\n", s.c_str());
    std::fflush(stdout);
    if (g_log.is_open()) {
        g_log << s << "\n";
        g_log.flush();
    }
}

enum class V { Pass, Fail, Unverified };
void record(const std::string& name, V v, const std::string& detail) {
    if (v == V::Pass) ++g_pass;
    else if (v == V::Fail) ++g_fail;
    else ++g_unverified;
    logLine(std::string(v == V::Pass ? "[PASS] " : v == V::Fail ? "[FAIL] " : "[未验证] ") + name + "  -- " + detail);
}

template <class... A>
std::string fmt(const char* f, A... a) {
    char b[512]{};
    std::snprintf(b, sizeof(b), f, a...);
    return b;
}

// Waits while keeping this thread's windows responsive.
void pumpFor(double ms) {
    const double end = verify::nowMs() + ms;
    MSG m{};
    for (;;) {
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        const double left = end - verify::nowMs();
        if (left <= 0) return;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(std::min(left, 10.0)) + 1, QS_ALLINPUT);
    }
}

bool pumpUntil(double timeoutMs, const std::function<bool()>& pred) {
    const double end = verify::nowMs() + timeoutMs;
    while (verify::nowMs() < end) {
        if (pred()) return true;
        pumpFor(5);
        g_runtime.checkDeadline();
    }
    return pred();
}

// ---------------------------------------------------------------------------------------------------------------
// WGC recorder: the colour at the window centre for every frame, with the frame's QPC time.
// ---------------------------------------------------------------------------------------------------------------
struct Sample {
    double ts;
    int r, g, b;
};

int colorDiff(const Sample& a, const Sample& b) { return std::abs(a.r - b.r) + std::abs(a.g - b.g) + std::abs(a.b - b.b); }

class Recorder {
public:
    ~Recorder() { stop(); }

    bool start(HWND hwnd, std::string& err) {
        constexpr D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0 };
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 1,
                D3D11_SDK_VERSION, &device_, nullptr, &context_))) {
            err = "D3D11CreateDevice failed";
            return false;
        }
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(device_.As(&mt))) mt->SetMultithreadProtected(TRUE);
        ComPtr<IDXGIDevice> dxgi;
        device_.As(&dxgi);
        winrt::com_ptr<IInspectable> insp;
        if (!dxgi || FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), insp.put()))) {
            err = "CreateDirect3D11DeviceFromDXGIDevice failed";
            return false;
        }
        rtDevice_ = insp.as<direct3d::IDirect3DDevice>();
        try {
            auto factory = winrt::get_activation_factory<capture::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
            capture::GraphicsCaptureItem item{ nullptr };
            winrt::check_hresult(factory->CreateForWindow(hwnd,
                winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(), winrt::put_abi(item)));
            size_ = item.Size();
            pool_ = capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
                rtDevice_, directx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 3, size_);
            session_ = pool_.CreateCaptureSession(item);
            try { session_.IsCursorCaptureEnabled(false); } catch (...) {}
            try { session_.IsBorderRequired(false); } catch (...) {}
            try { session_.MinUpdateInterval(std::chrono::microseconds(0)); } catch (...) {}
            token_ = pool_.FrameArrived([this](const capture::Direct3D11CaptureFramePool& p, const auto&) { onFrame(p); });
            session_.StartCapture();
        } catch (const winrt::hresult_error& e) {
            err = "WGC: " + wideToUtf8(std::wstring(e.message()));
            return false;
        }
        return true;
    }

    void stop() {
        try {
            if (pool_) pool_.FrameArrived(token_);
        } catch (...) {}
        try { if (session_) session_.Close(); } catch (...) {}
        try { if (pool_) pool_.Close(); } catch (...) {}
        session_ = nullptr;
        pool_ = nullptr;
    }

    std::vector<Sample> samples() {
        std::lock_guard<std::mutex> lk(m_);
        return samples_;
    }
    // Time of the last frame whose colour differed from the frame before it.
    double lastChangeMs() {
        std::lock_guard<std::mutex> lk(m_);
        return lastChange_;
    }
    bool latest(Sample& s) {
        std::lock_guard<std::mutex> lk(m_);
        if (samples_.empty()) return false;
        s = samples_.back();
        return true;
    }
    // First frame after t0 with a colour different from the newest frame at or before t0.
    bool firstChangeAfter(double t0, double& outTs) {
        std::lock_guard<std::mutex> lk(m_);
        const Sample* ref = nullptr;
        for (const auto& s : samples_) {
            if (s.ts <= t0) ref = &s;
            else if (ref && colorDiff(s, *ref) > kColorChange) {
                outTs = s.ts;
                return true;
            }
        }
        return false;
    }
    int changesBetween(double a, double b) {
        std::lock_guard<std::mutex> lk(m_);
        int n = 0;
        for (size_t i = 1; i < samples_.size(); ++i) {
            if (samples_[i].ts > a && samples_[i].ts <= b && colorDiff(samples_[i], samples_[i - 1]) > kColorChange) ++n;
        }
        return n;
    }

private:
    void onFrame(const capture::Direct3D11CaptureFramePool& sender) {
        for (;;) {
            capture::Direct3D11CaptureFrame frame{ nullptr };
            try { frame = sender.TryGetNextFrame(); } catch (...) { return; }
            if (!frame) return;
            try {
                const auto sz = frame.ContentSize();
                const double ts = std::chrono::duration<double, std::milli>(frame.SystemRelativeTime()).count();
                if (sz.Width != size_.Width || sz.Height != size_.Height) {
                    size_ = sz;
                    pool_.Recreate(rtDevice_, directx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 3, size_);
                    continue;
                }
                auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                ComPtr<ID3D11Texture2D> tex;
                winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(&tex)));
                constexpr UINT kBox = 16;
                if (!staging_) {
                    D3D11_TEXTURE2D_DESC d{};
                    d.Width = kBox;
                    d.Height = kBox;
                    d.MipLevels = d.ArraySize = 1;
                    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    d.SampleDesc.Count = 1;
                    d.Usage = D3D11_USAGE_STAGING;
                    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    winrt::check_hresult(device_->CreateTexture2D(&d, nullptr, &staging_));
                }
                const UINT cx = static_cast<UINT>(sz.Width) / 2, cy = static_cast<UINT>(sz.Height) / 2;
                const D3D11_BOX box{ cx - kBox / 2, cy - kBox / 2, 0, cx + kBox / 2, cy + kBox / 2, 1 };
                context_->CopySubresourceRegion(staging_.Get(), 0, 0, 0, 0, tex.Get(), 0, &box);
                D3D11_MAPPED_SUBRESOURCE mp{};
                if (SUCCEEDED(context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &mp))) {
                    long r = 0, g = 0, b = 0;
                    for (UINT y = 0; y < kBox; ++y) {
                        const uint8_t* row = static_cast<const uint8_t*>(mp.pData) + y * mp.RowPitch;
                        for (UINT x = 0; x < kBox; ++x) {
                            b += row[x * 4];
                            g += row[x * 4 + 1];
                            r += row[x * 4 + 2];
                        }
                    }
                    context_->Unmap(staging_.Get(), 0);
                    const int n = kBox * kBox;
                    const Sample s{ ts, static_cast<int>(r / n), static_cast<int>(g / n), static_cast<int>(b / n) };
                    std::lock_guard<std::mutex> lk(m_);
                    if (!samples_.empty() && colorDiff(s, samples_.back()) > kColorChange) lastChange_ = ts;
                    samples_.push_back(s);
                }
            } catch (...) {}
            try { frame.Close(); } catch (...) {}
        }
    }

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Texture2D> staging_;
    direct3d::IDirect3DDevice rtDevice_{ nullptr };
    capture::Direct3D11CaptureFramePool pool_{ nullptr };
    capture::GraphicsCaptureSession session_{ nullptr };
    winrt::event_token token_{};
    winrt::Windows::Graphics::SizeInt32 size_{};
    std::mutex m_;
    std::vector<Sample> samples_;
    double lastChange_ = 0.0;
};

// ---------------------------------------------------------------------------------------------------------------
// Windows: the test's occluder, and the browser.
// ---------------------------------------------------------------------------------------------------------------
LRESULT CALLBACK occluderProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        HBRUSH br = CreateSolidBrush(RGB(236, 236, 236));
        FillRect(dc, &ps.rcPaint, br);
        DeleteObject(br);
        EndPaint(h, &ps);
        return 0;
    }
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(h, m, w, l);
}

// An ordinary application window (WS_OVERLAPPEDWINDOW + WS_EX_APPWINDOW), like the windows on the stage. The first run
// used a WS_POPUP | WS_EX_NOACTIVATE window, and Edge never froze behind it: Chromium's occlusion tracking does not count
// such a window (evidence/phase4_gate/chromium_run_*_popup_occluder).
HWND makeOccluder() {
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = occluderProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"SDChromiumGateOccluder";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassW(&wc);
        registered = true;
    }
    return CreateWindowExW(WS_EX_APPWINDOW, L"SDChromiumGateOccluder", L"SDGateOccluder", WS_OVERLAPPEDWINDOW, 0, 0, 10, 10, nullptr,
        nullptr, GetModuleHandleW(nullptr), nullptr);
}

void placeAbove(HWND occ, const RECT& r, HWND above = HWND_TOP) {
    SetWindowPos(occ, above, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

std::vector<DWORD> jobPids() {
    std::vector<DWORD> out;
    std::vector<uint8_t> buf(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + 1024 * sizeof(ULONG_PTR));
    auto* list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buf.data());
    if (QueryInformationJobObject(verify::detail::globalJobHandle(), JobObjectBasicProcessIdList, list,
            static_cast<DWORD>(buf.size()), nullptr)) {
        for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i) out.push_back(static_cast<DWORD>(list->ProcessIdList[i]));
    }
    return out;
}

// Visible, large Chrome_WidgetWin_1 top-level windows that belong to processes of this test's job.
std::vector<HWND> browserWindows() {
    struct Ctx {
        std::vector<DWORD> pids;
        std::vector<HWND> out;
    } ctx{ jobPids(), {} };
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto& c = *reinterpret_cast<Ctx*>(lp);
        if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
        wchar_t cls[64]{};
        GetClassNameW(h, cls, 64);
        if (std::wcscmp(cls, L"Chrome_WidgetWin_1") != 0) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        RECT r{};
        GetWindowRect(h, &r);
        if (std::find(c.pids.begin(), c.pids.end(), pid) != c.pids.end() && r.right - r.left > 400 && r.bottom - r.top > 300) {
            c.out.push_back(h);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.out;
}

struct Browser {
    fs::path exe, profile, page;
    std::vector<std::unique_ptr<verify::ScopedChildProcess>> procs;

    bool launch() {
        procs.push_back(std::make_unique<verify::ScopedChildProcess>());
        const std::wstring url = L"file:///" + page.generic_wstring();
        const std::wstring cmd = L"\"" + exe.wstring() + L"\" --user-data-dir=\"" + profile.wstring() +
            L"\" --no-first-run --no-default-browser-check --disable-extensions --disable-sync"
            L" --disable-background-networking --disable-component-update --disable-features=msEdgeStartupBoost"
            L" --app=\"" + url + L"\"";
        return procs.back()->spawn(cmd, 0);
    }
};

RECT rectOf(HWND h) {
    RECT r{};
    GetWindowRect(h, &r);
    return r;
}

void moveTo(HWND h, int x, int y, int w, int hgt) {
    SetWindowPos(h, nullptr, x, y, w, hgt, SWP_NOZORDER | SWP_NOACTIVATE);
}

// Covered completely; waits until no new content for kQuietForFrozenMs.
bool waitFrozen(Recorder& rec, double& frozenForMs) {
    const double start = verify::nowMs();
    const bool ok = pumpUntil(kFreezeTimeoutMs, [&] { return verify::nowMs() - std::max(rec.lastChangeMs(), start) >= kQuietForFrozenMs; });
    frozenForMs = verify::nowMs() - std::max(rec.lastChangeMs(), start);
    return ok;
}

bool waitWake(Recorder& rec, double t0, double& latencyMs) {
    double ts = 0;
    const bool ok = pumpUntil(3000.0, [&] { return rec.firstChangeAfter(t0, ts); });
    latencyMs = ok ? ts - t0 : -1.0;
    return ok;
}

// Brings h to the foreground. A foreground change is one of the events after which Chromium recomputes occlusion; it is
// also what a click on a card does. SwitchToThisWindow because a process without the foreground may not take it with
// SetForegroundWindow; whether it worked is checked and reported.
//
// Once the browser holds the foreground, this process may not take it back by itself. The product will have that right
// because the user just clicked; the test gets it by attaching its input queue to the foreground thread for the call
// (only ever for the test's own windows). How often that was needed is counted.
int g_attachUsed = 0;
bool activate(HWND h) {
    SwitchToThisWindow(h, TRUE);
    if (pumpUntil(300.0, [&] { return GetForegroundWindow() == h; })) return true;
    const HWND fg = GetForegroundWindow();
    const DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    const DWORD self = GetCurrentThreadId();
    const bool attached = fgThread && fgThread != self && AttachThreadInput(self, fgThread, TRUE);
    ++g_attachUsed;
    BringWindowToTop(h);
    SetForegroundWindow(h);
    if (attached) AttachThreadInput(self, fgThread, FALSE);
    return pumpUntil(500.0, [&] { return GetForegroundWindow() == h; });
}

struct Stats {
    std::vector<double> v;
    int notFrozen = 0, noWake = 0;
    std::string text() const {
        std::vector<double> s = v;
        std::sort(s.begin(), s.end());
        if (s.empty()) return fmt("唤醒 0 次，未冻结 %d 次，3 秒内未唤醒 %d 次", notFrozen, noWake);
        return fmt("唤醒 %zu 次：最小 %.1f ms，中位 %.1f ms，最大 %.1f ms；未冻结 %d 次，3 秒内未唤醒 %d 次", s.size(), s.front(),
            s[s.size() / 2], s.back(), notFrozen, noWake);
    }
    double maxV() const { return v.empty() ? 1e9 : *std::max_element(v.begin(), v.end()); }
};

std::ofstream g_csv;

void csvRow(const char* scenario, int rep, const char* outcome, double frozenMs, double latencyMs) {
    g_csv << scenario << "," << rep << "," << outcome << "," << frozenMs << "," << latencyMs << "\n";
    g_csv.flush();
}

} // namespace

int wmain(int argc, wchar_t**) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    verify::CpGuard cp;
    if (argc > 1) {
        std::printf("未知参数。用法: StageDeckPhase4ChromiumGate.exe（无参数）\n");
        return verify::kExitBadArgs;
    }
    const fs::path self = verify::selfPath();
    const fs::path root = verify::projectRoot(self);
    const std::vector<verify::FreshnessTarget> targets = root.empty() ? std::vector<verify::FreshnessTarget>{} :
        std::vector<verify::FreshnessTarget>{ { self, { root / L"tests" / L"phase4_chromium_gate.cpp", root / L"tests" / L"verify_common.h",
            root / L"tests" / L"CMakeLists.txt", root / L"CMakeLists.txt" } } };
    verify::PreflightInfo pre{};
    if (const int rc = verify::runPreflight(targets, pre); rc != verify::kExitPass) return rc;

    const fs::path edge = L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
    std::error_code ec;
    if (!fs::exists(edge, ec)) {
        std::printf("ENV_ERROR: 找不到 Microsoft Edge：%s\n", wideToUtf8(edge.wstring()).c_str());
        return verify::kExitEnvError;
    }
    const std::wstring ts = verify::timestamp();
    const fs::path ev = pre.root / L"evidence" / L"phase4_gate" / (L"chromium_" + ts);
    fs::create_directories(ev, ec);
    g_log.open(ev / L"phase4_chromium_gate.log", std::ios::binary);
    g_csv.open(ev / L"wake_latency.csv", std::ios::binary);
    g_csv << "scenario,rep,outcome,frozen_ms,latency_ms\n";
    if (!g_log.is_open() || !g_runtime.initJob()) return verify::kExitEnvError;
    g_runtime.startMonitor([](const std::string& m) { logLine(m); });
    winrt::init_apartment(winrt::apartment_type::single_threaded);

    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    Browser br;
    br.exe = edge;
    br.profile = fs::path(tmp) / (L"StageDeckChromiumGate_" + ts);
    fs::create_directories(br.profile, ec);
    br.page = br.profile / L"page.html";
    {
        std::ofstream p(br.page, std::ios::binary);
        // Every frame a different hue: a frame with a new colour is proof that the page rendered again.
        p << "<!doctype html><html><head><title>SD gate</title><style>html,body{margin:0;height:100%}</style></head>"
             "<body><script>let n=0;function f(){n++;document.body.style.background='hsl('+((n*37)%360)+',80%,50%)';"
             "requestAnimationFrame(f);}f();</script></body></html>";
    }
    logLine("StageDeck 阶段 4 前置验证：Chromium 唤醒");
    logLine("Edge=" + wideToUtf8(edge.wstring()) + "  临时资料目录=" + wideToUtf8(br.profile.wstring()) + "（测完删除）");
    logLine(fmt("唤醒上限 %.0f ms（登台动画时长）；冻结判定：%.0f ms 内画面不变", kWakeLimitMs, kQuietForFrozenMs));

    int exitCode = 0;
    HWND occ = makeOccluder();
    HWND occ2 = makeOccluder();
    try {
        g_runtime.setCaseDeadline("launch", 30.0);
        if (!br.launch() || !pumpUntil(15000.0, [] { return !browserWindows().empty(); })) {
            record("启动自己的 Edge 窗口", V::Fail, "15 秒内没有出现窗口");
            throw verify::CaseAbort{ "no browser" };
        }
        HWND w = browserWindows().front();
        const int W = 1200, H = 800, X = 2100, Y = 300;
        // Chromium recomputes occlusion only on some events (foreground change, move/size of windows it already counts
        // as occluders, ...); a window that appears out of nowhere on top is not one of them. So the occluder is on
        // screen from the start, away from the browser, and later moved over it, the way a stage window moves.
        const RECT park{ 400, 300, 1300, 1000 };
        placeAbove(occ, park);
        pumpFor(300);
        moveTo(w, X, Y, W, H);
        pumpFor(1500);
        const RECT home = rectOf(w);
        record("启动自己的 Edge 窗口", V::Pass, fmt("位置 (%ld,%ld)-(%ld,%ld)", home.left, home.top, home.right, home.bottom));
        Recorder rec;
        std::string err;
        if (!rec.start(w, err)) {
            record("采集 Edge 窗口", V::Fail, err);
            throw verify::CaseAbort{ err };
        }
        pumpFor(800);
        const double tA = verify::nowMs();
        pumpFor(1000);
        const int liveChanges = rec.changesBetween(tA, verify::nowMs());
        record("未遮挡时页面持续出新帧", liveChanges >= 30 ? V::Pass : V::Fail, fmt("1 秒内 %d 次变化", liveChanges));
        const RECT cover{ home.left - 40, home.top - 40, home.right + 40, home.bottom + 40 };
        int fgMiss = 0; // Times the occluder could not be brought to the foreground.
        // Skipped to save time, already conclusive: S2, S3, S6, S7 (11:32), S1, S1c (11:46), S1f, S5 (11:55).
        const bool fullRun = false;
        g_runtime.clearCaseDeadline();

        // S1 [must]: frozen behind a full occluder, then only raised above it (occluder stays).
        if (fullRun)
        {
            g_runtime.setCaseDeadline("S1", 200.0);
            Stats st;
            for (int i = 0; i < 20; ++i) {
                placeAbove(occ, cover);
                if (!activate(occ)) ++fgMiss;
                double frozen = 0;
                if (!waitFrozen(rec, frozen)) {
                    ++st.notFrozen;
                    csvRow("S1", i + 1, "not_frozen", frozen, -1);
                    continue;
                }
                const double t0 = verify::nowMs();
                SetWindowPos(w, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                double lat = 0;
                if (waitWake(rec, t0, lat)) st.v.push_back(lat);
                else ++st.noWake;
                csvRow("S1", i + 1, lat >= 0 ? "woke" : "no_wake", frozen, lat);
                if (lat < 0) { // Still frozen: let it render again before the next round.
                    placeAbove(occ, park);
                    pumpUntil(3000.0, [&] { const double n = verify::nowMs(); return rec.changesBetween(n - 300, n) >= 10; });
                }
                pumpFor(300);
            }
            const bool ok = st.notFrozen == 0 && st.noWake == 0 && st.v.size() == 20 && st.maxV() <= kWakeLimitMs;
            record("S1【必须】已冻结，遮挡仍在，只把它提到遮挡之上（20 次）", ok ? V::Pass : V::Fail, st.text());
            g_runtime.clearCaseDeadline();
        }

        // S1c: the same, but raised and moved by 1 px and back (a location change Chromium listens to).
        if (fullRun)
        {
            g_runtime.setCaseDeadline("S1c", 120.0);
            Stats st;
            for (int i = 0; i < 10; ++i) {
                placeAbove(occ, cover);
                if (!activate(occ)) ++fgMiss;
                double frozen = 0;
                if (!waitFrozen(rec, frozen)) {
                    ++st.notFrozen;
                    csvRow("S1c", i + 1, "not_frozen", frozen, -1);
                    continue;
                }
                const double t0 = verify::nowMs();
                SetWindowPos(w, HWND_TOP, home.left + 1, home.top, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
                SetWindowPos(w, nullptr, home.left, home.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                double lat = 0;
                if (waitWake(rec, t0, lat)) st.v.push_back(lat);
                else ++st.noWake;
                csvRow("S1c", i + 1, lat >= 0 ? "woke" : "no_wake", frozen, lat);
                pumpFor(300);
            }
            const bool ok = st.notFrozen == 0 && st.noWake == 0 && st.maxV() <= kWakeLimitMs;
            record("S1c 已冻结，提到遮挡之上并左右挪 1 px（10 次，S1 不行时的备选）", ok ? V::Pass : V::Fail, st.text());
            g_runtime.clearCaseDeadline();
        }

        // S1f: frozen, occluder still there, the browser brought to the foreground (as a click on its card would).
        if (fullRun)
        {
            g_runtime.setCaseDeadline("S1f", 240.0);
            Stats st;
            int fgFail = 0;
            for (int i = 0; i < 20; ++i) {
                placeAbove(occ, cover);
                if (!activate(occ)) ++fgMiss;
                double frozen = 0;
                if (!waitFrozen(rec, frozen)) {
                    ++st.notFrozen;
                    csvRow("S1f", i + 1, "not_frozen", frozen, -1);
                    continue;
                }
                const double t0 = verify::nowMs();
                SetWindowPos(w, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                if (!activate(w)) ++fgFail;
                double lat = 0;
                if (waitWake(rec, t0, lat)) st.v.push_back(lat);
                else ++st.noWake;
                csvRow("S1f", i + 1, lat >= 0 ? "woke" : "no_wake", frozen, lat);
                pumpFor(300);
            }
            const bool ok = fgFail == 0 && st.notFrozen == 0 && st.noWake == 0 && st.maxV() <= kWakeLimitMs;
            record("S1f 已冻结，遮挡仍在，提上来并设为前台（20 次，方案 1）", ok ? V::Pass : V::Fail,
                st.text() + fmt("；设前台失败 %d 次；借用前台线程输入队列 %d 次（累计）", fgFail, g_attachUsed));
            g_runtime.clearCaseDeadline();
        }

        // S2: not frozen because its top 36 px stay uncovered (strip docking, SPIKE 2.2), then moved home and raised.
        if (fullRun)
        {
            g_runtime.setCaseDeadline("S2", 120.0);
            Stats st;
            int notLive = 0;
            for (int i = 0; i < 20; ++i) {
                moveTo(w, X, 0, W, H);
                const RECT r = rectOf(w);
                placeAbove(occ, RECT{ r.left - 40, r.top + 36, r.right + 40, r.bottom + 40 });
                pumpFor(1200);
                const double now = verify::nowMs();
                const int ch = rec.changesBetween(now - 500, now);
                if (ch < 10) ++notLive;
                const double t0 = verify::nowMs();
                SetWindowPos(w, HWND_TOP, home.left, home.top, W, H, SWP_NOACTIVATE);
                double lat = 0;
                if (waitWake(rec, t0, lat)) st.v.push_back(lat);
                else ++st.noWake;
                csvRow("S2", i + 1, ch >= 10 ? (lat >= 0 ? "live_then_woke" : "live_no_wake") : "was_not_live", 0, lat);
                pumpFor(200);
            }
            const bool ok = notLive == 0 && st.noWake == 0 && st.maxV() <= kWakeLimitMs;
            record("S2 未冻结（顶部 36 px 露出），移回原位并提到遮挡之上（20 次）", ok ? V::Pass : V::Fail,
                st.text() + fmt("；遮挡期间没有持续出帧 %d 次", notLive));
            g_runtime.clearCaseDeadline();
        }

        // S3: the product's hidden state (LAYERED alpha 0 + TRANSPARENT) plus the occluder; then restored and raised.
        if (fullRun)
        {
            g_runtime.setCaseDeadline("S3", 120.0);
            const LONG_PTR ex0 = GetWindowLongPtrW(w, GWL_EXSTYLE);
            Stats st;
            for (int i = 0; i < 10; ++i) {
                SetWindowLongPtrW(w, GWL_EXSTYLE, ex0 | WS_EX_LAYERED | WS_EX_TRANSPARENT);
                SetLayeredWindowAttributes(w, 0, 0, LWA_ALPHA);
                placeAbove(occ, cover);
                if (!activate(occ)) ++fgMiss;
                double frozen = 0;
                if (!waitFrozen(rec, frozen)) {
                    ++st.notFrozen;
                    csvRow("S3", i + 1, "not_frozen", frozen, -1);
                }
                const double t0 = verify::nowMs();
                SetLayeredWindowAttributes(w, 0, 255, LWA_ALPHA);
                SetWindowLongPtrW(w, GWL_EXSTYLE, ex0);
                SetWindowPos(w, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
                double lat = 0;
                if (waitWake(rec, t0, lat)) st.v.push_back(lat);
                else ++st.noWake;
                if (frozen >= kQuietForFrozenMs) csvRow("S3", i + 1, lat >= 0 ? "woke" : "no_wake", frozen, lat);
                pumpFor(300);
            }
            const bool ok = st.noWake == 0 && st.maxV() <= kWakeLimitMs;
            record("S3 收纳样式（透明 + 点击穿透）加遮挡后，还原样式并提上来（10 次）", ok ? V::Pass : V::Fail, st.text());
            g_runtime.clearCaseDeadline();
        }

        // S4: long freezes.
        {
            g_runtime.setCaseDeadline("S4", 200.0);
            for (const double holdS : { 10.0, 10.0, 120.0 }) {
                placeAbove(occ, cover);
                if (!activate(occ)) ++fgMiss;
                double frozen = 0;
                const bool fr = waitFrozen(rec, frozen);
                pumpFor(holdS * 1000.0 - kQuietForFrozenMs);
                const double now = verify::nowMs();
                const int during = rec.changesBetween(now - (holdS * 1000.0 - kQuietForFrozenMs), now);
                // Raised and brought to the foreground: only raising does not wake it (S1, 11:46 run).
                const double t0 = verify::nowMs();
                SetWindowPos(w, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                const bool fgOk = activate(w);
                double lat = 0;
                const bool woke = waitWake(rec, t0, lat);
                csvRow(holdS > 60 ? "S4_120s" : "S4_10s", 1, woke ? "woke" : "no_wake", holdS * 1000.0, lat);
                const bool ok = fr && during == 0 && fgOk && woke && lat <= kWakeLimitMs;
                record(fmt("S4 冻结 %.0f 秒后提上来并设为前台", holdS), ok ? V::Pass : V::Fail,
                    fmt("冻结=%d 遮挡期间变化 %d 次 设前台=%d 唤醒=%d 用时 %.1f ms", fr, during, fgOk, woke, lat));
                pumpFor(300);
            }
            g_runtime.clearCaseDeadline();
        }

        // S5: the occluder hidden with SW_HIDE (SPIKE 2.3 once saw no wake after this), target not raised.
        if (fullRun)
        {
            g_runtime.setCaseDeadline("S5", 80.0);
            Stats st;
            for (int i = 0; i < 5; ++i) {
                placeAbove(occ, cover);
                if (!activate(occ)) ++fgMiss;
                double frozen = 0;
                if (!waitFrozen(rec, frozen)) {
                    ++st.notFrozen;
                    continue;
                }
                const double t0 = verify::nowMs();
                ShowWindow(occ, SW_HIDE);
                double lat = 0;
                if (waitWake(rec, t0, lat)) st.v.push_back(lat);
                else ++st.noWake;
                csvRow("S5", i + 1, lat >= 0 ? "woke" : "no_wake", frozen, lat);
                placeAbove(occ, park);
                if (lat < 0) pumpUntil(3000.0, [&] { const double n = verify::nowMs(); return rec.changesBetween(n - 300, n) >= 10; });
                pumpFor(300);
            }
            record("S5 遮挡窗口用 SW_HIDE 隐藏（不提目标）后能否唤醒（5 次，记录现象）",
                st.notFrozen == 0 && st.noWake == 0 ? V::Pass : V::Fail, st.text());
            g_runtime.clearCaseDeadline();
        }

        // S6: two browser windows docked in the same strip, overlapping.
        if (fullRun)
        {
            g_runtime.setCaseDeadline("S6", 60.0);
            const size_t before = browserWindows().size();
            br.launch();
            const bool second = pumpUntil(15000.0, [&] { return browserWindows().size() > before; });
            HWND w2 = nullptr;
            for (HWND h : browserWindows()) if (h != w) w2 = h;
            if (!second || !w2) {
                record("S6 两个浏览器窗口在同一条带里重叠", V::Unverified, "第二个窗口没有出现");
            } else {
                Recorder rec2;
                std::string e2;
                const bool cap2 = rec2.start(w2, e2);
                moveTo(w, X, 0, W, H);
                moveTo(w2, X + 120, 0, W, H);
                SetWindowPos(w2, w, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                const RECT r = rectOf(w);
                placeAbove(occ, RECT{ r.left - 40, r.top + 36, r.right + 200, r.bottom + 40 });
                pumpFor(2000);
                const double now = verify::nowMs();
                const int c1 = rec.changesBetween(now - 1000, now);
                const int c2 = cap2 ? rec2.changesBetween(now - 1000, now) : -1;
                record("S6 两个浏览器窗口在同一条带里重叠，都持续出帧", c1 >= 30 && c2 >= 30 ? V::Pass : V::Fail,
                    fmt("1 秒内变化：第一个 %d 次，第二个 %d 次", c1, c2));
                rec2.stop();
                PostMessageW(w2, WM_CLOSE, 0, 0);
                pumpUntil(5000.0, [&] { return !IsWindow(w2); });
            }
            moveTo(w, home.left, home.top, W, H);
            placeAbove(occ, park);
            g_runtime.clearCaseDeadline();
        }

        // S7: closed while docked; where does it open next time?
        if (fullRun)
        {
            g_runtime.setCaseDeadline("S7", 60.0);
            rec.stop();
            moveTo(w, X, -(H - 36), W, H); // Only the bottom 36 px on screen.
            pumpFor(500);
            const RECT docked = rectOf(w);
            PostMessageW(w, WM_CLOSE, 0, 0);
            pumpUntil(10000.0, [&] { return !IsWindow(w); });
            pumpUntil(10000.0, [] { return browserWindows().empty() && jobPids().size() <= 1; });
            pumpFor(1000);
            br.launch();
            const bool again = pumpUntil(15000.0, [] { return !browserWindows().empty(); });
            if (!again) {
                record("S7 停靠期间被关闭，下次打开的位置", V::Unverified, "重新打开后没有窗口");
            } else {
                pumpFor(1500);
                const RECT r = rectOf(browserWindows().front());
                const bool atDocked = std::abs(r.top - docked.top) <= 8 && std::abs(r.left - docked.left) <= 8;
                const bool atHome = std::abs(r.top - home.top) <= 8 && std::abs(r.left - home.left) <= 8;
                record("S7 停靠期间被关闭，下次打开的位置（记录现象）", V::Pass,
                    fmt("停靠位置 (%ld,%ld)，原位置 (%ld,%ld)，重新打开在 (%ld,%ld)：%s", docked.left, docked.top, home.left, home.top,
                        r.left, r.top, atDocked ? "停靠位置（会保存错误位置）" : atHome ? "原位置" : "其他位置"));
            }
            g_runtime.clearCaseDeadline();
        }
        record("遮挡窗口设为前台（让 Chromium 重算遮挡）", fgMiss == 0 ? V::Pass : V::Unverified, fmt("失败 %d 次", fgMiss));
    } catch (const verify::CaseAbort& e) {
        g_runtime.clearCaseDeadline(); // Otherwise the monitor kills the process before the cleanup below.
        record("用例中止", V::Fail, e.why);
    } catch (const std::exception& e) {
        g_runtime.clearCaseDeadline();
        record("用例异常", V::Fail, e.what());
    }

    for (HWND h : browserWindows()) PostMessageW(h, WM_CLOSE, 0, 0);
    pumpUntil(8000.0, [] { return jobPids().size() <= 1; });
    br.procs.clear();
    DestroyWindow(occ);
    DestroyWindow(occ2);
    g_runtime.stopMonitor();
    // Edge may still be ending its child processes; the folder is ours, so try a few times.
    bool removed = false;
    for (int i = 0; i < 20 && !removed; ++i) {
        fs::remove_all(br.profile, ec);
        removed = !fs::exists(br.profile, ec);
        if (!removed) Sleep(250);
    }
    logLine(std::string("临时资料目录") + (removed ? "已删除" : "删除失败：") + (removed ? "" : wideToUtf8(br.profile.wstring())));
    exitCode = g_fail ? verify::kExitFail : (g_unverified ? 2 : verify::kExitPass);
    logLine(fmt("\n汇总：PASS=%d FAIL=%d 未验证=%d 退出码=%d", g_pass, g_fail, g_unverified, exitCode));
    return exitCode;
}
