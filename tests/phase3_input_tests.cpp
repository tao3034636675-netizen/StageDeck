// Input hand-over of the strip: hook thread -> gate -> UI thread. No real input is injected and the pointer is not moved:
// the hook callback is called directly. Run it on an invisible desktop, it shows an (empty) overlay window.
#include "core/StripController.h"
#include "core/StripInputGate.h"
#include "visual/StripInputHook.h"
#include "visual/StripOverlay.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace stagedeck;
using namespace stagedeck::core;
using namespace stagedeck::visual;

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* label, const std::string& detail = {}) {
    ok ? ++g_pass : ++g_fail;
    std::printf("%s %s%s%s\n", ok ? "[PASS]" : "[FAIL]", label, detail.empty() ? "" : "  -- ", detail.c_str());
}

template <class... A>
std::string fmt(const char* f, A... a) {
    char b[256]{};
    std::snprintf(b, sizeof(b), f, a...);
    return b;
}

double nowMs() {
    LARGE_INTEGER f{}, c{};
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
}

StripInputSnapshot snap(bool visible, int target = 0, int limit = 5) {
    StripInputSnapshot s;
    s.monitorLeft = 0;
    s.monitorTop = 0;
    s.monitorBottom = 2160;
    s.virtualLeft = 0;
    s.virtualTop = 0;
    s.virtualRight = 3840;
    s.virtualBottom = 2160;
    s.zoneRight = 431;
    s.edgeRight = 1;
    s.trackMoves = visible;
    s.acceptsWheel = visible && limit > 0;
    s.scrollTarget = target;
    s.scrollLimit = limit;
    return s;
}

void testMoves() {
    StripInputGate g;
    check(!g.onMove(0, 500, 1.0), "move: nothing is posted before the first snapshot");
    g.publish(snap(false));
    int posts = 0;
    for (int i = 0; i < 1000; ++i) posts += g.onMove(500 + i, 800, 2.0 + i) ? 1 : 0;
    check(posts == 0, "move: hidden strip, pointer away from the edge: no message at all", fmt("posts=%d", posts));
    check(g.onMove(1, 800, 2000.0), "move: x=1 is the edge");
    StripPointer p = g.takePointer(2001.0);
    check(p.x == 1 && p.y == 800 && p.timeMs > 1999.8 && p.timeMs < 2000.2, "move: position and event time arrive",
        fmt("x=%d y=%d t=%.2f", p.x, p.y, p.timeMs));
    check(g.onMove(2, 800, 2010.0), "move: leaving the edge is told once");
    g.takePointer(2010.0);
    check(!g.onMove(3, 800, 2011.0), "move: and then nothing more");
    check(g.onMove(-7, 800, 2020.0), "move: pushed beyond the left border counts as the edge");
    check(!g.onMove(-9, 801, 2021.0), "move: no second message while one is under way");
    p = g.takePointer(2022.0);
    check(p.x == 0 && p.y == 801, "move: but the newest position is the one delivered", fmt("x=%d y=%d", p.x, p.y));
    g.publish(snap(true));
    check(g.onMove(100, 2165, 2030.0), "move: visible strip tracks every move");
    p = g.takePointer(2031.0);
    check(p.x == 100 && p.y == 2159, "move: pushed beyond the bottom border stays in the strip", fmt("x=%d y=%d", p.x, p.y));
    g.onMove(100, 100, 2040.0);
    p = g.takePointer(2040.0);
    g.pointerPostFailed();
    check(g.onMove(101, 100, 2041.0), "move: a failed post is tried again");

    // A second monitor on the left: its pointer positions are no edge of ours.
    StripInputGate m;
    auto s = snap(false);
    s.virtualLeft = -1920;
    m.publish(s);
    check(!m.onMove(-5, 500, 1.0), "move: pointer on a monitor to the left does not reveal the strip");
    s.trackMoves = true;
    m.publish(s);
    check(m.onMove(-5, 500, 2.0) && m.takePointer(2.0).x == StripInputGate::kOutside, "move: it is outside the strip zone");

    // The packed time is 32 bit of 0.1 ms; after five days of uptime it has wrapped.
    StripInputGate w;
    w.publish(snap(true));
    const double late = 4294967296.0 / 10.0 * 3.0 - 5.0;
    w.onMove(10, 10, late);
    const double got = w.takePointer(late + 20.0).timeMs;
    check(got > late - 0.2 && got < late + 0.2, "move: event time survives the 32 bit wrap", fmt("error=%.2f ms", got - late));
}

