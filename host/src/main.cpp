#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <timeapi.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

#include "dxgi_capture.hpp"
#include "mf_encoder.hpp"
#include "nvenc_encoder.hpp"
#include "protocol.hpp"
#include "stream_server.hpp"
#include "video_encoder.hpp"
#include "wasapi_audio.hpp"

namespace {

std::atomic<bool> g_running{true};

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        g_running.store(false);
        return TRUE;
    }
    return FALSE;
}

void EnableHighDpiAwareness() {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) return;
    using SetDpiCtxFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    auto fn = reinterpret_cast<SetDpiCtxFn>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
    if (fn) {
        fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }
}

void PauseIfOwnConsole(uint32_t maxSeconds) {
    if (maxSeconds > 0) return;
    DWORD pids[2]{};
    if (GetConsoleProcessList(pids, 2) == 1) {
        std::printf("\nPress Enter to close...\n");
        std::fflush(stdout);
        std::getchar();
    }
}

enum class EncoderPreference {
    Auto,
    Nvenc,
    MfHardware,
    MfSoftware
};

struct Options {
    uint32_t monitor = 0;
    uint32_t fps = 60;
    uint32_t bitrateMbps = 12;
    uint32_t width = 0;  // 0 = native monitor width; e.g. 1920 for downscale
    uint32_t height = 0; // 0 = native monitor height; e.g. 1080 for downscale
    uint16_t port = mirror::kDefaultStreamPort;
    uint16_t discoveryPort = mirror::kDefaultDiscoveryPort;
    bool exposeLan = false;
    bool enableUsb = true;
    bool enableInput = true;
    bool enableAudio = true;
    EncoderPreference encoderPref = EncoderPreference::Auto;
    std::string bindIp;
    uint32_t maxSeconds = 0;
};

void PrintUsage(const char* exe) {
    std::printf(
        "iPad / Windows Mirror Host (Universal: NVENC + Intel/AMD MF HW + MF Software H.264)\n"
        "Usage: %s [options]\n"
        "  --monitor <idx>        Monitor index to capture (default: 0)\n"
        "  --width <px>           Output width, 0 = native (e.g. 1920)\n"
        "  --height <px>          Output height, 0 = native (e.g. 1080)\n"
        "  --fps <n>              Target FPS (default: 60)\n"
        "  --bitrate <mbps>       Target CBR bitrate in Mbps (default: 12)\n"
        "  --encoder <mode>       auto | nvenc | mf-hw | mf-sw (default: auto)\n"
        "  --port <port>          Stream port (default: 9876)\n"
        "  --bind <ip>            Bind to a specific IPv4 (default: 127.0.0.1 + Tailscale 100.x.x.x)\n"
        "  --lan                  Bind to 0.0.0.0 and enable UDP LAN discovery\n"
        "  --no-usb               Disable Apple usbmuxd USB auto-connect\n"
        "  --no-input             View-only mode (disable remote mouse/keyboard control)\n"
        "  --no-audio             Disable WASAPI Loopback PC audio streaming\n"
        "  --discovery <port>     UDP LAN beacon port when --lan is set (default: 9877)\n"
        "  --duration <sec>       Auto-exit after N seconds (0 = unlimited)\n"
        "  --help                 Show this help\n",
        exe);
}

bool ParseArgs(int argc, char** argv, Options& opt) {
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto nextVal = [&](uint32_t& out) -> bool {
            if (i + 1 >= argc) return false;
            out = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
            return true;
        };

        if (arg == "--help" || arg == "-h") {
            PrintUsage(argv[0]);
            return false;
        } else if (arg == "--monitor") {
            if (!nextVal(opt.monitor)) return false;
        } else if (arg == "--width") {
            if (!nextVal(opt.width)) return false;
        } else if (arg == "--height") {
            if (!nextVal(opt.height)) return false;
        } else if (arg == "--fps") {
            if (!nextVal(opt.fps) || opt.fps == 0 || opt.fps > 240) return false;
        } else if (arg == "--bitrate") {
            if (!nextVal(opt.bitrateMbps) || opt.bitrateMbps == 0) return false;
        } else if (arg == "--encoder") {
            if (i + 1 >= argc) return false;
            std::string val = argv[++i];
            if (val == "auto") {
                opt.encoderPref = EncoderPreference::Auto;
            } else if (val == "nvenc") {
                opt.encoderPref = EncoderPreference::Nvenc;
            } else if (val == "mf-hw" || val == "hw") {
                opt.encoderPref = EncoderPreference::MfHardware;
            } else if (val == "mf-sw" || val == "sw") {
                opt.encoderPref = EncoderPreference::MfSoftware;
            } else {
                std::fprintf(stderr, "Unknown --encoder value: %s (expected auto|nvenc|mf-hw|mf-sw)\n", val.c_str());
                return false;
            }
        } else if (arg == "--port") {
            uint32_t p = 0;
            if (!nextVal(p) || p == 0 || p > 65535) return false;
            opt.port = static_cast<uint16_t>(p);
        } else if (arg == "--bind") {
            if (i + 1 >= argc) return false;
            opt.bindIp = argv[++i];
        } else if (arg == "--lan") {
            opt.exposeLan = true;
        } else if (arg == "--no-usb") {
            opt.enableUsb = false;
        } else if (arg == "--no-input") {
            opt.enableInput = false;
        } else if (arg == "--no-audio") {
            opt.enableAudio = false;
        } else if (arg == "--discovery") {
            uint32_t p = 0;
            if (!nextVal(p) || p > 65535) return false;
            opt.discoveryPort = static_cast<uint16_t>(p);
        } else if (arg == "--duration") {
            if (!nextVal(opt.maxSeconds)) return false;
        } else {
            std::fprintf(stderr, "Unknown argument: %s\n", arg.c_str());
            PrintUsage(argv[0]);
            return false;
        }
    }
    return true;
}

