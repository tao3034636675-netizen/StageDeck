#include "visual/StripRenderer.h"
#include "visual/LiquidGlassSurface.h"

#include <d3d10_1.h>
#include <d3dcompiler.h>
#include <dcomp.h>
#include <dxgi1_3.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

namespace stagedeck::visual {
namespace {

using Microsoft::WRL::ComPtr;

constexpr char kShader[] = R"(
cbuffer Quad : register(b0) {
    float2 canvas;
    float2 origin;
    float2 size;
    float radius;
    float padding;
    float shadowSpread;
    float shadowOffset;
    float shadowAlpha;
    float borderWidth;
    float solidAlpha;
    float hasTexture;
    float opacity;
    float slideX;
    float axisX;
    float screenMidY;
    float sinTheta;
    float cosTheta;
    float perspDist;
    float blurAmount;
    float2 reserved;
};
struct Vertex { float4 position : SV_POSITION; float2 local : TEXCOORD0; };
Vertex VSMain(uint id : SV_VertexID) {
    float2 corner = float2(id & 1, id >> 1);
    float2 local = lerp(-padding.xx, size + padding.xx, corner);
    float2 flatPos = origin + local;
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
float roundedDistance(float2 local, float2 boxSize, float r) {
    float2 q = abs(local - boxSize * 0.5) - boxSize * 0.5 + r;
    return min(max(q.x, q.y), 0) + length(max(q, 0)) - r;
}
float sampleMaskA(float2 sUv, float2 uvDx, float2 uvDy) {
    float inBox = step(0.0, sUv.x) * step(sUv.x, 1.0) * step(0.0, sUv.y) * step(sUv.y, 1.0);
    return image.SampleGrad(imageSampler, saturate(sUv), uvDx, uvDy).a * inBox;
}
float4 PSMain(Vertex v) : SV_TARGET {
    float2 uv = v.local / size;
    float2 uvDx = ddx(uv);
    float2 uvDy = ddy(uv);
    float4 color = float4(0.10, 0.11, 0.13, 1) * solidAlpha;
    float4 tex = float4(0, 0, 0, 0);
    if (hasTexture > 0.5) {
        tex = image.SampleGrad(imageSampler, uv, uvDx, uvDy);
        if (blurAmount > 0.01) {
            float2 off = float2(blurAmount * 0.0045, blurAmount * 0.0068);
            float4 acc = tex * 0.24;
            acc += image.SampleGrad(imageSampler, uv + float2(-off.x, 0.0), uvDx, uvDy) * 0.12;
            acc += image.SampleGrad(imageSampler, uv + float2( off.x, 0.0), uvDx, uvDy) * 0.12;
            acc += image.SampleGrad(imageSampler, uv + float2(0.0, -off.y), uvDx, uvDy) * 0.12;
            acc += image.SampleGrad(imageSampler, uv + float2(0.0,  off.y), uvDx, uvDy) * 0.12;
            acc += image.SampleGrad(imageSampler, uv + float2(-off.x, -off.y), uvDx, uvDy) * 0.07;
            acc += image.SampleGrad(imageSampler, uv + float2( off.x, -off.y), uvDx, uvDy) * 0.07;
            acc += image.SampleGrad(imageSampler, uv + float2(-off.x,  off.y), uvDx, uvDy) * 0.07;
            acc += image.SampleGrad(imageSampler, uv + float2( off.x,  off.y), uvDx, uvDy) * 0.07;
            tex = acc;
        }
        tex.rgb = min(tex.rgb, tex.a.xxx);
    }

    float shadow = 0.0;
    const bool isContourIcon = (borderWidth <= 0.001 && solidAlpha <= 0.001 && hasTexture > 0.5 && radius <= 0.001);
    if (isContourIcon) {
        float inside = step(0.0, v.local.x) * step(v.local.x, size.x) * step(0.0, v.local.y) * step(v.local.y, size.y);
        color = tex * inside;
        if (shadowAlpha > 0.001 && color.a < 0.999) {
            float2 sc = (v.local - float2(0, shadowOffset)) / size;
            float2 radUv = max(float2(shadowSpread / max(size.x, 1.0), shadowSpread / max(size.y, 1.0)), float2(0.015, 0.015)) * 0.65;
            float sA = sampleMaskA(sc, uvDx, uvDy) * 0.36
                + sampleMaskA(sc + float2(-radUv.x, -radUv.y), uvDx, uvDy) * 0.16
                + sampleMaskA(sc + float2( radUv.x, -radUv.y), uvDx, uvDy) * 0.16
                + sampleMaskA(sc + float2(-radUv.x,  radUv.y), uvDx, uvDy) * 0.16
                + sampleMaskA(sc + float2( radUv.x,  radUv.y), uvDx, uvDy) * 0.16;
            shadow = saturate(sA) * shadowAlpha;
        }
    } else {
        float r = min(radius, min(size.x, size.y) * 0.5);
        float distance = roundedDistance(v.local, size, r);
        float aa = max(length(float2(ddx(distance), ddy(distance))), 1e-4);
        float coverage = saturate(0.5 - distance / aa);
        if (hasTexture > 0.5) {
            color = (borderWidth > 0) ? (tex + (color * 0.35) * (1 - tex.a)) : tex;
        }
        if (borderWidth > 0) {
            float innerCoverage = saturate(0.5 - (distance + borderWidth) / aa);
            float edge = coverage - innerCoverage;
            color = color * coverage;
            float edgeAlpha = edge * 0.26;
            color = float4(edgeAlpha.xxx, edgeAlpha) + color * (1 - edgeAlpha);
        } else {
            color *= coverage;
        }
        if (color.a < 0.999 && shadowAlpha > 0.001) {
            float shifted = roundedDistance(v.local - float2(0, shadowOffset), size, r);
            float u = saturate(max(shifted, 0) / max(shadowSpread, 0.001));
            shadow = shadowAlpha * exp(-3.4 * u * u) * (1.0 - smoothstep(0.65, 1.0, u));
        }
    }
    float4 output = color + float4(0, 0, 0, shadow) * (1 - color.a);
    return output * opacity;
}
)";

struct alignas(16) QuadConstants {
    float canvas[2];
    float origin[2];
    float size[2];
    float radius;
    float padding;
    float shadowSpread;
    float shadowOffset;
    float shadowAlpha;
    float borderWidth;
    float solidAlpha;
    float hasTexture;
    float opacity;
    float slideX;
    float axisX;
    float screenMidY;
    float sinTheta;
    float cosTheta;
    float perspDist;
    float blurAmount = 0.0f;
    float reserved[2]{};
};
static_assert(sizeof(QuadConstants) == 96);

constexpr float kPi = 3.14159265358979323846f;

struct QuadTransform {
    float opacity = 1.0f;
    float slideX = 0.0f;
    float axisX = 0.0f;
    float screenMidY = 0.0f;
    float sinTheta = 0.0f;
    float cosTheta = 1.0f;
    float perspDist = 1.0f;
    float blurAmount = 0.0f;
};

RectF scaleRectAround(const RectF& rect, float cx, float cy, float scale) noexcept {
    if (std::fabs(scale - 1.0f) <= 1e-4f) return rect;
    return RectF{
        cx + (rect.left - cx) * scale,
        cy + (rect.top - cy) * scale,
        cx + (rect.right - cx) * scale,
        cy + (rect.bottom - cy) * scale,
    };
}

bool validRect(const RectF& rect) {
    return std::isfinite(rect.left) && std::isfinite(rect.top) &&
        std::isfinite(rect.right) && std::isfinite(rect.bottom) &&
        rect.width() > 0 && rect.height() > 0;
}

bool getCompiledStripShaders(ComPtr<ID3DBlob>& vertexCode, ComPtr<ID3DBlob>& pixelCode) {
    static std::mutex mu;
    static ComPtr<ID3DBlob> cachedVs;
    static ComPtr<ID3DBlob> cachedPs;
    std::lock_guard<std::mutex> lk(mu);
    if (cachedVs && cachedPs) {
        vertexCode = cachedVs;
        pixelCode = cachedPs;
        return true;
    }
    ComPtr<ID3DBlob> vs, ps, errors;
    constexpr UINT compileFlags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
    if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, nullptr, nullptr, nullptr,
            "VSMain", "vs_5_0", compileFlags, 0, &vs, &errors)) ||
        FAILED(D3DCompile(kShader, sizeof(kShader) - 1, nullptr, nullptr, nullptr,
            "PSMain", "ps_5_0", compileFlags, 0, &ps, &errors))) {
        return false;
    }
    cachedVs = vs;
    cachedPs = ps;
    vertexCode = cachedVs;
    pixelCode = cachedPs;
    return true;
}

} // namespace

