// Phase 1 unit tests: layout / perspective math, StageModel (deterministic + randomized against an independent
// reference model), WindowMover pure logic. Nothing in this file touches a real window or a system setting.
// Journal / recovery tests live in unit_recovery.cpp (runRecoveryUnitTests).
// SD_UNIT_MODEL_ONLY builds the StageModel / layout part alone (no Win32-side product code needed).
#include "common/LayoutTokens.h"
#include "common/Types.h"
#include "core/SlotLayout.h"
#include "core/StageModel.h"
#ifndef SD_UNIT_MODEL_ONLY
#include "window/RescueService.h"
#include "window/WindowMover.h"
#endif

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

#ifndef SD_UNIT_MODEL_ONLY
int runRecoveryUnitTests(); // unit_recovery.cpp; returns the number of failures.
#endif

namespace {

long long g_pass = 0;
long long g_fail = 0;

void check(bool cond, const char* expr, const char* file, int line) {
    if (cond) {
        g_pass++;
    } else {
        g_fail++;
        printf("FAIL [%s:%d]: %s\n", file, line, expr);
    }
}

#define EXPECT_TRUE(x) check(static_cast<bool>(x), #x, __FILE__, __LINE__)
#define EXPECT_FALSE(x) check(!static_cast<bool>(x), "!(" #x ")", __FILE__, __LINE__)
#define EXPECT_EQ(a, b) check((a) == (b), #a " == " #b, __FILE__, __LINE__)
#define EXPECT_NEAR(a, b, eps) check(std::fabs(double(a) - double(b)) <= double(eps), #a " ~= " #b, __FILE__, __LINE__)

stagedeck::WindowItem makeWin(stagedeck::WindowId id, uint32_t pid = 100) {
    stagedeck::WindowItem w{};
    w.hwnd = id;
    w.pid = pid;
    w.className = L"TestWindow";
    w.processPath = L"C:\\Test\\app.exe";
    w.originalRect = { 200, 200, 1000, 800 };
    w.dpi = 144;
    return w;
}

void testSlotLayoutAndPerspective() {
    printf("--- Test 1: Section 3.1/3.2/3.4 Slot Layout & Section 4.2 Perspective ---\n");
    using namespace stagedeck;

    // Section 3.1: 3840x2160 @ 150% DPI, 7 visible cards
    const auto g7 = core::computeSlotGeometry(2160, 1.5f, 7);
    EXPECT_EQ(g7.visibleCount, 7);
    EXPECT_NEAR(g7.cardMaxH, 217.0f, 0.5f);
    EXPECT_NEAR(g7.cardMaxW, 347.0f, 0.5f);
    EXPECT_NEAR(g7.gap, 90.0f, 0.5f);
    EXPECT_NEAR(g7.pitch, 307.0f, 0.5f);
    EXPECT_NEAR(g7.listH, 2059.0f, 0.5f);
    EXPECT_NEAR(g7.top0, 50.5f, 0.5f);

    const float expectedTop[7] = { 50.5f, 357.5f, 664.5f, 971.5f, 1278.5f, 1585.5f, 1892.5f };
    const float expectedBot[7] = { 267.5f, 574.5f, 881.5f, 1188.5f, 1495.5f, 1802.5f, 2109.5f };
    for (int i = 0; i < 7; ++i) {
        const auto box = core::computeSlotBox(g7, i);
        EXPECT_NEAR(box.left, 36.0f, 0.5f);
        EXPECT_NEAR(box.top, expectedTop[i], 0.5f);
        EXPECT_NEAR(box.bottom, expectedBot[i], 0.5f);
    }

    // Fewer than 7 cards vertically centered
    const auto g3 = core::computeSlotGeometry(2160, 1.5f, 3);
    EXPECT_EQ(g3.visibleCount, 3);
    EXPECT_NEAR(g3.listH, 3.0f * 217.0f + 2.0f * 90.0f, 0.5f);
    EXPECT_NEAR(g3.top0, (2160.0f - g3.listH) * 0.5f, 0.5f);

    // Short screen reduces visible card count instead of compressing card height
    const auto gShort = core::computeSlotGeometry(1080, 1.5f, 7);
    EXPECT_EQ(gShort.visibleCount, 3); // 3*217 + 2*90 = 831 <= 1080; 4*217+3*90 = 1138 > 1080
    EXPECT_NEAR(gShort.cardMaxH, 217.0f, 0.5f);

    // Section 3.2 single card fitting (wide vs tall)
    const RectF slot0 = core::computeSlotBox(g7, 0);
    const RectF wideCard = core::fitSingleCardInSlot(slot0, 1920.0f, 1046.0f);
    EXPECT_NEAR(wideCard.left, 36.0f, 0.1f);
    EXPECT_NEAR(wideCard.bottom, 267.5f, 0.1f);
    EXPECT_NEAR(wideCard.width(), 347.0f, 0.5f);
    EXPECT_NEAR(wideCard.height(), 189.04f, 0.5f);

    const RectF tallCard = core::fitSingleCardInSlot(slot0, 429.0f, 1000.0f);
    EXPECT_NEAR(tallCard.left, 36.0f, 0.1f);
    EXPECT_NEAR(tallCard.bottom, 267.5f, 0.1f);
    EXPECT_NEAR(tallCard.height(), 217.0f, 0.5f);
    EXPECT_NEAR(tallCard.width(), 93.09f, 0.5f);

    // Section 3.4 layer scaling
    EXPECT_NEAR(core::groupLayerScale(0), 1.0f, 1e-4f);
    EXPECT_NEAR(core::groupLayerScale(1), 0.9f, 1e-4f);
    EXPECT_NEAR(core::groupLayerScale(2), 0.8f, 1e-4f);
    EXPECT_NEAR(core::groupLayerScale(3), 0.7f, 1e-4f);
    EXPECT_NEAR(core::groupLayerScale(4), 0.6f, 1e-4f);
    EXPECT_NEAR(core::groupLayerScale(5), 0.5f, 1e-4f);
    EXPECT_NEAR(core::groupLayerScale(8), 0.5f, 1e-4f); // clamped >= 0.5

    // Section 4.2 Perspective formula checkpoints
    const float theta = 36.0f * 3.14159265358979f / 180.0f;
    const float d = 2345.0f;
    const float axisX = 36.0f;
    const float midY = 1080.0f;

    const auto p347Top = layout::projectTiltPoint(347.0f, 50.5f, axisX, midY, theta, d);
    const auto p347Bot = layout::projectTiltPoint(347.0f, 267.5f, axisX, midY, theta, d);
    EXPECT_NEAR(p347Top.x, 294.5f, 0.5f);
    EXPECT_NEAR((p347Bot.y - p347Top.y) / 217.0f, 0.920f, 0.002f);

    const auto p303Top = layout::projectTiltPoint(303.0f, 50.5f, axisX, midY, theta, d);
    const auto p303Bot = layout::projectTiltPoint(303.0f, 267.5f, axisX, midY, theta, d);
    EXPECT_NEAR(p303Top.x, 264.0f, 0.6f);
    EXPECT_NEAR((p303Bot.y - p303Top.y) / 217.0f, 0.929f, 0.002f);

    const auto pSlot1TR = layout::projectTiltPoint(347.0f, 357.5f, axisX, midY, theta, d);
    EXPECT_NEAR(pSlot1TR.y, 415.5f, 0.6f);
}

void testStageModelDeterministic() {
    printf("--- Test 2: StageModel Launch, Swap, Refill, Merge, Split, Scroll, Disappear ---\n");
    using namespace stagedeck;
    core::StageModel m(7);
    std::string err;

    // Create 10 groups: g1 on stage, g2..g10 in strip (9 items in strip)
    auto g1 = *m.addWindowAsNewGroup(makeWin(101), true);
    std::vector<GroupId> stripIds;
    for (int i = 2; i <= 10; ++i) {
        stripIds.push_back(*m.addWindowAsNewGroup(makeWin(100 + i), false, false));
    }
    EXPECT_TRUE(m.checkInvariants(&err));
    EXPECT_EQ(*m.stage().groupId, g1);
    EXPECT_EQ(m.strip().orderedGroupIds.size(), 9u);
    EXPECT_EQ(m.maxScrollIndex(), 2);

    // 1. In-place swap: activate stripIds[3] while g1 is on stage
    EXPECT_TRUE(m.activateGroup(stripIds[3]));
    EXPECT_TRUE(m.checkInvariants(&err));
    EXPECT_EQ(*m.stage().groupId, stripIds[3]);
    EXPECT_EQ(m.strip().orderedGroupIds[3], g1); // exact slot swap!
    EXPECT_EQ(m.strip().orderedGroupIds[0], stripIds[0]);
    EXPECT_EQ(m.strip().orderedGroupIds[8], stripIds[8]);

    // 2. Scroll bounds & empty-stage refill from above when scrolled
    EXPECT_EQ(m.scrollBy(5), 2); // clamped to maxScroll=2
    EXPECT_EQ(m.scrollBy(-10), 0); // clamped to 0
    EXPECT_EQ(m.scrollBy(2), 2); // showing strip indices 2..8 (7 cards)
    EXPECT_TRUE(m.stowStageToStrip()); // stage empty, strip now has 10 items, maxScroll=3
    EXPECT_FALSE(m.stage().groupId.has_value());
    EXPECT_EQ(m.strip().orderedGroupIds[2], stripIds[3]); // returned into the current first visible slot
    m.setScrollIndex(3); // showing indices 3..9
    const GroupId clickedOnEmpty = m.strip().orderedGroupIds[5];
    EXPECT_TRUE(m.activateGroup(clickedOnEmpty));
    EXPECT_TRUE(m.checkInvariants(&err));
    EXPECT_EQ(*m.stage().groupId, clickedOnEmpty);
    EXPECT_EQ(m.strip().orderedGroupIds.size(), 9u);
    EXPECT_EQ(m.strip().scrollIndex, 2); // clamped down -> top scrolled-off item filled back in!
    EXPECT_EQ(m.visibleStripGroups().size(), 7u);

    // 3. Merge window from stage into a strip group, then verify multi-window z-order
    const GroupId targetGrp = m.strip().orderedGroupIds[1];
    const GroupId stageGrp = *m.stage().groupId;
    const WindowId stageWin = m.findGroup(stageGrp)->windows[0];
    EXPECT_TRUE(m.mergeWindowIntoGroup(stageWin, targetGrp));
    EXPECT_TRUE(m.checkInvariants(&err));
    EXPECT_FALSE(m.stage().groupId.has_value()); // stage became empty after last window merged out!
    const Group* merged = m.findGroup(targetGrp);
    EXPECT_EQ(merged->windows.size(), 2u);
    EXPECT_EQ(merged->windows.back(), stageWin);
    EXPECT_EQ(m.findWindow(stageWin)->zOrderInGroup, 1);

    // 4. Split window from multi-window group -> goes to Strip index 0 (slot 0)
    EXPECT_TRUE(m.splitWindowToNewStripTop(stageWin));
    EXPECT_TRUE(m.checkInvariants(&err));
    EXPECT_EQ(m.findGroup(targetGrp)->windows.size(), 1u);
    const GroupId newTopGrp = m.strip().orderedGroupIds[0];
    EXPECT_EQ(m.findGroup(newTopGrp)->windows.size(), 1u);
    EXPECT_EQ(m.findGroup(newTopGrp)->windows[0], stageWin);

    // 5. Window disappearance (on stage and in strip)
    EXPECT_TRUE(m.activateGroup(newTopGrp));
    EXPECT_TRUE(m.removeWindow(stageWin));
    EXPECT_TRUE(m.checkInvariants(&err));
    EXPECT_FALSE(m.stage().groupId.has_value());
    EXPECT_FALSE(m.hasWindow(stageWin));
}

// ---------------------------------------------------------------------------------------------------------------
// Section 7.1 #3, as seen in the recording (4.7 s unscrolled; 25.5 s and 62.9 s scrolled to the end): the cards below
// move up, and a card comes in from above only when there are not enough cards below to keep the strip full.
// ---------------------------------------------------------------------------------------------------------------
void testRefillDirectionOnEmptyStage() {
    printf("--- Test 2b: Section 7.1 #3 refill direction on an empty stage ---\n");
    using namespace stagedeck;
    for (const bool atEnd : { false, true }) {
        core::StageModel m(7);
        std::vector<GroupId> ids;
        for (WindowId i = 0; i < 12; ++i) ids.push_back(*m.addWindowAsNewGroup(makeWin(500 + i), false, false));
        EXPECT_EQ(m.maxScrollIndex(), 5);
        // addWindowAsNewGroup order is checked through the strip itself, so the test does not depend on insertion side.
        const std::vector<GroupId> order = m.strip().orderedGroupIds;
        const int scroll = atEnd ? 5 : 2;
        m.setScrollIndex(scroll);
        EXPECT_TRUE(m.activateGroup(order[static_cast<size_t>(scroll) + 2]));
        const auto vis = m.visibleStripGroups();
        EXPECT_EQ(vis.size(), 7u);
        if (atEnd) {
            EXPECT_EQ(m.strip().scrollIndex, 4);
            EXPECT_EQ(vis.front(), order[4]); // came in from above
        } else {
            EXPECT_EQ(m.strip().scrollIndex, 2);
            EXPECT_EQ(vis.front(), order[2]);
            EXPECT_EQ(vis.back(), order[9]); // came in from below
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
void testPhase4StageTransitions() {
    printf("--- Test 2c: Phase 4 exact slots, stow, disappearance and repeated activation ---\n");
    using namespace stagedeck;

    // Replacing a visible first/middle/last card must preserve every other slot, even when scrolled.
    for (const size_t clicked : { 2u, 5u, 8u }) {
        core::StageModel m(7);
        const GroupId outgoing = *m.addWindowAsNewGroup(makeWin(2000), true);
        std::vector<GroupId> ids;
        for (WindowId i = 1; i <= 11; ++i) ids.push_back(*m.addWindowAsNewGroup(makeWin(2000 + i), false, false));
        m.setScrollIndex(2);
        auto expected = ids;
        expected[clicked] = outgoing;
        EXPECT_TRUE(m.activateGroup(ids[clicked]));
        EXPECT_EQ(m.stage().groupId, std::optional<GroupId>{ids[clicked]});
        EXPECT_EQ(m.strip().orderedGroupIds, expected);
        EXPECT_EQ(m.strip().scrollIndex, 2);
        EXPECT_EQ(m.visibleStripGroups(), (std::vector<GroupId>(expected.begin() + 2, expected.begin() + 9)));
        EXPECT_TRUE(m.checkInvariants());
    }

    // Desktop-empty stow inserts at the current first visible slot without scrolling.
    // User-approved behavior changes the former reset-to-top expectation.
    for (const int start : { 0, 1, 2 }) {
        core::StageModel m(3);
        const GroupId outgoing = *m.addWindowAsNewGroup(makeWin(2100), true);
        std::vector<GroupId> ids;
        for (WindowId i = 1; i <= 5; ++i) ids.push_back(*m.addWindowAsNewGroup(makeWin(2100 + i), false, false));
        m.setScrollIndex(start);
        EXPECT_TRUE(m.stowStageToStrip());
        EXPECT_FALSE(m.stage().groupId.has_value());
        EXPECT_EQ(m.strip().scrollIndex, start);
        if (start == 0) {
            EXPECT_EQ(m.strip().orderedGroupIds, (std::vector<GroupId>{outgoing, ids[0], ids[1], ids[2], ids[3], ids[4]}));
            EXPECT_EQ(m.visibleStripGroups(), (std::vector<GroupId>{outgoing, ids[0], ids[1]}));
        } else if (start == 1) {
            EXPECT_EQ(m.strip().orderedGroupIds, (std::vector<GroupId>{ids[0], outgoing, ids[1], ids[2], ids[3], ids[4]}));
            EXPECT_EQ(m.visibleStripGroups(), (std::vector<GroupId>{outgoing, ids[1], ids[2]}));
        } else {
            EXPECT_EQ(m.strip().orderedGroupIds, (std::vector<GroupId>{ids[0], ids[1], outgoing, ids[2], ids[3], ids[4]}));
            EXPECT_EQ(m.visibleStripGroups(), (std::vector<GroupId>{outgoing, ids[2], ids[3]}));
        }
        EXPECT_FALSE(m.stowStageToStrip());
        EXPECT_EQ(m.strip().scrollIndex, start);
        EXPECT_TRUE(m.checkInvariants());
    }

    // Empty-stage refill retains the upper slots until lower cards run out. Literal indices are hand-derived.
    for (const int start : { 0, 2, 5 }) {
        core::StageModel m(7);
        std::vector<GroupId> ids;
        for (WindowId i = 0; i < 12; ++i) ids.push_back(*m.addWindowAsNewGroup(makeWin(2200 + i), false, false));
        m.setScrollIndex(start);
        EXPECT_TRUE(m.activateGroup(ids[static_cast<size_t>(start) + 2]));
        std::vector<GroupId> expected;
        if (start == 0) expected = {ids[0], ids[1], ids[3], ids[4], ids[5], ids[6], ids[7]};
        if (start == 2) expected = {ids[2], ids[3], ids[5], ids[6], ids[7], ids[8], ids[9]};
        if (start == 5) expected = {ids[4], ids[5], ids[6], ids[8], ids[9], ids[10], ids[11]};
        EXPECT_EQ(m.visibleStripGroups(), expected);
        EXPECT_EQ(m.strip().scrollIndex, start == 5 ? 4 : start);
        EXPECT_TRUE(m.checkInvariants());
    }
    {
        core::StageModel m(7);
        const GroupId a = *m.addWindowAsNewGroup(makeWin(2300), false, false);
        const GroupId b = *m.addWindowAsNewGroup(makeWin(2301), false, false);
        EXPECT_TRUE(m.activateGroup(a));
        EXPECT_EQ(m.visibleStripGroups(), (std::vector<GroupId>{b}));
        EXPECT_TRUE(m.checkInvariants());
    }

    // A transition commits ownership immediately. Closing either participant must remove only that identity.
    {
        core::StageModel m(3);
        const GroupId outgoing = *m.addWindowAsNewGroup(makeWin(2400), true);
        const GroupId incoming = *m.addWindowAsNewGroup(makeWin(2401), false, false);
        const GroupId third = *m.addWindowAsNewGroup(makeWin(2402), false, false);
        EXPECT_TRUE(m.mergeWindowIntoGroup(2402, incoming));
        EXPECT_TRUE(m.activateGroup(incoming));
        EXPECT_TRUE(m.removeWindow(2401));
        EXPECT_EQ(m.stage().groupId, std::optional<GroupId>{incoming});
        EXPECT_EQ(m.findGroup(incoming)->windows, (std::vector<WindowId>{2402}));
        EXPECT_EQ(m.findWindow(2402)->zOrderInGroup, 0);
        EXPECT_TRUE(m.findGroup(third) == nullptr);
        EXPECT_TRUE(m.removeWindow(2400));
        EXPECT_TRUE(m.strip().orderedGroupIds.empty());
        EXPECT_TRUE(m.findGroup(outgoing) == nullptr);
        EXPECT_FALSE(m.hasWindow(2400));
        EXPECT_FALSE(m.groupOfWindow(2400).has_value());
        EXPECT_TRUE(m.removeWindow(2402));
        EXPECT_FALSE(m.stage().groupId.has_value());
        EXPECT_EQ(m.windowCount(), 0u);
        EXPECT_EQ(m.groupCount(), 0u);
        EXPECT_FALSE(m.removeWindow(2401));
        EXPECT_FALSE(m.activateGroup(incoming));
        EXPECT_TRUE(m.checkInvariants());
    }

    // Ten click decisions have no model time dependency; animation continuity is verified in step 3.
    {
        core::StageModel m(3);
        const GroupId a = *m.addWindowAsNewGroup(makeWin(2500), true);
        const GroupId b = *m.addWindowAsNewGroup(makeWin(2501), false, false);
        const GroupId c = *m.addWindowAsNewGroup(makeWin(2502), false, false);
        const GroupId d = *m.addWindowAsNewGroup(makeWin(2503), false, false);
        const GroupId clicks[] = {b, a, c, d, b, a, d, c, b, d};
        for (const GroupId target : clicks) {
            EXPECT_TRUE(m.activateGroup(target));
            EXPECT_EQ(m.stage().groupId, std::optional<GroupId>{target});
            EXPECT_EQ(m.windowCount(), 4u);
            EXPECT_TRUE(m.checkInvariants());
        }
        EXPECT_EQ(m.strip().orderedGroupIds, (std::vector<GroupId>{a, c, b}));
        EXPECT_EQ(m.stage().groupId, std::optional<GroupId>{d});
    }
}

// Independent reference model: plain lists, no incremental bookkeeping. Written from sections 5.5, 7.1 and 8.3-8.7;
// shares no code with StageModel.
// ---------------------------------------------------------------------------------------------------------------
using stagedeck::GroupId;
using stagedeck::WindowId;

struct Snap {
    bool hasStage = false;
    GroupId stage = 0;
    std::vector<GroupId> strip;
    std::vector<std::pair<GroupId, std::vector<WindowId>>> groups; // sorted by group id, bottom -> top windows
    std::vector<std::pair<WindowId, GroupId>> winToGroup;          // sorted by window id
    std::vector<std::pair<WindowId, int>> zOrder;                  // sorted by window id
    std::vector<std::pair<WindowId, uint32_t>> meta;               // window id -> pid (stand-in for the metadata record)
    std::vector<GroupId> visible;
    int scroll = 0;
    int maxVisible = 0;
    int maxScroll = 0;
    bool hasHover = false;
    GroupId hover = 0;
    bool hasDrag = false;
    GroupId drag = 0;
};

struct RefGroup {
    GroupId id = 0;
    std::vector<WindowId> wins;
};

class RefModel {
public:
    std::optional<RefGroup> stage;
    std::vector<RefGroup> strip;
    std::map<WindowId, uint32_t> meta;
    int scroll = 0;
    int maxVisible = 7;
    std::optional<GroupId> hover;
    std::optional<GroupId> drag;

    int maxScroll() const { return std::max(0, static_cast<int>(strip.size()) - maxVisible); }
    void clampScroll() { scroll = std::min(std::max(scroll, 0), maxScroll()); }
    void dropHints() {
        auto inStrip = [&](GroupId g) {
            return std::any_of(strip.begin(), strip.end(), [&](const RefGroup& r) { return r.id == g; });
        };
        if (hover && !inStrip(*hover)) hover.reset();
        if (drag && !inStrip(*drag)) drag.reset();
    }
    bool hasWin(WindowId w) const { return meta.count(w) != 0; }
    RefGroup* groupOf(WindowId w) {
        if (stage && std::find(stage->wins.begin(), stage->wins.end(), w) != stage->wins.end()) return &*stage;
        for (auto& g : strip) {
            if (std::find(g.wins.begin(), g.wins.end(), w) != g.wins.end()) return &g;
        }
        return nullptr;
    }
    RefGroup* byId(GroupId id) {
        if (stage && stage->id == id) return &*stage;
        for (auto& g : strip) {
            if (g.id == id) return &g;
        }
        return nullptr;
    }
    int stripIndex(GroupId id) const {
        for (size_t i = 0; i < strip.size(); ++i) {
            if (strip[i].id == id) return static_cast<int>(i);
        }
        return -1;
    }
    void eraseIfEmpty(GroupId id) {
        if (stage && stage->id == id && stage->wins.empty()) {
            stage.reset();
        } else {
            for (size_t i = 0; i < strip.size(); ++i) {
                if (strip[i].id == id && strip[i].wins.empty()) {
                    strip.erase(strip.begin() + static_cast<ptrdiff_t>(i));
                    break;
                }
            }
        }
        clampScroll();
    }

    void add(WindowId w, uint32_t pid, GroupId gid, bool onStage, bool top) {
        meta[w] = pid;
        RefGroup g{ gid, { w } };
        if (onStage) {
            if (stage) strip.insert(strip.begin(), *stage);
            stage = g;
        } else if (top) {
            strip.insert(strip.begin(), g);
        } else {
            strip.push_back(g);
        }
        clampScroll();
    }
    bool activate(GroupId id) {
        if (stage && stage->id == id) return true;
        const int i = stripIndex(id);
        if (i < 0) return false;
        const RefGroup g = strip[static_cast<size_t>(i)];
        if (stage) {
            strip[static_cast<size_t>(i)] = *stage; // in-place swap, nothing else moves
        } else {
            strip.erase(strip.begin() + i);
            clampScroll(); // 7.1 #3: cards below move up; only when there are not enough of them does one come in from above
        }
        stage = g;
        return true;
    }
    bool stow() {
        if (!stage) return false;
        strip.insert(strip.begin() + scroll, *stage);
        stage.reset();
        return true;
    }
    static void raiseInGroup(RefGroup& g, WindowId w) {
        g.wins.erase(std::remove(g.wins.begin(), g.wins.end(), w), g.wins.end());
        g.wins.push_back(w);
    }
    bool merge(WindowId w, GroupId target) {
        if (!hasWin(w) || !byId(target)) return false;
        RefGroup* src = groupOf(w);
        if (src->id == target) {
            raiseInGroup(*src, w);
            return true;
        }
        const GroupId srcId = src->id;
        src->wins.erase(std::remove(src->wins.begin(), src->wins.end(), w), src->wins.end());
        byId(target)->wins.push_back(w); // new top layer (8.3)
        eraseIfEmpty(srcId);
        return true;
    }
    // newId: id the product assigned when a new group was created (unused for a lone strip card).
    bool split(WindowId w, GroupId newId) {
        if (!hasWin(w)) return false;
        RefGroup* src = groupOf(w);
        const GroupId srcId = src->id;
        if (!(stage && stage->id == srcId) && src->wins.size() == 1) {
            const int i = stripIndex(srcId);
            const RefGroup g = strip[static_cast<size_t>(i)];
            strip.erase(strip.begin() + i);
            strip.insert(strip.begin(), g); // 8.4: list top
            return true;
        }
        src->wins.erase(std::remove(src->wins.begin(), src->wins.end(), w), src->wins.end());
        eraseIfEmpty(srcId);
        strip.insert(strip.begin(), RefGroup{ newId, { w } });
        clampScroll();
        return true;
    }
    bool remove(WindowId w) {
        if (!hasWin(w)) return false;
        RefGroup* g = groupOf(w);
        const GroupId id = g->id;
        g->wins.erase(std::remove(g->wins.begin(), g->wins.end(), w), g->wins.end());
        meta.erase(w);
        eraseIfEmpty(id);
        return true;
    }
    bool focus(WindowId w) {
        if (!hasWin(w)) return false;
        RefGroup* g = groupOf(w);
        raiseInGroup(*g, w);
        return activate(g->id);
    }

    Snap snap() const {
        Snap s;
        s.maxVisible = maxVisible;
        s.maxScroll = maxScroll();
        s.scroll = scroll;
        if (stage) {
            s.hasStage = true;
            s.stage = stage->id;
            s.groups.push_back({ stage->id, stage->wins });
        }
        for (const auto& g : strip) {
            s.strip.push_back(g.id);
            s.groups.push_back({ g.id, g.wins });
        }
        std::sort(s.groups.begin(), s.groups.end());
        for (const auto& g : s.groups) {
            for (size_t i = 0; i < g.second.size(); ++i) {
                s.winToGroup.push_back({ g.second[i], g.first });
                s.zOrder.push_back({ g.second[i], static_cast<int>(i) });
            }
        }
        std::sort(s.winToGroup.begin(), s.winToGroup.end());
        std::sort(s.zOrder.begin(), s.zOrder.end());
        for (const auto& kv : meta) s.meta.push_back({ kv.first, kv.second });
        const int end = std::min(static_cast<int>(strip.size()), scroll + maxVisible);
        for (int i = scroll; i < end; ++i) s.visible.push_back(strip[static_cast<size_t>(i)].id);
        s.hasHover = hover.has_value();
        s.hover = hover.value_or(0);
        s.hasDrag = drag.has_value();
        s.drag = drag.value_or(0);
        return s;
    }
};

// Reads the product through its public query interface only.
Snap snapOfProduct(const stagedeck::core::StageModel& m) {
    Snap s;
    s.maxVisible = m.maxVisibleCards();
    s.maxScroll = m.maxScrollIndex();
    s.scroll = m.strip().scrollIndex;
    s.strip = m.strip().orderedGroupIds;
    s.visible = m.visibleStripGroups();
    if (m.stage().groupId) {
        s.hasStage = true;
        s.stage = *m.stage().groupId;
    }
    std::vector<GroupId> all = s.strip;
    if (s.hasStage) all.push_back(s.stage);
    for (GroupId g : all) {
        const stagedeck::Group* grp = m.findGroup(g);
        s.groups.push_back({ g, grp ? grp->windows : std::vector<WindowId>{} });
    }
    std::sort(s.groups.begin(), s.groups.end());
    for (WindowId w : m.allWindowIds()) {
        const auto g = m.groupOfWindow(w);
        s.winToGroup.push_back({ w, g.value_or(0) });
        const stagedeck::WindowItem* it = m.findWindow(w);
        s.zOrder.push_back({ w, it ? it->zOrderInGroup : -1 });
        s.meta.push_back({ w, it ? it->pid : 0 });
    }
    std::sort(s.winToGroup.begin(), s.winToGroup.end());
    std::sort(s.zOrder.begin(), s.zOrder.end());
    std::sort(s.meta.begin(), s.meta.end());
    s.hasHover = m.strip().hoverGroupId.has_value();
    s.hover = m.strip().hoverGroupId.value_or(0);
    s.hasDrag = m.strip().dragTarget.has_value();
    s.drag = m.strip().dragTarget.value_or(0);
    return s;
}

// The comparator under test in testComparatorMutations(). Returns the list of differing fields ("" = equal).
std::string diffSnap(const Snap& a, const Snap& b, long long* asserts) {
    std::string d;
    auto chk = [&](bool same, const char* what) {
        if (asserts) ++*asserts;
        if (!same) {
            if (!d.empty()) d += ", ";
            d += what;
        }
    };
    chk(a.hasStage == b.hasStage && a.stage == b.stage, "stage group");
    chk(a.strip == b.strip, "strip order");
    {
        std::set<WindowId> wa, wb;
        size_t ca = 0, cb = 0;
        for (const auto& g : a.groups) { wa.insert(g.second.begin(), g.second.end()); ca += g.second.size(); }
        for (const auto& g : b.groups) { wb.insert(g.second.begin(), g.second.end()); cb += g.second.size(); }
        chk(wa == wb, "window id set");
        chk(ca == cb, "total window count");
        chk(ca == wa.size() && cb == wb.size(), "window listed twice");
    }
    chk(a.groups == b.groups, "group membership / order inside group");
    chk(a.winToGroup == b.winToGroup, "window -> group lookup");
    chk(a.zOrder == b.zOrder, "zOrderInGroup");
    chk(a.meta == b.meta, "window metadata");
    chk(a.visible == b.visible, "visible cards");
    chk(a.scroll == b.scroll, "scrollIndex");
    chk(a.maxVisible == b.maxVisible, "maxVisibleCards");
    chk(a.maxScroll == b.maxScroll, "maxScrollIndex");
    chk(a.hasHover == b.hasHover && a.hover == b.hover, "hoverGroupId");
    chk(a.hasDrag == b.hasDrag && a.drag == b.drag, "dragTarget");
    return d;
}

// ---------------------------------------------------------------------------------------------------------------
// Mutation self-test: damaged states must be reported, an undamaged one must not be.
// ---------------------------------------------------------------------------------------------------------------
void testComparatorMutations() {
    printf("--- Test 3: comparator mutation self-test ---\n");
    using namespace stagedeck;
    core::StageModel m(3);
    RefModel r;
    r.maxVisible = 3;
    for (WindowId i = 0; i < 6; ++i) {
        const WindowId w = 900 + i;
        const uint32_t pid = static_cast<uint32_t>(10 + i);
        const bool onStage = (i == 0);
        const auto gid = m.addWindowAsNewGroup(makeWin(w, pid), onStage, false);
        r.add(w, pid, *gid, onStage, false);
    }
    // The strip now holds 5 single groups; merge two windows into one of them so a group of three exists.
    const GroupId tgt = m.strip().orderedGroupIds[0];
    EXPECT_TRUE(m.mergeWindowIntoGroup(904, tgt));
    EXPECT_TRUE(r.merge(904, tgt));
    EXPECT_TRUE(m.mergeWindowIntoGroup(905, tgt));
    EXPECT_TRUE(r.merge(905, tgt));
    long long cnt = 0;
    const Snap good = snapOfProduct(m);
    EXPECT_TRUE(diffSnap(good, r.snap(), &cnt).empty()); // positive control: equal states compare equal

    struct Mutation {
        const char* name;
        Snap state;
    };
    std::vector<Mutation> muts;
    auto add = [&](const char* n, auto&& fn) {
        Snap s = good;
        fn(s);
        muts.push_back({ n, s });
    };
    add("window lost from its group", [](Snap& s) {
        for (auto& g : s.groups) {
            if (g.second.size() > 1) { g.second.pop_back(); break; }
        }
    });
    add("window listed in two groups", [](Snap& s) { s.groups[0].second.push_back(s.groups[1].second[0]); });
    add("order inside group swapped", [](Snap& s) {
        for (auto& g : s.groups) {
            if (g.second.size() > 1) { std::swap(g.second[0], g.second[1]); break; }
        }
    });
    add("strip order swapped", [](Snap& s) { std::swap(s.strip[0], s.strip[1]); });
    add("scrollIndex off by one", [](Snap& s) { s.scroll += 1; });
    add("stage group also put in strip", [](Snap& s) { s.strip.push_back(s.stage); });
    add("stage lost", [](Snap& s) { s.hasStage = false; s.stage = 0; });
    add("zOrderInGroup wrong", [](Snap& s) { s.zOrder[0].second += 1; });
    add("window -> group lookup stale", [](Snap& s) { s.winToGroup[0].second += 100; });
    add("orphan group left behind", [](Snap& s) { s.groups.push_back({ 9999, {} }); });
    add("metadata lost", [](Snap& s) { s.meta[0].second = 0; });
    add("hover points at a vanished group", [](Snap& s) { s.hasHover = true; s.hover = 9999; });
    int detected = 0;
    for (const auto& mu : muts) {
        const std::string d = diffSnap(mu.state, r.snap(), &cnt);
        printf("  mutation '%s' -> %s\n", mu.name, d.empty() ? "NOT DETECTED" : d.c_str());
        EXPECT_TRUE(!d.empty());
        if (!d.empty()) ++detected;
    }
    EXPECT_TRUE(muts.size() >= 6 && detected == static_cast<int>(muts.size()));
    printf("  mutations detected: %d / %zu\n", detected, muts.size());
}

// ---------------------------------------------------------------------------------------------------------------
// Randomized test against the reference model.
// ---------------------------------------------------------------------------------------------------------------
enum Op {
    OpAddStageEmpty, OpAddStageReplace, OpAddStripTop, OpAddStripBottom, OpAddDuplicate, OpAddZeroId,
    OpActivateEmptyStage, OpActivateSwap, OpActivateCurrent, OpActivateRefillScrolled, OpStow, OpStowEmpty,
    OpMergeStripToStrip, OpMergeIntoStage, OpMergeStageLeavesRest, OpMergeEmptiesStage, OpMergeSameGroup,
    OpSplitStripMulti, OpSplitStageMulti, OpSplitStageSingle, OpSplitStripSingle,
    OpRemoveStrip, OpRemoveStageKeepsGroup, OpRemoveEmptiesStage, OpScrollBy, OpSetScroll, OpSetMaxVisible,
    OpFocusOnStage, OpFocusFromStrip, OpUpdateMeta, OpInvalidId, OpHoverDrag, OpClear, OpCount
};
const char* const kOpName[OpCount] = {
    "add to empty stage", "add to occupied stage", "add strip top", "add strip bottom", "add duplicate (rejected)",
    "add id 0 (rejected)",
    "activate, empty stage", "activate, in-place swap", "activate current stage group",
    "activate, empty stage and scroll > 0 (refill)", "stow stage", "stow with empty stage (rejected)",
    "merge strip -> strip", "merge into stage group", "merge out of stage, rest stays", "merge empties stage",
    "merge inside same group",
    "split strip multi", "split stage multi", "split stage single", "split strip single",
    "remove from strip", "remove from stage, rest stays", "remove empties stage", "scrollBy", "setScrollIndex",
    "setMaxVisibleCards",
    "focus on-stage window", "focus strip window", "updateWindowMetadata", "invalid id (rejected)", "hover / drag target",
    "clear"
};
const long long kOpMin[OpCount] = {
    300, 300, 500, 500, 500, 100,
    500, 1000, 300, 100, 500, 300,
    500, 300, 100, 100, 300,
    300, 100, 100, 500,
    500, 100, 100, 1000, 300, 300,
    300, 500, 1000, 1000, 1000, 8
};

struct FuzzStats {
    long long steps = 0;
    long long asserts = 0;
    long long invariantChecks = 0;
    long long ops[OpCount] = {};
};

bool runFuzzSeed(uint64_t seed, int targetSteps, FuzzStats& st) {
    using namespace stagedeck;
    core::StageModel m(7);
    RefModel r;
    std::mt19937_64 rng(seed);
    WindowId nextWin = 1000;
    std::vector<WindowId> dead;
    std::set<GroupId> usedGroupIds;

    auto pickWin = [&]() -> WindowId {
        auto it = r.meta.begin();
        std::advance(it, static_cast<ptrdiff_t>(rng() % r.meta.size()));
        return it->first;
    };
    auto pickAnyGroup = [&]() -> GroupId {
        std::vector<GroupId> g;
        for (const auto& x : r.strip) g.push_back(x.id);
        if (r.stage) g.push_back(r.stage->id);
        return g[static_cast<size_t>(rng() % g.size())];
    };
    auto fail = [&](const char* op, const std::string& what) {
        printf("FUZZ FAIL seed=%llu step=%lld op=%s: %s\n", static_cast<unsigned long long>(seed), st.steps, op, what.c_str());
        g_fail++;
        return false;
    };
    auto retMatch = [&](bool product, bool ref) {
        st.asserts++;
        return product == ref;
    };

    const long long iterationCap = static_cast<long long>(targetSteps) * 2; // iterations without a target are not steps
    for (long long iter = 0; iter < iterationCap && st.steps < targetSteps; ++iter) {
        const uint64_t roll = rng() % 1000;
        const char* opName = "?";
        bool ok = true;

        if (roll < 150) { // add
            const uint64_t k = rng() % 20;
            if (k == 0 && !r.meta.empty()) {
                opName = kOpName[OpAddDuplicate];
                st.ops[OpAddDuplicate]++;
                const WindowId w = pickWin();
                const bool onStage = rng() % 2 == 0;
                ok = retMatch(m.addWindowAsNewGroup(makeWin(w, 777), onStage, rng() % 2 == 0).has_value(), false);
            } else if (k == 1) {
                opName = kOpName[OpAddZeroId];
                st.ops[OpAddZeroId]++;
                ok = retMatch(m.addWindowAsNewGroup(makeWin(0), rng() % 2 == 0).has_value(), false);
            } else if (r.meta.size() < 40) {
                const WindowId w = nextWin++;
                const uint32_t pid = static_cast<uint32_t>(100 + rng() % 9);
                const bool toStage = (rng() % 4 == 0);
                const bool top = (rng() % 2 == 0);
                const Op op = toStage ? (r.stage ? OpAddStageReplace : OpAddStageEmpty)
                                      : (top ? OpAddStripTop : OpAddStripBottom);
                opName = kOpName[op];
                st.ops[op]++;
                const auto gid = m.addWindowAsNewGroup(makeWin(w, pid), toStage, top);
                ok = retMatch(gid.has_value(), true);
                if (ok) {
                    st.asserts++;
                    if (!usedGroupIds.insert(*gid).second) return fail(opName, "group id reused");
                    r.add(w, pid, *gid, toStage, top);
                }
            } else {
                opName = kOpName[OpScrollBy];
                st.ops[OpScrollBy]++;
                m.scrollBy(1);
                r.scroll += 1;
                r.clampScroll();
            }
        } else if (roll < 240) { // remove
            if (r.meta.empty()) continue;
            const WindowId w = pickWin();
            const RefGroup* g = r.groupOf(w);
            const bool onStage = r.stage && r.stage->id == g->id;
            const Op op = !onStage ? OpRemoveStrip : (g->wins.size() > 1 ? OpRemoveStageKeepsGroup : OpRemoveEmptiesStage);
            opName = kOpName[op];
            st.ops[op]++;
            dead.push_back(w);
            ok = retMatch(m.removeWindow(w), r.remove(w));
        } else if (roll < 400) { // activate
            if (r.strip.empty() && !r.stage) continue;
            GroupId g = 0;
            if (rng() % 10 == 0 && r.stage) {
                g = r.stage->id;
            } else if (!r.strip.empty()) {
                // Mostly a visible card, sometimes an off-screen one.
                if (rng() % 5 != 0) {
                    const int end = std::min(static_cast<int>(r.strip.size()), r.scroll + r.maxVisible);
                    g = r.strip[static_cast<size_t>(r.scroll + static_cast<int>(rng() % static_cast<uint64_t>(end - r.scroll)))].id;
                } else {
                    g = r.strip[static_cast<size_t>(rng() % r.strip.size())].id;
                }
            } else {
                continue;
            }
            const bool isCur = r.stage && r.stage->id == g;
            const Op op = isCur ? OpActivateCurrent : (r.stage ? OpActivateSwap : OpActivateEmptyStage);
            opName = kOpName[op];
            st.ops[op]++;
            if (op == OpActivateEmptyStage && r.scroll > 0) st.ops[OpActivateRefillScrolled]++;
            const bool pr = m.activateGroup(g);
            ok = retMatch(pr, r.activate(g));
        } else if (roll < 470) { // stow
            const Op op = r.stage ? OpStow : OpStowEmpty;
            opName = kOpName[op];
            st.ops[op]++;
            ok = retMatch(m.stowStageToStrip(), r.stow());
        } else if (roll < 590) { // merge
            if (r.meta.empty()) continue;
            const WindowId w = pickWin();
            GroupId target = pickAnyGroup();
            if (rng() % 8 == 0) target = r.groupOf(w)->id;
            else if (rng() % 4 == 0 && r.stage) target = r.stage->id;
            const RefGroup* src = r.groupOf(w);
            const bool srcStage = r.stage && r.stage->id == src->id;
            const bool tgtStage = r.stage && r.stage->id == target;
            Op op = OpMergeStripToStrip;
            if (src->id == target) op = OpMergeSameGroup;
            else if (tgtStage) op = OpMergeIntoStage;
            else if (srcStage) op = (src->wins.size() > 1) ? OpMergeStageLeavesRest : OpMergeEmptiesStage;
            opName = kOpName[op];
            st.ops[op]++;
            ok = retMatch(m.mergeWindowIntoGroup(w, target), r.merge(w, target));
        } else if (roll < 680) { // split
            if (r.meta.empty()) continue;
            const WindowId w = pickWin();
            const RefGroup* src = r.groupOf(w);
            const bool srcStage = r.stage && r.stage->id == src->id;
            const bool single = src->wins.size() == 1;
            const Op op = srcStage ? (single ? OpSplitStageSingle : OpSplitStageMulti)
                                   : (single ? OpSplitStripSingle : OpSplitStripMulti);
            opName = kOpName[op];
            st.ops[op]++;
            const bool pr = m.splitWindowToNewStripTop(w);
            GroupId newId = 0;
            if (op != OpSplitStripSingle) {
                newId = m.groupOfWindow(w).value_or(0);
                st.asserts++;
                if (newId == 0 || !usedGroupIds.insert(newId).second) return fail(opName, "split did not create a fresh group id");
            }
            ok = retMatch(pr, r.split(w, newId));
        } else if (roll < 760) { // scrollBy
            opName = kOpName[OpScrollBy];
            st.ops[OpScrollBy]++;
            const int d = static_cast<int>(rng() % 9) - 4;
            const int got = m.scrollBy(d);
            r.scroll += d;
            r.clampScroll();
            st.asserts++;
            if (got != r.scroll) return fail(opName, "scrollBy return value");
        } else if (roll < 785) {
            opName = kOpName[OpSetScroll];
            st.ops[OpSetScroll]++;
            const int v = static_cast<int>(rng() % 60) - 10;
            m.setScrollIndex(v);
            r.scroll = v;
            r.clampScroll();
        } else if (roll < 810) {
            opName = kOpName[OpSetMaxVisible];
            st.ops[OpSetMaxVisible]++;
            const int v = static_cast<int>(rng() % 13) - 1; // includes 0 and -1 (must act like 1)
            m.setMaxVisibleCards(v);
            r.maxVisible = std::max(1, v);
            r.clampScroll();
        } else if (roll < 870) { // focus
            if (r.meta.empty()) continue;
            const WindowId w = pickWin();
            const RefGroup* g = r.groupOf(w);
            const Op op = (r.stage && r.stage->id == g->id) ? OpFocusOnStage : OpFocusFromStrip;
            opName = kOpName[op];
            st.ops[op]++;
            const bool pr = m.focusWindow(w);
            ok = retMatch(pr, r.focus(w));
        } else if (roll < 920) { // metadata
            if (r.meta.empty()) continue;
            opName = kOpName[OpUpdateMeta];
            st.ops[OpUpdateMeta]++;
            const WindowId w = pickWin();
            WindowItem upd = makeWin(w, static_cast<uint32_t>(2000 + rng() % 500));
            upd.zOrderInGroup = 4242; // must be ignored: z-order belongs to the model
            ok = retMatch(m.updateWindowMetadata(upd), true);
            r.meta[w] = upd.pid;
        } else if (roll < 975) { // invalid ids
            opName = kOpName[OpInvalidId];
            st.ops[OpInvalidId]++;
            const WindowId badWin = (!dead.empty() && rng() % 2 == 0) ? dead[static_cast<size_t>(rng() % dead.size())]
                                                                      : (rng() | (1ull << 60));
            const GroupId badGroup = rng() | (1ull << 60);
            const WindowId liveWin = r.meta.empty() ? badWin : pickWin();
            bool got = false;
            switch (rng() % 8) {
            case 0: got = m.removeWindow(badWin); break;
            case 1: got = m.activateGroup(badGroup); break;
            case 2: got = m.focusWindow(badWin); break;
            case 3: got = m.mergeWindowIntoGroup(badWin, r.stage ? r.stage->id : badGroup); break;
            case 4: got = m.mergeWindowIntoGroup(liveWin, badGroup); break;
            case 5: got = m.splitWindowToNewStripTop(badWin); break;
            case 6: got = m.updateWindowMetadata(makeWin(badWin)); break;
            default: got = m.setHoverGroup(badGroup) || m.setDragTarget(badGroup); break;
            }
            ok = retMatch(got, false); // the state comparison below proves nothing moved
        } else if (roll < 998) { // hover / drag
            opName = kOpName[OpHoverDrag];
            st.ops[OpHoverDrag]++;
            const bool drag = (rng() % 2 == 0);
            std::optional<GroupId> v;
            if (rng() % 4 != 0 && !r.strip.empty()) v = r.strip[static_cast<size_t>(rng() % r.strip.size())].id;
            ok = retMatch(drag ? m.setDragTarget(v) : m.setHoverGroup(v), true);
            (drag ? r.drag : r.hover) = v;
        } else { // clear
            if (rng() % 10 != 0) continue;
            opName = kOpName[OpClear];
            st.ops[OpClear]++;
            m.clear();
            for (const auto& kv : r.meta) dead.push_back(kv.first);
            const int mv = r.maxVisible;
            r = RefModel{};
            r.maxVisible = mv;
        }
        st.steps++;
        r.dropHints();
        if (!ok) return fail(opName, "return value differs from the reference model");

        std::string err;
        st.invariantChecks++;
        if (!m.checkInvariants(&err)) return fail(opName, "checkInvariants: " + err);

        st.asserts += 2;
        if (m.windowCount() != r.meta.size()) return fail(opName, "windowCount");
        if (m.groupCount() != r.strip.size() + (r.stage ? 1u : 0u)) return fail(opName, "groupCount");

        const Snap p = snapOfProduct(m);
        std::string d = diffSnap(p, r.snap(), &st.asserts);
        if (!d.empty()) return fail(opName, "differs in: " + d);
    }
    return true;
}

void testStageModelRandomVsReference() {
    constexpr int kSeeds = 8;
    constexpr int kStepsPerSeed = 26000;
    printf("--- Test 4: StageModel randomized vs. independent reference model (%d seeds x %d steps) ---\n", kSeeds, kStepsPerSeed);
    const uint64_t seeds[kSeeds] = { 1ull, 20261122ull, 42ull, 987654321ull, 0xDEADBEEFull, 314159265ull, 1618033988ull, 0x5EEDC0DEull };
    FuzzStats total;
    for (int i = 0; i < kSeeds; ++i) {
        FuzzStats st;
        const bool ok = runFuzzSeed(seeds[i], kStepsPerSeed, st);
        printf("  seed=%llu steps=%lld asserts=%lld invariantChecks=%lld %s\n",
            static_cast<unsigned long long>(seeds[i]), st.steps, st.asserts, st.invariantChecks, ok ? "ok" : "FAILED");
        EXPECT_TRUE(ok);
        EXPECT_TRUE(st.steps >= 25000);
        total.steps += st.steps;
        total.asserts += st.asserts;
        total.invariantChecks += st.invariantChecks;
        for (int k = 0; k < OpCount; ++k) total.ops[k] += st.ops[k];
    }
    printf("  TOTAL steps (model operations): %lld\n", total.steps);
    printf("  TOTAL reference-model assertions: %lld; checkInvariants calls: %lld\n", total.asserts, total.invariantChecks);
    EXPECT_TRUE(total.steps >= 200000);
    EXPECT_TRUE(total.invariantChecks == total.steps);
    printf("  operation counts (minimum required):\n");
    for (int k = 0; k < OpCount; ++k) {
        printf("    %-50s %8lld (>= %lld)%s\n", kOpName[k], total.ops[k], kOpMin[k], total.ops[k] >= kOpMin[k] ? "" : "  <-- TOO FEW");
        EXPECT_TRUE(total.ops[k] >= kOpMin[k]);
    }
}

#ifndef SD_UNIT_MODEL_ONLY
void testWindowMoverPureLogic() {
    printf("--- Test 5: WindowMover Strategy Selection & Monitor Clamping Logic ---\n");
    using namespace stagedeck;

    WindowFlags normal{};
    EXPECT_EQ(win::WindowMover::selectHideMethod(normal), HideMethod::LayeredTransparent);

    WindowFlags lwa{}; lwa.hasLwa = true;
    EXPECT_EQ(win::WindowMover::selectHideMethod(lwa), HideMethod::LayeredTransparent);

    WindowFlags chrom{}; chrom.isChromium = true;
    EXPECT_EQ(win::WindowMover::selectHideMethod(chrom), HideMethod::LayeredTransparent);

    WindowFlags ulw{}; ulw.isUlw = true;
    EXPECT_EQ(win::WindowMover::selectHideMethod(ulw), HideMethod::OffscreenSharedThumb);

    WindowFlags elev{}; elev.elevated = true;
    EXPECT_EQ(win::WindowMover::selectHideMethod(elev), HideMethod::None);

    WindowFlags fs{}; fs.fullscreenGame = true;
    EXPECT_EQ(win::WindowMover::selectHideMethod(fs), HideMethod::None);

    // Clamp off-screen right/bottom and oversized window into 1920x1040 work area
    const RectPx wa{ 0, 0, 1920, 1040 };
    const RectPx offRight{ 3000, 1200, 3800, 1800 };
    const RectPx clamped1 = win::WindowMover::clampRectToWorkArea(offRight, wa);
    EXPECT_EQ(clamped1.left, 1120);
    EXPECT_EQ(clamped1.top, 440);
    EXPECT_EQ(clamped1.right, 1920);
    EXPECT_EQ(clamped1.bottom, 1040);

    const RectPx oversized{ -100, -50, 2400, 1500 };
    const RectPx clamped2 = win::WindowMover::clampRectToWorkArea(oversized, wa);
    EXPECT_EQ(clamped2.left, 0);
    EXPECT_EQ(clamped2.top, 0);
    EXPECT_EQ(clamped2.right, 1920);
    EXPECT_EQ(clamped2.bottom, 1040);
}

void testHotkeyAndObjectNames() {
    printf("--- Test 6: hotkey parsing & IPC object names ---\n");
    using namespace stagedeck;
    win::HotkeySpec hk{};
    EXPECT_TRUE(win::parseHotkeySpec(L"Ctrl+Alt+Shift+R", hk));
    EXPECT_EQ(hk.modifiers, static_cast<UINT>(MOD_CONTROL | MOD_ALT | MOD_SHIFT));
    EXPECT_EQ(hk.vk, static_cast<UINT>('R'));
    EXPECT_TRUE(win::formatHotkeySpec(hk) == L"Ctrl+Alt+Shift+R");
    EXPECT_FALSE(win::parseHotkeySpec(L"", hk));
    EXPECT_FALSE(win::parseHotkeySpec(L"R", hk)); // a bare key would swallow normal typing
    EXPECT_FALSE(win::parseHotkeySpec(L"Ctrl+Bogus", hk));
    // Stop events must differ for every main-process lifetime (pid and start time), otherwise a leftover event is reused.
    const auto n1 = win::buildProcessObjectName(L"WatchdogStop", L"t", 100, 5);
    const auto n2 = win::buildProcessObjectName(L"WatchdogStop", L"t", 100, 6);
    const auto n3 = win::buildProcessObjectName(L"WatchdogStop", L"t", 101, 5);
    EXPECT_TRUE(n1 != n2 && n1 != n3 && n2 != n3);
    EXPECT_TRUE(win::buildProcessObjectName(L"WatchdogStop", L"t", 100, 5) == n1);
}
#endif // SD_UNIT_MODEL_ONLY

} // namespace

int main() {
    const UINT oldCp = GetConsoleOutputCP();
    SetConsoleOutputCP(CP_UTF8);
    printf("============================================================\n");
    printf(" StageDeck Phase 1 Unit Tests\n");
    printf("============================================================\n");

    testSlotLayoutAndPerspective();
    testStageModelDeterministic();
    testRefillDirectionOnEmptyStage();
    testPhase4StageTransitions();
    testComparatorMutations();
    testStageModelRandomVsReference();
#ifndef SD_UNIT_MODEL_ONLY
    testWindowMoverPureLogic();
    testHotkeyAndObjectNames();
    const int recoveryFailures = runRecoveryUnitTests();
    g_fail += recoveryFailures;
    printf("  recovery unit tests: failures=%d\n", recoveryFailures);
#else
    printf("(SD_UNIT_MODEL_ONLY build: mover / hotkey / recovery tests skipped)\n");
#endif

    printf("\n============================================================\n");
    printf(" Unit Test Summary: PASS=%lld  FAIL=%lld\n", g_pass, g_fail);
    printf("============================================================\n");
    if (oldCp != 0) SetConsoleOutputCP(oldCp);
    return (g_fail == 0) ? 0 : 1;
}
