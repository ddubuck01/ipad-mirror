#include "usbmux_client.hpp"

#include <ws2tcpip.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace mirror {

namespace {

#pragma pack(push, 1)
struct UsbmuxHeader {
    uint32_t length;  // Total packet length including 16-byte header (little-endian)
    uint32_t version; // 1 = plist protocol
    uint32_t message; // 8 = MESSAGE_PLIST
    uint32_t tag;     // Request correlation tag
};
#pragma pack(pop)

static_assert(sizeof(UsbmuxHeader) == 16, "UsbmuxHeader must be 16 bytes");

constexpr uint32_t kUsbmuxVersionPlist = 1;
constexpr uint32_t kUsbmuxMessagePlist = 8;

SOCKET ConnectUsbmuxSocket(DWORD timeoutMs) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        return INVALID_SOCKET;
    }

    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(UsbmuxClient::kUsbmuxPort);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

bool SendAllBytes(SOCKET s, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, data + sent, static_cast<int>(len - sent), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool RecvAllBytes(SOCKET s, char* data, size_t len) {
    size_t got = 0;
    while (got < len) {
        int n = recv(s, data + got, static_cast<int>(len - got), 0);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

bool SendPlist(SOCKET s, uint32_t tag, const std::string& xmlBody) {
    UsbmuxHeader hdr{};
    hdr.length = static_cast<uint32_t>(sizeof(UsbmuxHeader) + xmlBody.size());
    hdr.version = kUsbmuxVersionPlist;
    hdr.message = kUsbmuxMessagePlist;
    hdr.tag = tag;

    return SendAllBytes(s, reinterpret_cast<const char*>(&hdr), sizeof(hdr)) &&
           SendAllBytes(s, xmlBody.data(), xmlBody.size());
}

bool RecvPlist(SOCKET s, std::string& outXml) {
    UsbmuxHeader hdr{};
    if (!RecvAllBytes(s, reinterpret_cast<char*>(&hdr), sizeof(hdr))) {
        return false;
    }
    if (hdr.length < sizeof(UsbmuxHeader) || hdr.length > 4 * 1024 * 1024) {
        return false;
    }
    size_t bodyLen = hdr.length - sizeof(UsbmuxHeader);
    outXml.resize(bodyLen);
    return RecvAllBytes(s, outXml.data(), bodyLen);
}

bool ExtractXmlTagAfterKey(const std::string& xml, size_t startPos, size_t endPos,
                           const std::string& keyName, const std::string& valueTag,
                           std::string& outValue) {
    std::string keyPattern = "<key>" + keyName + "</key>";
    size_t kPos = xml.find(keyPattern, startPos);
    if (kPos == std::string::npos || kPos >= endPos) {
        return false;
    }
    std::string openTag = "<" + valueTag + ">";
    std::string closeTag = "</" + valueTag + ">";
    size_t vOpen = xml.find(openTag, kPos + keyPattern.size());
    if (vOpen == std::string::npos || vOpen >= endPos) {
        return false;
    }
    vOpen += openTag.size();
    size_t vClose = xml.find(closeTag, vOpen);
    if (vClose == std::string::npos || vClose > endPos) {
        return false;
    }
    outValue = xml.substr(vOpen, vClose - vOpen);
    return true;
}

} // namespace

std::vector<UsbDeviceInfo> UsbmuxClient::ListUsbDevices() {
    std::vector<UsbDeviceInfo> devices;

    SOCKET s = ConnectUsbmuxSocket(1000);
    if (s == INVALID_SOCKET) {
        return devices;
    }

    const std::string req =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
        "<plist version=\"1.0\">"
        "<dict>"
        "<key>MessageType</key><string>ListDevices</string>"
        "<key>ClientVersionString</key><string>iPadMirrorHost</string>"
        "<key>ProgName</key><string>ipad_mirror_host</string>"
        "</dict>"
        "</plist>";

    std::string resp;
    bool ok = SendPlist(s, 1, req) && RecvPlist(s, resp);
    closesocket(s);

    if (!ok || resp.empty()) {
        return devices;
    }

    // Parse each <dict> entry inside DeviceList <array>...</array>.
    size_t arrayStart = resp.find("<array>");
    size_t arrayEnd = resp.find("</array>");
    if (arrayStart == std::string::npos || arrayEnd == std::string::npos || arrayEnd <= arrayStart) {
        return devices;
    }

    size_t pos = arrayStart;
    while (pos < arrayEnd) {
        size_t entryStart = resp.find("<dict>", pos);
        if (entryStart == std::string::npos || entryStart >= arrayEnd) {
            break;
        }

        // Match nested <dict>...</dict> (Properties dict is nested inside the device entry dict).
        int depth = 0;
        size_t scan = entryStart;
        size_t entryEnd = std::string::npos;
        while (scan < arrayEnd) {
            size_t nextOpen = resp.find("<dict>", scan);
            size_t nextClose = resp.find("</dict>", scan);
            if (nextClose == std::string::npos || nextClose > arrayEnd) {
                break;
            }
            if (nextOpen != std::string::npos && nextOpen < nextClose) {
                ++depth;
                scan = nextOpen + 6;
            } else {
                --depth;
                scan = nextClose + 7;
                if (depth == 0) {
                    entryEnd = scan;
                    break;
                }
            }
        }

        if (entryEnd == std::string::npos) {
            break;
        }

        std::string connType;
        std::string devIdStr;
        std::string serial;
        if (ExtractXmlTagAfterKey(resp, entryStart, entryEnd, "ConnectionType", "string", connType) &&
            connType == "USB" &&
            ExtractXmlTagAfterKey(resp, entryStart, entryEnd, "DeviceID", "integer", devIdStr)) {
            ExtractXmlTagAfterKey(resp, entryStart, entryEnd, "SerialNumber", "string", serial);
            uint32_t devId = static_cast<uint32_t>(std::strtoul(devIdStr.c_str(), nullptr, 10));
            if (devId != 0) {
                devices.push_back(UsbDeviceInfo{devId, serial});
            }
        }

        pos = entryEnd;
    }

    return devices;
}

SOCKET UsbmuxClient::ConnectToDevice(uint32_t deviceId, uint16_t devicePort) {
    SOCKET s = ConnectUsbmuxSocket(1500);
    if (s == INVALID_SOCKET) {
        return INVALID_SOCKET;
    }

    // Apple usbmuxd plist Connect requires PortNumber in network byte order (htons).
    const uint16_t netPort = htons(devicePort);
    char reqBuf[512]{};
    std::snprintf(
        reqBuf, sizeof(reqBuf),
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
        "<plist version=\"1.0\">"
        "<dict>"
        "<key>MessageType</key><string>Connect</string>"
        "<key>DeviceID</key><integer>%u</integer>"
        "<key>PortNumber</key><integer>%u</integer>"
        "<key>ClientVersionString</key><string>iPadMirrorHost</string>"
        "<key>ProgName</key><string>ipad_mirror_host</string>"
        "</dict>"
        "</plist>",
        static_cast<unsigned>(deviceId),
        static_cast<unsigned>(netPort));

    std::string resp;
    if (!SendPlist(s, 2, reqBuf) || !RecvPlist(s, resp)) {
        closesocket(s);
        return INVALID_SOCKET;
    }

    std::string numStr;
    if (!ExtractXmlTagAfterKey(resp, 0, resp.size(), "Number", "integer", numStr) || numStr != "0") {
        closesocket(s);
        return INVALID_SOCKET;
    }

    // Connection upgraded to raw USB TCP tunnel to the iPad!
    return s;
}

} // namespace mirror
