#include "window/SafeCalls.h"
#include "window/WindowTracker.h"

#include <objbase.h>
#include <oleauto.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shldisp.h>
#include <exdisp.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

namespace stagedeck::win::safe {

namespace {

constexpr size_t kMaxPendingCalls = 64;
constexpr size_t kMaxIdleWorkers = 4;

struct Registry {
    std::mutex mtx;
    HWND activeHwnds[kMaxPendingCalls]{};
    size_t hwndCount = 0;
    size_t total = 0;
};

Registry& registry() {
    static Registry* r = new Registry(); // Leaked on purpose: abandoned threads may outlive static destruction.
    return *r;
}

bool tryRegister(HWND hwnd) {
    auto& r = registry();
    std::lock_guard<std::mutex> lock(r.mtx);
    if (r.total >= kMaxPendingCalls) return false;
    if (hwnd) {
        for (size_t i = 0; i < r.hwndCount; ++i) {
            if (r.activeHwnds[i] == hwnd) return false;
        }
        r.activeHwnds[r.hwndCount++] = hwnd;
    }
    ++r.total;
    return true;
}

void unregister(HWND hwnd) noexcept {
    auto& r = registry();
    std::lock_guard<std::mutex> lock(r.mtx);
    if (hwnd) {
        for (size_t i = 0; i < r.hwndCount; ++i) {
            if (r.activeHwnds[i] == hwnd) {
                r.activeHwnds[i] = r.activeHwnds[--r.hwndCount];
                break;
            }
        }
    }
    if (r.total > 0) --r.total;
}

RectPx fromRect(const RECT& r) noexcept { return RectPx{ r.left, r.top, r.right, r.bottom }; }
RECT toRect(const RectPx& r) noexcept { return RECT{ r.left, r.top, r.right, r.bottom }; }

int32_t overlap(int32_t a0, int32_t a1, int32_t b0, int32_t b1) noexcept {
    return std::min(a1, b1) - std::max(a0, b0);
}

// How far the work area's origin is from the monitor's origin, for the monitor nearest to rect.
POINT workspaceOffset(const RectPx& rect) noexcept {
    POINT off{ 0, 0 };
    const RECT r = toRect(rect);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    HMONITOR mon = MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        off.x = mi.rcWork.left - mi.rcMonitor.left;
        off.y = mi.rcWork.top - mi.rcMonitor.top;
    }
    return off;
}

RectPx translated(const RectPx& r, int32_t dx, int32_t dy) noexcept {
    return RectPx{ r.left + dx, r.top + dy, r.right + dx, r.bottom + dy };
}

} // namespace

// ---- Timed calls -------------------------------------------------------------------------------------------

struct TimedCall::State {
    CallContext ctx;
    std::function<void(const CallContext&)> fn;
    HWND hwnd = nullptr;
    HANDLE done = nullptr;
    bool inlineDone = false;
    ~State() {
        if (done) CloseHandle(done);
    }

    struct PoolTask {
        std::shared_ptr<State> state;
        DPI_AWARENESS_CONTEXT dpi = nullptr;
    };

    struct WorkerPool {
        std::mutex mtx;
        std::condition_variable cv;
        std::deque<PoolTask> tasks;
        size_t idleWorkers = 0;
        size_t totalWorkers = 0;
    };

    static WorkerPool& workerPool() {
        // Leaked on purpose: abandoned workers blocked inside hung Win32 calls may outlive static destruction.
        static WorkerPool* p = new WorkerPool();
        return *p;
    }

