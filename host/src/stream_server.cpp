#include "stream_server.hpp"
#include "protocol.hpp"
#include "usbmux_client.hpp"

#include <iphlpapi.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace mirror {

namespace {

bool IsTailscaleCgnatIPv4(const in_addr& addr) {
    // Tailscale uses 100.64.0.0/10 (RFC 6598): first octet 100, second octet 64..127
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&addr);
    return (b[0] == 100) && ((b[1] & 0xC0) == 64);
}

} // namespace

StreamServer::~StreamServer() {
    Stop();
}

std::vector<std::string> StreamServer::GetLocalIPv4Addresses() {
    std::vector<std::string> results;
    ULONG bufLen = 16 * 1024;
    std::vector<uint8_t> buffer(bufLen);

    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    ULONG ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                     nullptr, addrs, &bufLen);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(bufLen);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
        ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                   nullptr, addrs, &bufLen);
    }
    if (ret != NO_ERROR) {
        return results;
    }

    for (auto* adapter = addrs; adapter != nullptr; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp) {
            continue;
        }
        for (auto* uni = adapter->FirstUnicastAddress; uni != nullptr; uni = uni->Next) {
            if (!uni->Address.lpSockaddr || uni->Address.lpSockaddr->sa_family != AF_INET) {
                continue;
            }
            auto* sin = reinterpret_cast<sockaddr_in*>(uni->Address.lpSockaddr);
            char ipStr[INET_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET, &sin->sin_addr, ipStr, sizeof(ipStr))) {
                std::string ip(ipStr);
                if (ip != "127.0.0.1" && ip.rfind("169.254.", 0) != 0) {
                    if (std::find(results.begin(), results.end(), ip) == results.end()) {
                        results.push_back(ip);
                    }
                }
            }
        }
    }
    return results;
}

std::vector<std::string> StreamServer::GetTailscaleIPv4Addresses() {
    std::vector<std::string> results;
    for (const auto& ip : GetLocalIPv4Addresses()) {
        in_addr addr{};
        if (inet_pton(AF_INET, ip.c_str(), &addr) == 1 && IsTailscaleCgnatIPv4(addr)) {
            results.push_back(ip);
        }
    }
    return results;
}

bool StreamServer::AddListener(const std::string& ipStr) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        std::fprintf(stderr, "[NET] socket() failed: %d\n", WSAGetLastError());
        return false;
    }

    int reuse = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(streamPort_);
    if (ipStr == "0.0.0.0") {
        addr.sin_addr.s_addr = INADDR_ANY;
    } else if (inet_pton(AF_INET, ipStr.c_str(), &addr.sin_addr) != 1) {
        std::fprintf(stderr, "[NET] Invalid bind IP: %s\n", ipStr.c_str());
        closesocket(s);
        return false;
    }

    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        std::fprintf(stderr, "[NET] bind(%s:%u) failed: %d\n", ipStr.c_str(), streamPort_, WSAGetLastError());
        closesocket(s);
        return false;
    }

    if (listen(s, 4) == SOCKET_ERROR) {
        std::fprintf(stderr, "[NET] listen(%s:%u) failed: %d\n", ipStr.c_str(), streamPort_, WSAGetLastError());
        closesocket(s);
        return false;
    }

    listenSocks_.push_back(s);
    return true;
}

