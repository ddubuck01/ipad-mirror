#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mirror {

class StreamServer {
public:
    StreamServer() = default;
    ~StreamServer();

    StreamServer(const StreamServer&) = delete;
    StreamServer& operator=(const StreamServer&) = delete;

    bool Start(uint16_t streamPort, uint16_t discoveryPort,
               bool exposeLan, bool enableUsb,
               uint32_t width, uint32_t height, uint32_t fps);

    // Updates stream metadata if desktop resolution changes (reconnects clients cleanly).
    void UpdateVideoParams(uint32_t width, uint32_t height, uint32_t fps);

    // Broadcasts one encoded H.264 Annex-B frame to all connected iPad clients.
    void BroadcastFrame(const uint8_t* data, size_t size, uint64_t timestampUs, bool isKeyframe);

    // Returns true if any client is currently connected.
    bool HasClients() const;
    size_t GetClientCount() const;

    // Atomically consumes a pending IDR keyframe request (from new client connect or IDR1 command).
    bool ConsumeIdrRequest();

    void Stop();

    static std::vector<std::string> GetLocalIPv4Addresses();

private:
    struct Client {
        SOCKET sock = INVALID_SOCKET;
        std::string remoteAddr;
        uint32_t usbDeviceId = 0; // Non-zero when connected via Apple usbmuxd USB tunnel
        bool waitingForKeyframe = true;
    };

    void AcceptLoop();
    void DiscoveryLoop();
    void UsbAutoConnectLoop();
    bool RegisterClientSocket(SOCKET clientSock, const std::string& label, uint32_t usbDeviceId);
    void PollClientCommandsLocked();
    static bool SendAll(SOCKET sock, const uint8_t* data, size_t len);

    bool wsaInitialized_ = false;
    SOCKET listenSock_ = INVALID_SOCKET;
    uint16_t streamPort_ = 9876;
    uint16_t discoveryPort_ = 9877;

    std::atomic<uint32_t> width_{0};
    std::atomic<uint32_t> height_{0};
    std::atomic<uint32_t> fps_{60};
    std::atomic<bool> running_{false};
    std::atomic<bool> idrRequested_{false};
    std::atomic<size_t> clientCount_{0};

    std::string hostname_;
    std::thread acceptThread_;
    std::thread discoveryThread_;
    std::thread usbThread_;

    mutable std::mutex clientsMutex_;
    std::vector<Client> clients_;
};

} // namespace mirror
