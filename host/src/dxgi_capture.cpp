#include "dxgi_capture.hpp"

#include <d3d10.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace mirror {

namespace {

std::string WideToUtf8(const wchar_t* wstr) {
    if (!wstr || !*wstr) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), len, nullptr, nullptr);
    return out;
}

BOOL CALLBACK CollectMonitorRectsProc(HMONITOR, HDC, LPRECT lprcMonitor, LPARAM dwData) {
    if (lprcMonitor && dwData) {
        auto* list = reinterpret_cast<std::vector<RECT>*>(dwData);
        list->push_back(*lprcMonitor);
    }
    return TRUE;
}

void DrawCursorToDc(HDC memDc, const RECT& monitorRect, uint32_t nativeW, uint32_t nativeH,
                    uint32_t outW, uint32_t outH) {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) {
        return;
    }

    int curX = ci.ptScreenPos.x - monitorRect.left;
    int curY = ci.ptScreenPos.y - monitorRect.top;
    if (curX < -64 || curY < -64 || curX > static_cast<int>(nativeW) + 64 || curY > static_cast<int>(nativeH) + 64) {
        return;
    }

    ICONINFO ii{};
    if (GetIconInfo(ci.hCursor, &ii)) {
        curX -= static_cast<int>(ii.xHotspot);
        curY -= static_cast<int>(ii.yHotspot);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
    }

    int drawX = curX;
    int drawY = curY;
    int drawW = 0;
    int drawH = 0;
    if (nativeW > 0 && nativeH > 0 && (outW != nativeW || outH != nativeH)) {
        drawX = static_cast<int>((static_cast<int64_t>(curX) * outW) / nativeW);
        drawY = static_cast<int>((static_cast<int64_t>(curY) * outH) / nativeH);
        drawW = std::max(8, static_cast<int>((32ULL * outW) / nativeW));
        drawH = std::max(8, static_cast<int>((32ULL * outH) / nativeH));
    }

    DrawIconEx(memDc, drawX, drawY, ci.hCursor, drawW, drawH, 0, nullptr, DI_NORMAL);
}

} // namespace

DxgiCapture::~DxgiCapture() {
    ReleaseDuplication();
    ReleaseGdi();
}

void DxgiCapture::ReleaseDuplication() {
    duplication_.Reset();
}

void DxgiCapture::ReleaseGdi() {
    if (gdiMemDc_) {
        if (gdiOldObj_) {
            SelectObject(gdiMemDc_, gdiOldObj_);
            gdiOldObj_ = nullptr;
        }
        DeleteDC(gdiMemDc_);
        gdiMemDc_ = nullptr;
    }
    if (gdiDib_) {
        DeleteObject(gdiDib_);
        gdiDib_ = nullptr;
    }
    gdiBits_ = nullptr;
}

bool DxgiCapture::Initialize(uint32_t outputIndex, uint32_t targetWidth, uint32_t targetHeight) {
    ReleaseDuplication();
    ReleaseGdi();
    useGdiFallback_ = false;
    hasFirstFrame_ = false;

    outputIndex_ = outputIndex;
    requestedWidth_ = targetWidth & ~1u;
    requestedHeight_ = targetHeight & ~1u;

    if (InitializeDxgi()) {
        return true;
    }

    std::fprintf(stderr, "[CAPTURE] DXGI Desktop Duplication unavailable; trying GDI screen capture fallback...\n");
    return InitializeGdi();
}

