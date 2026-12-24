#include "stream_client.hpp"

#include <ws2tcpip.h>

#include <chrono>
#include <vector>

#include "protocol.hpp"

namespace mirror {

namespace {

SOCKET ConnectWithTimeout(const std::wstring& host, uint16_t port, int timeoutMs,
                          const std::atomic<bool>& stopRequested, std::wstring& errOut) {
    ADDRINFOW hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    std::wstring portStr = std::to_wstring(port);
    ADDRINFOW* res = nullptr;
    int gai = GetAddrInfoW(host.c_str(), portStr.c_str(), &hints, &res);
    if (gai != 0 || !res) {
        errOut = L"호스트 주소를 찾을 수 없습니다: " + host;
        return INVALID_SOCKET;
    }

    SOCKET connected = INVALID_SOCKET;
    for (ADDRINFOW* p = res; p != nullptr && !stopRequested.load(); p = p->ai_next) {
        SOCKET s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s == INVALID_SOCKET) {
            continue;
        }

        u_long nonBlocking = 1;
        ioctlsocket(s, FIONBIO, &nonBlocking);

        int rc = connect(s, p->ai_addr, static_cast<int>(p->ai_addrlen));
        if (rc == SOCKET_ERROR) {
            int wsaErr = WSAGetLastError();
            if (wsaErr != WSAEWOULDBLOCK && wsaErr != WSAEINPROGRESS) {
                closesocket(s);
                continue;
            }

            int waitedMs = 0;
            bool ok = false;
            while (waitedMs < timeoutMs && !stopRequested.load()) {
                fd_set writeSet, exceptSet;
                FD_ZERO(&writeSet);
                FD_ZERO(&exceptSet);
                FD_SET(s, &writeSet);
                FD_SET(s, &exceptSet);

                timeval tv{};
                tv.tv_sec = 0;
                tv.tv_usec = 100'000; // 100ms slice for responsive cancel

                int sel = select(0, nullptr, &writeSet, &exceptSet, &tv);
                if (sel > 0) {
                    int soErr = 0;
                    int optLen = sizeof(soErr);
                    getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &optLen);
                    if (soErr == 0 && FD_ISSET(s, &writeSet)) {
                        ok = true;
                    }
                    break;
                }
                waitedMs += 100;
            }

            if (!ok) {
                closesocket(s);
                continue;
            }
        }

        u_long blocking = 0;
        ioctlsocket(s, FIONBIO, &blocking);
        connected = s;
        break;
    }

    FreeAddrInfoW(res);

    if (connected == INVALID_SOCKET && errOut.empty()) {
        errOut = stopRequested.load()
                     ? L"연결이 취소되었습니다."
                     : (L"데스크탑에 연결할 수 없습니다 (" + host + L":" + portStr +
                        L"). Tailscale 연결과 호스트 실행 상태를 확인해 주세요.");
    }
    return connected;
}

} // namespace

StreamClient::~StreamClient() {
    Disconnect();
}

bool StreamClient::Connect(HWND videoHwnd, const std::wstring& host, uint16_t port,
                           bool audioMuted, StreamClientCallbacks callbacks) {
    Disconnect();

    callbacks_ = std::move(callbacks);
    audio_.SetMuted(audioMuted);
    stopRequested_.store(false);
    running_.store(true);
    streaming_.store(false);

    workerThread_ = std::thread(&StreamClient::WorkerLoop, this, videoHwnd, host, port);
    return true;
}

void StreamClient::Disconnect() {
    stopRequested_.store(true);
    running_.store(false);
    streaming_.store(false);
    CloseSocket();

    if (workerThread_.joinable()) {
        workerThread_.join();
    }
    audio_.Stop();
    video_.Shutdown();
}

void StreamClient::CloseSocket() {
    std::lock_guard<std::mutex> lock(sockMutex_);
    if (sock_ != INVALID_SOCKET) {
        shutdown(sock_, SD_BOTH);
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
    }
}

void StreamClient::ResizeVideo(uint32_t width, uint32_t height) {
    video_.Resize(width, height);
}

void StreamClient::SetFillScreen(bool fill) {
    video_.SetFillScreen(fill);
}

bool StreamClient::IsFillScreen() const {
    return video_.IsFillScreen();
}

bool StreamClient::MapClientPointToNormalized(int clientX, int clientY, uint16_t& normX, uint16_t& normY) const {
    return video_.MapClientPointToNormalized(clientX, clientY, normX, normY);
}

void StreamClient::SetAudioMuted(bool muted) {
    audio_.SetMuted(muted);
}

bool StreamClient::IsAudioMuted() const {
    return audio_.IsMuted();
}

void StreamClient::RequestKeyframe() {
    auto pkt = MakeIdrPacket();
    SendRaw(pkt.data(), pkt.size());
}

void StreamClient::SendMouseMove(uint16_t normX, uint16_t normY) {
    auto pkt = MakeMouseMovePacket(normX, normY);
    SendRaw(pkt.data(), pkt.size());
}

void StreamClient::SendMouseButton(uint8_t button, bool isDown) {
    auto pkt = MakeMouseButtonPacket(button, isDown);
    SendRaw(pkt.data(), pkt.size());
}

void StreamClient::SendMouseWheel(int16_t dx, int16_t dy) {
    auto pkt = MakeMouseWheelPacket(dx, dy);
    SendRaw(pkt.data(), pkt.size());
}

void StreamClient::SendKeyEvent(uint16_t vkCode, bool isDown) {
    auto pkt = MakeKeyEventPacket(vkCode, isDown);
    SendRaw(pkt.data(), pkt.size());
}

