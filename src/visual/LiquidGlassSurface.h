#pragma once

#include "common/Types.h"
#include "visual/DesktopItemsBridge.h"
#include "visual/PreviewImage.h"

#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace stagedeck::visual {

enum class GlassMeniscusAxis : int {
    TopDome = 0,     // Bottom sheet surging upward
    LeftSideDome = 1,// Right sheet gliding leftward
    Calm = 2,        // Static dock pill or symmetric zoom card
    BottomDome = 3,  // Top-bar dropdown sheet pouring downward
};

struct LiquidGlassFrameParams {
    float anchorX = 0.0f;
    float anchorY = 0.0f;
    float centerFromAnchorX = 0.0f;
    float centerFromAnchorY = 0.0f;
    float cardWidth = 320.0f;
    float cardHeight = 240.0f;
    float scaleX = 1.0f;
    float scaleY = 1.0f;
    float cornerRadiusPx = 51.0f;
    float smoothRatio = 1.65f;
    float squircleExp = 3.8f;
    float opacity = 1.0f;
    float archPx = 0.0f;
    float fluidEnergy = 0.0f;
    float phaseTimeSec = 0.0f;
    GlassMeniscusAxis meniscusAxis = GlassMeniscusAxis::TopDome;
    bool darkTheme = true;
    float cursorLocalX = -9999.0f;
    float cursorLocalY = -9999.0f;
    float cursorGlintAlpha = 0.0f;
    float dpiScale = 1.0f;
    float bevelWidthDip = 42.0f;
    float refractOffsetDip = 34.0f;
    ID3D11ShaderResourceView* fgContentSrv = nullptr; // Optional scaled content (e.g. live WeChat capture)
    float fgContentAlpha = 0.0f;
    bool uiDirtyDraw = false;
};

struct GlassTextFormats {
    float builtDpi = 0.0f;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> title;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> badge;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> itemLabel;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> emptyHint;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> pillText;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> toastText;
};

struct GlassCachedBitmap {
    const PreviewPixels* src = nullptr;
    std::weak_ptr<const PreviewPixels> srcWeak;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> bmp;
};

struct GlassDibSurface {
    HDC memDc = nullptr;
    HBITMAP hbm = nullptr;
    HGDIOBJ oldBm = nullptr;
    void* bits = nullptr;
    int w = 0;
    int h = 0;
    Microsoft::WRL::ComPtr<IWICBitmap> wicBmp;
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
    std::unordered_map<std::wstring, GlassCachedBitmap> bmpCache;

    void release();
    void copyToDibBits() const;
};

// Reusable Apple WWDC25 Liquid Glass D3D11 + DirectComposition GPU compositor
// (continuous Squircle SDF, Snell IOR=1.50 refraction, RGB spectral dispersion, Schlick Fresnel,
// directional specular rim, viscous meniscus dome, interactive cursor glint, and headless DIB fallback).
class LiquidGlassSurface {
public:
    LiquidGlassSurface() = default;
    ~LiquidGlassSurface();
    LiquidGlassSurface(const LiquidGlassSurface&) = delete;
    LiquidGlassSurface& operator=(const LiquidGlassSurface&) = delete;

    bool init(HWND targetHwnd);
    void shutdown();
    void suspendGpuForSleep();
    static void releaseSharedGpuForSleep() noexcept;
    bool recoverIfDeviceLost();

    bool initialized() const noexcept { return initialized_; }
    bool hasGpuPipeline() const noexcept { return gpuReady_; }
    bool isGpuActive() const noexcept { return gpuReady_ && swapChain_ != nullptr && rtv_ != nullptr; }

    bool ensureSwapChainSize(int w, int h);
    bool ensureUiTextureSize(int w, int h);
    bool ensureTexts(float dpi);
    bool ensureDibSurface(GlassDibSurface& s, int w, int h);

    void uploadBgRgbaPixels(int w, int h, const uint8_t* pixelsBgra);
    void captureScreenRectAsBg(int sx, int sy, int w, int h, bool forceSyntheticIfBlack = false);
    bool hasCapturedBgForSize(int w, int h) const noexcept { return bgSrv_ != nullptr && bgW_ == w && bgH_ == h; }

    // Real-time GPU-to-GPU monitor backdrop via Windows.Graphics.Capture (shared per HMONITOR,
    // verified WDA_EXCLUDEFROMCAPTURE & borderless capture, zero CPU readback, torn down cleanly
    // when all glass surfaces close so idle MPO/DirectFlip & CPU cost stay 0%).
    void setLiveBackdropActive(bool active, HWND notifyHwnd, UINT notifyMsg, int screenX, int screenY, int w, int h);
    bool consumeLiveBackdropFrame();
    bool isLiveBackdropActive() const noexcept { return liveActive_; }
    uint64_t liveBackdropFrameCount() const noexcept { return liveFramesConsumed_; }

    ID2D1DeviceContext* beginUiDraw();
    void endUiDraw();

    ID2D1Bitmap* resolveBitmap(
        ID2D1RenderTarget* rt,
        std::unordered_map<std::wstring, GlassCachedBitmap>& cache,
        const DesktopBridgeRecord& rec);
    std::unordered_map<std::wstring, GlassCachedBitmap>& gpuBmpCache() noexcept { return gpuBmpCache_; }
    static void pruneBitmapCache(std::unordered_map<std::wstring, GlassCachedBitmap>& cache);