    static void runPoolWorker() {
        WorkerPool& pool = workerPool();
        DPI_AWARENESS_CONTEXT lastDpi = nullptr;

        for (;;) {
            PoolTask task;
            {
                std::unique_lock<std::mutex> lk(pool.mtx);
                ++pool.idleWorkers;
                if (pool.tasks.empty()) {
                    if (pool.totalWorkers > kMaxIdleWorkers) {
                        pool.cv.wait_for(lk, std::chrono::seconds(30), [&]() { return !pool.tasks.empty(); });
                        if (pool.tasks.empty() && pool.totalWorkers > kMaxIdleWorkers) {
                            --pool.idleWorkers;
                            --pool.totalWorkers;
                            return;
                        }
                    } else {
                        pool.cv.wait(lk, [&]() { return !pool.tasks.empty(); });
                    }
                }
                --pool.idleWorkers;
                if (pool.tasks.empty()) continue;
                task = std::move(pool.tasks.front());
                pool.tasks.pop_front();
            }

            if (!task.state) continue;
            if (task.dpi && (!lastDpi || !AreDpiAwarenessContextsEqual(lastDpi, task.dpi))) {
                SetThreadDpiAwarenessContext(task.dpi);
                lastDpi = task.dpi;
            }

            struct TaskCleanup {
                std::shared_ptr<State>& st;
                ~TaskCleanup() noexcept {
                    try { st->fn = nullptr; } catch (...) {}
                    // Unregister first, so a waiter that sees the event can start the next call right away.
                    unregister(st->hwnd);
                    SetEvent(st->done);
                }
            } cleanup{ task.state };

            try {
                if (task.state->fn) task.state->fn(task.state->ctx);
            } catch (...) {
            }
        }
    }
};

TimedCall TimedCall::start(HWND hwnd, std::function<void(const CallContext&)> fn) {
    TimedCall call;
    if (hwnd && GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId()) {
        if (hasPendingCall(hwnd)) return call;
        auto st = std::make_shared<State>();
        st->hwnd = hwnd;
        st->inlineDone = true;
        if (fn) fn(st->ctx);
        call.state_ = std::move(st);
        return call;
    }

    auto st = std::make_shared<State>();
    st->hwnd = hwnd;
    st->fn = std::move(fn);
    st->done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!st->done) return call;

    if (!tryRegister(hwnd)) return call;
    // Rectangles depend on the thread's DPI awareness, so the worker thread must use the caller's.
    const DPI_AWARENESS_CONTEXT dpi = GetThreadDpiAwarenessContext();

    State::WorkerPool& pool = State::workerPool();
    {
        std::lock_guard<std::mutex> lk(pool.mtx);
        pool.tasks.push_back(State::PoolTask{ st, dpi });
        if (pool.idleWorkers < pool.tasks.size() && pool.totalWorkers < kMaxPendingCalls) {
            try {
                std::thread(State::runPoolWorker).detach();
                ++pool.totalWorkers;
            } catch (const std::system_error&) {
                if (pool.idleWorkers == 0) {
                    pool.tasks.pop_back();
                    unregister(hwnd);
                    return call;
                }
            }
        }
    }
    pool.cv.notify_one();
    call.state_ = std::move(st);
    return call;
}

bool TimedCall::wait(DWORD timeoutMs) {
    if (!state_) return false;
    if (state_->inlineDone) return true;
    if (WaitForSingleObject(state_->done, timeoutMs) == WAIT_OBJECT_0) return true;
    state_->ctx.cancelled.store(true);
    return false;
}

CallStatus runWithTimeout(HWND hwnd, DWORD timeoutMs, std::function<void()> fn) {
    TimedCall call = TimedCall::start(hwnd, [fn = std::move(fn)](const CallContext&) { fn(); });
    if (call.refused()) return CallStatus::Refused;
    return call.wait(timeoutMs) ? CallStatus::Done : CallStatus::TimedOut;
}

bool hasPendingCall(HWND hwnd) {
    if (!hwnd) return false;
    auto& r = registry();
    std::lock_guard<std::mutex> lock(r.mtx);
    for (size_t i = 0; i < r.hwndCount; ++i) {
        if (r.activeHwnds[i] == hwnd) return true;
    }
    return false;
}

// ---- Monitors and rectangles -------------------------------------------------------------------------------

std::vector<MonitorRects> enumerateMonitors() {
    std::vector<MonitorRects> out;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR mon, HDC, LPRECT, LPARAM lp) -> BOOL {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            reinterpret_cast<std::vector<MonitorRects>*>(lp)->push_back({ fromRect(mi.rcMonitor), fromRect(mi.rcWork) });
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&out));
    return out;
}

bool intersectsAnyMonitor(const RectPx& r, const std::vector<MonitorRects>& monitors) noexcept {
    for (const auto& m : monitors) {
        if (overlap(r.left, r.right, m.monitor.left, m.monitor.right) > 0 &&
            overlap(r.top, r.bottom, m.monitor.top, m.monitor.bottom) > 0) {
            return true;
        }
    }
    return false;
}

