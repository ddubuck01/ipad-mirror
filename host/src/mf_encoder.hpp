#pragma once

#include <windows.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>
#include <codecapi.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "com_ptr.hpp"
#include "video_encoder.hpp"

namespace mirror {

enum class MfEncoderMode {
    Hardware, // Intel QuickSync / AMD AMF / NVIDIA MF H.264 MFT via MFTEnumEx
    Software  // Microsoft built-in H.264 Software Encoder MFT (works on every Windows 10/11 PC)
};

class MfEncoder final : public IVideoEncoder {
public:
    explicit MfEncoder(MfEncoderMode mode, bool isHardwareDevice = true);
    ~MfEncoder() override;

    MfEncoder(const MfEncoder&) = delete;
    MfEncoder& operator=(const MfEncoder&) = delete;

    bool Initialize(ID3D11Device* d3dDevice, ID3D11DeviceContext* d3dContext,
                    ID3D11Texture2D* gpuInputTexture, const EncoderConfig& cfg) override;

    bool Reinitialize(ID3D11Device* d3dDevice, ID3D11DeviceContext* d3dContext,
                      ID3D11Texture2D* gpuInputTexture, const EncoderConfig& cfg) override;

    EncodeStatus Encode(bool forceIdr, uint64_t timestampUs, EncodedPacket& outPacket) override;

    void Shutdown() override;

    const char* GetName() const override { return name_.c_str(); }

private:
    struct AsyncState;
    class AsyncCallback;

    bool InitializeColorConverter();
    bool CreateAndConfigureMft();
    bool ConfigureTransform(ComPtr<IMFTransform> candidate, const std::string& friendlyName, bool allowD3D11);
    void CleanupCandidateTransform();
    void ApplyCodecApiSettings();
    bool RefreshOutputStreamInfo();
    void ExtractSeqHeaderFromOutputType();

    bool PrepareInputSample(uint64_t timestampUs, ComPtr<IMFSample>& outSample);
    bool FillNv12BufferFromGpuOrCpu(uint8_t* dstNv12, size_t dstSize);
    EncodeStatus DrainOutputSample(uint64_t fallbackTimestampUs, EncodedPacket& outPacket);
    void NormalizeAnnexBAndCacheParams(const uint8_t* raw, size_t size, bool sampleCleanPoint,
                                       EncodedPacket& outPacket);

    MfEncoderMode mode_ = MfEncoderMode::Software;
    bool isHardwareDevice_ = true;
    bool mfStarted_ = false;
    bool initialized_ = false;
    bool isAsync_ = false;
    bool useD3D11Input_ = false;
    bool useGpuColorConv_ = false;
    bool mftProvidesSamples_ = false;
    DWORD outputBufferSize_ = 0;

    std::string name_ = "Media Foundation H.264";
    EncoderConfig cfg_{};

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    ID3D11Texture2D* gpuInputTexture_ = nullptr;

    // GPU VideoProcessor BGRA -> NV12 conversion path
    ComPtr<ID3D11VideoDevice> videoDevice_;
    ComPtr<ID3D11VideoContext> videoContext_;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum_;
    ComPtr<ID3D11VideoProcessor> videoProcessor_;
    ComPtr<ID3D11VideoProcessorInputView> vpInView_;
    ComPtr<ID3D11VideoProcessorOutputView> vpOutView_;
    ComPtr<ID3D11Texture2D> nv12GpuTex_;
    ComPtr<ID3D11Texture2D> nv12StagingTex_;

    // Small NV12 texture pool for zero-copy D3D11 HW MFT input
    static constexpr size_t kNv12PoolSize = 4;
    std::array<ComPtr<ID3D11Texture2D>, kNv12PoolSize> nv12Pool_;
    size_t nv12PoolIdx_ = 0;

    // CPU fallback staging texture (used when D3D11 VideoProcessor BGRA->NV12 is unavailable)
    ComPtr<ID3D11Texture2D> bgraStagingTex_;

    // Media Foundation encoder objects
    ComPtr<IMFDXGIDeviceManager> dxgiManager_;
    UINT dxgiResetToken_ = 0;
    ComPtr<IMFTransform> mft_;
    ComPtr<ICodecAPI> codecApi_;
    ComPtr<IMFActivate> activeHardwareActivate_;

    std::shared_ptr<AsyncState> asyncState_;
    ComPtr<AsyncCallback> asyncCallback_;

    // Cached Annex-B SPS/PPS (with 4-byte 0x00000001 start code) so every IDR is self-contained
    std::vector<uint8_t> cachedSps_;
    std::vector<uint8_t> cachedPps_;
    bool pendingForceIdr_ = false;
    uint64_t frameCount_ = 0;
};

} // namespace mirror
