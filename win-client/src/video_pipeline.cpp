#include "video_pipeline.hpp"

#include <strmif.h>
#include <codecapi.h>
#include <mferror.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mirror {

namespace {

// Microsoft H.264 Video Decoder MFT CLSID (built into Windows 10/11)
constexpr CLSID kClsidMSH264DecoderMFT = {
    0x62CE7E72, 0x4C71, 0x4D20, {0xB1, 0x5D, 0x45, 0x28, 0x31, 0xA8, 0x7D, 0x9D}
};

// CODECAPI_AVLowLatencyMode GUID (defined directly to avoid extra SDK lib dependencies)
constexpr GUID kCodecApiAvLowLatencyMode = {
    0x9C27891A, 0xED7A, 0x40E1, {0x88, 0xE8, 0xB2, 0x27, 0x27, 0xA0, 0x24, 0xEE}
};

} // namespace

VideoPipeline::~VideoPipeline() {
    Shutdown();
}

bool VideoPipeline::Initialize(HWND hwnd, uint32_t streamWidth, uint32_t streamHeight, uint32_t fps) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (initialized_) {
        // Re-initialize cleanly inside lock
        decoder_.Reset();
        dxgiManager_.Reset();
        swStagingTex_.Reset();
        swGpuTex_.Reset();
        vpEnum_.Reset();
        videoProcessor_.Reset();
        videoContext_.Reset();
        videoDevice_.Reset();
        swapChain_.Reset();
        context_.Reset();
        device_.Reset();
        initialized_ = false;
    }

    if (!mfStarted_) {
        if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
            return false;
        }
        mfStarted_ = true;
    }

    streamWidth_ = std::max(16u, streamWidth);
    streamHeight_ = std::max(16u, streamHeight);
    fps_ = std::max(1u, fps);
    codedWidth_ = streamWidth_;
    codedHeight_ = streamHeight_;
    displayWidth_ = streamWidth_;
    displayHeight_ = streamHeight_;
    defaultStride_ = static_cast<int32_t>(streamWidth_);
    waitingForKeyframe_ = true;
    hwAccel_ = false;
    mftProvidesSamples_ = false;
    vpInputW_ = vpInputH_ = vpOutputW_ = vpOutputH_ = 0;
    swTexW_ = swTexH_ = 0;

    RECT rc{};
    GetClientRect(hwnd, &rc);
    const uint32_t clientW = static_cast<uint32_t>(std::max<LONG>(64, rc.right - rc.left));
    const uint32_t clientH = static_cast<uint32_t>(std::max<LONG>(64, rc.bottom - rc.top));

    if (!CreateD3DAndSwapChain(hwnd, clientW, clientH)) {
        return false;
    }

    if (!CreateDecoder(streamWidth_, streamHeight_, fps_)) {
        return false;
    }

    initialized_ = true;
    return true;
}

void VideoPipeline::Shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (decoder_) {
        decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        decoder_.Reset();
    }
    dxgiManager_.Reset();
    swStagingTex_.Reset();
    swGpuTex_.Reset();
    vpEnum_.Reset();
    videoProcessor_.Reset();
    videoContext_.Reset();
    videoDevice_.Reset();
    swapChain_.Reset();
    context_.Reset();
    device_.Reset();

    if (mfStarted_) {
        MFShutdown();
        mfStarted_ = false;
    }

    initialized_ = false;
    hwAccel_ = false;
    waitingForKeyframe_ = true;
}

