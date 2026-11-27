#include "common/LayoutTokens.h"
#include "common/MotionTokens.h"
#include "core/Animator.h"
#include "core/CardLayout.h"
#include "core/StripController.h"
#include "phase3_pixels.h"
#include "visual/StripRenderer.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <vector>

namespace {

using namespace stagedeck;
using namespace stagedeck::core;
using namespace stagedeck::visual;

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char* label, const std::string& detail = {}) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("FAIL: %s %s\n", label, detail.c_str());
    }
}

double findProgressTimeMs(const motion::MotionSpec& spec, float targetP) {
    double lo = 0.0, hi = static_cast<double>(spec.durationMs);
    for (int i = 0; i < 40; ++i) {
        const double mid = 0.5 * (lo + hi);
        const float p = spec.sample(static_cast<float>(mid / static_cast<double>(spec.durationMs)));
        if (p < targetP) lo = mid;
        else hi = mid;
    }
    return 0.5 * (lo + hi);
}

void testMotionCurvesAndFrameRateIndependence() {
    const auto& m = motion::kDefaultMotion;

    // Section 5.2 Table checkpoints for slideIn (640 ms, cubic-bezier(0.41, 0.53, 0.01, 0.96)):
    // Must be within <= 1 frame (16.7 ms) at every checkpoint per Section 13!
    struct Checkpoint { float p; double expectedMs; };
    const Checkpoint slideInTable[] = {
        { 0.10f, 44.0 }, { 0.25f, 93.0 }, { 0.50f, 144.0 },
        { 0.75f, 202.0 }, { 0.90f, 308.0 }, { 0.95f, 394.0 }, { 0.99f, 544.0 }
    };
    for (const auto& cp : slideInTable) {
        const double tMs = findProgressTimeMs(m.slideIn, cp.p);
        const double err = std::fabs(tMs - cp.expectedMs);
        char msg[96]{};
        std::snprintf(msg, sizeof(msg), "(p=%.2f actual=%.1fms expected=%.1fms err=%.1fms)", cp.p, tMs, cp.expectedMs, err);
        check(err <= 16.7, "Section 5.2 slideIn checkpoint <= 1 frame", msg);
    }

    // Section 5.3 slideOut accelerating power curve p = t^1.5 (183 ms).
    check(std::fabs(m.slideOut.sample(0.5f) - std::pow(0.5f, 1.5f)) < 1e-4f, "slideOut p=t^1.5 at t=0.5");
    check(m.slideOut.sample(0.5f) < 0.5f, "slideOut is strictly accelerating");

    // Section 6 hover ease-in-out symmetric at midpoint (105 ms).
    check(std::fabs(m.hover.sample(0.5f) - 0.5f) < 1e-3f, "hover ease-in-out midpoint=0.5");

    // Section 11.4 frame-rate independence across 60 / 120 / 144 / 240 Hz.
    const double rates[] = { 60.0, 120.0, 144.0, 240.0 };
    std::vector<float> at300Ms;
    for (double hz : rates) {
        AnimatedScalar anim(0.0f);
        anim.animateTo(100.0f, 0.0, m.slideIn);
        const double dt = 1000.0 / hz;
        for (double t = dt; t < 300.0; t += dt) anim.advance(t);
        anim.advance(300.0);
        at300Ms.push_back(anim.value());
        anim.advance(640.0);
        check(!anim.isActive() && std::fabs(anim.value() - 100.0f) < 1e-4f, "Duration exact across refresh rates");
    }
    for (size_t i = 1; i < at300Ms.size(); ++i) {
        check(std::fabs(at300Ms[i] - at300Ms[0]) < 1e-4f, "Identical value at t=300ms across 60/120/144/240Hz");
    }

    // Section 13 C0 position & C1 velocity continuity on mid-flight reversal and retargeting.
    {
        AnimatedScalar anim(0.0f);
        anim.animateTo(300.0f, 0.0, m.slideIn);
        anim.advance(120.0);
        const float posBefore = anim.value();
        const float velBefore = anim.velocity();
        anim.animateTo(0.0f, 120.0, m.slideOut);
        anim.advance(120.0);
        check(std::fabs(anim.value() - posBefore) < 1e-4f, "C0 position continuous on mid-flight reversal");
        check(std::fabs(anim.velocity() - velBefore) < 1e-2f, "C1 velocity continuous on mid-flight reversal");
        anim.advance(120.0 + 183.0);
        check(!anim.isActive() && std::fabs(anim.value() - 0.0f) < 1e-4f, "Reversal lands exactly at new target");
    }
    {
        // Rapid consecutive scroll retargeting: 0 -> 1 -> 2 -> 3 mid-flight.
        AnimatedScalar sc(0.0f);
        sc.animateTo(1.0f, 0.0, m.scroll);
        sc.advance(80.0);
        const float p1 = sc.value(), v1 = sc.velocity();
        sc.animateTo(2.0f, 80.0, m.scroll);
        sc.advance(80.0);
        check(std::fabs(sc.value() - p1) < 1e-4f && std::fabs(sc.velocity() - v1) < 1e-2f,
            "Scroll retarget 1->2 is C0+C1 continuous");
        sc.advance(160.0);
        const float p2 = sc.value(), v2 = sc.velocity();
        sc.animateTo(3.0f, 160.0, m.scroll);
        sc.advance(160.0);
        check(std::fabs(sc.value() - p2) < 1e-4f && std::fabs(sc.velocity() - v2) < 1e-2f,
            "Scroll retarget 2->3 is C0+C1 continuous");
        sc.advance(160.0 + 355.0);
        check(!sc.isActive() && std::fabs(sc.value() - 3.0f) < 1e-4f, "Scroll lands at target=3");
    }
}

