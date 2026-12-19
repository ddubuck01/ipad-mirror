#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>

namespace mirror {

// Captures Windows system playback audio via WASAPI Loopback (zero-dependency)
// and delivers low-latency 16-bit LE interleaved PCM chunks.
class WasapiAudioCapture {
public:
    using AudioCallback = std::function<void(const uint8_t* pcm16Data, size_t byteLen,
                                             uint32_t sampleRate, uint8_t channels)>;

    WasapiAudioCapture() = default;
    ~WasapiAudioCapture();

    WasapiAudioCapture(const WasapiAudioCapture&) = delete;
    WasapiAudioCapture& operator=(const WasapiAudioCapture&) = delete;

    bool Start(AudioCallback callback);
    void Stop();

private:
    void CaptureLoop();

    AudioCallback callback_;
    std::atomic<bool> running_{false};
    std::thread thread_;
};

} // namespace mirror