bool VideoPipeline::CreateD3DAndSwapChain(HWND hwnd, uint32_t width, uint32_t height) {
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0
    };

    const UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL chosenLevel = D3D_FEATURE_LEVEL_11_0;

    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        flags,
        levels,
        static_cast<UINT>(sizeof(levels) / sizeof(levels[0])),
        D3D11_SDK_VERSION,
        device_.ReleaseAndGetAddressOf(),
        &chosenLevel,
        context_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        // Retry without VIDEO_SUPPORT flag just in case
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels,
            static_cast<UINT>(sizeof(levels) / sizeof(levels[0])),
            D3D11_SDK_VERSION,
            device_.ReleaseAndGetAddressOf(),
            &chosenLevel,
            context_.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            return false;
        }
    }

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(device_.As(&mt)) && mt) {
        mt->SetMultithreadProtected(TRUE);
    }

    ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(device_.As(&dxgiDevice))) return false;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDevice->GetAdapter(adapter.ReleaseAndGetAddressOf()))) return false;
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(factory.ReleaseAndGetAddressOf())))) {
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = width;
    scDesc.Height = height;
    scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scDesc.Stereo = FALSE;
    scDesc.SampleDesc.Count = 1;
    scDesc.SampleDesc.Quality = 0;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 2;
    scDesc.Scaling = DXGI_SCALING_STRETCH;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    hr = factory->CreateSwapChainForHwnd(
        device_.Get(),
        hwnd,
        &scDesc,
        nullptr,
        nullptr,
        swapChain_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        // Fallback for older drivers
        scDesc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        hr = factory->CreateSwapChainForHwnd(
            device_.Get(),
            hwnd,
            &scDesc,
            nullptr,
            nullptr,
            swapChain_.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            return false;
        }
    }

    // Prevent DXGI from intercepting Alt+Enter (user may send Alt+Enter to remote PC)
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    swapWidth_ = width;
    swapHeight_ = height;

    if (FAILED(device_.As(&videoDevice_)) || FAILED(context_.As(&videoContext_))) {
        return false;
    }

    return true;
}

bool VideoPipeline::CreateDecoder(uint32_t width, uint32_t height, uint32_t fps) {
    HRESULT hr = CoCreateInstance(
        kClsidMSH264DecoderMFT,
        nullptr,
        CLSCTX_INPROC_SERVER,
        __uuidof(IMFTransform),
        reinterpret_cast<void**>(decoder_.ReleaseAndGetAddressOf()));
    if (FAILED(hr) || !decoder_) {
        return false;
    }

    ComPtr<IMFAttributes> mftAttrs;
    if (SUCCEEDED(decoder_->GetAttributes(mftAttrs.ReleaseAndGetAddressOf())) && mftAttrs) {
        // Enable ultra-low-latency 0-frame-reorder decoding
        mftAttrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        mftAttrs->SetUINT32(kCodecApiAvLowLatencyMode, TRUE);

        UINT32 d3d11Aware = 0;
        if (SUCCEEDED(mftAttrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d11Aware)) && d3d11Aware != 0) {
            if (SUCCEEDED(MFCreateDXGIDeviceManager(&dxgiResetToken_, dxgiManager_.ReleaseAndGetAddressOf())) &&
                dxgiManager_ &&
                SUCCEEDED(dxgiManager_->ResetDevice(device_.Get(), dxgiResetToken_))) {
                hr = decoder_->ProcessMessage(
                    MFT_MESSAGE_SET_D3D_MANAGER,
                    reinterpret_cast<ULONG_PTR>(dxgiManager_.Get()));
                if (SUCCEEDED(hr)) {
                    hwAccel_ = true;
                } else {
                    dxgiManager_.Reset();
                }
            }
        }
    }

    ComPtr<ICodecAPI> codecApi;
    if (SUCCEEDED(decoder_.As(&codecApi)) && codecApi) {
        VARIANT v{};
        v.vt = VT_BOOL;
        v.boolVal = VARIANT_TRUE;
        codecApi->SetValue(&kCodecApiAvLowLatencyMode, &v);
    }

    ComPtr<IMFMediaType> inType;
    if (FAILED(MFCreateMediaType(inType.ReleaseAndGetAddressOf()))) {
        return false;
    }
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, width, height);
    MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, fps, 1);
    inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

    hr = decoder_->SetInputType(0, inType.Get(), 0);
    if (FAILED(hr)) {
        return false;
    }

    if (!ConfigureDecoderOutputType()) {
        return false;
    }

    decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
}

