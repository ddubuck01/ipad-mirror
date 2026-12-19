#pragma once

#include <cstdint>
#include <cstring>

namespace mirror {

constexpr uint16_t kDefaultStreamPort = 9876;
constexpr uint16_t kDefaultDiscoveryPort = 9877;

constexpr uint32_t kStreamMagic = 0x494D4952; // "IMIR"
constexpr uint32_t kFrameMagic  = 0x46524D31; // "FRM1"
constexpr uint32_t kCmdIdrMagic = 0x49445231; // "IDR1"

constexpr uint16_t kProtocolVersion = 1;
constexpr uint16_t kCodecH264AnnexB = 1;

constexpr uint32_t kFrameFlagKeyframe = 1u << 0;

inline void WriteBE16(uint8_t* dst, uint16_t v) {
    dst[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
    dst[1] = static_cast<uint8_t>(v & 0xFF);
}

inline void WriteBE32(uint8_t* dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    dst[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    dst[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    dst[3] = static_cast<uint8_t>(v & 0xFF);
}

inline void WriteBE64(uint8_t* dst, uint64_t v) {
    dst[0] = static_cast<uint8_t>((v >> 56) & 0xFF);
    dst[1] = static_cast<uint8_t>((v >> 48) & 0xFF);
    dst[2] = static_cast<uint8_t>((v >> 40) & 0xFF);
    dst[3] = static_cast<uint8_t>((v >> 32) & 0xFF);
    dst[4] = static_cast<uint8_t>((v >> 24) & 0xFF);
    dst[5] = static_cast<uint8_t>((v >> 16) & 0xFF);
    dst[6] = static_cast<uint8_t>((v >> 8) & 0xFF);
    dst[7] = static_cast<uint8_t>(v & 0xFF);
}

inline uint32_t ReadBE32(const uint8_t* src) {
    return (static_cast<uint32_t>(src[0]) << 24) |
           (static_cast<uint32_t>(src[1]) << 16) |
           (static_cast<uint32_t>(src[2]) << 8)  |
           static_cast<uint32_t>(src[3]);
}

// 20-byte stream header sent once upon TCP connection
struct StreamHeader {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 60;

    void Serialize(uint8_t out[20]) const {
        WriteBE32(out + 0, kStreamMagic);
        WriteBE16(out + 4, kProtocolVersion);
        WriteBE16(out + 6, kCodecH264AnnexB);
        WriteBE32(out + 8, width);
        WriteBE32(out + 12, height);
        WriteBE32(out + 16, fps);
    }
};

// 20-byte per-frame packet header preceding H.264 Annex-B payload
struct FrameHeader {
    uint32_t flags = 0;
    uint64_t timestampUs = 0;
    uint32_t payloadSize = 0;

    void Serialize(uint8_t out[20]) const {
        WriteBE32(out + 0, kFrameMagic);
        WriteBE32(out + 4, flags);
        WriteBE64(out + 8, timestampUs);
        WriteBE32(out + 16, payloadSize);
    }
};

} // namespace mirror