bool DxgiCapture::InitializeDxgi() {
    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                    reinterpret_cast<void**>(factory.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
        std::fprintf(stderr, "[DXGI] CreateDXGIFactory1 failed: 0x%08lX\n", static_cast<unsigned long>(hr));
        return false;
    }

    uint32_t globalOutputIdx = 0;
    bool found = false;

    for (UINT a = 0; !found; ++a) {
        ComPtr<IDXGIAdapter1> candidateAdapter;
        if (factory->EnumAdapters1(a, candidateAdapter.ReleaseAndGetAddressOf()) == DXGI_ERROR_NOT_FOUND) {
            break;
        }

        DXGI_ADAPTER_DESC1 desc{};
        candidateAdapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
            continue;
        }

        for (UINT o = 0; ; ++o) {
            ComPtr<IDXGIOutput> output;
            if (candidateAdapter->EnumOutputs(o, output.ReleaseAndGetAddressOf()) == DXGI_ERROR_NOT_FOUND) {
                break;
            }

            if (globalOutputIdx == outputIndex_) {
                hr = output.As(&output1_);
                if (FAILED(hr)) {
                    std::fprintf(stderr, "[DXGI] Failed to query IDXGIOutput1: 0x%08lX\n",
                                 static_cast<unsigned long>(hr));
                    return false;
                }
                DXGI_OUTPUT_DESC outDesc{};
                if (SUCCEEDED(output->GetDesc(&outDesc))) {
                    monitorRect_ = outDesc.DesktopCoordinates;
                }
                adapter_ = candidateAdapter;
                adapterName_ = WideToUtf8(desc.Description);
                found = true;
                break;
            }
            ++globalOutputIdx;
        }
    }

    if (!found) {
        std::fprintf(stderr, "[DXGI] Monitor index %u not found (detected %u hardware outputs).\n",
                     outputIndex_, globalOutputIdx);
        return false;
    }

    const D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0
    };
    D3D_FEATURE_LEVEL achievedLevel = D3D_FEATURE_LEVEL_11_0;

    UINT createFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    hr = D3D11CreateDevice(
        adapter_.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        createFlags,
        featureLevels,
        static_cast<UINT>(sizeof(featureLevels) / sizeof(featureLevels[0])),
        D3D11_SDK_VERSION,
        device_.ReleaseAndGetAddressOf(),
        &achievedLevel,
        context_.ReleaseAndGetAddressOf());

    if (FAILED(hr)) {
        createFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        hr = D3D11CreateDevice(
            adapter_.Get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            createFlags,
            featureLevels,
            static_cast<UINT>(sizeof(featureLevels) / sizeof(featureLevels[0])),
            D3D11_SDK_VERSION,
            device_.ReleaseAndGetAddressOf(),
            &achievedLevel,
            context_.ReleaseAndGetAddressOf());
    }

    if (FAILED(hr)) {
        std::fprintf(stderr, "[DXGI] D3D11CreateDevice failed: 0x%08lX\n", static_cast<unsigned long>(hr));
        return false;
    }

    isHardwareDevice_ = true;

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(device_.As(&mt))) {
        mt->SetMultithreadProtected(TRUE);
    }

    return CreateDuplicationAndTexture();
}

