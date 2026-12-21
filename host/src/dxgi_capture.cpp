#include "dxgi_capture.hpp"

#include <d3d10.h>
#include <cstdio>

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

} // namespace

DxgiCapture::~DxgiCapture() {
    ReleaseDuplication();
}

void DxgiCapture::ReleaseDuplication() {
    duplication_.Reset();
}

bool DxgiCapture::Initialize(uint32_t outputIndex, uint32_t targetWidth, uint32_t targetHeight) {
    outputIndex_ = outputIndex;
    requestedWidth_ = targetWidth & ~1u;
    requestedHeight_ = targetHeight & ~1u;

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
        std::fprintf(stderr, "[DXGI] Monitor index %u not found (detected %u outputs).\n",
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

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(device_.As(&mt))) {
        mt->SetMultithreadProtected(TRUE);
    }

    return CreateDuplicationAndTexture();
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
    hasFirstFrame_ = false;
    return CreateDuplicationAndTexture();
}

CaptureResult DxgiCapture::AcquireFrame(uint32_t timeoutMs) {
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
