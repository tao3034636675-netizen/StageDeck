#include "visual/StripInputHook.h"

#include "common/Logger.h"

#include <algorithm>

namespace stagedeck::visual {
namespace {

// The hook procedure has no context parameter. It always runs on the thread that installed it.
thread_local StripInputHook* t_hook = nullptr;

constexpr UINT kMsgReinstall = WM_APP + 1; // Thread message.

double qpcPerMs() noexcept {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return f.QuadPart > 0 ? static_cast<double>(f.QuadPart) / 1000.0 : 1.0;
}

double qpcMs() noexcept {
    static const double perMs = qpcPerMs();
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return static_cast<double>(li.QuadPart) / perMs;
}

uint64_t packPoint(POINT p) noexcept {
    return (static_cast<uint64_t>(static_cast<uint32_t>(p.x)) << 32) | static_cast<uint32_t>(p.y);
}

// The hook reports positions beyond the nearest monitor border while the pointer is pushed against its edge;
// clamp to that monitor's rcMonitor so mixed-height multi-monitor dead corners don't falsely trigger hook reinstall.
POINT onDesktop(uint64_t packed) noexcept {
    POINT p{
        static_cast<int>(static_cast<int32_t>(packed >> 32)),
        static_cast<int>(static_cast<int32_t>(static_cast<uint32_t>(packed)))
    };
    if (HMONITOR mon = MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST)) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi) && mi.rcMonitor.right > mi.rcMonitor.left && mi.rcMonitor.bottom > mi.rcMonitor.top) {
            return POINT{
                std::clamp<LONG>(p.x, mi.rcMonitor.left, mi.rcMonitor.right - 1),
                std::clamp<LONG>(p.y, mi.rcMonitor.top, mi.rcMonitor.bottom - 1)
            };
        }
    }
    const LONG l = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const LONG t = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const LONG r = l + std::max<LONG>(1, GetSystemMetrics(SM_CXVIRTUALSCREEN)) - 1;
    const LONG b = t + std::max<LONG>(1, GetSystemMetrics(SM_CYVIRTUALSCREEN)) - 1;
    return POINT{ std::clamp<LONG>(p.x, l, r), std::clamp<LONG>(p.y, t, b) };
}

} // namespace

void StripInputHook::bind(core::StripInputGate& gate, HWND target, UINT pointerMsg, UINT wheelMsg, UINT desktopClickMsg) {
    gate_ = &gate;
    target_ = target;
    pointerMsg_ = pointerMsg;
    wheelMsg_ = wheelMsg;
    desktopClickMsg_ = desktopClickMsg;
}

bool StripInputHook::start(core::StripInputGate& gate, HWND target, UINT pointerMsg, UINT wheelMsg, UINT desktopClickMsg) {
    if (thread_.joinable()) return installed();
    bind(gate, target, pointerMsg, wheelMsg, desktopClickMsg);
    qpcMs(); // Initializes the function static before the callback can be the first user.
    POINT start{};
    if (GetCursorPos(&start)) lastPoint_.store(packPoint(start), std::memory_order_relaxed);
    const HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ready) return false;
    try {
        thread_ = std::thread([this, ready] { threadMain(ready); });
    } catch (...) {
        CloseHandle(ready);
        return false;
    }
    WaitForSingleObject(ready, INFINITE); // Set right after the first install attempt; nothing in between can block.
    CloseHandle(ready);
    return installed();
}

void StripInputHook::stop() {
    if (!thread_.joinable()) return;
    PostThreadMessageW(threadId_.load(), WM_QUIT, 0, 0);
    thread_.join(); // The hook is gone before anything the callback uses.
    threadId_ = 0;
}

void StripInputHook::install() {
    leftDownValid_ = false;
    leftDragged_ = false;
    if (const HHOOK old = hook_.exchange(nullptr)) UnhookWindowsHookEx(old); // Fails harmlessly if Windows removed it.
    const HHOOK h = SetWindowsHookExW(WH_MOUSE_LL, &StripInputHook::hookProc, GetModuleHandleW(nullptr), 0);
    const DWORD err = h ? ERROR_SUCCESS : GetLastError();
    if (!h && !installFailureLogged_) SD_LOG_WARN("strip", "WH_MOUSE_LL hook unavailable err=%lu", err);
    installFailureLogged_ = h == nullptr; // Once per failure, however often it is tried again.
    hook_.store(h, std::memory_order_release);
}

