#include "visual/TopBarRenderer.h"

#include "common/Logger.h"
#include "visual/LiquidGlassSurface.h"

#include <d2d1_1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <unordered_map>

namespace stagedeck::visual {
namespace {

using Microsoft::WRL::ComPtr;

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_EXCLUDED_FROM_PEEK
#define DWMWA_EXCLUDED_FROM_PEEK 12
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif
#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

constexpr DWORD kDwmwcpDoNotRound = 1;
constexpr COLORREF kDwmColorNone = 0xFFFFFFFEu;

D2D1_COLOR_F rgba(uint8_t r, uint8_t g, uint8_t b, float a) noexcept {
    return D2D1::ColorF(
        static_cast<float>(r) / 255.0f,
        static_cast<float>(g) / 255.0f,
        static_cast<float>(b) / 255.0f,
        a);
}

D2D1_RECT_F d2Rect(const RectF& r) noexcept {
    return D2D1::RectF(r.left, r.top, r.right, r.bottom);
}

D2D1_ROUNDED_RECT d2Rounded(const RectF& r, float rx) noexcept {
    return D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), rx, rx);
}

RectF offsetRect(const RectF& r, float dx, float dy) noexcept {
    return RectF{ r.left + dx, r.top + dy, r.right + dx, r.bottom + dy };
}

