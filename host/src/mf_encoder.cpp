#include "mf_encoder.hpp"

#include <mferror.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace mirror {

namespace {

// Microsoft built-in H.264 Software Encoder MFT (Windows 7/8/10/11 & Server)
constexpr CLSID kClsidMSH264EncoderMFT = {
    0x6CA50344, 0x051A, 0x4DED, {0x97, 0x79, 0xA4, 0x33, 0x05, 0x16, 0x5E, 0x35}
};

std::string WideToUtf8(const wchar_t* wstr) {
    if (!wstr || !*wstr) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), len, nullptr, nullptr);
    return out;
}

inline uint8_t ClampU8(int v, int lo, int hi) {
    if (v < lo) return static_cast<uint8_t>(lo);
    if (v > hi) return static_cast<uint8_t>(hi);
    return static_cast<uint8_t>(v);
}

// Fast BT.709 studio-range CPU conversion: BGRA8 -> tightly packed NV12 (width x height, even dims).
void ConvertBgraToNv12Cpu(const uint8_t* srcBgra, size_t srcPitch, uint32_t width, uint32_t height,
                          uint8_t* dstNv12) {
    uint8_t* dstY = dstNv12;
    uint8_t* dstUV = dstNv12 + static_cast<size_t>(width) * height;

    for (uint32_t y = 0; y < height; y += 2) {
        const uint8_t* row0 = srcBgra + static_cast<size_t>(y) * srcPitch;
        const uint8_t* row1 = srcBgra + static_cast<size_t>(y + 1) * srcPitch;
        uint8_t* yOut0 = dstY + static_cast<size_t>(y) * width;
        uint8_t* yOut1 = dstY + static_cast<size_t>(y + 1) * width;
        uint8_t* uvOut = dstUV + static_cast<size_t>(y / 2) * width;

        for (uint32_t x = 0; x < width; x += 2) {
            const uint8_t* p00 = row0 + static_cast<size_t>(x) * 4;
            const uint8_t* p01 = p00 + 4;
            const uint8_t* p10 = row1 + static_cast<size_t>(x) * 4;
            const uint8_t* p11 = p10 + 4;

            const int b00 = p00[0], g00 = p00[1], r00 = p00[2];
            const int b01 = p01[0], g01 = p01[1], r01 = p01[2];
            const int b10 = p10[0], g10 = p10[1], r10 = p10[2];
            const int b11 = p11[0], g11 = p11[1], r11 = p11[2];

            // BT.709 limited range Y in [16, 235]
            yOut0[x]     = ClampU8(((47 * r00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16, 16, 235);
            yOut0[x + 1] = ClampU8(((47 * r01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16, 16, 235);
            yOut1[x]     = ClampU8(((47 * r10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16, 16, 235);
            yOut1[x + 1] = ClampU8(((47 * r11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16, 16, 235);

            // 2x2 average for 4:2:0 chroma (BT.709 U/V in [16, 240])
            const int rAvg = (r00 + r01 + r10 + r11 + 2) >> 2;
            const int gAvg = (g00 + g01 + g10 + g11 + 2) >> 2;
            const int bAvg = (b00 + b01 + b10 + b11 + 2) >> 2;

            uvOut[x]     = ClampU8(((-26 * rAvg - 87 * gAvg + 112 * bAvg + 128) >> 8) + 128, 16, 240);
            uvOut[x + 1] = ClampU8(((112 * rAvg - 102 * gAvg - 10 * bAvg + 128) >> 8) + 128, 16, 240);
        }
    }
}

struct NalSpan {
    const uint8_t* data = nullptr;
    size_t size = 0;
    uint8_t type = 0;
};

std::vector<NalSpan> ParseAnnexBNals(const uint8_t* buf, size_t size) {
    std::vector<NalSpan> nals;
    if (!buf || size < 4) return nals;

    size_t i = 0;
    size_t curStart = size;
    while (i < size) {
        size_t scLen = 0;
        if (i + 3 < size && buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1) {
            scLen = 4;
        } else if (i + 2 < size && buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            scLen = 3;
        }

        if (scLen > 0) {
            if (curStart < i) {
                nals.push_back(NalSpan{buf + curStart, i - curStart, static_cast<uint8_t>(buf[curStart] & 0x1Fu)});
            }
            i += scLen;
            curStart = i;
        } else {
            ++i;
        }
    }

    if (curStart < size) {
        nals.push_back(NalSpan{buf + curStart, size - curStart, static_cast<uint8_t>(buf[curStart] & 0x1Fu)});
    }
    return nals;
}

void StoreAnnexBUnit(std::vector<uint8_t>& dst, const uint8_t* nalBody, size_t bodySize) {
    dst.resize(4 + bodySize);
    dst[0] = 0;
    dst[1] = 0;
    dst[2] = 0;
    dst[3] = 1;
    std::memcpy(dst.data() + 4, nalBody, bodySize);
}

} // namespace

struct MfEncoder::AsyncState {
    std::mutex mutex;
    std::condition_variable cv;
    ComPtr<IMFMediaEventGenerator> eventGen;
    int needInputCount = 0;
    int haveOutputCount = 0;
    bool streamError = false;
    bool stopping = false;
};

class MfEncoder::AsyncCallback final : public IMFAsyncCallback {
public:
    explicit AsyncCallback(std::shared_ptr<AsyncState> state) : state_(std::move(state)) {}

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        LONG next = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (next == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(next);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAsyncCallback)) {
            *ppv = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE GetParameters(DWORD* pdwFlags, DWORD* pdwQueue) override {
        if (pdwFlags) *pdwFlags = 0;
        if (pdwQueue) *pdwQueue = MFASYNC_CALLBACK_QUEUE_MULTITHREADED;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Invoke(IMFAsyncResult* pAsyncResult) override {
        auto state = state_;
        if (!state) return S_OK;

        ComPtr<IMFMediaEventGenerator> gen;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->stopping || !state->eventGen) {
                return S_OK;
            }
            gen = state->eventGen;
        }

        ComPtr<IMFMediaEvent> ev;
        HRESULT hr = gen->EndGetEvent(pAsyncResult, ev.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !ev) {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (!state->stopping) {
                state->streamError = true;
                state->cv.notify_all();
            }
            return S_OK;
        }

        MediaEventType met = MEUnknown;
        ev->GetType(&met);

        bool rearm = false;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (!state->stopping) {
                if (met == METransformNeedInput) {
                    ++state->needInputCount;
                } else if (met == METransformHaveOutput) {
                    ++state->haveOutputCount;
                } else if (met == MEError) {
                    state->streamError = true;
                }
                rearm = !state->streamError && static_cast<bool>(state->eventGen);
                state->cv.notify_all();
            }
        }

        if (rearm) {
            gen->BeginGetEvent(this, nullptr);
        }
        return S_OK;
    }

private:
    ~AsyncCallback() = default;

    std::atomic<LONG> refCount_{1};
    std::shared_ptr<AsyncState> state_;
};

MfEncoder::MfEncoder(MfEncoderMode mode, bool isHardwareDevice)
    : mode_(mode), isHardwareDevice_(isHardwareDevice) {}

MfEncoder::~MfEncoder() {
    Shutdown();
}

bool MfEncoder::Initialize(ID3D11Device* d3dDevice, ID3D11DeviceContext* d3dContext,
                           ID3D11Texture2D* gpuInputTexture, const EncoderConfig& cfg) {
    Shutdown();

    if (!d3dDevice || !d3dContext || !gpuInputTexture) {
        std::fprintf(stderr, "[MF] Invalid D3D11 device/context/texture.\n");
        return false;
    }

    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
        std::fprintf(stderr, "[MF] MFStartup failed.\n");
        return false;
    }
    mfStarted_ = true;

    device_ = d3dDevice;
    context_ = d3dContext;
    gpuInputTexture_ = gpuInputTexture;
    cfg_ = cfg;
    cfg_.width &= ~1u;
    cfg_.height &= ~1u;
    if (cfg_.width < 64 || cfg_.height < 64) {
        Shutdown();
        return false;
    }
    if (cfg_.fps == 0) cfg_.fps = 60;
    if (cfg_.gopLength == 0) cfg_.gopLength = cfg_.fps * 2;

    cachedSps_.clear();
    cachedPps_.clear();
    frameCount_ = 0;

    if (!InitializeColorConverter()) {
        std::fprintf(stderr, "[MF] Failed to initialize BGRA->NV12 color converter.\n");
        Shutdown();
        return false;
    }

    if (!CreateAndConfigureMft()) {
        Shutdown();
        return false;
    }

    initialized_ = true;
    std::printf("[MF] Initialized %s (%ux%u @ %ufps, %.1f Mbps, %s input, %s color)\n",
                name_.c_str(), cfg_.width, cfg_.height, cfg_.fps,
                static_cast<double>(cfg_.bitrateBps) / 1e6,
                useD3D11Input_ ? "D3D11 Zero-Copy" : "NV12 Buffer",
                useGpuColorConv_ ? "GPU VideoProcessor" : "CPU BT.709");
    return true;
}

bool MfEncoder::Reinitialize(ID3D11Device* d3dDevice, ID3D11DeviceContext* d3dContext,
                             ID3D11Texture2D* gpuInputTexture, const EncoderConfig& cfg) {
    return Initialize(d3dDevice, d3dContext, gpuInputTexture, cfg);
}

bool MfEncoder::InitializeColorConverter() {
    useGpuColorConv_ = false;

    // 1. Try GPU D3D11 VideoProcessor BGRA8 -> NV12 conversion (zero CPU color conversion overhead).
    if (isHardwareDevice_ &&
        SUCCEEDED(device_->QueryInterface(__uuidof(ID3D11VideoDevice),
                                          reinterpret_cast<void**>(videoDevice_.ReleaseAndGetAddressOf()))) &&
        SUCCEEDED(context_->QueryInterface(__uuidof(ID3D11VideoContext),
                                           reinterpret_cast<void**>(videoContext_.ReleaseAndGetAddressOf())))) {
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputFrameRate = {cfg_.fps, 1};
        desc.InputWidth = cfg_.width;
        desc.InputHeight = cfg_.height;
        desc.OutputFrameRate = {cfg_.fps, 1};
        desc.OutputWidth = cfg_.width;
        desc.OutputHeight = cfg_.height;
        desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        HRESULT hr = videoDevice_->CreateVideoProcessorEnumerator(&desc, vpEnum_.ReleaseAndGetAddressOf());
        if (SUCCEEDED(hr) && vpEnum_) {
            UINT inSupport = 0, outSupport = 0;
            bool fmtOk = SUCCEEDED(vpEnum_->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &inSupport)) &&
                         (inSupport & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) &&
                         SUCCEEDED(vpEnum_->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &outSupport)) &&
                         (outSupport & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT);

            if (fmtOk && SUCCEEDED(videoDevice_->CreateVideoProcessor(vpEnum_.Get(), 0,
                                                                      videoProcessor_.ReleaseAndGetAddressOf()))) {
                D3D11_TEXTURE2D_DESC nv12Desc{};
                nv12Desc.Width = cfg_.width;
                nv12Desc.Height = cfg_.height;
                nv12Desc.MipLevels = 1;
                nv12Desc.ArraySize = 1;
                nv12Desc.Format = DXGI_FORMAT_NV12;
                nv12Desc.SampleDesc.Count = 1;
                nv12Desc.Usage = D3D11_USAGE_DEFAULT;
                nv12Desc.BindFlags = D3D11_BIND_RENDER_TARGET;

                if (SUCCEEDED(device_->CreateTexture2D(&nv12Desc, nullptr, nv12GpuTex_.ReleaseAndGetAddressOf()))) {
                    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivDesc{};
                    ivDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                    ivDesc.Texture2D.MipSlice = 0;

                    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovDesc{};
                    ovDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                    ovDesc.Texture2D.MipSlice = 0;

                    if (SUCCEEDED(videoDevice_->CreateVideoProcessorInputView(
                            gpuInputTexture_, vpEnum_.Get(), &ivDesc, vpInView_.ReleaseAndGetAddressOf())) &&
                        SUCCEEDED(videoDevice_->CreateVideoProcessorOutputView(
                            nv12GpuTex_.Get(), vpEnum_.Get(), &ovDesc, vpOutView_.ReleaseAndGetAddressOf()))) {
                        // Configure full-range RGB input -> BT.709 limited-range NV12 output
                        D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs{};
                        inCs.RGB_Range = 0; // Full range [0..255]
                        videoContext_->VideoProcessorSetStreamColorSpace(videoProcessor_.Get(), 0, &inCs);

                        D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs{};
                        outCs.YCbCr_Matrix = 1; // BT.709
                        outCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
                        videoContext_->VideoProcessorSetOutputColorSpace(videoProcessor_.Get(), &outCs);
                        videoContext_->VideoProcessorSetStreamAutoProcessingMode(videoProcessor_.Get(), 0, FALSE);

                        RECT fullRect{0, 0, static_cast<LONG>(cfg_.width), static_cast<LONG>(cfg_.height)};
                        videoContext_->VideoProcessorSetStreamSourceRect(videoProcessor_.Get(), 0, TRUE, &fullRect);
                        videoContext_->VideoProcessorSetStreamDestRect(videoProcessor_.Get(), 0, TRUE, &fullRect);
                        videoContext_->VideoProcessorSetOutputTargetRect(videoProcessor_.Get(), TRUE, &fullRect);

                        // Also create NV12 staging texture for CPU-memory MFTs + ring pool for D3D11 HW MFTs
                        D3D11_TEXTURE2D_DESC stgDesc = nv12Desc;
                        stgDesc.Usage = D3D11_USAGE_STAGING;
                        stgDesc.BindFlags = 0;
                        stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        if (SUCCEEDED(device_->CreateTexture2D(&stgDesc, nullptr, nv12StagingTex_.ReleaseAndGetAddressOf()))) {
                            bool poolOk = true;
                            D3D11_TEXTURE2D_DESC poolDesc = nv12Desc;
                            poolDesc.BindFlags = 0;
                            for (size_t i = 0; i < kNv12PoolSize; ++i) {
                                if (FAILED(device_->CreateTexture2D(&poolDesc, nullptr,
                                                                    nv12Pool_[i].ReleaseAndGetAddressOf()))) {
                                    poolOk = false;
                                    break;
                                }
                            }
                            if (!poolOk) {
                                for (auto& tex : nv12Pool_) tex.Reset();
                            }
                            useGpuColorConv_ = true;
                            return true;
                        }
                    }
                }
            }
        }
    }

    // Release partial GPU converter objects if GPU path wasn't fully supported
    vpOutView_.Reset();
    vpInView_.Reset();
    videoProcessor_.Reset();
    vpEnum_.Reset();
    videoContext_.Reset();
    videoDevice_.Reset();
    nv12GpuTex_.Reset();
    nv12StagingTex_.Reset();
    for (auto& tex : nv12Pool_) tex.Reset();

    // 2. Guaranteed fallback: BGRA staging readback + fast CPU BT.709 BGRA -> NV12 conversion
    D3D11_TEXTURE2D_DESC bgraDesc{};
    bgraDesc.Width = cfg_.width;
    bgraDesc.Height = cfg_.height;
    bgraDesc.MipLevels = 1;
    bgraDesc.ArraySize = 1;
    bgraDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bgraDesc.SampleDesc.Count = 1;
    bgraDesc.Usage = D3D11_USAGE_STAGING;
    bgraDesc.BindFlags = 0;
    bgraDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    HRESULT hr = device_->CreateTexture2D(&bgraDesc, nullptr, bgraStagingTex_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        std::fprintf(stderr, "[MF] CreateTexture2D(BGRA staging) failed: 0x%08lX\n", static_cast<unsigned long>(hr));
        return false;
    }

    return true;
}

bool MfEncoder::CreateAndConfigureMft() {
    if (mode_ == MfEncoderMode::Hardware) {
        MFT_REGISTER_TYPE_INFO outInfo{};
        outInfo.guidMajorType = MFMediaType_Video;
        outInfo.guidSubtype = MFVideoFormat_H264;

        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        HRESULT hr = MFTEnumEx(
            MFT_CATEGORY_VIDEO_ENCODER,
            MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
            nullptr,
            &outInfo,
            &activates,
            &count);
        if (FAILED(hr) || count == 0 || !activates) {
            std::printf("[MF] No hardware H.264 encoder MFT found (count=%u).\n", count);
            if (activates) CoTaskMemFree(activates);
            return false;
        }

        bool found = false;
        for (UINT32 i = 0; i < count; ++i) {
            if (!activates[i]) continue;

            std::string friendly = "Hardware H.264 MFT";
            WCHAR* wname = nullptr;
            UINT32 nameLen = 0;
            if (SUCCEEDED(activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &wname, &nameLen)) && wname) {
                friendly = WideToUtf8(wname);
                CoTaskMemFree(wname);
            }

            ComPtr<IMFTransform> candidate;
            hr = activates[i]->ActivateObject(__uuidof(IMFTransform),
                                              reinterpret_cast<void**>(candidate.ReleaseAndGetAddressOf()));
            if (FAILED(hr) || !candidate) {
                continue;
            }

            std::printf("[MF] Trying hardware encoder MFT: %s\n", friendly.c_str());
            if (ConfigureTransform(candidate, "Media Foundation HW (" + friendly + ")", true)) {
                activeHardwareActivate_ = ComPtr<IMFActivate>(activates[i]);
                activates[i]->AddRef();
                found = true;
                break;
            }

            candidate.Reset();
            activates[i]->ShutdownObject();
        }

        for (UINT32 i = 0; i < count; ++i) {
            if (activates[i]) activates[i]->Release();
        }
        CoTaskMemFree(activates);
        return found;
    }

    // Software mode: Microsoft built-in H.264 Video Encoder MFT
    ComPtr<IMFTransform> swMft;
    HRESULT hr = CoCreateInstance(
        kClsidMSH264EncoderMFT,
        nullptr,
        CLSCTX_INPROC_SERVER,
        __uuidof(IMFTransform),
        reinterpret_cast<void**>(swMft.ReleaseAndGetAddressOf()));
    if (FAILED(hr) || !swMft) {
        std::fprintf(stderr, "[MF] CoCreateInstance(CLSID_CMSH264EncoderMFT) failed: 0x%08lX\n",
                     static_cast<unsigned long>(hr));
        return false;
    }

    return ConfigureTransform(swMft, "Media Foundation Software H.264", false);
}

void MfEncoder::CleanupCandidateTransform() {
    if (asyncState_) {
        std::lock_guard<std::mutex> lock(asyncState_->mutex);
        asyncState_->stopping = true;
        asyncState_->eventGen.Reset();
        asyncState_->cv.notify_all();
    }
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        mft_.Reset();
    }
    asyncCallback_.Reset();
    asyncState_.reset();
    codecApi_.Reset();
    dxgiManager_.Reset();
    isAsync_ = false;
    useD3D11Input_ = false;
}

