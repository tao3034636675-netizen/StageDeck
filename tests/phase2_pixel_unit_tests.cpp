#include "core/CardLayout.h"
#include "phase2_pixels.h"
#include "visual/StripRenderer.h"
#include "visual/StripScene.h"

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

// Software reference rasterizer matching StripRenderer's exact SDF coverage + premultiplied alpha + 1 px inset badge border.
// Used ONLY to unit-test phase2_pixels.cpp independently on headless/isolated desktops where DComp/WGC cannot run.
void rasterizeRoundedRect(PreviewPixels& canvas, const RectF& rect, uint32_t rgbHex, float radius, float borderWidth) {
    const float fillR = static_cast<float>((rgbHex >> 16) & 255) / 255.0f;
    const float fillG = static_cast<float>((rgbHex >> 8) & 255) / 255.0f;
    const float fillB = static_cast<float>(rgbHex & 255) / 255.0f;
    const float w = rect.width();
    const float h = rect.height();
    const float r = std::min(radius, std::min(w, h) * 0.5f);

    const int minX = std::max(0, static_cast<int>(std::floor(rect.left)) - 2);
    const int maxX = std::min(static_cast<int>(canvas.width) - 1, static_cast<int>(std::ceil(rect.right)) + 2);
    const int minY = std::max(0, static_cast<int>(std::floor(rect.top)) - 2);
    const int maxY = std::min(static_cast<int>(canvas.height) - 1, static_cast<int>(std::ceil(rect.bottom)) + 2);

    for (int y = minY; y <= maxY; ++y) {
        for (int x = minX; x <= maxX; ++x) {
            const float lx = (static_cast<float>(x) + 0.5f) - rect.left;
            const float ly = (static_cast<float>(y) + 0.5f) - rect.top;
            const float qx = std::abs(lx - w * 0.5f) - w * 0.5f + r;
            const float qy = std::abs(ly - h * 0.5f) - h * 0.5f + r;
            const float dist = std::min(std::max(qx, qy), 0.0f) +
                std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) - r;
            const float cov = std::clamp(0.5f - dist, 0.0f, 1.0f);
            if (cov <= 0.0f) continue;

            float sr = fillR * cov;
            float sg = fillG * cov;
            float sb = fillB * cov;
            float sa = cov;
            if (borderWidth > 0.0f) {
                const float innerCov = std::clamp(0.5f - dist - borderWidth, 0.0f, 1.0f);
                const float edgeAlpha = (cov - innerCov) * 0.32f;
                sr = edgeAlpha + sr * (1.0f - edgeAlpha);
                sg = edgeAlpha + sg * (1.0f - edgeAlpha);
                sb = edgeAlpha + sb * (1.0f - edgeAlpha);
                sa = edgeAlpha + sa * (1.0f - edgeAlpha);
            }

            const size_t idx = (static_cast<size_t>(y) * canvas.width + static_cast<size_t>(x)) * 4;
            const float db = static_cast<float>(canvas.bgra[idx + 0]) / 255.0f;
            const float dg = static_cast<float>(canvas.bgra[idx + 1]) / 255.0f;
            const float dr = static_cast<float>(canvas.bgra[idx + 2]) / 255.0f;
            const float da = static_cast<float>(canvas.bgra[idx + 3]) / 255.0f;

            const float ob = sb + db * (1.0f - sa);
            const float og = sg + dg * (1.0f - sa);
            const float or_ = sr + dr * (1.0f - sa);
            const float oa = sa + da * (1.0f - sa);
            canvas.bgra[idx + 0] = static_cast<uint8_t>(std::clamp(std::lround(ob * 255.0f), 0L, 255L));
            canvas.bgra[idx + 1] = static_cast<uint8_t>(std::clamp(std::lround(og * 255.0f), 0L, 255L));
            canvas.bgra[idx + 2] = static_cast<uint8_t>(std::clamp(std::lround(or_ * 255.0f), 0L, 255L));
            canvas.bgra[idx + 3] = static_cast<uint8_t>(std::clamp(std::lround(oa * 255.0f), 0L, 255L));
        }
    }
}

