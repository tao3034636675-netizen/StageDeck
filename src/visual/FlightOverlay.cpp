#include "visual/FlightOverlay.h"

#include "common/Logger.h"
#include "visual/LiquidGlassSurface.h"

#include <d3dcompiler.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

namespace stagedeck::visual {
namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kFlightOverlayClass[] = L"StageDeckFlightOverlay";
constexpr float kPi = 3.14159265358979323846f;

constexpr char kFlightShader[] = R"(
cbuffer FlightQuad : register(b0) {
    float2 canvas;
    float2 originPx;
    float2 sizePx;
    float radiusPx;
    float padPx;
    float opacity;
    float contentOpacity;
    float hasTexture;
    float hasColorKey;
    float3 colorKeyRgb;
    float solidAlpha;
    float slideX;
    float axisX;
    float screenMidY;
    float sinTheta;
    float cosTheta;
    float perspDist;
    float shadow1Alpha;
    float shadow1Sigma;
    float shadow1OffsetY;
    float shadow1InsetX;
    float shadow1InsetY;
    float shadow2Alpha;
    float shadow2Sigma;
    float shadow2OffsetY;
    float shadow2InsetX;
    float shadow2InsetY;
};

struct Vertex {
    float4 position : SV_POSITION;
    float2 local : TEXCOORD0;
};

Vertex VSMain(uint id : SV_VertexID) {
    float2 corner = float2(id & 1, id >> 1);
    float2 local = lerp(-padPx.xx, sizePx + padPx.xx, corner);
    float2 flatPos = originPx + local;
    float s = flatPos.x - axisX;
    float w = max(0.01, 1.0 + (s * sinTheta) / max(perspDist, 1.0));
    float xw = (axisX + slideX) * w + s * cosTheta;
    float yw = screenMidY * w + (flatPos.y - screenMidY);
    Vertex v;
    v.position = float4((xw / canvas.x) * 2.0 - w, w - (yw / canvas.y) * 2.0, 0.0, w);
    v.local = local;
    return v;
}

Texture2D image : register(t0);
SamplerState imageSampler : register(s0);

float roundedBoxSdf(float2 p, float2 halfSize, float r) {
    float2 q = abs(p) - halfSize + float2(r, r);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

float erfApprox(float x) {
    float s = sign(x);
    float a = abs(x);
    float t = 1.0 / (1.0 + 0.3275911 * a);
    float y = 1.0 - (((((1.061405429 * t - 1.453152027) * t) + 1.421413741) * t - 0.284496736) * t + 0.254829592) * t * exp(-a * a);
    return s * y;
}

float gaussianBoxShadow(float2 p, float2 halfBox, float sigma) {
    float inv = 1.0 / (1.41421356 * max(sigma, 1.0));
    float gx = 0.5 * (erfApprox((halfBox.x - p.x) * inv) + erfApprox((halfBox.x + p.x) * inv));
    float gy = 0.5 * (erfApprox((halfBox.y - p.y) * inv) + erfApprox((halfBox.y + p.y) * inv));
    return saturate(gx * gy);
}

float shadowLayer(float2 p, float2 halfWin, float alpha, float sigma, float offsetY, float2 inset) {
    float2 shadowHalf = max(halfWin - inset, float2(4.0, 4.0));
    return gaussianBoxShadow(p - float2(0.0, offsetY), shadowHalf, sigma) * alpha;
}

float4 PSMain(Vertex v) : SV_TARGET {
    float2 halfWin = sizePx * 0.5;
    float r = min(radiusPx, min(halfWin.x, halfWin.y));
    float2 p = v.local - halfWin;
    float d = roundedBoxSdf(p, halfWin, r);
    float aa = max(length(float2(ddx(d), ddy(d))), 1e-4);
    float sdfMask = saturate(0.5 - d / aa);

    float4 winPremul = float4(0.0, 0.0, 0.0, 0.0);
    if (hasTexture > 0.5) {
        float2 uv = v.local / sizePx;
        float insideBounds = step(0.0, uv.x) * step(uv.x, 1.0) * step(0.0, uv.y) * step(uv.y, 1.0);
        float4 tex = image.Sample(imageSampler, uv);
        float keyMask = 1.0;
        if (hasColorKey > 0.5 && tex.a > 0.001) {
            float3 unpremul = min(tex.rgb / tex.a, 1.0);
            float3 diff = abs(unpremul - colorKeyRgb);
            if (max(diff.x, max(diff.y, diff.z)) < (3.0 / 255.0)) {
                keyMask = 0.0;
            }
        }
        float scaleFactor = saturate(sdfMask * keyMask * insideBounds * opacity * contentOpacity);
        float3 clampedPremul = (tex.a > 0.0005) ? min(tex.rgb, tex.a.xxx) : float3(0.0, 0.0, 0.0);
        winPremul = float4(clampedPremul * scaleFactor, tex.a * scaleFactor);
    } else {
        float fillA = saturate(sdfMask * solidAlpha * opacity);
        winPremul = float4(float3(0.10, 0.11, 0.13) * fillA, fillA);
    }

    if (winPremul.a >= 0.999) {
        return winPremul;
    }

    float shadow = 0.0;
    if (padPx > 0.5 && (shadow1Alpha > 0.0001 || shadow2Alpha > 0.0001)) {
        float s1 = (shadow1Alpha > 0.0001)
            ? shadowLayer(p, halfWin, shadow1Alpha, shadow1Sigma, shadow1OffsetY, float2(shadow1InsetX, shadow1InsetY))
            : 0.0;
        float s2 = (shadow2Alpha > 0.0001)
            ? shadowLayer(p, halfWin, shadow2Alpha, shadow2Sigma, shadow2OffsetY, float2(shadow2InsetX, shadow2InsetY))
            : 0.0;
        shadow = 1.0 - (1.0 - s1) * (1.0 - s2);
        float fadeX = saturate(min(v.local.x + padPx, (sizePx.x + padPx) - v.local.x) / 6.0);
        float fadeY = saturate(min(v.local.y + padPx, (sizePx.y + padPx) - v.local.y) / 6.0);
        shadow *= fadeX * fadeY * opacity;
    }
    return winPremul + float4(0.0, 0.0, 0.0, shadow) * (1.0 - winPremul.a);
}
)";

struct alignas(16) FlightQuadConstants {
    float canvas[2];
    float originPx[2];
    float sizePx[2];
    float radiusPx;
    float padPx;
    float opacity;
    float contentOpacity;
    float hasTexture;
    float hasColorKey;
    float colorKeyRgb[3];
    float solidAlpha;
    float slideX;
    float axisX;
    float screenMidY;
    float sinTheta;
    float cosTheta;
    float perspDist;
    float shadow1Alpha;
    float shadow1Sigma;
    float shadow1OffsetY;
    float shadow1InsetX;
    float shadow1InsetY;
    float shadow2Alpha;
    float shadow2Sigma;
    float shadow2OffsetY;
    float shadow2InsetX;
    float shadow2InsetY;
};
static_assert(sizeof(FlightQuadConstants) == 128);

struct ShadowLayer {
    float alpha;
    float sigma150;
    float offsetY150;
    float insetX150;
    float insetY150;
};

struct ShadowPreset {
    ShadowLayer key;
    ShadowLayer ambient;
};

// Matches SPIKE section 4 calibrated Windows 11 DWM drop shadows (scaled by dpiScale / 1.5f).
constexpr ShadowPreset kCardFlightShadow   { { 0.160f, 12.0f,  4.0f,  4.0f,  4.0f }, { 0.000f, 9.0f, 9.0f,  0.0f,   0.0f } };
constexpr ShadowPreset kWin11ActiveShadow  { { 0.281f, 45.0f, 36.0f,  7.4f,  0.6f }, { 0.085f, 9.6f, 9.5f, -4.7f, -12.0f } };
constexpr ShadowPreset kWin11InactiveShadow{ { 0.140f, 40.0f, 36.0f,  9.3f, 10.5f }, { 0.111f, 8.5f, 9.3f, -2.0f,  -8.2f } };

bool isWindowBelowOrSame(HWND upper, HWND lower) noexcept {
    if (!upper || !lower || !IsWindow(upper) || !IsWindowVisible(upper)) return true;
    for (HWND cur = GetWindow(upper, GW_HWNDNEXT); cur != nullptr; cur = GetWindow(cur, GW_HWNDNEXT)) {
        if (cur == lower) return true;
    }
    return false;
}

bool getCompiledFlightShaders(ComPtr<ID3DBlob>& vsCode, ComPtr<ID3DBlob>& psCode) {
    static std::mutex mu;
    static ComPtr<ID3DBlob> cachedVs;
    static ComPtr<ID3DBlob> cachedPs;
    std::lock_guard<std::mutex> lk(mu);
    if (cachedVs && cachedPs) {
        vsCode = cachedVs;
        psCode = cachedPs;
        return true;
    }
    ComPtr<ID3DBlob> vs, ps, errors;
    constexpr UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
    if (FAILED(D3DCompile(kFlightShader, sizeof(kFlightShader) - 1, nullptr, nullptr, nullptr,
            "VSMain", "vs_5_0", flags, 0, &vs, &errors)) ||
        FAILED(D3DCompile(kFlightShader, sizeof(kFlightShader) - 1, nullptr, nullptr, nullptr,
            "PSMain", "ps_5_0", flags, 0, &ps, &errors))) {
        return false;
    }
    cachedVs = vs;
    cachedPs = ps;
    vsCode = cachedVs;
    psCode = cachedPs;
    return true;
}

} // namespace