bool VideoPipeline::ConfigureDecoderOutputType() {
    if (!decoder_) return false;

    for (DWORD idx = 0;; ++idx) {
        ComPtr<IMFMediaType> availType;
        HRESULT hr = decoder_->GetOutputAvailableType(0, idx, availType.ReleaseAndGetAddressOf());
        if (hr == MF_E_NO_MORE_TYPES || FAILED(hr)) {
            break;
        }
        GUID subtype{};
        if (SUCCEEDED(availType->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == MFVideoFormat_NV12) {
            hr = decoder_->SetOutputType(0, availType.Get(), 0);
            if (SUCCEEDED(hr)) {
                UINT32 cw = streamWidth_, ch = streamHeight_;
                MFGetAttributeSize(availType.Get(), MF_MT_FRAME_SIZE, &cw, &ch);
                codedWidth_ = std::max(16u, cw);
                codedHeight_ = std::max(16u, ch);

                MFVideoArea area{};
                UINT32 areaSize = 0;
                if (SUCCEEDED(availType->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                                                 reinterpret_cast<UINT8*>(&area),
                                                 sizeof(area),
                                                 &areaSize)) &&
                    areaSize == sizeof(area) && area.Area.cx > 0 && area.Area.cy > 0) {
                    displayWidth_ = static_cast<uint32_t>(area.Area.cx);
                    displayHeight_ = static_cast<uint32_t>(area.Area.cy);
                } else {
                    displayWidth_ = std::min(streamWidth_, codedWidth_);
                    displayHeight_ = std::min(streamHeight_, codedHeight_);
                }

                UINT32 strideU32 = 0;
                if (SUCCEEDED(availType->GetUINT32(MF_MT_DEFAULT_STRIDE, &strideU32)) && strideU32 != 0) {
                    defaultStride_ = static_cast<int32_t>(strideU32);
                } else {
                    defaultStride_ = static_cast<int32_t>(codedWidth_);
                }

                MFT_OUTPUT_STREAM_INFO streamInfo{};
                if (SUCCEEDED(decoder_->GetOutputStreamInfo(0, &streamInfo))) {
                    mftProvidesSamples_ =
                        (streamInfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
                }
                return true;
            }
        }
    }
    return false;
}

void VideoPipeline::Resize(uint32_t clientWidth, uint32_t clientHeight) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || !swapChain_ || clientWidth == 0 || clientHeight == 0) {
        return;
    }
    if (clientWidth == swapWidth_ && clientHeight == swapHeight_) {
        return;
    }

    context_->Flush();
    HRESULT hr = swapChain_->ResizeBuffers(0, clientWidth, clientHeight, DXGI_FORMAT_UNKNOWN, 0);
    if (SUCCEEDED(hr)) {
        swapWidth_ = clientWidth;
        swapHeight_ = clientHeight;
    }
}

void VideoPipeline::SetFillScreen(bool fill) {
    std::lock_guard<std::mutex> lock(mutex_);
    fillScreen_ = fill;
}

bool VideoPipeline::IsFillScreen() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return fillScreen_;
}

void VideoPipeline::ClearBlack() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || !swapChain_ || !device_ || !context_) {
        return;
    }
    ComPtr<ID3D11Texture2D> backBuffer;
    if (FAILED(swapChain_->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                     reinterpret_cast<void**>(backBuffer.ReleaseAndGetAddressOf())))) {
        return;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    if (SUCCEEDED(device_->CreateRenderTargetView(backBuffer.Get(), nullptr, rtv.ReleaseAndGetAddressOf()))) {
        const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        context_->ClearRenderTargetView(rtv.Get(), black);
        swapChain_->Present(0, 0);
    }
}

