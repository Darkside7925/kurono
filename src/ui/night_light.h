#pragma once
#include "../kernel/types.h"

// the night light, a warm tint applied when the frame is presented. it has a strength
// and an optional daily schedule, and a manual toggle holds until the next schedule edge.

namespace NightLight {

void Init();                 // read the saved settings and apply them
bool IsOn();
void Set(bool on);           // manual on/off, saved
void Toggle();
int  Strength();
void SetStrength(int pct);   // 10..100, saved, applied live when on
bool ScheduleOn();
void SetSchedule(bool on);   // saved; turning it on applies the current window
void SetRange(int from, int to);   // minutes after midnight, saved, applied at once when the schedule is on
int  FromMinutes();
int  ToMinutes();
// called every desktop frame; cheap, checks the clock once a few seconds.
void Tick();

}  // namespace NightLight

// end of file.