struct FlightOverlay::Impl {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain1> swapChain;
    ComPtr<IDCompositionDevice> composition;
    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual> visual;
    ComPtr<ID3D11VertexShader> vertexShader;
    ComPtr<ID3D11PixelShader> pixelShader;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11RasterizerState> rasterizer;
    ComPtr<ID3D11Texture2D> backBuffer;
    ComPtr<ID3D11RenderTargetView> renderTarget;
    uint32_t width = 0;
    uint32_t height = 0;

    bool createResources() {
        ComPtr<ID3DBlob> vsCode, psCode;
        if (!getCompiledFlightShaders(vsCode, psCode)) {
            return false;
        }
        if (FAILED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(),
                nullptr, &vertexShader)) ||
            FAILED(device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(),
                nullptr, &pixelShader))) {
            return false;
        }

        D3D11_BUFFER_DESC cbDesc{};
        cbDesc.ByteWidth = sizeof(FlightQuadConstants);
        cbDesc.Usage = D3D11_USAGE_DYNAMIC;
        cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateBuffer(&cbDesc, nullptr, &constants))) return false;

        D3D11_SAMPLER_DESC samp{};
        samp.Filter = D3D11_FILTER_ANISOTROPIC;
        samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        samp.MaxAnisotropy = 8;
        samp.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device->CreateSamplerState(&samp, &sampler))) return false;

        D3D11_BLEND_DESC blendDesc{};
        auto& rt0 = blendDesc.RenderTarget[0];
        rt0.BlendEnable = TRUE;
        rt0.SrcBlend = D3D11_BLEND_ONE;
        rt0.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        rt0.BlendOp = D3D11_BLEND_OP_ADD;
        rt0.SrcBlendAlpha = D3D11_BLEND_ONE;
        rt0.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        rt0.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        rt0.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(device->CreateBlendState(&blendDesc, &blend))) return false;

        D3D11_RASTERIZER_DESC rasterDesc{};
        rasterDesc.FillMode = D3D11_FILL_SOLID;
        rasterDesc.CullMode = D3D11_CULL_NONE;
        rasterDesc.DepthClipEnable = TRUE;
        return SUCCEEDED(device->CreateRasterizerState(&rasterDesc, &rasterizer));
    }

    bool ensureSwapChain() {
        if (swapChain && renderTarget) return true;
        if (!device || !composition || !visual || !target || width == 0 || height == 0) return false;
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(device.As(&dxgi)) ||
            FAILED(dxgi->GetAdapter(&adapter)) ||
            FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) {
            return false;
        }
        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = width;
        scd.Height = height;
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 3;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        if (FAILED(factory->CreateSwapChainForComposition(device.Get(), &scd, nullptr, &swapChain)) ||
            FAILED(visual->SetContent(swapChain.Get())) ||
            FAILED(target->SetRoot(visual.Get())) ||
            FAILED(composition->Commit())) {
            swapChain.Reset();
            return false;
        }
        return attachBackBuffer();
    }

    bool attachBackBuffer() {
        return SUCCEEDED(swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) &&
            SUCCEEDED(device->CreateRenderTargetView(backBuffer.Get(), nullptr, &renderTarget));
    }

    bool resize(uint32_t w, uint32_t h) {
        if (w == 0 || h == 0) return false;
        if (!swapChain) {
            width = w;
            height = h;
            return device != nullptr;
        }
        if (w == width && h == height) return true;
        context->OMSetRenderTargets(0, nullptr, nullptr);
        renderTarget.Reset();
        backBuffer.Reset();
        if (FAILED(swapChain->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0))) return false;
        width = w;
        height = h;
        return attachBackBuffer();
    }

    bool imageView(const PreviewImage& src, ComPtr<ID3D11ShaderResourceView>& view) {
        if (src.srv) {
            view = src.srv;
            return true;
        }
        D3D11_TEXTURE2D_DESC d{};
        src.texture->GetDesc(&d);
        if (d.SampleDesc.Count != 1 || d.ArraySize != 1) return false;
        if (d.MipLevels > 1 && (d.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
            return SUCCEEDED(device->CreateShaderResourceView(src.texture.Get(), nullptr, &view));
        }
        D3D11_TEXTURE2D_DESC mipDesc = d;
        mipDesc.MipLevels = 0;
        mipDesc.Usage = D3D11_USAGE_DEFAULT;
        mipDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        mipDesc.CPUAccessFlags = 0;
        mipDesc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
        ComPtr<ID3D11Texture2D> mipTex;
        if (SUCCEEDED(device->CreateTexture2D(&mipDesc, nullptr, &mipTex)) &&
            SUCCEEDED(device->CreateShaderResourceView(mipTex.Get(), nullptr, &view))) {
            context->CopySubresourceRegion(mipTex.Get(), 0, 0, 0, 0, src.texture.Get(), 0, nullptr);
            context->GenerateMips(view.Get());
            return true;
        }
        if (d.BindFlags & D3D11_BIND_SHADER_RESOURCE) {
            return SUCCEEDED(device->CreateShaderResourceView(src.texture.Get(), nullptr, &view));
        }
        return false;
    }

    bool drawQuad(const FlightQuadConstants& q, const PreviewImage& image) {
        ComPtr<ID3D11ShaderResourceView> srv;
        if (image && !imageView(image, srv)) return false;

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
        std::memcpy(mapped.pData, &q, sizeof(q));
        context->Unmap(constants.Get(), 0);

        ID3D11ShaderResourceView* view = srv.Get();
        context->PSSetShaderResources(0, 1, &view);
        context->Draw(4, 0);
        view = nullptr;
        context->PSSetShaderResources(0, 1, &view);
        return true;
    }
};

