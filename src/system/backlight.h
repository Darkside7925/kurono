// backlight: the internal panel's brightness. two pwm layouts: the legacy pch one
// already driven, and the per-controller one (CTL 0xC8250 + c*0x100, FREQ 0xC8254,
// DUTY 0xC8258). the per-controller one is only read at boot; writing duty needs
// kurono.backlight=1. eDP aux panels are handled the same way.
#pragma once
#include "../kernel/types.h"

namespace Backlight {
void Probe();                 // read only: logs what was found
void SetWritesAllowed(bool on);   // kurono.backlight=1
bool Available();
int  Get();                   // 0..100, -1 unknown
bool Set(int pct);
void Step(int dir);           // the brightness keys: 6 % steps
// idle sleep: the panel dark (duty 0) and back to the level before. false
// when no backlight is driven (the screen is then only painted black).
bool Blank(bool off);
}

// end of file.