struct StripRenderer::Impl {
    std::shared_ptr<void> sharedGpuKeepAlive;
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
    ComPtr<ID3D11Texture2D> readback;
    uint32_t width = 0;
    uint32_t height = 0;
    double qpcFreqMs = 1.0;
    RenderFrameTiming lastTiming{};

    bool createShaders() {
        ComPtr<ID3DBlob> vertexCode;
        ComPtr<ID3DBlob> pixelCode;
        if (!getCompiledStripShaders(vertexCode, pixelCode)) return false;
        if (FAILED(device->CreateVertexShader(vertexCode->GetBufferPointer(), vertexCode->GetBufferSize(),
                nullptr, &vertexShader)) ||
            FAILED(device->CreatePixelShader(pixelCode->GetBufferPointer(), pixelCode->GetBufferSize(),
                nullptr, &pixelShader))) return false;

        D3D11_BUFFER_DESC buffer{};
        buffer.ByteWidth = sizeof(QuadConstants);
        buffer.Usage = D3D11_USAGE_DYNAMIC;
        buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        buffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateBuffer(&buffer, nullptr, &constants))) return false;

        D3D11_SAMPLER_DESC sampling{};
        sampling.Filter = D3D11_FILTER_ANISOTROPIC;
        sampling.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampling.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampling.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampling.MaxAnisotropy = 8;
        sampling.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device->CreateSamplerState(&sampling, &sampler))) return false;

        D3D11_BLEND_DESC blending{};
        auto& output = blending.RenderTarget[0];
        output.BlendEnable = TRUE;
        output.SrcBlend = D3D11_BLEND_ONE;
        output.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        output.BlendOp = D3D11_BLEND_OP_ADD;
        output.SrcBlendAlpha = D3D11_BLEND_ONE;
        output.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        output.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        output.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(device->CreateBlendState(&blending, &blend))) return false;
        D3D11_RASTERIZER_DESC raster{};
        raster.FillMode = D3D11_FILL_SOLID;
        raster.CullMode = D3D11_CULL_NONE;
        raster.DepthClipEnable = TRUE;
        return SUCCEEDED(device->CreateRasterizerState(&raster, &rasterizer));
    }

    bool ensureSwapChain() {
        if (swapChain && renderTarget) return true;
        if (!device || !composition || !visual || !target || width == 0 || height == 0) return false;
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(device.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) ||
            FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) return false;
        DXGI_SWAP_CHAIN_DESC1 chain{};
        chain.Width = width;
        chain.Height = height;
        chain.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        chain.SampleDesc.Count = 1;
        chain.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        chain.BufferCount = 3;
        chain.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        chain.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        if (FAILED(factory->CreateSwapChainForComposition(device.Get(), &chain, nullptr, &swapChain)) ||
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

    bool imageView(const PreviewImage& source, ComPtr<ID3D11ShaderResourceView>& view) {
        if (source.srv) {
            view = source.srv;
            return true;
        }
        D3D11_TEXTURE2D_DESC description{};
        source.texture->GetDesc(&description);
        if (description.SampleDesc.Count != 1 || description.ArraySize != 1) return false;
        if (description.MipLevels > 1 && (description.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
            return SUCCEEDED(device->CreateShaderResourceView(source.texture.Get(), nullptr, &view));
        }
        // Generate a full mip chain for readable text and stable downscaling beyond 2x.
        description.MipLevels = 0;
        description.Usage = D3D11_USAGE_DEFAULT;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        description.CPUAccessFlags = 0;
        description.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
        ComPtr<ID3D11Texture2D> mipTexture;
        if (FAILED(device->CreateTexture2D(&description, nullptr, &mipTexture)) ||
            FAILED(device->CreateShaderResourceView(mipTexture.Get(), nullptr, &view))) return false;
        context->CopySubresourceRegion(mipTexture.Get(), 0, 0, 0, 0, source.texture.Get(), 0, nullptr);
        context->GenerateMips(view.Get());
        return true;
    }

    bool quad(const RectF& rect, const PreviewImage& image, float radius, float spread,
        float offset, float alpha, float borderWidth, float solidAlpha, const QuadTransform& xform) {
        if (!validRect(rect)) return false;
        if (xform.opacity <= 1e-4f) return true;
        ComPtr<ID3D11ShaderResourceView> texture;
        if (image && !imageView(image, texture)) return false;
        const QuadConstants values{
            { static_cast<float>(width), static_cast<float>(height) },
            { rect.left, rect.top }, { rect.width(), rect.height() },
            radius, std::max(0.0f, spread + std::abs(offset)) + 2.0f,
            spread, offset, alpha, borderWidth, solidAlpha, image ? 1.0f : 0.0f,
            std::clamp(xform.opacity, 0.0f, 1.0f),
            xform.slideX, xform.axisX, xform.screenMidY,
            xform.sinTheta, xform.cosTheta, std::max(1.0f, xform.perspDist),
            xform.blurAmount, {}
        };
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
        std::memcpy(mapped.pData, &values, sizeof(values));
        context->Unmap(constants.Get(), 0);
        ID3D11ShaderResourceView* view = texture.Get();
        context->PSSetShaderResources(0, 1, &view);
        context->Draw(4, 0);
        view = nullptr;
        context->PSSetShaderResources(0, 1, &view);
        return true;
    }

    bool copyPixels(PreviewPixels& pixels) {
        if (!readback) {
            D3D11_TEXTURE2D_DESC description{};
            backBuffer->GetDesc(&description);
            description.BindFlags = 0;
            description.Usage = D3D11_USAGE_STAGING;
            description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            description.MiscFlags = 0;
            if (FAILED(device->CreateTexture2D(&description, nullptr, &readback))) return false;
        }
        context->CopyResource(readback.Get(), backBuffer.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
        pixels.width = width;
        pixels.height = height;
        pixels.bgra.resize(static_cast<size_t>(width) * height * 4);
        for (uint32_t row = 0; row < height; ++row) {
            std::memcpy(pixels.bgra.data() + static_cast<size_t>(row) * width * 4,
                static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(row) * mapped.RowPitch,
                static_cast<size_t>(width) * 4);
        }
        context->Unmap(readback.Get(), 0);
        return true;
    }
};

StripRenderer::StripRenderer() : impl_(std::make_unique<Impl>()) {}
StripRenderer::~StripRenderer() = default;

ID3D11Device* StripRenderer::device() const { return impl_->device.Get(); }

void StripRenderer::shutdown() {
    auto& state = *impl_;
    if (state.context) {
        state.context->OMSetRenderTargets(0, nullptr, nullptr);
        state.context->ClearState();
    }
    state.readback.Reset();
    state.renderTarget.Reset();
    state.backBuffer.Reset();
    state.visual.Reset();
    state.target.Reset();
    state.composition.Reset();
    state.swapChain.Reset();
    state.rasterizer.Reset();
    state.blend.Reset();
    state.sampler.Reset();
    state.constants.Reset();
    state.pixelShader.Reset();
    state.vertexShader.Reset();
    state.context.Reset();
    state.device.Reset();
    state.sharedGpuKeepAlive.reset();
    state.width = 0;
    state.height = 0;
}

bool StripRenderer::reinitialize(HWND overlay) {
    shutdown();
    return initialize(overlay);
}

bool StripRenderer::isDeviceLost() const noexcept {
    return !impl_ || !impl_->device || FAILED(impl_->device->GetDeviceRemovedReason());
}

bool StripRenderer::initialize(HWND overlay) {
    if (!overlay || impl_->device) return false;
    auto& state = *impl_;
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    state.qpcFreqMs = (freq.QuadPart > 0) ? (static_cast<double>(freq.QuadPart) / 1000.0) : 1.0;
    LiquidGlassSurface::SharedD3D11Handle sharedGpu{};
    if (LiquidGlassSurface::acquireSharedD3D11(sharedGpu) && sharedGpu.device && sharedGpu.context) {
        state.sharedGpuKeepAlive = std::move(sharedGpu.keepAlive);
        state.device = std::move(sharedGpu.device);
        state.context = std::move(sharedGpu.context);
    } else {
        constexpr D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0 };
        HRESULT result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 1, D3D11_SDK_VERSION,
            &state.device, nullptr, &state.context);
        if (FAILED(result)) {
            result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 1, D3D11_SDK_VERSION,
                &state.device, nullptr, &state.context);
        }
        if (FAILED(result)) return false;
    }
    ComPtr<ID3D10Multithread> multithread;
    if (FAILED(state.device.As(&multithread))) return false;
    multithread->SetMultithreadProtected(TRUE);
    if (!state.createShaders()) return false;

    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIDevice1> dxgi1;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(state.device.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) return false;
    if (SUCCEEDED(state.device.As(&dxgi1)) && dxgi1) {
        dxgi1->SetMaximumFrameLatency(1);
    }
    RECT client{};
    if (!GetClientRect(overlay, &client)) return false;
    state.width = static_cast<uint32_t>(std::max<LONG>(1, client.right - client.left));
    state.height = static_cast<uint32_t>(std::max<LONG>(1, client.bottom - client.top));
    DXGI_SWAP_CHAIN_DESC1 chain{};
    chain.Width = state.width;
    chain.Height = state.height;
    chain.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    chain.SampleDesc.Count = 1;
    chain.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    chain.BufferCount = 3;
    chain.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    chain.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    if (FAILED(factory->CreateSwapChainForComposition(state.device.Get(), &chain, nullptr, &state.swapChain)) ||
        FAILED(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&state.composition))) ||
        FAILED(state.composition->CreateTargetForHwnd(overlay, TRUE, &state.target)) ||
        FAILED(state.composition->CreateVisual(&state.visual)) ||
        FAILED(state.visual->SetContent(state.swapChain.Get())) ||
        FAILED(state.target->SetRoot(state.visual.Get())) ||
        FAILED(state.composition->Commit())) return false;
    return state.attachBackBuffer();
}