FlightOverlay::FlightOverlay() = default;
FlightOverlay::~FlightOverlay() { stop(); }

bool FlightOverlay::start(
    ID3D11Device* sharedDevice,
    CaptureService* sharedCaptures,
    RECT monitorRect,
    float dpiScale,
    bool allowOverlayCaptureForTest) {
    stop();
    if (!sharedDevice || !sharedCaptures) return false;

    monitorRect_ = monitorRect;
    dpiScale_ = (std::isfinite(dpiScale) && dpiScale > 0.0f) ? dpiScale : 1.0f;
    allowCaptureForTest_ = allowOverlayCaptureForTest;
    captures_ = sharedCaptures;
    widthPx_ = static_cast<uint32_t>(std::max<LONG>(1, monitorRect_.right - monitorRect_.left));
    heightPx_ = static_cast<uint32_t>(std::max<LONG>(1, monitorRect_.bottom - monitorRect_.top));

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &FlightOverlay::wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kFlightOverlayClass;
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kFlightOverlayClass,
        L"StageDeckFlight",
        WS_POPUP,
        monitorRect_.left,
        monitorRect_.top,
        static_cast<int>(widthPx_),
        static_cast<int>(heightPx_),
        nullptr,
        nullptr,
        wc.hInstance,
        this);
    if (!hwnd_) {
        SD_LOG_ERROR("flight", "CreateWindowExW failed err=%lu", GetLastError());
        stop();
        return false;
    }

    if (!allowCaptureForTest_) {
        SetWindowDisplayAffinity(hwnd_, WDA_EXCLUDEFROMCAPTURE);
    } else {
        SD_LOG_WARN("flight", "WDA_EXCLUDEFROMCAPTURE disabled for test capture verification");
    }
    const BOOL excludePeek = TRUE;
    DwmSetWindowAttribute(hwnd_, DWMWA_EXCLUDED_FROM_PEEK, &excludePeek, sizeof(excludePeek));

    if (!initGpuForWindow(sharedDevice)) {
        stop();
        return false;
    }

    shown_ = false;
    ShowWindow(hwnd_, SW_HIDE);
    SD_LOG_INFO("flight", "FlightOverlay started (%ux%u @ %.0f%%)", widthPx_, heightPx_, dpiScale_ * 100.0f);
    return true;
}