void testStripStateMachineBehaviors() {
    StripControllerConfig cfg{};
    cfg.mode = StripDisplayMode::AutoHide;
    StripController ctrl(cfg);
    ctrl.setDisplayMetrics(2160, 1.5f);

    std::vector<GroupId> groups;
    for (GroupId g = 1; g <= 10; ++g) groups.push_back(g);
    ctrl.setGroups(groups, 0.0);

    check(ctrl.state() == StripAnimState::Hidden && !ctrl.isVisible() && !ctrl.isAnimating(),
        "Starts Hidden and idle");

    // 1. Edge trigger delay cancellation if leaving before 80 ms.
    ctrl.onPointerMove(0.5f, 500.0f, 100.0);
    check(ctrl.state() == StripAnimState::Hidden && ctrl.nextTimerDelayMs(100.0) > 70.0,
        "Edge touch arms 80 ms trigger timer");
    ctrl.onPointerMove(50.0f, 500.0f, 150.0);
    ctrl.tick(200.0);
    check(ctrl.state() == StripAnimState::Hidden && ctrl.nextTimerDelayMs(200.0) < 0.0,
        "Leaving edge before 80 ms cancels trigger");

    // 2. Edge trigger fires at >= 80 ms -> flat slide-in.
    ctrl.onPointerMove(1.0f, 450.0f, 300.0);
    ctrl.tick(379.0);
    check(ctrl.state() == StripAnimState::Hidden, "Does not trigger before 80 ms");
    ctrl.tick(380.0);
    check(ctrl.state() == StripAnimState::SlidingIn && ctrl.isVisible() && std::fabs(ctrl.tilt()) < 1e-4f,
        "Triggers SlidingIn in flat pose (tilt=0) at 80 ms");

    // Move inside the sliding-in card during SlidingIn -> hover starts simultaneously!
    ctrl.onPointerMove(120.0f, 466.0f, 520.0); // Slot 1 center y=466, x=120 is on the card at ~50% slideIn
    check(ctrl.hoveredGroupId() == 2, "Hover activates on Slot 1 during SlidingIn");
    ctrl.tick(380.0 + 640.0);
    check(ctrl.state() == StripAnimState::ShownFlat && std::fabs(ctrl.slideX()) < 1e-3f,
        "SlidingIn finishes into ShownFlat at slideX=0");

    // 3. Independent multi-card hover: sweep from Slot 1 (Group 2) -> Slot 2 (Group 3).
    ctrl.onPointerMove(200.0f, 773.0f, 1100.0); // Slot 2 center y=773
    ctrl.tick(1200.0); // Mid-way (100 ms into 210 ms)
    const auto midHover = ctrl.buildVisualStates();
    float s2 = 1.0f, s3 = 1.0f;
    int z2 = -1, z3 = -1;
    for (int i = 0; i < static_cast<int>(midHover.size()); ++i) {
        if (midHover[i].groupId == 2) { s2 = midHover[i].hoverScale; z2 = i; }
        if (midHover[i].groupId == 3) { s3 = midHover[i].hoverScale; z3 = i; }
    }
    check(s2 > 1.01f && s2 < 1.139f && s3 > 1.01f && s3 < 1.139f,
        "Simultaneous shrink (Slot 1) and expand (Slot 2) on rapid sweep");
    ctrl.tick(1320.0);
    const auto settledHover = ctrl.buildVisualStates();
    for (int i = 0; i < static_cast<int>(settledHover.size()); ++i) {
        if (settledHover[i].groupId == 3) { s3 = settledHover[i].hoverScale; z3 = i; }
    }
    check(std::fabs(s3 - 1.14f) < 1e-3f && z3 == static_cast<int>(settledHover.size()) - 1,
        "Hovered card reaches 1.14x and sits on top in Z-order");

    // 4. Scroll hover lock (Section 5.5) + boundary clamp [0, 3] + scroll edge fade.
    check(ctrl.maxScroll() == 3, "10 groups on 7 slots -> maxScroll = 3");
    check(ctrl.onWheel(1, 1400.0), "Wheel +1 accepted inside strip");
    check(ctrl.isHoverLockedByScroll() && ctrl.hoveredGroupId() == 3,
        "Scroll locks hover onto Group 3");
    ctrl.tick(1460.0);
    // Mid-scroll should contain 8 visible/fading cards (indices 0..7).
    const auto midScrollStates = ctrl.buildVisualStates();
    bool sawTopFade = false, sawBottomFade = false;
    for (const auto& st : midScrollStates) {
        if (st.groupIndex == 0 && st.opacity > 0.01f && st.opacity < 0.99f) sawTopFade = true;
        if (st.groupIndex == 7 && st.opacity > 0.01f && st.opacity < 0.99f) sawBottomFade = true;
    }
    check(sawTopFade && sawBottomFade, "Scroll fades outgoing top card and incoming bottom card");
    // Clamp at maxScroll=3 (no bounce, no wrap).
    ctrl.onWheel(10, 1460.0);
    check(ctrl.targetScroll() == 3, "Scroll clamps strictly at maxScroll=3");
    ctrl.tick(1460.0 + 355.0);
    check(std::fabs(ctrl.scrollPos() - 3.0f) < 1e-3f && ctrl.hoveredGroupId() == 3 && ctrl.isHoverLockedByScroll(),
        "Hover stays locked on Group 3 until mouse moves again");
    // Move mouse slightly -> unlocks hover and re-hits card under cursor (Slot 2 is now Group 6!).
    ctrl.onPointerMove(202.0f, 773.0f, 1900.0);
    check(!ctrl.isHoverLockedByScroll() && ctrl.hoveredGroupId() == 6,
        "Mouse movement releases scroll hover lock and hits new card under cursor");

    // 5. Hysteresis (Section 5.4: 425 px enter, +6 px = 431 px leave).
    ctrl.onPointerMove(429.0f, 773.0f, 2000.0);
    check(ctrl.state() == StripAnimState::ShownFlat, "Cursor at 429 px stays ShownFlat inside +6 px hysteresis");
    ctrl.onPointerMove(432.0f, 773.0f, 2010.0);
    check(ctrl.state() == StripAnimState::Tilting && ctrl.hoveredGroupId() == 0,
        "Cursor at 432 px triggers Tilting and clears hover");

    // 6. Mid-flight reversal from Tilting back to ShownFlat.
    ctrl.tick(2100.0); // 90 ms into 190 ms tilt
    const float midTilt = ctrl.tilt();
    check(midTilt > 0.2f && midTilt < 0.95f, "Mid-way tilt value in (0.2, 0.95)");
    ctrl.onPointerMove(420.0f, 773.0f, 2100.0);
    check(ctrl.state() == StripAnimState::ShownFlat || ctrl.state() == StripAnimState::SlidingIn,
        "Returning inside 425 px reverses Tilting smoothly");
    ctrl.tick(2100.0 + 200.0);
    check(ctrl.state() == StripAnimState::ShownFlat && std::fabs(ctrl.tilt()) < 1e-3f,
        "Reversed tilt returns cleanly to 0");

    // 7. Full two-stage leave: Tilting (190) -> ShownTilted hold (60) -> SlidingOut (183) -> Hidden (433 ms).
    ctrl.onPointerMove(500.0f, 773.0f, 3000.0);
    check(ctrl.state() == StripAnimState::Tilting, "Leave enters Tilting");
    ctrl.tick(3190.0);
    check(ctrl.state() == StripAnimState::ShownTilted && std::fabs(ctrl.tilt() - 1.0f) < 1e-3f,
        "After 190 ms enters ShownTilted at tilt=1");
    ctrl.tick(3249.0);
    check(ctrl.state() == StripAnimState::ShownTilted, "Holds ShownTilted for 60 ms");
    ctrl.tick(3250.0);
    check(ctrl.state() == StripAnimState::SlidingOut && std::fabs(ctrl.tilt() - 1.0f) < 1e-3f,
        "After 60 ms hold starts SlidingOut keeping tilt=1");
    ctrl.tick(3340.0);
    check(ctrl.slideX() < -10.0f && std::fabs(ctrl.tilt() - 1.0f) < 1e-3f,
        "SlidingOut moves left while keeping full tilt=1");
    ctrl.tick(3250.0 + 183.0);
    check(ctrl.state() == StripAnimState::Hidden && !ctrl.isVisible() && !ctrl.isAnimating() && ctrl.nextTimerDelayMs(3500.0) < 0.0,
        "SlidingOut finishes into Hidden with 0 active animations/timers");

    // 8. Scroll position preserved across hide/re-reveal!
    check(ctrl.targetScroll() == 3 && std::fabs(ctrl.scrollPos() - 3.0f) < 1e-3f,
        "Scroll position preserved across hide & re-reveal");

    // 9. Mid-SlidingOut reversal back to ShownFlat.
    ctrl.revealNow(4000.0);
    ctrl.tick(4700.0);
    ctrl.onPointerMove(500.0f, 500.0f, 4800.0);
    ctrl.tick(4800.0 + 190.0);
    ctrl.tick(4800.0 + 250.0);
    ctrl.tick(4800.0 + 340.0); // mid SlidingOut
    check(ctrl.state() == StripAnimState::SlidingOut && ctrl.slideX() < -20.0f, "In mid SlidingOut");
    const float sxBefore = ctrl.slideX();
    ctrl.onPointerMove(200.0f, 500.0f, 4800.0 + 340.0);
    check(ctrl.state() == StripAnimState::SlidingIn && std::fabs(ctrl.slideX() - sxBefore) < 1e-3f,
        "Reversal during SlidingOut preserves slideX without jumping");
    ctrl.tick(6000.0);
    check(ctrl.state() == StripAnimState::ShownFlat && std::fabs(ctrl.slideX()) < 1e-3f && std::fabs(ctrl.tilt()) < 1e-3f,
        "Reversal from SlidingOut finishes cleanly in ShownFlat");

    // 10. Reduced motion mode (120 ms fade, tilt=0).
    StripControllerConfig rmCfg{};
    rmCfg.mode = StripDisplayMode::AutoHide;
    rmCfg.reducedMotion = true;
    StripController rm(rmCfg);
    rm.setDisplayMetrics(2160, 1.5f);
    rm.setGroups(groups, 0.0);
    rm.revealNow(100.0);
    rm.tick(160.0);
    check(std::fabs(rm.tilt()) < 1e-4f && std::fabs(rm.slideX()) < 1e-4f && rm.stripOpacity() > 0.2f && rm.stripOpacity() < 0.8f,
        "ReducedMotion fades opacity without tilt/slide");
    rm.tick(220.0);
    check(rm.state() == StripAnimState::ShownFlat && std::fabs(rm.stripOpacity() - 1.0f) < 1e-3f,
        "ReducedMotion completes in 120 ms");
}

