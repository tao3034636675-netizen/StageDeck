#pragma once

#include "common/Types.h"

#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace stagedeck::core {

// Pure C++20 window-group / stage / card-strip state machine.
// Deliberately has ZERO Win32 dependencies so all state transitions can be unit-tested & fuzz-tested deterministically.
class StageModel {
public:
    explicit StageModel(int maxVisibleCards = 7);

    void clear();

    void setMaxVisibleCards(int count);
    int maxVisibleCards() const noexcept { return maxVisibleCards_; }

    // Window lifecycle
    std::optional<GroupId> addWindowAsNewGroup(WindowItem item, bool putOnStage, bool insertAtStripTop = true);
    bool updateWindowMetadata(const WindowItem& updated);
    bool removeWindow(WindowId hwnd);

    // Stage / Strip transitions (Section 7.1, 7.5, 8.3, 8.4, 8.6)
    bool activateGroup(GroupId groupId);
    bool stowStageToStrip();
    bool focusWindow(WindowId hwnd);
    bool mergeWindowIntoGroup(WindowId hwnd, GroupId targetGroupId);
    bool splitWindowToNewStripTop(WindowId hwnd);
    bool splitWindowToNewStripAt(WindowId hwnd, int insertIndex);

    // Strip scrolling & hover / drag state (Section 5.1, 5.5)
    int maxScrollIndex() const noexcept;
    int scrollBy(int deltaSlots);
    void setScrollIndex(int index);
    std::vector<GroupId> visibleStripGroups() const;

    void setStripState(StripState s) noexcept { strip_.state = s; }
    bool setHoverGroup(std::optional<GroupId> groupId);
    bool setDragTarget(std::optional<GroupId> groupId);

    // Queries
    bool hasWindow(WindowId hwnd) const noexcept;
    const WindowItem* findWindow(WindowId hwnd) const noexcept;
    WindowItem* findWindowMutable(WindowId hwnd) noexcept;
    std::optional<GroupId> groupOfWindow(WindowId hwnd) const noexcept;
    const Group* findGroup(GroupId groupId) const noexcept;
    std::optional<int> stripIndexOfGroup(GroupId groupId) const noexcept;

    const Stage& stage() const noexcept { return stage_; }
    const Strip& strip() const noexcept { return strip_; }
    size_t windowCount() const noexcept { return windows_.size(); }
    size_t groupCount() const noexcept { return groups_.size(); }
    std::vector<WindowId> allWindowIds() const;

    // Exhaustive structural invariant check (used in tests and debug assertions).
    bool checkInvariants(std::string* outError = nullptr) const;

private:
    void clampScrollIndex() noexcept;
    void reindexGroupZOrder(Group& g) noexcept;
    void eraseGroupIfEmpty(GroupId gid);

    int maxVisibleCards_ = 7;
    GroupId nextGroupId_ = 1;
    uint64_t clock_ = 1;

    Stage stage_{};
    Strip strip_{};
    std::unordered_map<WindowId, WindowItem> windows_;
    std::unordered_map<GroupId, Group> groups_;
    std::unordered_map<WindowId, GroupId> windowToGroup_;
};

} // namespace stagedeck::core
