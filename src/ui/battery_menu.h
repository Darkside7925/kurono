// battery menu: the popup under the menu bar battery icon (batt pair).
// level, the time estimate, a Battery saver switch and a link to Settings > Power.
// drawn above the windows by the desktop compose, clicks routed ahead of the taskbar.
#pragma once
#include "../kernel/types.h"

namespace BatteryMenu {
    void Toggle(int anchor_cx, int screen_w);   // open under the icon centred at anchor_cx, or close
    void Close();
    bool IsOpen();
    bool IsAnimating();                         // open or still fading: the desktop keeps rendering
    void Render();
    // a left click. true when the click was inside the panel (consumed); a click outside closes
    // the menu and returns false so it still reaches whatever is under it.
    bool HandleClick(int mx, int my);
    bool HandleKey(int key);                    // Esc closes; true when consumed
}