bool isReachable(const RectPx& r, const std::vector<MonitorRects>& monitors) noexcept {
    if (monitors.empty()) return true;
    const int32_t needW = std::min(std::max(1, r.width()), 120);
    const int32_t needH = std::min(std::max(1, r.height()), 60);
    for (const auto& m : monitors) {
        if (overlap(r.left, r.right, m.work.left, m.work.right) >= needW &&
            overlap(r.top, r.bottom, m.work.top, m.work.bottom) >= needH) {
            return true;
        }
    }
    return false;
}

RectPx clampToWorkArea(const RectPx& rect, const RectPx& work) noexcept {
    const int32_t waW = std::max<int32_t>(1, work.width());
    const int32_t waH = std::max<int32_t>(1, work.height());
    const int32_t w = std::clamp<int32_t>(rect.width(), 1, waW);
    const int32_t h = std::clamp<int32_t>(rect.height(), 1, waH);
    const int32_t left = std::clamp(rect.left, work.left, std::max(work.left, work.right - w));
    const int32_t top = std::clamp(rect.top, work.top, std::max(work.top, work.bottom - h));
    return RectPx{ left, top, left + w, top + h };
}

RectPx reachableRect(const RectPx& r, const std::vector<MonitorRects>& monitors) noexcept {
    if (isReachable(r, monitors)) return r;
    const RECT rc = toRect(r);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    HMONITOR mon = MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return r;
    return clampToWorkArea(r, fromRect(mi.rcWork));
}

int maxRectDiffPx(const RectPx& a, const RectPx& b) noexcept {
    const auto diff = [](int32_t x, int32_t y) noexcept -> int64_t {
        const int64_t d = static_cast<int64_t>(x) - static_cast<int64_t>(y);
        return d < 0 ? -d : d;
    };
    const int64_t m = std::max({ diff(a.left, b.left), diff(a.top, b.top),
        diff(a.right, b.right), diff(a.bottom, b.bottom) });
    return static_cast<int>(std::min<int64_t>(INT_MAX, m));
}

bool readWindowRect(HWND hwnd, RectPx& out) noexcept {
    RECT rc{};
    if (!GetWindowRect(hwnd, &rc)) return false;
    out = fromRect(rc);
    return true;
}

bool readExStyle(HWND hwnd, int64_t& out) noexcept {
    SetLastError(0);
    const LONG_PTR v = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (v == 0 && GetLastError() != 0) return false;
    out = static_cast<int64_t>(v);
    return true;
}

RectPx workspaceToScreen(const RectPx& workspace, bool toolWindow) noexcept {
    if (toolWindow) return workspace;
    const POINT off = workspaceOffset(workspace);
    return translated(workspace, off.x, off.y);
}

RectPx screenToWorkspace(const RectPx& screen, bool toolWindow) noexcept {
    if (toolWindow) return screen;
    const POINT off = workspaceOffset(screen);
    return translated(screen, -off.x, -off.y);
}

// ---- Journal text helpers ----------------------------------------------------------------------------------

std::string encodeClassName(const std::wstring& name) {
    if (name.empty()) return "-";
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(name.size());
    for (const wchar_t c : name) {
        const bool plain = (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') ||
            c == L'_' || c == L'.' || c == L':';
        if (plain) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x80) {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        } else { // %uXXXX keeps unpaired surrogates, which UTF-8 could not.
            out += "%u";
            for (int s = 12; s >= 0; s -= 4) out.push_back(kHex[(c >> s) & 0xF]);
        }
    }
    return out;
}

bool decodeClassName(const std::string& token, std::wstring& out) {
    out.clear();
    if (token.empty()) return false;
    if (token == "-") return true;
    out.reserve(token.size());
    const auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < token.size();) {
        if (token[i] != '%') {
            const unsigned char c = static_cast<unsigned char>(token[i]);
            if (c <= 0x20 || c >= 0x7F) return false;
            out.push_back(static_cast<wchar_t>(c));
            ++i;
            continue;
        }
        ++i;
        size_t digits = 2;
        if (i < token.size() && token[i] == 'u') {
            digits = 4;
            ++i;
        }
        if (i + digits > token.size()) return false;
        int v = 0;
        for (size_t k = 0; k < digits; ++k) {
            const int h = hexVal(token[i + k]);
            if (h < 0) return false;
            v = v * 16 + h;
        }
        out.push_back(static_cast<wchar_t>(v));
        i += digits;
    }
    return true;
}