bool StripRenderer::resize(uint32_t width, uint32_t height) {
    auto& state = *impl_;
    if (width == 0 || height == 0 ||
        width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) return false;
    if (!state.swapChain) {
        state.width = width;
        state.height = height;
        return state.device != nullptr;
    }
    if (width == state.width && height == state.height) return true;
    state.context->OMSetRenderTargets(0, nullptr, nullptr);
    state.renderTarget.Reset();
    state.backBuffer.Reset();
    state.readback.Reset();
    if (FAILED(state.swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0))) return false;
    state.width = width;
    state.height = height;
    return state.attachBackBuffer();
}

void StripRenderer::suspendGpu() noexcept {
    auto& state = *impl_;
    if (!state.device) return;
    if (state.context) {
        state.context->OMSetRenderTargets(0, nullptr, nullptr);
        state.context->ClearState();
    }
    if (state.visual && state.composition) {
        state.visual->SetContent(nullptr);
        state.composition->Commit();
    }
    state.renderTarget.Reset();
    state.backBuffer.Reset();
    state.readback.Reset();
    state.swapChain.Reset();
    if (state.context) {
        state.context->Flush();
    }
    ComPtr<IDXGIDevice3> d3;
    if (SUCCEEDED(state.device.As(&d3)) && d3) {
        d3->Trim();
    }
}