void drawBitmapCrisp(
    ID2D1RenderTarget* rt,
    ID2D1DeviceContext* dc,
    ID2D1Bitmap* bmp,
    const D2D1_RECT_F& dst,
    float opacity) {
    if (!bmp) return;
    if (dc) {
        dc->DrawBitmap(bmp, dst, opacity, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    } else if (rt) {
        rt->DrawBitmap(bmp, dst, opacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
}

} // namespace

struct TopBarRenderer::Impl {
    bool initialized = false;

    ComPtr<ID2D1Factory1> d2dFactory;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<IWICImagingFactory> wic;

    struct TextBundle {
        float builtDpi = 0.0f;
        ComPtr<IDWriteTextFormat> appBold;
        ComPtr<IDWriteTextFormat> barRegular;
        ComPtr<IDWriteTextFormat> barSmall;
        ComPtr<IDWriteTextFormat> popupHeader;
        ComPtr<IDWriteTextFormat> popupRow;
        ComPtr<IDWriteTextFormat> popupSub;
        ComPtr<IDWriteTextFormat> microBadge;
        ComPtr<IDWriteTextFormat> tileLabel;
    } texts;

    ComPtr<ID2D1StrokeStyle> roundStroke;

    struct CachedBitmapEntry {
        const PreviewPixels* srcPtr = nullptr;
        std::weak_ptr<const PreviewPixels> srcWeak;
        ComPtr<ID2D1Bitmap> d2dBmp;
    };

    struct PopupUiKey {
        core::TopBarPopupKind kind = core::TopBarPopupKind::None;
        uint64_t layoutRevision = 0;
        int hoveredRow = -1;
        int hoveredMediaBtn = -1;
        int hoveredCalCell = -1;
        int selectedTrayIndex = -1;
        bool darkTheme = false;
        bool mediaPlaying = false;
        int bodyW = 0;
        int bodyH = 0;
        int dpiScaled100 = 0;
        size_t trayCount = 0;
        uint64_t trayIconHash = 0;

        bool operator==(const PopupUiKey&) const noexcept = default;
    };

    struct BarBrushCache {
        ID2D1RenderTarget* rt = nullptr;
        bool darkText = false;
        ComPtr<ID2D1SolidColorBrush> fg;
        ComPtr<ID2D1SolidColorBrush> dim;
        ComPtr<ID2D1SolidColorBrush> hover;
        ComPtr<ID2D1SolidColorBrush> active;
        ComPtr<ID2D1SolidColorBrush> rimHover;
        ComPtr<ID2D1SolidColorBrush> rimActive;
        ComPtr<ID2D1SolidColorBrush> alert;
        ComPtr<ID2D1SolidColorBrush> accentBlue;
        ComPtr<ID2D1SolidColorBrush> shadow;
        ComPtr<ID2D1SolidColorBrush> hit;
        ComPtr<ID2D1SolidColorBrush> white;
        ComPtr<ID2D1SolidColorBrush> batteryGreen;
        ComPtr<ID2D1SolidColorBrush> batteryRed;

        void reset() noexcept {
            rt = nullptr;
            fg.Reset(); dim.Reset(); hover.Reset(); active.Reset();
            rimHover.Reset(); rimActive.Reset(); alert.Reset();
            accentBlue.Reset(); shadow.Reset(); hit.Reset();
            white.Reset(); batteryGreen.Reset(); batteryRed.Reset();
        }

        void ensure(ID2D1RenderTarget* target, bool dark) {
            if (rt == target && darkText == dark && fg && dim && hit) return;
            reset();
            rt = target;
            darkText = dark;
            if (!target) return;
            if (dark) {
                target->CreateSolidColorBrush(rgba(18, 20, 24, 0.96f), &fg);
                target->CreateSolidColorBrush(rgba(18, 20, 24, 0.56f), &dim);
                target->CreateSolidColorBrush(rgba(0, 0, 0, 0.10f), &hover);
                target->CreateSolidColorBrush(rgba(0, 0, 0, 0.18f), &active);
                target->CreateSolidColorBrush(rgba(255, 255, 255, 0.24f), &rimHover);
                target->CreateSolidColorBrush(rgba(255, 255, 255, 0.36f), &rimActive);
                target->CreateSolidColorBrush(rgba(255, 255, 255, 0.28f), &shadow);
                target->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 3.0f / 255.0f), &hit);
            } else {
                target->CreateSolidColorBrush(rgba(250, 250, 252, 0.98f), &fg);
                target->CreateSolidColorBrush(rgba(250, 250, 252, 0.58f), &dim);
                target->CreateSolidColorBrush(rgba(255, 255, 255, 0.16f), &hover);
                target->CreateSolidColorBrush(rgba(255, 255, 255, 0.26f), &active);
                target->CreateSolidColorBrush(rgba(255, 255, 255, 0.28f), &rimHover);
                target->CreateSolidColorBrush(rgba(255, 255, 255, 0.42f), &rimActive);
                target->CreateSolidColorBrush(rgba(0, 0, 0, 0.28f), &shadow);
                target->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 3.0f / 255.0f), &hit);
            }
            target->CreateSolidColorBrush(rgba(255, 59, 48, 0.92f), &alert);
            target->CreateSolidColorBrush(rgba(10, 132, 255, 0.92f), &accentBlue);
            target->CreateSolidColorBrush(rgba(255, 255, 255, 0.98f), &white);
            target->CreateSolidColorBrush(rgba(52, 199, 89, 0.95f), &batteryGreen);
            target->CreateSolidColorBrush(rgba(255, 59, 48, 0.95f), &batteryRed);
        }
    };

    struct PopupBrushCache {
        ID2D1RenderTarget* rt = nullptr;
        bool darkTheme = false;
        bool glassBacked = false;
        ComPtr<ID2D1SolidColorBrush> cardBg;
        ComPtr<ID2D1SolidColorBrush> cardRim;
        ComPtr<ID2D1SolidColorBrush> subCardBg;
        ComPtr<ID2D1SolidColorBrush> subCardHovBg;
        ComPtr<ID2D1SolidColorBrush> subCardRim;
        ComPtr<ID2D1SolidColorBrush> topSpecRim;
        ComPtr<ID2D1SolidColorBrush> textPri;
        ComPtr<ID2D1SolidColorBrush> textSec;
        ComPtr<ID2D1SolidColorBrush> textShadow;
        ComPtr<ID2D1SolidColorBrush> accentBlue;
        ComPtr<ID2D1SolidColorBrush> accentGlow;
        ComPtr<ID2D1SolidColorBrush> appleRed;
        ComPtr<ID2D1SolidColorBrush> indigoB;
        ComPtr<ID2D1SolidColorBrush> sliderTrack;
        ComPtr<ID2D1SolidColorBrush> darkFg;
        ComPtr<ID2D1SolidColorBrush> dividerB;
        ComPtr<ID2D1SolidColorBrush> whiteB;
        ComPtr<ID2D1SolidColorBrush> inactiveCircleB;
        ComPtr<ID2D1SolidColorBrush> chkTint;
        ComPtr<ID2D1SolidColorBrush> sliderBorder;
        ComPtr<ID2D1SolidColorBrush> sliderFill;
        ComPtr<ID2D1SolidColorBrush> sliderThumbShadow;
        ComPtr<ID2D1SolidColorBrush> sliderTopGlint;

        void reset() noexcept {
            rt = nullptr;
            cardBg.Reset(); cardRim.Reset(); subCardBg.Reset(); subCardHovBg.Reset();
            subCardRim.Reset(); topSpecRim.Reset(); textPri.Reset(); textSec.Reset();
            textShadow.Reset(); accentBlue.Reset(); accentGlow.Reset(); appleRed.Reset();
            indigoB.Reset(); sliderTrack.Reset(); darkFg.Reset(); dividerB.Reset();
            whiteB.Reset(); inactiveCircleB.Reset(); chkTint.Reset();
            sliderBorder.Reset(); sliderFill.Reset(); sliderThumbShadow.Reset(); sliderTopGlint.Reset();
        }

        void ensure(ID2D1RenderTarget* target, bool dark, bool glass) {
            if (rt == target && darkTheme == dark && glassBacked == glass && textPri && whiteB && accentBlue) return;
            reset();
            rt = target;
            darkTheme = dark;
            glassBacked = glass;
            if (!target) return;
            if (dark) {
                target->CreateSolidColorBrush(glass_ui::rgbaF(28, 32, 42, glass ? 0.0f : 0.88f), &cardBg);
                target->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.44f), &cardRim);
                target->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, glass ? 0.09f : 0.12f), &subCardBg);
                target->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.18f), &subCardHovBg);
                target->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.25f), &subCardRim);
                target->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.48f), &topSpecRim);
                target->CreateSolidColorBrush(glass_ui::rgbaF(252, 253, 255, 0.98f), &textPri);
                target->CreateSolidColorBrush(glass_ui::rgbaF(232, 236, 245, 0.78f), &textSec);
                target->CreateSolidColorBrush(glass_ui::rgbaF(0, 0, 0, 0.42f), &textShadow);
                target->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.15f), &sliderTrack);
                target->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.14f), &dividerB);
            } else {
                target->CreateSolidColorBrush(glass_ui::rgbaF(246, 248, 252, glass ? 0.0f : 0.92f), &cardBg);
                target->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.84f), &cardRim);
                target->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, glass ? 0.36f : 0.58f), &subCardBg);
                target->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.56f), &subCardHovBg);
                target->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.76f), &subCardRim);
                target->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.96f), &topSpecRim);
                target->CreateSolidColorBrush(glass_ui::rgbaF(18, 20, 26, 0.96f), &textPri);
                target->CreateSolidColorBrush(glass_ui::rgbaF(48, 52, 62, 0.72f), &textSec);
                target->CreateSolidColorBrush(glass_ui::rgbaF(255, 255, 255, 0.35f), &textShadow);
                target->CreateSolidColorBrush(glass_ui::rgbaF(110, 118, 134, 0.18f), &sliderTrack);
                target->CreateSolidColorBrush(glass_ui::rgbaF(48, 52, 62, 0.12f), &dividerB);
            }
            target->CreateSolidColorBrush(rgba(10, 132, 255, 0.92f), &accentBlue);
            target->CreateSolidColorBrush(rgba(84, 172, 255, 0.56f), &accentGlow);
            target->CreateSolidColorBrush(rgba(255, 59, 48, 0.94f), &appleRed);
            target->CreateSolidColorBrush(rgba(94, 92, 230, 0.94f), &indigoB);
            target->CreateSolidColorBrush(rgba(24, 26, 30, 0.92f), &darkFg);
            target->CreateSolidColorBrush(rgba(255, 255, 255, 0.98f), &whiteB);
            target->CreateSolidColorBrush(rgba(140, 148, 165, dark ? 0.24f : 0.20f), &inactiveCircleB);
            target->CreateSolidColorBrush(rgba(10, 132, 255, dark ? 0.22f : 0.14f), &chkTint);
            target->CreateSolidColorBrush(dark ? rgba(255, 255, 255, 0.24f) : rgba(255, 255, 255, 0.72f), &sliderBorder);
            target->CreateSolidColorBrush(rgba(255, 255, 255, dark ? 0.94f : 0.98f), &sliderFill);
            target->CreateSolidColorBrush(rgba(0, 0, 0, 0.16f), &sliderThumbShadow);
            target->CreateSolidColorBrush(rgba(255, 255, 255, dark ? 0.42f : 0.88f), &sliderTopGlint);
        }
    };

    struct WindowSurface {
        bool isPopup = false;
        bool darkTheme = false;
        int widthPx = 0;
        int heightPx = 0;
        bool acrylicAttached = false;
        LiquidGlassSurface popGlass{};
        LiquidGlassFrameParams lastGlassParams{};
        bool hasLastGlassParams = false;
        PopupUiKey lastPopupUiKey{};
        bool popupUiValid = false;
        std::unordered_map<std::wstring, CachedBitmapEntry> trayBmpCache;
        BarBrushCache barBrushes{};
        PopupBrushCache popupBrushes{};

        // WIC layered surface for TopBar (100% transparent ULW) or headless popup fallback
        HDC memDc = nullptr;
        HBITMAP hbm = nullptr;
        HGDIOBJ oldBm = nullptr;
        void* bits = nullptr;
        int wicW = 0;
        int wicH = 0;
        ComPtr<IWICBitmap> wicBitmap;
        ComPtr<ID2D1RenderTarget> wicRt;
        std::unordered_map<std::wstring, CachedBitmapEntry> wicTrayCache;

        void destroyFallbackSurface() {
            barBrushes.reset();
            popupBrushes.reset();
            popupUiValid = false;
            hasLastGlassParams = false;
            if (memDc) {
                if (oldBm) SelectObject(memDc, oldBm);
                DeleteDC(memDc);
                memDc = nullptr;
            }
            if (hbm) { DeleteObject(hbm); hbm = nullptr; }
            oldBm = nullptr;
            bits = nullptr;
            wicW = wicH = 0;
            wicRt.Reset();
            wicBitmap.Reset();
            wicTrayCache.clear();
            trayBmpCache.clear();
            popGlass.shutdown();
            acrylicAttached = false;
        }
    };

    std::unordered_map<HWND, WindowSurface> surfaces;

    bool ensureTextFormats(float dpi) {
        if (!dwrite) return false;
        if (texts.appBold && std::fabs(texts.builtDpi - dpi) < 0.01f) return true;
        texts = TextBundle{};
        texts.builtDpi = dpi;

        const wchar_t* uiFont = L"Segoe UI Variable Text";
        auto mk = [&](ComPtr<IDWriteTextFormat>& dst, DWRITE_FONT_WEIGHT w, float szDip,
                      DWRITE_TEXT_ALIGNMENT al, bool allowTrim = true) {
            HRESULT hr = dwrite->CreateTextFormat(
                uiFont, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                szDip * dpi, L"zh-CN", &dst);
            if (FAILED(hr) || !dst) {
                dwrite->CreateTextFormat(
                    L"Microsoft YaHei UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                    szDip * dpi, L"zh-CN", &dst);
            }
            if (dst) {
                dst->SetTextAlignment(al);
                dst->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                dst->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                if (allowTrim) {
                    DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
                    ComPtr<IDWriteInlineObject> ellipsis;
                    if (SUCCEEDED(dwrite->CreateEllipsisTrimmingSign(dst.Get(), &ellipsis)) && ellipsis) {
                        dst->SetTrimming(&trim, ellipsis.Get());
                    }
                } else {
                    DWRITE_TRIMMING trimNone{ DWRITE_TRIMMING_GRANULARITY_NONE, 0, 0 };
                    dst->SetTrimming(&trimNone, nullptr);
                }
            }
        };

        mk(texts.appBold,     DWRITE_FONT_WEIGHT_SEMI_BOLD, 13.6f, DWRITE_TEXT_ALIGNMENT_CENTER, false);
        mk(texts.barRegular,  DWRITE_FONT_WEIGHT_MEDIUM,   13.2f, DWRITE_TEXT_ALIGNMENT_CENTER);
        mk(texts.barSmall,    DWRITE_FONT_WEIGHT_SEMI_BOLD,11.2f, DWRITE_TEXT_ALIGNMENT_CENTER);
        mk(texts.popupHeader, DWRITE_FONT_WEIGHT_SEMI_BOLD,13.4f, DWRITE_TEXT_ALIGNMENT_LEADING);
        mk(texts.popupRow,    DWRITE_FONT_WEIGHT_NORMAL,   12.6f, DWRITE_TEXT_ALIGNMENT_LEADING);
        mk(texts.popupSub,    DWRITE_FONT_WEIGHT_NORMAL,   11.2f, DWRITE_TEXT_ALIGNMENT_TRAILING);
        mk(texts.microBadge,  DWRITE_FONT_WEIGHT_SEMI_BOLD, 8.8f, DWRITE_TEXT_ALIGNMENT_CENTER);
        mk(texts.tileLabel,   DWRITE_FONT_WEIGHT_MEDIUM,   11.6f, DWRITE_TEXT_ALIGNMENT_LEADING);
        return texts.appBold && texts.barRegular && texts.popupRow;
    }

    ID2D1Bitmap* cachedTrayBitmap(
        ID2D1RenderTarget* rt,
        std::unordered_map<std::wstring, CachedBitmapEntry>& cache,
        const TrayAppRecord& app) {
        if (!rt || !app.icon || app.icon->bgra.empty() || app.icon->width == 0 || app.icon->height == 0) return nullptr;
        const PreviewPixels* px = app.icon.get();
        auto it = cache.find(app.id);
        if (it != cache.end() && !it->second.srcWeak.expired() && it->second.srcPtr == px && it->second.d2dBmp) {
            return it->second.d2dBmp.Get();
        }
        if (cache.size() > 64) {
            for (auto cit = cache.begin(); cit != cache.end();) {
                if (cit->second.srcWeak.expired() || !cit->second.d2dBmp) {
                    cit = cache.erase(cit);
                } else {
                    ++cit;
                }
            }
        }
        D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        ComPtr<ID2D1Bitmap> bmp;
        const UINT stride = px->width * 4u;
        if (FAILED(rt->CreateBitmap(D2D1::SizeU(px->width, px->height), px->bgra.data(), stride, props, &bmp)) || !bmp) {
            return nullptr;
        }
        cache[app.id] = CachedBitmapEntry{ px, app.icon, bmp };
        return bmp.Get();
    }

    // Crisp Apple silhouette logo built from smooth cubic Beziers inside box centered at (cx, cy).
    void drawAppleLogo(ID2D1RenderTarget* rt, float cx, float cy, float sizeDip, float d, ID2D1Brush* brush) {
        if (!d2dFactory || !rt || !brush) return;
        const float s = sizeDip * d;
        const float ox = cx - s * 0.5f;
        const float oy = cy - s * 0.48f;
        auto pt = [&](float nx, float ny) -> D2D1_POINT_2F {
            return D2D1::Point2F(ox + nx * s, oy + ny * s);
        };

        // Top stem/leaf
        ComPtr<ID2D1PathGeometry> leaf;
        if (SUCCEEDED(d2dFactory->CreatePathGeometry(&leaf)) && leaf) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(leaf->Open(&sink)) && sink) {
                sink->BeginFigure(pt(0.51f, 0.22f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddBezier(D2D1::BezierSegment(pt(0.51f, 0.08f), pt(0.60f, 0.00f), pt(0.71f, 0.00f)));
                sink->AddBezier(D2D1::BezierSegment(pt(0.72f, 0.12f), pt(0.63f, 0.22f), pt(0.51f, 0.22f)));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->FillGeometry(leaf.Get(), brush);
            }
        }

        // Bitten apple body
        ComPtr<ID2D1PathGeometry> body;
        if (SUCCEEDED(d2dFactory->CreatePathGeometry(&body)) && body) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(body->Open(&sink)) && sink) {
                sink->BeginFigure(pt(0.84f, 0.36f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddBezier(D2D1::BezierSegment(pt(0.74f, 0.42f), pt(0.73f, 0.57f), pt(0.85f, 0.63f)));
                sink->AddBezier(D2D1::BezierSegment(pt(0.82f, 0.75f), pt(0.76f, 0.86f), pt(0.68f, 0.94f)));
                sink->AddBezier(D2D1::BezierSegment(pt(0.62f, 0.99f), pt(0.56f, 0.94f), pt(0.50f, 0.94f)));
                sink->AddBezier(D2D1::BezierSegment(pt(0.44f, 0.94f), pt(0.39f, 0.99f), pt(0.32f, 0.94f)));
                sink->AddBezier(D2D1::BezierSegment(pt(0.20f, 0.84f), pt(0.11f, 0.65f), pt(0.14f, 0.46f)));
                sink->AddBezier(D2D1::BezierSegment(pt(0.16f, 0.32f), pt(0.28f, 0.24f), pt(0.39f, 0.25f)));
                sink->AddBezier(D2D1::BezierSegment(pt(0.45f, 0.25f), pt(0.48f, 0.29f), pt(0.51f, 0.29f)));
                sink->AddBezier(D2D1::BezierSegment(pt(0.54f, 0.29f), pt(0.58f, 0.25f), pt(0.66f, 0.25f)));
                sink->AddBezier(D2D1::BezierSegment(pt(0.75f, 0.25f), pt(0.81f, 0.30f), pt(0.84f, 0.36f)));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->FillGeometry(body.Get(), brush);
            }
        }
    }

    void drawArc(ID2D1Factory* factory, ID2D1StrokeStyle* strokeSt, ID2D1RenderTarget* rt, float cx, float cy, float r, float startDeg, float sweepDeg, float strokeW, ID2D1Brush* brush) {
        if (!factory || !rt || !brush || r <= 0.5f) return;
        const float kPi = 3.14159265358979323846f;
        const float a0 = startDeg * (kPi / 180.0f);
        const float a1 = (startDeg + sweepDeg) * (kPi / 180.0f);
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(factory->CreatePathGeometry(&geo)) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(&sink)) && sink) {
                sink->BeginFigure(D2D1::Point2F(cx + std::cos(a0) * r, cy + std::sin(a0) * r), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment(
                    D2D1::Point2F(cx + std::cos(a1) * r, cy + std::sin(a1) * r),
                    D2D1::SizeF(r, r), 0.0f,
                    D2D1_SWEEP_DIRECTION_CLOCKWISE,
                    (std::fabs(sweepDeg) > 180.0f) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                rt->DrawGeometry(geo.Get(), brush, strokeW, strokeSt);
            }
        }
    }

    void drawWifiIcon(ID2D1Factory* factory, ID2D1StrokeStyle* strokeSt, ID2D1RenderTarget* rt, float cx, float cy, float d, bool connected, int sigPct, ID2D1Brush* brush, ID2D1Brush* dimBrush) {
        const float dotY = cy + 5.0f * d;
        ID2D1Brush* act = connected ? brush : dimBrush;
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, dotY), 1.5f * d, 1.5f * d), act);
        drawArc(factory, strokeSt, rt, cx, dotY, 4.5f * d, -133.0f, 86.0f, 1.55f * d, (!connected || sigPct >= 20) ? act : dimBrush);
        drawArc(factory, strokeSt, rt, cx, dotY, 7.6f * d, -133.0f, 86.0f, 1.55f * d, (!connected || sigPct >= 50) ? act : dimBrush);
        drawArc(factory, strokeSt, rt, cx, dotY, 10.6f * d, -133.0f, 86.0f, 1.55f * d, (!connected || sigPct >= 78) ? act : dimBrush);
        if (!connected) {
            rt->DrawLine(D2D1::Point2F(cx - 6.4f * d, cy + 5.8f * d), D2D1::Point2F(cx + 6.4f * d, cy - 5.8f * d),
                brush, 1.55f * d, strokeSt);
        }
    }

    void drawBluetoothIcon(ID2D1Factory* factory, ID2D1StrokeStyle* strokeSt, ID2D1RenderTarget* rt, float cx, float cy, float d, ID2D1Brush* brush) {
        if (!factory) return;
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(factory->CreatePathGeometry(&geo)) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(&sink)) && sink) {
                sink->BeginFigure(D2D1::Point2F(cx - 3.6f * d, cy - 2.8f * d), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddLine(D2D1::Point2F(cx + 3.6f * d, cy + 2.6f * d));
                sink->AddLine(D2D1::Point2F(cx, cy + 5.7f * d));
                sink->AddLine(D2D1::Point2F(cx, cy - 5.7f * d));
                sink->AddLine(D2D1::Point2F(cx + 3.6f * d, cy - 2.6f * d));
                sink->AddLine(D2D1::Point2F(cx - 3.6f * d, cy + 2.8f * d));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                rt->DrawGeometry(geo.Get(), brush, 1.45f * d, strokeSt);
            }
        }
    }

    void drawVolumeIcon(ID2D1Factory* factory, ID2D1StrokeStyle* strokeSt, ID2D1RenderTarget* rt, float cx, float cy, float d, bool muted, int volPct, ID2D1Brush* brush, ID2D1Brush* dimBrush) {
        const float x0 = cx - 6.3f * d;
        ComPtr<ID2D1PathGeometry> geo;
        if (factory && SUCCEEDED(factory->CreatePathGeometry(&geo)) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(&sink)) && sink) {
                sink->BeginFigure(D2D1::Point2F(x0, cy - 2.4f * d), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(x0 + 3.0f * d, cy - 2.4f * d));
                sink->AddLine(D2D1::Point2F(x0 + 7.2f * d, cy - 5.5f * d));
                sink->AddLine(D2D1::Point2F(x0 + 7.2f * d, cy + 5.5f * d));
                sink->AddLine(D2D1::Point2F(x0 + 3.0f * d, cy + 2.4f * d));
                sink->AddLine(D2D1::Point2F(x0, cy + 2.4f * d));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->FillGeometry(geo.Get(), muted ? dimBrush : brush);
            }
        }
        if (muted || volPct == 0) {
            rt->DrawLine(D2D1::Point2F(x0 + 8.8f * d, cy - 2.7f * d), D2D1::Point2F(x0 + 13.4f * d, cy + 2.7f * d), brush, 1.5f * d, strokeSt);
            rt->DrawLine(D2D1::Point2F(x0 + 13.4f * d, cy - 2.7f * d), D2D1::Point2F(x0 + 8.8f * d, cy + 2.7f * d), brush, 1.5f * d, strokeSt);
        } else {
            drawArc(factory, strokeSt, rt, x0 + 6.2f * d, cy, 4.2f * d, -42.0f, 84.0f, 1.45f * d, brush);
            if (volPct > 35) drawArc(factory, strokeSt, rt, x0 + 6.2f * d, cy, 6.8f * d, -44.0f, 88.0f, 1.45f * d, brush);
            if (volPct > 72) drawArc(factory, strokeSt, rt, x0 + 6.2f * d, cy, 9.3f * d, -44.0f, 88.0f, 1.45f * d, brush);
        }
    }

    void drawSunIcon(ID2D1StrokeStyle* strokeSt, ID2D1RenderTarget* rt, float cx, float cy, float d, ID2D1Brush* brush) {
        const float kPi = 3.14159265358979323846f;
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 3.7f * d, 3.7f * d), brush);
        for (int i = 0; i < 8; ++i) {
            const float a = static_cast<float>(i) * (kPi * 0.25f);
            rt->DrawLine(
                D2D1::Point2F(cx + std::cos(a) * 5.5f * d, cy + std::sin(a) * 5.5f * d),
                D2D1::Point2F(cx + std::cos(a) * 7.5f * d, cy + std::sin(a) * 7.5f * d),
                brush, 1.45f * d, strokeSt);
        }
    }

    void drawSearchIcon(ID2D1RenderTarget* rt, float cx, float cy, float d, ID2D1Brush* brush) {
        const float lx = cx - 1.5f * d;
        const float ly = cy - 1.5f * d;
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(lx, ly), 5.0f * d, 5.0f * d), brush, 1.65f * d);
        rt->DrawLine(D2D1::Point2F(lx + 3.5f * d, ly + 3.5f * d), D2D1::Point2F(cx + 6.0f * d, cy + 6.0f * d),
            brush, 1.8f * d, roundStroke.Get());
    }

    void drawControlCenterIcon(ID2D1RenderTarget* rt, float cx, float cy, float d, ID2D1Brush* brush) {
        const D2D1_ROUNDED_RECT topTrack = D2D1::RoundedRect(
            D2D1::RectF(cx - 7.8f * d, cy - 6.2f * d, cx + 7.8f * d, cy - 0.7f * d), 2.75f * d, 2.75f * d);
        const D2D1_ROUNDED_RECT botTrack = D2D1::RoundedRect(
            D2D1::RectF(cx - 7.8f * d, cy + 0.7f * d, cx + 7.8f * d, cy + 6.2f * d), 2.75f * d, 2.75f * d);
        rt->DrawRoundedRectangle(topTrack, brush, 1.35f * d);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 4.2f * d, cy - 3.45f * d), 1.85f * d, 1.85f * d), brush);
        rt->DrawRoundedRectangle(botTrack, brush, 1.35f * d);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 4.2f * d, cy + 3.45f * d), 1.85f * d, 1.85f * d), brush);
    }

    void drawStageManagerIcon(ID2D1RenderTarget* rt, float cx, float cy, float d, bool active, ID2D1Brush* brush, ID2D1Brush* dimBrush) {
        ID2D1Brush* b = active ? brush : dimBrush;
        const float left = cx - 8.4f * d;
        for (int row = 0; row < 3; ++row) {
            const float y0 = cy - 6.4f * d + static_cast<float>(row) * 4.6f * d;
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(left, y0, left + 3.8f * d, y0 + 3.1f * d), 0.8f * d, 0.8f * d), b);
        }
        rt->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(left + 5.6f * d, cy - 6.3f * d, left + 16.8f * d, cy + 6.3f * d), 2.1f * d, 2.1f * d),
            b, 1.45f * d);
        if (active) {
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(left + 7.6f * d, cy - 4.2f * d, left + 14.8f * d, cy + 4.2f * d), 1.0f * d, 1.0f * d),
                b);
        }
    }

    void drawBatteryIcon(
        ID2D1RenderTarget* rt, const RectF& rc, float d, const core::TopBarMetrics& m,
        ID2D1Brush* fg, ID2D1Brush* dimFg, ID2D1Brush* pctTxtBrush,
        ID2D1Brush* greenBrush, ID2D1Brush* redBrush) {
        const float cy = (rc.top + rc.bottom) * 0.5f;
        if (!m.hasBattery) {
            // Desktop AC: slim clean Apple plug glyph centered in item rect
            const float cx = (rc.left + rc.right) * 0.5f;
            rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 4.8f * d, cy - 3.6f * d, cx + 4.8f * d, cy + 2.4f * d), 1.8f * d, 1.8f * d), fg, 1.4f * d);
            rt->DrawLine(D2D1::Point2F(cx - 2.4f * d, cy - 6.2f * d), D2D1::Point2F(cx - 2.4f * d, cy - 3.6f * d), fg, 1.4f * d, roundStroke.Get());
            rt->DrawLine(D2D1::Point2F(cx + 2.4f * d, cy - 6.2f * d), D2D1::Point2F(cx + 2.4f * d, cy - 3.6f * d), fg, 1.4f * d, roundStroke.Get());
            rt->DrawLine(D2D1::Point2F(cx, cy + 2.4f * d), D2D1::Point2F(cx, cy + 6.2f * d), fg, 1.45f * d, roundStroke.Get());
            return;
        }
        const float bx1 = rc.right - 3.2f * d;
        const float bx0 = bx1 - 21.0f * d;
        const float by0 = cy - 5.4f * d;
        const float by1 = cy + 5.4f * d;
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx0, by0, bx1, by1), 2.5f * d, 2.5f * d), dimFg, 1.3f * d);
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx1 + 0.8f * d, cy - 1.9f * d, bx1 + 2.4f * d, cy + 1.9f * d), 0.8f * d, 0.8f * d), dimFg);
        const float frac = std::clamp(static_cast<float>(m.batteryPercent) / 100.0f, 0.08f, 1.0f);
        const float inPad = 1.9f * d;
        const float fillR = (bx0 + inPad) + (bx1 - bx0 - inPad * 2.0f) * frac;
        ID2D1Brush* fillBrush = fg;
        if (m.acOnline && greenBrush) {
            fillBrush = greenBrush;
        } else if (m.batteryPercent <= 18 && redBrush) {
            fillBrush = redBrush;
        }
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(bx0 + inPad, by0 + inPad, fillR, by1 - inPad), 1.1f * d, 1.1f * d),
            fillBrush);
        if (texts.barSmall && bx0 - rc.left >= 16.0f * d) {
            wchar_t pct[16]{};
            const int pctLen = std::swprintf(pct, std::size(pct), L"%d%%", m.batteryPercent);
            if (pctLen > 0) {
                const D2D1_RECT_F tr = D2D1::RectF(rc.left, rc.top, bx0 - 3.5f * d, rc.bottom);
                texts.barSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                rt->DrawText(pct, static_cast<UINT32>(pctLen), texts.barSmall.Get(), tr, pctTxtBrush);
                texts.barSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }
    }

    void drawBarScene(
        ID2D1RenderTarget* rt,
        BarBrushCache& brushes,
        std::unordered_map<std::wstring, CachedBitmapEntry>& trayBmpCache,
        const core::TopBarController& ctrl,
        const std::vector<TrayAppRecord>& trayApps,
        int w, int h, bool acrylicOn) {
        const float d = ctrl.dpiScale();
        const bool darkText = ctrl.useDarkForeground();
        (void)w;
        (void)acrylicOn;
        ensureTextFormats(d);
        brushes.ensure(rt, darkText);
        if (!brushes.fg || !brushes.dim) return;

        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        ComPtr<ID2D1DeviceContext> dc;
        rt->QueryInterface(IID_PPV_ARGS(&dc));

        ID2D1Brush* fgBrush = brushes.fg.Get();
        ID2D1Brush* dimBrush = brushes.dim.Get();
        ID2D1Brush* hoverBrush = brushes.hover.Get();
        ID2D1Brush* activeBrush = brushes.active.Get();
        ID2D1Brush* alertBrush = brushes.alert.Get();
        ID2D1Brush* shadowBrush = brushes.shadow.Get();
        ID2D1Brush* hitBrush = brushes.hit.Get();

        auto paintCapsule = [&](const RectF& r, bool hov, bool act, bool isPrimaryApp = false) {
            // Always prime the full hit rectangle with faint 3/255 alpha so layered WS_EX_LAYERED hit-testing
            // never falls through top/bottom margins or rounded corners onto popups below.
            if (hitBrush && r.height() > 1.0f && r.width() > 1.0f) {
                rt->FillRectangle(d2Rect(r), hitBrush);
            }
            if (!hov && (!act || isPrimaryApp)) {
                return;
            }
            const RectF pill{ r.left + 1.0f * d, r.top + 2.5f * d, r.right - 1.0f * d, r.bottom - 2.5f * d };
            const float rad = 6.5f * d;
            ID2D1Brush* fillB = act ? activeBrush : hoverBrush;
            ID2D1Brush* rimB = act ? brushes.rimActive.Get() : brushes.rimHover.Get();
            if (auto sq = glass_ui::buildSquirclePath(d2dFactory.Get(), pill, rad, 1.56f, 3.6f)) {
                if (fillB) rt->FillGeometry(sq.Get(), fillB);
                if (rimB) rt->DrawGeometry(sq.Get(), rimB, 0.75f * d);
            } else if (fillB) {
                rt->FillRoundedRectangle(d2Rounded(pill, rad), fillB);
            }
        };

        auto drawBarText = [&](std::wstring_view txt, IDWriteTextFormat* fmt, const D2D1_RECT_F& rc, ID2D1Brush* b) {
            if (!fmt || !b || txt.empty()) return;
            if (shadowBrush) {
                const D2D1_RECT_F sRc = D2D1::RectF(rc.left, rc.top + 0.75f * d, rc.right, rc.bottom + 0.75f * d);
                rt->DrawText(txt.data(), static_cast<UINT32>(txt.size()), fmt, sRc, shadowBrush);
            }
            rt->DrawText(txt.data(), static_cast<UINT32>(txt.size()), fmt, rc, b);
        };

        // 1. Left items: Apple logo + App name or Explorer desktop menu items
        for (const auto& item : ctrl.leftItems()) {
            const bool isStaticActive = (item.id == core::TopBarHitId::ActiveAppName || item.id == core::TopBarHitId::DesktopMenu0);
            paintCapsule(item.rect, ctrl.hoveredBarItem() == item.id, item.active && !isStaticActive);
            const float cx = (item.rect.left + item.rect.right) * 0.5f;
            const float cy = (item.rect.top + item.rect.bottom) * 0.5f;
            if (item.id == core::TopBarHitId::SystemMenu) {
                if (shadowBrush) {
                    drawAppleLogo(rt, cx, cy + 0.75f * d, 16.5f, d, shadowBrush);
                }
                drawAppleLogo(rt, cx, cy, 16.5f, d, fgBrush);
            } else {
                IDWriteTextFormat* fmt = (item.id == core::TopBarHitId::ActiveAppName || item.id == core::TopBarHitId::DesktopMenu0)
                    ? texts.appBold.Get() : texts.barRegular.Get();
                drawBarText(item.primaryText, fmt, d2Rect(item.rect), fgBrush);
            }
        }

        // 2. Tray Apps Area (moved from bottom overflow drawer onto menu bar right-center)
        for (const auto& tb : ctrl.trayItems()) {
            const bool hov = (!tb.isOverflowToggle && ctrl.hoveredTrayIndex() == tb.trayIndex) ||
                (tb.isOverflowToggle && (ctrl.hoveredTrayIndex() == -1 || ctrl.hoveredBarItem() == core::TopBarHitId::TrayOverflowToggle));
            paintCapsule(tb.rect, hov, tb.active);
            const float cx = (tb.rect.left + tb.rect.right) * 0.5f;
            const float cy = (tb.rect.top + tb.rect.bottom) * 0.5f;
            if (tb.isOverflowToggle) {
                // Sleek macOS "..." pill button to view/expand all tray drawer apps
                for (int k = -1; k <= 1; ++k) {
                    if (shadowBrush) {
                        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + static_cast<float>(k) * 4.4f * d, cy + 0.75f * d), 1.45f * d, 1.45f * d), shadowBrush);
                    }
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + static_cast<float>(k) * 4.4f * d, cy), 1.45f * d, 1.45f * d), fgBrush);
                }
            } else if (tb.trayIndex >= 0 && static_cast<size_t>(tb.trayIndex) < trayApps.size()) {
                ID2D1Bitmap* bmp = cachedTrayBitmap(rt, trayBmpCache, trayApps[static_cast<size_t>(tb.trayIndex)]);
                if (bmp) {
                    const float side = std::round(std::min(static_cast<float>(h) - 5.0f * d, 19.5f * d));
                    const D2D1_RECT_F dst = D2D1::RectF(cx - side * 0.5f, cy - side * 0.5f, cx + side * 0.5f, cy + side * 0.5f);
                    drawBitmapCrisp(rt, dc.Get(), bmp, dst, 0.98f);
                } else if (texts.microBadge) {
                    const std::wstring_view ch = tb.app.displayName.empty()
                        ? std::wstring_view(L"?")
                        : std::wstring_view(tb.app.displayName).substr(0, 1);
                    drawBarText(ch, texts.microBadge.Get(), d2Rect(tb.rect), fgBrush);
                }
            }
        }
        if (ctrl.hasTraySeparator() && ctrl.traySeparatorX() > 0.0f) {
            const float sx = std::round(ctrl.traySeparatorX());
            rt->DrawLine(D2D1::Point2F(sx, 5.5f * d), D2D1::Point2F(sx, static_cast<float>(h) - 5.5f * d),
                dimBrush, 1.15f);
        }

        // 3. Right Apple System Icons & Clock
        const auto& m = ctrl.metrics();
        for (const auto& item : ctrl.rightItems()) {
            const auto itemPop = core::TopBarController::popupKindForBarHit(item.id);
            const bool popupOpenForItem = (itemPop != core::TopBarPopupKind::None && ctrl.openPopup() == itemPop);
            const bool showActivePill = popupOpenForItem ||
                (item.active && item.id != core::TopBarHitId::StageDeckToggle &&
                 item.id != core::TopBarHitId::WifiMenu && item.id != core::TopBarHitId::BluetoothMenu);
            paintCapsule(item.rect, ctrl.hoveredBarItem() == item.id, showActivePill);
            const float cx = (item.rect.left + item.rect.right) * 0.5f;
            const float cy = (item.rect.top + item.rect.bottom) * 0.5f;

            switch (item.id) {
            case core::TopBarHitId::MediaPrev: {
                rt->DrawLine(D2D1::Point2F(cx - 5.2f * d, cy - 3.8f * d), D2D1::Point2F(cx - 5.2f * d, cy + 3.8f * d), fgBrush, 1.55f * d, roundStroke.Get());
                ComPtr<ID2D1PathGeometry> g;
                if (SUCCEEDED(d2dFactory->CreatePathGeometry(&g)) && g) {
                    ComPtr<ID2D1GeometrySink> sk;
                    if (SUCCEEDED(g->Open(&sk)) && sk) {
                        sk->BeginFigure(D2D1::Point2F(cx - 3.8f * d, cy), D2D1_FIGURE_BEGIN_FILLED);
                        sk->AddLine(D2D1::Point2F(cx + 0.9f * d, cy - 3.8f * d));
                        sk->AddLine(D2D1::Point2F(cx + 0.9f * d, cy + 3.8f * d));
                        sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                        sk->BeginFigure(D2D1::Point2F(cx + 0.9f * d, cy), D2D1_FIGURE_BEGIN_FILLED);
                        sk->AddLine(D2D1::Point2F(cx + 5.7f * d, cy - 3.8f * d));
                        sk->AddLine(D2D1::Point2F(cx + 5.7f * d, cy + 3.8f * d));
                        sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                        sk->Close();
                        rt->FillGeometry(g.Get(), fgBrush);
                    }
                }
                break;
            }
            case core::TopBarHitId::MediaPlayPause:
                if (m.mediaPlaying) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 4.0f * d, cy - 4.6f * d, cx - 1.2f * d, cy + 4.6f * d), 0.6f * d, 0.6f * d), fgBrush);
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 1.2f * d, cy - 4.6f * d, cx + 4.0f * d, cy + 4.6f * d), 0.6f * d, 0.6f * d), fgBrush);
                } else {
                    ComPtr<ID2D1PathGeometry> g;
                    if (SUCCEEDED(d2dFactory->CreatePathGeometry(&g)) && g) {
                        ComPtr<ID2D1GeometrySink> sk;
                        if (SUCCEEDED(g->Open(&sk)) && sk) {
                            sk->BeginFigure(D2D1::Point2F(cx - 3.8f * d, cy - 4.8f * d), D2D1_FIGURE_BEGIN_FILLED);
                            sk->AddLine(D2D1::Point2F(cx + 4.8f * d, cy));
                            sk->AddLine(D2D1::Point2F(cx - 3.8f * d, cy + 4.8f * d));
                            sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                            sk->Close();
                            rt->FillGeometry(g.Get(), fgBrush);
                        }
                    }
                }
                break;
            case core::TopBarHitId::MediaNext: {
                rt->DrawLine(D2D1::Point2F(cx + 5.2f * d, cy - 3.8f * d), D2D1::Point2F(cx + 5.2f * d, cy + 3.8f * d), fgBrush, 1.55f * d, roundStroke.Get());
                ComPtr<ID2D1PathGeometry> g;
                if (SUCCEEDED(d2dFactory->CreatePathGeometry(&g)) && g) {
                    ComPtr<ID2D1GeometrySink> sk;
                    if (SUCCEEDED(g->Open(&sk)) && sk) {
                        sk->BeginFigure(D2D1::Point2F(cx - 5.7f * d, cy - 3.8f * d), D2D1_FIGURE_BEGIN_FILLED);
                        sk->AddLine(D2D1::Point2F(cx - 0.9f * d, cy));
                        sk->AddLine(D2D1::Point2F(cx - 5.7f * d, cy + 3.8f * d));
                        sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                        sk->BeginFigure(D2D1::Point2F(cx - 0.9f * d, cy - 3.8f * d), D2D1_FIGURE_BEGIN_FILLED);
                        sk->AddLine(D2D1::Point2F(cx + 3.8f * d, cy));
                        sk->AddLine(D2D1::Point2F(cx - 0.9f * d, cy + 3.8f * d));
                        sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                        sk->Close();
                        rt->FillGeometry(g.Get(), fgBrush);
                    }
                }
                break;
            }
            case core::TopBarHitId::StageDeckToggle:
                drawStageManagerIcon(rt, cx, cy, d, m.stagingEnabled, fgBrush, dimBrush);
                break;
            case core::TopBarHitId::ImeIndicator: {
                const float side = 18.0f * d;
                const D2D1_ROUNDED_RECT imePill = D2D1::RoundedRect(
                    D2D1::RectF(cx - side * 0.5f, cy - side * 0.5f, cx + side * 0.5f, cy + side * 0.5f), 4.0f * d, 4.0f * d);
                rt->DrawRoundedRectangle(imePill, dimBrush, 1.3f * d);
                drawBarText(item.primaryText, texts.barSmall.Get(), d2Rect(item.rect), fgBrush);
                break;
            }
            case core::TopBarHitId::NetSpeed: {
                const float midY = cy;
                if (texts.microBadge) {
                    texts.microBadge->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                    rt->DrawText(item.primaryText.c_str(), static_cast<UINT32>(item.primaryText.size()),
                        texts.microBadge.Get(), D2D1::RectF(item.rect.left, item.rect.top + 1.5f * d, item.rect.right - 2.0f * d, midY + 1.0f), fgBrush);
                    rt->DrawText(item.secondaryText.c_str(), static_cast<UINT32>(item.secondaryText.size()),
                        texts.microBadge.Get(), D2D1::RectF(item.rect.left, midY - 1.0f, item.rect.right - 2.0f * d, item.rect.bottom - 1.5f * d), dimBrush);
                    texts.microBadge->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                }
                break;
            }
            case core::TopBarHitId::ResourceMonitor: {
                // Clean Apple-style micro equalizer bars + high-usage red alert pill (replaces cluttered stacked letters)
                if (item.alertHighlight) {
                    const RectF aPill{ item.rect.left + 1.0f * d, item.rect.top + 3.5f * d, item.rect.right - 1.0f * d, item.rect.bottom - 3.5f * d };
                    if (alertBrush) rt->FillRoundedRectangle(d2Rounded(aPill, 5.5f * d), alertBrush);
                    if (texts.barSmall && brushes.white) {
                        rt->DrawText(item.primaryText.c_str(), static_cast<UINT32>(item.primaryText.size()),
                            texts.barSmall.Get(), d2Rect(aPill), brushes.white.Get());
                    }
                } else {
                    const int vals[3] = { m.ssdPercent, m.memPercent, m.cpuPercent };
                    const float maxH = 13.0f * d;
                    const float barW = 3.1f * d;
                    const float step = 5.2f * d;
                    const float xStart = cx - step;
                    const float baseBot = cy + 6.5f * d;
                    for (int bi = 0; bi < 3; ++bi) {
                        const float x0 = xStart + static_cast<float>(bi) * step - barW * 0.5f;
                        const float frac = std::clamp(static_cast<float>(vals[bi]) / 100.0f, 0.16f, 1.0f);
                        rt->FillRoundedRectangle(
                            D2D1::RoundedRect(D2D1::RectF(x0, baseBot - maxH, x0 + barW, baseBot), 1.4f * d, 1.4f * d),
                            dimBrush);
                        rt->FillRoundedRectangle(
                            D2D1::RoundedRect(D2D1::RectF(x0, baseBot - maxH * frac, x0 + barW, baseBot), 1.4f * d, 1.4f * d),
                            fgBrush);
                    }
                }
                break;
            }
            case core::TopBarHitId::BluetoothMenu:
                drawBluetoothIcon(d2dFactory.Get(), roundStroke.Get(), rt, cx, cy, d, m.bluetoothEnabled ? fgBrush : dimBrush);
                break;
            case core::TopBarHitId::WifiMenu:
                drawWifiIcon(d2dFactory.Get(), roundStroke.Get(), rt, cx, cy, d, m.wifiConnected, m.wifiSignalPercent, fgBrush, dimBrush);
                break;
            case core::TopBarHitId::DisplayMenu:
                drawSunIcon(roundStroke.Get(), rt, cx, cy, d, fgBrush);
                break;
            case core::TopBarHitId::PowerMenu:
                drawBatteryIcon(rt, item.rect, d, m, fgBrush, dimBrush, fgBrush, brushes.batteryGreen.Get(), brushes.batteryRed.Get());
                break;
            case core::TopBarHitId::VolumeMenu:
                drawVolumeIcon(d2dFactory.Get(), roundStroke.Get(), rt, cx, cy, d, m.volumeMuted, m.volumePercent, fgBrush, dimBrush);
                break;
            case core::TopBarHitId::SearchAction:
                drawSearchIcon(rt, cx, cy, d, fgBrush);
                break;
            case core::TopBarHitId::ControlCenter:
                drawControlCenterIcon(rt, cx, cy, d, fgBrush);
                break;
            case core::TopBarHitId::ClockCalendar: {
                if (item.secondaryText.empty()) {
                    drawBarText(item.primaryText, texts.barRegular.Get(), d2Rect(item.rect), fgBrush);
                } else {
                    const std::wstring clockLine = item.secondaryText + L"  " + item.primaryText;
                    drawBarText(clockLine, texts.barRegular.Get(), d2Rect(item.rect), fgBrush);
                }
                break;
            }
            default:
                drawBarText(item.primaryText, texts.barRegular.Get(), d2Rect(item.rect), fgBrush);
                break;
            }
        }

        const HRESULT endHr = rt->EndDraw();
        if (endHr == D2DERR_RECREATE_TARGET) {
            brushes.reset();
            trayBmpCache.clear();
        }
    }

    void drawCapsuleSlider(
        ID2D1Factory* factory,
        ID2D1StrokeStyle* strokeSt,
        ID2D1RenderTarget* rt,
        const PopupBrushCache& brushes,
        const RectF& sliderScreenRect,
        float ox, float oy, float d,
        int percent, bool isDisplay, bool enabled = true) {
        const RectF r = offsetRect(sliderScreenRect, ox, oy);
        const float radius = r.height() * 0.5f;
        if (brushes.sliderTrack) rt->FillRoundedRectangle(d2Rounded(r, radius), brushes.sliderTrack.Get());
        if (brushes.sliderBorder) rt->DrawRoundedRectangle(d2Rounded(r, radius), brushes.sliderBorder.Get(), 0.85f * d);
        const float frac = enabled ? std::clamp(static_cast<float>(percent) / 100.0f, 0.0f, 1.0f) : 0.0f;
        const float minKnobW = r.height();
        const float fillW = minKnobW + std::max(0.0f, r.width() - minKnobW) * frac;
        const RectF fillRc{ r.left, r.top, std::min(r.right, r.left + fillW), r.bottom };
        ID2D1Brush* fillBr = enabled ? brushes.sliderFill.Get() : brushes.inactiveCircleB.Get();
        if (fillBr) rt->FillRoundedRectangle(d2Rounded(fillRc, radius), fillBr);
        if (enabled && brushes.sliderTopGlint && fillRc.width() > radius * 1.4f) {
            rt->DrawLine(
                D2D1::Point2F(fillRc.left + radius * 0.65f, fillRc.top + 1.0f * d),
                D2D1::Point2F(fillRc.right - radius * 0.65f, fillRc.top + 1.0f * d),
                brushes.sliderTopGlint.Get(), 0.75f * d, strokeSt);
        }
        if (enabled && brushes.sliderThumbShadow) {
            const float thumbCx = fillRc.right - radius;
            const float thumbCy = (r.top + r.bottom) * 0.5f;
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(thumbCx, thumbCy), radius - 0.5f, radius - 0.5f), brushes.sliderThumbShadow.Get(), 0.8f * d);
        }

        const float iconCx = r.left + radius;
        const float iconCy = (r.top + r.bottom) * 0.5f;
        ID2D1Brush* glyphBr = enabled ? brushes.darkFg.Get() : brushes.textSec.Get();
        if (glyphBr) {
            if (isDisplay) {
                drawSunIcon(strokeSt, rt, iconCx, iconCy, d * 0.85f, glyphBr);
            } else {
                drawVolumeIcon(factory, strokeSt, rt, iconCx, iconCy, d * 0.82f, percent == 0, percent, glyphBr, glyphBr);
            }
        }
    }

    void drawGlassSquirclePanel(
        ID2D1Factory* factory,
        ID2D1StrokeStyle* strokeSt,
        ID2D1RenderTarget* rt,
        const RectF& rc,
        float radiusPx,
        bool darkTheme,
        bool glassBacked,
        float d,
        ID2D1Brush* overrideFill = nullptr,
        ID2D1Brush* overrideRim = nullptr,
        bool highlightTop = true) {
        ComPtr<ID2D1LinearGradientBrush> glassGradFill, glassGradRim;
        ID2D1Brush* fillBr = overrideFill;
        ID2D1Brush* rimBr = overrideRim;

        if (!fillBr) {
            const std::array<D2D1_GRADIENT_STOP, 3> fillStops = darkTheme
                ? std::array<D2D1_GRADIENT_STOP, 3>{
                    D2D1::GradientStop(0.0f, glass_ui::rgbaF(255, 255, 255, glassBacked ? 0.16f : 0.19f)),
                    D2D1::GradientStop(0.45f, glass_ui::rgbaF(232, 240, 255, glassBacked ? 0.07f : 0.10f)),
                    D2D1::GradientStop(1.0f, glass_ui::rgbaF(180, 196, 225, glassBacked ? 0.04f : 0.08f))
                }
                : std::array<D2D1_GRADIENT_STOP, 3>{
                    D2D1::GradientStop(0.0f, glass_ui::rgbaF(255, 255, 255, glassBacked ? 0.58f : 0.72f)),
                    D2D1::GradientStop(0.55f, glass_ui::rgbaF(248, 251, 255, glassBacked ? 0.34f : 0.52f)),
                    D2D1::GradientStop(1.0f, glass_ui::rgbaF(232, 240, 252, glassBacked ? 0.22f : 0.42f))
                };
            ComPtr<ID2D1GradientStopCollection> sc;
            if (SUCCEEDED(rt->CreateGradientStopCollection(fillStops.data(), 3, &sc)) && sc) {
                rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(rc.left, rc.top),
                        D2D1::Point2F(rc.left + rc.width() * 0.45f, rc.bottom)),
                    sc.Get(), &glassGradFill);
                fillBr = glassGradFill.Get();
            }
        }
        if (!rimBr) {
            const D2D1_GRADIENT_STOP rimStops[3] = {
                D2D1::GradientStop(0.0f, glass_ui::rgbaF(255, 255, 255, darkTheme ? 0.56f : 0.94f)),
                D2D1::GradientStop(0.42f, glass_ui::rgbaF(220, 236, 255, darkTheme ? 0.24f : 0.62f)),
                D2D1::GradientStop(1.0f, glass_ui::rgbaF(255, 255, 255, darkTheme ? 0.14f : 0.44f)),
            };
            ComPtr<ID2D1GradientStopCollection> rsc;
            if (SUCCEEDED(rt->CreateGradientStopCollection(rimStops, 3, &rsc)) && rsc) {
                rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(rc.left, rc.top),
                        D2D1::Point2F(rc.left, rc.bottom)),
                    rsc.Get(), &glassGradRim);
                rimBr = glassGradRim.Get();
            }
        }

        const float strokeW = 0.90f * d;
        if (auto sq = glass_ui::buildSquirclePath(factory, rc, radiusPx, 1.58f, 3.6f)) {
            if (fillBr) rt->FillGeometry(sq.Get(), fillBr);
            if (rimBr) rt->DrawGeometry(sq.Get(), rimBr, strokeW);
        } else {
            if (fillBr) rt->FillRoundedRectangle(d2Rounded(rc, radiusPx), fillBr);
            if (rimBr) rt->DrawRoundedRectangle(d2Rounded(rc, radiusPx), rimBr, strokeW);
        }
        if (highlightTop && rc.width() > radiusPx * 1.6f) {
            ComPtr<ID2D1LinearGradientBrush> topGlint;
            const D2D1_GRADIENT_STOP gStops[3] = {
                D2D1::GradientStop(0.0f, glass_ui::rgbaF(255, 255, 255, 0.0f)),
                D2D1::GradientStop(0.5f, glass_ui::rgbaF(255, 255, 255, darkTheme ? 0.42f : 0.85f)),
                D2D1::GradientStop(1.0f, glass_ui::rgbaF(255, 255, 255, 0.0f)),
            };
            ComPtr<ID2D1GradientStopCollection> gsc;
            if (SUCCEEDED(rt->CreateGradientStopCollection(gStops, 3, &gsc)) && gsc) {
                rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(rc.left + radiusPx * 0.55f, rc.top),
                        D2D1::Point2F(rc.right - radiusPx * 0.55f, rc.top)),
                    gsc.Get(), &topGlint);
                if (topGlint) {
                    rt->DrawLine(
                        D2D1::Point2F(rc.left + radiusPx * 0.65f, rc.top + 0.95f * d),
                        D2D1::Point2F(rc.right - radiusPx * 0.65f, rc.top + 0.95f * d),
                        topGlint.Get(), 0.85f * d, strokeSt);
                }
            }
        }
    }

    void drawPopupScene(
        ID2D1RenderTarget* rt,
        ID2D1Factory* factory,
        ID2D1StrokeStyle* strokeSt,
        PopupBrushCache& brushes,
        std::unordered_map<std::wstring, CachedBitmapEntry>& trayBmpCache,
        const core::TopBarController& ctrl,
        const std::vector<TrayAppRecord>& trayApps,
        int originPadPx, int cw, int ch, bool glassBacked) {
        const auto& layout = ctrl.popupLayout();
        if (layout.kind == core::TopBarPopupKind::None) return;

        const float d = ctrl.dpiScale();
        const bool darkTheme = !ctrl.useDarkForeground();
        ensureTextFormats(d);
        if (!factory) factory = d2dFactory.Get();
        if (!strokeSt) strokeSt = roundStroke.Get();

        const float pf = static_cast<float>(originPadPx);
        const float ox = pf - layout.bounds.left;
        const float oy = pf - layout.bounds.top;
        const RectF cardRect{ pf, pf, pf + layout.bounds.width(), pf + layout.bounds.height() };

        struct ScopedRtDraw {
            ID2D1RenderTarget* target;
            PopupBrushCache* brushes;
            std::unordered_map<std::wstring, CachedBitmapEntry>* cache;
            bool own;
            ~ScopedRtDraw() {
                if (own && target) {
                    const HRESULT hr = target->EndDraw();
                    if (hr == D2DERR_RECREATE_TARGET) {
                        if (brushes) brushes->reset();
                        if (cache) cache->clear();
                    }
                }
            }
        } scopedDraw{ rt, &brushes, &trayBmpCache, !glassBacked };
        if (!glassBacked) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        }
        ComPtr<ID2D1DeviceContext> dc;
        rt->QueryInterface(IID_PPV_ARGS(&dc));

        brushes.ensure(rt, darkTheme, glassBacked);
        ID2D1Brush* cardBg = brushes.cardBg.Get();
        ID2D1Brush* cardRim = brushes.cardRim.Get();
        ID2D1Brush* subCardHovBg = brushes.subCardHovBg.Get();
        ID2D1Brush* subCardRim = brushes.subCardRim.Get();
        ID2D1Brush* topSpecRim = brushes.topSpecRim.Get();
        ID2D1Brush* textPri = brushes.textPri.Get();
        ID2D1Brush* textSec = brushes.textSec.Get();
        ID2D1Brush* textShadow = brushes.textShadow.Get();
        ID2D1Brush* accentBlue = brushes.accentBlue.Get();
        ID2D1Brush* accentGlow = brushes.accentGlow.Get();
        ID2D1Brush* appleRed = brushes.appleRed.Get();
        ID2D1Brush* indigoB = brushes.indigoB.Get();
        ID2D1Brush* dividerB = brushes.dividerB.Get();
        ID2D1Brush* whiteB = brushes.whiteB.Get();
        ID2D1Brush* inactiveCircleB = brushes.inactiveCircleB.Get();
        if (!textPri || !textSec || !whiteB) return;

        // In software fallback mode (GPU pipeline unavailable), draw Apple Squircle glass shell + shadow.
        if (!glassBacked) {
            const float cardRad = std::min(22.0f * d, std::min(cardRect.width(), cardRect.height()) * 0.36f);
            if (originPadPx > 0) {
                ComPtr<ID2D1SolidColorBrush> sh1, sh2;
                rt->CreateSolidColorBrush(rgba(0, 0, 0, 0.09f), &sh1);
                rt->CreateSolidColorBrush(rgba(0, 0, 0, 0.13f), &sh2);
                const RectF sOuter{ cardRect.left - 5.0f * d, cardRect.top - 1.0f * d, cardRect.right + 5.0f * d, cardRect.bottom + 8.0f * d };
                const RectF sInner{ cardRect.left - 2.0f * d, cardRect.top, cardRect.right + 2.0f * d, cardRect.bottom + 4.0f * d };
                if (sh1) {
                    if (auto sqO = glass_ui::buildSquirclePath(d2dFactory.Get(), sOuter, cardRad + 3.0f * d, 1.60f, 3.8f)) {
                        rt->FillGeometry(sqO.Get(), sh1.Get());
                    }
                }
                if (sh2) {
                    if (auto sqI = glass_ui::buildSquirclePath(d2dFactory.Get(), sInner, cardRad + 1.5f * d, 1.60f, 3.8f)) {
                        rt->FillGeometry(sqI.Get(), sh2.Get());
                    }
                }
            }
            if (auto sqC = glass_ui::buildSquirclePath(d2dFactory.Get(), cardRect, cardRad, 1.60f, 3.8f)) {
                if (cardBg) rt->FillGeometry(sqC.Get(), cardBg);
                if (cardRim) rt->DrawGeometry(sqC.Get(), cardRim, 1.2f * d);
            } else {
                if (cardBg) rt->FillRoundedRectangle(d2Rounded(cardRect, cardRad), cardBg);
                if (cardRim) rt->DrawRoundedRectangle(d2Rounded(cardRect, cardRad), cardRim, 1.2f * d);
            }
        }
        (void)cw;
        (void)ch;

        auto drawTxt = [&](std::wstring_view s, IDWriteTextFormat* fmt, const D2D1_RECT_F& rc, ID2D1Brush* b) {
            if (!fmt || !b || s.empty()) return;
            if (darkTheme && textShadow) {
                const D2D1_RECT_F sr = D2D1::RectF(rc.left, rc.top + 0.85f * d, rc.right, rc.bottom + 0.85f * d);
                rt->DrawText(s.data(), static_cast<UINT32>(s.size()), fmt, sr, textShadow);
            }
            rt->DrawText(s.data(), static_cast<UINT32>(s.size()), fmt, rc, b);
        };

        const float padX = std::round(12.0f * d);
        const float headerH = std::round(30.0f * d);
        const int hoveredRow = ctrl.hoveredPopupRow();

        if (layout.kind == core::TopBarPopupKind::ControlCenter) {
            const float pad = std::round(12.0f * d);
            const float gap = std::round(8.0f * d);
            const float colW = (layout.bounds.width() - pad * 2.0f - gap) * 0.5f;
            const float cardRadSub = 15.0f * d;

            // Left 3-row connectivity Bento Liquid Glass sub-card
            const float connTop = (layout.rows.size() >= 1) ? (offsetRect(layout.rows[0].rect, ox, oy).top) : (cardRect.top + pad);
            const float connBot = (layout.rows.size() >= 3) ? (offsetRect(layout.rows[2].rect, ox, oy).bottom) : (connTop + 108.0f * d);
            const RectF connBox{ cardRect.left + pad, connTop, cardRect.left + pad + colW, connBot };
            drawGlassSquirclePanel(factory, strokeSt, rt, connBox, cardRadSub, darkTheme, glassBacked, d);

            for (size_t i = 0; i < layout.rows.size(); ++i) {
                const auto& r = layout.rows[i];
                const RectF lr = offsetRect(r.rect, ox, oy);
                const bool hov = (static_cast<int>(i) == hoveredRow);

                if (r.style == core::TopBarRowStyle::BentoWifiTile ||
                    r.style == core::TopBarRowStyle::BentoBluetoothTile ||
                    r.style == core::TopBarRowStyle::BentoStageTile) {
                    if (hov) {
                        const RectF hPill{ lr.left + 4.0f * d, lr.top + 2.5f * d, lr.right - 4.0f * d, lr.bottom - 2.5f * d };
                        drawGlassSquirclePanel(factory, strokeSt, rt, hPill, 10.0f * d, darkTheme, glassBacked, d, subCardHovBg, topSpecRim, false);
                    }
                    const float cR = 12.5f * d;
                    const float cX = lr.left + 8.0f * d + cR;
                    const float cY = (lr.top + lr.bottom) * 0.5f;
                    ID2D1Brush* circleBg = r.checked
                        ? ((r.style == core::TopBarRowStyle::BentoStageTile) ? indigoB : accentBlue)
                        : inactiveCircleB;
                    if (circleBg) rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cX, cY), cR, cR), circleBg);

                    ID2D1Brush* symB = r.checked ? whiteB : textPri;
                    if (r.style == core::TopBarRowStyle::BentoWifiTile) {
                        drawWifiIcon(factory, strokeSt, rt, cX, cY, d * 0.65f, true, 100, symB, symB);
                    } else if (r.style == core::TopBarRowStyle::BentoBluetoothTile) {
                        drawBluetoothIcon(factory, strokeSt, rt, cX, cY, d * 0.85f, symB);
                    } else {
                        drawStageManagerIcon(rt, cX, cY, d * 0.78f, true, symB, symB);
                    }

                    const D2D1_RECT_F titleRc = D2D1::RectF(cX + cR + 8.0f * d, lr.top + 3.0f * d, lr.right - 6.0f * d, cY + 1.0f);
                    const D2D1_RECT_F subRc = D2D1::RectF(cX + cR + 8.0f * d, cY - 1.0f, lr.right - 6.0f * d, lr.bottom - 3.0f * d);
                    drawTxt(r.label, texts.tileLabel.Get(), titleRc, textPri);
                    if (texts.microBadge) {
                        texts.microBadge->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                        drawTxt(r.subtitle, texts.microBadge.Get(), subRc, textSec);
                        texts.microBadge->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    }
                } else if (r.style == core::TopBarRowStyle::BentoToggleTile) {
                    drawGlassSquirclePanel(factory, strokeSt, rt, lr, cardRadSub, darkTheme, glassBacked, d,
                        hov ? subCardHovBg : nullptr,
                        hov ? topSpecRim : nullptr, true);
                    const float cR = 13.0f * d;
                    const float cX = lr.left + 10.0f * d + cR;
                    const float cY = (lr.top + lr.bottom) * 0.5f;
                    if (ID2D1Brush* cb = r.checked ? accentBlue : inactiveCircleB) {
                        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cX, cY), cR, cR), cb);
                    }
                    drawStageManagerIcon(rt, cX, cY, d * 0.78f, true, r.checked ? whiteB : textPri, textPri);

                    const D2D1_RECT_F titleRc = D2D1::RectF(cX + cR + 8.0f * d, lr.top + 6.0f * d, lr.right - 6.0f * d, cY + 1.0f);
                    const D2D1_RECT_F subRc = D2D1::RectF(cX + cR + 8.0f * d, cY - 1.0f, lr.right - 6.0f * d, lr.bottom - 6.0f * d);
                    drawTxt(r.label, texts.tileLabel.Get(), titleRc, textPri);
                    if (texts.microBadge) {
                        texts.microBadge->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                        drawTxt(r.subtitle, texts.microBadge.Get(), subRc, textSec);
                        texts.microBadge->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    }
                } else if (r.style == core::TopBarRowStyle::BottomPillButton) {
                    drawGlassSquirclePanel(factory, strokeSt, rt, lr, 12.0f * d, darkTheme, glassBacked, d,
                        hov ? accentBlue : nullptr,
                        hov ? topSpecRim : nullptr, true);
                    drawTxt(r.label, texts.barSmall.Get(), d2Rect(lr), hov ? whiteB : textPri);
                }
            }

            // Display Card (use layout.displaySliderRect so vertical compaction stays aligned with hit-testing)
            const float dispTop = layout.displaySliderRect.top + oy - 22.0f * d;
            const float dispBot = layout.displaySliderRect.bottom + oy + 10.0f * d;
            const RectF dispCard{ cardRect.left + pad, dispTop, cardRect.right - pad, dispBot };
            drawGlassSquirclePanel(factory, strokeSt, rt, dispCard, cardRadSub, darkTheme, glassBacked, d);
            wchar_t dispBuf[24]{};
            std::wstring_view dispRight;
            if (layout.hasDisplaySlider) {
                const int n = std::swprintf(dispBuf, std::size(dispBuf), L"%d%%", layout.displaySliderPercent);
                if (n > 0) dispRight = std::wstring_view(dispBuf, static_cast<size_t>(n));
            } else {
                dispRight = L"暂不支持调节";
            }
            drawTxt(L"显示器", texts.tileLabel.Get(),
                D2D1::RectF(dispCard.left + 10.0f * d, dispCard.top + 3.0f * d, dispCard.right - 96.0f * d, dispCard.top + 20.0f * d), textPri);
            if (texts.microBadge) {
                texts.microBadge->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                drawTxt(dispRight, texts.microBadge.Get(),
                    D2D1::RectF(dispCard.left + 64.0f * d, dispCard.top + 3.0f * d, dispCard.right - 10.0f * d, dispCard.top + 20.0f * d), textSec);
                texts.microBadge->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            drawCapsuleSlider(factory, strokeSt, rt, brushes, layout.displaySliderRect, ox, oy, d,
                layout.hasDisplaySlider ? layout.displaySliderPercent : 0, true, layout.hasDisplaySlider);

            // Sound Card
            const float sndTop = layout.volumeSliderRect.top + oy - 22.0f * d;
            const float sndBot = layout.volumeSliderRect.bottom + oy + 10.0f * d;
            const RectF sndCard{ cardRect.left + pad, sndTop, cardRect.right - pad, sndBot };
            drawGlassSquirclePanel(factory, strokeSt, rt, sndCard, cardRadSub, darkTheme, glassBacked, d);
            wchar_t sndBuf[24]{};
            const int sndLen = std::swprintf(sndBuf, std::size(sndBuf), L"%d%%", layout.volumeSliderPercent);
            drawTxt(L"声音", texts.tileLabel.Get(),
                D2D1::RectF(sndCard.left + 10.0f * d, sndCard.top + 3.0f * d, sndCard.right - 56.0f * d, sndCard.top + 20.0f * d), textPri);
            if (texts.microBadge && sndLen > 0) {
                texts.microBadge->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                drawTxt(std::wstring_view(sndBuf, static_cast<size_t>(sndLen)), texts.microBadge.Get(),
                    D2D1::RectF(sndCard.left + 56.0f * d, sndCard.top + 3.0f * d, sndCard.right - 10.0f * d, sndCard.top + 20.0f * d), textSec);
                texts.microBadge->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            drawCapsuleSlider(factory, strokeSt, rt, brushes, layout.volumeSliderRect, ox, oy, d,
                layout.volumeSliderPercent, false, true);

            // Media Mini Card
            const float medTop = sndCard.bottom + gap;
            const float medBot = (layout.rows.size() > 5)
                ? (offsetRect(layout.rows[5].rect, ox, oy).top - gap)
                : (medTop + 44.0f * d);
            const RectF medCard{ cardRect.left + pad, medTop, cardRect.right - pad, std::max(medTop + 32.0f * d, medBot) };
            drawGlassSquirclePanel(factory, strokeSt, rt, medCard, cardRadSub, darkTheme, glassBacked, d);
            const std::wstring_view mediaLbl = ctrl.metrics().mediaPlaying ? L"正在播放媒体" : L"媒体播放控制";
            drawTxt(mediaLbl, texts.tileLabel.Get(),
                D2D1::RectF(medCard.left + 12.0f * d, medCard.top, medCard.right - 95.0f * d, medCard.bottom), textPri);
            const int hovMedia = ctrl.hoveredMediaBtn();
            auto drawMediaBtn = [&](const RectF& scrRc, const wchar_t* glyph, int btnIdx) {
                const RectF br = offsetRect(scrRc, ox, oy);
                const bool mHov = (hovMedia == btnIdx);
                const float elRx = br.width() * 0.48f;
                const float elRy = br.height() * 0.48f;
                const D2D1_ELLIPSE el = D2D1::Ellipse(D2D1::Point2F((br.left + br.right) * 0.5f, (br.top + br.bottom) * 0.5f), elRx, elRy);
                if (ID2D1Brush* bg = mHov ? subCardHovBg : inactiveCircleB) rt->FillEllipse(el, bg);
                if (mHov && topSpecRim) rt->DrawEllipse(el, topSpecRim, 0.9f * d);
                drawTxt(glyph, texts.barSmall.Get(), d2Rect(br), textPri);
            };
            drawMediaBtn(layout.mediaPrevRect, L"⏮", 0);
            drawMediaBtn(layout.mediaPlayRect, ctrl.metrics().mediaPlaying ? L"⏸" : L"▶", 1);
            drawMediaBtn(layout.mediaNextRect, L"⏭", 2);
            return;
        }

        // Standard Apple Liquid Glass Popups (Menus, TrayGrid, Calendar, VolumeMenu)
        float titleLeft = cardRect.left + padX;
        if (layout.kind == core::TopBarPopupKind::TrayAppMenu && layout.selectedTrayIndex >= 0 &&
            static_cast<size_t>(layout.selectedTrayIndex) < trayApps.size()) {
            ID2D1Bitmap* bmp = cachedTrayBitmap(rt, trayBmpCache, trayApps[static_cast<size_t>(layout.selectedTrayIndex)]);
            if (bmp) {
                const float iconSz = std::round(18.0f * d);
                const float iy = cardRect.top + 2.0f * d + (headerH - 2.0f * d - iconSz) * 0.5f;
                drawBitmapCrisp(rt, dc.Get(), bmp, D2D1::RectF(titleLeft, iy, titleLeft + iconSz, iy + iconSz), 1.0f);
                titleLeft += iconSz + 6.0f * d;
            }
        }
        float titleRight = cardRect.right - padX;
        if (!layout.subtitle.empty()) {
            float estSubW = 0.0f;
            for (wchar_t wc : layout.subtitle) estSubW += (wc > 0x7F) ? 11.2f : 6.8f;
            const float subReserve = std::min((cardRect.right - titleLeft - padX) * 0.56f, std::max(44.0f * d, estSubW * d + 6.0f * d));
            titleRight = std::max(titleLeft + 44.0f * d, cardRect.right - padX - subReserve - 6.0f * d);
            drawTxt(layout.subtitle, texts.popupSub.Get(),
                D2D1::RectF(titleRight + 4.0f * d, cardRect.top + 2.0f * d, cardRect.right - padX, cardRect.top + headerH), accentBlue);
        }
        drawTxt(layout.title, texts.popupHeader.Get(),
            D2D1::RectF(titleLeft, cardRect.top + 2.0f * d, titleRight, cardRect.top + headerH), textPri);

        if (layout.kind == core::TopBarPopupKind::VolumeMenu && layout.volumeSliderRect.width() > 8.0f) {
            drawCapsuleSlider(factory, strokeSt, rt, brushes, layout.volumeSliderRect, ox, oy, d,
                layout.volumeSliderPercent, false);
        }

        for (size_t i = 0; i < layout.rows.size(); ++i) {
            const auto& row = layout.rows[i];
            const RectF localRect = offsetRect(row.rect, ox, oy);
            const bool hov = (static_cast<int>(i) == hoveredRow);

            if (row.style == core::TopBarRowStyle::TrayGridTile) {
                drawGlassSquirclePanel(factory, strokeSt, rt, localRect, 12.0f * d, darkTheme, glassBacked, d,
                    hov ? accentBlue : nullptr,
                    hov ? topSpecRim : nullptr, true);
                const float iconSz = std::round(26.0f * d);
                const float ix = (localRect.left + localRect.right - iconSz) * 0.5f;
                const float iy = localRect.top + 8.0f * d;
                if (row.actionParam >= 0 && static_cast<size_t>(row.actionParam) < trayApps.size()) {
                    ID2D1Bitmap* bmp = cachedTrayBitmap(rt, trayBmpCache, trayApps[static_cast<size_t>(row.actionParam)]);
                    if (bmp) {
                        drawBitmapCrisp(rt, dc.Get(), bmp, D2D1::RectF(ix, iy, ix + iconSz, iy + iconSz), 1.0f);
                    }
                }
                drawTxt(row.label, texts.microBadge.Get(),
                    D2D1::RectF(localRect.left + 4.0f * d, iy + iconSz + 2.0f * d, localRect.right - 4.0f * d, localRect.bottom - 4.0f * d),
                    hov ? whiteB : textPri);
                continue;
            }

            if (row.dividerBefore && dividerB) {
                rt->DrawLine(
                    D2D1::Point2F(localRect.left + 8.0f * d, localRect.top),
                    D2D1::Point2F(localRect.right - 8.0f * d, localRect.top),
                    dividerB, 0.75f * d);
            }

            const RectF pillRc{ localRect.left + 2.0f * d, localRect.top + 1.5f * d, localRect.right - 2.0f * d, localRect.bottom - 1.5f * d };
            if (row.awaitingConfirm) {
                drawGlassSquirclePanel(factory, strokeSt, rt, pillRc, 9.5f * d, darkTheme, glassBacked, d, appleRed, topSpecRim, true);
            } else if (hov) {
                drawGlassSquirclePanel(factory, strokeSt, rt, pillRc, 9.5f * d, darkTheme, glassBacked, d, accentBlue, topSpecRim, true);
            } else if (row.checked && layout.kind != core::TopBarPopupKind::SystemMenu) {
                drawGlassSquirclePanel(factory, strokeSt, rt, pillRc, 9.5f * d, darkTheme, glassBacked, d, brushes.chkTint.Get(), accentGlow, false);
            }

            const bool onAccent = row.awaitingConfirm || hov;
            ID2D1Brush* labelBrush = onAccent ? whiteB : (row.interactive ? textPri : textSec);
            ID2D1Brush* rightBrush = onAccent ? whiteB : textSec;

            float labelRight = localRect.right - 10.0f * d;
            if (!row.rightText.empty()) {
                float estRightW = 0.0f;
                for (wchar_t wc : row.rightText) estRightW += (wc > 0x7F) ? 11.2f : 6.8f;
                const float rightReserve = std::min((localRect.width() - 20.0f * d) * 0.48f, std::max(36.0f * d, estRightW * d + 8.0f * d));
                labelRight = std::max(localRect.left + 44.0f * d, localRect.right - 10.0f * d - rightReserve - 6.0f * d);
                drawTxt(row.rightText, texts.popupSub.Get(),
                    D2D1::RectF(labelRight + 4.0f * d, localRect.top, localRect.right - 10.0f * d, localRect.bottom), rightBrush);
            }
            drawTxt(row.label, texts.popupRow.Get(),
                D2D1::RectF(localRect.left + 10.0f * d, localRect.top, labelRight, localRect.bottom), labelBrush);
        }

        if (layout.kind == core::TopBarPopupKind::Calendar && !layout.calendarCells.empty()) {
            static constexpr const wchar_t* kWeekdays[7] = { L"一", L"二", L"三", L"四", L"五", L"六", L"日" };
            for (int col = 0; col < 7; ++col) {
                const auto& firstRowCell = layout.calendarCells[static_cast<size_t>(col)];
                const RectF hdrBox = offsetRect(
                    RectF{ firstRowCell.rect.left, firstRowCell.rect.top - std::round(22.0f * d), firstRowCell.rect.right, firstRowCell.rect.top },
                    ox, oy);
                drawTxt(kWeekdays[col], texts.microBadge.Get(), d2Rect(hdrBox), (col >= 5) ? appleRed : textSec);
            }
            const int hovCal = ctrl.hoveredCalendarCell();
            for (size_t ci = 0; ci < layout.calendarCells.size(); ++ci) {
                const auto& cell = layout.calendarCells[ci];
                if (cell.day <= 0) continue;
                const RectF lc = offsetRect(cell.rect, ox, oy);
                const RectF pillCell{ lc.left + 2.0f * d, lc.top + 1.0f * d, lc.right - 2.0f * d, lc.bottom - 1.0f * d };
                if (cell.isToday) {
                    drawGlassSquirclePanel(factory, strokeSt, rt, pillCell, 9.0f * d, darkTheme, glassBacked, d, appleRed, topSpecRim, false);
                } else if (static_cast<int>(ci) == hovCal) {
                    drawGlassSquirclePanel(factory, strokeSt, rt, pillCell, 9.0f * d, darkTheme, glassBacked, d, subCardHovBg, subCardRim, false);
                }
                wchar_t dayStr[16]{};
                const int dayLen = std::swprintf(dayStr, std::size(dayStr), L"%d", cell.day);
                const std::wstring_view daySv(dayStr, dayLen > 0 ? static_cast<size_t>(dayLen) : 0);
                if (!cell.lunarLabel.empty()) {
                    const float midY = (lc.top + lc.bottom) * 0.5f + 1.0f * d;
                    drawTxt(daySv, texts.barSmall.Get(),
                        D2D1::RectF(lc.left, lc.top + 1.0f * d, lc.right, midY), cell.isToday ? whiteB : textPri);
                    ID2D1Brush* lb = cell.isToday ? whiteB : (cell.isHolidayOrTerm ? accentBlue : textSec);
                    drawTxt(cell.lunarLabel, texts.microBadge.Get(),
                        D2D1::RectF(lc.left, midY - 1.0f * d, lc.right, lc.bottom - 1.0f * d), lb);
                } else {
                    drawTxt(daySv, texts.barSmall.Get(), d2Rect(lc), cell.isToday ? whiteB : textPri);
                }
            }
        }

        // Non-GPU WIC callers pass glassBacked = false so ScopedRtDraw opens & closes BeginDraw/EndDraw.
    }
};

