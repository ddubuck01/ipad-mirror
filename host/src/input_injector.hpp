#pragma once

#include <windows.h>
#include <cstdint>

namespace mirror {

// Translates remote iPad mouse, scroll, keyboard, and Unicode text events into Windows SendInput calls.
// Automatically switches to relative MOUSEEVENTF_MOVE when a 3D FPS game (e.g. PUBG) hides the OS cursor,
// preventing the classic "camera spins straight to the sky" absolute-coordinate bug!
class InputInjector {
public:
    void SetMonitorRect(RECT rect) { monitorRect_ = rect; }

    void MoveMouseNormalized(uint16_t normX, uint16_t normY);
    void MoveMouseRelative(int16_t dx, int16_t dy);
    void MouseButton(uint8_t button, bool isDown) const;
    void MouseWheel(int16_t deltaX, int16_t deltaY) const;
    void KeyEvent(uint16_t vkCode, bool isDown) const;
    void UnicodeChar(uint16_t utf16CodeUnit) const;

private:
    static bool IsOsCursorVisible();

    RECT monitorRect_{0, 0, 1920, 1080};
    bool hasPrevNorm_ = false;
    bool prevCursorVisible_ = true;
    uint16_t prevNormX_ = 0;
    uint16_t prevNormY_ = 0;
    double accumX_ = 0.0;
    double accumY_ = 0.0;
};

} // namespace mirror
