#include "dxgi_capture.hpp"

#include <d3d10.h>
#include <cstdio>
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

} // namespace

DxgiCapture::~DxgiCapture() {
    ReleaseDuplication();
}

void DxgiCapture::ReleaseDuplication() {
    duplication_.Reset();
}

bool DxgiCapture::Initialize(uint32_t outputIndex) {
    outputIndex_ = outputIndex;

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                    reinterpret_cast<void**>(factory.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
        std::fprintf(stderr, "[DXGI] CreateDXGIFactory1 failed: 0x%08lX\n", static_cast<unsigned long>(hr));
        return false;
    }

    // Walk adapters and outputs to locate the requested monitor index.
    // Prefer the adapter actually driving the output so DXGI and NVENC share the same GPU.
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
        // Retry without VIDEO_SUPPORT flag just in case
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

    // NVENC strongly recommends enabling multithread protection on the shared D3D11 device.
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(device_.As(&mt))) {
        mt->SetMultithreadProtected(TRUE);
    }

    return CreateDuplicationAndTexture();
}

bool DxgiCapture::CreateDuplicationAndTexture() {
    ReleaseDuplication();

    HRESULT hr = output1_->DuplicateOutput(device_.Get(), duplication_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        std::fprintf(stderr, "[DXGI] DuplicateOutput failed: 0x%08lX\n", static_cast<unsigned long>(hr));
        return false;
    }

    DXGI_OUTDUPL_DESC duplDesc{};
    duplication_->GetDesc(&duplDesc);

    // H.264 4:2:0 requires even dimensions.
    uint32_t newWidth = duplDesc.ModeDesc.Width & ~1u;
    uint32_t newHeight = duplDesc.ModeDesc.Height & ~1u;

    if (!gpuTexture_ || newWidth != width_ || newHeight != height_) {
        width_ = newWidth;
        height_ = newHeight;

        D3D11_TEXTURE2D_DESC texDesc{};
        texDesc.Width = width_;
        texDesc.Height = height_;
        texDesc.MipLevels = 1;
        texDesc.ArraySize = 1;
        texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        texDesc.SampleDesc.Count = 1;
        texDesc.SampleDesc.Quality = 0;
        texDesc.Usage = D3D11_USAGE_DEFAULT;       // Strictly GPU VRAM resident
        texDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        texDesc.CPUAccessFlags = 0;                // Zero CPU access -> true GPU-only path
        texDesc.MiscFlags = 0;

        hr = device_->CreateTexture2D(&texDesc, nullptr, gpuTexture_.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            std::fprintf(stderr, "[DXGI] CreateTexture2D (%ux%u) failed: 0x%08lX\n",
                         width_, height_, static_cast<unsigned long>(hr));
            return false;
        }
    }

    std::printf("[DXGI] Duplication active on '%s' (%ux%u, BGRA8 GPU-resident)\n",
                adapterName_.c_str(), width_, height_);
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
            D3D11_TEXTURE2D_DESC srcDesc{};
            desktopTex->GetDesc(&srcDesc);

            if (srcDesc.Width == width_ && srcDesc.Height == height_) {
                // Pure GPU-to-GPU VRAM copy (~0.03ms), zero CPU involvement.
                context_->CopyResource(gpuTexture_.Get(), desktopTex.Get());
            } else {
                D3D11_BOX srcBox{};
                srcBox.left = 0;
                srcBox.top = 0;
                srcBox.front = 0;
                srcBox.right = width_;
                srcBox.bottom = height_;
                srcBox.back = 1;
                context_->CopySubresourceRegion(gpuTexture_.Get(), 0, 0, 0, 0,
                                                desktopTex.Get(), 0, &srcBox);
            }
            hasFirstFrame_ = true;
        }
    }

    duplication_->ReleaseFrame();
    return updatedImage ? CaptureResult::FrameAcquired : CaptureResult::Timeout;
}

} // namespace mirror