bool MfEncoder::ConfigureTransform(ComPtr<IMFTransform> candidate, const std::string& friendlyName, bool allowD3D11) {
    CleanupCandidateTransform();
    mft_ = candidate;

    ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(mft_->GetAttributes(attrs.ReleaseAndGetAddressOf())) && attrs) {
        UINT32 asyncFlag = 0;
        if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &asyncFlag)) && asyncFlag != 0) {
            if (FAILED(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE))) {
                std::fprintf(stderr, "[MF] Failed to unlock async MFT '%s'.\n", friendlyName.c_str());
                CleanupCandidateTransform();
                return false;
            }
            isAsync_ = true;
        }

        UINT32 d3d11Aware = 0;
        if (allowD3D11 && isHardwareDevice_ && useGpuColorConv_ && nv12Pool_[0] &&
            SUCCEEDED(attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d11Aware)) && d3d11Aware != 0) {
            if (SUCCEEDED(MFCreateDXGIDeviceManager(&dxgiResetToken_, dxgiManager_.ReleaseAndGetAddressOf())) &&
                dxgiManager_ &&
                SUCCEEDED(dxgiManager_->ResetDevice(device_, dxgiResetToken_))) {
                HRESULT hrD3d = mft_->ProcessMessage(
                    MFT_MESSAGE_SET_D3D_MANAGER,
                    reinterpret_cast<ULONG_PTR>(dxgiManager_.Get()));
                if (SUCCEEDED(hrD3d)) {
                    useD3D11Input_ = true;
                } else {
                    dxgiManager_.Reset();
                }
            }
        }
    }

    mft_.As(&codecApi_);
    ApplyCodecApiSettings();

    // 1. Configure Output Media Type (H.264 Annex-B) — must be set BEFORE Input Type on MF encoders.
    const UINT32 profiles[] = {eAVEncH264VProfile_Main, eAVEncH264VProfile_Base, 0u};
    bool outTypeSet = false;
    for (UINT32 profile : profiles) {
        ComPtr<IMFMediaType> outType;
        if (FAILED(MFCreateMediaType(outType.ReleaseAndGetAddressOf()))) {
            break;
        }
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        outType->SetUINT32(MF_MT_AVG_BITRATE, cfg_.bitrateBps);
        outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, cfg_.width, cfg_.height);
        MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, cfg_.fps, 1);
        MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (profile != 0u) {
            outType->SetUINT32(MF_MT_MPEG2_PROFILE, profile);
        }

        if (SUCCEEDED(mft_->SetOutputType(0, outType.Get(), 0))) {
            outTypeSet = true;
            break;
        }
    }

    if (!outTypeSet) {
        std::fprintf(stderr, "[MF] SetOutputType(H.264 %ux%u) failed on '%s'.\n",
                     cfg_.width, cfg_.height, friendlyName.c_str());
        CleanupCandidateTransform();
        return false;
    }

    // 2. Configure Input Media Type (NV12)
    auto trySetInput = [&](bool includeColorMeta) -> bool {
        ComPtr<IMFMediaType> inType;
        if (FAILED(MFCreateMediaType(inType.ReleaseAndGetAddressOf()))) {
            return false;
        }
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, cfg_.width, cfg_.height);
        MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, cfg_.fps, 1);
        MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        inType->SetUINT32(MF_MT_DEFAULT_STRIDE, cfg_.width);
        if (includeColorMeta) {
            inType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
            inType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        }
        return SUCCEEDED(mft_->SetInputType(0, inType.Get(), 0));
    };

    if (!trySetInput(true) && !trySetInput(false)) {
        std::fprintf(stderr, "[MF] SetInputType(NV12 %ux%u) failed on '%s'.\n",
                     cfg_.width, cfg_.height, friendlyName.c_str());
        CleanupCandidateTransform();
        return false;
    }

    // Re-apply ICodecAPI after media types (some hardware MFTs apply settings only after SetInputType)
    ApplyCodecApiSettings();

    if (!RefreshOutputStreamInfo()) {
        CleanupCandidateTransform();
        return false;
    }

    ExtractSeqHeaderFromOutputType();

    // 3. Attach event generator if this is an Async MFT (Intel QuickSync / AMD AMF)
    if (isAsync_) {
        ComPtr<IMFMediaEventGenerator> gen;
        if (FAILED(mft_.As(&gen)) || !gen) {
            std::fprintf(stderr, "[MF] Async MFT '%s' missing IMFMediaEventGenerator.\n", friendlyName.c_str());
            CleanupCandidateTransform();
            return false;
        }
        asyncState_ = std::make_shared<AsyncState>();
        asyncState_->eventGen = gen;
        asyncCallback_ = ComPtr<AsyncCallback>(new AsyncCallback(asyncState_));
        if (FAILED(gen->BeginGetEvent(asyncCallback_.Get(), nullptr))) {
            CleanupCandidateTransform();
            return false;
        }
    }

    // 4. Start streaming
    HRESULT hr = mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (FAILED(hr)) {
        std::fprintf(stderr, "[MF] MFT_MESSAGE_NOTIFY_BEGIN_STREAMING failed (0x%08lX) on '%s'.\n",
                     static_cast<unsigned long>(hr), friendlyName.c_str());
        CleanupCandidateTransform();
        return false;
    }
    hr = mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (FAILED(hr)) {
        std::fprintf(stderr, "[MF] MFT_MESSAGE_NOTIFY_START_OF_STREAM failed (0x%08lX) on '%s'.\n",
                     static_cast<unsigned long>(hr), friendlyName.c_str());
        CleanupCandidateTransform();
        return false;
    }

    name_ = friendlyName;
    return true;
}