TopBarRenderer::TopBarRenderer() : impl_(std::make_unique<Impl>()) {}

TopBarRenderer::~TopBarRenderer() {
    shutdown();
}

bool TopBarRenderer::initialize() {
    if (impl_->initialized) return true;

    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&impl_->wic));
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(impl_->dwrite.GetAddressOf()));

    D2D1_FACTORY_OPTIONS opts{};
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &opts,
        reinterpret_cast<void**>(impl_->d2dFactory.GetAddressOf()));

    if (impl_->d2dFactory) {
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        impl_->d2dFactory->CreateStrokeStyle(&sp, nullptr, 0, &impl_->roundStroke);
    }

    impl_->initialized = impl_->d2dFactory && impl_->dwrite;
    return impl_->initialized;
}

void TopBarRenderer::shutdown() {
    for (auto& [hw, surf] : impl_->surfaces) {
        (void)hw;
        surf.destroyFallbackSurface();
    }
    impl_->surfaces.clear();
    impl_->roundStroke.Reset();
    impl_->texts = Impl::TextBundle{};
    impl_->d2dFactory.Reset();
    impl_->dwrite.Reset();
    impl_->wic.Reset();
    impl_->initialized = false;
}

bool TopBarRenderer::attachWindowSurface(HWND hwnd, int widthPx, int heightPx, bool isPopup, bool darkTheme) {
    if (!hwnd || !initialize()) return false;
    auto& surf = impl_->surfaces[hwnd];
    surf.isPopup = isPopup;
    surf.darkTheme = darkTheme;
    surf.popupUiValid = false;

    // Top menu bar stays pure transparent WS_EX_LAYERED (UpdateLayeredWindow ULW_ALPHA): zero backdrop box/dark tint/blur strip.
    if (!isPopup) {
        surf.popGlass.shutdown();
        surf.popupBrushes.reset();
        surf.trayBmpCache.clear();
        surf.acrylicAttached = false;
        const LONG_PTR prevEx = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if ((prevEx & WS_EX_NOREDIRECTIONBITMAP) != 0 || (prevEx & WS_EX_LAYERED) == 0) {
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, (prevEx & ~WS_EX_NOREDIRECTIONBITMAP) | WS_EX_LAYERED);
            SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
        return false;
    }

    // Popups use optical Apple WWDC25 Liquid Glass (D3D11 + DirectComposition SwapChain, zero HostBackdrop Gaussian blur).
    // Note: WS_EX_NOREDIRECTIONBITMAP should be passed at CreateWindowExW time; preserve if already set.
    const LONG_PTR prevEx = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((prevEx & WS_EX_NOREDIRECTIONBITMAP) == 0 || (prevEx & WS_EX_LAYERED) != 0) {
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, (prevEx & ~WS_EX_LAYERED) | WS_EX_NOREDIRECTIONBITMAP);
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }

    const BOOL hostBackdrop = FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &hostBackdrop, sizeof(hostBackdrop));
    const BOOL exPeek = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_EXCLUDED_FROM_PEEK, &exPeek, sizeof(exPeek));
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &kDwmwcpDoNotRound, sizeof(kDwmwcpDoNotRound));
    DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &kDwmColorNone, sizeof(kDwmColorNone));

    surf.popupBrushes.reset();
    surf.trayBmpCache.clear();
    surf.hasLastGlassParams = false;
    surf.popGlass.shutdown();
    if (!surf.popGlass.init(hwnd) || !surf.popGlass.hasGpuPipeline()) {
        surf.popGlass.shutdown();
        surf.acrylicAttached = false;
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, (prevEx & ~WS_EX_NOREDIRECTIONBITMAP) | WS_EX_LAYERED);
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        return false;
    }

    const int w = std::max(1, widthPx);
    const int h = std::max(1, heightPx);
    surf.widthPx = w;
    surf.heightPx = h;
    surf.popGlass.ensureSwapChainSize(w, h);
    surf.acrylicAttached = surf.popGlass.isGpuActive();
    if (!surf.acrylicAttached) {
        surf.popGlass.shutdown();
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, (prevEx & ~WS_EX_NOREDIRECTIONBITMAP) | WS_EX_LAYERED);
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    return surf.acrylicAttached;
}