bool StreamServer::Start(uint16_t streamPort, uint16_t discoveryPort,
                         bool exposeLan, bool enableUsb, bool enableInput,
                         const std::string& bindIp,
                         RECT monitorRect,
                         uint32_t width, uint32_t height, uint32_t fps) {
    Stop();

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::fprintf(stderr, "[NET] WSAStartup failed.\n");
        return false;
    }
    wsaInitialized_ = true;

    streamPort_ = streamPort;
    discoveryPort_ = discoveryPort;
    enableInput_ = enableInput;
    inputInjector_.SetMonitorRect(monitorRect);
    width_.store(width);
    height_.store(height);
    fps_.store(fps);

    char hostBuf[256]{};
    if (gethostname(hostBuf, sizeof(hostBuf) - 1) == 0) {
        hostname_ = hostBuf;
    } else {
        hostname_ = "Windows-PC";
    }

    if (!bindIp.empty()) {
        if (!AddListener(bindIp)) {
            Stop();
            return false;
        }
        std::printf("[NET] Listening on explicit bind IP %s:%u\n", bindIp.c_str(), streamPort_);
    } else if (exposeLan) {
        if (!AddListener("0.0.0.0")) {
            Stop();
            return false;
        }
        std::printf("[NET] LAN TCP Server listening on 0.0.0.0:%u (UDP discovery: %u)\n",
                    streamPort_, discoveryPort_);
        for (const auto& ip : GetLocalIPv4Addresses()) {
            std::printf("[NET]   Connect from iPad -> %s:%u\n", ip.c_str(), streamPort_);
        }
    } else {
        // Safe default: bind ONLY to 127.0.0.1 + any active Tailscale private VPN IP (100.64.0.0/10).
        // Never exposes the public ISP modem IP!
        if (!AddListener("127.0.0.1")) {
            Stop();
            return false;
        }
        std::printf("[NET] Localhost bind active (127.0.0.1:%u)\n", streamPort_);

        auto tsIps = GetTailscaleIPv4Addresses();
        for (const auto& tsIp : tsIps) {
            if (AddListener(tsIp)) {
                std::printf("[VPN] Tailscale encrypted remote access active! Connect from iPad anywhere -> %s:%u\n",
                            tsIp.c_str(), streamPort_);
            }
        }
        if (tsIps.empty()) {
            std::printf("[VPN] Tailscale not detected yet (public IP stays closed for safety).\n");
        }
    }

    running_.store(true);
    acceptThread_ = std::thread(&StreamServer::AcceptLoop, this);
    inputThread_ = std::thread(&StreamServer::InputPollLoop, this);
    if (exposeLan && discoveryPort_ > 0) {
        discoveryThread_ = std::thread(&StreamServer::DiscoveryLoop, this);
    }
    if (enableUsb) {
        usbThread_ = std::thread(&StreamServer::UsbAutoConnectLoop, this);
        std::printf("[USB] Apple usbmuxd auto-connect active\n");
    }
    std::printf("[INPUT] Remote mouse/touch/keyboard control: %s\n", enableInput_ ? "ENABLED" : "DISABLED");
    return true;
}

void StreamServer::UpdateVideoParams(uint32_t width, uint32_t height, uint32_t fps, RECT monitorRect) {
    width_.store(width);
    height_.store(height);
    fps_.store(fps);
    inputInjector_.SetMonitorRect(monitorRect);

    std::lock_guard<std::mutex> lock(clientsMutex_);
    for (auto& c : clients_) {
        closesocket(c.sock);
    }
    clients_.clear();
    clientCount_.store(0);
}

bool StreamServer::RegisterClientSocket(SOCKET clientSock, const std::string& label, uint32_t usbDeviceId) {
    int nodelay = 1;
    setsockopt(clientSock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

    int sndBuf = (usbDeviceId != 0) ? (512 * 1024) : (256 * 1024);
    setsockopt(clientSock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndBuf), sizeof(sndBuf));

    DWORD sndTimeoutMs = 300;
    setsockopt(clientSock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sndTimeoutMs), sizeof(sndTimeoutMs));

    DWORD rcvTimeoutMs = 50;
    setsockopt(clientSock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcvTimeoutMs), sizeof(rcvTimeoutMs));

    StreamHeader hdr{};
    hdr.width = width_.load();
    hdr.height = height_.load();
    hdr.fps = fps_.load();

    uint8_t rawHdr[20]{};
    hdr.Serialize(rawHdr);
    if (!SendAll(clientSock, rawHdr, sizeof(rawHdr))) {
        closesocket(clientSock);
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        clients_.push_back(Client{clientSock, label, usbDeviceId, true});
        clientCount_.store(clients_.size());
    }
    idrRequested_.store(true);
    std::printf("[%s] iPad client connected: %s (forcing IDR keyframe)\n",
                usbDeviceId != 0 ? "USB" : "NET", label.c_str());
    std::fflush(stdout);
    return true;
}