bool DxgiCapture::InitializeGdi() {
    ReleaseGdi();
    adapter_.Reset();
    output1_.Reset();
    duplication_.Reset();
    gpuTexture_.Reset();
    device_.Reset();
    context_.Reset();

    std::vector<RECT> monitors;
    EnumDisplayMonitors(nullptr, nullptr, CollectMonitorRectsProc, reinterpret_cast<LPARAM>(&monitors));

    if (outputIndex_ < monitors.size()) {
        monitorRect_ = monitors[outputIndex_];
    } else if (!monitors.empty()) {
        monitorRect_ = monitors[0];
    } else {
        int sw = GetSystemMetrics(SM_CXSCREEN);
        int sh = GetSystemMetrics(SM_CYSCREEN);
        if (sw < 320 || sh < 240) {
            sw = 1280;
            sh = 720;
        }
        monitorRect_ = RECT{0, 0, sw, sh};
    }

    nativeWidth_ = static_cast<uint32_t>(std::max<LONG>(320, monitorRect_.right - monitorRect_.left)) & ~1u;
    nativeHeight_ = static_cast<uint32_t>(std::max<LONG>(240, monitorRect_.bottom - monitorRect_.top)) & ~1u;

    outWidth_ = (requestedWidth_ >= 320 && requestedHeight_ >= 240) ? requestedWidth_ : nativeWidth_;
    outHeight_ = (requestedWidth_ >= 320 && requestedHeight_ >= 240) ? requestedHeight_ : nativeHeight_;

    // Create a D3D11 device (prefer Hardware, fall back to WARP software device)
    const D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0
    };
    D3D_FEATURE_LEVEL achieved = D3D_FEATURE_LEVEL_11_0;

    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        featureLevels, static_cast<UINT>(sizeof(featureLevels) / sizeof(featureLevels[0])),
        D3D11_SDK_VERSION, device_.ReleaseAndGetAddressOf(), &achieved, context_.ReleaseAndGetAddressOf());
    isHardwareDevice_ = SUCCEEDED(hr);

    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            featureLevels, static_cast<UINT>(sizeof(featureLevels) / sizeof(featureLevels[0])),
            D3D11_SDK_VERSION, device_.ReleaseAndGetAddressOf(), &achieved, context_.ReleaseAndGetAddressOf());
        isHardwareDevice_ = SUCCEEDED(hr);
    }

    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            featureLevels, static_cast<UINT>(sizeof(featureLevels) / sizeof(featureLevels[0])),
            D3D11_SDK_VERSION, device_.ReleaseAndGetAddressOf(), &achieved, context_.ReleaseAndGetAddressOf());
        isHardwareDevice_ = false;
    }

    if (FAILED(hr) || !device_ || !context_) {
        std::fprintf(stderr, "[GDI] Failed to create D3D11 device (Hardware & WARP): 0x%08lX\n",
                     static_cast<unsigned long>(hr));
        return false;
    }

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(device_.As(&mt))) {
        mt->SetMultithreadProtected(TRUE);
    }

    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width = outWidth_;
    texDesc.Height = outHeight_;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_DEFAULT;
    texDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    hr = device_->CreateTexture2D(&texDesc, nullptr, gpuTexture_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        std::fprintf(stderr, "[GDI] CreateTexture2D (%ux%u) failed: 0x%08lX\n",
                     outWidth_, outHeight_, static_cast<unsigned long>(hr));
        return false;
    }

    HDC screenDc = GetDC(nullptr);
    gdiMemDc_ = CreateCompatibleDC(screenDc);
    if (screenDc) {
        ReleaseDC(nullptr, screenDc);
    }
    if (!gdiMemDc_) {
        std::fprintf(stderr, "[GDI] CreateCompatibleDC failed.\n");
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(outWidth_);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(outHeight_); // Top-down BGRA32
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    gdiDib_ = CreateDIBSection(gdiMemDc_, &bmi, DIB_RGB_COLORS, &gdiBits_, nullptr, 0);
    if (!gdiDib_ || !gdiBits_) {
        std::fprintf(stderr, "[GDI] CreateDIBSection (%ux%u) failed.\n", outWidth_, outHeight_);
        ReleaseGdi();
        return false;
    }

    gdiOldObj_ = SelectObject(gdiMemDc_, gdiDib_);
    SetStretchBltMode(gdiMemDc_, HALFTONE);
    SetBrushOrgEx(gdiMemDc_, 0, 0, nullptr);

    useGdiFallback_ = true;
    adapterName_ = isHardwareDevice_ ? "GDI Screen Capture (D3D11 HW)" : "GDI Screen Capture (WARP)";

    std::printf("[CAPTURE] GDI Fallback active (%ux%u -> %ux%u, %s)\n",
                nativeWidth_, nativeHeight_, outWidth_, outHeight_, adapterName_.c_str());
    return true;
}

bool DxgiCapture::InitializeVideoProcessor() {
    vpOutView_.Reset();
    videoProcessor_.Reset();
    vpEnum_.Reset();
    videoContext_.Reset();
    videoDevice_.Reset();

    if (FAILED(device_.As(&videoDevice_)) || FAILED(context_.As(&videoContext_))) {
        std::fprintf(stderr, "[DXGI] D3D11 Video Processor unavailable; falling back to native resolution.\n");
        return false;
    }

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC vpDesc{};
    vpDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    vpDesc.InputWidth = nativeWidth_;
    vpDesc.InputHeight = nativeHeight_;
    vpDesc.OutputWidth = outWidth_;
    vpDesc.OutputHeight = outHeight_;
    vpDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    HRESULT hr = videoDevice_->CreateVideoProcessorEnumerator(&vpDesc, vpEnum_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        std::fprintf(stderr, "[DXGI] CreateVideoProcessorEnumerator failed: 0x%08lX\n", static_cast<unsigned long>(hr));
        return false;
    }

    hr = videoDevice_->CreateVideoProcessor(vpEnum_.Get(), 0, videoProcessor_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        std::fprintf(stderr, "[DXGI] CreateVideoProcessor failed: 0x%08lX\n", static_cast<unsigned long>(hr));
        return false;
    }

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outViewDesc{};
    outViewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    outViewDesc.Texture2D.MipSlice = 0;

    hr = videoDevice_->CreateVideoProcessorOutputView(
        gpuTexture_.Get(), vpEnum_.Get(), &outViewDesc, vpOutView_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        std::fprintf(stderr, "[DXGI] CreateVideoProcessorOutputView failed: 0x%08lX\n", static_cast<unsigned long>(hr));
        return false;
    }

    // Configure crisp scaling rectangles
    RECT srcRect{0, 0, static_cast<LONG>(nativeWidth_), static_cast<LONG>(nativeHeight_)};
    RECT dstRect{0, 0, static_cast<LONG>(outWidth_), static_cast<LONG>(outHeight_)};
    videoContext_->VideoProcessorSetStreamSourceRect(videoProcessor_.Get(), 0, TRUE, &srcRect);
    videoContext_->VideoProcessorSetStreamDestRect(videoProcessor_.Get(), 0, TRUE, &dstRect);
    videoContext_->VideoProcessorSetOutputTargetRect(videoProcessor_.Get(), TRUE, &dstRect);

    return true;
}

