#include "visual/LiquidGlassSurface.h"

#include "common/Logger.h"
#include "core/AppleSquircle.h"

#include <d3d10_1.h>
#include <d3dcompiler.h>
#include <dxgi1_3.h>
#include <roapi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>

namespace stagedeck::visual {
namespace {

using Microsoft::WRL::ComPtr;
namespace capture = winrt::Windows::Graphics::Capture;
namespace directx = winrt::Windows::Graphics::DirectX;
namespace direct3d = winrt::Windows::Graphics::DirectX::Direct3D11;
constexpr float kPi = 3.14159265358979323846f;

constexpr char kSharedLiquidGlassShader[] = R"(
cbuffer LiquidGlassCB : register(b0) {
    float2 canvasPx;
    float2 anchorPx;
    float2 centerFromAnchorPx;
    float2 cardSizePx;
    float2 scaleXY;
    float  cornerRadPx;
    float  smoothRatio;
    float  squircleExp;
    float  opacity;
    float  archPx;
    float  fluidEnergy;
    float  phaseTime;
    float  meniscusAxis;
    float  darkTheme;
    float  dpiScale;
    float2 cursorLocalPx;
    float  cursorGlintAlpha;
    float  bevelWidthDip;
    float  refractOffsetDip;
    float  hasBgTex;
    float  hasUiTex;
    float  hasFgTex;
    float  fgAlpha;
    float3 pad0;
    float4 bgValidUvBounds;
};

struct Vertex {
    float4 position : SV_POSITION;
    float2 posPx    : TEXCOORD0;
};

Vertex VSMain(uint id : SV_VertexID) {
    float2 corner = float2(id & 1, id >> 1);
    float2 posPx = corner * canvasPx;
    Vertex v;
    v.position = float4((posPx.x / canvasPx.x) * 2.0 - 1.0,
                        1.0 - (posPx.y / canvasPx.y) * 2.0,
                        0.0, 1.0);
    v.posPx = posPx;
    return v;
}

Texture2D bgTex : register(t0);
Texture2D uiTex : register(t1);
Texture2D fgTex : register(t2);
SamplerState linClamp : register(s0);

float safePow(float x, float e) {
    return exp2(log2(max(abs(x), 1e-5)) * e);
}

float2 toFluidCardSpace(float2 pixelPos, float2 halfSize) {
    float2 rel = pixelPos - anchorPx;
    float2 unstretched = float2(rel.x / max(scaleXY.x, 0.25), rel.y / max(scaleXY.y, 0.25));
    float2 p = unstretched - centerFromAnchorPx;
    if (meniscusAxis < 0.5) {
        float nx = clamp(p.x / max(halfSize.x, 1.0), -1.0, 1.0);
        float topWeight = smoothstep(halfSize.y, -halfSize.y, p.y);
        float dome = 1.0 - nx * nx;
        p.y += archPx * dome * topWeight;
    } else if (meniscusAxis < 1.5) {
        float ny = clamp(p.y / max(halfSize.y, 1.0), -1.0, 1.0);
        float leftWeight = smoothstep(halfSize.x, -halfSize.x, p.x);
        float sideDome = 1.0 - ny * ny;
        p.x += archPx * sideDome * leftWeight;
    } else if (meniscusAxis > 2.5) {
        float nx = clamp(p.x / max(halfSize.x, 1.0), -1.0, 1.0);
        float botWeight = smoothstep(-halfSize.y, halfSize.y, p.y);
        float dome = 1.0 - nx * nx;
        p.y -= archPx * dome * botWeight;
    }
    return p;
}

float sdAppleSquircle(float2 p, float2 halfSize, float radPx, float smRatio, float n) {
    float pLen = min(radPx * smRatio, min(halfSize.x, halfSize.y) * 0.96);
    float2 inner = halfSize - float2(pLen, pLen);
    float2 q = max(abs(p) - inner, 0.0);
    if (q.x <= 0.0001 || q.y <= 0.0001) {
        float2 edgeDist = abs(p) - halfSize;
        return max(edgeDist.x, edgeDist.y);
    }
    float invPLen = 1.0 / max(pLen, 1.0);
    float u = q.x * invPLen;
    float v = q.y * invPLen;
    return (safePow(safePow(u, n) + safePow(v, n), 1.0 / max(n, 1.0)) - 1.0) * pLen;
}

void sdAppleSquircleWithGrad(
    float2 p, float2 halfSize, float radPx, float smRatio, float n, float creaseEps,
    out float sdf, out float2 grad) {
    float pLen = min(radPx * smRatio, min(halfSize.x, halfSize.y) * 0.96);
    float2 inner = halfSize - float2(pLen, pLen);
    float2 ap = abs(p);
    float2 sgn = float2(p.x >= 0.0 ? 1.0 : -1.0, p.y >= 0.0 ? 1.0 : -1.0);
    float2 q = max(ap - inner, 0.0);
    if (q.x <= 0.0001 || q.y <= 0.0001) {
        float2 edgeDist = ap - halfSize;
        sdf = max(edgeDist.x, edgeDist.y);
        float blend = smoothstep(-creaseEps, creaseEps, edgeDist.x - edgeDist.y);
        float2 g = float2(sgn.x * blend, sgn.y * (1.0 - blend));
        float gLen = length(g);
        grad = (gLen > 1e-5) ? (g / gLen) : float2(0.0, -1.0);
        return;
    }
    float invPLen = 1.0 / max(pLen, 1.0);
    float u = q.x * invPLen;
    float v = q.y * invPLen;
    float un = safePow(u, n);
    float vn = safePow(v, n);
    sdf = (safePow(un + vn, 1.0 / max(n, 1.0)) - 1.0) * pLen;
    float2 g = sgn * float2(un / max(u, 1e-5), vn / max(v, 1e-5));
    float gLen = length(g);
    grad = (gLen > 1e-5) ? (g / gLen) : float2(0.0, -1.0);
}

float4 PSMain(Vertex v) : SV_TARGET {
    if (opacity <= 0.001) return float4(0, 0, 0, 0);

    float2 halfSize = max(cardSizePx * 0.5, float2(4.0, 4.0));
    float2 p = toFluidCardSpace(v.posPx, halfSize);
    float sdf = 0.0;
    float2 grad = float2(0.0, -1.0);
    sdAppleSquircleWithGrad(p, halfSize, cornerRadPx, smoothRatio, squircleExp, 1.6 * dpiScale, sdf, grad);
    float aa = max(length(float2(ddx(sdf), ddy(sdf))), 0.8);
    float cov = saturate(0.5 - sdf / aa);

    float4 shadowCol = float4(0.0, 0.0, 0.0, 0.0);
    if (cov < 0.999) {
        float outDist = max(sdf, 0.0);
        // Compact-support Squircle elevation shadow: decays cleanly to exact 0.0 well inside the
        // 22 DIP canvas margin so rectangular HWND bounds never clip a visible dark square halo.
        float tightRad = max(5.5 * dpiScale, 1.5);
        float tTight = saturate(1.0 - outDist / tightRad);
        float shTight = tTight * tTight * tTight * 0.11;

        float shadowOffsetDist = max(
            sdAppleSquircle(p - float2(0.0, 2.5 * dpiScale), halfSize, cornerRadPx, smoothRatio, squircleExp),
            0.0);
        float broadRad = max(14.0 * dpiScale, 3.0);
        float u = saturate(shadowOffsetDist / broadRad);
        float wBroad = 1.0 - u;
        wBroad = wBroad * wBroad * wBroad;
        float shBroad = exp(-u * u * 3.6) * wBroad * 0.085;

        // Defense-in-depth edge feather guaranteeing 0.000 alpha along all 4 canvas borders.
        float edgeDistPx = min(min(v.posPx.x, canvasPx.x - v.posPx.x),
                               min(v.posPx.y, canvasPx.y - v.posPx.y));
        float edgeFade = smoothstep(0.0, max(4.0 * dpiScale, 3.0), edgeDistPx);

        float shadowA = saturate((shBroad + shTight) * (1.0 - cov) * opacity * edgeFade);
        shadowCol = float4(0.0, 0.0, 0.0, shadowA);
    }

    if (cov <= 0.001) {
        return shadowCol;
    }

    float bevelW = max(bevelWidthDip * dpiScale, 4.0);
    float tBevel = saturate(1.0 + sdf / bevelW);
    float bevelSlope = (tBevel > 1e-4) ? safePow(tBevel, 2.05) : 0.0;

    float wave = 0.0;
    if (fluidEnergy > 1e-4) {
        float phaseCoord = (meniscusAxis < 0.5 || meniscusAxis > 2.5)
            ? clamp(p.x / max(halfSize.x, 1.0), -1.0, 1.0)
            : clamp(p.y / max(halfSize.y, 1.0), -1.0, 1.0);
        wave = sin(sdf * 0.14 - phaseTime * 9.5 + phaseCoord * 3.0) * fluidEnergy * 0.095 * exp(min(sdf * 0.022, 0.0));
    }

    // Apple WWDC25 optical lens: sculpted edge bevel + subtle continuous interior dome curvature (zero Gaussian blur)
    float2 pNorm = p / max(halfSize, float2(1.0, 1.0));
    float2 domeGrad = pNorm * 0.14 * (1.0 - 0.50 * tBevel);
    float2 nXY = grad * (bevelSlope * 0.88 + wave) + domeGrad;
    float nLen = length(nXY);
    if (nLen > 0.96) nXY *= (0.96 / nLen);
    float nZ = sqrt(max(0.04, 1.0 - dot(nXY, nXY)));
    float3 N = normalize(float3(nXY, nZ));

    float3 I = float3(0.0, 0.0, -1.0);
    float3 refr = refract(I, N, 1.0 / 1.52);
    float2 bendPx = refr.xy * (refractOffsetDip * dpiScale) * (0.26 + 0.74 * tBevel);

    float curProx = 0.0;
    if (cursorGlintAlpha > 0.001) {
        float2 cursorCentered = cursorLocalPx - halfSize;
        float2 curDelta = p - cursorCentered;
        float dCurSq = dot(curDelta, curDelta);
        float curRadSq = (95.0 * dpiScale) * (95.0 * dpiScale);
        curProx = exp(-dCurSq / max(2.0 * curRadSq, 1.0)) * cursorGlintAlpha;
        if (curProx > 0.002 && dCurSq > 1.0) {
            bendPx += (curDelta * rsqrt(dCurSq)) * (curProx * 4.8 * dpiScale);
        }
    }

    float3 refrBg = float3(0.10, 0.12, 0.16);
    if (hasBgTex > 0.5) {
        float disp = 0.08 + 0.30 * ((tBevel > 1e-4) ? safePow(tBevel, 1.40) : 0.0);
        float2 invCanvas = 1.0 / canvasPx;
        float2 uvR = clamp((v.posPx + bendPx * (1.0 + disp)) * invCanvas, bgValidUvBounds.xy, bgValidUvBounds.zw);
        float2 uvG = clamp((v.posPx + bendPx) * invCanvas, bgValidUvBounds.xy, bgValidUvBounds.zw);
        float2 uvB = clamp((v.posPx + bendPx * (1.0 - disp)) * invCanvas, bgValidUvBounds.xy, bgValidUvBounds.zw);
        float3 refrSharp = float3(
            bgTex.SampleLevel(linClamp, uvR, 0.0).r,
            bgTex.SampleLevel(linClamp, uvG, 0.0).g,
            bgTex.SampleLevel(linClamp, uvB, 0.0).b);

        // True Apple WWDC25 optical clear Liquid Glass: crystal-clear refracted image with whisper-thin micro-softening
        // in the interior only (never opaque milky blur) + full sharp chromatic refraction along the sculpted bevel rim.
        float microPx = 1.5 * dpiScale;
        float2 rMicro = float2(microPx, microPx) * invCanvas;
        float3 microSoft = refrSharp * 0.52;
        microSoft += bgTex.SampleLevel(linClamp, clamp(uvG + float2( rMicro.x,  rMicro.y), bgValidUvBounds.xy, bgValidUvBounds.zw), 0.0).rgb * 0.12;
        microSoft += bgTex.SampleLevel(linClamp, clamp(uvG + float2(-rMicro.x,  rMicro.y), bgValidUvBounds.xy, bgValidUvBounds.zw), 0.0).rgb * 0.12;
        microSoft += bgTex.SampleLevel(linClamp, clamp(uvG + float2( rMicro.x, -rMicro.y), bgValidUvBounds.xy, bgValidUvBounds.zw), 0.0).rgb * 0.12;
        microSoft += bgTex.SampleLevel(linClamp, clamp(uvG + float2(-rMicro.x, -rMicro.y), bgValidUvBounds.xy, bgValidUvBounds.zw), 0.0).rgb * 0.12;
        float interiorSoftWeight = (1.0 - smoothstep(0.15, 0.65, tBevel)) * 0.10;
        refrBg = lerp(refrSharp, microSoft, interiorSoftWeight);

        // Optical glass vibrancy: gently enrich transmitted color saturation so glass stays luminous, never chalky grey.
        float lumRefr = dot(refrBg, float3(0.2126, 0.7152, 0.0722));
        refrBg = saturate(lerp(float3(lumRefr, lumRefr, lumRefr), refrBg, 1.12));
    } else if (darkTheme < 0.5) {
        refrBg = float3(0.88, 0.91, 0.95);
    }

    float3 glassRgb = refrBg;
    float bgLum = dot(refrBg, float3(0.2126, 0.7152, 0.0722));
    if (darkTheme > 0.5) {
        float adaptiveGlaze = saturate((bgLum - 0.50) * 0.40) * 0.12;
        float glaze = saturate(0.08 + 0.07 * tBevel + adaptiveGlaze);
        glassRgb = lerp(refrBg, float3(0.055, 0.068, 0.102), glaze);
    } else {
        // Clear optical glass: only a whisper of glaze (thicker toward the rim). No extra white over dark
        // backdrops -- that turned the panel into a milky grey slab instead of transparent glass.
        float glaze = saturate(0.035 + 0.05 * tBevel);
        glassRgb = lerp(refrBg, float3(0.985, 0.992, 1.000), glaze);
    }

    float2 uiUv = (p + halfSize) / max(cardSizePx, float2(1.0, 1.0));
    float insideCardUv = step(0.0, uiUv.x) * step(uiUv.x, 1.0) * step(0.0, uiUv.y) * step(uiUv.y, 1.0);
    if (hasFgTex > 0.5 && fgAlpha > 0.001) {
        float4 fgCol = fgTex.SampleLevel(linClamp, saturate(uiUv), 0.0) * insideCardUv;
        float fa = saturate(fgCol.a * fgAlpha);
        if (fa > 0.001) {
            float3 straightFg = fgCol.rgb / max(fgCol.a, 0.001);
            glassRgb = lerp(glassRgb, saturate(straightFg), fa);
        }
    }

    float internalDark = smoothstep(-6.0 * dpiScale, -1.4 * dpiScale, sdf) *
                         (1.0 - smoothstep(-1.4 * dpiScale, 0.0, sdf));
    glassRgb *= (1.0 - internalDark * (darkTheme > 0.5 ? 0.24 : 0.14));

    float fresnel = safePow(1.0 - saturate(N.z), 2.6);
    float3 L1 = normalize(float3(-0.42, -0.82, 0.40));
    float3 L2 = normalize(float3( 0.54,  0.70, 0.46));
    float spec1 = safePow(max(dot(N, L1), 0.0), 13.0) * (0.30 + 0.70 * tBevel);
    float spec2 = (tBevel > 1e-4) ? (safePow(max(dot(N, L2), 0.0), 15.0) * 0.40 * tBevel) : 0.0;

    float rimBand = smoothstep(-2.4 * dpiScale, -0.3 * dpiScale, sdf) *
                    (1.0 - smoothstep(-0.3 * dpiScale, 0.7 * dpiScale, sdf));
    float innerRim = smoothstep(-5.2 * dpiScale, -1.8 * dpiScale, sdf) *
                     (1.0 - smoothstep(-1.8 * dpiScale, -0.3 * dpiScale, sdf));
    float rimDir = 0.44 + 0.56 * saturate(dot(N.xy, L1.xy) * 0.5 + 0.5);

    float3 prism = float3(0.78, 0.92, 1.00) * (fresnel * 0.36 + spec1 * 0.72) +
                   float3(1.00, 0.93, 0.86) * (spec2 * 0.38);
    float diagTerm = pNorm.x * 0.55 + pNorm.y * 0.75 + 0.34;
    float diagCaustic = exp(-(diagTerm * diagTerm) * 3.6) *
                        (darkTheme > 0.5 ? 0.024 : 0.030);
    float curGlow = curProx * 0.19;
    glassRgb += prism + float3(1.0, 1.0, 1.0) * (rimBand * rimDir * 0.68 + innerRim * 0.14 + diagCaustic + curGlow);

    float topSheen = smoothstep(0.0, -halfSize.y, p.y) * 0.018;
    glassRgb += float3(1.0, 1.0, 1.0) * topSheen;

    float3 outRgb = glassRgb;
    if (hasUiTex > 0.5) {
        float4 uiCol = uiTex.SampleLevel(linClamp, saturate(uiUv), 0.0) * insideCardUv;
        outRgb = outRgb * (1.0 - uiCol.a) + uiCol.rgb;
    }

    float glassA = cov * opacity;
    float4 glassPremul = float4(saturate(outRgb) * glassA, glassA);
    return glassPremul + shadowCol * (1.0 - glassA);
}
)";

struct alignas(16) SharedGlassConstants {
    float canvasW;
    float canvasH;
    float anchorX;
    float anchorY;
    float centerFromAnchorX;
    float centerFromAnchorY;
    float cardWidth;
    float cardHeight;
    float scaleX;
    float scaleY;
    float cornerRadPx;
    float smoothRatio;
    float squircleExp;
    float opacity;
    float archPx;
    float fluidEnergy;
    float phaseTime;
    float meniscusAxis;
    float darkTheme;
    float dpiScale;
    float cursorLocalX;
    float cursorLocalY;
    float cursorGlintAlpha;
    float bevelWidthDip;
    float refractOffsetDip;
    float hasBgTex;
    float hasUiTex;
    float hasFgTex;
    float fgAlpha;
    float pad0[3];
    float bgValidMinU;
    float bgValidMinV;
    float bgValidMaxU;
    float bgValidMaxV;
};
static_assert(sizeof(SharedGlassConstants) == 144);

} // namespace