void MfEncoder::ApplyCodecApiSettings() {
    if (!codecApi_) return;

    auto setU32 = [&](const GUID& guid, UINT32 val) {
        VARIANT v{};
        v.vt = VT_UI4;
        v.ulVal = val;
        codecApi_->SetValue(&guid, &v);
    };
    auto setBool = [&](const GUID& guid, bool val) {
        VARIANT v{};
        v.vt = VT_BOOL;
        v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
        codecApi_->SetValue(&guid, &v);
    };

    setU32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
    setU32(CODECAPI_AVEncCommonMeanBitRate, cfg_.bitrateBps);
    setU32(CODECAPI_AVEncCommonMaxBitRate, cfg_.bitrateBps);
    setBool(CODECAPI_AVEncCommonLowLatency, true);
    setBool(CODECAPI_AVLowLatencyMode, true);
    setU32(CODECAPI_AVEncMPVDefaultBPictureCount, 0); // Zero B-frames (IPPP) for minimum latency
    setU32(CODECAPI_AVEncMPVGOPSize, cfg_.gopLength);
    // Favor encoding speed so real-time 30-60fps works smoothly even on office CPUs
    setU32(CODECAPI_AVEncCommonQualityVsSpeed, (mode_ == MfEncoderMode::Hardware) ? 30u : 0u);
}