void testWheel() {
    StripInputGate g;
    check(!g.onWheel(100, 500, -120, 1.0).consume, "wheel: unknown state is not consumed");
    g.publish(snap(false));
    check(!g.onWheel(100, 500, -120, 2.0).consume, "wheel: hidden strip is not consumed");
    g.publish(snap(true, 0, 0));
    check(!g.onWheel(100, 500, -120, 3.0).consume, "wheel: nothing to scroll is not consumed");
    g.publish(snap(true, 0, 2));
    check(!g.onWheel(432, 500, -120, 4.0).consume, "wheel: outside the zone is not consumed");
    check(!g.onWheel(100, 500, 120, 5.0).consume, "wheel: at the first group, scrolling back passes through");
    auto r = g.onWheel(431, 500, -120, 6.0);
    check(r.consume && r.post, "wheel: last pixel of the zone scrolls");
    r = g.onWheel(100, 500, -120, 7.0);
    check(r.consume && !r.post, "wheel: second step joins the message under way");
    check(!g.onWheel(100, 500, -120, 8.0).consume, "wheel: steps under way count, the third one passes through");
    const int n = g.wheelToApply();
    check(n == 2, "wheel: two steps arrive", fmt("n=%d", n));
    g.wheelApplied(n);
    g.publish(snap(true, 2, 2));
    check(!g.onWheel(100, 500, -120, 9.0).consume, "wheel: at the last group, scrolling on passes through");
    check(g.onWheel(100, 500, 120, 10.0).consume, "wheel: back is possible again");

    // High-resolution wheels.
    StripInputGate h;
    h.publish(snap(true, 0, 5));
    int consumed = 0, steps = 0;
    for (int i = 0; i < 12; ++i) consumed += h.onWheel(100, 500, -30, 20.0 + i).consume ? 1 : 0;
    steps = h.wheelToApply();
    check(consumed == 12 && steps == 3, "wheel: partial steps are consumed and add up", fmt("consumed=%d steps=%d", consumed, steps));
    StripInputGate k;
    k.publish(snap(true, 1, 5));
    k.onWheel(100, 500, -90, 30.0);
    k.onWheel(900, 500, -90, 31.0); // Outside: belongs to another window.
    k.onWheel(100, 500, -60, 32.0);
    check(k.wheelToApply() == 0, "wheel: a rest from before leaving the strip is dropped", fmt("steps=%d", k.wheelToApply()));
    StripInputGate d;
    d.publish(snap(true, 2, 5));
    d.onWheel(100, 500, -90, 40.0);
    d.onWheel(100, 500, 60, 41.0);
    check(d.wheelToApply() == 0, "wheel: changing direction drops the rest");
    StripInputGate big;
    big.publish(snap(true, 0, 2));
    big.onWheel(100, 500, -1200, 50.0);
    check(big.wheelToApply() == 2, "wheel: one big turn is limited to what is left", fmt("steps=%d", big.wheelToApply()));

    // The UI thread does not answer.
    StripInputGate b;
    b.publish(snap(true, 0, 50));
    check(b.onWheel(100, 500, -120, 1000.0).consume, "busy: first step is consumed");
    check(b.onWheel(100, 500, -120, 1200.0).consume, "busy: still within 250 ms");
    check(!b.onWheel(100, 500, -120, 1251.0).consume, "busy: after 250 ms the wheel passes through");
    const int late = b.wheelToApply();
    b.wheelApplied(late);
    b.publish(snap(true, late, 50));
    check(late == 2 && b.onWheel(100, 500, -120, 5000.0).consume, "busy: works again once the UI thread answers");
    double t = 5000.0;
    bool steady = true;
    for (int i = 0; i < 40; ++i) { // Continuous scrolling, always one step under way.
        t += 30.0;
        const int apply = b.wheelToApply();
        steady = b.onWheel(100, 500, (i % 2) ? 120 : -120, t).consume && steady;
        b.wheelApplied(apply);
        b.publish(snap(true, 25, 50));
    }
    check(steady, "busy: continuous scrolling is not mistaken for a busy UI thread");
    StripInputGate f;
    f.publish(snap(true, 0, 50));
    auto fr = f.onWheel(100, 500, -120, 1.0);
    f.wheelPostFailed();
    fr = f.onWheel(100, 500, -120, 2000.0);
    check(!fr.consume && fr.post, "busy: a lost message is posted again");
}