void GlassDibSurface::release() {
    bmpCache.clear();
    rt.Reset();
    wicBmp.Reset();
    if (memDc) {
        if (oldBm) SelectObject(memDc, oldBm);
        DeleteDC(memDc);
        memDc = nullptr;
    }
    if (hbm) {
        DeleteObject(hbm);
        hbm = nullptr;
    }
    oldBm = nullptr;
    bits = nullptr;
    w = 0;
    h = 0;
}

void GlassDibSurface::copyToDibBits() const {
    if (!wicBmp || !bits || w <= 0 || h <= 0) return;
    const UINT stride = static_cast<UINT>(w) * 4u;
    wicBmp->CopyPixels(nullptr, stride, stride * static_cast<UINT>(h), static_cast<BYTE*>(bits));
}

struct LiquidGlassSurface::SharedGpuResources {
    struct LiveSubscriber {
        uint64_t id = 0;
        HWND notifyHwnd = nullptr;
        UINT notifyMsg = 0;
        std::atomic<bool> notified{ false };
    };

    struct LivePendingState {
        std::mutex mu;
        capture::Direct3D11CaptureFrame frame{ nullptr };
        bool stopped = false;
        bool closedByOs = false;
        bool recreating = false;
        bool paused = false;
        std::vector<std::shared_ptr<LiveSubscriber>> subscribers;
    };

    struct LiveMonitorSession {
        std::mutex sessionMu;
        HMONITOR monitor = nullptr;
        RECT monitorRect{};
        capture::GraphicsCaptureItem item{ nullptr };
        capture::Direct3D11CaptureFramePool pool{ nullptr };
        capture::GraphicsCaptureSession session{ nullptr };
        winrt::event_token frameToken{};
        winrt::event_token closedToken{};
        bool subscribed = false;
        bool closedSubscribed = false;
        winrt::Windows::Graphics::SizeInt32 size{};
        std::shared_ptr<LivePendingState> pending;

        ComPtr<ID3D11Texture2D> monitorTex;
        int monTexW = 0;
        int monTexH = 0;
        uint64_t frameSeq = 0;
        uint64_t activeSessionFrames = 0;

        ~LiveMonitorSession() { stop(); }

        void setPaused(bool paused) noexcept {
            std::lock_guard<std::mutex> slk(sessionMu);
            if (pending) {
                std::lock_guard<std::mutex> lk(pending->mu);
                pending->paused = paused;
                if (paused && pending->frame) {
                    try { pending->frame.Close(); } catch (...) {}
                    pending->frame = nullptr;
                }
            }
            if (session) {
                try {
                    session.MinUpdateInterval(paused
                        ? std::chrono::seconds(60)
                        : std::chrono::microseconds(16667));
                } catch (...) {}
            }
        }

        void stop() noexcept {
            std::lock_guard<std::mutex> slk(sessionMu);
            if (pending) {
                std::lock_guard<std::mutex> lk(pending->mu);
                pending->stopped = true;
                try { if (pending->frame) pending->frame.Close(); } catch (...) {}
                pending->frame = nullptr;
                pending->subscribers.clear();
            }
            try { if (item && closedSubscribed) item.Closed(closedToken); } catch (...) {}
            closedSubscribed = false;
            try { if (pool && subscribed) pool.FrameArrived(frameToken); } catch (...) {}
            subscribed = false;
            try { if (session) session.Close(); } catch (...) {}
            try {
                if (pool) {
                    while (auto f = pool.TryGetNextFrame()) f.Close();
                    pool.Close();
                }
            } catch (...) {}
            session = nullptr;
            pool = nullptr;
            item = nullptr;
            monitorTex.Reset();
            monTexW = monTexH = 0;
            frameSeq = 0;
            activeSessionFrames = 0;
        }