bool MfEncoder::RefreshOutputStreamInfo() {
    if (!mft_) return false;
    MFT_OUTPUT_STREAM_INFO info{};
    if (FAILED(mft_->GetOutputStreamInfo(0, &info))) {
        return false;
    }
    mftProvidesSamples_ =
        (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    outputBufferSize_ = std::max<DWORD>(info.cbSize, std::max<DWORD>(cfg_.width * cfg_.height, 1024u * 1024u));
    return true;
}

void MfEncoder::ExtractSeqHeaderFromOutputType() {
    if (!mft_) return;
    ComPtr<IMFMediaType> curType;
    if (FAILED(mft_->GetOutputCurrentType(0, curType.ReleaseAndGetAddressOf())) || !curType) {
        return;
    }
    UINT32 blobLen = 0;
    if (SUCCEEDED(curType->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &blobLen)) && blobLen > 4 && blobLen < 4096) {
        std::vector<uint8_t> seq(blobLen);
        if (SUCCEEDED(curType->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, seq.data(), blobLen, &blobLen))) {
            for (const auto& nal : ParseAnnexBNals(seq.data(), blobLen)) {
                if (nal.type == 7) {
                    StoreAnnexBUnit(cachedSps_, nal.data, nal.size);
                } else if (nal.type == 8) {
                    StoreAnnexBUnit(cachedPps_, nal.data, nal.size);
                }
            }
        }
    }
}