bool FlightOverlay::initGpuForWindow(ID3D11Device* sharedDevice) {
    if (!hwnd_ || !sharedDevice) return false;
    impl_.reset();
    impl_ = std::make_unique<Impl>();
    impl_->device = sharedDevice;
    sharedDevice->GetImmediateContext(&impl_->context);
    impl_->width = widthPx_;
    impl_->height = heightPx_;
    if (!impl_->createResources()) {
        SD_LOG_ERROR("flight", "FlightOverlay shader/resource creation failed");
        impl_.reset();
        return false;
    }

    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(impl_->device.As(&dxgi)) ||
        FAILED(dxgi->GetAdapter(&adapter)) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) {
        impl_.reset();
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = widthPx_;
    scd.Height = heightPx_;
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 3;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    if (FAILED(factory->CreateSwapChainForComposition(impl_->device.Get(), &scd, nullptr, &impl_->swapChain)) ||
        FAILED(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&impl_->composition))) ||
        FAILED(impl_->composition->CreateTargetForHwnd(hwnd_, TRUE, &impl_->target)) ||
        FAILED(impl_->composition->CreateVisual(&impl_->visual)) ||
        FAILED(impl_->visual->SetContent(impl_->swapChain.Get())) ||
        FAILED(impl_->target->SetRoot(impl_->visual.Get())) ||
        FAILED(impl_->composition->Commit()) ||
        !impl_->attachBackBuffer()) {
        SD_LOG_ERROR("flight", "FlightOverlay swapchain/DComp setup failed");
        impl_.reset();
        return false;
    }
    return true;
}

