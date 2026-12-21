#include <winsock2.h>
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <imm.h>
#include <shellapi.h>
#include <timeapi.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "host_discovery.hpp"
#include "protocol.hpp"
#include "saved_hosts.hpp"
#include "stream_client.hpp"

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {

// Custom window messages posted from background threads to UI thread
constexpr UINT WM_APP_STREAMING    = WM_APP + 1;
constexpr UINT WM_APP_STATS        = WM_APP + 2;
constexpr UINT WM_APP_DISCONNECTED = WM_APP + 3;
constexpr UINT WM_APP_DISCOVERY    = WM_APP + 4;

// Launcher control IDs
enum ControlId : int {
    IDC_SAVED_LIST = 101,
    IDC_BTN_CONNECT_SAVED = 102,
    IDC_BTN_DELETE_SAVED = 103,
    IDC_EDIT_NAME = 104,
    IDC_EDIT_IP = 105,
    IDC_EDIT_PORT = 106,
    IDC_BTN_ADD_SAVED = 107,
    IDC_BTN_CONNECT_MANUAL = 108,
    IDC_DISCOVERY_LIST = 109,
    IDC_CHK_AUDIO = 110,
    IDC_CHK_INPUT = 111,
    IDC_CHK_FULLSCREEN = 112,
    IDC_STATUS_TEXT = 113,

    // Streaming window menu commands
    IDM_DISCONNECT = 201,
    IDM_FULLSCREEN = 202,
    IDM_FILL_SCREEN = 203,
    IDM_TOGGLE_AUDIO = 204,
    IDM_TOGGLE_INPUT = 205,
    IDM_REQUEST_IDR = 206
};

struct StreamInfoPayload {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 60;
    bool hwAccel = false;
};

struct StatsPayload {
    double fps = 0.0;
    double mbps = 0.0;
};

struct AppState {
    HINSTANCE hInstance = nullptr;
    HFONT uiFont = nullptr;
    HFONT uiFontBold = nullptr;

    HWND launcherHwnd = nullptr;
    HWND streamHwnd = nullptr;
    HMENU streamMenu = nullptr;

    // Launcher controls
    HWND savedList = nullptr;
    HWND discoveryList = nullptr;
    HWND editName = nullptr;
    HWND editIp = nullptr;
    HWND editPort = nullptr;
    HWND chkAudio = nullptr;
    HWND chkInput = nullptr;
    HWND chkFullscreen = nullptr;
    HWND statusText = nullptr;

    mirror::SavedHostsStore savedHosts;
    mirror::HostDiscovery discovery;
    std::vector<mirror::DiscoveredHost> discoveredCache;
    mirror::StreamClient client;

    // Active session state
    bool cliDirectMode = false;
    std::wstring activeIp;
    uint16_t activePort = mirror::kDefaultStreamPort;
    uint32_t streamW = 0;
    uint32_t streamH = 0;
    uint32_t targetFps = 60;
    bool hwAccel = false;
    double currentFps = 0.0;
    double currentMbps = 0.0;

    bool inputEnabled = true;
    bool audioMuted = false;
    bool startFullscreen = false;
    bool isFullscreen = false;
    WINDOWPLACEMENT savedPlacement{sizeof(WINDOWPLACEMENT)};
    DWORD savedStyle = 0;
    DWORD savedExStyle = 0;

    // Track remote pressed keys/buttons so nothing gets stuck on focus loss or hotkey
    std::unordered_set<uint16_t> pressedRemoteKeys;
    bool pressedMouseButtons[3] = {false, false, false};
};

AppState* g_app = nullptr;

void EnableHighDpiAwareness() {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) return;
    using SetDpiCtxFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    auto fn = reinterpret_cast<SetDpiCtxFn>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
    if (fn) {
        fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }
}

UINT GetSystemDpi() {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        using GetDpiForSystemFn = UINT(WINAPI*)();
        auto fn = reinterpret_cast<GetDpiForSystemFn>(GetProcAddress(user32, "GetDpiForSystem"));
        if (fn) {
            UINT dpi = fn();
            if (dpi >= 96) return dpi;
        }
    }
    HDC hdc = GetDC(nullptr);
    UINT dpi = hdc ? static_cast<UINT>(GetDeviceCaps(hdc, LOGPIXELSX)) : 96u;
    if (hdc) ReleaseDC(nullptr, hdc);
    return dpi >= 96 ? dpi : 96u;
}

int ScaleDpi(int px, UINT dpi) {
    return MulDiv(px, static_cast<int>(dpi), 96);
}

std::wstring GetWindowTextStr(HWND hwnd) {
    int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) return {};
    std::wstring s(static_cast<size_t>(len + 1), L'\0');
    GetWindowTextW(hwnd, s.data(), len + 1);
    s.resize(static_cast<size_t>(len));
    return s;
}

uint16_t ParsePortOrDefault(const std::wstring& s) {
    unsigned long p = std::wcstoul(s.c_str(), nullptr, 10);
    if (p > 0 && p <= 65535) {
        return static_cast<uint16_t>(p);
    }
    return mirror::kDefaultStreamPort;
}

