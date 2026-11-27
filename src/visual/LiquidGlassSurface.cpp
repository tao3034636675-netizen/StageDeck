#include "visual/LiquidGlassSurface.h"

#include "common/Logger.h"
#include "core/AppleSquircle.h"

#include <d3d10_1.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

namespace stagedeck::visual {
namespace {

using Microsoft::WRL::ComPtr;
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
        float shadowOffsetDist = max(sdAppleSquircle(p - float2(0.0, 6.0 * dpiScale), halfSize, cornerRadPx, smoothRatio, squircleExp), 0.0);
        float shBroad = exp(-shadowOffsetDist / max(15.0 * dpiScale, 2.0)) * 0.24;
        float shTight = exp(-outDist / max(4.5 * dpiScale, 1.0)) * 0.22;
        float shadowA = saturate((shBroad + shTight) * (1.0 - cov) * opacity);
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
        float disp = 0.07 + 0.25 * ((tBevel > 1e-4) ? safePow(tBevel, 1.45) : 0.0);
        float2 invCanvas = 1.0 / canvasPx;
        float2 uvR = saturate((v.posPx + bendPx * (1.0 + disp)) * invCanvas);
        float2 uvG = saturate((v.posPx + bendPx) * invCanvas);
        float2 uvB = saturate((v.posPx + bendPx * (1.0 - disp)) * invCanvas);
        refrBg.r = bgTex.SampleLevel(linClamp, uvR, 0.0).r;
        refrBg.g = bgTex.SampleLevel(linClamp, uvG, 0.0).g;
        refrBg.b = bgTex.SampleLevel(linClamp, uvB, 0.0).b;
    } else if (darkTheme < 0.5) {
        refrBg = float3(0.88, 0.91, 0.95);
    }

    float3 glassRgb = refrBg;
    if (darkTheme > 0.5) {
        float bgLum = dot(refrBg, float3(0.2126, 0.7152, 0.0722));
        float adaptiveGlaze = saturate((bgLum - 0.36) * 0.50) * 0.22;
        float glaze = saturate(0.15 + 0.11 * tBevel + adaptiveGlaze);
        glassRgb = lerp(refrBg, float3(0.058, 0.072, 0.108), glaze);
    } else {
        float glaze = 0.19 + 0.12 * tBevel;
        glassRgb = lerp(refrBg, float3(0.972, 0.984, 1.000), glaze);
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
    glassRgb *= (1.0 - internalDark * (darkTheme > 0.5 ? 0.20 : 0.10));

    float fresnel = safePow(1.0 - saturate(N.z), 2.8);
    float3 L1 = normalize(float3(-0.42, -0.82, 0.40));
    float3 L2 = normalize(float3( 0.54,  0.70, 0.46));
    float spec1 = safePow(max(dot(N, L1), 0.0), 13.0) * (0.30 + 0.70 * tBevel);
    float spec2 = (tBevel > 1e-4) ? (safePow(max(dot(N, L2), 0.0), 15.0) * 0.36 * tBevel) : 0.0;

    float rimBand = smoothstep(-2.4 * dpiScale, -0.3 * dpiScale, sdf) *
                    (1.0 - smoothstep(-0.3 * dpiScale, 0.7 * dpiScale, sdf));
    float innerRim = smoothstep(-5.2 * dpiScale, -1.8 * dpiScale, sdf) *
                     (1.0 - smoothstep(-1.8 * dpiScale, -0.3 * dpiScale, sdf));
    float rimDir = 0.42 + 0.58 * saturate(dot(N.xy, L1.xy) * 0.5 + 0.5);

    float3 prism = float3(0.76, 0.91, 1.00) * (fresnel * 0.30 + spec1 * 0.68) +
                   float3(1.00, 0.92, 0.85) * (spec2 * 0.34);
    float diagTerm = pNorm.x * 0.55 + pNorm.y * 0.75 + 0.34;
    float diagCaustic = exp(-(diagTerm * diagTerm) * 3.6) *
                        (darkTheme > 0.5 ? 0.060 : 0.085);
    float curGlow = curProx * 0.17;
    glassRgb += prism + float3(1.0, 1.0, 1.0) * (rimBand * rimDir * 0.56 + innerRim * 0.11 + diagCaustic + curGlow);

    float topSheen = smoothstep(0.0, -halfSize.y, p.y) * 0.048;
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
};
static_assert(sizeof(SharedGlassConstants) == 128);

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

std::shared_ptr<LiquidGlassSurface::SharedGpuResources> LiquidGlassSurface::acquireSharedGpuResources() {
    static std::mutex mu;
    static std::weak_ptr<LiquidGlassSurface::SharedGpuResources> weakRes;
    std::lock_guard<std::mutex> lk(mu);
    if (auto existing = weakRes.lock()) {
        if (!existing->d3dDevice || SUCCEEDED(existing->d3dDevice->GetDeviceRemovedReason())) {
            return existing;
        }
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

LiquidGlassSurface::~LiquidGlassSurface() {
    shutdown();
}

bool LiquidGlassSurface::init(HWND targetHwnd) {
    if (initialized_) return true;
    shared_ = acquireSharedGpuResources();
    if (!shared_) return false;

    wic_ = shared_->wic;
    dwrite_ = shared_->dwrite;
    d2dFactory_ = shared_->d2dFactory;
    roundStroke_ = shared_->roundStroke;

    if (shared_->gpuPipelineReady && shared_->d3dDevice && shared_->d2dDevice && shared_->dcomp) {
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
    rtv_.Reset();
    backBuffer_.Reset();
    swapChain_.Reset();
    dcompVisual_.Reset();
    dcompTarget_.Reset();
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
    canvasW_ = canvasH_ = 0;
    gpuReady_ = false;
    initialized_ = false;
}

bool LiquidGlassSurface::ensureSwapChainSize(int w, int h) {
    if (!gpuReady_ || w <= 0 || h <= 0) return false;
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
        if (FAILED(swapChain_->ResizeBuffers(0, static_cast<UINT>(w), static_cast<UINT>(h),
                DXGI_FORMAT_UNKNOWN, 0))) {
            return false;
        }
    }
    if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer_))) ||
        FAILED(d3dDevice_->CreateRenderTargetView(backBuffer_.Get(), nullptr, &rtv_))) {
        return false;
    }
    canvasW_ = w;
    canvasH_ = h;
    dcomp_->Commit();
    return true;
}

bool LiquidGlassSurface::ensureUiTextureSize(int w, int h) {
    if (!gpuReady_ || !d2dCtx_ || w <= 0 || h <= 0) return false;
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

void LiquidGlassSurface::uploadBgRgbaPixels(int w, int h, const uint8_t* pixelsBgra) {
    if (!gpuReady_ || w <= 0 || h <= 0 || !pixelsBgra) return;
    if (!bgTex_ || bgW_ != w || bgH_ != h) {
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
            return;
        }
        bgW_ = w;
        bgH_ = h;
    }
    d3dCtx_->UpdateSubresource(bgTex_.Get(), 0, nullptr, pixelsBgra, static_cast<UINT>(w) * 4u, 0);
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
    }

    // Always Present() the DirectComposition SwapChain even when readback is requested,
    // so WS_EX_NOREDIRECTIONBITMAP windows never stay blank/unpresented on screen.
    const HRESULT presentHr = swapChain_->Present(0, 0);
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
