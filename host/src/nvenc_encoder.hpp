#pragma once

#include <d3d11.h>
#include <cstdint>
#include <vector>
#include "nvEncodeAPI.h"
#include "video_encoder.hpp"

namespace mirror {

class NvencEncoder final : public IVideoEncoder {
public:
    NvencEncoder() = default;
    ~NvencEncoder() override;

    NvencEncoder(const NvencEncoder&) = delete;
    NvencEncoder& operator=(const NvencEncoder&) = delete;

    // Initializes NVENC on the same ID3D11Device and registers the GPU texture ONCE
    // for zero-copy VRAM -> NVENC hardware encoding.
    bool Initialize(ID3D11Device* d3dDevice, ID3D11DeviceContext* d3dContext,
                    ID3D11Texture2D* gpuInputTexture, const EncoderConfig& cfg) override;

    // Re-registers the GPU texture if desktop resolution changes.
    bool Reinitialize(ID3D11Device* d3dDevice, ID3D11DeviceContext* d3dContext,
                      ID3D11Texture2D* gpuInputTexture, const EncoderConfig& cfg) override;

    // Encodes the current GPU-resident texture directly without any CPU pixel copy.
    EncodeStatus Encode(bool forceIdr, uint64_t timestampUs, EncodedPacket& outPacket) override;

    void Shutdown() override;

    const char* GetName() const override { return "NVIDIA NVENC Zero-Copy"; }

private:
    bool LoadNvencLibrary();

    HMODULE nvencModule_ = nullptr;
    NV_ENCODE_API_FUNCTION_LIST nvenc_{};
    void* encoder_ = nullptr;

    NV_ENC_REGISTERED_PTR registeredResource_ = nullptr;
    NV_ENC_OUTPUT_PTR bitstreamBuffer_ = nullptr;

    NV_ENC_INITIALIZE_PARAMS initParams_{};
    NV_ENC_CONFIG encodeConfig_{};
    EncoderConfig cfg_{};
    uint32_t frameIdx_ = 0;
};

} // namespace mirror