PreviewPixels renderSyntheticGrid(const layout::LayoutTokens& tokens) {
    PreviewPixels px{};
    px.width = 480;
    px.height = 2160;
    px.bgra.assign(static_cast<size_t>(px.width) * px.height * 4, 0);

    constexpr float dpi = 1.5f;
    const SlotGeometry g = computeSlotGeometry(2160, dpi, 7, tokens);
    const float cardRadius = tokens.cardCornerRadiusDip * dpi;
    const float iconRadius = tokens.iconCornerRadiusDip * dpi;
    const float iconBorder = tokens.iconBorderWidthDip * dpi;

    for (int s = 0; s < g.visibleCount; ++s) {
        const RectF slot = computeSlotBox(g, s);
        if (s == 3) {
            for (int k = 0; k < 4; ++k) {
                const uint32_t col = (k == 0) ? phase2test::kSlotColors[3] : phase2test::kUpperColors[k - 1];
                const RectF r = computeCardLayer(slot, 694.0f, 434.0f, k, 4, tokens);
                rasterizeRoundedRect(px, r, col, cardRadius, 0.0f);
            }
        } else {
            const RectF r = computeCardLayer(slot, 694.0f, 434.0f, 0, 1, tokens);
            rasterizeRoundedRect(px, r, phase2test::kSlotColors[s], cardRadius, 0.0f);
        }
    }
    for (int s = 0; s < g.visibleCount; ++s) {
        const RectF slot = computeSlotBox(g, s);
        const int count = (s == 3) ? 4 : 1;
        for (int k = 0; k < count; ++k) {
            const RectF br = computeBadgeRect(slot, k, dpi, tokens);
            rasterizeRoundedRect(px, br, phase2test::kBadgeColors[k], iconRadius, iconBorder);
        }
    }
    return px;
}