std::wstring journalLockName(const std::wstring& path) {
    std::wstring full = path;
    const DWORD need = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (need > 0) {
        std::wstring buf(need, L'\0');
        const DWORD got = GetFullPathNameW(path.c_str(), need, buf.data(), nullptr);
        if (got > 0 && got < need) {
            buf.resize(got);
            full = buf;
        }
    }
    // Expand 8.3 names using the nearest existing ancestor, so two spellings of one file share one lock.
    size_t cut = full.find_last_of(L"\\/");
    while (cut != std::wstring::npos && cut > 2) {
        const std::wstring dir = full.substr(0, cut);
        const DWORD n = GetLongPathNameW(dir.c_str(), nullptr, 0);
        if (n != 0) {
            std::wstring buf(n, L'\0');
            const DWORD got = GetLongPathNameW(dir.c_str(), buf.data(), n);
            if (got > 0 && got < n) {
                buf.resize(got);
                full = buf + full.substr(cut);
            }
            break;
        }
        cut = full.find_last_of(L"\\/", cut - 1);
    }
    CharLowerBuffW(full.data(), static_cast<DWORD>(full.size()));
    uint64_t h = 14695981039346656037ull;
    for (const wchar_t c : full) {
        for (const unsigned b : { static_cast<unsigned>(c) & 0xFFu, static_cast<unsigned>(c) >> 8 }) {
            h ^= b;
            h *= 1099511628211ull;
        }
    }
    wchar_t name[64]{};
    swprintf_s(name, L"Local\\StageDeck_Jrnl_%016llx", static_cast<unsigned long long>(h));
    return name;
}

// ---- Window state ------------------------------------------------------------------------------------------

bool readLayeredAttributes(HWND hwnd, COLORREF& key, BYTE& alpha, DWORD& flags) noexcept {
    key = 0;
    alpha = 255;
    flags = 0;
    return GetLayeredWindowAttributes(hwnd, &key, &alpha, &flags) && flags != 0;
}

bool looksHiddenByUs(HWND hwnd) noexcept {
    int64_t ex = 0;
    if (!readExStyle(hwnd, ex)) return false;
    if (!(ex & WS_EX_LAYERED) || !(ex & WS_EX_TRANSPARENT)) return false;
    COLORREF key = 0;
    BYTE alpha = 255;
    DWORD flags = 0;
    // Color-key-only windows report a meaningless alpha, hence the LWA_ALPHA check.
    return readLayeredAttributes(hwnd, key, alpha, flags) && (flags & LWA_ALPHA) && alpha == 0;
}

OurState classifyOurState(HWND hwnd, const WindowJournalEntry& e, int64_t* outClearBits) {
    int64_t unused = 0;
    int64_t& clear = outClearBits ? *outClearBits : unused;
    clear = 0;
    if (e.hideMethod == HideMethod::OffscreenSharedThumb) {
        RectPx cur{};
        if (!readWindowRect(hwnd, cur)) return OurState::NotOurs;
        const auto monitors = enumerateMonitors();
        const bool disjoint = !monitors.empty() && !intersectsAnyMonitor(cur, monitors);
        return (cur == e.hiddenRect || disjoint) ? OurState::Offscreen : OurState::NotOurs;
    }
    if (e.hideMethod != HideMethod::LayeredTransparent) return OurState::NotOurs;

    int64_t ex = 0;
    if (!readExStyle(hwnd, ex)) return OurState::NotOurs;
    const bool allOurBits = e.appliedBits != 0 && (ex & e.appliedBits) == e.appliedBits;
    if (ex & WS_EX_LAYERED) {
        COLORREF key = 0;
        BYTE alpha = 255;
        DWORD flags = 0;
        const bool readable = GetLayeredWindowAttributes(hwnd, &key, &alpha, &flags) != FALSE;
        const bool wasAlphaZero = e.hasLwa && (e.lwaFlags & LWA_ALPHA) && e.lwaAlpha == 0;
        if (readable && (flags & LWA_ALPHA) && alpha == 0 && !wasAlphaZero && !e.isUlw()) {
            clear = e.appliedBits & ex;
            return OurState::LayeredFull;
        }
        if (e.appliedBits & WS_EX_LAYERED) {
            // The window was not layered before. Measured on Windows 11 26200 for windows that are or were visible:
            //   only the bit was added, never layered before     -> readable, alpha 0,   flags 0
            //   only the bit was added, earlier layered phase    -> readable, alpha 255, flags LWA_ALPHA (always reset)
            //   the program used UpdateLayeredWindow             -> not readable
            //   bit added to / kept by a window hidden (SW_HIDE) -> not readable either
            // So for a visible window "not readable" means ULW and LAYERED stays; for a self-hidden one it is ambiguous
            // and LAYERED goes, because a half-done window would never be visible again.
            const bool undecided = readable && flags == 0;
            const bool defaultAlpha = readable && flags == LWA_ALPHA && alpha == 255 && allOurBits;
            const bool ambiguous = !readable && allOurBits && !IsWindowVisible(hwnd);
            if (undecided || defaultAlpha || ambiguous) {
                clear = e.appliedBits & ex;
                return OurState::LayeredHalf;
            }
        }
    }
    if (e.appliedBits & ex & WS_EX_TRANSPARENT) {
        // Own alpha, ULW by now, or an earlier restore that got no further than the alpha. LAYERED is left alone:
        // it carries what the program shows.
        clear = WS_EX_TRANSPARENT;
        return OurState::LayeredBitsOnly;
    }
    if (e.moved()) {
        RectPx cur{};
        if (readWindowRect(hwnd, cur) && cur == e.hiddenRect) return OurState::PositionLeft;
    }
    return OurState::NotOurs;
}

