#pragma once
#include "../kernel/types.h"

// on-screen indicator view (volume, brightness, lock keys, layout, ...). draws the
// state the system side records in src/system/osd.h as a small pill in the overlay
// pass: springs in, updates in place when the same key is pressed again, springs
// out. it only draws: no hit test, no focus, never blocks input. kernel build only.
//

namespace OsdView {

// draw the pill if one is showing. call last in the overlay pass, after the toasts.
// safe to call more than once per frame (damage passes): the motion is a function
// of the clock, not of the call count.
void Render();

// true while the pill is on screen or still animating: callers that cache the scene
// behind the pointer (the titlebar drag backdrop) must not cache it then.
bool Visible();

}

// end