bool FlightOverlay::isDeviceLost() const noexcept {
    return !impl_ || !impl_->device || FAILED(impl_->device->GetDeviceRemovedReason());
}

bool FlightOverlay::rebindDevice(ID3D11Device* sharedDevice, CaptureService* sharedCaptures) {
    if (!hwnd_ || !sharedDevice || !sharedCaptures) return false;
    shown_ = false;
    ShowWindow(hwnd_, SW_HIDE);
    captures_ = sharedCaptures;
    if (!initGpuForWindow(sharedDevice)) {
        return false;
    }
    SD_LOG_INFO("flight", "FlightOverlay rebound to recovered D3D11 device (%ux%u)", widthPx_, heightPx_);
    return true;
}

void FlightOverlay::stop() {
    shown_ = false;
    impl_.reset();
    captures_ = nullptr;
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    widthPx_ = 0;
    heightPx_ = 0;
}

void FlightOverlay::onDisplayMetricsChanged(RECT monitorRect, float dpiScale) {
    monitorRect_ = monitorRect;
    dpiScale_ = (std::isfinite(dpiScale) && dpiScale > 0.0f) ? dpiScale : 1.0f;
    if (!hwnd_ || !impl_) return;
    const uint32_t nextW = static_cast<uint32_t>(std::max<LONG>(1, monitorRect_.right - monitorRect_.left));
    const uint32_t nextH = static_cast<uint32_t>(std::max<LONG>(1, monitorRect_.bottom - monitorRect_.top));
    SetWindowPos(hwnd_, shown_ ? HWND_TOPMOST : nullptr, monitorRect_.left, monitorRect_.top,
        static_cast<int>(nextW), static_cast<int>(nextH),
        SWP_NOACTIVATE | (shown_ ? SWP_SHOWWINDOW : (SWP_NOZORDER | SWP_HIDEWINDOW)));
    if (impl_->resize(nextW, nextH)) {
        widthPx_ = nextW;
        heightPx_ = nextH;
    }
}