// Real two threads: the target must stay in range, and every consumed step must be applied.
void testConcurrency() {
    StripInputGate g;
    constexpr int kLimit = 7;
    g.publish(snap(true, 3, kLimit));
    std::atomic<bool> stop{ false };
    std::atomic<int> consumed{ 0 };
    std::atomic<bool> posted{ false };
    std::atomic<int> outOfZone{ 0 };
    std::thread input([&] {
        uint32_t seed = 12345;
        const double start = nowMs();
        for (int i = 0; i < 2'000'000; ++i) {
            seed = seed * 1664525u + 1013904223u;
            if (seed & 0x100) {
                if (g.onMove(static_cast<int>(seed % 600), static_cast<int>((seed >> 8) % 2160), nowMs())) posted = true;
            } else {
                const int delta = (seed & 0x200) ? 120 : -120;
                const bool inside = (seed & 0x400) != 0;
                const auto r = g.onWheel(inside ? 100 : 900, 500, delta, start); // Constant time: never "busy".
                if (r.consume && !inside) ++outOfZone;
                if (r.consume) consumed += delta > 0 ? -1 : 1;
                if (r.post) posted = true;
            }
        }
        stop = true;
    });
    int target = 3, applied = 0, rounds = 0;
    bool range = true, torn = false;
    const auto drain = [&] {
        const StripPointer p = g.takePointer(nowMs());
        torn = torn || p.x < 0 || p.x >= 600 || p.y < 0 || p.y >= 2160;
        const int n = g.wheelToApply();
        target += n;
        applied += n;
        range = range && target >= 0 && target <= kLimit;
        g.wheelApplied(n);
        g.publish(snap(true, std::clamp(target, 0, kLimit), kLimit));
        ++rounds;
    };
    while (!stop) {
        if (posted.exchange(false)) drain();
    }
    input.join();
    drain();
    check(range, "threads: scroll target never leaves its range", fmt("rounds=%d target=%d", rounds, target));
    check(applied == consumed.load(), "threads: consumed steps == applied steps", fmt("%d == %d", consumed.load(), applied));
    check(outOfZone == 0 && !torn && rounds > 100, "threads: no torn position, nothing consumed outside the zone", fmt("rounds=%d", rounds));
}

void pump(double ms) {
    const double end = nowMs() + ms;
    MSG m{};
    while (nowMs() < end) {
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 5, QS_ALLINPUT);
    }
}

MSLLHOOKSTRUCT at(int x, int y) {
    MSLLHOOKSTRUCT i{};
    i.pt = POINT{ x, y };
    return i;
}