bool StripRenderer::resumeGpu() {
    auto& state = *impl_;
    return state.ensureSwapChain();
}

bool StripRenderer::draw(std::span<const DrawCard> cards, float dpiScale,
    const layout::LayoutTokens& tokens, PreviewPixels* screenshot, uint32_t syncInterval) {
    auto& state = *impl_;
    if (!state.renderTarget && !state.ensureSwapChain()) return false;
    if (!state.renderTarget || !std::isfinite(dpiScale) || dpiScale <= 0) return false;
    auto qpcNow = []() noexcept -> double {
        LARGE_INTEGER li{};
        QueryPerformanceCounter(&li);
        return static_cast<double>(li.QuadPart);
    };
    const double tDraw0 = qpcNow();
    constexpr float clear[4]{};
    state.context->ClearRenderTargetView(state.renderTarget.Get(), clear);
    ID3D11RenderTargetView* target = state.renderTarget.Get();
    state.context->OMSetRenderTargets(1, &target, nullptr);
    state.context->OMSetBlendState(state.blend.Get(), nullptr, 0xffffffff);
    state.context->RSSetState(state.rasterizer.Get());
    const D3D11_VIEWPORT viewport{ 0, 0, static_cast<float>(state.width), static_cast<float>(state.height), 0, 1 };
    state.context->RSSetViewports(1, &viewport);
    state.context->IASetInputLayout(nullptr);
    state.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    state.context->VSSetShader(state.vertexShader.Get(), nullptr, 0);
    state.context->PSSetShader(state.pixelShader.Get(), nullptr, 0);
    ID3D11Buffer* buffer = state.constants.Get();
    state.context->VSSetConstantBuffers(0, 1, &buffer);
    state.context->PSSetConstantBuffers(0, 1, &buffer);
    ID3D11SamplerState* sampler = state.sampler.Get();
    state.context->PSSetSamplers(0, 1, &sampler);

    const float baseRadius = tokens.cardCornerRadiusDip * dpiScale;
    const float spread = tokens.cardShadowSpreadDip * dpiScale;
    const float offset = tokens.cardShadowOffsetYDip * dpiScale;
    const float axisX = tokens.rightSide
        ? (static_cast<float>(state.width) - tokens.cardLeftDip * dpiScale)
        : (tokens.cardLeftDip * dpiScale);
    const float screenMidY = static_cast<float>(state.height) * 0.5f;
    const float perspDist = tokens.perspectiveDistanceDip * dpiScale;
    const float fullTiltRad = (tokens.rightSide ? -1.0f : 1.0f) * tokens.tiltAngleDeg * (kPi / 180.0f);

    for (const auto& card : cards) {
        if (card.opacity <= 1e-4f || card.layers.empty()) continue;
        const float hoverScale = std::max(0.1f, card.hoverScale);
        const float tilt = std::clamp(card.tilt, 0.0f, 1.0f);
        const float theta = fullTiltRad * tilt;
        const QuadTransform cardXform{
            card.opacity, card.slideX, axisX, screenMidY,
            std::sin(theta), std::cos(theta), perspDist,
            card.blurBackground ? 1.0f : 0.0f
        };

        // Compute group bounding-box center so single and multi-window cards scale uniformly around their own center.
        RectF bounds = card.layers[0].rect;
        for (size_t i = 1; i < card.layers.size(); ++i) {
            bounds.left = std::min(bounds.left, card.layers[i].rect.left);
            bounds.top = std::min(bounds.top, card.layers[i].rect.top);
            bounds.right = std::max(bounds.right, card.layers[i].rect.right);
            bounds.bottom = std::max(bounds.bottom, card.layers[i].rect.bottom);
        }
        const float cx = (bounds.left + bounds.right) * 0.5f;
        const float cy = (bounds.top + bounds.bottom) * 0.5f;
        const float radius = baseRadius * hoverScale;

        for (const auto& layer : card.layers) {
            const RectF scaledRect = scaleRectAround(layer.rect, cx, cy, hoverScale);
            if (!state.quad(scaledRect, layer.frame, radius, spread, offset,
                    tokens.cardShadowOpacity, 0, tokens.placeholderBackgroundOpacity, cardXform)) return false;
            if (!layer.frame && layer.icon && validRect(scaledRect)) {
                const float size = std::min({ tokens.iconSizeDip * dpiScale * hoverScale, scaledRect.width(), scaledRect.height() });
                const float left = (scaledRect.left + scaledRect.right - size) * 0.5f;
                const float top = (scaledRect.top + scaledRect.bottom - size) * 0.5f;
                if (!state.quad({ left, top, left + size, top + size }, layer.icon,
                        tokens.iconCornerRadiusDip * dpiScale * hoverScale, 0, 0, 0, 0, 0, cardXform)) return false;
            }
        }
    }
    // Every badge sits above every thumbnail and stays flat/unscaled; only slides and fades with its card.
    const BadgeRenderParams badgeParams = computeBadgeRenderParams(dpiScale, tokens);
    for (const auto& card : cards) {
        const float badgeAlpha = std::clamp(card.opacity * card.badgeOpacity, 0.0f, 1.0f);
        if (badgeAlpha <= 1e-4f) continue;
        const QuadTransform badgeXform{
            badgeAlpha, card.slideX, axisX, screenMidY,
            0.0f, 1.0f, perspDist
        };
        for (const auto& badge : card.badges) {
            if (!state.quad(badge.rect, badge.icon, badgeParams.cornerRadiusPx,
                    badgeParams.shadowSpreadPx, badgeParams.shadowOffsetPx, badgeParams.shadowAlpha,
                    badgeParams.borderWidthPx, badgeParams.backgroundOpacity, badgeXform)) return false;
        }
    }
    const double tAfterDraw = qpcNow();
    if (screenshot && !state.copyPixels(*screenshot)) return false;
    const double tBeforePresent = qpcNow();
    const HRESULT presentHr = state.swapChain->Present(syncInterval, 0);
    const double tAfterPresent = qpcNow();
    state.lastTiming.drawCpuMs = std::max(0.0, (tAfterDraw - tDraw0) / state.qpcFreqMs);
    state.lastTiming.presentWaitMs = std::max(0.0, (tAfterPresent - tBeforePresent) / state.qpcFreqMs);
    return SUCCEEDED(presentHr) && SUCCEEDED(state.device->GetDeviceRemovedReason());
}

BadgeRenderParams computeBadgeRenderParams(float dpiScale, const layout::LayoutTokens& tokens) noexcept {
    BadgeRenderParams p{};
    p.cornerRadiusPx = 0.0f;
    p.borderWidthPx = 0.0f;
    p.backgroundOpacity = 0.0f;
    p.shadowAlpha = std::clamp(tokens.iconShadowOpacity, 0.0f, 0.25f);
    p.shadowSpreadPx = std::clamp(tokens.iconShadowSpreadDip, 0.0f, 4.0f) * dpiScale;
    p.shadowOffsetPx = 1.0f * dpiScale;
    return p;
}

RenderFrameTiming StripRenderer::lastFrameTiming() const noexcept {
    return impl_->lastTiming;
}

} // namespace stagedeck::visual