void TopBarRenderer::updateWindowThemeAndBounds(HWND hwnd, int widthPx, int heightPx, bool isPopup, bool darkTheme, bool isShown) {
    (void)isShown;
    auto it = impl_->surfaces.find(hwnd);
    if (it == impl_->surfaces.end()) return;
    auto& surf = it->second;
    surf.darkTheme = darkTheme;
    if (!surf.acrylicAttached) return;

    BOOL dm = darkTheme ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dm, sizeof(dm));
    if (isPopup) {
        DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &kDwmwcpDoNotRound, sizeof(kDwmwcpDoNotRound));
        const int w = std::max(1, widthPx);
        const int h = std::max(1, heightPx);
        surf.widthPx = w;
        surf.heightPx = h;
        surf.popGlass.ensureSwapChainSize(w, h);
    }
}

void TopBarRenderer::detachWindowSurface(HWND hwnd) {
    auto it = impl_->surfaces.find(hwnd);
    if (it == impl_->surfaces.end()) return;
    it->second.destroyFallbackSurface();
    impl_->surfaces.erase(it);
}

bool TopBarRenderer::isAcrylicActive(HWND hwnd) const noexcept {
    auto it = impl_->surfaces.find(hwnd);
    return (it != impl_->surfaces.end()) && it->second.acrylicAttached;
}

