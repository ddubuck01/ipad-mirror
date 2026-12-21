#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mirror {

struct DiscoveredHost {
    std::wstring name;
    std::wstring ip;
    uint16_t port = 9876;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;
    std::chrono::steady_clock::time_point lastSeen;
};

class HostDiscovery {
public:
    using UpdateCallback = std::function<void()>;

    ~HostDiscovery();

    void Start(uint16_t discoveryPort, UpdateCallback onUpdate);
    void Stop();

    std::vector<DiscoveredHost> Snapshot() const;

private:
    void ListenLoop(uint16_t discoveryPort);

    std::atomic<bool> running_{false};
    std::thread thread_;
    UpdateCallback onUpdate_;
    mutable std::mutex mutex_;
    std::vector<DiscoveredHost> hosts_;
};

} // namespace mirror
