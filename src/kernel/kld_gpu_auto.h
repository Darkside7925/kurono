// this starts the graphics container for programs, and the intel gpu runs render
// only. kurono.igpu.render=0 never starts it, =1 starts it after the desktop, else by hand.
#pragma once
#include "types.h"

// which gpu serves programs: one container has /dev/dri at a time, intel goes
// first and nvidia is the fallback. a family reports how its start ended, and
// FAILED also later, when a serving container is gone for good. one that is
// being restarted has not failed.
//   kurono.gpu=intel|nvidia|off   (0 = off, anything else: automatic)
namespace KldGpu {
enum State  { STARTING = 0, SERVING, NOT_HERE, REFUSED, FAILED };
enum Choice { AUTO = 0, INTEL, NVIDIA, OFF };
void   Report(const char* family, State s, const char* why);
State  Get(const char* family);     // STARTING until something is reported
Choice Wanted();
}

namespace KldGpuAuto {
void BootInit(const char* cmdline);
void Entry();                       // kernel process
// start it now, when this boot has not (no driver file or firmware yet). 0 = it serves.
int  StartNow(uint32_t wait_ms, const char** why);
int  Status(char* out, int cap);    // one line for settings
}