uint16_t ResolveVirtualKey(WPARAM wParam, LPARAM lParam) {
    const uint16_t vk = static_cast<uint16_t>(wParam & 0xFF);
    const UINT scancode = (static_cast<UINT>(lParam) >> 16) & 0xFF;
    const bool extended = (lParam & (1LL << 24)) != 0;

    if (vk == VK_SHIFT) {
        UINT mapped = MapVirtualKeyW(scancode, MAPVK_VSC_TO_VK_EX);
        return (mapped == VK_RSHIFT) ? VK_RSHIFT : VK_LSHIFT;
    }
    if (vk == VK_CONTROL) {
        return extended ? VK_RCONTROL : VK_LCONTROL;
    }
    if (vk == VK_MENU) {
        return extended ? VK_RMENU : VK_LMENU;
    }
    return vk;
}

void ReleaseAllRemoteInputs(AppState& app) {
    for (uint16_t vk : app.pressedRemoteKeys) {
        app.client.SendKeyEvent(vk, false);
    }
    app.pressedRemoteKeys.clear();

    for (uint8_t btn = 0; btn < 3; ++btn) {
        if (app.pressedMouseButtons[btn]) {
            app.client.SendMouseButton(btn, false);
            app.pressedMouseButtons[btn] = false;
        }
    }
    if (GetCapture() == app.streamHwnd) {
        ReleaseCapture();
    }
}

