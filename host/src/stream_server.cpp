#include "stream_server.hpp"
#include "protocol.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>

namespace mirror {

StreamServer::~StreamServer() {
    Stop();
}

std::vector<std::string> StreamServer::GetLocalIPv4Addresses() {
    std::vector<std::string> results;
    char hostBuf[256]{};
    if (gethostname(hostBuf, sizeof(hostBuf) - 1) != 0) {
        return results;
    }

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* res = nullptr;
    if (getaddrinfo(hostBuf, nullptr, &hints, &res) != 0 || !res) {
        return results;
    }

    for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
        auto* addr = reinterpret_cast<sockaddr_in*>(p->ai_addr);
        char ipStr[INET_ADDRSTRLEN]{};
        if (inet_ntop(AF_INET, &addr->sin_addr, ipStr, sizeof(ipStr))) {
            std::string ip(ipStr);
            if (ip != "127.0.0.1") {
                results.push_back(ip);
            }
        }
    }
    freeaddrinfo(res);
    return results;
}

bool StreamServer::Start(uint16_t streamPort, uint16_t discoveryPort,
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
    width_.store(width);
    height_.store(height);
    fps_.store(fps);

    char hostBuf[256]{};
    if (gethostname(hostBuf, sizeof(hostBuf) - 1) == 0) {
        hostname_ = hostBuf;
    } else {
        hostname_ = "Windows-PC";
    }

    listenSock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock_ == INVALID_SOCKET) {
        std::fprintf(stderr, "[NET] socket() failed: %d\n", WSAGetLastError());
        Stop();
        return false;
    }

    int reuse = 1;
    setsockopt(listenSock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(streamPort_);

    if (bind(listenSock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        std::fprintf(stderr, "[NET] bind(port %u) failed: %d\n", streamPort_, WSAGetLastError());
        Stop();
        return false;
    }

    if (listen(listenSock_, 4) == SOCKET_ERROR) {
        std::fprintf(stderr, "[NET] listen() failed: %d\n", WSAGetLastError());
        Stop();
        return false;
    }

    running_.store(true);
    acceptThread_ = std::thread(&StreamServer::AcceptLoop, this);
    if (discoveryPort_ > 0) {
        discoveryThread_ = std::thread(&StreamServer::DiscoveryLoop, this);
    }

    std::printf("[NET] TCP Stream Server listening on port %u (UDP discovery beacon: %u)\n",
                streamPort_, discoveryPort_);
    auto ips = GetLocalIPv4Addresses();
    for (const auto& ip : ips) {
        std::printf("[NET]   Connect from iPad -> %s:%u\n", ip.c_str(), streamPort_);
    }
    return true;
}

void StreamServer::UpdateVideoParams(uint32_t width, uint32_t height, uint32_t fps) {
    width_.store(width);
    height_.store(height);
    fps_.store(fps);

    // Drop existing clients so they reconnect cleanly with the updated StreamHeader.
    std::lock_guard<std::mutex> lock(clientsMutex_);
    for (auto& c : clients_) {
        closesocket(c.sock);
    }
    clients_.clear();
    clientCount_.store(0);
}

void StreamServer::AcceptLoop() {
    while (running_.load()) {
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(listenSock_, &readSet);

        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 200'000; // 200ms poll for clean shutdown

        int ready = select(0, &readSet, nullptr, nullptr, &tv);
        if (ready <= 0) {
            continue;
        }

        sockaddr_in clientAddr{};
        int addrLen = sizeof(clientAddr);
        SOCKET clientSock = accept(listenSock_, reinterpret_cast<sockaddr*>(&clientAddr), &addrLen);
        if (clientSock == INVALID_SOCKET) {
            continue;
        }

        // Low-latency socket tuning
        int nodelay = 1;
        setsockopt(clientSock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

        int sndBuf = 256 * 1024;
        setsockopt(clientSock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndBuf), sizeof(sndBuf));

        DWORD sndTimeoutMs = 150;
        setsockopt(clientSock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sndTimeoutMs), sizeof(sndTimeoutMs));

        char ipStr[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &clientAddr.sin_addr, ipStr, sizeof(ipStr));
        std::string remote = std::string(ipStr) + ":" + std::to_string(ntohs(clientAddr.sin_port));

        StreamHeader hdr{};
        hdr.width = width_.load();
        hdr.height = height_.load();
        hdr.fps = fps_.load();

        uint8_t rawHdr[20]{};
        hdr.Serialize(rawHdr);
        if (!SendAll(clientSock, rawHdr, sizeof(rawHdr))) {
            closesocket(clientSock);
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(clientsMutex_);
            clients_.push_back(Client{clientSock, remote, true});
            clientCount_.store(clients_.size());
        }
        idrRequested_.store(true);
        std::printf("[NET] iPad client connected: %s (forcing IDR keyframe)\n", remote.c_str());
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

void StreamServer::PollClientCommandsLocked() {
    for (auto& c : clients_) {
        u_long avail = 0;
        if (ioctlsocket(c.sock, FIONREAD, &avail) == 0 && avail >= 4) {
            uint8_t cmd[4]{};
            int n = recv(c.sock, reinterpret_cast<char*>(cmd), 4, 0);
            if (n == 4 && ReadBE32(cmd) == kCmdIdrMagic) {
                idrRequested_.store(true);
                c.waitingForKeyframe = true;
            }
        }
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

    PollClientCommandsLocked();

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
            std::printf("[NET] Client disconnected: %s\n", it->remoteAddr.c_str());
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

    if (listenSock_ != INVALID_SOCKET) {
        closesocket(listenSock_);
        listenSock_ = INVALID_SOCKET;
    }

    if (acceptThread_.joinable()) {
        acceptThread_.join();
    }
    if (discoveryThread_.joinable()) {
        discoveryThread_.join();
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