HDC TopBarRenderer::fallbackDc(HWND hwnd) const noexcept {
    auto it = impl_->surfaces.find(hwnd);
    return (it != impl_->surfaces.end()) ? it->second.memDc : nullptr;
}

void TopBarRenderer::capturePopupBackdrop(
    HWND popupHwnd,
    int screenX,
    int screenY,
    int widthPx,
    int heightPx,
    bool forceSyntheticIfBlack) {
    auto it = impl_->surfaces.find(popupHwnd);
    if (it == impl_->surfaces.end() || !it->second.acrylicAttached) return;
    const int w = std::max(1, widthPx);
    const int h = std::max(1, heightPx);
    it->second.popGlass.captureScreenRectAsBg(screenX, screenY, w, h, forceSyntheticIfBlack);
}

bool TopBarRenderer::hasPopupBackdropForSize(HWND popupHwnd, int widthPx, int heightPx) const noexcept {
    auto it = impl_->surfaces.find(popupHwnd);
    if (it == impl_->surfaces.end() || !it->second.acrylicAttached) return false;
    return it->second.popGlass.hasCapturedBgForSize(std::max(1, widthPx), std::max(1, heightPx));
}

void TopBarRenderer::setPopupLiveBackdrop(
    HWND popupHwnd,
    bool active,
    HWND notifyHwnd,
    UINT notifyMsg,
    int screenX,
    int screenY,
    int widthPx,
    int heightPx) {
    auto it = impl_->surfaces.find(popupHwnd);
    if (it == impl_->surfaces.end() || !it->second.acrylicAttached) return;
    it->second.popGlass.setLiveBackdropActive(
        active, notifyHwnd, notifyMsg, screenX, screenY, std::max(1, widthPx), std::max(1, heightPx));
}

