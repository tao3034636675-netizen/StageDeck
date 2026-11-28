#include "visual/FileTransferHelper.h"

#include <windows.h>
#include <ole2.h>
#include <shlobj.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <vector>

namespace stagedeck::visual {
namespace {

using Microsoft::WRL::ComPtr;

HGLOBAL createHDropGlobal(const std::wstring& filePath) {
    if (filePath.empty()) return nullptr;
    const size_t charBytes = (filePath.size() + 2u) * sizeof(wchar_t); // null + double-null terminator
    const size_t totalBytes = sizeof(DROPFILES) + charBytes;
    HGLOBAL hg = GlobalAlloc(GHND | GMEM_SHARE, totalBytes);
    if (!hg) return nullptr;
    auto* ptr = static_cast<uint8_t*>(GlobalLock(hg));
    if (!ptr) {
        GlobalFree(hg);
        return nullptr;
    }
    auto* df = reinterpret_cast<DROPFILES*>(ptr);
    df->pFiles = sizeof(DROPFILES);
    df->pt = POINT{ 0, 0 };
    df->fNC = FALSE;
    df->fWide = TRUE;
    auto* dst = reinterpret_cast<wchar_t*>(ptr + sizeof(DROPFILES));
    std::memcpy(dst, filePath.c_str(), filePath.size() * sizeof(wchar_t));
    dst[filePath.size()] = L'\0';
    dst[filePath.size() + 1] = L'\0';
    GlobalUnlock(hg);
    return hg;
}

bool isImageExtension(const std::wstring& path) {
    std::wstring ext = std::filesystem::path(path).extension().wstring();
    for (wchar_t& c : ext) c = static_cast<wchar_t>(std::towlower(c));
    return ext == L".png" || ext == L".jpg" || ext == L".jpeg" ||
           ext == L".webp" || ext == L".bmp" || ext == L".gif";
}

HGLOBAL createDibFromImageFile(const std::wstring& filePath) {
    if (!isImageExtension(filePath)) return nullptr;
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) || !wic) {
        return nullptr;
    }
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(wic->CreateDecoderFromFilename(filePath.c_str(), nullptr, GENERIC_READ,
            WICDecodeMetadataCacheOnDemand, &dec)) || !dec) {
        return nullptr;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame)) || !frame) return nullptr;

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) || !conv) return nullptr;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return nullptr;
    }
    UINT w = 0, h = 0;
    if (FAILED(conv->GetSize(&w, &h)) || w == 0 || h == 0 || w > 8192 || h > 8192) return nullptr;

    const size_t rowBytes = static_cast<size_t>(w) * 4u;
    const size_t imgBytes = rowBytes * static_cast<size_t>(h);
    const size_t totalBytes = sizeof(BITMAPINFOHEADER) + imgBytes;
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, totalBytes);
    if (!hg) return nullptr;
    auto* ptr = static_cast<uint8_t*>(GlobalLock(hg));
    if (!ptr) {
        GlobalFree(hg);
        return nullptr;
    }
    auto* bih = reinterpret_cast<BITMAPINFOHEADER*>(ptr);
    bih->biSize = sizeof(BITMAPINFOHEADER);
    bih->biWidth = static_cast<LONG>(w);
    bih->biHeight = static_cast<LONG>(h); // Bottom-up DIB for universal paste compatibility
    bih->biPlanes = 1;
    bih->biBitCount = 32;
    bih->biCompression = BI_RGB;
    bih->biSizeImage = static_cast<DWORD>(imgBytes);
    uint8_t* dstImg = ptr + sizeof(BITMAPINFOHEADER);
    if (FAILED(conv->CopyPixels(nullptr, static_cast<UINT>(rowBytes),
            static_cast<UINT>(imgBytes), dstImg))) {
        GlobalUnlock(hg);
        GlobalFree(hg);
        return nullptr;
    }
    // Composite transparent pixels over white for universal CF_DIB paste compatibility,
    // and flip top-down -> bottom-up in-place using only a single row scratch buffer.
    auto compositeRowOverWhite = [&](uint8_t* row) {
        for (size_t x = 0; x < rowBytes; x += 4) {
            const uint32_t a = row[x + 3];
            if (a < 255u) {
                const uint32_t inv = 255u - a;
                row[x + 0] = static_cast<uint8_t>((static_cast<uint32_t>(row[x + 0]) * a + 255u * inv + 127u) / 255u);
                row[x + 1] = static_cast<uint8_t>((static_cast<uint32_t>(row[x + 1]) * a + 255u * inv + 127u) / 255u);
                row[x + 2] = static_cast<uint8_t>((static_cast<uint32_t>(row[x + 2]) * a + 255u * inv + 127u) / 255u);
                row[x + 3] = 255u;
            }
        }
    };
    std::vector<uint8_t> rowTmp(rowBytes);
    for (UINT y = 0; y < h / 2u; ++y) {
        uint8_t* topRow = dstImg + static_cast<size_t>(y) * rowBytes;
        uint8_t* botRow = dstImg + static_cast<size_t>(h - 1u - y) * rowBytes;
        compositeRowOverWhite(topRow);
        compositeRowOverWhite(botRow);
        std::memcpy(rowTmp.data(), topRow, rowBytes);
        std::memcpy(topRow, botRow, rowBytes);
        std::memcpy(botRow, rowTmp.data(), rowBytes);
    }
    if ((h & 1u) != 0u) {
        compositeRowOverWhite(dstImg + static_cast<size_t>(h / 2u) * rowBytes);
    }
    GlobalUnlock(hg);
    return hg;
}