bool MfEncoder::FillNv12BufferFromGpuOrCpu(uint8_t* dstNv12, size_t dstSize) {
    const size_t required = static_cast<size_t>(cfg_.width) * cfg_.height * 3 / 2;
    if (!dstNv12 || dstSize < required) {
        return false;
    }

    if (useGpuColorConv_ && videoContext_ && videoProcessor_ && vpInView_ && vpOutView_ && nv12GpuTex_ && nv12StagingTex_) {
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = vpInView_.Get();
        if (FAILED(videoContext_->VideoProcessorBlt(videoProcessor_.Get(), vpOutView_.Get(), 0, 1, &stream))) {
            return false;
        }

        context_->CopyResource(nv12StagingTex_.Get(), nv12GpuTex_.Get());

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(nv12StagingTex_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            return false;
        }

        const auto* srcBase = static_cast<const uint8_t*>(mapped.pData);
        // Copy Y plane
        for (uint32_t row = 0; row < cfg_.height; ++row) {
            std::memcpy(dstNv12 + static_cast<size_t>(row) * cfg_.width,
                        srcBase + static_cast<size_t>(row) * mapped.RowPitch,
                        cfg_.width);
        }
        // Copy interleaved UV plane
        const uint8_t* srcUv = srcBase + static_cast<size_t>(cfg_.height) * mapped.RowPitch;
        uint8_t* dstUv = dstNv12 + static_cast<size_t>(cfg_.width) * cfg_.height;
        for (uint32_t row = 0; row < cfg_.height / 2; ++row) {
            std::memcpy(dstUv + static_cast<size_t>(row) * cfg_.width,
                        srcUv + static_cast<size_t>(row) * mapped.RowPitch,
                        cfg_.width);
        }

        context_->Unmap(nv12StagingTex_.Get(), 0);
        return true;
    }

    if (!bgraStagingTex_) {
        return false;
    }

    context_->CopyResource(bgraStagingTex_.Get(), gpuInputTexture_);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(bgraStagingTex_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return false;
    }

    ConvertBgraToNv12Cpu(static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch,
                         cfg_.width, cfg_.height, dstNv12);

    context_->Unmap(bgraStagingTex_.Get(), 0);
    return true;
}

