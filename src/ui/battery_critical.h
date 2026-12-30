// critical battery panel: the 60 second countdown (batt pair).
// The state lives in PowerSaver (CriticalActive / CriticalSeconds); this only draws it
// and sends Cancel. Modal while it shows: every click is swallowed, Esc or Enter cancels.
#pragma once
#include "../kernel/types.h"

namespace BatteryCritical {
    bool IsActive();                            // the panel is up (or still fading out)
    void Render();
    bool HandleClick(int mx, int my);           // true: swallowed (modal)
    bool HandleKey(int key);                    // true: swallowed
}
