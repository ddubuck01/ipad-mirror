#pragma once

#include <windows.h>
#include <cstdint>

namespace mirror {

// Translates remote iPad mouse, scroll, keyboard, and Unicode text events into Windows SendInput calls.
class InputInjector {
public:
    void SetMonitorRect(RECT rect) { monitorRect_ = rect; }

    void MoveMouseNormalized(uint16_t normX, uint16_t normY) const;
    void MouseButton(uint8_t button, bool isDown) const;
    void MouseWheel(int16_t deltaX, int16_t deltaY) const;
    void KeyEvent(uint16_t vkCode, bool isDown) const;
    void UnicodeChar(uint16_t utf16CodeUnit) const;

private:
    RECT monitorRect_{0, 0, 1920, 1080};
};

} // namespace mirror