        bool start(const direct3d::IDirect3DDevice& rtDev, HMONITOR mon) {
            std::lock_guard<std::mutex> slk(sessionMu);
            monitor = mon;
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (!GetMonitorInfoW(mon, &mi)) return false;
            monitorRect = mi.rcMonitor;

            try {
                auto factory = winrt::get_activation_factory<capture::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
                capture::GraphicsCaptureItem capItem{ nullptr };
                winrt::check_hresult(factory->CreateForMonitor(
                    mon,
                    winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
                    winrt::put_abi(capItem)));
                size = capItem.Size();
                if (size.Width <= 0 || size.Height <= 0) return false;

                pool = capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
                    rtDev, directx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 1, size);
                session = pool.CreateCaptureSession(capItem);
                // Require borderless capture so we NEVER leave a yellow WGC capture border around the user's monitor.
                bool borderDisabled = false;
                try {
                    session.IsBorderRequired(false);
                    borderDisabled = !session.IsBorderRequired();
                } catch (...) {
                    borderDisabled = false;
                }
                if (!borderDisabled) {
                    try { session.Close(); } catch (...) {}
                    try { pool.Close(); } catch (...) {}
                    session = nullptr;
                    pool = nullptr;
                    return false;
                }
                try { session.IsCursorCaptureEnabled(false); } catch (...) {}
                try { session.MinUpdateInterval(std::chrono::microseconds(16667)); } catch (...) {}
                try { session.DirtyRegionMode(capture::GraphicsCaptureDirtyRegionMode::ReportOnly); } catch (...) {}

                item = std::move(capItem);
                pending = std::make_shared<LivePendingState>();
                const auto state = pending;
                closedToken = item.Closed([state](const auto&, const auto&) {
                    std::lock_guard<std::mutex> lk(state->mu);
                    state->closedByOs = true;
                });
                closedSubscribed = true;

                frameToken = pool.FrameArrived([state](const auto& sender, const auto&) {
                    try {
                        auto next = sender.TryGetNextFrame();
                        if (!next) return;
                        std::vector<std::shared_ptr<LiveSubscriber>> toPost;
                        {
                            std::lock_guard<std::mutex> lk(state->mu);
                            if (state->stopped || state->closedByOs || state->recreating || state->paused || state->subscribers.empty()) {
                                next.Close();
                                return;
                            }
                            if (state->frame) state->frame.Close();
                            state->frame = std::move(next);
                            toPost.reserve(state->subscribers.size());
                            for (const auto& sub : state->subscribers) {
                                if (sub && sub->notifyHwnd && sub->notifyMsg != 0) {
                                    if (!sub->notified.exchange(true, std::memory_order_acq_rel)) {
                                        toPost.push_back(sub);
                                    }
                                }
                            }
                        }
                        for (const auto& sub : toPost) {
                            if (!IsWindow(sub->notifyHwnd) || !PostMessageW(sub->notifyHwnd, sub->notifyMsg, 0, 0)) {
                                sub->notified.store(false, std::memory_order_release);
                            }
                        }
                    } catch (...) {}
                });
                subscribed = true;
                activeSessionFrames = 0;
                session.StartCapture();
                return true;
            } catch (...) {
                try { if (item && closedSubscribed) item.Closed(closedToken); } catch (...) {}
                closedSubscribed = false;
                try { if (pool && subscribed) pool.FrameArrived(frameToken); } catch (...) {}
                subscribed = false;
                try { if (session) session.Close(); } catch (...) {}
                try { if (pool) pool.Close(); } catch (...) {}
                session = nullptr;
                pool = nullptr;
                item = nullptr;
                return false;
            }
        }
    };

    ComPtr<IWICImagingFactory> wic;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<ID2D1Factory1> d2dFactory;
    ComPtr<ID2D1StrokeStyle> roundStroke;

    ComPtr<ID3D11Device> d3dDevice;
    ComPtr<ID3D11DeviceContext> d3dCtx;
    ComPtr<IDXGIFactory2> dxgiFactory;
    ComPtr<ID2D1Device> d2dDevice;
    ComPtr<IDCompositionDevice> dcomp;

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11SamplerState> linClamp;
    ComPtr<ID3D11BlendState> blendOpaque;
    ComPtr<ID3D11RasterizerState> rasterizer;
    bool gpuPipelineReady = false;

    // Shared real-time WGC monitor capture state (lazy-initialized on first open glass surface,
    // and truly torn down when the last subscriber closes so MPO/DirectFlip & idle GPU stay 100% untouched).
    std::mutex liveMu;
    bool roInitialized = false;
    DWORD roInitThreadId = 0;
    direct3d::IDirect3DDevice rtDevice{ nullptr };
    uint64_t nextLiveSubId = 1;
    std::map<HMONITOR, std::shared_ptr<LiveMonitorSession>> liveMonitors;

    bool ensureWinRtDeviceLocked() {
        if (rtDevice) return true;
        if (!d3dDevice) return false;
        if (!roInitialized) {
            const HRESULT roHr = RoInitialize(RO_INIT_SINGLETHREADED);
            if (roHr == S_OK || roHr == S_FALSE) {
                roInitialized = true;
                roInitThreadId = GetCurrentThreadId();
            } else if (roHr != RPC_E_CHANGED_MODE) {
                return false;
            }
        }
        ComPtr<IDXGIDevice> dxgi;
        if (FAILED(d3dDevice.As(&dxgi)) || !dxgi) return false;
        ComPtr<IInspectable> insp;
        if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), &insp)) || !insp) return false;
        winrt::copy_from_abi(rtDevice, insp.Get());
        return static_cast<bool>(rtDevice);
    }

    uint64_t subscribeLiveMonitor(HMONITOR mon, HWND notifyHwnd, UINT notifyMsg) {
        if (!gpuPipelineReady || !d3dDevice || !mon) return 0;
        std::lock_guard<std::mutex> lk(liveMu);
        if (!ensureWinRtDeviceLocked()) return 0;

        std::shared_ptr<LiveMonitorSession> sess;
        auto it = liveMonitors.find(mon);
        if (it != liveMonitors.end() && it->second && it->second->pending) {
            bool closed = false;
            {
                std::lock_guard<std::mutex> plk(it->second->pending->mu);
                closed = it->second->pending->closedByOs || it->second->pending->stopped;
            }
            if (closed) {
                it->second->stop();
                liveMonitors.erase(it);
            } else {
                sess = it->second;
            }
        }
        if (!sess) {
            sess = std::make_shared<LiveMonitorSession>();
            if (!sess->start(rtDevice, mon)) {
                return 0;
            }
            liveMonitors[mon] = sess;
            SD_LOG_INFO("glass", "Live WGC monitor backdrop started (%dx%d)",
                sess->size.Width, sess->size.Height);
        }

        const uint64_t id = nextLiveSubId++;
        auto sub = std::make_shared<LiveSubscriber>();
        sub->id = id;
        sub->notifyHwnd = notifyHwnd;
        sub->notifyMsg = notifyMsg;
        {
            std::lock_guard<std::mutex> plk(sess->pending->mu);
            sess->pending->subscribers.push_back(std::move(sub));
        }
        sess->setPaused(false);
        return id;
    }

    void updateLiveSubscriberNotify(HMONITOR mon, uint64_t subId, HWND notifyHwnd, UINT notifyMsg) {
        if (!mon || subId == 0) return;
        std::shared_ptr<LiveMonitorSession> sess;
        {
            std::lock_guard<std::mutex> lk(liveMu);
            auto it = liveMonitors.find(mon);
            if (it == liveMonitors.end()) return;
            sess = it->second;
        }
        if (!sess || !sess->pending) return;
        std::lock_guard<std::mutex> plk(sess->pending->mu);
        for (const auto& sub : sess->pending->subscribers) {
            if (sub && sub->id == subId) {
                sub->notifyHwnd = notifyHwnd;
                sub->notifyMsg = notifyMsg;
                sub->notified.store(false, std::memory_order_release);
                break;
            }
        }
    }

    void unsubscribeLiveMonitor(HMONITOR mon, uint64_t subId) {
        if (!mon || subId == 0) return;
        std::shared_ptr<LiveMonitorSession> parkSess;
        {
            std::lock_guard<std::mutex> lk(liveMu);
            auto it = liveMonitors.find(mon);
            if (it == liveMonitors.end() || !it->second) return;
            auto& sess = it->second;
            bool empty = false;
            if (sess->pending) {
                std::lock_guard<std::mutex> plk(sess->pending->mu);
                auto& subs = sess->pending->subscribers;
                subs.erase(std::remove_if(subs.begin(), subs.end(),
                    [subId](const std::shared_ptr<LiveSubscriber>& s) { return !s || s->id == subId; }),
                    subs.end());
                empty = subs.empty();
            } else {
                empty = true;
            }
            if (empty) {
                // Park the persistent WGC monitor session instead of destroying/recreating the frame pool on every
                // popup close (Windows 11 + AMD WDDM leaks ~32-64 MB of Dedicated VRAM per pool close/recreate).
                // Full teardown still runs cleanly in stopAllLiveMonitorsAndTrim() on VRAM sleep & shutdown.
                parkSess = sess;
            }
        }
        if (parkSess) {
            parkSess->setPaused(true);
            SD_LOG_INFO("glass", "Live WGC monitor backdrop parked (0 active glass surfaces, frames=%llu)",
                static_cast<unsigned long long>(parkSess->activeSessionFrames));
        }
    }

    bool consumeLiveMonitorFrame(
        HMONITOR mon,
        uint64_t subId,
        RECT& outMonRect,
        ComPtr<ID3D11Texture2D>& outTex,
        int& outW,
        int& outH,
        uint64_t& outSeq) {
        outTex.Reset();
        outW = outH = 0;
        outSeq = 0;
        if (!gpuPipelineReady || !d3dDevice || !d3dCtx || !mon || subId == 0) return false;

        std::shared_ptr<LiveMonitorSession> sess;
        direct3d::IDirect3DDevice devCopy{ nullptr };
        {
            std::lock_guard<std::mutex> lk(liveMu);
            auto it = liveMonitors.find(mon);
            if (it == liveMonitors.end() || !it->second) return false;
            sess = it->second;
            devCopy = rtDevice;
        }
        if (!sess || !sess->pending) return false;

        std::lock_guard<std::mutex> slk(sess->sessionMu);
        capture::Direct3D11CaptureFrame frame{ nullptr };
        {
            std::lock_guard<std::mutex> plk(sess->pending->mu);
            for (const auto& sub : sess->pending->subscribers) {
                if (sub && sub->id == subId) {
                    sub->notified.store(false, std::memory_order_release);
                    break;
                }
            }
            if (sess->pending->stopped || sess->pending->closedByOs) return false;
            if (sess->pending->frame) {
                frame = std::move(sess->pending->frame);
                sess->pending->frame = nullptr;
            }
        }

        // Refresh monitor origin in case display arrangement shifted without resolution change.
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            sess->monitorRect = mi.rcMonitor;
        }

        if (frame) {
            try {
                const auto contentSize = frame.ContentSize();
                {
                    auto access = frame.Surface().as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                    ComPtr<ID3D11Texture2D> srcTex;
                    if (SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&srcTex))) && srcTex) {
                        D3D11_TEXTURE2D_DESC srcDesc{};
                        srcTex->GetDesc(&srcDesc);
                        if (srcDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM && srcDesc.Width > 0 && srcDesc.Height > 0) {
                            if (!sess->monitorTex ||
                                sess->monTexW != static_cast<int>(srcDesc.Width) ||
                                sess->monTexH != static_cast<int>(srcDesc.Height)) {
                                sess->monitorTex.Reset();
                                D3D11_TEXTURE2D_DESC td{};
                                td.Width = srcDesc.Width;
                                td.Height = srcDesc.Height;
                                td.MipLevels = 1;
                                td.ArraySize = 1;
                                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                                td.SampleDesc.Count = 1;
                                td.Usage = D3D11_USAGE_DEFAULT;
                                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                                if (SUCCEEDED(d3dDevice->CreateTexture2D(&td, nullptr, &sess->monitorTex))) {
                                    sess->monTexW = static_cast<int>(srcDesc.Width);
                                    sess->monTexH = static_cast<int>(srcDesc.Height);
                                } else {
                                    sess->monTexW = sess->monTexH = 0;
                                }
                            }
                            if (sess->monitorTex) {
                                d3dCtx->CopyResource(sess->monitorTex.Get(), srcTex.Get());
                                ++sess->frameSeq;
                                ++sess->activeSessionFrames;
                            }
                        }
                    }
                }
                const bool sizeChanged = (contentSize.Width > 0 && contentSize.Height > 0) &&
                    (contentSize.Width != sess->size.Width || contentSize.Height != sess->size.Height);
                frame.Close();
                frame = nullptr;
                if (sizeChanged && devCopy && sess->pool) {
                    {
                        std::lock_guard<std::mutex> plk(sess->pending->mu);
                        sess->pending->recreating = true;
                    }
                    try {
                        sess->pool.Recreate(
                            devCopy,
                            directx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                            1,
                            contentSize);
                        sess->size = contentSize;
                    } catch (...) {}
                    {
                        std::lock_guard<std::mutex> plk(sess->pending->mu);
                        sess->pending->recreating = false;
                    }
                }
            } catch (...) {
                try { frame.Close(); } catch (...) {}
            }
        }

        if (!sess->monitorTex || sess->frameSeq == 0) return false;
        outMonRect = sess->monitorRect;
        outTex = sess->monitorTex;
        outW = sess->monTexW;
        outH = sess->monTexH;
        outSeq = sess->frameSeq;
        return true;
    }

    void stopAllLiveMonitorsAndTrim() noexcept {
        std::map<HMONITOR, std::shared_ptr<LiveMonitorSession>> toStop;
        {
            std::lock_guard<std::mutex> lk(liveMu);
            toStop.swap(liveMonitors);
        }
        for (auto& [mon, sess] : toStop) {
            (void)mon;
            if (sess) sess->stop();
        }
        if (d3dCtx) {
            d3dCtx->ClearState();
            d3dCtx->Flush();
        }
        ComPtr<IDXGIDevice3> d3;
        if (d3dDevice && SUCCEEDED(d3dDevice.As(&d3)) && d3) {
            d3->Trim();
        }
        SD_LOG_INFO("glass", "SharedGpuResources live WGC monitors stopped & GPU trimmed (%zu stopped)",
            toStop.size());
    }

    ~SharedGpuResources() {
        std::map<HMONITOR, std::shared_ptr<LiveMonitorSession>> toStop;
        {
            std::lock_guard<std::mutex> lk(liveMu);
            toStop.swap(liveMonitors);
        }
        for (auto& [mon, sess] : toStop) {
            (void)mon;
            if (sess) sess->stop();
        }
        rtDevice = nullptr;
        rasterizer.Reset();
        blendOpaque.Reset();
        linClamp.Reset();
        ps.Reset();
        vs.Reset();
        dcomp.Reset();
        d2dDevice.Reset();
        roundStroke.Reset();
        d2dFactory.Reset();
        dxgiFactory.Reset();
        d3dCtx.Reset();
        d3dDevice.Reset();
        dwrite.Reset();
        wic.Reset();
        // Release ALL COM/WinRT objects BEFORE calling RoUninitialize() so proxies never tear down after uninit.
        if (roInitialized && GetCurrentThreadId() == roInitThreadId) {
            RoUninitialize();
            roInitialized = false;
        }
    }
};