bool VideoPipeline::DecodeAndPresent(const uint8_t* annexBData, size_t size, uint64_t timestampUs, bool isKeyframe) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || !decoder_ || !annexBData || size == 0) {
        return true;
    }

    if (waitingForKeyframe_) {
        if (!isKeyframe) {
            return true;
        }
        waitingForKeyframe_ = false;
    }

    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(sample.ReleaseAndGetAddressOf()))) {
        return false;
    }

    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(size), buffer.ReleaseAndGetAddressOf()))) {
        return false;
    }

    BYTE* dst = nullptr;
    if (FAILED(buffer->Lock(&dst, nullptr, nullptr)) || !dst) {
        return false;
    }
    std::memcpy(dst, annexBData, size);
    buffer->Unlock();
    buffer->SetCurrentLength(static_cast<DWORD>(size));

    sample->AddBuffer(buffer.Get());
    sample->SetSampleTime(static_cast<LONGLONG>(timestampUs * 10ULL));
    sample->SetSampleDuration(static_cast<LONGLONG>(10'000'000ULL / std::max(1u, fps_)));
    if (isKeyframe) {
        sample->SetUINT32(MFSampleExtension_CleanPoint, 1);
    }

    HRESULT hr = decoder_->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        DrainAndRender();
        hr = decoder_->ProcessInput(0, sample.Get(), 0);
    }
    if (FAILED(hr)) {
        waitingForKeyframe_ = true;
        return false;
    }

    return DrainAndRender();
}

bool VideoPipeline::DrainAndRender() {
    for (int iter = 0; iter < 8; ++iter) {
        MFT_OUTPUT_DATA_BUFFER outBuf{};
        outBuf.dwStreamID = 0;

        ComPtr<IMFSample> allocatedSample;
        if (!mftProvidesSamples_) {
            MFT_OUTPUT_STREAM_INFO info{};
            if (FAILED(decoder_->GetOutputStreamInfo(0, &info))) {
                return false;
            }
            const DWORD bufSize = std::max<DWORD>(info.cbSize, codedWidth_ * codedHeight_ * 3 / 2);
            if (FAILED(MFCreateSample(allocatedSample.ReleaseAndGetAddressOf()))) {
                return false;
            }
            ComPtr<IMFMediaBuffer> outMediaBuf;
            if (FAILED(MFCreateMemoryBuffer(bufSize, outMediaBuf.ReleaseAndGetAddressOf()))) {
                return false;
            }
            allocatedSample->AddBuffer(outMediaBuf.Get());
            outBuf.pSample = allocatedSample.Get();
        }

        DWORD status = 0;
        HRESULT hr = decoder_->ProcessOutput(0, 1, &outBuf, &status);

        if (outBuf.pEvents) {
            outBuf.pEvents->Release();
            outBuf.pEvents = nullptr;
        }

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            return true;
        }

        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (mftProvidesSamples_ && outBuf.pSample) {
                outBuf.pSample->Release();
                outBuf.pSample = nullptr;
            }
            if (!ConfigureDecoderOutputType()) {
                return false;
            }
            continue;
        }

        if (FAILED(hr)) {
            if (mftProvidesSamples_ && outBuf.pSample) {
                outBuf.pSample->Release();
            }
            waitingForKeyframe_ = true;
            return false;
        }

        IMFSample* outSample = outBuf.pSample;
        if (outSample) {
            ComPtr<IMFMediaBuffer> buf;
            if (SUCCEEDED(outSample->GetBufferByIndex(0, buf.ReleaseAndGetAddressOf())) && buf) {
                ComPtr<IMFDXGIBuffer> dxgiBuf;
                if (SUCCEEDED(buf.As(&dxgiBuf)) && dxgiBuf) {
                    ComPtr<ID3D11Texture2D> gpuTex;
                    UINT subresource = 0;
                    if (SUCCEEDED(dxgiBuf->GetResource(__uuidof(ID3D11Texture2D),
                                                       reinterpret_cast<void**>(gpuTex.ReleaseAndGetAddressOf()))) &&
                        SUCCEEDED(dxgiBuf->GetSubresourceIndex(&subresource)) && gpuTex) {
                        RenderNv12Texture(gpuTex.Get(), subresource);
                    }
                } else {
                    // Software decode fallback: upload NV12 plane into D3D11 texture
                    const uint32_t uploadW = std::max(16u, codedWidth_);
                    const uint32_t uploadH = std::max(16u, codedHeight_);
                    if (EnsureSoftwareUploadTextures(uploadW, uploadH)) {
                        BYTE* srcPtr = nullptr;
                        LONG srcPitch = std::abs(defaultStride_);
                        ComPtr<IMF2DBuffer> buf2d;
                        bool locked2d = false;

                        if (SUCCEEDED(buf.As(&buf2d)) && buf2d && SUCCEEDED(buf2d->Lock2D(&srcPtr, &srcPitch))) {
                            locked2d = true;
                        } else if (SUCCEEDED(buf->Lock(&srcPtr, nullptr, nullptr))) {
                            srcPitch = (srcPitch > 0) ? srcPitch : static_cast<LONG>(uploadW);
                        }

                        if (srcPtr) {
                            D3D11_MAPPED_SUBRESOURCE mapped{};
                            if (SUCCEEDED(context_->Map(swStagingTex_.Get(), 0, D3D11_MAP_WRITE, 0, &mapped))) {
                                const size_t pitch = static_cast<size_t>(std::abs(srcPitch));
                                const uint32_t copyW = std::min<uint32_t>(uploadW, static_cast<uint32_t>(pitch));
                                auto* dstBase = static_cast<uint8_t*>(mapped.pData);
                                const uint8_t* ySrc = srcPtr;
                                // Copy Y plane
                                for (uint32_t row = 0; row < uploadH; ++row) {
                                    std::memcpy(dstBase + static_cast<size_t>(row) * mapped.RowPitch,
                                                ySrc + static_cast<size_t>(row) * pitch, copyW);
                                }
                                // Copy interleaved UV plane (height / 2)
                                const uint8_t* uvSrc = srcPtr + pitch * uploadH;
                                uint8_t* uvDst = dstBase + static_cast<size_t>(mapped.RowPitch) * uploadH;
                                for (uint32_t row = 0; row < uploadH / 2; ++row) {
                                    std::memcpy(uvDst + static_cast<size_t>(row) * mapped.RowPitch,
                                                uvSrc + static_cast<size_t>(row) * pitch, copyW);
                                }
                                context_->Unmap(swStagingTex_.Get(), 0);
                                context_->CopyResource(swGpuTex_.Get(), swStagingTex_.Get());
                                RenderNv12Texture(swGpuTex_.Get(), 0);
                            }
                            if (locked2d) {
                                buf2d->Unlock2D();
                            } else {
                                buf->Unlock();
                            }
                        }
                    }
                }
            }

            if (mftProvidesSamples_) {
                outSample->Release();
            }
        }
    }
    return true;
}