bool DxgiCapture::CreateDuplicationAndTexture() {
    ReleaseDuplication();

    HRESULT hr = output1_->DuplicateOutput(device_.Get(), duplication_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        static HRESULT lastLoggedHr = S_OK;
        if (hr != lastLoggedHr) {
            std::fprintf(stderr, "[DXGI] DuplicateOutput failed: 0x%08lX (screensaver/lock/UAC active — waiting to recover)\n",
                         static_cast<unsigned long>(hr));
            lastLoggedHr = hr;
        }
        return false;
    }

    DXGI_OUTDUPL_DESC duplDesc{};
    duplication_->GetDesc(&duplDesc);

    DXGI_OUTPUT_DESC outDesc{};
    if (SUCCEEDED(output1_->GetDesc(&outDesc))) {
        monitorRect_ = outDesc.DesktopCoordinates;
    }

    nativeWidth_ = duplDesc.ModeDesc.Width & ~1u;
    nativeHeight_ = duplDesc.ModeDesc.Height & ~1u;

    uint32_t desiredW = (requestedWidth_ >= 320 && requestedHeight_ >= 240) ? requestedWidth_ : nativeWidth_;
    uint32_t desiredH = (requestedWidth_ >= 320 && requestedHeight_ >= 240) ? requestedHeight_ : nativeHeight_;
    bool needScale = (desiredW != nativeWidth_) || (desiredH != nativeHeight_);

    if (!gpuTexture_ || desiredW != outWidth_ || desiredH != outHeight_) {
        outWidth_ = desiredW;
        outHeight_ = desiredH;

        D3D11_TEXTURE2D_DESC texDesc{};
        texDesc.Width = outWidth_;
        texDesc.Height = outHeight_;
        texDesc.MipLevels = 1;
        texDesc.ArraySize = 1;
        texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        texDesc.SampleDesc.Count = 1;
        texDesc.SampleDesc.Quality = 0;
        texDesc.Usage = D3D11_USAGE_DEFAULT; // Strictly GPU VRAM resident
        texDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        texDesc.CPUAccessFlags = 0;          // Zero CPU access -> true GPU-only path
        texDesc.MiscFlags = 0;

        hr = device_->CreateTexture2D(&texDesc, nullptr, gpuTexture_.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            std::fprintf(stderr, "[DXGI] CreateTexture2D (%ux%u) failed: 0x%08lX\n",
                         outWidth_, outHeight_, static_cast<unsigned long>(hr));
            return false;
        }
    }

    useGpuScaler_ = false;
    if (needScale) {
        if (InitializeVideoProcessor()) {
            useGpuScaler_ = true;
            std::printf("[DXGI] Duplication active on '%s' (%ux%u -> GPU Zero-Copy Scale %ux%u)\n",
                        adapterName_.c_str(), nativeWidth_, nativeHeight_, outWidth_, outHeight_);
            return true;
        } else {
            // Fallback to native dimensions if video processor init fails
            outWidth_ = nativeWidth_;
            outHeight_ = nativeHeight_;
        }
    }

    std::printf("[DXGI] Duplication active on '%s' (%ux%u, BGRA8 GPU-resident)\n",
                adapterName_.c_str(), outWidth_, outHeight_);
    return true;
}

bool DxgiCapture::ReinitializeDuplication() {
    if (useGdiFallback_) {
        return true;
    }
    hasFirstFrame_ = false;
    return CreateDuplicationAndTexture();
}

