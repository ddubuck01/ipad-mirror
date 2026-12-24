#pragma once

#include <winsock2.h>
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "video_pipeline.hpp"
#include "wasapi_player.hpp"

namespace mirror {

struct StreamClientCallbacks {
    std::function<void(uint32_t width, uint32_t height, uint32_t fps, bool hwAccel)> onStreaming;
    std::function<void(double fps, double mbps)> onStats;
    std::function<void(const std::wstring& reason)> onDisconnected;
};

class StreamClient {
public:
    ~StreamClient();

    bool Connect(HWND videoHwnd, const std::wstring& host, uint16_t port,
                 bool audioMuted, StreamClientCallbacks callbacks);
    void Disconnect();

    bool IsRunning() const { return running_.load(); }
    bool IsStreaming() const { return streaming_.load(); }

    void ResizeVideo(uint32_t width, uint32_t height);
    void SetFillScreen(bool fill);
    bool IsFillScreen() const;
    bool MapClientPointToNormalized(int clientX, int clientY, uint16_t& normX, uint16_t& normY) const;

    void SetAudioMuted(bool muted);
    bool IsAudioMuted() const;

    void RequestKeyframe();
    void SendMouseMove(uint16_t normX, uint16_t normY);
    void SendMouseButton(uint8_t button, bool isDown);
    void SendMouseWheel(int16_t dx, int16_t dy);
    void SendKeyEvent(uint16_t vkCode, bool isDown);

private:
    void WorkerLoop(HWND videoHwnd, std::wstring host, uint16_t port);
    bool RecvExact(SOCKET sock, uint8_t* dst, size_t len);
    void SendRaw(const uint8_t* data, size_t len);
    void CloseSocket();

    std::atomic<bool> running_{false};
    std::atomic<bool> streaming_{false};
    std::atomic<bool> stopRequested_{false};
    std::thread workerThread_;

    std::mutex sockMutex_;
    SOCKET sock_ = INVALID_SOCKET;

    StreamClientCallbacks callbacks_;
    VideoPipeline video_;
    WasapiAudioPlayer audio_;
};

} // namespace mirror