void testOverlayBusy() {
    StripOverlay o;
    if (!o.start(core::StripControllerConfig{}, false)) {
        check(false, "overlay starts");
        return;
    }
    StripInputHook& hook = o.inputHookForTest();
    const int right = GetSystemMetrics(SM_CXSCREEN) - 10;

    // The pointer touches the edge, leaves it 30 ms later, and the UI thread is busy all the time.
    hook.onHook(WM_MOUSEMOVE, at(right, 500));
    pump(50);
    hook.onHook(WM_MOUSEMOVE, at(0, 500));
    pump(5);
    const bool waiting = o.controller().state() == StripAnimState::Hidden && o.controller().nextTimerDelayMs(nowMs()) >= 0.0;
    check(waiting, "busy UI: the edge trigger is waiting");
    std::atomic<int> calls{ 0 };
    std::atomic<double> worst{ 0.0 };
    std::thread input([&] {
        Sleep(30);
        for (int i = 0; i < 2000; ++i) {
            const double t0 = nowMs();
            hook.onHook(WM_MOUSEMOVE, at(right - i % 500, 500));
            worst = std::max(worst.load(), nowMs() - t0);
            ++calls;
        }
    });
    Sleep(400); // The busy UI thread.
    const int during = calls.load();
    input.join();
    check(during == 2000, "busy UI: 2000 callbacks finish while the UI thread is blocked", fmt("%d, worst %.3f ms", during, worst.load()));
    pump(300);
    check(o.controller().state() == StripAnimState::Hidden, "busy UI: a pointer that left the edge in time does not reveal the strip");

    // The same, but the pointer stays.
    hook.onHook(WM_MOUSEMOVE, at(0, 500));
    pump(5);
    Sleep(400);
    pump(60);
    check(o.controller().state() != StripAnimState::Hidden, "busy UI: a pointer that stays at the edge does reveal it");
    pump(900);
    check(o.controller().state() == StripAnimState::ShownFlat, "strip is shown");
    hook.onHook(WM_MOUSEMOVE, at(right, 500));
    pump(1500);
    check(o.controller().state() == StripAnimState::Hidden, "and hides after the pointer has left");
    hook.onHook(WM_MOUSEMOVE, at(right, 600)); // The first one after hiding is still told.
    pump(50);
    const uint64_t draws = o.drawCount();
    std::thread away([&] { for (int i = 0; i < 500; ++i) hook.onHook(WM_MOUSEMOVE, at(right - i, 600)); });
    away.join();
    MSG m{};
    const bool quiet = !PeekMessageW(&m, o.hwnd(), WM_APP, WM_APP + 0x3FF, PM_NOREMOVE);
    pump(200);
    check(quiet && o.drawCount() == draws, "hidden: moves elsewhere cause no message and no redraw");
    o.stop();
}

struct Counts {
    DWORD handles = 0, gdi = 0, user = 0, threads = 0;
};

Counts counts() {
    Counts c;
    GetProcessHandleCount(GetCurrentProcess(), &c.handles);
    c.gdi = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
    c.user = GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS);
    return c;
}

void testHookThread() {
    StripInputGate gate;
    gate.publish(snap(false));
    const HWND target = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 1, 1, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    for (int i = 0; i < 5; ++i) { // Warm-up.
        StripInputHook h;
        h.start(gate, target, WM_APP + 1, WM_APP + 2);
    }
    const Counts before = counts();
    int installed = 0, otherThread = 0;
    for (int i = 0; i < 100; ++i) {
        StripInputHook h;
        installed += h.start(gate, target, WM_APP + 1, WM_APP + 2) ? 1 : 0;
        otherThread += (h.threadId() != 0 && h.threadId() != GetCurrentThreadId()) ? 1 : 0;
        h.stop();
    }
    const Counts after = counts();
    check(installed == 100 && otherThread == 100, "hook: installed on its own thread, 100 times", fmt("%d/%d", installed, otherThread));
    check(after.handles <= before.handles && after.gdi <= before.gdi && after.user <= before.user, "hook: no handle growth in 100 cycles",
        fmt("handles %lu->%lu gdi %lu->%lu user %lu->%lu", before.handles, after.handles, before.gdi, after.gdi, before.user, after.user));

    StripInputHook h;
    h.start(gate, target, WM_APP + 1, WM_APP + 2);
    const int x = GetSystemMetrics(SM_CXSCREEN) / 2;
    h.onHook(WM_MOUSEMOVE, at(x, 300));
    double t = 1.0e6;
    check(h.checkAlive(POINT{ x, 300 }, t), "alive: position matches");
    t += 2100;
    h.checkAlive(POINT{ x + 50, 300 }, t);
    h.onHook(WM_MOUSEMOVE, at(x + 60, 300)); // It works, the first difference was just an event under way.
    t += 2100;
    h.checkAlive(POINT{ x + 90, 300 }, t);
    Sleep(100);
    check(h.reinstallCount() == 0, "alive: callbacks in between mean the hook works");
    // Windows drops the hook: no callbacks any more.
    const HHOOK old = h.hookHandle();
    UnhookWindowsHookEx(old);
    t += 100;
    h.checkAlive(POINT{ x + 120, 300 }, t);
    Sleep(100);
    check(h.reinstallCount() == 0, "alive: not checked more often than every 2 s");
    t += 2100;
    h.checkAlive(POINT{ x + 120, 300 }, t);
    for (int i = 0; i < 100 && h.reinstallCount() == 0; ++i) Sleep(10);
    check(h.reinstallCount() == 1 && h.installed() && h.hookHandle() != nullptr, "alive: a silent hook is installed again",
        fmt("reinstalls=%u", h.reinstallCount()));
    for (int i = 0; i < 6; ++i) {
        t += 2100;
        h.checkAlive(POINT{ x + 120, 300 }, t);
    }
    Sleep(100);
    check(h.reinstallCount() == 1, "alive: a resting pointer does not cause more of them", fmt("reinstalls=%u", h.reinstallCount()));
    h.onHook(WM_MOUSEMOVE, at(-40, 300)); // Pushed against the border: GetCursorPos says 0.
    for (int i = 0; i < 6; ++i) {
        t += 2100;
        h.checkAlive(POINT{ GetSystemMetrics(SM_XVIRTUALSCREEN), 300 }, t);
    }
    Sleep(100);
    check(h.reinstallCount() == 1, "alive: a pointer pushed against the border is no difference");
    h.stop();
    check(!h.installed() && !h.checkAlive(POINT{ 0, 0 }, t + 5000), "stop: no hook is left");
    DestroyWindow(target);
}