namespace {

bool getCompiledGlassBytecode(ComPtr<ID3DBlob>& outVs, ComPtr<ID3DBlob>& outPs) {
    static std::mutex mu;
    static ComPtr<ID3DBlob> cachedVs;
    static ComPtr<ID3DBlob> cachedPs;
    std::lock_guard<std::mutex> lk(mu);
    if (cachedVs && cachedPs) {
        outVs = cachedVs;
        outPs = cachedPs;
        return true;
    }
    ComPtr<ID3DBlob> vsB, psB, errB;
    constexpr UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
    const HRESULT vsHr = D3DCompile(kSharedLiquidGlassShader, sizeof(kSharedLiquidGlassShader) - 1,
        nullptr, nullptr, nullptr, "VSMain", "vs_5_0", flags, 0, &vsB, &errB);
    if (FAILED(vsHr) && errB) {
        SD_LOG_ERROR("glass", "LiquidGlass VSMain compile failed: %.*s",
            static_cast<int>(errB->GetBufferSize()), static_cast<const char*>(errB->GetBufferPointer()));
    }
    errB.Reset();
    const HRESULT psHr = SUCCEEDED(vsHr)
        ? D3DCompile(kSharedLiquidGlassShader, sizeof(kSharedLiquidGlassShader) - 1,
            nullptr, nullptr, nullptr, "PSMain", "ps_5_0", flags, 0, &psB, &errB)
        : E_FAIL;
    if (FAILED(psHr) && errB) {
        SD_LOG_ERROR("glass", "LiquidGlass PSMain compile failed: %.*s",
            static_cast<int>(errB->GetBufferSize()), static_cast<const char*>(errB->GetBufferPointer()));
    }
    if (FAILED(vsHr) || FAILED(psHr) || !vsB || !psB) return false;
    cachedVs = vsB;
    cachedPs = psB;
    outVs = cachedVs;
    outPs = cachedPs;
    return true;
}

} // namespace

std::shared_ptr<LiquidGlassSurface::SharedGpuResources> LiquidGlassSurface::acquireSharedGpuResources(bool createIfMissing) {
    static std::mutex mu;
    static std::weak_ptr<LiquidGlassSurface::SharedGpuResources> weakRes;
    std::lock_guard<std::mutex> lk(mu);
    if (auto existing = weakRes.lock()) {
        if (!createIfMissing) {
            return existing;
        }
        if (!existing->d3dDevice || SUCCEEDED(existing->d3dDevice->GetDeviceRemovedReason())) {
            return existing;
        }
    }
    if (!createIfMissing) {
        return nullptr;
    }

    auto res = std::make_shared<LiquidGlassSurface::SharedGpuResources>();
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&res->wic));
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(res->dwrite.GetAddressOf()));

    D2D1_FACTORY_OPTIONS fo{};
    D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory1), &fo,
        reinterpret_cast<void**>(res->d2dFactory.GetAddressOf()));
    if (res->d2dFactory) {
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        res->d2dFactory->CreateStrokeStyle(&sp, nullptr, 0, &res->roundStroke);
    }

    UINT d3dFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL flOut = D3D_FEATURE_LEVEL_11_0;
    static constexpr D3D_FEATURE_LEVEL kLevels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
    };
    HRESULT d3dHr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, d3dFlags,
        kLevels, static_cast<UINT>(std::size(kLevels)), D3D11_SDK_VERSION,
        &res->d3dDevice, &flOut, &res->d3dCtx);
    if (FAILED(d3dHr) || !res->d3dDevice) {
        d3dHr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, d3dFlags,
            kLevels, static_cast<UINT>(std::size(kLevels)), D3D11_SDK_VERSION,
            &res->d3dDevice, &flOut, &res->d3dCtx);
    }

    if (SUCCEEDED(d3dHr) && res->d3dDevice) {
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(res->d3dDevice.As(&mt)) && mt) {
            mt->SetMultithreadProtected(TRUE);
        }
        ComPtr<IDXGIDevice1> dxgi1;
        if (SUCCEEDED(res->d3dDevice.As(&dxgi1)) && dxgi1) {
            dxgi1->SetMaximumFrameLatency(1);
        }
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adp;
        if (SUCCEEDED(res->d3dDevice.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adp)) &&
            SUCCEEDED(adp->GetParent(IID_PPV_ARGS(&res->dxgiFactory))) &&
            res->d2dFactory &&
            SUCCEEDED(res->d2dFactory->CreateDevice(dxgi.Get(), &res->d2dDevice)) &&
            SUCCEEDED(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&res->dcomp)))) {

            ComPtr<ID3DBlob> vsB, psB;
            if (getCompiledGlassBytecode(vsB, psB) &&
                SUCCEEDED(res->d3dDevice->CreateVertexShader(vsB->GetBufferPointer(), vsB->GetBufferSize(), nullptr, &res->vs)) &&
                SUCCEEDED(res->d3dDevice->CreatePixelShader(psB->GetBufferPointer(), psB->GetBufferSize(), nullptr, &res->ps))) {

                D3D11_SAMPLER_DESC sd{};
                sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
                sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
                sd.MaxLOD = D3D11_FLOAT32_MAX;

                D3D11_BLEND_DESC bd{};
                bd.RenderTarget[0].BlendEnable = FALSE;
                bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

                D3D11_RASTERIZER_DESC rd{};
                rd.FillMode = D3D11_FILL_SOLID;
                rd.CullMode = D3D11_CULL_NONE;
                rd.DepthClipEnable = TRUE;

                if (SUCCEEDED(res->d3dDevice->CreateSamplerState(&sd, &res->linClamp)) &&
                    SUCCEEDED(res->d3dDevice->CreateBlendState(&bd, &res->blendOpaque)) &&
                    SUCCEEDED(res->d3dDevice->CreateRasterizerState(&rd, &res->rasterizer))) {
                    res->gpuPipelineReady = true;
                }
            }
        }
    }
    weakRes = res;
    return res;
}

bool LiquidGlassSurface::acquireSharedD3D11(SharedD3D11Handle& out) {
    out = SharedD3D11Handle{};
    auto res = acquireSharedGpuResources();
    if (!res || !res->d3dDevice || !res->d3dCtx) return false;
    out.keepAlive = res;
    out.device = res->d3dDevice;
    out.context = res->d3dCtx;
    return true;
}

LiquidGlassSurface::~LiquidGlassSurface() {
    shutdown();
}

void LiquidGlassSurface::trimGpuResources() const noexcept {
    if (!d3dDevice_) return;
    if (d3dCtx_) d3dCtx_->Flush();
    ComPtr<IDXGIDevice3> d3;
    if (SUCCEEDED(d3dDevice_.As(&d3)) && d3) {
        d3->Trim();
    }
}