bool VideoPipeline::EnsureSoftwareUploadTextures(uint32_t width, uint32_t height) {
    // NV12 requires even width and height
    width = (width + 1u) & ~1u;
    height = (height + 1u) & ~1u;
    if (swGpuTex_ && swStagingTex_ && swTexW_ == width && swTexH_ == height) {
        return true;
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = 0;

    if (FAILED(device_->CreateTexture2D(&desc, nullptr, swGpuTex_.ReleaseAndGetAddressOf()))) {
        return false;
    }

    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, swStagingTex_.ReleaseAndGetAddressOf()))) {
        swGpuTex_.Reset();
        return false;
    }

    swTexW_ = width;
    swTexH_ = height;
    return true;
}

bool VideoPipeline::EnsureVideoProcessor(uint32_t inputW, uint32_t inputH, uint32_t outputW, uint32_t outputH) {
    if (vpEnum_ && videoProcessor_ &&
        vpInputW_ == inputW && vpInputH_ == inputH &&
        vpOutputW_ == outputW && vpOutputH_ == outputH) {
        return true;
    }

    vpEnum_.Reset();
    videoProcessor_.Reset();

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc{};
    contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    contentDesc.InputFrameRate.Numerator = fps_;
    contentDesc.InputFrameRate.Denominator = 1;
    contentDesc.InputWidth = inputW;
    contentDesc.InputHeight = inputH;
    contentDesc.OutputFrameRate.Numerator = fps_;
    contentDesc.OutputFrameRate.Denominator = 1;
    contentDesc.OutputWidth = outputW;
    contentDesc.OutputHeight = outputH;
    contentDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    if (FAILED(videoDevice_->CreateVideoProcessorEnumerator(&contentDesc, vpEnum_.ReleaseAndGetAddressOf()))) {
        return false;
    }
    if (FAILED(videoDevice_->CreateVideoProcessor(vpEnum_.Get(), 0, videoProcessor_.ReleaseAndGetAddressOf()))) {
        vpEnum_.Reset();
        return false;
    }

    // Configure crisp BT.709 color space for HD desktop video and pure black letterbox background
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs{};
    inCs.YCbCr_Matrix = (displayHeight_ >= 720) ? 1 : 0; // 1 = BT.709, 0 = BT.601
    inCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    videoContext_->VideoProcessorSetStreamColorSpace(videoProcessor_.Get(), 0, &inCs);

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs{};
    outCs.RGB_Range = 0; // Full-range RGB (0..255) for desktop display
    videoContext_->VideoProcessorSetOutputColorSpace(videoProcessor_.Get(), &outCs);

    D3D11_VIDEO_COLOR bgColor{};
    bgColor.RGBA = {0.0f, 0.0f, 0.0f, 1.0f};
    videoContext_->VideoProcessorSetOutputBackgroundColor(videoProcessor_.Get(), FALSE, &bgColor);

    // Disable automatic post-processing filters that add blur/latency to desktop text
    videoContext_->VideoProcessorSetStreamAutoProcessingMode(videoProcessor_.Get(), 0, FALSE);

    vpInputW_ = inputW;
    vpInputH_ = inputH;
    vpOutputW_ = outputW;
    vpOutputH_ = outputH;
    return true;
}