CaptureResult DxgiCapture::AcquireFrame(uint32_t timeoutMs) {
    if (useGdiFallback_) {
        if (!gdiMemDc_ || !gdiBits_ || !gpuTexture_ || !context_) {
            return CaptureResult::Error;
        }

        HDC screenDc = GetDC(nullptr);
        if (screenDc) {
            if (outWidth_ == nativeWidth_ && outHeight_ == nativeHeight_) {
                BitBlt(gdiMemDc_, 0, 0, static_cast<int>(outWidth_), static_cast<int>(outHeight_),
                       screenDc, monitorRect_.left, monitorRect_.top, SRCCOPY | CAPTUREBLT);
            } else {
                StretchBlt(gdiMemDc_, 0, 0, static_cast<int>(outWidth_), static_cast<int>(outHeight_),
                           screenDc, monitorRect_.left, monitorRect_.top,
                           static_cast<int>(nativeWidth_), static_cast<int>(nativeHeight_),
                           SRCCOPY | CAPTUREBLT);
            }
            ReleaseDC(nullptr, screenDc);
            DrawCursorToDc(gdiMemDc_, monitorRect_, nativeWidth_, nativeHeight_, outWidth_, outHeight_);
        }

        context_->UpdateSubresource(gpuTexture_.Get(), 0, nullptr, gdiBits_, outWidth_ * 4u, 0);
        hasFirstFrame_ = true;
        return CaptureResult::FrameAcquired;
    }

    if (!duplication_) {
        return CaptureResult::AccessLost;
    }

    DXGI_OUTDUPL_FRAME_INFO frameInfo{};
    ComPtr<IDXGIResource> desktopResource;
    HRESULT hr = duplication_->AcquireNextFrame(timeoutMs, &frameInfo, desktopResource.ReleaseAndGetAddressOf());

    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        return CaptureResult::Timeout;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        ReleaseDuplication();
        return CaptureResult::AccessLost;
    }
    if (FAILED(hr)) {
        std::fprintf(stderr, "[DXGI] AcquireNextFrame error: 0x%08lX\n", static_cast<unsigned long>(hr));
        return CaptureResult::Error;
    }

    bool updatedImage = (frameInfo.LastPresentTime.QuadPart != 0) || !hasFirstFrame_;
    if (updatedImage) {
        ComPtr<ID3D11Texture2D> desktopTex;
        hr = desktopResource.As(&desktopTex);
        if (SUCCEEDED(hr) && desktopTex) {
            if (useGpuScaler_ && videoDevice_ && videoContext_ && videoProcessor_ && vpOutView_) {
                D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inViewDesc{};
                inViewDesc.FourCC = 0;
                inViewDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                inViewDesc.Texture2D.MipSlice = 0;

                ComPtr<ID3D11VideoProcessorInputView> inView;
                if (SUCCEEDED(videoDevice_->CreateVideoProcessorInputView(
                        desktopTex.Get(), vpEnum_.Get(), &inViewDesc, inView.ReleaseAndGetAddressOf()))) {
                    D3D11_VIDEO_PROCESSOR_STREAM stream{};
                    stream.Enable = TRUE;
                    stream.pInputSurface = inView.Get();
                    videoContext_->VideoProcessorBlt(videoProcessor_.Get(), vpOutView_.Get(), 0, 1, &stream);
                    hasFirstFrame_ = true;
                }
            } else {
                D3D11_TEXTURE2D_DESC srcDesc{};
                desktopTex->GetDesc(&srcDesc);

                if (srcDesc.Width == outWidth_ && srcDesc.Height == outHeight_) {
                    context_->CopyResource(gpuTexture_.Get(), desktopTex.Get());
                } else {
                    D3D11_BOX srcBox{};
                    srcBox.left = 0;
                    srcBox.top = 0;
                    srcBox.front = 0;
                    srcBox.right = outWidth_;
                    srcBox.bottom = outHeight_;
                    srcBox.back = 1;
                    context_->CopySubresourceRegion(gpuTexture_.Get(), 0, 0, 0, 0,
                                                    desktopTex.Get(), 0, &srcBox);
                }
                hasFirstFrame_ = true;
            }
        }
    }

    duplication_->ReleaseFrame();
    return updatedImage ? CaptureResult::FrameAcquired : CaptureResult::Timeout;
}

} // namespace mirror