bool FlightOverlay::render(
    std::span<const core::FlightRenderItem> items,
    HWND stripHwnd,
    const layout::LayoutTokens& tokens,
    HWND topBarHwnd,
    HWND topBarPopupHwnd) {
    if (!hwnd_ || !impl_ || !captures_) return false;
    if (!items.empty() && !impl_->renderTarget && !impl_->ensureSwapChain()) return false;

    if (items.empty()) {
        clearAndHide();
        return true;
    }
    if (!impl_->renderTarget) return false;

    const bool justShown = !shown_;
    if (justShown) {
        shown_ = true;
    }

    auto& ctx = impl_->context;
    constexpr float kClear[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
    ctx->ClearRenderTargetView(impl_->renderTarget.Get(), kClear);
    ID3D11RenderTargetView* rtv = impl_->renderTarget.Get();
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->OMSetBlendState(impl_->blend.Get(), nullptr, 0xFFFFFFFFu);
    ctx->RSSetState(impl_->rasterizer.Get());
    const D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(widthPx_), static_cast<float>(heightPx_), 0.0f, 1.0f };
    ctx->RSSetViewports(1, &vp);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetShader(impl_->vertexShader.Get(), nullptr, 0);
    ctx->PSSetShader(impl_->pixelShader.Get(), nullptr, 0);
    ID3D11Buffer* cb = impl_->constants.Get();
    ctx->VSSetConstantBuffers(0, 1, &cb);
    ctx->PSSetConstantBuffers(0, 1, &cb);
    ID3D11SamplerState* samp = impl_->sampler.Get();
    ctx->PSSetSamplers(0, 1, &samp);

    const float fullTiltRad = (tokens.rightSide ? -1.0f : 1.0f) * tokens.tiltAngleDeg * (kPi / 180.0f);
    const float perspDist = tokens.perspectiveDistanceDip * dpiScale_;
    const float screenMidY = static_cast<float>(heightPx_) * 0.5f;
    const float shadowScale = dpiScale_ / 1.5f;
    const float maxShadowPad = 160.0f * shadowScale;
    const float originOffX = static_cast<float>(monitorRect_.left);
    const float originOffY = static_cast<float>(monitorRect_.top);

    auto lerp = [](float a, float b, float t) noexcept { return a + (b - a) * t; };

    for (const auto& item : items) {
        if (item.opacity <= 1e-4f) continue;
        const float w = std::max(1.0f, item.rect.width());
        const float h = std::max(1.0f, item.rect.height());
        const HWND hw = reinterpret_cast<HWND>(static_cast<uintptr_t>(item.hwnd));
        const PreviewImage frame = captures_->frame(hw);
        const PreviewImage icon = frame ? PreviewImage{} : captures_->icon(hw);

        const float theta = fullTiltRad * std::clamp(item.tilt, 0.0f, 1.0f);
        const float ox = item.rect.left - originOffX;
        const float oy = item.rect.top - originOffY;

        FlightQuadConstants q{};
        q.canvas[0] = static_cast<float>(widthPx_);
        q.canvas[1] = static_cast<float>(heightPx_);
        q.originPx[0] = ox;
        q.originPx[1] = oy;
        q.sizePx[0] = w;
        q.sizePx[1] = h;
        q.radiusPx = item.radius;
        q.opacity = std::clamp(item.opacity, 0.0f, 1.0f);
        q.contentOpacity = std::clamp(item.contentOpacity, 0.0f, 1.0f);
        q.hasTexture = frame ? 1.0f : 0.0f;
        q.hasColorKey = (frame && item.hasColorKey) ? 1.0f : 0.0f;
        q.colorKeyRgb[0] = static_cast<float>(GetRValue(item.colorKeyRgb)) / 255.0f;
        q.colorKeyRgb[1] = static_cast<float>(GetGValue(item.colorKeyRgb)) / 255.0f;
        q.colorKeyRgb[2] = static_cast<float>(GetBValue(item.colorKeyRgb)) / 255.0f;
        q.solidAlpha = tokens.placeholderBackgroundOpacity;
        q.slideX = item.slideX;
        q.axisX = ox - item.pivotOffsetX;
        q.screenMidY = screenMidY;
        q.sinTheta = std::sin(theta);
        q.cosTheta = std::cos(theta);
        q.perspDist = perspDist;

        if (item.shadowSuppressed || !item.hasDwmShadow) {
            q.padPx = 0.0f;
        } else {
            q.padPx = maxShadowPad;
            const ShadowPreset& endPreset = item.activateOnLand ? kWin11ActiveShadow : kWin11InactiveShadow;
            const float sr = std::clamp(item.shadowRamp, 0.0f, 1.0f);
            q.shadow1Alpha   = lerp(kCardFlightShadow.key.alpha, endPreset.key.alpha, sr);
            q.shadow1Sigma   = lerp(kCardFlightShadow.key.sigma150, endPreset.key.sigma150, sr) * shadowScale;
            q.shadow1OffsetY = lerp(kCardFlightShadow.key.offsetY150, endPreset.key.offsetY150, sr) * shadowScale;
            q.shadow1InsetX  = lerp(kCardFlightShadow.key.insetX150, endPreset.key.insetX150, sr) * shadowScale;
            q.shadow1InsetY  = lerp(kCardFlightShadow.key.insetY150, endPreset.key.insetY150, sr) * shadowScale;
            q.shadow2Alpha   = lerp(kCardFlightShadow.ambient.alpha, endPreset.ambient.alpha, sr);
            q.shadow2Sigma   = lerp(kCardFlightShadow.ambient.sigma150, endPreset.ambient.sigma150, sr) * shadowScale;
            q.shadow2OffsetY = lerp(kCardFlightShadow.ambient.offsetY150, endPreset.ambient.offsetY150, sr) * shadowScale;
            q.shadow2InsetX  = lerp(kCardFlightShadow.ambient.insetX150, endPreset.ambient.insetX150, sr) * shadowScale;
            q.shadow2InsetY  = lerp(kCardFlightShadow.ambient.insetY150, endPreset.ambient.insetY150, sr) * shadowScale;
        }

        if (!impl_->drawQuad(q, frame)) return false;

        if (!frame && icon) {
            const float iconSide = std::min({ tokens.iconSizeDip * dpiScale_, w, h });
            FlightQuadConstants iq = q;
            iq.originPx[0] = ox + (w - iconSide) * 0.5f;
            iq.originPx[1] = oy + (h - iconSide) * 0.5f;
            iq.sizePx[0] = iconSide;
            iq.sizePx[1] = iconSide;
            iq.radiusPx = tokens.iconCornerRadiusDip * dpiScale_;
            iq.padPx = 0.0f;
            iq.hasTexture = 1.0f;
            iq.hasColorKey = 0.0f;
            iq.contentOpacity = 1.0f;
            iq.solidAlpha = 0.0f;
            iq.shadow1Alpha = 0.0f;
            iq.shadow2Alpha = 0.0f;
            if (!impl_->drawQuad(iq, icon)) return false;
        }
    }

    const HRESULT presentHr = impl_->swapChain->Present(0, 0);
    auto raiseTopBarOverlayWindows = [&]() {
        glass_ui::raiseTopBarAboveOverlay(topBarHwnd, topBarPopupHwnd);
    };
    if (justShown) {
        SetWindowPos(hwnd_, HWND_TOPMOST, monitorRect_.left, monitorRect_.top,
            static_cast<int>(widthPx_), static_cast<int>(heightPx_), SWP_NOACTIVATE | SWP_SHOWWINDOW);
        if (stripHwnd && IsWindow(stripHwnd)) {
            SetWindowPos(stripHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        raiseTopBarOverlayWindows();
        if (impl_->composition) {
            impl_->composition->Commit();
        }
    } else {
        bool needTopBarRaise = !isWindowBelowOrSame(topBarHwnd, hwnd_) || !isWindowBelowOrSame(topBarPopupHwnd, hwnd_);
        if (stripHwnd && IsWindow(stripHwnd) && IsWindowVisible(stripHwnd) &&
            !isWindowBelowOrSame(stripHwnd, hwnd_)) {
            SetWindowPos(hwnd_, stripHwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            needTopBarRaise = needTopBarRaise || !isWindowBelowOrSame(topBarHwnd, stripHwnd);
        }
        if (needTopBarRaise) {
            raiseTopBarOverlayWindows();
        }
    }
    ++drawCount_;
    return SUCCEEDED(presentHr) && SUCCEEDED(impl_->device->GetDeviceRemovedReason());
}

void FlightOverlay::clearAndHide() {
    if (!hwnd_ || !impl_) return;
    if (!shown_) return;
    shown_ = false;
    if (impl_->renderTarget && impl_->context && impl_->swapChain) {
        constexpr float kClear[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
        impl_->context->ClearRenderTargetView(impl_->renderTarget.Get(), kClear);
        impl_->swapChain->Present(0, 0);
        if (impl_->composition) impl_->composition->Commit();
        impl_->context->Flush();
        ComPtr<IDXGIDevice3> dxgi3;
        if (impl_->device && SUCCEEDED(impl_->device.As(&dxgi3)) && dxgi3) {
            dxgi3->Trim();
        }
    }
    ShowWindow(hwnd_, SW_HIDE);
}

void FlightOverlay::suspendGpu() noexcept {
    if (!impl_) return;
    clearAndHide();
    shown_ = false;
    if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
    if (impl_->context) {
        impl_->context->OMSetRenderTargets(0, nullptr, nullptr);
        impl_->context->ClearState();
    }
    if (impl_->visual && impl_->composition) {
        impl_->visual->SetContent(nullptr);
        impl_->composition->Commit();
    }
    impl_->renderTarget.Reset();
    impl_->backBuffer.Reset();
    impl_->swapChain.Reset();
    if (impl_->context) {
        impl_->context->Flush();
    }
    ComPtr<IDXGIDevice3> d3;
    if (impl_->device && SUCCEEDED(impl_->device.As(&d3)) && d3) {
        d3->Trim();
    }
}

bool FlightOverlay::resumeGpu() {
    if (!impl_) return false;
    return impl_->ensureSwapChain();
}

LRESULT CALLBACK FlightOverlay::wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    if (msg == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace stagedeck::visual
