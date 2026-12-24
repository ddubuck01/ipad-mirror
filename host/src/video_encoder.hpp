#pragma once

#include <d3d11.h>
#include <cstdint>
#include <vector>

namespace mirror {

struct EncoderConfig {
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    uint32_t bitrateBps = 12'000'000; // 12 Mbps default
    uint32_t gopLength = 120;         // 2 seconds @ 60fps
};

using NvencConfig = EncoderConfig;

struct EncodedPacket {
    std::vector<uint8_t> data;
    uint64_t timestampUs = 0;
    bool isKeyframe = false;
};

enum class EncodeStatus {
    Encoded,
    NeedMoreInput,
    Error
};

class IVideoEncoder {
public:
    virtual ~IVideoEncoder() = default;

    virtual bool Initialize(ID3D11Device* d3dDevice, ID3D11DeviceContext* d3dContext,
                            ID3D11Texture2D* gpuInputTexture, const EncoderConfig& cfg) = 0;

    virtual bool Reinitialize(ID3D11Device* d3dDevice, ID3D11DeviceContext* d3dContext,
                              ID3D11Texture2D* gpuInputTexture, const EncoderConfig& cfg) = 0;

    virtual EncodeStatus Encode(bool forceIdr, uint64_t timestampUs, EncodedPacket& outPacket) = 0;

    virtual void Shutdown() = 0;

    virtual const char* GetName() const = 0;
};

} // namespace mirror
