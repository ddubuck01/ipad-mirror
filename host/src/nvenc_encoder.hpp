#pragma once

#include <d3d11.h>
#include <cstdint>
#include <vector>
#include "nvEncodeAPI.h"

namespace mirror {

struct NvencConfig {
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    uint32_t bitrateBps = 12'000'000; // 12 Mbps default
    uint32_t gopLength = 120;         // 2 seconds @ 60fps
};

struct EncodedPacket {
    std::vector<uint8_t> data;
    uint64_t timestampUs = 0;
    bool isKeyframe = false;
};

class NvencEncoder {
public:
    NvencEncoder() = default;
    ~NvencEncoder();

    NvencEncoder(const NvencEncoder&) = delete;
    NvencEncoder& operator=(const NvencEncoder&) = delete;

    // Initializes NVENC on the same ID3D11Device and registers the GPU texture ONCE
    // for zero-copy VRAM -> NVENC hardware encoding.
    bool Initialize(ID3D11Device* d3dDevice, ID3D11Texture2D* gpuInputTexture, const NvencConfig& cfg);

    // Re-registers the GPU texture if desktop resolution changes.
    bool Reinitialize(ID3D11Device* d3dDevice, ID3D11Texture2D* gpuInputTexture, const NvencConfig& cfg);

    // Encodes the current GPU-resident texture directly without any CPU pixel copy.
    bool Encode(bool forceIdr, uint64_t timestampUs, EncodedPacket& outPacket);

    void Shutdown();

private:
    bool LoadNvencLibrary();

    HMODULE nvencModule_ = nullptr;
    NV_ENCODE_API_FUNCTION_LIST nvenc_{};
    void* encoder_ = nullptr;

    NV_ENC_REGISTERED_PTR registeredResource_ = nullptr;
    NV_ENC_OUTPUT_PTR bitstreamBuffer_ = nullptr;

    NV_ENC_INITIALIZE_PARAMS initParams_{};
    NV_ENC_CONFIG encodeConfig_{};
    NvencConfig cfg_{};
    uint32_t frameIdx_ = 0;
};

} // namespace mirror
