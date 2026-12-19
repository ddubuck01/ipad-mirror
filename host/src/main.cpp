#include <winsock2.h>
#include <windows.h>
#include <timeapi.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "dxgi_capture.hpp"
#include "nvenc_encoder.hpp"
#include "protocol.hpp"
#include "stream_server.hpp"

namespace {

std::atomic<bool> g_running{true};

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        g_running.store(false);
        return TRUE;
    }
    return FALSE;
}

struct Options {
    uint32_t monitor = 0;
    uint32_t fps = 60;
    uint32_t bitrateMbps = 20;
    uint16_t port = mirror::kDefaultStreamPort;
    uint16_t discoveryPort = mirror::kDefaultDiscoveryPort;
    bool exposeLan = false; // Default false: USB + localhost only (safe on public/modem IP)
    bool enableUsb = true;  // Default true: auto-connect to USB iPad via Apple usbmuxd
    uint32_t maxSeconds = 0; // Optional self-test timeout (0 = run forever)
};

void PrintUsage(const char* exe) {
    std::printf(
        "iPad Mirror Host (DXGI Desktop Duplication + NVENC Zero-Copy H.264)\n"
        "Usage: %s [options]\n"
        "  --monitor <idx>        Monitor index to capture (default: 0)\n"
        "  --fps <n>              Target FPS (default: 60)\n"
        "  --bitrate <mbps>       Target CBR bitrate in Mbps (default: 20)\n"
        "  --port <port>          Stream port (default: 9876)\n"
        "  --lan                  Also allow Wi-Fi/LAN connections (binds 0.0.0.0)\n"
        "  --no-usb               Disable Apple usbmuxd USB auto-connect\n"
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
        } else if (arg == "--fps") {
            if (!nextVal(opt.fps) || opt.fps == 0 || opt.fps > 240) return false;
        } else if (arg == "--bitrate") {
            if (!nextVal(opt.bitrateMbps) || opt.bitrateMbps == 0) return false;
        } else if (arg == "--port") {
            uint32_t p = 0;
            if (!nextVal(p) || p == 0 || p > 65535) return false;
            opt.port = static_cast<uint16_t>(p);
        } else if (arg == "--lan") {
            opt.exposeLan = true;
        } else if (arg == "--no-usb") {
            opt.enableUsb = false;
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

} // namespace

int main(int argc, char** argv) {
    Options opt{};
    if (!ParseArgs(argc, argv, opt)) {
        return 0;
    }

    // Request 1ms Windows timer resolution for accurate frame pacing
    timeBeginPeriod(1);
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    std::printf("============================================================\n");
    std::printf(" iPad Mirror Host - C++20 DXGI + NVENC Zero-Copy H.264\n");
    std::printf("============================================================\n");

    mirror::DxgiCapture capture;
    if (!capture.Initialize(opt.monitor)) {
        std::fprintf(stderr, "[FATAL] Failed to initialize DXGI Desktop Duplication.\n");
        timeEndPeriod(1);
        return 1;
    }

    mirror::NvencConfig encCfg{};
    encCfg.width = capture.GetWidth();
    encCfg.height = capture.GetHeight();
    encCfg.fps = opt.fps;
    encCfg.bitrateBps = opt.bitrateMbps * 1'000'000u;
    encCfg.gopLength = opt.fps * 2;

    mirror::NvencEncoder encoder;
    if (!encoder.Initialize(capture.GetDevice(), capture.GetGpuTexture(), encCfg)) {
        std::fprintf(stderr, "[FATAL] Failed to initialize NVENC zero-copy encoder.\n");
        timeEndPeriod(1);
        return 1;
    }

    mirror::StreamServer server;
    if (!server.Start(opt.port, opt.discoveryPort, opt.exposeLan, opt.enableUsb,
                      encCfg.width, encCfg.height, encCfg.fps)) {
        std::fprintf(stderr, "[FATAL] Failed to start TCP stream server.\n");
        timeEndPeriod(1);
        return 1;
    }

    std::printf("[HOST] Ready. Waiting for iPad connection... (Press Ctrl+C to stop)\n");
    std::fflush(stdout);

    const uint64_t frameIntervalUs = 1'000'000ULL / opt.fps;
    const uint64_t startUs = NowMicros();
    uint64_t lastStatsUs = startUs;
    uint64_t nextFrameDeadlineUs = startUs;
    uint64_t encodedFramesInSec = 0;
    uint64_t encodedBytesInSec = 0;
    uint64_t totalEncodeUsInSec = 0;

    mirror::EncodedPacket packet;
    packet.data.reserve(512 * 1024);

    while (g_running.load()) {
        const uint64_t nowUs = NowMicros();
        if (opt.maxSeconds > 0 && (nowUs - startUs) >= static_cast<uint64_t>(opt.maxSeconds) * 1'000'000ULL) {
            break;
        }

        // Wait up to one frame interval for a new desktop frame
        uint32_t waitMs = static_cast<uint32_t>(frameIntervalUs / 1000ULL);
        if (waitMs < 1) waitMs = 1;

        mirror::CaptureResult capRes = capture.AcquireFrame(waitMs);
        if (capRes == mirror::CaptureResult::AccessLost) {
            std::printf("[HOST] DXGI access lost (UAC / display change). Reinitializing...\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            if (capture.ReinitializeDuplication()) {
                if (capture.GetWidth() != encCfg.width || capture.GetHeight() != encCfg.height) {
                    encCfg.width = capture.GetWidth();
                    encCfg.height = capture.GetHeight();
                    if (!encoder.Reinitialize(capture.GetDevice(), capture.GetGpuTexture(), encCfg)) {
                        std::fprintf(stderr, "[FATAL] NVENC reinit failed after resolution change.\n");
                        break;
                    }
                    server.UpdateVideoParams(encCfg.width, encCfg.height, encCfg.fps);
                }
            }
            continue;
        }

        if (!server.HasClients()) {
            // Keep gpuTexture_ warm when desktop updates, but skip NVENC encoding while idle.
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        if (!capture.HasFrame()) {
            continue;
        }

        bool forceIdr = server.ConsumeIdrRequest();
        bool shouldEncode = (capRes == mirror::CaptureResult::FrameAcquired) || forceIdr;

        if (shouldEncode) {
            const uint64_t encStartUs = NowMicros();
            if (encoder.Encode(forceIdr, encStartUs - startUs, packet)) {
                const uint64_t encElapsedUs = NowMicros() - encStartUs;
                server.BroadcastFrame(packet.data.data(), packet.data.size(),
                                      packet.timestampUs, packet.isKeyframe);
                ++encodedFramesInSec;
                encodedBytesInSec += packet.data.size();
                totalEncodeUsInSec += encElapsedUs;
            }
        }

        // Frame pacing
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
            std::printf("[STATS] clients=%zu | %.1f fps | %.2f Mbps | avg NVENC=%.2f ms\n",
                        server.GetClientCount(), fps, mbps, avgEncMs);
            std::fflush(stdout);
            encodedFramesInSec = 0;
            encodedBytesInSec = 0;
            totalEncodeUsInSec = 0;
            lastStatsUs = afterUs;
        }
    }

    std::printf("[HOST] Shutting down cleanly...\n");
    server.Stop();
    encoder.Shutdown();
    timeEndPeriod(1);
    return 0;
}