PreviewPixels renderSyntheticAspect(bool stretchWideBug) {
    PreviewPixels px{};
    px.width = 480;
    px.height = 2160;
    px.bgra.assign(static_cast<size_t>(px.width) * px.height * 4, 0);

    constexpr float dpi = 1.5f;
    const auto& tokens = layout::kDefaultLayout;
    const SlotGeometry g = computeSlotGeometry(2160, dpi, 2, tokens);
    const RectF s0 = computeSlotBox(g, 0);
    const RectF s1 = computeSlotBox(g, 1);

    const RectF r0 = stretchWideBug ? s0 : computeCardLayer(s0, 880.0f, 440.0f, 0, 1, tokens);
    const RectF r1 = computeCardLayer(s1, 360.0f, 840.0f, 0, 1, tokens);
    rasterizeRoundedRect(px, r0, phase2test::kSlotColors[0], tokens.cardCornerRadiusDip * dpi, 0.0f);
    rasterizeRoundedRect(px, r1, phase2test::kSlotColors[1], tokens.cardCornerRadiusDip * dpi, 0.0f);
    return px;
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

std::vector<DrawCard> makeGridDrawCards(ID3D11Device* dev, const layout::LayoutTokens& tokens) {
    constexpr float dpi = 1.5f;
    const SlotGeometry g = computeSlotGeometry(2160, dpi, 7, tokens);
    std::vector<DrawCard> cards;
    for (int s = 0; s < g.visibleCount; ++s) {
        const RectF slot = computeSlotBox(g, s);
        DrawCard& card = cards.emplace_back();
        if (s == 3) {
            for (int k = 0; k < 4; ++k) {
                const uint32_t col = (k == 0) ? phase2test::kSlotColors[3] : phase2test::kUpperColors[k - 1];
                PreviewImage frame = makeSolidTexture(dev, 694, 434, col);
                PreviewImage icon = makeSolidTexture(dev, 128, 128, phase2test::kBadgeColors[k]);
                card.layers.push_back({ computeCardLayer(slot, 694.0f, 434.0f, k, 4, tokens), std::move(frame), icon });
                card.badges.push_back({ computeBadgeRect(slot, k, dpi, tokens), std::move(icon) });
            }
        } else {
            PreviewImage frame = makeSolidTexture(dev, 694, 434, phase2test::kSlotColors[s]);
            PreviewImage icon = makeSolidTexture(dev, 128, 128, phase2test::kBadgeColors[0]);
            card.layers.push_back({ computeCardLayer(slot, 694.0f, 434.0f, 0, 1, tokens), std::move(frame), icon });
            card.badges.push_back({ computeBadgeRect(slot, 0, dpi, tokens), std::move(icon) });
        }
    }
    return cards;
}

void runRealRendererShaderTest() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"StageDeckP2UnitRendererHost";
    RegisterClassExW(&wc);

    HWND host = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName,
        L"",
        WS_POPUP,
        0, 0, 520, 2160,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (!host) {
        std::printf("  [SKIP] Real StripRenderer shader check: CreateWindowExW failed\n");
        return;
    }

    StripRenderer renderer;
    if (!renderer.initialize(host)) {
        std::printf("  [SKIP] Real StripRenderer shader check: D3D11/DComp unavailable on this desktop\n");
        DestroyWindow(host);
        return;
    }

    // 1. Real HLSL shader 7-slot + 4-layer grid measurement
    {
        const auto cards = makeGridDrawCards(renderer.device(), layout::kDefaultLayout);
        PreviewPixels px{};
        const bool drew = renderer.draw(cards, 1.5f, layout::kDefaultLayout, &px);
        std::ostringstream rep;
        const unsigned mask = drew ? phase2test::measureGrid(px, rep) : 0xFFu;
        std::printf("\n--- Real StripRenderer HLSL Grid Measurement (3840x2160 @ 150%%) ---\n%s", rep.str().c_str());
        check(drew && mask == 0, "Real StripRenderer HLSL 7-slot + 4-layer grid passes measureGrid",
            "mask=" + std::to_string(mask));

        if (drew && px.width >= 420 && px.height == 2160) {
            auto alphaAt = [&](int x, int y) -> uint8_t {
                return px.bgra[(static_cast<size_t>(y) * px.width + static_cast<size_t>(x)) * 4 + 3];
            };
            check(alphaAt(36, 51) < 128 && alphaAt(60, 80) == 255, "Real StripRenderer rounded corners");
            check(alphaAt(32, 159) > 0 && alphaAt(32, 159) <= 64 &&
                  alphaAt(209, 272) >= alphaAt(209, 46) && alphaAt(10, 159) == 0,
                "Real StripRenderer soft bottom-weighted shadow & transparent background");
        }
    }

    // 2. Real HLSL shader wide/tall aspect measurement
    {
        const SlotGeometry g = computeSlotGeometry(2160, 1.5f, 2);
        std::vector<DrawCard> cards(2);
        cards[0].layers.push_back({ computeCardLayer(computeSlotBox(g, 0), 880.0f, 440.0f, 0, 1),
            makeSolidTexture(renderer.device(), 880, 440, phase2test::kSlotColors[0]), {} });
        cards[1].layers.push_back({ computeCardLayer(computeSlotBox(g, 1), 360.0f, 840.0f, 0, 1),
            makeSolidTexture(renderer.device(), 360, 840, phase2test::kSlotColors[1]), {} });
        PreviewPixels px{};
        const bool drew = renderer.draw(cards, 1.5f, layout::kDefaultLayout, &px);
        std::ostringstream rep;
        const unsigned mask = drew ? phase2test::measureAspect(px, rep) : 0xFFu;
        std::printf("\n--- Real StripRenderer HLSL Aspect Measurement (3840x2160 @ 150%%) ---\n%s", rep.str().c_str());
        check(drew && mask == 0, "Real StripRenderer HLSL wide/tall aspect passes measureAspect",
            "mask=" + std::to_string(mask));
    }

    // 3. Real HLSL shader counterexamples (all 5 grid bits)
    {
        auto testCex = [&](const char* name, unsigned bit, auto mutate) {
            auto bad = layout::kDefaultLayout;
            mutate(bad);
            const auto cards = makeGridDrawCards(renderer.device(), bad);
            PreviewPixels px{};
            const bool drew = renderer.draw(cards, 1.5f, bad, &px);
            std::ostringstream sink;
            const unsigned mask = drew ? phase2test::measureGrid(px, sink) : 0u;
            check(drew && (mask & bit) != 0, name, "mask=" + std::to_string(mask));
        };
        testCex("Real StripRenderer counterexample: cardLeft +3px", phase2test::CardLeft, [](auto& t) { t.cardLeftDip += 2.0f; });
        testCex("Real StripRenderer counterexample: cardGap +6px", phase2test::Slots, [](auto& t) { t.cardGapDip += 4.0f; });
        testCex("Real StripRenderer counterexample: iconSize +3px", phase2test::IconSize, [](auto& t) { t.iconSizeDip += 2.0f; });
        testCex("Real StripRenderer counterexample: iconStep +3px", phase2test::IconPitch, [](auto& t) { t.iconStepDip += 2.0f; });
        testCex("Real StripRenderer counterexample: layerScaleStep 0.14", phase2test::Layers, [](auto& t) { t.layerScaleStep = 0.14f; });
    }

    // 4. GPU TDR / device-loss reinitialization recovery on the same HWND
    {
        check(!renderer.isDeviceLost(), "StripRenderer reports healthy device before reset");
        renderer.shutdown();
        check(renderer.isDeviceLost() && renderer.device() == nullptr,
            "StripRenderer reports device lost after shutdown");
        const bool reinitOk = renderer.reinitialize(host);
        check(reinitOk && !renderer.isDeviceLost() && renderer.device() != nullptr,
            "StripRenderer reinitializes cleanly on existing HWND after GPU TDR/reset");
        if (reinitOk && renderer.device()) {
            const auto cards = makeGridDrawCards(renderer.device(), layout::kDefaultLayout);
            PreviewPixels px{};
            const bool drew = renderer.draw(cards, 1.5f, layout::kDefaultLayout, &px);
            std::ostringstream rep;
            const unsigned mask = drew ? phase2test::measureGrid(px, rep) : 0xFFu;
            check(drew && mask == 0, "Reinitialized StripRenderer draws valid 7-slot grid pixels",
                "mask=" + std::to_string(mask));
        }
    }

    DestroyWindow(host);
}

} // namespace