bool TopBarRenderer::refreshPopupLiveBackdrop(HWND popupHwnd, bool presentNow) {
    auto it = impl_->surfaces.find(popupHwnd);
    if (it == impl_->surfaces.end() || !it->second.acrylicAttached || !it->second.popGlass.isGpuActive()) {
        return false;
    }
    if (!it->second.popGlass.consumeLiveBackdropFrame()) {
        return false;
    }
    if (!presentNow || !it->second.hasLastGlassParams) {
        return true;
    }
    return it->second.popGlass.render(it->second.lastGlassParams, nullptr, false);
}

bool TopBarRenderer::renderBar(
    HWND barHwnd,
    const core::TopBarController& controller,
    const std::vector<TrayAppRecord>& trayApps,
    PreviewPixels* outPixels) {
    if (!barHwnd || !initialize()) return false;
    const int w = std::max(1, static_cast<int>(std::lround(controller.screenWidthPx())));
    const int h = std::max(1, static_cast<int>(std::lround(controller.barHeightPx())));
    auto& surf = impl_->surfaces[barHwnd];

    // Pure transparent WIC -> UpdateLayeredWindow surface
    if (!impl_->wic || !impl_->d2dFactory) return false;
    if (surf.wicW != w || surf.wicH != h || !surf.wicRt || !surf.memDc) {
        surf.destroyFallbackSurface();
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        HDC scDc = GetDC(nullptr);
        surf.memDc = CreateCompatibleDC(scDc);
        surf.hbm = CreateDIBSection(scDc, &bmi, DIB_RGB_COLORS, &surf.bits, nullptr, 0);
        ReleaseDC(nullptr, scDc);
        if (!surf.memDc || !surf.hbm || !surf.bits) return false;
        surf.oldBm = SelectObject(surf.memDc, surf.hbm);
        if (FAILED(impl_->wic->CreateBitmap(static_cast<UINT>(w), static_cast<UINT>(h),
                GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnDemand, &surf.wicBitmap)) || !surf.wicBitmap) {
            return false;
        }
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (FAILED(impl_->d2dFactory->CreateWicBitmapRenderTarget(surf.wicBitmap.Get(), props, &surf.wicRt)) || !surf.wicRt) {
            return false;
        }
        surf.wicW = w;
        surf.wicH = h;
    }

    surf.wicRt->SetDpi(96.0f, 96.0f);
    impl_->drawBarScene(surf.wicRt.Get(), surf.barBrushes, surf.wicTrayCache, controller, trayApps, w, h, false);
    const UINT stride = static_cast<UINT>(w) * 4u;
    const UINT total = stride * static_cast<UINT>(h);
    surf.wicBitmap->CopyPixels(nullptr, stride, total, static_cast<BYTE*>(surf.bits));
    if (outPixels) {
        outPixels->width = static_cast<uint32_t>(w);
        outPixels->height = static_cast<uint32_t>(h);
        outPixels->bgra.resize(total);
        std::memcpy(outPixels->bgra.data(), surf.bits, total);
    }
    return true;
}

