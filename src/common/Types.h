#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace stagedeck {

using WindowId = uint64_t;
using GroupId = uint64_t;

// Win32-free rect and placement types keep StageModel pure C++20 and unit-testable without windows.h.
struct RectPx {
    int32_t left = 0;
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;

    constexpr int32_t width() const noexcept { return right - left; }
    constexpr int32_t height() const noexcept { return bottom - top; }
    constexpr bool operator==(const RectPx&) const noexcept = default;
};

struct RectF {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;

    constexpr float width() const noexcept { return right - left; }
    constexpr float height() const noexcept { return bottom - top; }
    constexpr bool contains(float x, float y) const noexcept {
        return x >= left && x < right && y >= top && y < bottom;
    }
};

struct WindowPlacementSnapshot {
    uint32_t flags = 0;
    uint32_t showCmd = 1; // SW_SHOWNORMAL
    int32_t ptMinX = 0;
    int32_t ptMinY = 0;
    int32_t ptMaxX = 0;
    int32_t ptMaxY = 0;
    RectPx rcNormalPosition{};

    constexpr bool operator==(const WindowPlacementSnapshot&) const noexcept = default;
};

// Matches Section 2.2 plus SPIKE.md classification flags required by WindowMover.
struct WindowFlags {
    bool elevated = false;
    bool excluded = false;
    bool hungSuspected = false;
    bool fullscreenGame = false;
    bool topmost = false;

    // Technical strategy selection flags from SPIKE.md Section 2.
    bool isUlw = false;
    bool hasLwa = false;
    bool isChromium = false;
    bool isUwp = false;
    bool protectedContent = false;
};

enum class HideMethod : uint32_t {
    None = 0,
    LayeredTransparent = 1,   // WS_EX_LAYERED alpha=0 + WS_EX_TRANSPARENT (+ WGC)
    OffscreenSharedThumb = 2, // Move off virtual screen without SetLayeredWindowAttributes (required for ULW)
};

// Section 2.2 WindowItem (title stays strictly in-memory; never written to logs or journal).
struct WindowItem {
    WindowId hwnd = 0;
    uint32_t pid = 0;
    std::wstring processPath;
    std::wstring aumid;
    std::wstring title;     // Never serialized to logs or disk journals.
    std::wstring className;

    RectPx originalRect{};
    WindowPlacementSnapshot placement{};
    int32_t zOrderInGroup = 0;

    // Resource tokens populated by Stage 2+ Icon/Capture services.
    uint64_t icon = 0;
    uint64_t captureSource = 0;
    uint64_t lastGoodFrame = 0;

    WindowFlags flags{};

    // Additional runtime metadata needed for tracking & DPI scaling.
    WindowId ownerHwnd = 0;
    uint32_t dpi = 96;
};

struct Group {
    GroupId id = 0;
    std::vector<WindowId> windows; // Ordered bottom -> top.
    uint64_t lastActiveTime = 0;
};

struct Stage {
    std::optional<GroupId> groupId;
};

enum class StripState : uint8_t {
    Hidden = 0,
    SlidingIn,
    ShownFlat,
    Tilting,
    ShownTilted,
    SlidingOut,
    DragShown,
};

struct Strip {
    std::vector<GroupId> orderedGroupIds;
    int scrollIndex = 0;
    StripState state = StripState::Hidden;
    std::optional<GroupId> hoverGroupId;
    std::optional<GroupId> dragTarget;
};

struct CardVisual {
    int slot = 0;
    RectF rect{};
    float hoverScale = 1.0f;
    float tilt = 0.0f;
    float slideX = 0.0f;
    float opacity = 1.0f;
    int z = 0;
};

} // namespace stagedeck