PreviewImage makeSolidTexture(ID3D11Device* dev, uint32_t w, uint32_t h, uint32_t rgbHex) {
    PreviewImage out{};
    if (!dev) return out;
    std::vector<uint8_t> data(static_cast<size_t>(w) * h * 4);
    const uint8_t b = static_cast<uint8_t>(rgbHex & 255);
    const uint8_t g = static_cast<uint8_t>((rgbHex >> 8) & 255);
    const uint8_t r = static_cast<uint8_t>((rgbHex >> 16) & 255);
    for (size_t i = 0; i < data.size(); i += 4) {
        data[i + 0] = b;
        data[i + 1] = g;
        data[i + 2] = r;
        data[i + 3] = 255;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{ data.data(), w * 4, 0 };
    if (SUCCEEDED(dev->CreateTexture2D(&desc, &init, &out.texture))) {
        out.width = w;
        out.height = h;
    }
    return out;
}

std::vector<DrawCard> makeTiltedCards(ID3D11Device* dev, const layout::LayoutTokens& tokens, float tilt) {
    constexpr float dpi = 1.5f;
    const SlotGeometry g = computeSlotGeometry(2160, dpi, 7, tokens);
    std::vector<DrawCard> cards;
    for (int s = 0; s < 7; ++s) {
        const RectF slot = computeSlotBox(g, s);
        const float srcW = (s == 2) ? 606.0f : 694.0f; // Slot 2 -> 303x217; others -> 347x217
        const float srcH = 434.0f;
        DrawCard& c = cards.emplace_back();
        c.tilt = tilt;
        PreviewImage frame = makeSolidTexture(dev, static_cast<uint32_t>(srcW), static_cast<uint32_t>(srcH), phase3test::kSlotColors[s]);
        PreviewImage icon = makeSolidTexture(dev, 128, 128, phase3test::kBadgeColor);
        c.layers.push_back({ computeCardLayer(slot, srcW, srcH, 0, 1, tokens), std::move(frame), icon });
        c.badges.push_back({ computeBadgeRect(slot, 0, dpi, tokens), std::move(icon) });
    }
    return cards;
}

void testRealRendererPhase3Pixels() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"StageDeckP3UnitRendererHost";
    RegisterClassExW(&wc);

    HWND host = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName, L"", WS_POPUP, 0, 0, 520, 2160,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (!host) {
        check(false, "CreateWindowExW for Phase 3 real renderer test");
        return;
    }

    StripRenderer renderer;
    if (!renderer.initialize(host)) {
        std::printf("  [SKIP] Real StripRenderer Phase 3 check: D3D11/DComp unavailable\n");
        DestroyWindow(host);
        return;
    }

    // 1. 3D Shared-Camera Perspective (Slots 0, 1, 3, 6 w=347 + Slot 2 w=303 + flat badges).
    {
        const auto cards = makeTiltedCards(renderer.device(), layout::kDefaultLayout, 1.0f);
        PreviewPixels px{};
        const bool drew = renderer.draw(cards, 1.5f, layout::kDefaultLayout, &px);
        std::ostringstream rep;
        const unsigned mask = drew ? phase3test::measureTiltedGrid(px, rep) : 0xFFu;
        std::printf("\n--- Real StripRenderer 3D Perspective Measurement (3840x2160 @ 150%%) ---\n%s", rep.str().c_str());
        check(drew && mask == 0, "Real StripRenderer 3D perspective corners <=2px + flat badges",
            "mask=" + std::to_string(mask));
    }

    // 2. Hover 1.14x on Slot 1 + flat unscaled badge.
    {
        auto cards = makeTiltedCards(renderer.device(), layout::kDefaultLayout, 0.0f);
        cards[1].hoverScale = layout::kDefaultLayout.hoverScale;
        // Move hovered card to end so it draws on top of neighbors.
        DrawCard hovered = std::move(cards[1]);
        cards.erase(cards.begin() + 1);
        cards.push_back(std::move(hovered));
        PreviewPixels px{};
        const bool drew = renderer.draw(cards, 1.5f, layout::kDefaultLayout, &px);
        std::ostringstream rep;
        const unsigned mask = drew ? phase3test::measureHoverFrame(px, rep) : 0xFFu;
        std::printf("\n--- Real StripRenderer Hover 1.14x Measurement ---\n%s", rep.str().c_str());
        check(drew && mask == 0, "Real StripRenderer hover 1.14x + flat badge",
            "mask=" + std::to_string(mask));
    }

    // 3. Mid-scroll (scrollPos = 0.5 on 8 groups) vertical shift + 50% edge fade.
    {
        const SlotGeometry g = computeSlotGeometry(2160, 1.5f, 8);
        std::vector<DrawCard> cards;
        for (int idx = 0; idx < 8; ++idx) {
            const float rel = static_cast<float>(idx) - 0.5f;
            float alpha = 1.0f;
            if (rel < 0.0f) alpha = std::clamp(1.0f + rel, 0.0f, 1.0f);
            else if (rel > 6.0f) alpha = std::clamp(1.0f - (rel - 6.0f), 0.0f, 1.0f);
            const float top = g.top0 + g.pitch * rel;
            const RectF slot{ g.leftPx, top, g.leftPx + g.cardMaxW, top + g.cardMaxH };
            const uint32_t col = (idx < 7) ? phase3test::kSlotColors[idx] : phase3test::kExtraSlotColor;
            DrawCard& c = cards.emplace_back();
            c.opacity = alpha;
            PreviewImage frame = makeSolidTexture(renderer.device(), 694, 434, col);
            PreviewImage icon = makeSolidTexture(renderer.device(), 128, 128, phase3test::kBadgeColor);
            c.layers.push_back({ computeCardLayer(slot, 694.0f, 434.0f, 0, 1), std::move(frame), icon });
            c.badges.push_back({ computeBadgeRect(slot, 0, 1.5f), std::move(icon) });
        }
        PreviewPixels px{};
        const bool drew = renderer.draw(cards, 1.5f, layout::kDefaultLayout, &px);
        std::ostringstream rep;
        const unsigned mask = drew ? phase3test::measureMidScrollFrame(px, rep) : 0xFFu;
        std::printf("\n--- Real StripRenderer Mid-Scroll Measurement ---\n%s", rep.str().c_str());
        check(drew && mask == 0, "Real StripRenderer mid-scroll shift + 50% edge fade",
            "mask=" + std::to_string(mask));
    }

    // 4. Counterexamples proving phase3_pixels catches real errors!
    {
        // CEX 1: tiltAngleDeg = 33 deg instead of 36 deg -> MUST fail TiltCorners!
        auto bad = layout::kDefaultLayout;
        bad.tiltAngleDeg = 33.0f;
        const auto cards = makeTiltedCards(renderer.device(), bad, 1.0f);
        PreviewPixels px{};
        const bool drew = renderer.draw(cards, 1.5f, bad, &px);
        std::ostringstream sink;
        const unsigned mask = drew ? phase3test::measureTiltedGrid(px, sink) : 0u;
        check(drew && ((mask & phase3test::TiltCorners) != 0),
            "Counterexample: tiltAngle 33 deg triggers TiltCorners", "mask=" + std::to_string(mask));
    }
    {
        // CEX 2: perspectiveDistanceDip = 1100 instead of 1563.33 -> MUST fail TiltCorners!
        auto bad = layout::kDefaultLayout;
        bad.perspectiveDistanceDip = 1100.0f;
        const auto cards = makeTiltedCards(renderer.device(), bad, 1.0f);
        PreviewPixels px{};
        const bool drew = renderer.draw(cards, 1.5f, bad, &px);
        std::ostringstream sink;
        const unsigned mask = drew ? phase3test::measureTiltedGrid(px, sink) : 0u;
        check(drew && ((mask & phase3test::TiltCorners) != 0),
            "Counterexample: perspectiveDist 1100 DIP triggers TiltCorners", "mask=" + std::to_string(mask));
    }
    {
        // CEX 3: hoverScale not applied (1.0 instead of 1.14) -> MUST fail HoverScale!
        auto cards = makeTiltedCards(renderer.device(), layout::kDefaultLayout, 0.0f);
        PreviewPixels px{};
        const bool drew = renderer.draw(cards, 1.5f, layout::kDefaultLayout, &px);
        std::ostringstream sink;
        const unsigned mask = drew ? phase3test::measureHoverFrame(px, sink) : 0u;
        check(drew && ((mask & phase3test::HoverScale) != 0),
            "Counterexample: unscaled Slot 1 triggers HoverScale", "mask=" + std::to_string(mask));
    }
    {
        // CEX 4: hover mistakenly scales the badge too -> MUST fail HoverFlatIcon!
        auto cards = makeTiltedCards(renderer.device(), layout::kDefaultLayout, 0.0f);
        cards[1].hoverScale = 1.14f;
        cards[1].badges[0].rect.right += 8.0f;
        cards[1].badges[0].rect.top -= 8.0f;
        PreviewPixels px{};
        const bool drew = renderer.draw(cards, 1.5f, layout::kDefaultLayout, &px);
        std::ostringstream sink;
        const unsigned mask = drew ? phase3test::measureHoverFrame(px, sink) : 0u;
        check(drew && ((mask & phase3test::HoverFlatIcon) != 0),
            "Counterexample: scaled badge on hover triggers HoverFlatIcon", "mask=" + std::to_string(mask));
    }

    DestroyWindow(host);
}