bool LiquidGlassSurface::init(HWND targetHwnd) {
    if (initialized_) return true;
    targetHwnd_ = targetHwnd;
    shared_ = acquireSharedGpuResources();
    if (!shared_) return false;

    wic_ = shared_->wic;
    dwrite_ = shared_->dwrite;
    d2dFactory_ = shared_->d2dFactory;
    roundStroke_ = shared_->roundStroke;

    if (shared_->gpuPipelineReady && shared_->d3dDevice && shared_->d2dDevice && shared_->dcomp && targetHwnd) {
        d3dDevice_ = shared_->d3dDevice;
        d3dCtx_ = shared_->d3dCtx;
        dxgiFactory_ = shared_->dxgiFactory;
        d2dDevice_ = shared_->d2dDevice;
        dcomp_ = shared_->dcomp;
        vs_ = shared_->vs;
        ps_ = shared_->ps;
        linClamp_ = shared_->linClamp;
        blendOpaque_ = shared_->blendOpaque;
        rasterizer_ = shared_->rasterizer;

        D3D11_BUFFER_DESC cbd{ sizeof(SharedGlassConstants), D3D11_USAGE_DYNAMIC,
            D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };

        if (SUCCEEDED(d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2dCtx_)) &&
            SUCCEEDED(d3dDevice_->CreateBuffer(&cbd, nullptr, &cb_)) &&
            SUCCEEDED(dcomp_->CreateTargetForHwnd(targetHwnd, TRUE, &dcompTarget_)) &&
            SUCCEEDED(dcomp_->CreateVisual(&dcompVisual_))) {
            gpuReady_ = true;
        }
    }

    initialized_ = (d2dFactory_ && dwrite_);
    return initialized_;
}

void LiquidGlassSurface::shutdown() {
    setLiveBackdropActive(false, nullptr, 0, 0, 0, 0, 0);
    gpuBmpCache_.clear();
    if (bgScratchDc_) {
        if (bgScratchOldBm_) SelectObject(bgScratchDc_, bgScratchOldBm_);
        DeleteDC(bgScratchDc_);
        bgScratchDc_ = nullptr;
    }
    if (bgScratchHbm_) {
        DeleteObject(bgScratchHbm_);
        bgScratchHbm_ = nullptr;
    }
    bgScratchOldBm_ = nullptr;
    bgScratchBits_ = nullptr;
    bgScratchW_ = bgScratchH_ = 0;
    captureBuf_.clear();
    captureBuf_.shrink_to_fit();

    testReadbackTex_.Reset();
    testRbW_ = testRbH_ = 0;
    uiD2dTgt_.Reset();
    uiSrv_.Reset();
    uiTex_.Reset();
    uiW_ = uiH_ = 0;
    bgSrv_.Reset();
    bgTex_.Reset();
    bgW_ = bgH_ = 0;
    bgValidMinU_ = bgValidMinV_ = 0.0f;
    bgValidMaxU_ = bgValidMaxV_ = 1.0f;
    rtv_.Reset();
    backBuffer_.Reset();
    swapChain_.Reset();
    dcompVisual_.Reset();
    dcompTarget_.Reset();
    trimGpuResources();
    dcomp_.Reset();
    rasterizer_.Reset();
    blendOpaque_.Reset();
    linClamp_.Reset();
    cb_.Reset();
    ps_.Reset();
    vs_.Reset();
    texts_ = GlassTextFormats{};
    roundStroke_.Reset();
    d2dCtx_.Reset();
    d2dDevice_.Reset();
    d2dFactory_.Reset();
    dxgiFactory_.Reset();
    d3dCtx_.Reset();
    d3dDevice_.Reset();
    dwrite_.Reset();
    wic_.Reset();
    shared_.reset();
    targetHwnd_ = nullptr;
    canvasW_ = canvasH_ = 0;
    gpuReady_ = false;
    initialized_ = false;
}

void LiquidGlassSurface::suspendGpuForSleep() {
    setLiveBackdropActive(false, nullptr, 0, 0, 0, 0, 0);
    gpuBmpCache_.clear();
    if (bgScratchDc_) {
        if (bgScratchOldBm_) SelectObject(bgScratchDc_, bgScratchOldBm_);
        DeleteDC(bgScratchDc_);
        bgScratchDc_ = nullptr;
    }
    if (bgScratchHbm_) {
        DeleteObject(bgScratchHbm_);
        bgScratchHbm_ = nullptr;
    }
    bgScratchOldBm_ = nullptr;
    bgScratchBits_ = nullptr;
    bgScratchW_ = bgScratchH_ = 0;
    captureBuf_.clear();
    captureBuf_.shrink_to_fit();

    testReadbackTex_.Reset();
    testRbW_ = testRbH_ = 0;
    uiD2dTgt_.Reset();
    uiSrv_.Reset();
    uiTex_.Reset();
    uiW_ = uiH_ = 0;
    bgSrv_.Reset();
    bgTex_.Reset();
    bgW_ = bgH_ = 0;
    bgValidMinU_ = bgValidMinV_ = 0.0f;
    bgValidMaxU_ = bgValidMaxV_ = 1.0f;
    if (d3dCtx_) {
        d3dCtx_->OMSetRenderTargets(0, nullptr, nullptr);
    }
    if (dcompVisual_ && dcomp_) {
        dcompVisual_->SetContent(nullptr);
        dcomp_->Commit();
    }
    rtv_.Reset();
    backBuffer_.Reset();
    swapChain_.Reset();
    canvasW_ = canvasH_ = 0;
    trimGpuResources();
}

void LiquidGlassSurface::releaseSharedGpuForSleep() noexcept {
    if (auto sp = acquireSharedGpuResources(false)) {
        sp->stopAllLiveMonitorsAndTrim();
    }
}

bool LiquidGlassSurface::recoverIfDeviceLost() {
    if (!initialized_ || !targetHwnd_) return false;
    const bool deviceLost = !gpuReady_ || !d3dDevice_ || FAILED(d3dDevice_->GetDeviceRemovedReason());
    if (!deviceLost) return true;
    const ULONGLONG now = GetTickCount64();
    if (lastRecoveryTick_ != 0 && now - lastRecoveryTick_ < 500) return false;
    lastRecoveryTick_ = now;

    const HWND savedHwnd = targetHwnd_;
    const int savedCanvasW = canvasW_;
    const int savedCanvasH = canvasH_;
    const int savedUiW = uiW_;
    const int savedUiH = uiH_;
    const float savedDpi = texts_.builtDpi;
    shutdown();
    if (!init(savedHwnd) || !gpuReady_) return false;
    if (savedDpi > 0.0f) ensureTexts(savedDpi);
    if (savedCanvasW > 0 && savedCanvasH > 0) {
        ensureSwapChainSize(savedCanvasW, savedCanvasH);
    }
    if (savedUiW > 0 && savedUiH > 0) {
        ensureUiTextureSize(savedUiW, savedUiH);
    }
    return gpuReady_;
}

bool LiquidGlassSurface::ensureSwapChainSize(int w, int h) {
    if (w <= 0 || h <= 0) return false;
    if (!gpuReady_ || (d3dDevice_ && FAILED(d3dDevice_->GetDeviceRemovedReason()))) {
        if (!recoverIfDeviceLost()) return false;
    }
    if (!gpuReady_) return false;
    if (swapChain_ && canvasW_ == w && canvasH_ == h && rtv_) return true;

    if (!swapChain_) {
        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = static_cast<UINT>(w);
        scd.Height = static_cast<UINT>(h);
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        if (FAILED(dxgiFactory_->CreateSwapChainForComposition(d3dDevice_.Get(), &scd, nullptr, &swapChain_)) ||
            FAILED(dcompVisual_->SetContent(swapChain_.Get())) ||
            FAILED(dcompTarget_->SetRoot(dcompVisual_.Get()))) {
            gpuReady_ = false;
            return false;
        }
    } else {
        d3dCtx_->OMSetRenderTargets(0, nullptr, nullptr);
        rtv_.Reset();
        backBuffer_.Reset();
        const HRESULT rhr = swapChain_->ResizeBuffers(0, static_cast<UINT>(w), static_cast<UINT>(h),
            DXGI_FORMAT_UNKNOWN, 0);
        if (FAILED(rhr)) {
            if (rhr == DXGI_ERROR_DEVICE_REMOVED || rhr == DXGI_ERROR_DEVICE_RESET) {
                gpuReady_ = false;
            }
            return false;
        }
    }
    if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer_))) ||
        FAILED(d3dDevice_->CreateRenderTargetView(backBuffer_.Get(), nullptr, &rtv_))) {
        rtv_.Reset();
        backBuffer_.Reset();
        return false;
    }
    canvasW_ = w;
    canvasH_ = h;
    dcomp_->Commit();
    return true;
}

bool LiquidGlassSurface::ensureUiTextureSize(int w, int h) {
    if (w <= 0 || h <= 0) return false;
    if (!gpuReady_ || (d3dDevice_ && FAILED(d3dDevice_->GetDeviceRemovedReason()))) {
        if (!recoverIfDeviceLost()) return false;
    }
    if (!gpuReady_ || !d2dCtx_) return false;
    if (uiTex_ && uiSrv_ && uiD2dTgt_ && uiW_ == w && uiH_ == h) return true;

    gpuBmpCache_.clear();
    uiD2dTgt_.Reset();
    uiSrv_.Reset();
    uiTex_.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(w);
    td.Height = static_cast<UINT>(h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    ComPtr<IDXGISurface> dxSurf;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));

    if (FAILED(d3dDevice_->CreateTexture2D(&td, nullptr, &uiTex_)) ||
        FAILED(d3dDevice_->CreateShaderResourceView(uiTex_.Get(), nullptr, &uiSrv_)) ||
        FAILED(uiTex_.As(&dxSurf)) ||
        FAILED(d2dCtx_->CreateBitmapFromDxgiSurface(dxSurf.Get(), &bp, &uiD2dTgt_))) {
        uiD2dTgt_.Reset();
        uiSrv_.Reset();
        uiTex_.Reset();
        return false;
    }
    uiW_ = w;
    uiH_ = h;
    return true;
}

bool LiquidGlassSurface::ensureBgTextureSize(int w, int h) {
    if (!gpuReady_ || w <= 0 || h <= 0) return false;
    if (bgTex_ && bgSrv_ && bgW_ == w && bgH_ == h) return true;
    bgSrv_.Reset();
    bgTex_.Reset();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(w);
    td.Height = static_cast<UINT>(h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(d3dDevice_->CreateTexture2D(&td, nullptr, &bgTex_)) ||
        FAILED(d3dDevice_->CreateShaderResourceView(bgTex_.Get(), nullptr, &bgSrv_))) {
        bgSrv_.Reset();
        bgTex_.Reset();
        bgW_ = bgH_ = 0;
        return false;
    }
    bgW_ = w;
    bgH_ = h;
    return true;
}

void LiquidGlassSurface::uploadBgRgbaPixels(int w, int h, const uint8_t* pixelsBgra) {
    if (!gpuReady_ || w <= 0 || h <= 0 || !pixelsBgra) return;
    if (!ensureBgTextureSize(w, h)) return;
    d3dCtx_->UpdateSubresource(bgTex_.Get(), 0, nullptr, pixelsBgra, static_cast<UINT>(w) * 4u, 0);
    bgValidMinU_ = 0.0f;
    bgValidMinV_ = 0.0f;
    bgValidMaxU_ = 1.0f;
    bgValidMaxV_ = 1.0f;
}