void StripInputHook::threadMain(HANDLE ready) {
    t_hook = this;
    MSG msg{};
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE); // Creates the queue that stop() posts to.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    threadId_.store(GetCurrentThreadId(), std::memory_order_release);
    install();
    SetEvent(ready);
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.hwnd == nullptr && msg.message == kMsgReinstall) {
            install();
            reinstalls_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (const HHOOK h = hook_.exchange(nullptr)) UnhookWindowsHookEx(h);
    t_hook = nullptr;
}

bool StripInputHook::checkAlive(POINT actual, double nowMs) {
    if (!thread_.joinable()) return false;
    if (nowMs - lastCheckMs_ < kCheckMinMs) return installed();
    lastCheckMs_ = nowMs;
    const uint64_t calls = callbacks_.load(std::memory_order_relaxed);
    const bool differs = !installed() || packPoint(actual) != packPoint(onDesktop(lastPoint_.load(std::memory_order_relaxed)));
    // One difference may be a program moving the pointer, or an event that is just under way. Any callback in between
    // shows that the hook works.
    const bool dead = differs && (!installed() || (mismatch_ && calls == mismatchCallbacks_));
    mismatch_ = differs && !dead;
    mismatchCallbacks_ = calls;
    if (dead) {
        lastPoint_.store(packPoint(actual), std::memory_order_relaxed); // Start over with the new hook.
        PostThreadMessageW(threadId_.load(), kMsgReinstall, 0, 0);
    }
    return installed();
}

LRESULT CALLBACK StripInputHook::hookProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && lp && t_hook) {
        if (t_hook->onHook(wp, *reinterpret_cast<const MSLLHOOKSTRUCT*>(lp)) != 0) return 1;
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

LRESULT StripInputHook::onHook(WPARAM wp, const MSLLHOOKSTRUCT& info) {
    const double t = qpcMs();
    bool consume = false;
    if (wp == WM_MOUSEMOVE) {
        if (leftDownValid_ && (std::abs(info.pt.x - leftDownPt_.x) > 6 || std::abs(info.pt.y - leftDownPt_.y) > 6)) {
            leftDragged_ = true;
        }
        lastPoint_.store(packPoint(info.pt), std::memory_order_relaxed);
        if (gate_->onMove(info.pt.x, info.pt.y, t) && !PostMessageW(target_, pointerMsg_, 0, 0)) gate_->pointerPostFailed();
    } else if (wp == WM_MOUSEWHEEL) {
        const auto r = gate_->onWheel(info.pt.x, info.pt.y, static_cast<short>(HIWORD(info.mouseData)), t);
        if (r.post && !PostMessageW(target_, wheelMsg_, 0, 0)) gate_->wheelPostFailed();
        consume = r.consume;
    } else if (wp == WM_LBUTTONDOWN) {
        if (desktopClickMsg_ != 0 && gate_->wantsDesktopClicks()) {
            leftDownPt_ = info.pt;
            leftDownTimeMs_ = t;
            leftDownValid_ = true;
            leftDragged_ = false;
        } else {
            leftDownValid_ = false;
        }
    } else if (wp == WM_LBUTTONUP) {
        if (leftDownValid_) {
            const bool cleanClick = !leftDragged_ && (t - leftDownTimeMs_) <= 1500.0;
            leftDownValid_ = false;
            leftDragged_ = false;
            if (cleanClick && desktopClickMsg_ != 0 && gate_->wantsDesktopClicks()) {
                if (gate_->recordDesktopClick(info.pt.x, info.pt.y) && !PostMessageW(target_, desktopClickMsg_, 0, 0)) {
                    gate_->desktopClickPostFailed();
                }
            }
        }
    }
    callbacks_.fetch_add(1, std::memory_order_relaxed);
    const auto us = static_cast<uint32_t>((qpcMs() - t) * 1000.0);
    if (us > maxCallbackUs_.load(std::memory_order_relaxed)) maxCallbackUs_.store(us, std::memory_order_relaxed);
    return consume ? 1 : 0;
}

} // namespace stagedeck::visual
