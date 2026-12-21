#pragma once

#include <cstdint>
#include <cstring>

namespace mirror {

constexpr uint16_t kDefaultStreamPort = 9876;
constexpr uint16_t kDefaultDiscoveryPort = 9877;

constexpr uint32_t kStreamMagic = 0x494D4952; // "IMIR"
constexpr uint32_t kFrameMagic  = 0x46524D31; // "FRM1" (H.264 Annex-B video frame)
constexpr uint32_t kAudioMagic  = 0x41554431; // "AUD1" (16-bit LE interleaved PCM audio)

// Client -> Host control/input commands
constexpr uint32_t kCmdIdrMagic = 0x49445231; // "IDR1" (4 bytes total)
constexpr uint32_t kCmdMovMagic = 0x4D4F5631; // "MOV1" (8 bytes: magic + u16 normX + u16 normY)
constexpr uint32_t kCmdRelMagic = 0x52454C31; // "REL1" (8 bytes: magic + i16 dx + i16 dy, FPS relative mouse)
constexpr uint32_t kCmdBtnMagic = 0x42544E31; // "BTN1" (8 bytes: magic + u8 btn + u8 down + u16 pad)
constexpr uint32_t kCmdWhlMagic = 0x57484C31; // "WHL1" (8 bytes: magic + i16 dx + i16 dy)
constexpr uint32_t kCmdKeyMagic = 0x4B455931; // "KEY1" (8 bytes: magic + u16 vk + u8 down + u8 flags)
constexpr uint32_t kCmdTxtMagic = 0x54585431; // "TXT1" (8 bytes: magic + u16 utf16 + u16 pad)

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

inline uint16_t ReadBE16(const uint8_t* src) {
    return static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) | src[1]);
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

// 20-byte audio packet header preceding 16-bit LE interleaved PCM payload
struct AudioHeader {
    uint32_t sampleRate = 48000;
    uint8_t channels = 2;
    uint64_t timestampUs = 0;
    uint32_t payloadSize = 0;

    void Serialize(uint8_t out[20]) const {
        const uint32_t flags = (sampleRate << 8) | static_cast<uint32_t>(channels);
        WriteBE32(out + 0, kAudioMagic);
        WriteBE32(out + 4, flags);
        WriteBE64(out + 8, timestampUs);
        WriteBE32(out + 16, payloadSize);
    }
};

} // namespace mirror