bool MfEncoder::PrepareInputSample(uint64_t timestampUs, ComPtr<IMFSample>& outSample) {
    if (FAILED(MFCreateSample(outSample.ReleaseAndGetAddressOf()))) {
        return false;
    }

    if (useD3D11Input_ && useGpuColorConv_ && videoContext_ && videoProcessor_ && vpInView_ && vpOutView_ && nv12GpuTex_) {
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = vpInView_.Get();
        if (FAILED(videoContext_->VideoProcessorBlt(videoProcessor_.Get(), vpOutView_.Get(), 0, 1, &stream))) {
            return false;
        }

        ID3D11Texture2D* targetTex = nv12Pool_[nv12PoolIdx_ % kNv12PoolSize].Get();
        ++nv12PoolIdx_;
        context_->CopyResource(targetTex, nv12GpuTex_.Get());

        ComPtr<IMFMediaBuffer> dxgiBuf;
        if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), targetTex, 0, FALSE,
                                             dxgiBuf.ReleaseAndGetAddressOf()))) {
            return false;
        }
        ComPtr<IMF2DBuffer> buf2d;
        if (SUCCEEDED(dxgiBuf.As(&buf2d)) && buf2d) {
            DWORD len2d = 0;
            if (SUCCEEDED(buf2d->GetContiguousLength(&len2d))) {
                dxgiBuf->SetCurrentLength(len2d);
            }
        }
        outSample->AddBuffer(dxgiBuf.Get());
    } else {
        const DWORD nv12Bytes = static_cast<DWORD>(static_cast<size_t>(cfg_.width) * cfg_.height * 3 / 2);
        ComPtr<IMFMediaBuffer> memBuf;
        if (FAILED(MFCreateMemoryBuffer(nv12Bytes, memBuf.ReleaseAndGetAddressOf()))) {
            return false;
        }

        BYTE* dst = nullptr;
        if (FAILED(memBuf->Lock(&dst, nullptr, nullptr)) || !dst) {
            return false;
        }
        bool ok = FillNv12BufferFromGpuOrCpu(dst, nv12Bytes);
        memBuf->Unlock();
        if (!ok) {
            return false;
        }
        memBuf->SetCurrentLength(nv12Bytes);
        outSample->AddBuffer(memBuf.Get());
    }

    outSample->SetSampleTime(static_cast<LONGLONG>(timestampUs * 10ULL));
    outSample->SetSampleDuration(static_cast<LONGLONG>(10'000'000ULL / cfg_.fps));
    return true;
}