void LiquidGlassSurface::setLiveBackdropActive(
    bool active,
    HWND notifyHwnd,
    UINT notifyMsg,
    int screenX,
    int screenY,
    int w,
    int h) {
    if (!active || !gpuReady_ || !shared_ || w <= 0 || h <= 0) {
        if (liveSubId_ != 0 && liveMon_ && shared_) {
            shared_->unsubscribeLiveMonitor(liveMon_, liveSubId_);
        }
        liveActive_ = false;
        liveSubId_ = 0;
        liveMon_ = nullptr;
        liveNotifyHwnd_ = nullptr;
        liveNotifyMsg_ = 0;
        lastLiveSeq_ = 0;
        return;
    }

    // Safety guard: only enable live WGC monitor capture if this glass window is truly excluded from capture;
    // otherwise WGC would capture this glass window itself and cause a 60 FPS hall-of-mirrors feedback loop.
    DWORD aff = WDA_NONE;
    if (!targetHwnd_ || !GetWindowDisplayAffinity(targetHwnd_, &aff) || aff != WDA_EXCLUDEFROMCAPTURE) {
        if (liveSubId_ != 0 && liveMon_ && shared_) {
            shared_->unsubscribeLiveMonitor(liveMon_, liveSubId_);
        }
        liveActive_ = false;
        liveSubId_ = 0;
        liveMon_ = nullptr;
        return;
    }

    const RECT rc{ screenX, screenY, screenX + w, screenY + h };
    const HMONITOR targetMon = MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
    if (!targetMon) return;

    if (liveActive_ && liveMon_ == targetMon && liveSubId_ != 0) {
        if (liveNotifyHwnd_ != notifyHwnd || liveNotifyMsg_ != notifyMsg) {
            liveNotifyHwnd_ = notifyHwnd;
            liveNotifyMsg_ = notifyMsg;
            shared_->updateLiveSubscriberNotify(liveMon_, liveSubId_, notifyHwnd, notifyMsg);
        }
        if (liveX_ != screenX || liveY_ != screenY || liveW_ != w || liveH_ != h) {
            liveX_ = screenX;
            liveY_ = screenY;
            liveW_ = w;
            liveH_ = h;
            lastLiveSeq_ = 0;
        }
        return;
    }

    if (liveSubId_ != 0 && liveMon_) {
        shared_->unsubscribeLiveMonitor(liveMon_, liveSubId_);
        liveSubId_ = 0;
        liveMon_ = nullptr;
    }

    liveX_ = screenX;
    liveY_ = screenY;
    liveW_ = w;
    liveH_ = h;
    liveNotifyHwnd_ = notifyHwnd;
    liveNotifyMsg_ = notifyMsg;
    lastLiveSeq_ = 0;

    const uint64_t id = shared_->subscribeLiveMonitor(targetMon, notifyHwnd, notifyMsg);
    if (id != 0) {
        liveMon_ = targetMon;
        liveSubId_ = id;
        liveActive_ = true;
    } else {
        liveActive_ = false;
    }
}

bool LiquidGlassSurface::consumeLiveBackdropFrame() {
    if (!liveActive_ || !gpuReady_ || !shared_ || liveSubId_ == 0 || !liveMon_ || liveW_ <= 0 || liveH_ <= 0) {
        return false;
    }

    RECT monRect{};
    ComPtr<ID3D11Texture2D> monTex;
    int monTexW = 0;
    int monTexH = 0;
    uint64_t seq = 0;
    if (!shared_->consumeLiveMonitorFrame(liveMon_, liveSubId_, monRect, monTex, monTexW, monTexH, seq)) {
        return false;
    }
    if (!monTex || seq == 0) return false;
    if (seq == lastLiveSeq_ && bgTex_ && bgSrv_ && bgW_ == liveW_ && bgH_ == liveH_) {
        return false;
    }
    if (!ensureBgTextureSize(liveW_, liveH_)) return false;

    const int relX = liveX_ - monRect.left;
    const int relY = liveY_ - monRect.top;
    const int srcL = std::clamp(relX, 0, monTexW);
    const int srcT = std::clamp(relY, 0, monTexH);
    const int srcR = std::clamp(relX + liveW_, 0, monTexW);
    const int srcB = std::clamp(relY + liveH_, 0, monTexH);
    const int copyW = srcR - srcL;
    const int copyH = srcB - srcT;
    if (copyW > 0 && copyH > 0) {
        const UINT dstX = static_cast<UINT>(srcL - relX);
        const UINT dstY = static_cast<UINT>(srcT - relY);
        D3D11_BOX box{};
        box.left = static_cast<UINT>(srcL);
        box.top = static_cast<UINT>(srcT);
        box.front = 0;
        box.right = static_cast<UINT>(srcR);
        box.bottom = static_cast<UINT>(srcB);
        box.back = 1;
        d3dCtx_->CopySubresourceRegion(bgTex_.Get(), 0, dstX, dstY, 0, monTex.Get(), 0, &box);

        // Clamp shader UV sampling strictly to the populated subrect so edge-overhang popups never sample
        // uninitialized black or stale margin strips along screen edges.
        const float invW = 1.0f / static_cast<float>(liveW_);
        const float invH = 1.0f / static_cast<float>(liveH_);
        bgValidMinU_ = (static_cast<float>(dstX) + 0.5f) * invW;
        bgValidMinV_ = (static_cast<float>(dstY) + 0.5f) * invH;
        bgValidMaxU_ = (static_cast<float>(dstX + static_cast<UINT>(copyW)) - 0.5f) * invW;
        bgValidMaxV_ = (static_cast<float>(dstY + static_cast<UINT>(copyH)) - 0.5f) * invH;
        if (bgValidMaxU_ < bgValidMinU_) bgValidMaxU_ = bgValidMinU_;
        if (bgValidMaxV_ < bgValidMinV_) bgValidMaxV_ = bgValidMinV_;
    }

    lastLiveSeq_ = seq;
    ++liveFramesConsumed_;
    return true;
}

void LiquidGlassSurface::captureScreenRectAsBg(int sx, int sy, int w, int h, bool forceSyntheticIfBlack) {
    if (!gpuReady_ || w <= 0 || h <= 0) return;
    const size_t totalBytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;

    bool gotScreen = false;
    if (HDC screenDc = GetDC(nullptr)) {
        if (!bgScratchDc_ || !bgScratchHbm_ || !bgScratchBits_ || bgScratchW_ != w || bgScratchH_ != h) {
            if (bgScratchDc_) {
                if (bgScratchOldBm_) SelectObject(bgScratchDc_, bgScratchOldBm_);
                DeleteDC(bgScratchDc_);
                bgScratchDc_ = nullptr;
            }
            if (bgScratchHbm_) {
                DeleteObject(bgScratchHbm_);
                bgScratchHbm_ = nullptr;
            }
            bgScratchOldBm_ = nullptr;
            bgScratchBits_ = nullptr;
            bgScratchW_ = bgScratchH_ = 0;

            bgScratchDc_ = CreateCompatibleDC(screenDc);
            if (bgScratchDc_) {
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = w;
                bi.bmiHeader.biHeight = -h;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                bgScratchHbm_ = CreateDIBSection(screenDc, &bi, DIB_RGB_COLORS, &bgScratchBits_, nullptr, 0);
                if (bgScratchHbm_ && bgScratchBits_) {
                    bgScratchOldBm_ = SelectObject(bgScratchDc_, bgScratchHbm_);
                    bgScratchW_ = w;
                    bgScratchH_ = h;
                } else {
                    if (bgScratchHbm_) { DeleteObject(bgScratchHbm_); bgScratchHbm_ = nullptr; }
                    DeleteDC(bgScratchDc_);
                    bgScratchDc_ = nullptr;
                    bgScratchBits_ = nullptr;
                }
            }
        }
        if (bgScratchDc_ && bgScratchBits_) {
            if (BitBlt(bgScratchDc_, 0, 0, w, h, screenDc, sx, sy, SRCCOPY)) {
                gotScreen = true;
            }
        }
        ReleaseDC(nullptr, screenDc);
    }

    if (gotScreen && !forceSyntheticIfBlack) {
        // PSMain only samples RGB from bgTex (never alpha), so upload directly from the reused DIB without CPU copy/pass.
        uploadBgRgbaPixels(w, h, static_cast<const uint8_t*>(bgScratchBits_));
        return;
    }

    if (gotScreen) {
        const auto* raw = static_cast<const uint8_t*>(bgScratchBits_);
        bool anyColor = false;
        for (size_t i = 0; i + 2 < totalBytes; i += 64) {
            if ((raw[i + 0] | raw[i + 1] | raw[i + 2]) > 8) {
                anyColor = true;
                break;
            }
        }
        if (anyColor) {
            uploadBgRgbaPixels(w, h, raw);
            return;
        }
    }

    captureBuf_.resize(totalBytes);
    for (int y = 0; y < h; ++y) {
        const float fy = static_cast<float>(y) / static_cast<float>(std::max(1, h - 1));
        for (int x = 0; x < w; ++x) {
            const float fx = static_cast<float>(x) / static_cast<float>(std::max(1, w - 1));
            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
            captureBuf_[idx + 0] = static_cast<uint8_t>(90.0f + 130.0f * (1.0f - fx) * fy);
            captureBuf_[idx + 1] = static_cast<uint8_t>(55.0f + 95.0f * fx);
            captureBuf_[idx + 2] = static_cast<uint8_t>(145.0f + 95.0f * fx * (1.0f - fy));
            captureBuf_[idx + 3] = 255;
        }
    }
    uploadBgRgbaPixels(w, h, captureBuf_.data());
}

bool LiquidGlassSurface::ensureDibSurface(GlassDibSurface& s, int w, int h) {
    if (w <= 0 || h <= 0 || !wic_ || !d2dFactory_) return false;
    if (s.w == w && s.h == h && s.rt && s.memDc && s.wicBmp) return true;
    s.release();
    HDC screenDc = GetDC(nullptr);
    s.memDc = CreateCompatibleDC(screenDc);
    if (screenDc) ReleaseDC(nullptr, screenDc);
    if (!s.memDc) return false;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    s.hbm = CreateDIBSection(s.memDc, &bi, DIB_RGB_COLORS, &s.bits, nullptr, 0);
    if (!s.hbm || !s.bits) { s.release(); return false; }
    s.oldBm = SelectObject(s.memDc, s.hbm);
    s.w = w;
    s.h = h;
    const D2D1_RENDER_TARGET_PROPERTIES rtp = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    if (FAILED(wic_->CreateBitmapFromMemory(static_cast<UINT>(w), static_cast<UINT>(h),
            GUID_WICPixelFormat32bppPBGRA, static_cast<UINT>(w) * 4u,
            static_cast<UINT>(w) * static_cast<UINT>(h) * 4u,
            static_cast<BYTE*>(s.bits), &s.wicBmp)) ||
        FAILED(d2dFactory_->CreateWicBitmapRenderTarget(s.wicBmp.Get(), rtp, &s.rt))) {
        s.release();
        return false;
    }
    return true;
}

