#pragma once

#include <winsock2.h>
#include <cstdint>
#include <string>
#include <vector>

namespace mirror {

struct UsbDeviceInfo {
    uint32_t deviceId = 0;
    std::string serialNumber;
};

// Native Windows client for Apple Mobile Device Service (usbmuxd on 127.0.0.1:27015).
// Enables zero-Wi-Fi, zero-firewall, ultra-low-latency direct USB TCP tunneling to iPadOS.
class UsbmuxClient {
public:
    static constexpr uint16_t kUsbmuxPort = 27015;

    // Returns currently attached iOS/iPadOS devices connected over physical USB.
    static std::vector<UsbDeviceInfo> ListUsbDevices();

    // Opens a raw TCP tunnel over USB to `devicePort` on the specified iPad DeviceID.
    // Returns INVALID_SOCKET if the iPad app is not listening yet or connection fails.
    static SOCKET ConnectToDevice(uint32_t deviceId, uint16_t devicePort);
};

} // namespace mirror
