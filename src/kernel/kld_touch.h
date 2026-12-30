#pragma once
#include <stdint.h>
// the kernel half of the touchpad: the driver container sends every report here, the
// engine (kld/input/tp_engine.c) turns it into pointer, buttons, scrolling and
// gestures, with the settings and the keyboard at hand. kurono.tp.v2=0 refuses the
// reports, and the container then works them out itself as before.

struct tp_wire;

namespace KldTouch {

bool Enabled();                              // false with kurono.tp.v2=0
int  Frame(const tp_wire& w);                // 0, or -1 when refused
void Gone();                                 // the driver is gone: release everything

// the check of its start (kld_touch_check.cpp). the container's own view, once a second: the
// numbers are LX_TPS_* in kld/tests/i2chid_init.c. not in kld_broker.h: that file is the driver interface,
// and every other driver container would have to be built again for it.
constexpr uint64_t KLD_OP_TP_STATE = 0x0074;   // a0 = bits, a1 = pad interrupts, a2 = reports read by hand
enum : uint32_t { TPS_NAMED = 1, TPS_CLIENT = 2, TPS_BOUND = 4, TPS_LEVEL = 8, TPS_LOW = 16, TPS_POLLING = 32 };
void ContainerState(uint32_t pid, uint32_t flags, uint32_t came, uint32_t rescues);
void Counts(uint32_t* reports, uint32_t* moves);   // since the start of the pc
void DesktopUp();
void StartCheck();
int  NewStarts();

}  // namespace KldTouch
// end of file.