bool LiquidGlassSurface::ensureTexts(float dpi) {
    if (!dwrite_) return false;
    if (texts_.title && std::fabs(texts_.builtDpi - dpi) < 0.01f) return true;
    texts_ = GlassTextFormats{};
    texts_.builtDpi = dpi;
    auto mk = [&](ComPtr<IDWriteTextFormat>& out, DWRITE_FONT_WEIGHT weight, float szDip,
                  DWRITE_TEXT_ALIGNMENT hAlign, bool multiLine) {
        HRESULT hr = dwrite_->CreateTextFormat(L"Segoe UI Variable Text", nullptr, weight,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, szDip * dpi, L"zh-CN", &out);
        if (FAILED(hr) || !out) {
            dwrite_->CreateTextFormat(L"Microsoft YaHei UI", nullptr, weight,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, szDip * dpi, L"zh-CN", &out);
        }
        if (out) {
            out->SetTextAlignment(hAlign);
            out->SetParagraphAlignment(multiLine ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            out->SetWordWrapping(multiLine ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
            ComPtr<IDWriteInlineObject> ell;
            if (SUCCEEDED(dwrite_->CreateEllipsisTrimmingSign(out.Get(), &ell)) && ell) {
                out->SetTrimming(&trim, ell.Get());
            }
        }
    };
    mk(texts_.title,     DWRITE_FONT_WEIGHT_SEMI_BOLD, 14.5f, DWRITE_TEXT_ALIGNMENT_LEADING, false);
    mk(texts_.badge,     DWRITE_FONT_WEIGHT_MEDIUM,    11.2f, DWRITE_TEXT_ALIGNMENT_CENTER,  false);
    mk(texts_.itemLabel, DWRITE_FONT_WEIGHT_MEDIUM,    11.2f, DWRITE_TEXT_ALIGNMENT_CENTER,  true);
    mk(texts_.emptyHint, DWRITE_FONT_WEIGHT_NORMAL,    12.5f, DWRITE_TEXT_ALIGNMENT_CENTER,  false);
    mk(texts_.pillText,  DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.2f, DWRITE_TEXT_ALIGNMENT_CENTER,  false);
    mk(texts_.toastText, DWRITE_FONT_WEIGHT_SEMI_BOLD, 11.4f, DWRITE_TEXT_ALIGNMENT_CENTER,  false);
    return texts_.title && texts_.itemLabel && texts_.pillText;
}

ID2D1DeviceContext* LiquidGlassSurface::beginUiDraw() {
    if (!gpuReady_ || !d2dCtx_ || !uiD2dTgt_) return nullptr;
    d2dCtx_->SetTarget(uiD2dTgt_.Get());
    d2dCtx_->BeginDraw();
    d2dCtx_->Clear(D2D1::ColorF(0, 0, 0, 0));
    return d2dCtx_.Get();
}

void LiquidGlassSurface::endUiDraw() {
    if (!d2dCtx_) return;
    d2dCtx_->EndDraw();
    d2dCtx_->SetTarget(nullptr);
}

void LiquidGlassSurface::pruneBitmapCache(std::unordered_map<std::wstring, GlassCachedBitmap>& cache) {
    for (auto it = cache.begin(); it != cache.end();) {
        if (it->second.srcWeak.expired() || !it->second.bmp) {
            it = cache.erase(it);
        } else {
            ++it;
        }
    }
}

ID2D1Bitmap* LiquidGlassSurface::resolveBitmap(
    ID2D1RenderTarget* rt,
    std::unordered_map<std::wstring, GlassCachedBitmap>& cache,
    const DesktopBridgeRecord& rec) {
    if (!rt || !rec.icon || rec.icon->bgra.empty() || rec.icon->width == 0 || rec.icon->height == 0) return nullptr;
    const PreviewPixels* ptr = rec.icon.get();
    if (auto it = cache.find(rec.item.id);
        it != cache.end() && !it->second.srcWeak.expired() && it->second.src == ptr && it->second.bmp) {
        return it->second.bmp.Get();
    }
    if (cache.size() >= 96) {
        pruneBitmapCache(cache);
    }
    D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1Bitmap> bmp;
    if (FAILED(rt->CreateBitmap(D2D1::SizeU(ptr->width, ptr->height), ptr->bgra.data(),
            ptr->width * 4u, props, &bmp)) || !bmp) {
        return nullptr;
    }
    cache[rec.item.id] = GlassCachedBitmap{ ptr, rec.icon, bmp };
    return bmp.Get();
}

bool LiquidGlassSurface::render(
    const LiquidGlassFrameParams& params,
    PreviewPixels* outTestPixels,
    bool snapSettledForReadback) {
    if (!gpuReady_ || !swapChain_ || !rtv_) return false;
    const float cw = static_cast<float>(canvasW_);
    const float ch = static_cast<float>(canvasH_);
    if (cw <= 0.0f || ch <= 0.0f) return false;

    if (liveActive_ && !outTestPixels) {
        consumeLiveBackdropFrame();
    }

    SharedGlassConstants cbData{};
    cbData.canvasW = cw;
    cbData.canvasH = ch;
    cbData.anchorX = params.anchorX;
    cbData.anchorY = params.anchorY;
    cbData.centerFromAnchorX = params.centerFromAnchorX;
    cbData.centerFromAnchorY = params.centerFromAnchorY;
    cbData.cardWidth = params.cardWidth;
    cbData.cardHeight = params.cardHeight;
    cbData.scaleX = snapSettledForReadback ? 1.0f : params.scaleX;
    cbData.scaleY = snapSettledForReadback ? 1.0f : params.scaleY;
    cbData.cornerRadPx = params.cornerRadiusPx;
    cbData.smoothRatio = params.smoothRatio;
    cbData.squircleExp = params.squircleExp;
    cbData.opacity = snapSettledForReadback ? 1.0f : params.opacity;
    cbData.archPx = snapSettledForReadback ? 0.0f : params.archPx;
    cbData.fluidEnergy = snapSettledForReadback ? 0.0f : params.fluidEnergy;
    cbData.phaseTime = params.phaseTimeSec;
    cbData.meniscusAxis = static_cast<float>(static_cast<int>(params.meniscusAxis));
    cbData.darkTheme = params.darkTheme ? 1.0f : 0.0f;
    cbData.dpiScale = params.dpiScale;
    cbData.cursorLocalX = params.cursorLocalX;
    cbData.cursorLocalY = params.cursorLocalY;
    cbData.cursorGlintAlpha = params.cursorGlintAlpha;
    cbData.bevelWidthDip = params.bevelWidthDip;
    cbData.refractOffsetDip = params.refractOffsetDip;
    cbData.hasBgTex = bgSrv_ ? 1.0f : 0.0f;
    cbData.hasUiTex = uiSrv_ ? 1.0f : 0.0f;
    cbData.hasFgTex = params.fgContentSrv ? 1.0f : 0.0f;
    cbData.fgAlpha = params.fgContentAlpha;
    cbData.bgValidMinU = bgValidMinU_;
    cbData.bgValidMinV = bgValidMinV_;
    cbData.bgValidMaxU = bgValidMaxU_;
    cbData.bgValidMaxV = bgValidMaxV_;

    auto* ctx = d3dCtx_.Get();
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
    std::memcpy(mapped.pData, &cbData, sizeof(cbData));
    ctx->Unmap(cb_.Get(), 0);

    ID3D11RenderTargetView* rtv = rtv_.Get();
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    // Fullscreen quad with BlendEnable=FALSE overwrites every pixel; skip redundant ClearRenderTargetView.

    D3D11_VIEWPORT vp{ 0.0f, 0.0f, cw, ch, 0.0f, 1.0f };
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(rasterizer_.Get());
    ctx->OMSetBlendState(blendOpaque_.Get(), nullptr, 0xFFFFFFFFu);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetShader(vs_.Get(), nullptr, 0);
    ID3D11Buffer* cbs[1]{ cb_.Get() };
    ctx->VSSetConstantBuffers(0, 1, cbs);
    ctx->PSSetShader(ps_.Get(), nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, cbs);
    ID3D11SamplerState* smps[1]{ linClamp_.Get() };
    ctx->PSSetSamplers(0, 1, smps);
    ID3D11ShaderResourceView* srvs[3]{ bgSrv_.Get(), uiSrv_.Get(), params.fgContentSrv };
    ctx->PSSetShaderResources(0, 3, srvs);
    ctx->Draw(4, 0);

    ID3D11ShaderResourceView* nullSrvs[3]{ nullptr, nullptr, nullptr };
    ctx->PSSetShaderResources(0, 3, nullSrvs);

    if (outTestPixels) {
        if (!testReadbackTex_ || testRbW_ != canvasW_ || testRbH_ != canvasH_) {
            testReadbackTex_.Reset();
            D3D11_TEXTURE2D_DESC td{};
            backBuffer_->GetDesc(&td);
            td.BindFlags = 0;
            td.Usage = D3D11_USAGE_STAGING;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            td.MiscFlags = 0;
            if (SUCCEEDED(d3dDevice_->CreateTexture2D(&td, nullptr, &testReadbackTex_))) {
                testRbW_ = canvasW_;
                testRbH_ = canvasH_;
            }
        }
        if (testReadbackTex_) {
            ctx->CopyResource(testReadbackTex_.Get(), backBuffer_.Get());
            D3D11_MAPPED_SUBRESOURCE rbMap{};
            if (SUCCEEDED(ctx->Map(testReadbackTex_.Get(), 0, D3D11_MAP_READ, 0, &rbMap))) {
                outTestPixels->width = static_cast<uint32_t>(canvasW_);
                outTestPixels->height = static_cast<uint32_t>(canvasH_);
                const size_t rowBytes = static_cast<size_t>(canvasW_) * 4u;
                outTestPixels->bgra.resize(rowBytes * static_cast<size_t>(canvasH_));
                for (int y = 0; y < canvasH_; ++y) {
                    const uint8_t* srcRow = static_cast<const uint8_t*>(rbMap.pData) +
                        static_cast<size_t>(y) * rbMap.RowPitch;
                    std::memcpy(outTestPixels->bgra.data() + static_cast<size_t>(y) * rowBytes, srcRow, rowBytes);
                }
                ctx->Unmap(testReadbackTex_.Get(), 0);
            }
        }
    } else if (testReadbackTex_) {
        testReadbackTex_.Reset();
        testRbW_ = testRbH_ = 0;
    }

    // Always Present() the DirectComposition SwapChain even when readback is requested,
    // so WS_EX_NOREDIRECTIONBITMAP windows never stay blank/unpresented on screen.
    const HRESULT presentHr = swapChain_->Present(0, 0);
    if (presentHr == DXGI_ERROR_DEVICE_REMOVED || presentHr == DXGI_ERROR_DEVICE_RESET ||
        (d3dDevice_ && FAILED(d3dDevice_->GetDeviceRemovedReason()))) {
        gpuReady_ = false;
        recoverIfDeviceLost();
    }
    if (outTestPixels) {
        return !outTestPixels->bgra.empty();
    }
    return SUCCEEDED(presentHr);
}

namespace glass_ui {

D2D1_COLOR_F rgbaF(uint8_t r, uint8_t g, uint8_t b, float a) noexcept {
    return D2D1::ColorF(static_cast<float>(r) / 255.0f, static_cast<float>(g) / 255.0f,
        static_cast<float>(b) / 255.0f, a);
}

D2D1_RECT_F toD2Rect(const RectF& r) noexcept {
    return D2D1::RectF(r.left, r.top, r.right, r.bottom);
}

ComPtr<ID2D1PathGeometry> buildSquirclePath(
    ID2D1Factory* factory,
    const RectF& rect,
    float radiusPx,
    float smoothRatio,
    float exponent) {
    if (!factory) return nullptr;
    const auto pts = core::buildAppleSquircleContour(rect, radiusPx, smoothRatio, exponent, 12);
    if (pts.size() < 4) return nullptr;

    ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(factory->CreatePathGeometry(&geo)) || !geo) return nullptr;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(&sink)) || !sink) return nullptr;

    sink->BeginFigure(D2D1::Point2F(pts[0].x, pts[0].y), D2D1_FIGURE_BEGIN_FILLED);
    std::vector<D2D1_POINT_2F> d2pts;
    d2pts.reserve(pts.size() - 1);
    for (size_t i = 1; i < pts.size(); ++i) {
        d2pts.push_back(D2D1::Point2F(pts[i].x, pts[i].y));
    }
    sink->AddLines(d2pts.data(), static_cast<UINT32>(d2pts.size()));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return nullptr;
    return geo;
}

