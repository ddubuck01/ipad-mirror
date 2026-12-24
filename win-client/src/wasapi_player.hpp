#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>

namespace mirror {

// Low-latency WASAPI PCM16 audio renderer with automatic sample-rate conversion
// and anti-drift buffer capping.
class WasapiAudioPlayer {
public:
    ~WasapiAudioPlayer();

    void Start();
    void Stop();

    void SetMuted(bool muted);
    bool IsMuted() const { return muted_.load(); }

    void EnqueuePCM16(const uint8_t* data, size_t bytes, uint32_t sampleRate, uint8_t channels);

private:
    void PlaybackLoop();

    std::atomic<bool> running_{false};
    std::atomic<bool> muted_{false};
    std::thread thread_;

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<uint8_t> pcmQueue_;
    uint32_t sampleRate_ = 0;
    uint8_t channels_ = 0;
};

} // namespace mirror
