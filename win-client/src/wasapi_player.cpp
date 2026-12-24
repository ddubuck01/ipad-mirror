#include "wasapi_player.hpp"

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <vector>

#include "com_ptr.hpp"

namespace mirror {

WasapiAudioPlayer::~WasapiAudioPlayer() {
    Stop();
}

void WasapiAudioPlayer::Start() {
    Stop();
    running_.store(true);
    thread_ = std::thread(&WasapiAudioPlayer::PlaybackLoop, this);
}

void WasapiAudioPlayer::Stop() {
    running_.store(false);
    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    pcmQueue_.clear();
    sampleRate_ = 0;
    channels_ = 0;
}

void WasapiAudioPlayer::SetMuted(bool muted) {
    muted_.store(muted);
    if (muted) {
        std::lock_guard<std::mutex> lock(mutex_);
        pcmQueue_.clear();
    }
    cv_.notify_all();
}

void WasapiAudioPlayer::EnqueuePCM16(const uint8_t* data, size_t bytes, uint32_t sampleRate, uint8_t channels) {
    if (!running_.load() || muted_.load() || !data || bytes == 0) {
        return;
    }
    if (sampleRate < 8000 || sampleRate > 192000 || (channels != 1 && channels != 2)) {
        return;
    }

    const size_t bytesPerFrame = static_cast<size_t>(channels) * sizeof(int16_t);
    bytes = (bytes / bytesPerFrame) * bytesPerFrame;
    if (bytes == 0) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (sampleRate_ != sampleRate || channels_ != channels) {
            pcmQueue_.clear();
            sampleRate_ = sampleRate;
            channels_ = channels;
        }

        // Anti-drift cap: keep at most ~80ms buffered so audio stays tightly synced with video.
        const size_t maxBytes = (static_cast<size_t>(sampleRate) * bytesPerFrame * 80) / 1000;
        if (pcmQueue_.size() + bytes > maxBytes && maxBytes > bytesPerFrame) {
            size_t excess = (pcmQueue_.size() + bytes) - maxBytes;
            excess = ((excess + bytesPerFrame - 1) / bytesPerFrame) * bytesPerFrame;
            if (excess >= pcmQueue_.size()) {
                pcmQueue_.clear();
            } else {
                pcmQueue_.erase(pcmQueue_.begin(), pcmQueue_.begin() + static_cast<std::ptrdiff_t>(excess));
            }
        }

        pcmQueue_.insert(pcmQueue_.end(), data, data + bytes);
    }
    cv_.notify_one();
}

void WasapiAudioPlayer::PlaybackLoop() {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needUninit = SUCCEEDED(hrCom);

    std::vector<uint8_t> staging;
    staging.reserve(16384);

    while (running_.load()) {
        uint32_t activeRate = 0;
        uint8_t activeChannels = 0;

        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait_for(lock, std::chrono::milliseconds(50), [&]() {
                return !running_.load() || (!muted_.load() && sampleRate_ > 0 && !pcmQueue_.empty());
            });
            if (!running_.load()) {
                break;
            }
            if (muted_.load() || sampleRate_ == 0 || pcmQueue_.empty()) {
                continue;
            }
            activeRate = sampleRate_;
            activeChannels = channels_;
        }

        ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator),
            reinterpret_cast<void**>(enumerator.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            continue;
        }

        ComPtr<IMMDevice> device;
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            continue;
        }

        ComPtr<IAudioClient> audioClient;
        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(audioClient.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            continue;
        }

        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = activeChannels;
        wf.nSamplesPerSec = activeRate;
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = static_cast<WORD>(wf.nChannels * (wf.wBitsPerSample / 8));
        wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;
        wf.cbSize = 0;

        constexpr REFERENCE_TIME kBufferDuration = 500'000; // 50ms shared-mode render buffer
        constexpr DWORD kStreamFlags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

        hr = audioClient->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            kStreamFlags,
            kBufferDuration,
            0,
            &wf,
            nullptr);
        if (FAILED(hr)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            continue;
        }

        UINT32 bufferFrames = 0;
        hr = audioClient->GetBufferSize(&bufferFrames);
        if (FAILED(hr) || bufferFrames == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            continue;
        }

        ComPtr<IAudioRenderClient> renderClient;
        hr = audioClient->GetService(__uuidof(IAudioRenderClient),
                                     reinterpret_cast<void**>(renderClient.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            continue;
        }

        hr = audioClient->Start();
        if (FAILED(hr)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            continue;
        }

        const size_t bytesPerFrame = wf.nBlockAlign;

        while (running_.load()) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (sampleRate_ != activeRate || channels_ != activeChannels) {
                    break; // Re-open WASAPI for new host format
                }
            }

            UINT32 paddingFrames = 0;
            hr = audioClient->GetCurrentPadding(&paddingFrames);
            if (FAILED(hr)) {
                break; // Device changed / invalidated -> re-init
            }

            const UINT32 availFrames = (bufferFrames > paddingFrames) ? (bufferFrames - paddingFrames) : 0;
            if (availFrames == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                continue;
            }

            size_t copyBytes = 0;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                if (muted_.load() || pcmQueue_.empty()) {
                    cv_.wait_for(lock, std::chrono::milliseconds(6), [&]() {
                        return !running_.load() || (!muted_.load() && !pcmQueue_.empty()) ||
                               sampleRate_ != activeRate || channels_ != activeChannels;
                    });
                    continue;
                }
                const size_t maxBytes = static_cast<size_t>(availFrames) * bytesPerFrame;
                copyBytes = std::min(pcmQueue_.size(), maxBytes);
                copyBytes = (copyBytes / bytesPerFrame) * bytesPerFrame;
                if (copyBytes > 0) {
                    staging.resize(copyBytes);
                    std::copy(pcmQueue_.begin(),
                              pcmQueue_.begin() + static_cast<std::ptrdiff_t>(copyBytes),
                              staging.begin());
                    pcmQueue_.erase(pcmQueue_.begin(),
                                    pcmQueue_.begin() + static_cast<std::ptrdiff_t>(copyBytes));
                }
            }

            if (copyBytes == 0) {
                continue;
            }

            const UINT32 framesToWrite = static_cast<UINT32>(copyBytes / bytesPerFrame);
            BYTE* dst = nullptr;
            hr = renderClient->GetBuffer(framesToWrite, &dst);
            if (FAILED(hr) || !dst) {
                break;
            }
            std::memcpy(dst, staging.data(), copyBytes);
            hr = renderClient->ReleaseBuffer(framesToWrite, 0);
            if (FAILED(hr)) {
                break;
            }
        }

        audioClient->Stop();
    }

    if (needUninit) {
        CoUninitialize();
    }
}

} // namespace mirror