uint64_t NowMicros() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

std::unique_ptr<mirror::IVideoEncoder> CreateEncoder(
    EncoderPreference pref,
    const mirror::DxgiCapture& capture,
    const mirror::EncoderConfig& cfg,
    bool& outIsSoftware) {
    outIsSoftware = false;

    auto tryNvenc = [&]() -> std::unique_ptr<mirror::IVideoEncoder> {
        if (!capture.IsHardwareDevice()) {
            return nullptr;
        }
        auto enc = std::make_unique<mirror::NvencEncoder>();
        if (enc->Initialize(capture.GetDevice(), capture.GetContext(), capture.GetGpuTexture(), cfg)) {
            return enc;
        }
        return nullptr;
    };

    auto tryMfHw = [&]() -> std::unique_ptr<mirror::IVideoEncoder> {
        if (!capture.IsHardwareDevice()) {
            return nullptr;
        }
        auto enc = std::make_unique<mirror::MfEncoder>(mirror::MfEncoderMode::Hardware, true);
        if (enc->Initialize(capture.GetDevice(), capture.GetContext(), capture.GetGpuTexture(), cfg)) {
            return enc;
        }
        return nullptr;
    };

    auto tryMfSw = [&]() -> std::unique_ptr<mirror::IVideoEncoder> {
        auto enc = std::make_unique<mirror::MfEncoder>(mirror::MfEncoderMode::Software, capture.IsHardwareDevice());
        if (enc->Initialize(capture.GetDevice(), capture.GetContext(), capture.GetGpuTexture(), cfg)) {
            outIsSoftware = true;
            return enc;
        }
        return nullptr;
    };

    if (pref == EncoderPreference::Nvenc) {
        return tryNvenc();
    }
    if (pref == EncoderPreference::MfHardware) {
        return tryMfHw();
    }
    if (pref == EncoderPreference::MfSoftware) {
        return tryMfSw();
    }

    // Auto fallback chain:
    //   1) NVIDIA NVENC Zero-Copy (fastest on RTX/GTX NVIDIA PCs)
    //   2) Windows Media Foundation Hardware H.264 (Intel QuickSync / AMD AMF / older NVIDIA)
    //   3) Windows Media Foundation Software H.264 (works on every Windows 10/11 PC)
    if (auto enc = tryNvenc()) {
        return enc;
    }
    std::printf("[HOST] NVENC unavailable on this GPU; trying Intel/AMD Media Foundation HW encoder...\n");
    if (auto enc = tryMfHw()) {
        return enc;
    }
    std::printf("[HOST] Hardware H.264 MFT unavailable; falling back to Windows Software H.264 encoder...\n");
    return tryMfSw();
}

} // namespace