void testOverlayCycles() {
    const auto cycle = [] {
        StripOverlay o;
        const bool ok = o.start(core::StripControllerConfig{}, true) && o.inputHealthy() &&
            o.inputHook().threadId() != GetWindowThreadProcessId(o.hwnd(), nullptr);
        pump(20);
        o.stop();
        return ok;
    };
    int ok = 0;
    for (int i = 0; i < 10; ++i) ok += cycle() ? 1 : 0;
    const Counts before = counts();
    for (int i = 0; i < 20; ++i) ok += cycle() ? 1 : 0;
    const Counts after = counts();
    check(ok == 30, "overlay: 30 starts, the hook never on the window's thread", fmt("%d", ok));
    std::printf("       overlay handles after 10 and 30 cycles: %lu -> %lu, gdi %lu -> %lu, user %lu -> %lu (not judged)\n",
        before.handles, after.handles, before.gdi, after.gdi, before.user, after.user);
}

void testFramePacer() {
    constexpr UINT kAnimMsg = WM_APP + 53;
    constexpr UINT kDelayMsg = WM_APP + 54;
    const HWND target = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 1, 1, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    check(target != nullptr, "pacer: creates message-only target window");
    if (!target) return;

    auto drainMsgs = [&](UINT msgFilter, int* outCount = nullptr) {
        int cnt = 0;
        MSG m{};
        while (PeekMessageW(&m, target, msgFilter, msgFilter, PM_REMOVE)) {
            ++cnt;
        }
        if (outCount) *outCount = cnt;
    };

    // Warm-up 5 cycles
    for (int i = 0; i < 5; ++i) {
        StripFramePacer p;
        p.start(target, kAnimMsg, kDelayMsg);
        p.stop();
    }

    // 1. 100 start/stop cycles: separate thread and zero handle/GDI/USER leak.
    const Counts before = counts();
    int started = 0, otherThread = 0;
    for (int i = 0; i < 100; ++i) {
        StripFramePacer p;
        started += p.start(target, kAnimMsg, kDelayMsg) ? 1 : 0;
        otherThread += (p.threadId() != 0 && p.threadId() != GetCurrentThreadId()) ? 1 : 0;
        p.stop();
    }
    const Counts after = counts();
    check(started == 100 && otherThread == 100, "pacer: started on its own thread 100 times", fmt("%d/%d", started, otherThread));
    check(after.handles <= before.handles && after.gdi <= before.gdi && after.user <= before.user,
        "pacer: zero handle/GDI/USER growth in 100 start/stop cycles",
        fmt("handles %lu->%lu gdi %lu->%lu user %lu->%lu", before.handles, after.handles, before.gdi, after.gdi, before.user, after.user));

    // 2. Idle / hidden state: 0 wakeups, 0 messages while stopped or after animation stops.
    {
        StripFramePacer p;
        check(p.start(target, kAnimMsg, kDelayMsg), "pacer: starts for idle test");
        Sleep(200);
        int qAnim = 0, qDelay = 0;
        drainMsgs(kAnimMsg, &qAnim);
        drainMsgs(kDelayMsg, &qDelay);
        check(p.wakeCount() == 0 && qAnim == 0 && qDelay == 0,
            "pacer: 0 wakeups and 0 messages when idle at start",
            fmt("wakes=%llu anim=%d delay=%d", static_cast<unsigned long long>(p.wakeCount()), qAnim, qDelay));

        p.setAnimating(true);
        Sleep(60);
        p.setAnimating(false);
        Sleep(30); // let any in-flight flush finish cleanly
        drainMsgs(kAnimMsg);
        drainMsgs(kDelayMsg);
        p.acknowledgeAnimTick();
        const uint64_t baseWakes = p.wakeCount();
        Sleep(200);
        drainMsgs(kAnimMsg, &qAnim);
        drainMsgs(kDelayMsg, &qDelay);
        check(p.wakeCount() == baseWakes && qAnim == 0 && qDelay == 0,
            "pacer: 0 wakeups after setAnimating(false)",
            fmt("deltaWakes=%llu anim=%d delay=%d", static_cast<unsigned long long>(p.wakeCount() - baseWakes), qAnim, qDelay));

        // 3. Coalescing & non-blocking: pacer does not stall even if main thread never acknowledges.
        const uint64_t wakesBeforeCoalesce = p.wakeCount();
        p.setAnimating(true);
        Sleep(120);
        p.setAnimating(false);
        Sleep(25);
        int queuedAnim = 0;
        drainMsgs(kAnimMsg, &queuedAnim);
        const uint64_t wakesDuring = p.wakeCount() - wakesBeforeCoalesce;
        check(wakesDuring >= 3 && queuedAnim == 1,
            "pacer: coalesced post keeps queue size <= 1 without blocking pacer thread",
            fmt("wakes=%llu queued=%d", static_cast<unsigned long long>(wakesDuring), queuedAnim));
        p.acknowledgeAnimTick();

        // 4. High-res waitable delay timer accuracy (60 ms & 80 ms)
        auto measureDelay = [&](double targetMs) -> double {
            drainMsgs(kDelayMsg);
            p.acknowledgeDelayTick();
            const double t0 = nowMs();
            p.armDelay(targetMs);
            bool fired = false;
            double dt = 0.0;
            while (nowMs() - t0 < 300.0) {
                MSG m{};
                if (PeekMessageW(&m, target, kDelayMsg, kDelayMsg, PM_REMOVE)) {
                    dt = nowMs() - t0;
                    p.acknowledgeDelayTick();
                    fired = true;
                    break;
                }
                Sleep(1);
            }
            return fired ? dt : -1.0;
        };
        const double d60 = measureDelay(60.0);
        const double d80 = measureDelay(80.0);
        check(d60 >= 55.0 && d60 <= 78.0 && d80 >= 75.0 && d80 <= 98.0,
            "pacer: high-res delay timer meets 60ms & 80ms windows",
            fmt("d60=%.2fms d80=%.2fms", d60, d80));

        // 5. Mid-flight safe stop
        p.setAnimating(true);
        p.armDelay(80.0);
        const double s0 = nowMs();
        p.stop();
        const double stopMs = nowMs() - s0;
        check(!p.isRunning() && p.threadId() == 0 && stopMs < 250.0,
            "pacer: stops cleanly mid-animation without hang",
            fmt("stopMs=%.2fms", stopMs));
    }
    DestroyWindow(target);
}

} // namespace

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    testMoves();
    testWheel();
    testConcurrency();
    testHookThread();
    testFramePacer();
    testOverlayBusy();
    testOverlayCycles();
    std::printf("\nphase3 input tests PASS=%d FAIL=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
