#pragma once

#include "core/StripInputGate.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <thread>

namespace stagedeck::visual {

// Owns the low-level mouse hook on a thread that does nothing else, so a busy UI thread never delays the system's mouse.
// The callback only feeds the gate and posts messages to the target window.
class StripInputHook {
public:
    StripInputHook() = default;
    ~StripInputHook() { stop(); }
    StripInputHook(const StripInputHook&) = delete;
    StripInputHook& operator=(const StripInputHook&) = delete;

    // Where events go. The gate and the window must outlive stop().
    void bind(core::StripInputGate& gate, HWND target, UINT pointerMsg, UINT wheelMsg, UINT desktopClickMsg = 0);
    // Binds and returns once the hook is installed, or false.
    bool start(core::StripInputGate& gate, HWND target, UINT pointerMsg, UINT wheelMsg, UINT desktopClickMsg = 0);
    void stop();

    // Windows removes a hook silently when it was too slow. UI thread, on occasions the user causes (no timer): if the
    // pointer is somewhere the hook has never reported, twice in a row, the hook is installed again. At most one attempt
    // per kCheckMinMs. Returns false while no hook is installed.
    bool checkAlive(POINT actual, double nowMs);

    bool installed() const noexcept { return hook_.load(std::memory_order_acquire) != nullptr; }
    DWORD threadId() const noexcept { return threadId_.load(std::memory_order_acquire); }
    uint32_t reinstallCount() const noexcept { return reinstalls_.load(std::memory_order_relaxed); }
    uint64_t callbackCount() const noexcept { return callbacks_.load(std::memory_order_relaxed); }
    uint32_t maxCallbackUs() const noexcept { return maxCallbackUs_.load(std::memory_order_relaxed); }

    static constexpr double kCheckMinMs = 2000.0;

    HHOOK hookHandle() const noexcept { return hook_.load(std::memory_order_acquire); }

    // What the hook does with one event; nonzero: consumed. Tests call it, without a hook, from a thread of their own.
    LRESULT onHook(WPARAM wp, const MSLLHOOKSTRUCT& info);

private:
    static LRESULT CALLBACK hookProc(int code, WPARAM wp, LPARAM lp);
    void threadMain(HANDLE ready);
    void install();

    core::StripInputGate* gate_ = nullptr;
    HWND target_ = nullptr;
    UINT pointerMsg_ = 0;
    UINT wheelMsg_ = 0;
    UINT desktopClickMsg_ = 0;

    POINT leftDownPt_{};
    double leftDownTimeMs_ = 0.0;
    bool leftDownValid_ = false;
    bool leftDragged_ = false;

    std::thread thread_;
    std::atomic<DWORD> threadId_{ 0 };
    std::atomic<HHOOK> hook_{ nullptr };
    std::atomic<uint64_t> lastPoint_{ 0 };
    std::atomic<uint64_t> callbacks_{ 0 };
    std::atomic<uint32_t> maxCallbackUs_{ 0 };
    std::atomic<uint32_t> reinstalls_{ 0 };

    bool installFailureLogged_ = false; // Hook thread only.

    // UI thread only.
    double lastCheckMs_ = -1.0e12;
    uint64_t mismatchCallbacks_ = 0;
    bool mismatch_ = false;
};

} // namespace stagedeck::visual