void UpdateStreamMenuChecks(AppState& app) {
    if (!app.streamMenu) return;
    CheckMenuItem(app.streamMenu, IDM_FULLSCREEN,
                  MF_BYCOMMAND | (app.isFullscreen ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(app.streamMenu, IDM_FILL_SCREEN,
                  MF_BYCOMMAND | (app.client.IsFillScreen() ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(app.streamMenu, IDM_TOGGLE_AUDIO,
                  MF_BYCOMMAND | (!app.audioMuted ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(app.streamMenu, IDM_TOGGLE_INPUT,
                  MF_BYCOMMAND | (app.inputEnabled ? MF_CHECKED : MF_UNCHECKED));
}

void UpdateStreamWindowTitle(AppState& app) {
    if (!app.streamHwnd) return;
    wchar_t title[320]{};
    if (app.streamW > 0 && app.streamH > 0) {
        std::swprintf(
            title, sizeof(title) / sizeof(title[0]),
            L"WinMirror - %ls:%u | %ux%u | %.1f fps | %.1f Mbps | %ls | 입력:%ls | 소리:%ls | Ctrl+Alt+Enter 전체화면",
            app.activeIp.c_str(),
            static_cast<unsigned>(app.activePort),
            static_cast<unsigned>(app.streamW),
            static_cast<unsigned>(app.streamH),
            app.currentFps,
            app.currentMbps,
            app.hwAccel ? L"HW" : L"SW",
            app.inputEnabled ? L"ON" : L"OFF",
            app.audioMuted ? L"OFF" : L"ON");
    } else {
        std::swprintf(
            title, sizeof(title) / sizeof(title[0]),
            L"WinMirror - %ls:%u 연결 중...",
            app.activeIp.c_str(),
            static_cast<unsigned>(app.activePort));
    }
    SetWindowTextW(app.streamHwnd, title);
}

void SetBorderlessFullscreen(AppState& app, bool enable) {
    if (!app.streamHwnd || app.isFullscreen == enable) return;

    if (enable) {
        app.savedStyle = static_cast<DWORD>(GetWindowLongPtrW(app.streamHwnd, GWL_STYLE));
        app.savedExStyle = static_cast<DWORD>(GetWindowLongPtrW(app.streamHwnd, GWL_EXSTYLE));
        app.savedPlacement.length = sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(app.streamHwnd, &app.savedPlacement);

        SetMenu(app.streamHwnd, nullptr);

        MONITORINFO mi{sizeof(MONITORINFO)};
        GetMonitorInfoW(MonitorFromWindow(app.streamHwnd, MONITOR_DEFAULTTONEAREST), &mi);

        SetWindowLongPtrW(app.streamHwnd, GWL_STYLE,
                          app.savedStyle & ~(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU));
        SetWindowLongPtrW(app.streamHwnd, GWL_EXSTYLE,
                          app.savedExStyle & ~(WS_EX_DLGMODALFRAME | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE));
        SetWindowPos(app.streamHwnd, HWND_TOP,
                     mi.rcMonitor.left,
                     mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        app.isFullscreen = true;
    } else {
        SetWindowLongPtrW(app.streamHwnd, GWL_STYLE, app.savedStyle);
        SetWindowLongPtrW(app.streamHwnd, GWL_EXSTYLE, app.savedExStyle);
        SetMenu(app.streamHwnd, app.streamMenu);
        SetWindowPlacement(app.streamHwnd, &app.savedPlacement);
        SetWindowPos(app.streamHwnd, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        app.isFullscreen = false;
    }

    UpdateStreamMenuChecks(app);
}

void RefreshSavedHostsList(AppState& app) {
    if (!app.savedList) return;
    SendMessageW(app.savedList, LB_RESETCONTENT, 0, 0);
    for (const auto& h : app.savedHosts.Hosts()) {
        std::wstring label = h.name + L"   (" + h.ip + L":" + std::to_wstring(h.port) + L")";
        SendMessageW(app.savedList, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
    }
    if (!app.savedHosts.Hosts().empty()) {
        SendMessageW(app.savedList, LB_SETCURSEL, 0, 0);
    }
}

void RefreshDiscoveryList(AppState& app) {
    if (!app.discoveryList) return;
    app.discoveredCache = app.discovery.Snapshot();
    SendMessageW(app.discoveryList, LB_RESETCONTENT, 0, 0);
    if (app.discoveredCache.empty()) {
        SendMessageW(app.discoveryList, LB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(L"(감지된 LAN PC 없음 — Tailscale 접속은 위 즐겨찾기/IP 입력 사용)"));
        return;
    }
    for (const auto& h : app.discoveredCache) {
        std::wstring label = h.name + L"  -  " + h.ip + L":" + std::to_wstring(h.port);
        if (h.width > 0 && h.height > 0) {
            label += L"  (" + std::to_wstring(h.width) + L"x" + std::to_wstring(h.height) +
                     L" @" + std::to_wstring(h.fps) + L"fps)";
        }
        SendMessageW(app.discoveryList, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
    }
}

void SetLauncherStatus(AppState& app, const std::wstring& msg) {
    if (app.statusText) {
        SetWindowTextW(app.statusText, msg.c_str());
    }
}

void StopSessionAndShowLauncher(AppState& app, const std::wstring& statusMsg) {
    ReleaseAllRemoteInputs(app);
    app.client.Disconnect();
    SetThreadExecutionState(ES_CONTINUOUS);

    if (app.streamHwnd) {
        if (app.isFullscreen) {
            SetBorderlessFullscreen(app, false);
        }
        DestroyWindow(app.streamHwnd);
        app.streamHwnd = nullptr;
        app.streamMenu = nullptr;
    }

    if (app.cliDirectMode) {
        if (!statusMsg.empty()) {
            MessageBoxW(nullptr, statusMsg.c_str(), L"WinMirror", MB_ICONINFORMATION | MB_OK);
        }
        PostQuitMessage(0);
        return;
    }

    if (app.launcherHwnd) {
        SetLauncherStatus(app, statusMsg.empty() ? L"연결이 종료되었습니다." : statusMsg);
        ShowWindow(app.launcherHwnd, SW_SHOW);
        SetForegroundWindow(app.launcherHwnd);
    }
}

void StartMirrorSession(AppState& app, const std::wstring& ip, uint16_t port) {
    if (ip.empty()) {
        SetLauncherStatus(app, L"PC 주소(Tailscale 또는 LAN IP)를 입력해 주세요.");
        return;
    }

    if (app.launcherHwnd) {
        app.audioMuted = (SendMessageW(app.chkAudio, BM_GETCHECK, 0, 0) != BST_CHECKED);
        app.inputEnabled = (SendMessageW(app.chkInput, BM_GETCHECK, 0, 0) == BST_CHECKED);
        app.startFullscreen = (SendMessageW(app.chkFullscreen, BM_GETCHECK, 0, 0) == BST_CHECKED);
    }

    app.savedHosts.SetLastConnection(ip, port);
    app.activeIp = ip;
    app.activePort = port;
    app.streamW = 0;
    app.streamH = 0;
    app.currentFps = 0.0;
    app.currentMbps = 0.0;
    app.isFullscreen = false;

    if (app.streamHwnd) {
        app.client.Disconnect();
        DestroyWindow(app.streamHwnd);
        app.streamHwnd = nullptr;
    }

    // Build top menu bar for windowed streaming mode
    HMENU menuBar = CreateMenu();
    AppendMenuW(menuBar, MF_STRING, IDM_DISCONNECT, L"연결 해제");
    AppendMenuW(menuBar, MF_STRING, IDM_FULLSCREEN, L"전체화면 (Ctrl+Alt+Enter)");
    AppendMenuW(menuBar, MF_STRING, IDM_FILL_SCREEN, L"화면 채우기");
    AppendMenuW(menuBar, MF_STRING, IDM_TOGGLE_AUDIO, L"소리 (Ctrl+Alt+M)");
    AppendMenuW(menuBar, MF_STRING, IDM_TOGGLE_INPUT, L"원격 입력 (Ctrl+Alt+I)");
    AppendMenuW(menuBar, MF_STRING, IDM_REQUEST_IDR, L"새로고침 (Ctrl+Alt+R)");
    app.streamMenu = menuBar;

    RECT workArea{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    const int waW = workArea.right - workArea.left;
    const int waH = workArea.bottom - workArea.top;
    const int winW = std::min(1440, std::max(960, (waW * 85) / 100));
    const int winH = std::min(900, std::max(600, (waH * 85) / 100));
    const int posX = workArea.left + (waW - winW) / 2;
    const int posY = workArea.top + (waH - winH) / 2;

    app.streamHwnd = CreateWindowExW(
        0,
        L"WinMirrorStreamWindow",
        L"WinMirror - 연결 중...",
        WS_OVERLAPPEDWINDOW,
        posX, posY, winW, winH,
        nullptr,
        menuBar,
        app.hInstance,
        nullptr);

    if (!app.streamHwnd) {
        SetLauncherStatus(app, L"미러링 창 생성에 실패했습니다.");
        return;
    }

    // Disable local IME on the streaming window so keyboard input (including Hangul toggle)
    // is forwarded raw to the remote Windows desktop's own IME.
    ImmAssociateContext(app.streamHwnd, nullptr);

    UpdateStreamMenuChecks(app);
    UpdateStreamWindowTitle(app);

    if (app.launcherHwnd) {
        ShowWindow(app.launcherHwnd, SW_HIDE);
    }

    ShowWindow(app.streamHwnd, SW_SHOW);
    UpdateWindow(app.streamHwnd);
    SetForegroundWindow(app.streamHwnd);

    if (app.startFullscreen) {
        SetBorderlessFullscreen(app, true);
    }

    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);

    mirror::StreamClientCallbacks cbs{};
    HWND targetHwnd = app.streamHwnd;
    cbs.onStreaming = [targetHwnd](uint32_t w, uint32_t h, uint32_t fps, bool hwAccel) {
        auto* info = new StreamInfoPayload{w, h, fps, hwAccel};
        if (!PostMessageW(targetHwnd, WM_APP_STREAMING, 0, reinterpret_cast<LPARAM>(info))) {
            delete info;
        }
    };
    cbs.onStats = [targetHwnd](double fps, double mbps) {
        auto* stats = new StatsPayload{fps, mbps};
        if (!PostMessageW(targetHwnd, WM_APP_STATS, 0, reinterpret_cast<LPARAM>(stats))) {
            delete stats;
        }
    };
    cbs.onDisconnected = [targetHwnd](const std::wstring& reason) {
        auto* msg = new std::wstring(reason);
        if (!PostMessageW(targetHwnd, WM_APP_DISCONNECTED, 0, reinterpret_cast<LPARAM>(msg))) {
            delete msg;
        }
    };

    app.client.Connect(app.streamHwnd, ip, port, app.audioMuted, std::move(cbs));
}

LRESULT CALLBACK StreamWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    AppState* app = g_app;
    if (!app) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    switch (msg) {
        case WM_ERASEBKGND:
            return 1; // D3D11 swapchain owns painting

        case WM_SIZE: {
            const uint32_t w = LOWORD(lParam);
            const uint32_t h = HIWORD(lParam);
            if (w > 0 && h > 0 && wParam != SIZE_MINIMIZED) {
                app->client.ResizeVideo(w, h);
            }
            return 0;
        }

        case WM_KILLFOCUS:
            ReleaseAllRemoteInputs(*app);
            return 0;

        case WM_COMMAND: {
            switch (LOWORD(wParam)) {
                case IDM_DISCONNECT:
                    StopSessionAndShowLauncher(*app, L"연결을 해제했습니다.");
                    return 0;
                case IDM_FULLSCREEN:
                    SetBorderlessFullscreen(*app, !app->isFullscreen);
                    app->client.RequestKeyframe();
                    return 0;
                case IDM_FILL_SCREEN:
                    app->client.SetFillScreen(!app->client.IsFillScreen());
                    UpdateStreamMenuChecks(*app);
                    app->client.RequestKeyframe();
                    return 0;
                case IDM_TOGGLE_AUDIO:
                    app->audioMuted = !app->audioMuted;
                    app->client.SetAudioMuted(app->audioMuted);
                    UpdateStreamMenuChecks(*app);
                    UpdateStreamWindowTitle(*app);
                    return 0;
                case IDM_TOGGLE_INPUT:
                    app->inputEnabled = !app->inputEnabled;
                    if (!app->inputEnabled) {
                        ReleaseAllRemoteInputs(*app);
                    }
                    UpdateStreamMenuChecks(*app);
                    UpdateStreamWindowTitle(*app);
                    return 0;
                case IDM_REQUEST_IDR:
                    app->client.RequestKeyframe();
                    return 0;
                default:
                    break;
            }
            break;
        }

        case WM_APP_STREAMING: {
            std::unique_ptr<StreamInfoPayload> info(reinterpret_cast<StreamInfoPayload*>(lParam));
            if (info) {
                app->streamW = info->width;
                app->streamH = info->height;
                app->targetFps = info->fps;
                app->hwAccel = info->hwAccel;
                UpdateStreamWindowTitle(*app);
            }
            return 0;
        }

        case WM_APP_STATS: {
            std::unique_ptr<StatsPayload> stats(reinterpret_cast<StatsPayload*>(lParam));
            if (stats) {
                app->currentFps = stats->fps;
                app->currentMbps = stats->mbps;
                UpdateStreamWindowTitle(*app);
            }
            return 0;
        }

        case WM_APP_DISCONNECTED: {
            std::unique_ptr<std::wstring> reason(reinterpret_cast<std::wstring*>(lParam));
            std::wstring text = reason ? *reason : L"";
            if (app->streamHwnd == hwnd) {
                StopSessionAndShowLauncher(*app, text);
            }
            return 0;
        }

        // --- Remote Mouse Input ---
        case WM_MOUSEMOVE: {
            if (app->inputEnabled && app->client.IsStreaming()) {
                uint16_t nx = 0, ny = 0;
                if (app->client.MapClientPointToNormalized(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), nx, ny)) {
                    app->client.SendMouseMove(nx, ny);
                }
            }
            return 0;
        }

        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONDBLCLK: {
            if (app->inputEnabled && app->client.IsStreaming()) {
                SetFocus(hwnd);
                SetCapture(hwnd);
                uint16_t nx = 0, ny = 0;
                if (app->client.MapClientPointToNormalized(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), nx, ny)) {
                    app->client.SendMouseMove(nx, ny);
                }
                uint8_t btn = 0;
                if (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONDBLCLK) btn = 1;
                else if (msg == WM_MBUTTONDOWN || msg == WM_MBUTTONDBLCLK) btn = 2;
                app->pressedMouseButtons[btn] = true;
                app->client.SendMouseButton(btn, true);
            }
            return 0;
        }

        case WM_LBUTTONUP:
        case WM_RBUTTONUP:
        case WM_MBUTTONUP: {
            if (app->inputEnabled && app->client.IsStreaming()) {
                uint16_t nx = 0, ny = 0;
                if (app->client.MapClientPointToNormalized(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), nx, ny)) {
                    app->client.SendMouseMove(nx, ny);
                }
                uint8_t btn = 0;
                if (msg == WM_RBUTTONUP) btn = 1;
                else if (msg == WM_MBUTTONUP) btn = 2;
                app->pressedMouseButtons[btn] = false;
                app->client.SendMouseButton(btn, false);
                if (!app->pressedMouseButtons[0] && !app->pressedMouseButtons[1] && !app->pressedMouseButtons[2] &&
                    GetCapture() == hwnd) {
                    ReleaseCapture();
                }
            }
            return 0;
        }

        case WM_MOUSEWHEEL: {
            if (app->inputEnabled && app->client.IsStreaming()) {
                int16_t dy = static_cast<int16_t>(GET_WHEEL_DELTA_WPARAM(wParam));
                app->client.SendMouseWheel(0, dy);
            }
            return 0;
        }

        case WM_MOUSEHWHEEL: {
            if (app->inputEnabled && app->client.IsStreaming()) {
                int16_t dx = static_cast<int16_t>(GET_WHEEL_DELTA_WPARAM(wParam));
                app->client.SendMouseWheel(dx, 0);
            }
            return 0;
        }

        // --- Remote Keyboard Input + Client Hotkeys (Ctrl+Alt+...) ---
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            const bool ctrlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool altDown = (GetKeyState(VK_MENU) & 0x8000) != 0;
            const uint16_t rawVk = static_cast<uint16_t>(wParam & 0xFF);

            if (ctrlDown && altDown) {
                if (rawVk == VK_RETURN) {
                    ReleaseAllRemoteInputs(*app);
                    SetBorderlessFullscreen(*app, !app->isFullscreen);
                    app->client.RequestKeyframe();
                    return 0;
                }
                if (rawVk == 'M') {
                    ReleaseAllRemoteInputs(*app);
                    SendMessageW(hwnd, WM_COMMAND, IDM_TOGGLE_AUDIO, 0);
                    return 0;
                }
                if (rawVk == 'I') {
                    ReleaseAllRemoteInputs(*app);
                    SendMessageW(hwnd, WM_COMMAND, IDM_TOGGLE_INPUT, 0);
                    return 0;
                }
                if (rawVk == 'R') {
                    ReleaseAllRemoteInputs(*app);
                    SendMessageW(hwnd, WM_COMMAND, IDM_REQUEST_IDR, 0);
                    return 0;
                }
                if (rawVk == 'Q') {
                    ReleaseAllRemoteInputs(*app);
                    StopSessionAndShowLauncher(*app, L"연결을 해제했습니다.");
                    return 0;
                }
            }

            if (app->inputEnabled && app->client.IsStreaming()) {
                const uint16_t vk = ResolveVirtualKey(wParam, lParam);
                app->pressedRemoteKeys.insert(vk);
                app->client.SendKeyEvent(vk, true);
                return 0;
            }
            break;
        }

        case WM_KEYUP:
        case WM_SYSKEYUP: {
            if (app->inputEnabled && app->client.IsStreaming()) {
                const uint16_t vk = ResolveVirtualKey(wParam, lParam);
                app->pressedRemoteKeys.erase(vk);
                app->client.SendKeyEvent(vk, false);
                return 0;
            }
            break;
        }

        case WM_SYSCHAR:
            // Suppress Windows menu beep when sending Alt+<key> combos remotely
            return 0;

        case WM_CLOSE:
            StopSessionAndShowLauncher(*app, L"연결을 해제했습니다.");
            return 0;

        default:
            break;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ApplyFont(HWND hwnd, HFONT font) {
    SendMessageW(hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
}

HWND CreateLabel(HWND parent, const wchar_t* text, int x, int y, int w, int h, HFONT font, int id = 0) {
    HWND ctrl = CreateWindowExW(
        0, L"STATIC", text,
        WS_CHILD | WS_VISIBLE | SS_LEFT,
        x, y, w, h,
        parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
        g_app->hInstance, nullptr);
    ApplyFont(ctrl, font);
    return ctrl;
}

HWND CreateButton(HWND parent, const wchar_t* text, int x, int y, int w, int h, int id, DWORD extraStyle = 0) {
    HWND ctrl = CreateWindowExW(
        0, L"BUTTON", text,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON | extraStyle,
        x, y, w, h,
        parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
        g_app->hInstance, nullptr);
    ApplyFont(ctrl, g_app->uiFont);
    return ctrl;
}

LRESULT CALLBACK LauncherWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    AppState* app = g_app;
    if (!app) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    switch (msg) {
        case WM_CREATE: {
            const UINT dpi = GetSystemDpi();
            auto S = [dpi](int v) { return ScaleDpi(v, dpi); };

            const int pad = S(18);
            const int fullW = S(544);
            int y = S(16);

            CreateLabel(hwnd, L"WinMirror — Windows 노트북 초저지연 미러링 클라이언트", pad, y, fullW, S(24), app->uiFontBold);
            y += S(28);
            CreateLabel(hwnd, L"Tailscale을 켜두면 외부에서도 집/사무실 데스크탑에 바로 접속됩니다.", pad, y, fullW, S(20), app->uiFont);
            y += S(30);

            // Section 1: Saved Favorite PCs
            CreateLabel(hwnd, L"즐겨찾기 PC (더블클릭으로 바로 연결)", pad, y, fullW, S(20), app->uiFontBold);
            y += S(22);

            app->savedList = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"LISTBOX", nullptr,
                WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                pad, y, fullW, S(110),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_SAVED_LIST)),
                app->hInstance, nullptr);
            ApplyFont(app->savedList, app->uiFont);
            y += S(118);

            CreateButton(hwnd, L"선택한 PC 연결", pad, y, S(160), S(30), IDC_BTN_CONNECT_SAVED, BS_DEFPUSHBUTTON);
            CreateButton(hwnd, L"즐겨찾기 삭제", pad + S(170), y, S(120), S(30), IDC_BTN_DELETE_SAVED);
            y += S(42);

            // Section 2: Manual IP / Add Bookmark
            CreateLabel(hwnd, L"직접 연결 / 즐겨찾기 추가 (Tailscale IP 또는 LAN IP)", pad, y, fullW, S(20), app->uiFontBold);
            y += S(24);

            CreateLabel(hwnd, L"PC 이름", pad, y + S(4), S(65), S(20), app->uiFont);
            app->editName = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"EDIT", L"집 PC",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                pad + S(70), y, S(130), S(26),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_EDIT_NAME)),
                app->hInstance, nullptr);
            ApplyFont(app->editName, app->uiFont);

            CreateLabel(hwnd, L"IP 주소", pad + S(212), y + S(4), S(52), S(20), app->uiFont);
            app->editIp = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"EDIT", app->savedHosts.LastIp().c_str(),
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                pad + S(266), y, S(160), S(26),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_EDIT_IP)),
                app->hInstance, nullptr);
            ApplyFont(app->editIp, app->uiFont);

            CreateLabel(hwnd, L"포트", pad + S(436), y + S(4), S(34), S(20), app->uiFont);
            std::wstring portStr = std::to_wstring(app->savedHosts.LastPort());
            app->editPort = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"EDIT", portStr.c_str(),
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_NUMBER | ES_AUTOHSCROLL,
                pad + S(472), y, S(72), S(26),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_EDIT_PORT)),
                app->hInstance, nullptr);
            ApplyFont(app->editPort, app->uiFont);
            y += S(34);

            CreateButton(hwnd, L"입력한 주소로 연결", pad, y, S(180), S(30), IDC_BTN_CONNECT_MANUAL);
            CreateButton(hwnd, L"즐겨찾기에 추가", pad + S(190), y, S(150), S(30), IDC_BTN_ADD_SAVED);
            y += S(42);

            // Section 3: Options
            app->chkAudio = CreateWindowExW(
                0, L"BUTTON", L"PC 소리 켜기",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                pad, y, S(130), S(24),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CHK_AUDIO)),
                app->hInstance, nullptr);
            ApplyFont(app->chkAudio, app->uiFont);
            SendMessageW(app->chkAudio, BM_SETCHECK, BST_CHECKED, 0);

            app->chkInput = CreateWindowExW(
                0, L"BUTTON", L"원격 마우스/키보드 제어",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                pad + S(145), y, S(190), S(24),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CHK_INPUT)),
                app->hInstance, nullptr);
            ApplyFont(app->chkInput, app->uiFont);
            SendMessageW(app->chkInput, BM_SETCHECK, BST_CHECKED, 0);

            app->chkFullscreen = CreateWindowExW(
                0, L"BUTTON", L"전체화면으로 시작",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                pad + S(350), y, S(160), S(24),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CHK_FULLSCREEN)),
                app->hInstance, nullptr);
            ApplyFont(app->chkFullscreen, app->uiFont);
            y += S(36);

            // Section 4: LAN Auto-Discovery
            CreateLabel(hwnd, L"같은 네트워크(LAN) 자동 검색 PC (더블클릭으로 연결)", pad, y, fullW, S(20), app->uiFontBold);
            y += S(22);

            app->discoveryList = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"LISTBOX", nullptr,
                WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                pad, y, fullW, S(84),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_DISCOVERY_LIST)),
                app->hInstance, nullptr);
            ApplyFont(app->discoveryList, app->uiFont);
            y += S(94);

            // Section 5: Status & Shortcut hint
            app->statusText = CreateLabel(
                hwnd,
                L"대기 중 · 스트리밍 단축키: Ctrl+Alt+Enter(전체화면), Ctrl+Alt+M(소리), Ctrl+Alt+I(입력), Ctrl+Alt+Q(종료)",
                pad, y, fullW, S(38), app->uiFont, IDC_STATUS_TEXT);

            RefreshSavedHostsList(*app);
            RefreshDiscoveryList(*app);

            app->discovery.Start(mirror::kDefaultDiscoveryPort, [hwnd]() {
                PostMessageW(hwnd, WM_APP_DISCOVERY, 0, 0);
            });
            return 0;
        }

        case WM_APP_DISCOVERY:
            RefreshDiscoveryList(*app);
            return 0;

        case WM_COMMAND: {
            const int id = LOWORD(wParam);
            const int code = HIWORD(wParam);

            if (id == IDC_SAVED_LIST && code == LBN_SELCHANGE) {
                LRESULT sel = SendMessageW(app->savedList, LB_GETCURSEL, 0, 0);
                if (sel >= 0 && static_cast<size_t>(sel) < app->savedHosts.Hosts().size()) {
                    const auto& h = app->savedHosts.Hosts()[static_cast<size_t>(sel)];
                    SetWindowTextW(app->editName, h.name.c_str());
                    SetWindowTextW(app->editIp, h.ip.c_str());
                    std::wstring pStr = std::to_wstring(h.port);
                    SetWindowTextW(app->editPort, pStr.c_str());
                }
                return 0;
            }

            if ((id == IDC_SAVED_LIST && code == LBN_DBLCLK) || id == IDC_BTN_CONNECT_SAVED) {
                LRESULT sel = SendMessageW(app->savedList, LB_GETCURSEL, 0, 0);
                if (sel >= 0 && static_cast<size_t>(sel) < app->savedHosts.Hosts().size()) {
                    const auto& h = app->savedHosts.Hosts()[static_cast<size_t>(sel)];
                    StartMirrorSession(*app, h.ip, h.port);
                } else {
                    StartMirrorSession(*app, GetWindowTextStr(app->editIp),
                                       ParsePortOrDefault(GetWindowTextStr(app->editPort)));
                }
                return 0;
            }

            if (id == IDC_BTN_DELETE_SAVED) {
                LRESULT sel = SendMessageW(app->savedList, LB_GETCURSEL, 0, 0);
                if (sel >= 0 && static_cast<size_t>(sel) < app->savedHosts.Hosts().size()) {
                    app->savedHosts.RemoveAt(static_cast<size_t>(sel));
                    RefreshSavedHostsList(*app);
                    SetLauncherStatus(*app, L"즐겨찾기에서 삭제했습니다.");
                }
                return 0;
            }

            if (id == IDC_BTN_ADD_SAVED) {
                std::wstring name = GetWindowTextStr(app->editName);
                std::wstring ip = GetWindowTextStr(app->editIp);
                uint16_t port = ParsePortOrDefault(GetWindowTextStr(app->editPort));
                if (name.empty()) name = ip;
                if (ip.empty()) {
                    SetLauncherStatus(*app, L"저장할 IP 주소를 입력해 주세요.");
                } else {
                    app->savedHosts.AddOrUpdate(name, ip, port);
                    RefreshSavedHostsList(*app);
                    SetLauncherStatus(*app, L"즐겨찾기에 저장했습니다: " + name + L" (" + ip + L")");
                }
                return 0;
            }

            if (id == IDC_BTN_CONNECT_MANUAL) {
                std::wstring ip = GetWindowTextStr(app->editIp);
                uint16_t port = ParsePortOrDefault(GetWindowTextStr(app->editPort));
                StartMirrorSession(*app, ip, port);
                return 0;
            }

            if (id == IDC_DISCOVERY_LIST && code == LBN_DBLCLK) {
                LRESULT sel = SendMessageW(app->discoveryList, LB_GETCURSEL, 0, 0);
                if (sel >= 0 && static_cast<size_t>(sel) < app->discoveredCache.size()) {
                    const auto& h = app->discoveredCache[static_cast<size_t>(sel)];
                    SetWindowTextW(app->editName, h.name.c_str());
                    SetWindowTextW(app->editIp, h.ip.c_str());
                    std::wstring pStr = std::to_wstring(h.port);
                    SetWindowTextW(app->editPort, pStr.c_str());
                    StartMirrorSession(*app, h.ip, h.port);
                }
                return 0;
            }
            break;
        }

        case WM_CLOSE:
            app->discovery.Stop();
            app->client.Disconnect();
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;

        default:
            break;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ParseCliArgs(AppState& app, std::wstring& cliHost, uint16_t& cliPort) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return;

    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        if ((arg == L"--host" || arg == L"-h") && i + 1 < argc) {
            cliHost = argv[++i];
        } else if ((arg == L"--port" || arg == L"-p") && i + 1 < argc) {
            cliPort = ParsePortOrDefault(argv[++i]);
        } else if (arg == L"--fullscreen" || arg == L"-f") {
            app.startFullscreen = true;
        } else if (arg == L"--no-audio") {
            app.audioMuted = true;
        } else if (arg == L"--no-input") {
            app.inputEnabled = false;
        } else if (!arg.empty() && arg[0] != L'-' && cliHost.empty()) {
            cliHost = arg;
        }
    }

    LocalFree(argv);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    EnableHighDpiAwareness();
    timeBeginPeriod(1);

    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool needUninit = SUCCEEDED(hrCom);

    INITCOMMONCONTROLSEX icc{sizeof(INITCOMMONCONTROLSEX), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        MessageBoxW(nullptr, L"Winsock 초기화에 실패했습니다.", L"WinMirror", MB_ICONERROR | MB_OK);
        if (needUninit) CoUninitialize();
        timeEndPeriod(1);
        return 1;
    }

    AppState app{};
    app.hInstance = hInstance;
    g_app = &app;
    app.savedHosts.Load();

    const UINT sysDpi = GetSystemDpi();
    const int fontH = -ScaleDpi(15, sysDpi);
    app.uiFont = CreateFontW(fontH, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    app.uiFontBold = CreateFontW(fontH, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

    WNDCLASSEXW launcherWc{sizeof(WNDCLASSEXW)};
    launcherWc.lpfnWndProc = LauncherWndProc;
    launcherWc.hInstance = hInstance;
    launcherWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    launcherWc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    launcherWc.lpszClassName = L"WinMirrorLauncherWindow";
    RegisterClassExW(&launcherWc);

    WNDCLASSEXW streamWc{sizeof(WNDCLASSEXW)};
    streamWc.style = CS_DBLCLKS;
    streamWc.lpfnWndProc = StreamWndProc;
    streamWc.hInstance = hInstance;
    streamWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    streamWc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    streamWc.lpszClassName = L"WinMirrorStreamWindow";
    RegisterClassExW(&streamWc);

    std::wstring cliHost;
    uint16_t cliPort = app.savedHosts.LastPort();
    ParseCliArgs(app, cliHost, cliPort);

    if (!cliHost.empty()) {
        app.cliDirectMode = true;
        StartMirrorSession(app, cliHost, cliPort);
    } else {
        const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        RECT rc = {0, 0, ScaleDpi(580, sysDpi), ScaleDpi(570, sysDpi)};
        AdjustWindowRect(&rc, style, FALSE);
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;

        RECT wa{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        const int x = wa.left + ((wa.right - wa.left) - w) / 2;
        const int y = wa.top + ((wa.bottom - wa.top) - h) / 2;

        app.launcherHwnd = CreateWindowExW(
            0,
            L"WinMirrorLauncherWindow",
            L"WinMirror — Windows 노트북 미러링 클라이언트",
            style,
            x, y, w, h,
            nullptr, nullptr, hInstance, nullptr);

        ShowWindow(app.launcherHwnd, nCmdShow);
        UpdateWindow(app.launcherHwnd);
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (app.launcherHwnd && IsWindowVisible(app.launcherHwnd) && IsDialogMessageW(app.launcherHwnd, &msg)) {
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    app.discovery.Stop();
    app.client.Disconnect();
    SetThreadExecutionState(ES_CONTINUOUS);

    if (app.uiFont) DeleteObject(app.uiFont);
    if (app.uiFontBold) DeleteObject(app.uiFontBold);
    g_app = nullptr;

    WSACleanup();
    if (needUninit) CoUninitialize();
    timeEndPeriod(1);
    return 0;
}
