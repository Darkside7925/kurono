// battery: charge level, charging state and time estimate. the kernel has no acpi
// interpreter, so the acpi container (kurono.kld.acpi=1) writes one small file with
// the status, and the kernel reads it. without the file no battery is shown.
#pragma once
#include "../kernel/types.h"

namespace Battery {
enum State : uint8_t { S_UNKNOWN = 0, S_CHARGING, S_DISCHARGING, S_FULL };
void  Tick();            // cheap; rereads the source every 5 s
bool  Present();
int   Percent();
State GetState();
int   Minutes();         // -1 unknown
// "72%, 2 h 10 min left" / "Charging, 40 min until full"
void  Describe(char* out, int cap);
// fake source for QEMU and tests: kurono.battfake=PCT[,drain_pct_per_min[,charging]].
// never active without that boot flag. copies the reading into the file-backed
// one only while set, and time advances it by drain pct per minute.
void  SetFake(int pct, int drain_pct_per_min, bool charging);
// test injection: pin a reading with no drain (kurono.batttest=1).
void  SetFakeReading(int pct, State st, int minutes);
}

// end of file.