void testWheelAndHoverVelocityContinuity() {
    StripController sc;
    sc.setDisplayMetrics(2160, 1.5f);
    sc.setGroups({ 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 }, 0.0);
    sc.revealNow(0.0);
    sc.tick(300.0);

    // Move cursor over Slot 0 then sweep quickly to Slot 1 mid-hover, verifying smooth C1 continuity.
    const auto hoverScaleOf = [&](GroupId gid) -> float {
        for (const auto& st : sc.buildVisualStates()) {
            if (st.groupId == gid) return st.hoverScale;
        }
        return 1.0f;
    };
    const auto g = sc.slotGeometry();
    sc.onPointerMove(g.leftPx + g.cardMaxW * 0.5f, g.top0 + g.cardMaxH * 0.5f, 310.0);
    sc.tick(340.0);
    const float vHoverBefore = hoverScaleOf(1);
    sc.onPointerMove(g.leftPx + g.cardMaxW * 0.5f, g.top0 + g.pitch + g.cardMaxH * 0.5f, 340.0);
    const float vHoverImmediate = hoverScaleOf(1);
    check(std::fabs(vHoverImmediate - vHoverBefore) < 1e-4f,
        "Hover reversal preserves C0 position on previously hovered card");

    // Rapid wheel scrolling mid-flight continues smoothly without position jump.
    check(sc.onWheel(1, 400.0), "First wheel notch accepted");
    sc.tick(450.0);
    const float scrollBefore = sc.scrollPos();
    check(sc.onWheel(1, 450.0), "Second wheel notch mid-scroll accepted");
    const float scrollAfter = sc.scrollPos();
    check(std::fabs(scrollAfter - scrollBefore) < 1e-4f,
        "Mid-scroll wheel retarget preserves exact scrollPos C0 continuity");
    sc.tick(458.0);
    check(sc.scrollPos() > scrollBefore,
        "Mid-scroll wheel retarget continues advancing forward smoothly");
}

} // namespace

int main() {
    testMotionCurvesAndFrameRateIndependence();
    testStripStateMachineBehaviors();
    testRealRendererPhase3Pixels();
    testWheelAndHoverVelocityContinuity();
    std::printf("\nphase3 unit tests PASS=%d FAIL=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
