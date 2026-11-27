#include "core/StageModel.h"

#include <algorithm>
#include <sstream>
#include <unordered_set>

namespace stagedeck::core {

StageModel::StageModel(int maxVisibleCards)
    : maxVisibleCards_(std::max(1, maxVisibleCards)) {}

void StageModel::clear() {
    stage_.groupId.reset();
    strip_.orderedGroupIds.clear();
    strip_.scrollIndex = 0;
    strip_.state = StripState::Hidden;
    strip_.hoverGroupId.reset();
    strip_.dragTarget.reset();
    windows_.clear();
    groups_.clear();
    windowToGroup_.clear();
}

void StageModel::setMaxVisibleCards(int count) {
    maxVisibleCards_ = std::max(1, count);
    clampScrollIndex();
}

int StageModel::maxScrollIndex() const noexcept {
    const int n = static_cast<int>(strip_.orderedGroupIds.size());
    return std::max(0, n - maxVisibleCards_);
}

void StageModel::clampScrollIndex() noexcept {
    strip_.scrollIndex = std::clamp(strip_.scrollIndex, 0, maxScrollIndex());
}

void StageModel::reindexGroupZOrder(Group& g) noexcept {
    for (size_t i = 0; i < g.windows.size(); ++i) {
        auto it = windows_.find(g.windows[i]);
        if (it != windows_.end()) {
            it->second.zOrderInGroup = static_cast<int32_t>(i);
        }
    }
}

void StageModel::eraseGroupIfEmpty(GroupId gid) {
    auto git = groups_.find(gid);
    if (git == groups_.end() || !git->second.windows.empty()) return;

    groups_.erase(git);
    if (stage_.groupId == gid) {
        stage_.groupId.reset();
    } else {
        auto& ord = strip_.orderedGroupIds;
        ord.erase(std::remove(ord.begin(), ord.end(), gid), ord.end());
    }
    if (strip_.hoverGroupId == gid) strip_.hoverGroupId.reset();
    if (strip_.dragTarget == gid) strip_.dragTarget.reset();
    clampScrollIndex();
}

std::optional<GroupId> StageModel::addWindowAsNewGroup(WindowItem item, bool putOnStage, bool insertAtStripTop) {
    if (item.hwnd == 0 || windows_.find(item.hwnd) != windows_.end()) {
        return std::nullopt;
    }

    const GroupId gid = nextGroupId_++;
    item.zOrderInGroup = 0;

    Group grp{};
    grp.id = gid;
    grp.windows.push_back(item.hwnd);
    grp.lastActiveTime = ++clock_;

    windows_.emplace(item.hwnd, std::move(item));
    windowToGroup_.emplace(grp.windows[0], gid);
    groups_.emplace(gid, std::move(grp));

    if (putOnStage) {
        if (stage_.groupId.has_value()) {
            strip_.orderedGroupIds.insert(strip_.orderedGroupIds.begin(), *stage_.groupId);
        }
        stage_.groupId = gid;
    } else {
        if (insertAtStripTop) {
            strip_.orderedGroupIds.insert(strip_.orderedGroupIds.begin(), gid);
        } else {
            strip_.orderedGroupIds.push_back(gid);
        }
    }
    clampScrollIndex();
    return gid;
}

bool StageModel::updateWindowMetadata(const WindowItem& updated) {
    auto it = windows_.find(updated.hwnd);
    if (it == windows_.end()) return false;
    const int32_t keepZ = it->second.zOrderInGroup;
    it->second = updated;
    it->second.zOrderInGroup = keepZ;
    return true;
}

bool StageModel::removeWindow(WindowId hwnd) {
    auto mapIt = windowToGroup_.find(hwnd);
    if (mapIt == windowToGroup_.end()) return false;

    const GroupId gid = mapIt->second;
    windowToGroup_.erase(mapIt);
    windows_.erase(hwnd);

    auto git = groups_.find(gid);
    if (git != groups_.end()) {
        auto& wvec = git->second.windows;
        wvec.erase(std::remove(wvec.begin(), wvec.end(), hwnd), wvec.end());
        reindexGroupZOrder(git->second);
        eraseGroupIfEmpty(gid);
    }
    return true;
}

bool StageModel::activateGroup(GroupId groupId) {
    auto git = groups_.find(groupId);
    if (git == groups_.end()) return false;

    if (stage_.groupId == groupId) {
        git->second.lastActiveTime = ++clock_;
        return true;
    }

    auto& ord = strip_.orderedGroupIds;
    auto stripIt = std::find(ord.begin(), ord.end(), groupId);
    if (stripIt == ord.end()) return false;

    if (stage_.groupId.has_value()) {
        // Section 7.1 #2: In-place swap with the outgoing stage group so other cards do not move.
        const GroupId prevStage = *stage_.groupId;
        *stripIt = prevStage;
    } else {
        // Section 7.1 #3: Empty stage removes the slot and clamps scroll so scrolled-above cards refill if present.
        ord.erase(stripIt);
        clampScrollIndex();
    }

    stage_.groupId = groupId;
    git->second.lastActiveTime = ++clock_;
    if (strip_.hoverGroupId == groupId) strip_.hoverGroupId.reset();
    if (strip_.dragTarget == groupId) strip_.dragTarget.reset();
    return true;
}

bool StageModel::stowStageToStrip() {
    if (!stage_.groupId.has_value()) return false;
    const GroupId prev = *stage_.groupId;
    stage_.groupId.reset();
    // Section 7.5: insert at the current first visible slot and preserve the scroll position.
    strip_.orderedGroupIds.insert(strip_.orderedGroupIds.begin() + strip_.scrollIndex, prev);
    return true;
}

bool StageModel::focusWindow(WindowId hwnd) {
    auto mapIt = windowToGroup_.find(hwnd);
    if (mapIt == windowToGroup_.end()) return false;

    const GroupId gid = mapIt->second;
    auto git = groups_.find(gid);
    if (git == groups_.end()) return false;

    auto& wvec = git->second.windows;
    auto wit = std::find(wvec.begin(), wvec.end(), hwnd);
    if (wit != wvec.end() && (wit + 1) != wvec.end()) {
        std::rotate(wit, wit + 1, wvec.end());
        reindexGroupZOrder(git->second);
    }

    if (stage_.groupId != gid) {
        return activateGroup(gid);
    }
    git->second.lastActiveTime = ++clock_;
    return true;
}

bool StageModel::mergeWindowIntoGroup(WindowId hwnd, GroupId targetGroupId) {
    auto mapIt = windowToGroup_.find(hwnd);
    auto tgtIt = groups_.find(targetGroupId);
    if (mapIt == windowToGroup_.end() || tgtIt == groups_.end()) return false;

    const GroupId srcGid = mapIt->second;
    if (srcGid == targetGroupId) {
        auto& wvec = tgtIt->second.windows;
        auto wit = std::find(wvec.begin(), wvec.end(), hwnd);
        if (wit != wvec.end() && (wit + 1) != wvec.end()) {
            std::rotate(wit, wit + 1, wvec.end());
            reindexGroupZOrder(tgtIt->second);
        }
        tgtIt->second.lastActiveTime = ++clock_;
        return true;
    }

    auto srcIt = groups_.find(srcGid);
    if (srcIt == groups_.end()) return false;

    auto& srcVec = srcIt->second.windows;
    srcVec.erase(std::remove(srcVec.begin(), srcVec.end(), hwnd), srcVec.end());
    reindexGroupZOrder(srcIt->second);

    tgtIt->second.windows.push_back(hwnd);
    windowToGroup_[hwnd] = targetGroupId;
    reindexGroupZOrder(tgtIt->second);
    tgtIt->second.lastActiveTime = ++clock_;

    eraseGroupIfEmpty(srcGid);
    return true;
}

bool StageModel::splitWindowToNewStripTop(WindowId hwnd) {
    return splitWindowToNewStripAt(hwnd, 0);
}

bool StageModel::splitWindowToNewStripAt(WindowId hwnd, int insertIndex) {
    auto mapIt = windowToGroup_.find(hwnd);
    if (mapIt == windowToGroup_.end()) return false;

    const GroupId srcGid = mapIt->second;
    auto srcIt = groups_.find(srcGid);
    if (srcIt == groups_.end()) return false;

    if (stage_.groupId != srcGid && srcIt->second.windows.size() == 1) {
        auto& ord = strip_.orderedGroupIds;
        auto it = std::find(ord.begin(), ord.end(), srcGid);
        if (it != ord.end()) {
            const int oldIdx = static_cast<int>(it - ord.begin());
            const GroupId gid = *it;
            ord.erase(it);
            const int adjusted = (insertIndex > oldIdx) ? (insertIndex - 1) : insertIndex;
            const size_t pos = static_cast<size_t>(std::clamp(adjusted, 0, static_cast<int>(ord.size())));
            ord.insert(ord.begin() + static_cast<ptrdiff_t>(pos), gid);
        }
        srcIt->second.lastActiveTime = ++clock_;
        return true;
    }

    auto& srcVec = srcIt->second.windows;
    srcVec.erase(std::remove(srcVec.begin(), srcVec.end(), hwnd), srcVec.end());
    reindexGroupZOrder(srcIt->second);
    eraseGroupIfEmpty(srcGid);

    const GroupId newGid = nextGroupId_++;
    Group grp{};
    grp.id = newGid;
    grp.windows.push_back(hwnd);
    grp.lastActiveTime = ++clock_;

    groups_.emplace(newGid, std::move(grp));
    windowToGroup_[hwnd] = newGid;
    windows_[hwnd].zOrderInGroup = 0;

    const size_t pos = static_cast<size_t>(std::clamp(insertIndex, 0, static_cast<int>(strip_.orderedGroupIds.size())));
    strip_.orderedGroupIds.insert(strip_.orderedGroupIds.begin() + static_cast<ptrdiff_t>(pos), newGid);
    clampScrollIndex();
    return true;
}

int StageModel::scrollBy(int deltaSlots) {
    setScrollIndex(strip_.scrollIndex + deltaSlots);
    return strip_.scrollIndex;
}

void StageModel::setScrollIndex(int index) {
    strip_.scrollIndex = std::clamp(index, 0, maxScrollIndex());
}

std::vector<GroupId> StageModel::visibleStripGroups() const {
    std::vector<GroupId> out;
    const int n = static_cast<int>(strip_.orderedGroupIds.size());
    const int start = std::clamp(strip_.scrollIndex, 0, n);
    const int end = std::min(n, start + maxVisibleCards_);
    out.reserve(static_cast<size_t>(std::max(0, end - start)));
    for (int i = start; i < end; ++i) {
        out.push_back(strip_.orderedGroupIds[static_cast<size_t>(i)]);
    }
    return out;
}

bool StageModel::setHoverGroup(std::optional<GroupId> groupId) {
    if (!groupId.has_value()) {
        strip_.hoverGroupId.reset();
        return true;
    }
    if (!stripIndexOfGroup(*groupId).has_value()) return false;
    strip_.hoverGroupId = groupId;
    return true;
}

bool StageModel::setDragTarget(std::optional<GroupId> groupId) {
    if (!groupId.has_value()) {
        strip_.dragTarget.reset();
        return true;
    }
    if (!stripIndexOfGroup(*groupId).has_value()) return false;
    strip_.dragTarget = groupId;
    return true;
}

bool StageModel::hasWindow(WindowId hwnd) const noexcept {
    return windows_.find(hwnd) != windows_.end();
}

const WindowItem* StageModel::findWindow(WindowId hwnd) const noexcept {
    auto it = windows_.find(hwnd);
    return (it != windows_.end()) ? &it->second : nullptr;
}

WindowItem* StageModel::findWindowMutable(WindowId hwnd) noexcept {
    auto it = windows_.find(hwnd);
    return (it != windows_.end()) ? &it->second : nullptr;
}

std::optional<GroupId> StageModel::groupOfWindow(WindowId hwnd) const noexcept {
    auto it = windowToGroup_.find(hwnd);
    if (it == windowToGroup_.end()) return std::nullopt;
    return it->second;
}

const Group* StageModel::findGroup(GroupId groupId) const noexcept {
    auto it = groups_.find(groupId);
    return (it != groups_.end()) ? &it->second : nullptr;
}

std::optional<int> StageModel::stripIndexOfGroup(GroupId groupId) const noexcept {
    const auto& ord = strip_.orderedGroupIds;
    auto it = std::find(ord.begin(), ord.end(), groupId);
    if (it == ord.end()) return std::nullopt;
    return static_cast<int>(it - ord.begin());
}

std::vector<WindowId> StageModel::allWindowIds() const {
    std::vector<WindowId> ids;
    ids.reserve(windows_.size());
    for (const auto& kv : windows_) {
        ids.push_back(kv.first);
    }
    return ids;
}

bool StageModel::checkInvariants(std::string* outError) const {
    auto fail = [&](const std::string& msg) {
        if (outError) *outError = msg;
        return false;
    };

    if (windows_.size() != windowToGroup_.size()) {
        return fail("windows_ and windowToGroup_ size mismatch");
    }

    std::unordered_set<GroupId> seenStripGroups;
    for (GroupId gid : strip_.orderedGroupIds) {
        if (!seenStripGroups.insert(gid).second) {
            return fail("Duplicate groupId in strip_.orderedGroupIds");
        }
        if (groups_.find(gid) == groups_.end()) {
            return fail("Strip references nonexistent group");
        }
    }

    if (stage_.groupId.has_value()) {
        if (groups_.find(*stage_.groupId) == groups_.end()) {
            return fail("Stage references nonexistent group");
        }
        if (seenStripGroups.find(*stage_.groupId) != seenStripGroups.end()) {
            return fail("Stage group also appears in strip");
        }
    }

    const size_t expectedGroups = seenStripGroups.size() + (stage_.groupId.has_value() ? 1u : 0u);
    if (groups_.size() != expectedGroups) {
        return fail("Orphan group detected in groups_");
    }

    std::unordered_set<WindowId> seenWindows;
    for (const auto& [gid, grp] : groups_) {
        if (grp.id != gid) {
            return fail("Group::id mismatch");
        }
        if (grp.windows.empty()) {
            return fail("Empty group left in groups_");
        }
        for (size_t i = 0; i < grp.windows.size(); ++i) {
            const WindowId wid = grp.windows[i];
            if (!seenWindows.insert(wid).second) {
                return fail("Window appears in multiple groups or multiple times in one group");
            }
            auto wit = windows_.find(wid);
            if (wit == windows_.end()) {
                return fail("Group references missing WindowItem");
            }
            if (wit->second.zOrderInGroup != static_cast<int32_t>(i)) {
                return fail("zOrderInGroup mismatch");
            }
            auto mapIt = windowToGroup_.find(wid);
            if (mapIt == windowToGroup_.end() || mapIt->second != gid) {
                return fail("windowToGroup_ mapping mismatch");
            }
        }
    }

    if (seenWindows.size() != windows_.size()) {
        return fail("Orphan window in windows_");
    }

    if (strip_.scrollIndex < 0 || strip_.scrollIndex > maxScrollIndex()) {
        return fail("strip_.scrollIndex out of valid bounds");
    }
    if (strip_.hoverGroupId.has_value() && seenStripGroups.find(*strip_.hoverGroupId) == seenStripGroups.end()) {
        return fail("hoverGroupId points outside strip");
    }
    if (strip_.dragTarget.has_value() && seenStripGroups.find(*strip_.dragTarget) == seenStripGroups.end()) {
        return fail("dragTarget points outside strip");
    }
    return true;
}

} // namespace stagedeck::core
