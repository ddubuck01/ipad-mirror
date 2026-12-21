#include "host_discovery.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace mirror {

namespace {

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

bool ExtractJsonString(const std::string& json, const char* key, std::string& out) {
    std::string needle = std::string("\"") + key + "\":\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos += needle.size();
    size_t end = json.find('"', pos);
    if (end == std::string::npos) return false;
    out = json.substr(pos, end - pos);
    return true;
}

bool ExtractJsonUint(const std::string& json, const char* key, uint32_t& out) {
    std::string needle = std::string("\"") + key + "\":";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    if (pos >= json.size() || json[pos] < '0' || json[pos] > '9') return false;
    out = static_cast<uint32_t>(std::strtoul(json.c_str() + pos, nullptr, 10));
    return true;
}

} // namespace

HostDiscovery::~HostDiscovery() {
    Stop();
}

void HostDiscovery::Start(uint16_t discoveryPort, UpdateCallback onUpdate) {
    Stop();
    onUpdate_ = std::move(onUpdate);
    running_.store(true);
    thread_ = std::thread(&HostDiscovery::ListenLoop, this, discoveryPort);
}

void HostDiscovery::Stop() {
    running_.store(false);
    if (thread_.joinable()) {
        thread_.join();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    hosts_.clear();
}

std::vector<DiscoveredHost> HostDiscovery::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return hosts_;
}

void HostDiscovery::ListenLoop(uint16_t discoveryPort) {
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        return;
    }

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(discoveryPort);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        closesocket(sock);
        return;
    }

    auto lastPrune = std::chrono::steady_clock::now();

    while (running_.load()) {
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(sock, &readSet);

        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 250'000;

        int ready = select(0, &readSet, nullptr, nullptr, &tv);
        bool changed = false;

        if (ready > 0 && FD_ISSET(sock, &readSet)) {
            char buf[1024]{};
            sockaddr_in sender{};
            int senderLen = sizeof(sender);
            int n = recvfrom(sock, buf, sizeof(buf) - 1, 0,
                             reinterpret_cast<sockaddr*>(&sender), &senderLen);
            if (n > 0) {
                std::string payload(buf, static_cast<size_t>(n));
                std::string magic, name;
                uint32_t port = 0, width = 0, height = 0, fps = 0;
                if (ExtractJsonString(payload, "magic", magic) && magic == "IMIR" &&
                    ExtractJsonString(payload, "name", name) &&
                    ExtractJsonUint(payload, "port", port) && port > 0 && port <= 65535) {
                    ExtractJsonUint(payload, "width", width);
                    ExtractJsonUint(payload, "height", height);
                    ExtractJsonUint(payload, "fps", fps);

                    char ipStr[INET_ADDRSTRLEN]{};
                    if (inet_ntop(AF_INET, &sender.sin_addr, ipStr, sizeof(ipStr))) {
                        DiscoveredHost h{};
                        h.name = Utf8ToWide(name);
                        h.ip = Utf8ToWide(ipStr);
                        h.port = static_cast<uint16_t>(port);
                        h.width = width;
                        h.height = height;
                        h.fps = fps;
                        h.lastSeen = std::chrono::steady_clock::now();

                        std::lock_guard<std::mutex> lock(mutex_);
                        auto it = std::find_if(hosts_.begin(), hosts_.end(), [&](const DiscoveredHost& e) {
                            return e.ip == h.ip && e.port == h.port;
                        });
                        if (it != hosts_.end()) {
                            if (it->name != h.name || it->width != h.width || it->height != h.height || it->fps != h.fps) {
                                changed = true;
                            }
                            *it = std::move(h);
                        } else {
                            hosts_.push_back(std::move(h));
                            changed = true;
                        }
                    }
                }
            }
        }

        auto now = std::chrono::steady_clock::now();
        if (now - lastPrune >= std::chrono::seconds(2)) {
            lastPrune = now;
            std::lock_guard<std::mutex> lock(mutex_);
            size_t before = hosts_.size();
            hosts_.erase(std::remove_if(hosts_.begin(), hosts_.end(), [&](const DiscoveredHost& e) {
                return (now - e.lastSeen) > std::chrono::seconds(5);
            }), hosts_.end());
            if (hosts_.size() != before) {
                changed = true;
            }
        }

        if (changed && onUpdate_) {
            onUpdate_();
        }
    }

    closesocket(sock);
}

} // namespace mirror