    // Shares the process-wide multithreaded BGRA D3D11 device with StripRenderer/CaptureService/FlightOverlay
    // so StageDeck runs on a single GPU device instead of spinning up duplicate driver threads & heaps.
    struct SharedD3D11Handle {
        std::shared_ptr<void> keepAlive;
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    };
    static bool acquireSharedD3D11(SharedD3D11Handle& out);

    bool render(
        const LiquidGlassFrameParams& params,
        PreviewPixels* outTestPixels = nullptr,
        bool snapSettledForReadback = false);

    ID2D1Factory1* d2dFactory() const noexcept { return d2dFactory_.Get(); }
    ID2D1StrokeStyle* roundStroke() const noexcept { return roundStroke_.Get(); }
    ID3D11Device* d3dDevice() const noexcept { return d3dDevice_.Get(); }
    IWICImagingFactory* wic() const noexcept { return wic_.Get(); }
    const GlassTextFormats& texts() const noexcept { return texts_; }
    int canvasWidth() const noexcept { return canvasW_; }
    int canvasHeight() const noexcept { return canvasH_; }

private:
    struct SharedGpuResources;
    static std::shared_ptr<SharedGpuResources> acquireSharedGpuResources(bool createIfMissing = true);
    bool ensureBgTextureSize(int w, int h);
    void trimGpuResources() const noexcept;
    std::shared_ptr<SharedGpuResources> shared_;

    HWND targetHwnd_ = nullptr;
    bool initialized_ = false;
    bool gpuReady_ = false;

    Microsoft::WRL::ComPtr<ID3D11Device> d3dDevice_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3dCtx_;
    Microsoft::WRL::ComPtr<IDXGIFactory2> dxgiFactory_;
    Microsoft::WRL::ComPtr<IDCompositionDevice> dcomp_;
    Microsoft::WRL::ComPtr<IDCompositionTarget> dcompTarget_;
    Microsoft::WRL::ComPtr<IDCompositionVisual> dcompVisual_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv_;

    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cb_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> linClamp_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> blendOpaque_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizer_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> bgTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> bgSrv_;
    int bgW_ = 0;
    int bgH_ = 0;
    float bgValidMinU_ = 0.0f;
    float bgValidMinV_ = 0.0f;
    float bgValidMaxU_ = 1.0f;
    float bgValidMaxV_ = 1.0f;
    std::vector<uint8_t> captureBuf_;
    HDC bgScratchDc_ = nullptr;
    HBITMAP bgScratchHbm_ = nullptr;
    HGDIOBJ bgScratchOldBm_ = nullptr;
    void* bgScratchBits_ = nullptr;
    int bgScratchW_ = 0;
    int bgScratchH_ = 0;

    bool liveActive_ = false;
    uint64_t liveSubId_ = 0;
    HMONITOR liveMon_ = nullptr;
    HWND liveNotifyHwnd_ = nullptr;
    UINT liveNotifyMsg_ = 0;
    int liveX_ = 0;
    int liveY_ = 0;
    int liveW_ = 0;
    int liveH_ = 0;
    uint64_t lastLiveSeq_ = 0;
    uint64_t liveFramesConsumed_ = 0;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> uiTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> uiSrv_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> uiD2dTgt_;
    int uiW_ = 0;
    int uiH_ = 0;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> testReadbackTex_;
    int testRbW_ = 0;
    int testRbH_ = 0;

    Microsoft::WRL::ComPtr<ID2D1Factory1> d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1Device> d2dDevice_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> d2dCtx_;
    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> roundStroke_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_;
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic_;

    int canvasW_ = 0;
    int canvasH_ = 0;
    ULONGLONG lastRecoveryTick_ = 0;
    GlassTextFormats texts_{};
    std::unordered_map<std::wstring, GlassCachedBitmap> gpuBmpCache_;
};

// Shared D2D Squircle + geometric vector UI icon helpers
namespace glass_ui {

D2D1_COLOR_F rgbaF(uint8_t r, uint8_t g, uint8_t b, float a) noexcept;
D2D1_RECT_F toD2Rect(const RectF& r) noexcept;

Microsoft::WRL::ComPtr<ID2D1PathGeometry> buildSquirclePath(
    ID2D1Factory* factory,
    const RectF& rect,
    float radiusPx,
    float smoothRatio = 1.65f,
    float exponent = 3.8f);

void drawVectorFolderIcon(ID2D1RenderTarget* rt, ID2D1StrokeStyle* strokeStyle, const RectF& b, float d, ID2D1Brush* br);
void drawVectorRefreshIcon(ID2D1RenderTarget* rt, ID2D1StrokeStyle* strokeStyle, const RectF& b, float d, ID2D1Brush* br);
void drawVectorCloseIcon(ID2D1RenderTarget* rt, ID2D1StrokeStyle* strokeStyle, const RectF& b, float d, ID2D1Brush* br);
void drawVectorWeChatBadge(ID2D1RenderTarget* rt, ID2D1Factory* factory, const RectF& b, float d, bool activeGlow);
void drawVectorAirDropFolderBadge(ID2D1RenderTarget* rt, ID2D1Factory* factory, ID2D1StrokeStyle* strokeStyle, const RectF& b, float d, bool openGlow);

bool isWindowStrictlyAbove(HWND upper, HWND lower) noexcept;
void raiseTopBarAboveOverlay(HWND barHwnd, HWND popupHwnd) noexcept;

} // namespace glass_ui

} // namespace stagedeck::visual