void MfEncoder::NormalizeAnnexBAndCacheParams(const uint8_t* raw, size_t size, bool sampleCleanPoint,
                                              EncodedPacket& outPacket) {
    bool hasSps = false;
    bool hasPps = false;
    bool hasIdr = false;

    auto nals = ParseAnnexBNals(raw, size);
    for (const auto& nal : nals) {
        if (nal.type == 7) {
            hasSps = true;
            StoreAnnexBUnit(cachedSps_, nal.data, nal.size);
        } else if (nal.type == 8) {
            hasPps = true;
            StoreAnnexBUnit(cachedPps_, nal.data, nal.size);
        } else if (nal.type == 5) {
            hasIdr = true;
        }
    }

    const bool isKeyframe = hasIdr || (sampleCleanPoint && (hasSps || hasPps));
    outPacket.isKeyframe = isKeyframe;

    // Guarantee every IDR keyframe sent over the wire starts with SPS + PPS so both
    // Apple VideoToolbox (iPad) and Windows Media Foundation (WinMirrorClient) lock on instantly.
    if (isKeyframe && (!hasSps || !hasPps) && !cachedSps_.empty() && !cachedPps_.empty()) {
        outPacket.data.clear();
        outPacket.data.reserve(cachedSps_.size() + cachedPps_.size() + size);
        if (!hasSps) {
            outPacket.data.insert(outPacket.data.end(), cachedSps_.begin(), cachedSps_.end());
        }
        if (!hasPps) {
            outPacket.data.insert(outPacket.data.end(), cachedPps_.begin(), cachedPps_.end());
        }
        outPacket.data.insert(outPacket.data.end(), raw, raw + size);
    } else {
        outPacket.data.assign(raw, raw + size);
    }
}

EncodeStatus MfEncoder::DrainOutputSample(uint64_t fallbackTimestampUs, EncodedPacket& outPacket) {
    for (int retry = 0; retry < 4; ++retry) {
        MFT_OUTPUT_DATA_BUFFER outBuf{};
        outBuf.dwStreamID = 0;

        ComPtr<IMFSample> allocatedSample;
        if (!mftProvidesSamples_) {
            if (FAILED(MFCreateSample(allocatedSample.ReleaseAndGetAddressOf()))) {
                return EncodeStatus::Error;
            }
            ComPtr<IMFMediaBuffer> buf;
            if (FAILED(MFCreateMemoryBuffer(outputBufferSize_, buf.ReleaseAndGetAddressOf()))) {
                return EncodeStatus::Error;
            }
            allocatedSample->AddBuffer(buf.Get());
            outBuf.pSample = allocatedSample.Get();
        }

        DWORD status = 0;
        HRESULT hr = mft_->ProcessOutput(0, 1, &outBuf, &status);

        if (outBuf.pEvents) {
            outBuf.pEvents->Release();
            outBuf.pEvents = nullptr;
        }

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            return EncodeStatus::NeedMoreInput;
        }

        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (mftProvidesSamples_ && outBuf.pSample) {
                outBuf.pSample->Release();
                outBuf.pSample = nullptr;
            }
            ComPtr<IMFMediaType> newType;
            if (SUCCEEDED(mft_->GetOutputAvailableType(0, 0, newType.ReleaseAndGetAddressOf())) && newType) {
                mft_->SetOutputType(0, newType.Get(), 0);
                RefreshOutputStreamInfo();
                ExtractSeqHeaderFromOutputType();
            }
            if (isAsync_) {
                return EncodeStatus::NeedMoreInput;
            }
            continue;
        }

        if (FAILED(hr)) {
            if (mftProvidesSamples_ && outBuf.pSample) {
                outBuf.pSample->Release();
            }
            std::fprintf(stderr, "[MF] ProcessOutput failed: 0x%08lX\n", static_cast<unsigned long>(hr));
            return EncodeStatus::Error;
        }

        IMFSample* sample = outBuf.pSample;
        if (!sample) {
            return EncodeStatus::NeedMoreInput;
        }

        LONGLONG sampleTime100ns = 0;
        if (SUCCEEDED(sample->GetSampleTime(&sampleTime100ns)) && sampleTime100ns >= 0) {
            outPacket.timestampUs = static_cast<uint64_t>(sampleTime100ns / 10LL);
        } else {
            outPacket.timestampUs = fallbackTimestampUs;
        }

        UINT32 cleanPoint = 0;
        sample->GetUINT32(MFSampleExtension_CleanPoint, &cleanPoint);

        ComPtr<IMFMediaBuffer> outMediaBuf;
        bool extracted = false;
        if (SUCCEEDED(sample->ConvertToContiguousBuffer(outMediaBuf.ReleaseAndGetAddressOf())) && outMediaBuf) {
            BYTE* ptr = nullptr;
            DWORD curLen = 0;
            if (SUCCEEDED(outMediaBuf->Lock(&ptr, nullptr, &curLen)) && ptr && curLen > 0) {
                NormalizeAnnexBAndCacheParams(ptr, curLen, cleanPoint != 0, outPacket);
                outMediaBuf->Unlock();
                extracted = !outPacket.data.empty();
            }
        }

        if (mftProvidesSamples_) {
            sample->Release();
        }

        return extracted ? EncodeStatus::Encoded : EncodeStatus::NeedMoreInput;
    }

    return EncodeStatus::NeedMoreInput;
}