IdentityCheck checkIdentity(const WindowJournalEntry& e, std::string* outReason) {
    const auto say = [&](const char* text, IdentityCheck r) {
        if (outReason) *outReason = text;
        return r;
    };
    const HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(e.hwnd));
    if (!hwnd || !IsWindow(hwnd)) return say("window no longer exists", IdentityCheck::Gone);
    if (e.processCreateTime == 0) return say("entry has no process start time", IdentityCheck::Unverifiable);

    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (tid == 0 || pid == 0) {
        return IsWindow(hwnd) ? say("thread/process id unreadable", IdentityCheck::Unverifiable)
                              : say("window no longer exists", IdentityCheck::Gone);
    }
    if (pid != e.pid) return say("pid mismatch (handle recycled)", IdentityCheck::Gone);
    uint64_t created = 0;
    if (!getProcessCreationTime64(pid, created)) {
        return IsWindow(hwnd) ? say("process start time unreadable", IdentityCheck::Unverifiable)
                              : say("window no longer exists", IdentityCheck::Gone);
    }
    if (created != e.processCreateTime) return say("process start time mismatch", IdentityCheck::Gone);

    // Legacy V1 records carry neither a thread id nor a class name.
    if (e.threadId != 0 && tid != e.threadId) return say("thread id mismatch", IdentityCheck::Gone);
    if (!e.className.empty()) {
        wchar_t cls[257]{};
        if (GetClassNameW(hwnd, cls, 257) <= 0) {
            return IsWindow(hwnd) ? say("class name unreadable", IdentityCheck::Unverifiable)
                                  : say("window no longer exists", IdentityCheck::Gone);
        }
        if (e.className != cls) return say("class name mismatch", IdentityCheck::Gone);
    }
    return IdentityCheck::Same;
}

