#pragma once

#include <windows.h>

#include <atomic>

namespace stagedeck::anim_activity {

// Process-wide "an animation frame was just rendered" marker, so periodic background work on the shared UI
// thread (top bar polling, wallpaper sampling) can step aside instead of stealing frames from live motion.
inline std::atomic<ULONGLONG>& lastFrameTick() noexcept {
    static std::atomic<ULONGLONG> t{ 0 };
    return t;
}

inline void markFrame() noexcept { lastFrameTick().store(GetTickCount64(), std::memory_order_relaxed); }

inline bool busyWithin(ULONGLONG windowMs) noexcept {
    const ULONGLONG last = lastFrameTick().load(std::memory_order_relaxed);
    return last != 0 && GetTickCount64() - last < windowMs;
}

} // namespace stagedeck::anim_activity