void drawVectorFolderIcon(ID2D1RenderTarget* rt, ID2D1StrokeStyle* strokeStyle, const RectF& b, float d, ID2D1Brush* br) {
    if (!rt || !br) return;
    const float cx = (b.left + b.right) * 0.5f;
    const float cy = (b.top + b.bottom) * 0.5f;
    const float w = 13.0f * d;
    const float h = 10.0f * d;
    const float l = cx - w * 0.5f;
    const float t = cy - h * 0.5f;
    const float r = l + w;
    const float bt = t + h;
    const float sw = 1.45f * d;

    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(l, t + 2.0f * d, r, bt), 2.2f * d, 2.2f * d),
        br, sw, strokeStyle);
    rt->DrawLine(D2D1::Point2F(l + 0.8f * d, t + 2.0f * d), D2D1::Point2F(l + 2.0f * d, t + 0.4f * d), br, sw, strokeStyle);
    rt->DrawLine(D2D1::Point2F(l + 2.0f * d, t + 0.4f * d), D2D1::Point2F(l + 5.2f * d, t + 0.4f * d), br, sw, strokeStyle);
    rt->DrawLine(D2D1::Point2F(l + 5.2f * d, t + 0.4f * d), D2D1::Point2F(l + 6.4f * d, t + 2.0f * d), br, sw, strokeStyle);
}

void drawVectorRefreshIcon(ID2D1RenderTarget* rt, ID2D1StrokeStyle* strokeStyle, const RectF& b, float d, ID2D1Brush* br) {
    if (!rt || !br) return;
    const float cx = (b.left + b.right) * 0.5f;
    const float cy = (b.top + b.bottom) * 0.5f;
    const float rad = 5.4f * d;
    const float sw = 1.45f * d;

    ComPtr<ID2D1Factory> fac;
    rt->GetFactory(&fac);
    if (!fac) return;
    ComPtr<ID2D1PathGeometry> arc;
    if (SUCCEEDED(fac->CreatePathGeometry(&arc)) && arc) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(arc->Open(&sink)) && sink) {
            const float aStart = -25.0f * kPi / 180.0f;
            const float aEnd = 248.0f * kPi / 180.0f;
            D2D1_POINT_2F p0{ cx + rad * std::cos(aStart), cy + rad * std::sin(aStart) };
            D2D1_POINT_2F p1{ cx + rad * std::cos(aEnd),   cy + rad * std::sin(aEnd) };
            sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(p1, D2D1::SizeF(rad, rad), 0.0f,
                D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            rt->DrawGeometry(arc.Get(), br, sw, strokeStyle);
            rt->DrawLine(p0, D2D1::Point2F(p0.x + 1.0f * d, p0.y - 3.0f * d), br, sw, strokeStyle);
            rt->DrawLine(p0, D2D1::Point2F(p0.x - 2.8f * d, p0.y - 0.6f * d), br, sw, strokeStyle);
        }
    }
}

void drawVectorCloseIcon(ID2D1RenderTarget* rt, ID2D1StrokeStyle* strokeStyle, const RectF& b, float d, ID2D1Brush* br) {
    if (!rt || !br) return;
    const float cx = (b.left + b.right) * 0.5f;
    const float cy = (b.top + b.bottom) * 0.5f;
    const float half = 4.2f * d;
    const float sw = 1.55f * d;
    rt->DrawLine(D2D1::Point2F(cx - half, cy - half), D2D1::Point2F(cx + half, cy + half), br, sw, strokeStyle);
    rt->DrawLine(D2D1::Point2F(cx + half, cy - half), D2D1::Point2F(cx - half, cy + half), br, sw, strokeStyle);
}

void drawVectorWeChatBadge(ID2D1RenderTarget* rt, ID2D1Factory* factory, const RectF& b, float d, bool activeGlow) {
    if (!rt || !factory) return;
    auto tileGeo = buildSquirclePath(factory, b, 13.0f * d, 1.60f, 3.8f);
    if (!tileGeo) return;

    ComPtr<ID2D1SolidColorBrush> greenBg, greenRim, bubbleMain, bubbleFront, eyeDot;
    rt->CreateSolidColorBrush(rgbaF(26, 206, 98, activeGlow ? 0.96f : 0.88f), &greenBg);
    rt->CreateSolidColorBrush(rgbaF(255, 255, 255, activeGlow ? 0.72f : 0.42f), &greenRim);
    rt->CreateSolidColorBrush(rgbaF(255, 255, 255, 0.96f), &bubbleMain);
    rt->CreateSolidColorBrush(rgbaF(236, 253, 243, 0.98f), &bubbleFront);
    rt->CreateSolidColorBrush(rgbaF(22, 168, 78, 1.0f), &eyeDot);
    if (!greenBg || !greenRim || !bubbleMain || !bubbleFront || !eyeDot) return;

    rt->FillGeometry(tileGeo.Get(), greenBg.Get());
    rt->DrawGeometry(tileGeo.Get(), greenRim.Get(), 1.05f * d);

    const float cx = (b.left + b.right) * 0.5f;
    const float cy = (b.top + b.bottom) * 0.5f;
    const float w = b.width();
    const D2D1_ELLIPSE backBubble = D2D1::Ellipse(
        D2D1::Point2F(cx - w * 0.10f, cy - w * 0.06f), w * 0.25f, w * 0.20f);
    const D2D1_ELLIPSE frontBubble = D2D1::Ellipse(
        D2D1::Point2F(cx + w * 0.13f, cy + w * 0.09f), w * 0.20f, w * 0.16f);
    rt->FillEllipse(backBubble, bubbleMain.Get());
    rt->FillEllipse(frontBubble, bubbleFront.Get());
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - w * 0.17f, cy - w * 0.09f), 1.5f * d, 1.5f * d), eyeDot.Get());
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - w * 0.03f, cy - w * 0.09f), 1.5f * d, 1.5f * d), eyeDot.Get());
}

void drawVectorAirDropFolderBadge(ID2D1RenderTarget* rt, ID2D1Factory* factory, ID2D1StrokeStyle* strokeStyle, const RectF& b, float d, bool openGlow) {
    if (!rt || !factory) return;
    auto tileGeo = buildSquirclePath(factory, b, 13.0f * d, 1.60f, 3.8f);
    if (!tileGeo) return;

    ComPtr<ID2D1SolidColorBrush> blueBg, blueRim, folderTab, folderBody, waveBr;
    rt->CreateSolidColorBrush(rgbaF(32, 148, 250, openGlow ? 0.96f : 0.88f), &blueBg);
    rt->CreateSolidColorBrush(rgbaF(255, 255, 255, openGlow ? 0.72f : 0.44f), &blueRim);
    rt->CreateSolidColorBrush(rgbaF(214, 236, 255, 0.96f), &folderTab);
    rt->CreateSolidColorBrush(rgbaF(255, 255, 255, 0.96f), &folderBody);
    rt->CreateSolidColorBrush(rgbaF(28, 128, 235, 0.95f), &waveBr);
    if (!blueBg || !blueRim || !folderTab || !folderBody || !waveBr) return;

    rt->FillGeometry(tileGeo.Get(), blueBg.Get());
    rt->DrawGeometry(tileGeo.Get(), blueRim.Get(), 1.05f * d);

    const float cx = (b.left + b.right) * 0.5f;
    const float cy = (b.top + b.bottom) * 0.5f;
    const float fw = b.width() * 0.52f;
    const float fh = b.height() * 0.40f;
    const float fl = cx - fw * 0.5f;
    const float ft = cy - fh * 0.45f;
    rt->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(fl + 1.0f * d, ft - 2.6f * d, fl + fw * 0.46f, ft + 3.2f * d), 1.8f * d, 1.8f * d), folderTab.Get());
    rt->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(fl, ft, fl + fw, ft + fh), 3.6f * d, 3.6f * d), folderBody.Get());

    // Subtle AirDrop concentric arcs inside folder icon
    for (int k = 0; k < 2; ++k) {
        const float rad = (3.4f + static_cast<float>(k) * 3.0f) * d;
        ComPtr<ID2D1PathGeometry> arc;
        if (SUCCEEDED(factory->CreatePathGeometry(&arc)) && arc) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(arc->Open(&sink)) && sink) {
                const float ax = cx;
                const float ay = ft + fh * 0.76f;
                const float a0 = -140.0f * kPi / 180.0f;
                const float a1 = -40.0f * kPi / 180.0f;
                D2D1_POINT_2F p0{ ax + rad * std::cos(a0), ay + rad * std::sin(a0) };
                D2D1_POINT_2F p1{ ax + rad * std::cos(a1), ay + rad * std::sin(a1) };
                sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment(p1, D2D1::SizeF(rad, rad), 0.0f,
                    D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                rt->DrawGeometry(arc.Get(), waveBr.Get(), 1.35f * d, strokeStyle);
            }
        }
    }
}

bool isWindowStrictlyAbove(HWND upper, HWND lower) noexcept {
    if (!upper || !lower || !IsWindow(upper) || !IsWindowVisible(upper)) return true;
    for (HWND cur = GetWindow(upper, GW_HWNDNEXT); cur != nullptr; cur = GetWindow(cur, GW_HWNDNEXT)) {
        if (cur == lower) return true;
    }
    return false;
}

void raiseTopBarAboveOverlay(HWND barHwnd, HWND popupHwnd) noexcept {
    // Raise popupHwnd first, then barHwnd second, so barHwnd stays topmost strictly above popupHwnd
    // and both sit above StageStrip / Flight / Drawer / RightDock overlays.
    if (popupHwnd && IsWindow(popupHwnd) && IsWindowVisible(popupHwnd)) {
        SetWindowPos(popupHwnd, HWND_TOPMOST, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (barHwnd && IsWindow(barHwnd) && IsWindowVisible(barHwnd)) {
        SetWindowPos(barHwnd, HWND_TOPMOST, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

} // namespace glass_ui
} // namespace stagedeck::visual
