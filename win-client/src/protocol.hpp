#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace mirror {

constexpr uint16_t kDefaultStreamPort = 9876;
constexpr uint16_t kDefaultDiscoveryPort = 9877;

constexpr uint32_t kStreamMagic = 0x494D4952; // "IMIR"
constexpr uint32_t kFrameMagic  = 0x46524D31; // "FRM1" (H.264 Annex-B video frame)
constexpr uint32_t kAudioMagic  = 0x41554431; // "AUD1" (16-bit LE interleaved PCM audio)

// Client -> Host control/input commands
constexpr uint32_t kCmdIdrMagic = 0x49445231; // "IDR1" (4 bytes total)
constexpr uint32_t kCmdMovMagic = 0x4D4F5631; // "MOV1" (8 bytes: magic + u16 normX + u16 normY)
constexpr uint32_t kCmdBtnMagic = 0x42544E31; // "BTN1" (8 bytes: magic + u8 btn + u8 down + u16 pad)
constexpr uint32_t kCmdWhlMagic = 0x57484C31; // "WHL1" (8 bytes: magic + i16 dx + i16 dy)
constexpr uint32_t kCmdKeyMagic = 0x4B455931; // "KEY1" (8 bytes: magic + u16 vk + u8 down + u8 flags)
constexpr uint32_t kCmdTxtMagic = 0x54585431; // "TXT1" (8 bytes: magic + u16 utf16 + u16 pad)

constexpr size_t kStreamHeaderSize = 20;
constexpr size_t kPacketHeaderSize = 20;
constexpr uint32_t kMaxPayloadBytes = 16u * 1024u * 1024u;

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

inline uint16_t ReadBE16(const uint8_t* src) {
    return static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) | src[1]);
}

inline uint32_t ReadBE32(const uint8_t* src) {
    return (static_cast<uint32_t>(src[0]) << 24) |
           (static_cast<uint32_t>(src[1]) << 16) |
           (static_cast<uint32_t>(src[2]) << 8)  |
           static_cast<uint32_t>(src[3]);
}

inline uint64_t ReadBE64(const uint8_t* src) {
    return (static_cast<uint64_t>(ReadBE32(src)) << 32) |
           static_cast<uint64_t>(ReadBE32(src + 4));
}

struct StreamHeader {
    uint16_t version = 0;
    uint16_t codec = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 60;

    static bool Parse(const uint8_t raw[kStreamHeaderSize], StreamHeader& out) {
        if (ReadBE32(raw + 0) != kStreamMagic) {
            return false;
        }
        out.version = ReadBE16(raw + 4);
        out.codec = ReadBE16(raw + 6);
        out.width = ReadBE32(raw + 8);
        out.height = ReadBE32(raw + 12);
        out.fps = ReadBE32(raw + 16);
        return out.width > 0 && out.height > 0 && out.fps > 0;
    }
};

enum class PacketKind {
    Video,
    Audio
};

struct PacketHeader {
    PacketKind kind = PacketKind::Video;
    uint32_t flags = 0;
    uint64_t timestampUs = 0;
    uint32_t payloadSize = 0;

    bool IsKeyframe() const {
        return kind == PacketKind::Video && (flags & kFrameFlagKeyframe) != 0;
    }

    uint32_t AudioSampleRate() const {
        return flags >> 8;
    }

    uint8_t AudioChannels() const {
        return static_cast<uint8_t>(flags & 0xFF);
    }

    static bool Parse(const uint8_t raw[kPacketHeaderSize], PacketHeader& out) {
        const uint32_t magic = ReadBE32(raw + 0);
        if (magic == kFrameMagic) {
            out.kind = PacketKind::Video;
        } else if (magic == kAudioMagic) {
            out.kind = PacketKind::Audio;
        } else {
            return false;
        }
        out.flags = ReadBE32(raw + 4);
        out.timestampUs = ReadBE64(raw + 8);
        out.payloadSize = ReadBE32(raw + 16);
        return out.payloadSize > 0 && out.payloadSize <= kMaxPayloadBytes;
    }
};

inline std::array<uint8_t, 4> MakeIdrPacket() {
    std::array<uint8_t, 4> pkt{};
    WriteBE32(pkt.data(), kCmdIdrMagic);
    return pkt;
}

inline std::array<uint8_t, 8> MakeMouseMovePacket(uint16_t normX, uint16_t normY) {
    std::array<uint8_t, 8> pkt{};
    WriteBE32(pkt.data(), kCmdMovMagic);
    WriteBE16(pkt.data() + 4, normX);
    WriteBE16(pkt.data() + 6, normY);
    return pkt;
}

inline std::array<uint8_t, 8> MakeMouseButtonPacket(uint8_t button, bool isDown) {
    std::array<uint8_t, 8> pkt{};
    WriteBE32(pkt.data(), kCmdBtnMagic);
    pkt[4] = button;
    pkt[5] = isDown ? 1 : 0;
    return pkt;
}

inline std::array<uint8_t, 8> MakeMouseWheelPacket(int16_t dx, int16_t dy) {
    std::array<uint8_t, 8> pkt{};
    WriteBE32(pkt.data(), kCmdWhlMagic);
    WriteBE16(pkt.data() + 4, static_cast<uint16_t>(dx));
    WriteBE16(pkt.data() + 6, static_cast<uint16_t>(dy));
    return pkt;
}

inline std::array<uint8_t, 8> MakeKeyEventPacket(uint16_t vkCode, bool isDown) {
    std::array<uint8_t, 8> pkt{};
    WriteBE32(pkt.data(), kCmdKeyMagic);
    WriteBE16(pkt.data() + 4, vkCode);
    pkt[6] = isDown ? 1 : 0;
    return pkt;
}

inline std::array<uint8_t, 8> MakeUnicodeCharPacket(uint16_t utf16) {
    std::array<uint8_t, 8> pkt{};
    WriteBE32(pkt.data(), kCmdTxtMagic);
    WriteBE16(pkt.data() + 4, utf16);
    return pkt;
}

} // namespace mirror
