#pragma once

#include "common/LayoutTokens.h"
#include "common/Types.h"
#include "visual/PreviewImage.h"

#include <memory>
#include <span>
#include <vector>

namespace stagedeck::visual {

struct DrawLayer {
    RectF rect;
    PreviewImage frame;
    PreviewImage icon;
};

struct DrawBadge {
    RectF rect;
    PreviewImage icon;
};

struct DrawCard {
    std::vector<DrawLayer> layers;
    std::vector<DrawBadge> badges;
    float hoverScale = 1.0f; // Scales card layers around group center; badges stay unscaled.
    float tilt = 0.0f;       // 0 = flat, 1 = full shared-camera tilt; badges stay flat.
    float slideX = 0.0f;     // Horizontal slide offset in px; applies to layers and badges.
    float opacity = 1.0f;    // Opacity in [0, 1]; applies to layers and badges.
    float badgeOpacity = 1.0f; // Multiplies badge opacity (used for post-flight badge fade-in).
    bool  blurBackground = false;
};

struct RenderFrameTiming {
    double drawCpuMs = 0.0;
    double presentWaitMs = 0.0;
};

struct BadgeRenderParams {
    float cornerRadiusPx = 0.0f;
    float borderWidthPx = 0.0f;
    float backgroundOpacity = 0.0f;
    float shadowAlpha = 0.20f;
    float shadowSpreadPx = 0.0f;
    float shadowOffsetPx = 0.0f;
};

BadgeRenderParams computeBadgeRenderParams(float dpiScale, const layout::LayoutTokens& tokens) noexcept;

class StripRenderer {
public:
    StripRenderer();
    ~StripRenderer();
    StripRenderer(const StripRenderer&) = delete;
    StripRenderer& operator=(const StripRenderer&) = delete;

    bool initialize(HWND overlay);
    void shutdown();
    bool reinitialize(HWND overlay);
    bool isDeviceLost() const noexcept;
    ID3D11Device* device() const;
    bool resize(uint32_t width, uint32_t height);
    void suspendGpu() noexcept;
    bool resumeGpu();
    bool draw(std::span<const DrawCard> cards, float dpiScale,
        const layout::LayoutTokens& tokens, PreviewPixels* screenshot = nullptr,
        uint32_t syncInterval = 1);
    RenderFrameTiming lastFrameTiming() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace stagedeck::visual
