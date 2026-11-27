#pragma once

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>

namespace stagedeck::animtest {

class Mp4VideoWriter {
public:
    Mp4VideoWriter() = default;
    ~Mp4VideoWriter() { finalize(); }
    Mp4VideoWriter(const Mp4VideoWriter&) = delete;
    Mp4VideoWriter& operator=(const Mp4VideoWriter&) = delete;

    bool open(const std::filesystem::path& outPath, uint32_t width, uint32_t height, uint32_t nominalFps, std::string& outErr) {
        finalize();
        if (width == 0 || height == 0 || (width % 2) != 0 || (height % 2) != 0) {
            outErr = "video dimensions must be positive even numbers";
            return false;
        }
        HRESULT hr = MFStartup(MF_VERSION);
        if (FAILED(hr)) {
            outErr = "MFStartup failed hr=" + hexHr(hr);
            return false;
        }
        mfStarted_ = true;

        Microsoft::WRL::ComPtr<IMFAttributes> attrs;
        MFCreateAttributes(&attrs, 1);
        if (attrs) attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);

        hr = MFCreateSinkWriterFromURL(outPath.c_str(), nullptr, attrs.Get(), &writer_);
        if (FAILED(hr)) {
            outErr = "MFCreateSinkWriterFromURL failed hr=" + hexHr(hr);
            finalize();
            return false;
        }

        Microsoft::WRL::ComPtr<IMFMediaType> outType;
        hr = MFCreateMediaType(&outType);
        if (SUCCEEDED(hr)) hr = outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (SUCCEEDED(hr)) hr = outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        if (SUCCEEDED(hr)) hr = outType->SetUINT32(MF_MT_AVG_BITRATE, 12000000);
        if (SUCCEEDED(hr)) hr = outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (SUCCEEDED(hr)) hr = MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, width, height);
        if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, std::max(1u, nominalFps), 1);
        if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (SUCCEEDED(hr)) hr = writer_->AddStream(outType.Get(), &streamIndex_);
        if (FAILED(hr)) {
            outErr = "AddStream(H264) failed hr=" + hexHr(hr);
            finalize();
            return false;
        }

        Microsoft::WRL::ComPtr<IMFMediaType> inType;
        hr = MFCreateMediaType(&inType);
        if (SUCCEEDED(hr)) hr = inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (SUCCEEDED(hr)) hr = inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        if (SUCCEEDED(hr)) hr = inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (SUCCEEDED(hr)) hr = MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, width, height);
        if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, std::max(1u, nominalFps), 1);
        if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (SUCCEEDED(hr)) hr = inType->SetUINT32(MF_MT_DEFAULT_STRIDE, width * 4);
        if (SUCCEEDED(hr)) hr = writer_->SetInputMediaType(streamIndex_, inType.Get(), nullptr);
        if (FAILED(hr)) {
            outErr = "SetInputMediaType(RGB32) failed hr=" + hexHr(hr);
            finalize();
            return false;
        }

        hr = writer_->BeginWriting();
        if (FAILED(hr)) {
            outErr = "BeginWriting failed hr=" + hexHr(hr);
            finalize();
            return false;
        }

        width_ = width;
        height_ = height;
        framesWritten_ = 0;
        open_ = true;
        return true;
    }

    // Composites premultiplied BGRA top-down overlay pixels onto solid dark background (#121418)
    // and writes bottom-up RGB32 sample at the exact frame timestamp.
    bool writePremultipliedFrame(const uint8_t* topDownBgra, uint32_t srcStrideBytes,
        double relTimeMs, double durationMs, std::string& outErr) {
        if (!open_ || !writer_ || !topDownBgra) {
            outErr = "writer not open";
            return false;
        }
        const DWORD dstStride = width_ * 4;
        const DWORD bufBytes = dstStride * height_;
        Microsoft::WRL::ComPtr<IMFMediaBuffer> buffer;
        HRESULT hr = MFCreateMemoryBuffer(bufBytes, &buffer);
        if (FAILED(hr)) {
            outErr = "MFCreateMemoryBuffer failed hr=" + hexHr(hr);
            return false;
        }

        BYTE* dst = nullptr;
        hr = buffer->Lock(&dst, nullptr, nullptr);
        if (FAILED(hr) || !dst) {
            outErr = "buffer Lock failed";
            return false;
        }

        // Solid dark backdrop #121418 (B=0x18, G=0x14, R=0x12). Only self-owned overlay & solid cards appear.
        constexpr uint32_t kBgB = 0x18;
        constexpr uint32_t kBgG = 0x14;
        constexpr uint32_t kBgR = 0x12;
        for (uint32_t y = 0; y < height_; ++y) {
            const uint8_t* srcRow = topDownBgra + static_cast<size_t>(y) * srcStrideBytes;
            uint8_t* dstRow = dst + static_cast<size_t>(height_ - 1 - y) * dstStride;
            for (uint32_t x = 0; x < width_; ++x) {
                const uint32_t b = srcRow[x * 4 + 0];
                const uint32_t g = srcRow[x * 4 + 1];
                const uint32_t r = srcRow[x * 4 + 2];
                const uint32_t a = srcRow[x * 4 + 3];
                const uint32_t invA = 255u - a;
                dstRow[x * 4 + 0] = static_cast<uint8_t>(std::min(255u, b + ((kBgB * invA + 127u) / 255u)));
                dstRow[x * 4 + 1] = static_cast<uint8_t>(std::min(255u, g + ((kBgG * invA + 127u) / 255u)));
                dstRow[x * 4 + 2] = static_cast<uint8_t>(std::min(255u, r + ((kBgR * invA + 127u) / 255u)));
                dstRow[x * 4 + 3] = 255;
            }
        }
        buffer->Unlock();
        buffer->SetCurrentLength(bufBytes);

        Microsoft::WRL::ComPtr<IMFSample> sample;
        hr = MFCreateSample(&sample);
        if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
        if (SUCCEEDED(hr)) hr = sample->SetSampleTime(static_cast<LONGLONG>(std::max(0.0, relTimeMs) * 10000.0));
        if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(static_cast<LONGLONG>(std::max(1.0, durationMs) * 10000.0));
        if (SUCCEEDED(hr)) hr = writer_->WriteSample(streamIndex_, sample.Get());
        if (FAILED(hr)) {
            outErr = "WriteSample failed hr=" + hexHr(hr);
            return false;
        }
        ++framesWritten_;
        return true;
    }

    bool finalize() {
        bool ok = true;
        if (open_ && writer_) {
            const HRESULT hr = writer_->Finalize();
            if (FAILED(hr)) ok = false;
        }
        open_ = false;
        writer_.Reset();
        if (mfStarted_) {
            MFShutdown();
            mfStarted_ = false;
        }
        return ok;
    }

    uint64_t framesWritten() const noexcept { return framesWritten_; }

private:
    static std::string hexHr(HRESULT hr) {
        char buf[32]{};
        snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
        return buf;
    }

    Microsoft::WRL::ComPtr<IMFSinkWriter> writer_;
    DWORD streamIndex_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint64_t framesWritten_ = 0;
    bool open_ = false;
    bool mfStarted_ = false;
};

} // namespace stagedeck::animtest