int main(int argc, char** argv) {
    Options opt{};
    if (!ParseArgs(argc, argv, opt)) {
        return 0;
    }

    EnableHighDpiAwareness();
    timeBeginPeriod(1);
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needUninit = SUCCEEDED(hrCom);

    auto cleanup = [&]() {
        if (needUninit) CoUninitialize();
        timeEndPeriod(1);
    };

    std::printf("==========================================================================\n");
    std::printf(" Mirror Host - Universal H.264 (NVENC / Intel QSV / AMD / SW) + Tailscale\n");
    std::printf("==========================================================================\n");

    mirror::DxgiCapture capture;
    if (!capture.Initialize(opt.monitor, opt.width, opt.height)) {
        std::fprintf(stderr, "[FATAL] Failed to initialize screen capture (DXGI and GDI).\n");
        PauseIfOwnConsole(opt.maxSeconds);
        cleanup();
        return 1;
    }

    mirror::EncoderConfig encCfg{};
    encCfg.width = capture.GetWidth();
    encCfg.height = capture.GetHeight();
    encCfg.fps = opt.fps;
    encCfg.bitrateBps = opt.bitrateMbps * 1'000'000u;
    encCfg.gopLength = opt.fps * 2;

    bool isSoftwareEncoder = false;
    std::unique_ptr<mirror::IVideoEncoder> encoder =
        CreateEncoder(opt.encoderPref, capture, encCfg, isSoftwareEncoder);
    if (!encoder) {
        std::fprintf(stderr, "[FATAL] Failed to initialize any H.264 encoder (NVENC / MF-HW / MF-SW).\n");
        PauseIfOwnConsole(opt.maxSeconds);
        cleanup();
        return 1;
    }

    std::printf("[HOST] Capture : %s\n", capture.GetAdapterName().c_str());
    std::printf("[HOST] Encoder : %s\n", encoder->GetName());
    if (isSoftwareEncoder && (encCfg.width > 1920 || encCfg.height > 1080)) {
        std::printf("[TIP]  Running CPU software H.264 above 1080p. For lower CPU usage, try:\n");
        std::printf("       ipad_mirror_host.exe --width 1920 --height 1080 --fps 30\n");
    }

    mirror::StreamServer server;
    if (!server.Start(opt.port, opt.discoveryPort, opt.exposeLan, opt.enableUsb, opt.enableInput,
                      opt.bindIp, capture.GetMonitorRect(),
                      encCfg.width, encCfg.height, encCfg.fps)) {
        std::fprintf(stderr, "[FATAL] Failed to start stream server.\n");
        encoder->Shutdown();
        PauseIfOwnConsole(opt.maxSeconds);
        cleanup();
        return 1;
    }

    const uint64_t startUs = NowMicros();

    mirror::WasapiAudioCapture audioCapture;
    if (opt.enableAudio) {
        audioCapture.Start([&](const uint8_t* pcm16, size_t bytes, uint32_t sampleRate, uint8_t channels) {
            if (server.HasClients()) {
                server.BroadcastAudio(pcm16, bytes, sampleRate, channels, NowMicros() - startUs);
            }
        });
    }

    std::printf("[HOST] Ready. Waiting for iPad or Windows laptop connection... (Press Ctrl+C to stop)\n");
    std::fflush(stdout);

    const uint64_t frameIntervalUs = 1'000'000ULL / opt.fps;
    uint64_t lastStatsUs = startUs;
    uint64_t lastKeepAliveUs = startUs;
    uint64_t nextFrameDeadlineUs = startUs;
    bool prevHasClients = false;
    uint64_t encodedFramesInSec = 0;
    uint64_t encodedBytesInSec = 0;
    uint64_t totalEncodeUsInSec = 0;
    int pendingPumpFrames = 0;
    int consecutiveEncodeErrors = 0;

    mirror::EncodedPacket packet;
    packet.data.reserve(512 * 1024);

    while (g_running.load()) {
        const uint64_t nowUs = NowMicros();
        if (opt.maxSeconds > 0 && (nowUs - startUs) >= static_cast<uint64_t>(opt.maxSeconds) * 1'000'000ULL) {
            break;
        }

        // Prevent Windows screensaver, monitor sleep, and system standby while mirrored
        const bool hasClients = server.HasClients();
        if (hasClients && !prevHasClients) {
            SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
            // Automatically wake an idle display/screensaver when an iPad connects
            INPUT wake[2]{};
            wake[0].type = INPUT_MOUSE;
            wake[0].mi.dwFlags = MOUSEEVENTF_MOVE;
            wake[0].mi.dx = 1;
            wake[1].type = INPUT_MOUSE;
            wake[1].mi.dwFlags = MOUSEEVENTF_MOVE;
            wake[1].mi.dx = -1;
            SendInput(2, wake, sizeof(INPUT));
            lastKeepAliveUs = nowUs;
        } else if (hasClients && (nowUs - lastKeepAliveUs) >= 25'000'000ULL) {
            SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
            lastKeepAliveUs = nowUs;
        } else if (!hasClients && (nowUs - lastKeepAliveUs) >= 45'000'000ULL) {
            // Keep PC awake & prevent screensaver/DXGI 0x80070005 while waiting for remote connection
            SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
            lastKeepAliveUs = nowUs;
        }
        prevHasClients = hasClients;

        uint32_t waitMs = static_cast<uint32_t>(frameIntervalUs / 1000ULL);
        if (waitMs < 1) waitMs = 1;

        mirror::CaptureResult capRes = capture.AcquireFrame(waitMs);
        if (capRes == mirror::CaptureResult::AccessLost) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            if (capture.ReinitializeDuplication()) {
                if (capture.GetWidth() != encCfg.width || capture.GetHeight() != encCfg.height) {
                    encCfg.width = capture.GetWidth();
                    encCfg.height = capture.GetHeight();
                    if (!encoder->Reinitialize(capture.GetDevice(), capture.GetContext(),
                                               capture.GetGpuTexture(), encCfg)) {
                        std::fprintf(stderr, "[WARN] Encoder reinit failed; recreating via auto fallback...\n");
                        encoder = CreateEncoder(opt.encoderPref, capture, encCfg, isSoftwareEncoder);
                        if (!encoder) {
                            std::fprintf(stderr, "[FATAL] No encoder available after resolution change.\n");
                            break;
                        }
                    }
                    server.UpdateVideoParams(encCfg.width, encCfg.height, encCfg.fps, capture.GetMonitorRect());
                } else {
                    // Force fresh SPS+PPS+IDR immediately so iPad resumes seamlessly after UAC/lock
                    server.RequestIdr();
                }
            }
            continue;
        }

        if (!server.HasClients()) {
            pendingPumpFrames = 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        if (!capture.HasFrame()) {
            continue;
        }

        bool forceIdr = server.ConsumeIdrRequest();
        bool shouldEncode = (capRes == mirror::CaptureResult::FrameAcquired) || forceIdr || (pendingPumpFrames > 0);

        if (shouldEncode) {
            const uint64_t encStartUs = NowMicros();
            mirror::EncodeStatus st = encoder->Encode(forceIdr, encStartUs - startUs, packet);
            const uint64_t encElapsedUs = NowMicros() - encStartUs;

            if (st == mirror::EncodeStatus::Encoded) {
                pendingPumpFrames = 0;
                consecutiveEncodeErrors = 0;
                server.BroadcastFrame(packet.data.data(), packet.data.size(),
                                      packet.timestampUs, packet.isKeyframe);
                ++encodedFramesInSec;
                encodedBytesInSec += packet.data.size();
                totalEncodeUsInSec += encElapsedUs;
            } else if (st == mirror::EncodeStatus::NeedMoreInput) {
                consecutiveEncodeErrors = 0;
                // Pump a few frames if encoder has a 1-2 frame pipeline warmup so static desktops never stall
                if (pendingPumpFrames < 8) {
                    ++pendingPumpFrames;
                }
            } else {
                pendingPumpFrames = 0;
                ++consecutiveEncodeErrors;
                if (consecutiveEncodeErrors >= 5 && opt.encoderPref == EncoderPreference::Auto && !isSoftwareEncoder) {
                    std::fprintf(stderr,
                                 "[WARN] Hardware encoder failed repeatedly; switching to Windows Software H.264...\n");
                    encoder->Shutdown();
                    encoder = CreateEncoder(EncoderPreference::MfSoftware, capture, encCfg, isSoftwareEncoder);
                    consecutiveEncodeErrors = 0;
                    if (!encoder) {
                        std::fprintf(stderr, "[FATAL] Software H.264 fallback initialization failed.\n");
                        break;
                    }
                    std::printf("[HOST] Switched active encoder to: %s\n", encoder->GetName());
                    std::fflush(stdout);
                }
            }
        }

        nextFrameDeadlineUs += frameIntervalUs;
        const uint64_t afterUs = NowMicros();
        if (nextFrameDeadlineUs > afterUs) {
            uint64_t sleepUs = nextFrameDeadlineUs - afterUs;
            if (sleepUs > 1500) {
                std::this_thread::sleep_for(std::chrono::microseconds(sleepUs - 500));
            }
        } else if (afterUs - nextFrameDeadlineUs > frameIntervalUs * 2) {
            nextFrameDeadlineUs = afterUs;
        }

        if (afterUs - lastStatsUs >= 2'000'000ULL) {
            double secs = static_cast<double>(afterUs - lastStatsUs) / 1e6;
            double fps = static_cast<double>(encodedFramesInSec) / secs;
            double mbps = (static_cast<double>(encodedBytesInSec) * 8.0) / (secs * 1e6);
            double avgEncMs = encodedFramesInSec > 0
                                  ? (static_cast<double>(totalEncodeUsInSec) / static_cast<double>(encodedFramesInSec)) / 1000.0
                                  : 0.0;
            std::printf("[STATS] clients=%zu | %.1f fps | %.2f Mbps | avg encode=%.2f ms (%s)\n",
                        server.GetClientCount(), fps, mbps, avgEncMs, encoder->GetName());
            std::fflush(stdout);
            encodedFramesInSec = 0;
            encodedBytesInSec = 0;
            totalEncodeUsInSec = 0;
            lastStatsUs = afterUs;
        }
    }

    std::printf("[HOST] Shutting down cleanly...\n");
    SetThreadExecutionState(ES_CONTINUOUS);
    audioCapture.Stop();
    server.Stop();
    if (encoder) {
        encoder->Shutdown();
    }
    cleanup();
    return 0;
}