void VideoPipeline::ComputeLayoutRects(uint32_t srcW, uint32_t srcH, uint32_t dstW, uint32_t dstH,
                                       RECT& outSrcRect, RECT& outDstRect) const {
    const double srcAspect = static_cast<double>(srcW) / static_cast<double>(std::max(1u, srcH));
    const double dstAspect = static_cast<double>(dstW) / static_cast<double>(std::max(1u, dstH));

    if (fillScreen_) {
        // Aspect-fill by center-cropping source rect so dstRect always stays inside swapchain bounds.
        outDstRect = {0, 0, static_cast<LONG>(dstW), static_cast<LONG>(dstH)};
        if (srcAspect > dstAspect) {
            const double cropW = static_cast<double>(srcH) * dstAspect;
            const LONG left = static_cast<LONG>(std::lround((static_cast<double>(srcW) - cropW) * 0.5));
            const LONG w = std::max<LONG>(2, static_cast<LONG>(std::lround(cropW)));
            outSrcRect = {std::max<LONG>(0, left), 0, std::min<LONG>(static_cast<LONG>(srcW), left + w), static_cast<LONG>(srcH)};
        } else {
            const double cropH = static_cast<double>(srcW) / dstAspect;
            const LONG top = static_cast<LONG>(std::lround((static_cast<double>(srcH) - cropH) * 0.5));
            const LONG h = std::max<LONG>(2, static_cast<LONG>(std::lround(cropH)));
            outSrcRect = {0, std::max<LONG>(0, top), static_cast<LONG>(srcW), std::min<LONG>(static_cast<LONG>(srcH), top + h)};
        }
    } else {
        // Aspect-fit (letterbox / pillarbox)
        outSrcRect = {0, 0, static_cast<LONG>(srcW), static_cast<LONG>(srcH)};
        if (srcAspect > dstAspect) {
            const LONG scaledH = std::max<LONG>(1, static_cast<LONG>(std::lround(static_cast<double>(dstW) / srcAspect)));
            const LONG top = (static_cast<LONG>(dstH) - scaledH) / 2;
            outDstRect = {0, top, static_cast<LONG>(dstW), top + scaledH};
        } else {
            const LONG scaledW = std::max<LONG>(1, static_cast<LONG>(std::lround(static_cast<double>(dstH) * srcAspect)));
            const LONG left = (static_cast<LONG>(dstW) - scaledW) / 2;
            outDstRect = {left, 0, left + scaledW, static_cast<LONG>(dstH)};
        }
    }
}

