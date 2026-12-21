#include "input_injector.hpp"

#include <algorithm>

namespace mirror {

namespace {

bool IsExtendedVirtualKey(uint16_t vk) {
    switch (vk) {
        case VK_RCONTROL:
        case VK_RMENU:
        case VK_INSERT:
        case VK_DELETE:
        case VK_HOME:
        case VK_END:
        case VK_PRIOR:
        case VK_NEXT:
        case VK_LEFT:
        case VK_UP:
        case VK_RIGHT:
        case VK_DOWN:
        case VK_DIVIDE:
        case VK_LWIN:
        case VK_RWIN:
        case VK_APPS:
            return true;
        default:
            return false;
    }
}

} // namespace

void InputInjector::MoveMouseNormalized(uint16_t normX, uint16_t normY) const {
    // Keep display & screensaver awake on remote input
    SetThreadExecutionState(ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);

    const int virtLeft = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int virtTop = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int virtW = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
    const int virtH = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));

    const double monW = static_cast<double>(std::max<LONG>(1, monitorRect_.right - monitorRect_.left));
    const double monH = static_cast<double>(std::max<LONG>(1, monitorRect_.bottom - monitorRect_.top));

    const double px = static_cast<double>(monitorRect_.left) + (static_cast<double>(normX) / 65535.0) * (monW - 1.0);
    const double py = static_cast<double>(monitorRect_.top) + (static_cast<double>(normY) / 65535.0) * (monH - 1.0);

    const LONG absX = static_cast<LONG>(((px - virtLeft) * 65535.0) / static_cast<double>(std::max(1, virtW - 1)));
    const LONG absY = static_cast<LONG>(((py - virtTop) * 65535.0) / static_cast<double>(std::max(1, virtH - 1)));

    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dx = std::clamp<LONG>(absX, 0, 65535);
    input.mi.dy = std::clamp<LONG>(absY, 0, 65535);
    input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    SendInput(1, &input, sizeof(INPUT));
}

void InputInjector::MouseButton(uint8_t button, bool isDown) const {
    INPUT input{};
    input.type = INPUT_MOUSE;

    switch (button) {
        case 0: // Left
            input.mi.dwFlags = isDown ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
            break;
        case 1: // Right
            input.mi.dwFlags = isDown ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
            break;
        case 2: // Middle
            input.mi.dwFlags = isDown ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
            break;
        default:
            return;
    }

    SendInput(1, &input, sizeof(INPUT));
}

void InputInjector::MouseWheel(int16_t deltaX, int16_t deltaY) const {
    if (deltaY != 0) {
        INPUT input{};
        input.type = INPUT_MOUSE;
        input.mi.dwFlags = MOUSEEVENTF_WHEEL;
        input.mi.mouseData = static_cast<DWORD>(static_cast<int32_t>(deltaY));
        SendInput(1, &input, sizeof(INPUT));
    }
    if (deltaX != 0) {
        INPUT input{};
        input.type = INPUT_MOUSE;
        input.mi.dwFlags = MOUSEEVENTF_HWHEEL;
        input.mi.mouseData = static_cast<DWORD>(static_cast<int32_t>(deltaX));
        SendInput(1, &input, sizeof(INPUT));
    }
}

void InputInjector::KeyEvent(uint16_t vkCode, bool isDown) const {
    if (vkCode == 0 || vkCode > 0xFE) {
        return;
    }

    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = vkCode;
    input.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vkCode, MAPVK_VK_TO_VSC));
    input.ki.dwFlags = 0;
    if (IsExtendedVirtualKey(vkCode)) {
        input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    }
    if (!isDown) {
        input.ki.dwFlags |= KEYEVENTF_KEYUP;
    }
    SendInput(1, &input, sizeof(INPUT));
}

void InputInjector::UnicodeChar(uint16_t utf16CodeUnit) const {
    if (utf16CodeUnit == 0) {
        return;
    }
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = 0;
    inputs[0].ki.wScan = utf16CodeUnit;
    inputs[0].ki.dwFlags = KEYEVENTF_UNICODE;

    inputs[1] = inputs[0];
    inputs[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
    SendInput(2, inputs, sizeof(INPUT));
}

} // namespace mirror