void StreamServer::AcceptLoop() {
    while (running_.load()) {
        if (listenSocks_.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        fd_set readSet;
        FD_ZERO(&readSet);
        for (SOCKET ls : listenSocks_) {
            FD_SET(ls, &readSet);
        }

        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 200'000;

        int ready = select(0, &readSet, nullptr, nullptr, &tv);
        if (ready <= 0) {
            continue;
        }

        for (SOCKET ls : listenSocks_) {
            if (!FD_ISSET(ls, &readSet)) {
                continue;
            }
            sockaddr_in clientAddr{};
            int addrLen = sizeof(clientAddr);
            SOCKET clientSock = accept(ls, reinterpret_cast<sockaddr*>(&clientAddr), &addrLen);
            if (clientSock == INVALID_SOCKET) {
                continue;
            }

            char ipStr[INET_ADDRSTRLEN]{};
            inet_ntop(AF_INET, &clientAddr.sin_addr, ipStr, sizeof(ipStr));
            std::string remote = std::string(ipStr) + ":" + std::to_string(ntohs(clientAddr.sin_port));

            RegisterClientSocket(clientSock, remote, 0);
        }
    }
}

void StreamServer::UsbAutoConnectLoop() {
    bool loggedDetectedUsb = false;

    while (running_.load()) {
        auto devices = UsbmuxClient::ListUsbDevices();
        if (!devices.empty() && !loggedDetectedUsb) {
            std::printf("[USB] Detected %zu USB iPad/iOS device(s) via usbmuxd. Waiting for iPad Mirror app...\n",
                        devices.size());
            std::fflush(stdout);
            loggedDetectedUsb = true;
        } else if (devices.empty()) {
            loggedDetectedUsb = false;
        }

        for (const auto& dev : devices) {
            if (!running_.load()) break;

            bool alreadyConnected = false;
            {
                std::lock_guard<std::mutex> lock(clientsMutex_);
                for (const auto& c : clients_) {
                    if (c.usbDeviceId == dev.deviceId) {
                        alreadyConnected = true;
                        break;
                    }
                }
            }
            if (alreadyConnected) {
                continue;
            }

            SOCKET usbSock = UsbmuxClient::ConnectToDevice(dev.deviceId, streamPort_);
            if (usbSock != INVALID_SOCKET) {
                std::string label = "USB-Device#" + std::to_string(dev.deviceId);
                if (!dev.serialNumber.empty()) {
                    label += " (" + dev.serialNumber.substr(0, 8) + ")";
                }
                RegisterClientSocket(usbSock, label, dev.deviceId);
            }
        }

        for (int i = 0; i < 10 && running_.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

void StreamServer::DiscoveryLoop() {
    SOCKET udpSock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udpSock == INVALID_SOCKET) {
        return;
    }

    int broadcast = 1;
    setsockopt(udpSock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&broadcast), sizeof(broadcast));

    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_addr.s_addr = INADDR_BROADCAST;
    dest.sin_port = htons(discoveryPort_);

    while (running_.load()) {
        char payload[256]{};
        int len = std::snprintf(
            payload, sizeof(payload),
            "{\"magic\":\"IMIR\",\"name\":\"%s\",\"port\":%u,\"width\":%u,\"height\":%u,\"fps\":%u}",
            hostname_.c_str(),
            static_cast<unsigned>(streamPort_),
            static_cast<unsigned>(width_.load()),
            static_cast<unsigned>(height_.load()),
            static_cast<unsigned>(fps_.load()));

        if (len > 0) {
            sendto(udpSock, payload, len, 0, reinterpret_cast<sockaddr*>(&dest), sizeof(dest));
        }

        for (int i = 0; i < 10 && running_.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    closesocket(udpSock);
}

bool StreamServer::RecvExact(SOCKET sock, uint8_t* dst, size_t len) {
    size_t got = 0;
    while (got < len) {
        int n = recv(sock, reinterpret_cast<char*>(dst + got), static_cast<int>(len - got), 0);
        if (n <= 0) {
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

void StreamServer::DrainClientInputLocked(Client& client) {
    for (int iter = 0; iter < 64; ++iter) {
        u_long avail = 0;
        if (ioctlsocket(client.sock, FIONREAD, &avail) != 0 || avail < 4) {
            break;
        }

        uint8_t magicBuf[4]{};
        if (!RecvExact(client.sock, magicBuf, 4)) {
            break;
        }

        const uint32_t magic = ReadBE32(magicBuf);
        if (magic == kCmdIdrMagic) {
            idrRequested_.store(true);
            client.waitingForKeyframe = true;
            continue;
        }

        // All input commands are 8 bytes total (4-byte magic + 4-byte payload)
        if (magic == kCmdMovMagic || magic == kCmdRelMagic || magic == kCmdBtnMagic ||
            magic == kCmdWhlMagic || magic == kCmdKeyMagic || magic == kCmdTxtMagic) {
            uint8_t payload[4]{};
            if (!RecvExact(client.sock, payload, 4)) {
                break;
            }
            if (!enableInput_) {
                continue;
            }

            if (magic == kCmdMovMagic) {
                uint16_t nx = ReadBE16(payload + 0);
                uint16_t ny = ReadBE16(payload + 2);
                inputInjector_.MoveMouseNormalized(nx, ny);
            } else if (magic == kCmdRelMagic) {
                int16_t dx = static_cast<int16_t>(ReadBE16(payload + 0));
                int16_t dy = static_cast<int16_t>(ReadBE16(payload + 2));
                inputInjector_.MoveMouseRelative(dx, dy);
            } else if (magic == kCmdBtnMagic) {
                inputInjector_.MouseButton(payload[0], payload[1] != 0);
            } else if (magic == kCmdWhlMagic) {
                int16_t dx = static_cast<int16_t>(ReadBE16(payload + 0));
                int16_t dy = static_cast<int16_t>(ReadBE16(payload + 2));
                inputInjector_.MouseWheel(dx, dy);
            } else if (magic == kCmdKeyMagic) {
                uint16_t vk = ReadBE16(payload + 0);
                bool down = (payload[2] != 0);
                inputInjector_.KeyEvent(vk, down);
            } else if (magic == kCmdTxtMagic) {
                uint16_t utf16 = ReadBE16(payload + 0);
                inputInjector_.UnicodeChar(utf16);
            }
        }
    }
}

void StreamServer::InputPollLoop() {
    while (running_.load()) {
        {
            std::lock_guard<std::mutex> lock(clientsMutex_);
            for (auto& c : clients_) {
                DrainClientInputLocked(c);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

bool StreamServer::SendAll(SOCKET sock, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(sock, reinterpret_cast<const char*>(data + sent),
                     static_cast<int>(len - sent), 0);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

void StreamServer::BroadcastFrame(const uint8_t* data, size_t size, uint64_t timestampUs, bool isKeyframe) {
    std::lock_guard<std::mutex> lock(clientsMutex_);
    if (clients_.empty()) {
        return;
    }

    FrameHeader fhdr{};
    fhdr.flags = isKeyframe ? kFrameFlagKeyframe : 0u;
    fhdr.timestampUs = timestampUs;
    fhdr.payloadSize = static_cast<uint32_t>(size);

    uint8_t rawHdr[20]{};
    fhdr.Serialize(rawHdr);

    for (auto it = clients_.begin(); it != clients_.end();) {
        if (it->waitingForKeyframe) {
            if (!isKeyframe) {
                ++it;
                continue;
            }
            it->waitingForKeyframe = false;
        }

        bool ok = SendAll(it->sock, rawHdr, sizeof(rawHdr)) && SendAll(it->sock, data, size);
        if (!ok) {
            std::printf("[%s] Client disconnected: %s\n",
                        it->usbDeviceId != 0 ? "USB" : "NET", it->remoteAddr.c_str());
            std::fflush(stdout);
            closesocket(it->sock);
            it = clients_.erase(it);
        } else {
            ++it;
        }
    }
    clientCount_.store(clients_.size());
}

void StreamServer::BroadcastAudio(const uint8_t* pcm16Data, size_t size, uint32_t sampleRate,
                                  uint8_t channels, uint64_t timestampUs) {
    if (!pcm16Data || size == 0 || clientCount_.load() == 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(clientsMutex_);
    if (clients_.empty()) {
        return;
    }

    AudioHeader ahdr{};
    ahdr.sampleRate = sampleRate;
    ahdr.channels = channels;
    ahdr.timestampUs = timestampUs;
    ahdr.payloadSize = static_cast<uint32_t>(size);

    uint8_t rawHdr[20]{};
    ahdr.Serialize(rawHdr);

    for (auto it = clients_.begin(); it != clients_.end();) {
        // Wait until client has locked onto its first video IDR frame before streaming audio
        if (it->waitingForKeyframe) {
            ++it;
            continue;
        }

        bool ok = SendAll(it->sock, rawHdr, sizeof(rawHdr)) && SendAll(it->sock, pcm16Data, size);
        if (!ok) {
            std::printf("[%s] Client disconnected: %s\n",
                        it->usbDeviceId != 0 ? "USB" : "NET", it->remoteAddr.c_str());
            std::fflush(stdout);
            closesocket(it->sock);
            it = clients_.erase(it);
        } else {
            ++it;
        }
    }
    clientCount_.store(clients_.size());
}

bool StreamServer::HasClients() const {
    return clientCount_.load() > 0;
}

size_t StreamServer::GetClientCount() const {
    return clientCount_.load();
}

bool StreamServer::ConsumeIdrRequest() {
    return idrRequested_.exchange(false);
}

void StreamServer::Stop() {
    running_.store(false);

    for (SOCKET ls : listenSocks_) {
        if (ls != INVALID_SOCKET) {
            closesocket(ls);
        }
    }
    listenSocks_.clear();

    if (acceptThread_.joinable()) {
        acceptThread_.join();
    }
    if (inputThread_.joinable()) {
        inputThread_.join();
    }
    if (discoveryThread_.joinable()) {
        discoveryThread_.join();
    }
    if (usbThread_.joinable()) {
        usbThread_.join();
    }

    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        for (auto& c : clients_) {
            closesocket(c.sock);
        }
        clients_.clear();
        clientCount_.store(0);
    }

    if (wsaInitialized_) {
        WSACleanup();
        wsaInitialized_ = false;
    }
}

} // namespace mirror