void StreamClient::SendRaw(const uint8_t* data, size_t len) {
    if (!streaming_.load() || !data || len == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(sockMutex_);
    if (sock_ == INVALID_SOCKET) {
        return;
    }
    size_t sent = 0;
    while (sent < len) {
        int n = send(sock_, reinterpret_cast<const char*>(data + sent),
                     static_cast<int>(len - sent), 0);
        if (n <= 0) {
            break;
        }
        sent += static_cast<size_t>(n);
    }
}

bool StreamClient::RecvExact(SOCKET sock, uint8_t* dst, size_t len) {
    size_t got = 0;
    while (got < len && !stopRequested_.load()) {
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(sock, &readSet);

        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 200'000; // 200ms poll so idle desktop screens never time out

        int ready = select(0, &readSet, nullptr, nullptr, &tv);
        if (ready < 0) {
            return false;
        }
        if (ready == 0) {
            continue;
        }

        int n = recv(sock, reinterpret_cast<char*>(dst + got), static_cast<int>(len - got), 0);
        if (n <= 0) {
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return got == len && !stopRequested_.load();
}

void StreamClient::WorkerLoop(HWND videoHwnd, std::wstring host, uint16_t port) {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needUninit = SUCCEEDED(hrCom);

    std::wstring disconnectReason;

    SOCKET sock = ConnectWithTimeout(host, port, 5000, stopRequested_, disconnectReason);
    if (sock != INVALID_SOCKET) {
        int nodelay = 1;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

        int rcvBuf = 512 * 1024;
        setsockopt(sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvBuf), sizeof(rcvBuf));

        int keepAlive = 1;
        setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&keepAlive), sizeof(keepAlive));

        DWORD sndTimeoutMs = 300;
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sndTimeoutMs), sizeof(sndTimeoutMs));

        {
            std::lock_guard<std::mutex> lock(sockMutex_);
            sock_ = sock;
        }

        uint8_t rawStreamHdr[kStreamHeaderSize]{};
        StreamHeader streamHdr{};
        if (!RecvExact(sock, rawStreamHdr, sizeof(rawStreamHdr))) {
            if (!stopRequested_.load()) {
                disconnectReason = L"스트림 헤더 수신 실패 (호스트 연결이 종료되었습니다).";
            }
        } else if (!StreamHeader::Parse(rawStreamHdr, streamHdr)) {
            disconnectReason = L"잘못된 스트림 헤더입니다 (호스트 버전을 확인해 주세요).";
        } else if (!video_.Initialize(videoHwnd, streamHdr.width, streamHdr.height, streamHdr.fps)) {
            disconnectReason = L"H.264 디코더 / Direct3D 11 초기화에 실패했습니다.";
        } else {
            video_.ClearBlack();
            audio_.Start();
            streaming_.store(true);

            if (callbacks_.onStreaming) {
                callbacks_.onStreaming(streamHdr.width, streamHdr.height, streamHdr.fps,
                                       video_.IsHardwareAccelerated());
            }

            std::vector<uint8_t> payload;
            payload.reserve(512 * 1024);

            auto lastStatsTime = std::chrono::steady_clock::now();
            uint64_t framesInWindow = 0;
            uint64_t bytesInWindow = 0;

            while (!stopRequested_.load()) {
                uint8_t rawPktHdr[kPacketHeaderSize]{};
                if (!RecvExact(sock, rawPktHdr, sizeof(rawPktHdr))) {
                    if (!stopRequested_.load()) {
                        disconnectReason = L"호스트와의 연결이 종료되었습니다.";
                    }
                    break;
                }

                PacketHeader pktHdr{};
                if (!PacketHeader::Parse(rawPktHdr, pktHdr)) {
                    disconnectReason = L"스트림 패킷 동기화 오류가 발생했습니다.";
                    break;
                }

                payload.resize(pktHdr.payloadSize);
                if (!RecvExact(sock, payload.data(), payload.size())) {
                    if (!stopRequested_.load()) {
                        disconnectReason = L"스트림 수신 중 연결이 끊어졌습니다.";
                    }
                    break;
                }

                bytesInWindow += payload.size();

                if (pktHdr.kind == PacketKind::Video) {
                    ++framesInWindow;
                    if (!video_.DecodeAndPresent(payload.data(), payload.size(),
                                                 pktHdr.timestampUs, pktHdr.IsKeyframe())) {
                        RequestKeyframe();
                    }
                } else if (pktHdr.kind == PacketKind::Audio) {
                    audio_.EnqueuePCM16(payload.data(), payload.size(),
                                        pktHdr.AudioSampleRate(), pktHdr.AudioChannels());
                }

                auto now = std::chrono::steady_clock::now();
                auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastStatsTime).count();
                if (elapsedMs >= 1000) {
                    const double secs = static_cast<double>(elapsedMs) / 1000.0;
                    const double fps = static_cast<double>(framesInWindow) / secs;
                    const double mbps = (static_cast<double>(bytesInWindow) * 8.0) / (secs * 1'000'000.0);
                    framesInWindow = 0;
                    bytesInWindow = 0;
                    lastStatsTime = now;
                    if (callbacks_.onStats) {
                        callbacks_.onStats(fps, mbps);
                    }
                }
            }
        }
    }

    streaming_.store(false);
    audio_.Stop();
    video_.Shutdown();
    CloseSocket();
    running_.store(false);

    if (needUninit) {
        CoUninitialize();
    }

    if (callbacks_.onDisconnected) {
        callbacks_.onDisconnected(disconnectReason);
    }
}

} // namespace mirror