class FileDropDataObject final : public IDataObject {
public:
    explicit FileDropDataObject(std::wstring path) : path_(std::move(path)) {}

    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDataObject) {
            *ppv = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG c = --ref_;
        if (c == 0) delete this;
        return c;
    }

    IFACEMETHODIMP GetData(FORMATETC* pfmt, STGMEDIUM* pmed) override {
        if (!pfmt || !pmed) return E_INVALIDARG;
        if (FAILED(QueryGetData(pfmt))) return DV_E_FORMATETC;
        HGLOBAL hg = createHDropGlobal(path_);
        if (!hg) return E_OUTOFMEMORY;
        pmed->tymed = TYMED_HGLOBAL;
        pmed->hGlobal = hg;
        pmed->pUnkForRelease = nullptr;
        return S_OK;
    }
    IFACEMETHODIMP GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    IFACEMETHODIMP QueryGetData(FORMATETC* pfmt) override {
        if (!pfmt) return E_INVALIDARG;
        if (pfmt->cfFormat == CF_HDROP &&
            (pfmt->dwAspect & DVASPECT_CONTENT) != 0 &&
            (pfmt->tymed & TYMED_HGLOBAL) != 0) {
            return S_OK;
        }
        return DV_E_FORMATETC;
    }
    IFACEMETHODIMP GetCanonicalFormatEtc(FORMATETC*, FORMATETC* pOut) override {
        if (pOut) pOut->ptd = nullptr;
        return E_NOTIMPL;
    }
    IFACEMETHODIMP SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    IFACEMETHODIMP EnumFormatEtc(DWORD dwDirection, IEnumFORMATETC** ppenum) override {
        if (!ppenum) return E_INVALIDARG;
        if (dwDirection == DATADIR_GET) {
            FORMATETC fmt{ CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
            return SHCreateStdEnumFmtEtc(1, &fmt, ppenum);
        }
        return E_NOTIMPL;
    }
    IFACEMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    std::atomic<ULONG> ref_{ 1 };
    std::wstring path_;
};

class FileDropSource final : public IDropSource {
public:
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropSource) {
            *ppv = static_cast<IDropSource*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG c = --ref_;
        if (c == 0) delete this;
        return c;
    }
    IFACEMETHODIMP QueryContinueDrag(BOOL fEscapePressed, DWORD grfKeyState) override {
        if (fEscapePressed) return DRAGDROP_S_CANCEL;
        if ((grfKeyState & MK_LBUTTON) == 0) return DRAGDROP_S_DROP;
        return S_OK;
    }
    IFACEMETHODIMP GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }

private:
    std::atomic<ULONG> ref_{ 1 };
};

} // namespace

bool startOleFileDrag(const std::wstring& filePath) {
    if (filePath.empty()) return false;
    const HRESULT oleHr = OleInitialize(nullptr);
    if (FAILED(oleHr) && oleHr != RPC_E_CHANGED_MODE) {
        return false;
    }
    HRESULT hr = E_FAIL;
    {
        ComPtr<IDataObject> dataObj;
        dataObj.Attach(new FileDropDataObject(filePath));
        ComPtr<IDropSource> dropSrc;
        dropSrc.Attach(new FileDropSource());
        DWORD eff = DROPEFFECT_NONE;
        hr = DoDragDrop(dataObj.Get(), dropSrc.Get(), DROPEFFECT_COPY | DROPEFFECT_LINK, &eff);
    }
    if (SUCCEEDED(oleHr)) OleUninitialize();
    return (hr == DRAGDROP_S_DROP);
}

bool copyFileAndImageToClipboard(const std::wstring& filePath, bool& outIncludedBitmap, HWND ownerHwnd) {
    outIncludedBitmap = false;
    if (filePath.empty()) return false;

    HGLOBAL hDrop = createHDropGlobal(filePath);
    if (!hDrop) return false;
    HGLOBAL hDib = createDibFromImageFile(filePath);

    bool opened = false;
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (OpenClipboard(ownerHwnd)) {
            opened = true;
            break;
        }
        Sleep(10);
    }
    if (!opened) {
        GlobalFree(hDrop);
        if (hDib) GlobalFree(hDib);
        return false;
    }
    EmptyClipboard();
    bool anySet = false;
    if (SetClipboardData(CF_HDROP, hDrop) != nullptr) {
        anySet = true;
    } else {
        GlobalFree(hDrop);
    }
    if (hDib) {
        if (SetClipboardData(CF_DIB, hDib) != nullptr) {
            outIncludedBitmap = true;
            anySet = true;
        } else {
            GlobalFree(hDib);
        }
    }
    CloseClipboard();
    return anySet;
}

} // namespace stagedeck::visual