namespace {

bool looksLikeSpecialShellTarget(const std::wstring& target) {
    if (target.size() >= 2 && target[0] == L':' && target[1] == L':') return true;
    if (target.find(L"://") != std::wstring::npos) return true;
    const size_t colon = target.find(L':');
    if (colon != std::wstring::npos && colon >= 2) {
        bool allScheme = true;
        for (size_t i = 0; i < colon; ++i) {
            const wchar_t ch = target[i];
            const bool ok = (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
                            (ch >= L'0' && ch <= L'9') || ch == L'+' || ch == L'-' || ch == L'.';
            if (!ok) {
                allScheme = false;
                break;
            }
        }
        if (allScheme) return true;
    }
    return false;
}

bool tryShellExecuteViaExplorer(const std::wstring& file,
                                const std::wstring& args,
                                const std::wstring& dir,
                                const wchar_t* verb,
                                int showCmd) {
    using Microsoft::WRL::ComPtr;

    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(hrCom) && hrCom != RPC_E_CHANGED_MODE) {
        return false;
    }
    struct ComUninitGuard {
        bool active = false;
        ~ComUninitGuard() {
            if (active) CoUninitialize();
        }
    } comGuard{ SUCCEEDED(hrCom) };

    ComPtr<IShellWindows> shellWindows;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&shellWindows))) ||
        !shellWindows) {
        return false;
    }

    VARIANT vtLoc{};
    VariantInit(&vtLoc);
    VARIANT vtEmpty{};
    VariantInit(&vtEmpty);
    long hwndDesktop = 0;
    ComPtr<IDispatch> dispDesktop;
    if (FAILED(shellWindows->FindWindowSW(&vtLoc, &vtEmpty, SWC_DESKTOP, &hwndDesktop, SWFO_NEEDDISPATCH,
                                          &dispDesktop)) ||
        !dispDesktop) {
        return false;
    }

    ComPtr<IServiceProvider> sp;
    if (FAILED(dispDesktop.As(&sp)) || !sp) return false;

    ComPtr<IShellBrowser> browser;
    if (FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) || !browser) return false;

    ComPtr<IShellView> view;
    if (FAILED(browser->QueryActiveShellView(&view)) || !view) return false;

    ComPtr<IDispatch> dispView;
    if (FAILED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&dispView))) || !dispView) return false;

    ComPtr<IShellFolderViewDual> folderView;
    if (FAILED(dispView.As(&folderView)) || !folderView) return false;

    ComPtr<IDispatch> dispApp;
    if (FAILED(folderView->get_Application(&dispApp)) || !dispApp) return false;

    ComPtr<IShellDispatch2> shellDispatch;
    if (FAILED(dispApp.As(&shellDispatch)) || !shellDispatch) return false;

    struct BstrGuard {
        BSTR b = nullptr;
        ~BstrGuard() {
            if (b) SysFreeString(b);
        }
    };
    struct VariantGuard {
        VARIANT v{};
        VariantGuard() { VariantInit(&v); }
        ~VariantGuard() { VariantClear(&v); }
        bool setBstr(const std::wstring& s) {
            BSTR b = SysAllocString(s.c_str());
            if (!b) return false;
            v.vt = VT_BSTR;
            v.bstrVal = b;
            return true;
        }
    };

    BstrGuard bstrFile{ SysAllocString(file.c_str()) };
    if (!bstrFile.b) return false;

    VariantGuard vtArgs;
    if (!args.empty() && !vtArgs.setBstr(args)) return false;

    VariantGuard vtDir;
    if (!dir.empty() && !vtDir.setBstr(dir)) return false;

    VariantGuard vtVerb;
    if (verb && *verb && !vtVerb.setBstr(verb)) return false;

    VariantGuard vtShow;
    vtShow.v.vt = VT_I4;
    vtShow.v.lVal = showCmd;

    AllowSetForegroundWindow(ASFW_ANY);
    const HRESULT hrExec = shellDispatch->ShellExecute(bstrFile.b, vtArgs.v, vtDir.v, vtVerb.v, vtShow.v);
    return SUCCEEDED(hrExec);
}

} // namespace

bool shellExecuteDeElevated(const std::wstring& file,
                            const std::wstring& args,
                            const std::wstring& dir,
                            const wchar_t* verb,
                            int showCmd) {
    if (file.empty()) return false;

    // Guard concrete disk paths so stale shortcuts return false cleanly instead of popping an Explorer error dialog.
    if (!looksLikeSpecialShellTarget(file) &&
        (file.find(L'\\') != std::wstring::npos || file.find(L'/') != std::wstring::npos)) {
        if (GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) {
            return false;
        }
    }

    if (WindowTracker::isCurrentProcessElevated()) {
        if (tryShellExecuteViaExplorer(file, args, dir, verb, showCmd)) {
            return true;
        }
    }

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = (verb && *verb) ? verb : nullptr;
    sei.lpFile = file.c_str();
    sei.lpParameters = args.empty() ? nullptr : args.c_str();
    sei.lpDirectory = dir.empty() ? nullptr : dir.c_str();
    sei.nShow = showCmd;
    return ShellExecuteExW(&sei) != FALSE;
}

} // namespace stagedeck::win::safe