EncodeStatus MfEncoder::Encode(bool forceIdr, uint64_t timestampUs, EncodedPacket& outPacket) {
    if (!initialized_ || !mft_) {
        return EncodeStatus::Error;
    }

    // Preserve IDR request across any pre-drain so keyframe requests are never lost
    if (forceIdr || frameCount_ == 0) {
        pendingForceIdr_ = true;
    }

    if (isAsync_) {
        auto state = asyncState_;
        if (!state) return EncodeStatus::Error;

        bool canInput = false;
        bool hasOutputFirst = false;
        {
            std::unique_lock<std::mutex> lock(state->mutex);
            state->cv.wait_for(lock, std::chrono::milliseconds(400), [&]() {
                return state->stopping || state->streamError ||
                       state->needInputCount > 0 || state->haveOutputCount > 0;
            });
            if (state->stopping || state->streamError) {
                return EncodeStatus::Error;
            }
            if (state->needInputCount > 0) {
                --state->needInputCount;
                canInput = true;
            } else if (state->haveOutputCount > 0) {
                --state->haveOutputCount;
                hasOutputFirst = true;
            } else {
                std::fprintf(stderr, "[MF] Async hardware encoder timed out waiting for input slot.\n");
                return EncodeStatus::Error;
            }
        }

        if (hasOutputFirst) {
            return DrainOutputSample(timestampUs, outPacket);
        }

        if (canInput) {
            ComPtr<IMFSample> inSample;
            if (!PrepareInputSample(timestampUs, inSample)) {
                return EncodeStatus::Error;
            }

            if (pendingForceIdr_ && codecApi_) {
                VARIANT v{};
                v.vt = VT_UI4;
                v.ulVal = 1;
                codecApi_->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
            }

            HRESULT hr = mft_->ProcessInput(0, inSample.Get(), 0);
            if (FAILED(hr)) {
                std::fprintf(stderr, "[MF] Async ProcessInput failed: 0x%08lX\n", static_cast<unsigned long>(hr));
                return EncodeStatus::Error;
            }
            pendingForceIdr_ = false;
            ++frameCount_;

            bool gotOutput = false;
            bool gotNeedInput = false;
            {
                std::unique_lock<std::mutex> lock(state->mutex);
                state->cv.wait_for(lock, std::chrono::milliseconds(300), [&]() {
                    return state->stopping || state->streamError ||
                           state->haveOutputCount > 0 || state->needInputCount > 0;
                });
                if (state->stopping || state->streamError) {
                    return EncodeStatus::Error;
                }
                if (state->haveOutputCount > 0) {
                    --state->haveOutputCount;
                    gotOutput = true;
                } else if (state->needInputCount > 0) {
                    gotNeedInput = true;
                }
            }

            if (gotOutput) {
                return DrainOutputSample(timestampUs, outPacket);
            }
            return gotNeedInput ? EncodeStatus::NeedMoreInput : EncodeStatus::Error;
        }
    }

    // Synchronous MFT path (e.g., Microsoft H.264 Software Encoder MFT)
    ComPtr<IMFSample> inSample;
    if (!PrepareInputSample(timestampUs, inSample)) {
        return EncodeStatus::Error;
    }

    if (pendingForceIdr_ && codecApi_) {
        VARIANT v{};
        v.vt = VT_UI4;
        v.ulVal = 1;
        codecApi_->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
    }

    HRESULT hr = mft_->ProcessInput(0, inSample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        // Drain pending output and retry input
        EncodeStatus preDrain = DrainOutputSample(timestampUs, outPacket);
        if (preDrain == EncodeStatus::Encoded) {
            return preDrain;
        }
        hr = mft_->ProcessInput(0, inSample.Get(), 0);
    }
    if (FAILED(hr)) {
        std::fprintf(stderr, "[MF] ProcessInput failed: 0x%08lX\n", static_cast<unsigned long>(hr));
        return EncodeStatus::Error;
    }
    pendingForceIdr_ = false;
    ++frameCount_;

    return DrainOutputSample(timestampUs, outPacket);
}

void MfEncoder::Shutdown() {
    if (asyncState_) {
        std::lock_guard<std::mutex> lock(asyncState_->mutex);
        asyncState_->stopping = true;
        asyncState_->eventGen.Reset();
        asyncState_->cv.notify_all();
    }

    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        mft_.Reset();
    }

    if (activeHardwareActivate_) {
        activeHardwareActivate_->ShutdownObject();
        activeHardwareActivate_.Reset();
    }

    asyncCallback_.Reset();
    asyncState_.reset();
    codecApi_.Reset();
    dxgiManager_.Reset();

    bgraStagingTex_.Reset();
    for (auto& tex : nv12Pool_) tex.Reset();
    nv12StagingTex_.Reset();
    nv12GpuTex_.Reset();
    vpOutView_.Reset();
    vpInView_.Reset();
    videoProcessor_.Reset();
    vpEnum_.Reset();
    videoContext_.Reset();
    videoDevice_.Reset();

    if (mfStarted_) {
        MFShutdown();
        mfStarted_ = false;
    }

    device_ = nullptr;
    context_ = nullptr;
    gpuInputTexture_ = nullptr;
    initialized_ = false;
    isAsync_ = false;
    useD3D11Input_ = false;
    useGpuColorConv_ = false;
    cachedSps_.clear();
    cachedPps_.clear();
    pendingForceIdr_ = false;
    frameCount_ = 0;
}

} // namespace mirror
