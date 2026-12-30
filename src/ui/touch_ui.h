#pragma once
// touchpad gestures for the desktop: the touchpad's thread posts them, the gui's
// finger pump takes them. left and right slide between workspaces and follow the
// fingers, up opens the overview, down closes it; pinch and hold go to the wayland
// program under the pointer.

namespace TouchUI {

enum Kind { SWIPE = 0, PINCH = 1, HOLD = 2 };
enum Phase { BEGIN = 0, UPDATE = 1, END = 2 };

// swipe: BEGIN a=fingers; UPDATE b=dx um, c=dy um; END a=cancelled, b,c=speed um/s.
// pinch: BEGIN a=fingers; UPDATE a=dx um, b=dy um, c=scale x65536, d=degrees x256; END a=cancelled.
// hold: BEGIN a=fingers; END a=cancelled.
void Post(int kind, int phase, int a, int b, int c, int d);
void Pump(int gx, int gy);                  // gui thread

}  // namespace TouchUI
// end of file.