bool VideoPipeline::RenderNv12Texture(ID3D11Texture2D* nv12Texture, UINT arraySlice) {
    if (!nv12Texture || !swapChain_ || !videoDevice_ || !videoContext_ || swapWidth_ == 0 || swapHeight_ == 0) {
        return false;
    }

    D3D11_TEXTURE2D_DESC srcDesc{};
    nv12Texture->GetDesc(&srcDesc);

    if (!EnsureVideoProcessor(srcDesc.Width, srcDesc.Height, swapWidth_, swapHeight_)) {
        return false;
    }

    ComPtr<ID3D11Texture2D> backBuffer;
    if (FAILED(swapChain_->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                     reinterpret_cast<void**>(backBuffer.ReleaseAndGetAddressOf())))) {
        return false;
    }

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivDesc{};
    ivDesc.FourCC = 0;
    ivDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ivDesc.Texture2D.MipSlice = 0;
    ivDesc.Texture2D.ArraySlice = arraySlice;

    ComPtr<ID3D11VideoProcessorInputView> inputView;
    if (FAILED(videoDevice_->CreateVideoProcessorInputView(
            nv12Texture, vpEnum_.Get(), &ivDesc, inputView.ReleaseAndGetAddressOf()))) {
        return false;
    }

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovDesc{};
    ovDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ovDesc.Texture2D.MipSlice = 0;

    ComPtr<ID3D11VideoProcessorOutputView> outputView;
    if (FAILED(videoDevice_->CreateVideoProcessorOutputView(
            backBuffer.Get(), vpEnum_.Get(), &ovDesc, outputView.ReleaseAndGetAddressOf()))) {
        return false;
    }

    const uint32_t visW = std::min(displayWidth_, srcDesc.Width);
    const uint32_t visH = std::min(displayHeight_, srcDesc.Height);

    RECT srcRect{};
    RECT dstRect{};
    ComputeLayoutRects(visW, visH, swapWidth_, swapHeight_, srcRect, dstRect);

    RECT targetRect = {0, 0, static_cast<LONG>(swapWidth_), static_cast<LONG>(swapHeight_)};
    videoContext_->VideoProcessorSetStreamSourceRect(videoProcessor_.Get(), 0, TRUE, &srcRect);
    videoContext_->VideoProcessorSetStreamDestRect(videoProcessor_.Get(), 0, TRUE, &dstRect);
    videoContext_->VideoProcessorSetOutputTargetRect(videoProcessor_.Get(), TRUE, &targetRect);

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = inputView.Get();

    if (FAILED(videoContext_->VideoProcessorBlt(videoProcessor_.Get(), outputView.Get(), 0, 1, &stream))) {
        return false;
    }

    // Immediate present (zero VSync wait) for lowest possible glass-to-glass latency
    swapChain_->Present(0, 0);
    return true;
}

bool VideoPipeline::MapClientPointToNormalized(int clientX, int clientY, uint16_t& normX, uint16_t& normY) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || swapWidth_ == 0 || swapHeight_ == 0 || displayWidth_ == 0 || displayHeight_ == 0) {
        return false;
    }

    const double viewW = static_cast<double>(swapWidth_);
    const double viewH = static_cast<double>(swapHeight_);
    const double viewAspect = viewW / viewH;
    const double videoAspect = static_cast<double>(displayWidth_) / static_cast<double>(displayHeight_);

    double rx = 0.0, ry = 0.0, rw = viewW, rh = viewH;
    if (fillScreen_) {
        if (videoAspect > viewAspect) {
            rw = viewH * videoAspect;
            rx = (viewW - rw) * 0.5;
        } else {
            rh = viewW / videoAspect;
            ry = (viewH - rh) * 0.5;
        }
    } else {
        if (videoAspect > viewAspect) {
            rh = viewW / videoAspect;
            ry = (viewH - rh) * 0.5;
        } else {
            rw = viewH * videoAspect;
            rx = (viewW - rw) * 0.5;
        }
    }

    const double nx = std::clamp((static_cast<double>(clientX) - rx) / std::max(1.0, rw), 0.0, 1.0);
    const double ny = std::clamp((static_cast<double>(clientY) - ry) / std::max(1.0, rh), 0.0, 1.0);
    normX = static_cast<uint16_t>(std::lround(nx * 65535.0));
    normY = static_cast<uint16_t>(std::lround(ny * 65535.0));
    return true;
}

} // namespace mirror