bool TopBarRenderer::copyBarPixels(HWND barHwnd, PreviewPixels& outPixels) const {
    auto it = impl_->surfaces.find(barHwnd);
    if (it == impl_->surfaces.end()) return false;
    const auto& surf = it->second;
    if (!surf.bits || surf.wicW <= 0 || surf.wicH <= 0) return false;
    const size_t total = static_cast<size_t>(surf.wicW) * static_cast<size_t>(surf.wicH) * 4u;
    outPixels.width = static_cast<uint32_t>(surf.wicW);
    outPixels.height = static_cast<uint32_t>(surf.wicH);
    outPixels.bgra.resize(total);
    std::memcpy(outPixels.bgra.data(), surf.bits, total);
    return true;
}

bool TopBarRenderer::renderPopup(
    HWND popupHwnd,
    const core::TopBarController& controller,
    const std::vector<TrayAppRecord>& trayApps,
    int originPadPx,
    PreviewPixels* outPixels) {
    return renderPopupGlass(
        popupHwnd, controller, trayApps, originPadPx,
        1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
        -9999.0f, -9999.0f, 0.0f, outPixels);
}

bool TopBarRenderer::renderPopupGlass(
    HWND popupHwnd,
    const core::TopBarController& controller,
    const std::vector<TrayAppRecord>& trayApps,
    int originPadPx,
    float openScaleX,
    float openScaleY,
    float openOpacity,
    float translateY,
    float archPx,
    float fluidEnergy,
    float phaseTimeSec,
    float cursorLocalX,
    float cursorLocalY,
    float cursorGlintAlpha,
    PreviewPixels* outPixels,
    bool snapSettled) {
    if (!popupHwnd || !initialize()) return false;
    const auto& layout = controller.popupLayout();
    const int bodyW = std::max(64, static_cast<int>(std::lround(layout.bounds.width())));
    const int bodyH = std::max(64, static_cast<int>(std::lround(layout.bounds.height())));
    const int cw = bodyW + originPadPx * 2;
    const int ch = bodyH + originPadPx * 2;
    const float d = controller.dpiScale();
    const bool darkTheme = !controller.useDarkForeground();
    auto& surf = impl_->surfaces[popupHwnd];

    if (surf.acrylicAttached && surf.popGlass.isGpuActive()) {
        surf.widthPx = cw;
        surf.heightPx = ch;
        surf.popGlass.ensureSwapChainSize(cw, ch);
        surf.popGlass.ensureUiTextureSize(bodyW, bodyH);
        if (!surf.popGlass.hasCapturedBgForSize(cw, ch)) {
            const int fallbackX = static_cast<int>(std::lround(layout.bounds.left)) - originPadPx;
            const int fallbackY = static_cast<int>(std::lround(layout.bounds.top)) - originPadPx;
            surf.popGlass.captureScreenRectAsBg(fallbackX, fallbackY, cw, ch, true);
        }

        uint64_t trayIconHash = 14695981039346656037ull;
        for (const auto& t : trayApps) {
            for (wchar_t chId : t.id) trayIconHash = (trayIconHash ^ static_cast<uint64_t>(chId)) * 1099511628211ull;
            trayIconHash = (trayIconHash ^ reinterpret_cast<uintptr_t>(t.icon.get())) * 1099511628211ull;
        }
        const Impl::PopupUiKey uiKey{
            layout.kind,
            controller.popupLayoutRevision(),
            controller.hoveredPopupRow(),
            controller.hoveredMediaBtn(),
            controller.hoveredCalendarCell(),
            layout.selectedTrayIndex,
            darkTheme,
            controller.metrics().mediaPlaying,
            bodyW,
            bodyH,
            static_cast<int>(std::lround(d * 100.0f)),
            trayApps.size(),
            trayIconHash
        };

        if (!surf.popupUiValid || !(surf.lastPopupUiKey == uiKey)) {
            if (auto* rt = surf.popGlass.beginUiDraw()) {
                impl_->drawPopupScene(rt, surf.popGlass.d2dFactory(), surf.popGlass.roundStroke(),
                    surf.popupBrushes, surf.trayBmpCache, controller, trayApps, 0, bodyW, bodyH, true);
                surf.popGlass.endUiDraw();
                surf.lastPopupUiKey = uiKey;
                surf.popupUiValid = true;
            }
        }

        const float anchorXInBody = std::clamp(
            controller.popupAnchorCenterX() - layout.bounds.left,
            std::min(24.0f * d, static_cast<float>(bodyW) * 0.5f),
            std::max(static_cast<float>(bodyW) * 0.5f, static_cast<float>(bodyW) - 24.0f * d));
        const float minBodyDip = static_cast<float>(std::min(bodyW, bodyH)) / std::max(0.5f, d);
        const float bevelDip = std::clamp(minBodyDip * 0.14f, 16.0f, 32.0f);
        const float refractDip = std::clamp(minBodyDip * 0.12f, 15.0f, 26.0f);

        LiquidGlassFrameParams params{};
        params.anchorX = static_cast<float>(originPadPx) + anchorXInBody;
        params.anchorY = static_cast<float>(originPadPx);
        params.centerFromAnchorX = static_cast<float>(bodyW) * 0.5f - anchorXInBody;
        params.centerFromAnchorY = static_cast<float>(bodyH) * 0.5f + translateY;
        params.cardWidth = static_cast<float>(bodyW);
        params.cardHeight = static_cast<float>(bodyH);
        params.scaleX = snapSettled ? 1.0f : openScaleX;
        params.scaleY = snapSettled ? 1.0f : openScaleY;
        params.cornerRadiusPx = std::min(22.0f * d, std::min(static_cast<float>(bodyW), static_cast<float>(bodyH)) * 0.36f);
        params.smoothRatio = 1.60f;
        params.squircleExp = 3.8f;
        params.opacity = snapSettled ? 1.0f : openOpacity;
        params.archPx = snapSettled ? 0.0f : archPx;
        params.fluidEnergy = snapSettled ? 0.0f : fluidEnergy;
        params.phaseTimeSec = phaseTimeSec;
        params.meniscusAxis = GlassMeniscusAxis::BottomDome;
        params.darkTheme = darkTheme;
        params.bevelWidthDip = bevelDip;
        params.refractOffsetDip = refractDip;
        params.cursorLocalX = cursorLocalX;
        params.cursorLocalY = cursorLocalY;
        params.cursorGlintAlpha = cursorGlintAlpha;
        params.dpiScale = d;
        surf.lastGlassParams = params;
        surf.hasLastGlassParams = true;
        return surf.popGlass.render(params, outPixels, snapSettled);
    }

    if (!impl_->wic || !impl_->d2dFactory) return false;
    if (surf.wicW != cw || surf.wicH != ch || !surf.wicRt || !surf.memDc) {
        surf.destroyFallbackSurface();
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = cw;
        bmi.bmiHeader.biHeight = -ch;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        HDC scDc = GetDC(nullptr);
        surf.memDc = CreateCompatibleDC(scDc);
        surf.hbm = CreateDIBSection(scDc, &bmi, DIB_RGB_COLORS, &surf.bits, nullptr, 0);
        ReleaseDC(nullptr, scDc);
        if (!surf.memDc || !surf.hbm || !surf.bits) return false;
        surf.oldBm = SelectObject(surf.memDc, surf.hbm);
        if (FAILED(impl_->wic->CreateBitmap(static_cast<UINT>(cw), static_cast<UINT>(ch),
                GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnDemand, &surf.wicBitmap)) || !surf.wicBitmap) {
            return false;
        }
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (FAILED(impl_->d2dFactory->CreateWicBitmapRenderTarget(surf.wicBitmap.Get(), props, &surf.wicRt)) || !surf.wicRt) {
            return false;
        }
        surf.wicW = cw;
        surf.wicH = ch;
    }

    surf.wicRt->SetDpi(96.0f, 96.0f);
    impl_->drawPopupScene(surf.wicRt.Get(), impl_->d2dFactory.Get(), impl_->roundStroke.Get(),
        surf.popupBrushes, surf.wicTrayCache, controller, trayApps, originPadPx, cw, ch, false);
    const UINT stride = static_cast<UINT>(cw) * 4u;
    const UINT total = stride * static_cast<UINT>(ch);
    surf.wicBitmap->CopyPixels(nullptr, stride, total, static_cast<BYTE*>(surf.bits));
    if (outPixels) {
        outPixels->width = static_cast<uint32_t>(cw);
        outPixels->height = static_cast<uint32_t>(ch);
        outPixels->bgra.resize(total);
        std::memcpy(outPixels->bgra.data(), surf.bits, total);
    }
    return true;
}

} // namespace stagedeck::visual
