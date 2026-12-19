#include "wasapi_audio.hpp"

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ksmedia.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "com_ptr.hpp"

namespace mirror {

namespace {

constexpr GUID kSubtypePcm = {
    0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
constexpr GUID kSubtypeIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};

inline int16_t FloatToInt16(float sample) {
    float clamped = std::clamp(sample, -1.0f, 1.0f);
    return static_cast<int16_t>(std::lrintf(clamped * 32767.0f));
}

bool IsFloatFormat(const WAVEFORMATEX* wf) {
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        return true;
    }
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return std::memcmp(&ext->SubFormat, &kSubtypeIeeeFloat, sizeof(GUID)) == 0;
    }
    return false;
}

bool IsPcmFormat(const WAVEFORMATEX* wf) {
    if (wf->wFormatTag == WAVE_FORMAT_PCM) {
        return true;
    }
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return std::memcmp(&ext->SubFormat, &kSubtypePcm, sizeof(GUID)) == 0;
    }
    return false;
}

} // namespace

WasapiAudioCapture::~WasapiAudioCapture() {
    Stop();
}

bool WasapiAudioCapture::Start(AudioCallback callback) {
    Stop();
    callback_ = std::move(callback);
    running_.store(true);
    thread_ = std::thread(&WasapiAudioCapture::CaptureLoop, this);
    return true;
}

void WasapiAudioCapture::Stop() {
    running_.store(false);
    if (thread_.joinable()) {
        thread_.join();
    }
}

void WasapiAudioCapture::CaptureLoop() {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needUninit = SUCCEEDED(hrCom);

    std::vector<int16_t> pcmOut;
    pcmOut.reserve(4096);

    while (running_.load()) {
        ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator),
            reinterpret_cast<void**>(enumerator.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            std::fprintf(stderr, "[AUDIO] CoCreateInstance(MMDeviceEnumerator) failed: 0x%08lX\n",
                         static_cast<unsigned long>(hr));
            break;
        }

        ComPtr<IMMDevice> device;
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            // No default playback endpoint yet; retry shortly
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        ComPtr<IAudioClient> audioClient;
        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(audioClient.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        WAVEFORMATEX* mixFormat = nullptr;
        hr = audioClient->GetMixFormat(&mixFormat);
        if (FAILED(hr) || !mixFormat) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        const uint32_t sampleRate = mixFormat->nSamplesPerSec;
        const uint16_t srcChannels = mixFormat->nChannels;
        const uint8_t outChannels = (srcChannels >= 2) ? 2 : 1;
        const uint16_t bitsPerSample = mixFormat->wBitsPerSample;
        const bool isFloat = IsFloatFormat(mixFormat);
        const bool isPcm = IsPcmFormat(mixFormat);

        // 20ms shared-mode loopback buffer (200,000 * 100ns units)
        constexpr REFERENCE_TIME kBufferDuration = 200'000;
        hr = audioClient->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_LOOPBACK,
            kBufferDuration,
            0,
            mixFormat,
            nullptr);

        if (FAILED(hr)) {
            std::fprintf(stderr, "[AUDIO] IAudioClient::Initialize (loopback) failed: 0x%08lX\n",
                         static_cast<unsigned long>(hr));
            CoTaskMemFree(mixFormat);
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        ComPtr<IAudioCaptureClient> captureClient;
        hr = audioClient->GetService(__uuidof(IAudioCaptureClient),
                                     reinterpret_cast<void**>(captureClient.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            CoTaskMemFree(mixFormat);
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        hr = audioClient->Start();
        if (FAILED(hr)) {
            CoTaskMemFree(mixFormat);
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        std::printf("[AUDIO] WASAPI Loopback active (%u Hz, %u->%u ch, %s %u-bit)\n",
                    sampleRate, srcChannels, outChannels,
                    isFloat ? "float" : (isPcm ? "pcm" : "other"), bitsPerSample);
        std::fflush(stdout);

        bool deviceLost = false;
        while (running_.load() && !deviceLost) {
            UINT32 packetLength = 0;
            hr = captureClient->GetNextPacketSize(&packetLength);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED || FAILED(hr)) {
                deviceLost = true;
                break;
            }

            if (packetLength == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                continue;
            }

            while (packetLength > 0 && running_.load()) {
                BYTE* data = nullptr;
                UINT32 numFrames = 0;
                DWORD flags = 0;

                hr = captureClient->GetBuffer(&data, &numFrames, &flags, nullptr, nullptr);
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED || FAILED(hr)) {
                    deviceLost = true;
                    break;
                }

                if (numFrames > 0 && !(flags & AUDCLNT_BUFFERFLAGS_SILENT) && data && callback_) {
                    pcmOut.resize(static_cast<size_t>(numFrames) * outChannels);

                    if (isFloat && bitsPerSample == 32) {
                        const auto* f = reinterpret_cast<const float*>(data);
                        for (UINT32 i = 0; i < numFrames; ++i) {
                            const float* frame = f + static_cast<size_t>(i) * srcChannels;
                            pcmOut[static_cast<size_t>(i) * outChannels] = FloatToInt16(frame[0]);
                            if (outChannels == 2) {
                                pcmOut[static_cast<size_t>(i) * outChannels + 1] = FloatToInt16(frame[1]);
                            }
                        }
                    } else if (isPcm && bitsPerSample == 16) {
                        const auto* s16 = reinterpret_cast<const int16_t*>(data);
                        for (UINT32 i = 0; i < numFrames; ++i) {
                            const int16_t* frame = s16 + static_cast<size_t>(i) * srcChannels;
                            pcmOut[static_cast<size_t>(i) * outChannels] = frame[0];
                            if (outChannels == 2) {
                                pcmOut[static_cast<size_t>(i) * outChannels + 1] = frame[1];
                            }
                        }
                    } else if (isPcm && bitsPerSample == 32) {
                        const auto* s32 = reinterpret_cast<const int32_t*>(data);
                        for (UINT32 i = 0; i < numFrames; ++i) {
                            const int32_t* frame = s32 + static_cast<size_t>(i) * srcChannels;
                            pcmOut[static_cast<size_t>(i) * outChannels] = static_cast<int16_t>(frame[0] >> 16);
                            if (outChannels == 2) {
                                pcmOut[static_cast<size_t>(i) * outChannels + 1] = static_cast<int16_t>(frame[1] >> 16);
                            }
                        }
                    } else {
                        std::memset(pcmOut.data(), 0, pcmOut.size() * sizeof(int16_t));
                    }

                    callback_(reinterpret_cast<const uint8_t*>(pcmOut.data()),
                              pcmOut.size() * sizeof(int16_t),
                              sampleRate,
                              outChannels);
                }

                captureClient->ReleaseBuffer(numFrames);

                hr = captureClient->GetNextPacketSize(&packetLength);
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED || FAILED(hr)) {
                    deviceLost = true;
                    break;
                }
            }
        }

        audioClient->Stop();
        CoTaskMemFree(mixFormat);

        if (deviceLost && running_.load()) {
            std::printf("[AUDIO] Playback device changed; reinitializing WASAPI Loopback...\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
    }

    if (needUninit) {
        CoUninitialize();
    }
}

} // namespace mirror
