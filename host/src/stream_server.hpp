#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "input_injector.hpp"

namespace mirror {

class StreamServer {
public:
    StreamServer() = default;
    ~StreamServer();

    StreamServer(const StreamServer&) = delete;
    StreamServer& operator=(const StreamServer&) = delete;

    // bindIp: optional explicit IPv4 to bind (e.g. Tailscale 100.x.x.x).
    // When exposeLan=false and bindIp is empty: safely binds ONLY to 127.0.0.1 + any active
    // Tailscale (100.64.0.0/10) interface, never exposing the public modem IP!
    bool Start(uint16_t streamPort, uint16_t discoveryPort,
               bool exposeLan, bool enableUsb, bool enableInput,
               const std::string& bindIp,
               RECT monitorRect,
               uint32_t width, uint32_t height, uint32_t fps);

    void UpdateVideoParams(uint32_t width, uint32_t height, uint32_t fps, RECT monitorRect);

    void BroadcastFrame(const uint8_t* data, size_t size, uint64_t timestampUs, bool isKeyframe);
    void BroadcastAudio(const uint8_t* pcm16Data, size_t size, uint32_t sampleRate,
                        uint8_t channels, uint64_t timestampUs);

    bool HasClients() const;
    size_t GetClientCount() const;
    bool ConsumeIdrRequest();
    void RequestIdr() { idrRequested_.store(true); }

    void Stop();

    static std::vector<std::string> GetLocalIPv4Addresses();
    static std::vector<std::string> GetTailscaleIPv4Addresses();

private:
    struct Client {
        SOCKET sock = INVALID_SOCKET;
        std::string remoteAddr;
        uint32_t usbDeviceId = 0;
        bool waitingForKeyframe = true;
    };

    bool AddListener(const std::string& ipStr);
    void AcceptLoop();
    void DiscoveryLoop();
    void UsbAutoConnectLoop();
    void InputPollLoop();
    bool RegisterClientSocket(SOCKET clientSock, const std::string& label, uint32_t usbDeviceId);
    void DrainClientInputLocked(Client& client);
    static bool SendAll(SOCKET sock, const uint8_t* data, size_t len);
    static bool RecvExact(SOCKET sock, uint8_t* dst, size_t len);

    bool wsaInitialized_ = false;
    std::vector<SOCKET> listenSocks_;
    uint16_t streamPort_ = 9876;
    uint16_t discoveryPort_ = 9877;
    bool enableInput_ = true;

    InputInjector inputInjector_;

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
    std::thread inputThread_;

    mutable std::mutex clientsMutex_;
    std::vector<Client> clients_;
};

} // namespace mirror