int main() {
    std::ostringstream log;

    // 1. Valid synthetic grid + aspect must pass with mask 0.
    {
        const PreviewPixels grid = renderSyntheticGrid(layout::kDefaultLayout);
        const unsigned mask = phase2test::measureGrid(grid, log);
        check(mask == 0, "Synthetic 7-slot + 4-layer grid passes measureGrid", "mask=" + std::to_string(mask));
    }
    {
        const PreviewPixels aspect = renderSyntheticAspect(false);
        const unsigned mask = phase2test::measureAspect(aspect, log);
        check(mask == 0, "Synthetic wide/tall aspect passes measureAspect", "mask=" + std::to_string(mask));
    }

    // 2. Counterexamples proving every failure bit in phase2_pixels.cpp catches real errors.
    {
        auto bad = layout::kDefaultLayout;
        bad.cardLeftDip += 2.0f; // +3 px shift (36 -> 39 px)
        std::ostringstream sink;
        const unsigned mask = phase2test::measureGrid(renderSyntheticGrid(bad), sink);
        check((mask & phase2test::CardLeft) != 0, "Counterexample: cardLeft +3px triggers CardLeft");
    }
    {
        auto bad = layout::kDefaultLayout;
        bad.cardGapDip += 4.0f; // +6 px gap shift
        std::ostringstream sink;
        const unsigned mask = phase2test::measureGrid(renderSyntheticGrid(bad), sink);
        check((mask & phase2test::Slots) != 0, "Counterexample: cardGap +6px triggers Slots");
    }
    {
        auto bad = layout::kDefaultLayout;
        bad.iconSizeDip += 2.0f; // +3 px icon size (58 -> 61 px)
        std::ostringstream sink;
        const unsigned mask = phase2test::measureGrid(renderSyntheticGrid(bad), sink);
        check((mask & phase2test::IconSize) != 0, "Counterexample: iconSize +3px triggers IconSize");
    }
    {
        auto bad = layout::kDefaultLayout;
        bad.iconStepDip += 2.0f; // +3 px badge pitch (43 -> 46 px)
        std::ostringstream sink;
        const unsigned mask = phase2test::measureGrid(renderSyntheticGrid(bad), sink);
        check((mask & phase2test::IconPitch) != 0, "Counterexample: iconStep +3px triggers IconPitch");
    }
    {
        auto bad = layout::kDefaultLayout;
        bad.layerScaleStep = 0.14f; // breaks 1:0.9:0.8:0.7 beyond 2%
        std::ostringstream sink;
        const unsigned mask = phase2test::measureGrid(renderSyntheticGrid(bad), sink);
        check((mask & phase2test::Layers) != 0, "Counterexample: layerScaleStep=0.14 triggers Layers");
    }
    {
        std::ostringstream sink;
        const unsigned mask = phase2test::measureAspect(renderSyntheticAspect(true), sink);
        check((mask & phase2test::Aspect) != 0, "Counterexample: stretched wide card triggers Aspect");
    }

    // 3. Real D3D11 + HLSL + DComp StripRenderer verification (runs directly on hardware/WARP).
    runRealRendererShaderTest();

    std::printf("phase2 pixel unit tests PASS=%d FAIL=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
