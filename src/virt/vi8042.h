// a minimal virtual i8042 for a guest that probes one: config byte, self tests, keyboard commands
// answered ACK, no aux device with RESEND so a mouse probe fails fast. host can type queued
// set-1 scancodes through port 0x60 with IRQ1.
#pragma once
#include "../kernel/types.h"

namespace VI8042 {
    void Reset();
    // ports 0x60 / 0x64; false for any other port
    bool HandlePort(uint16_t port, bool is_out, uint32_t& value);
    // vm thread: raise IRQ1 while keyboard bytes wait (call from the device tick)
    void Tick();
    // any thread: queue set-1 scancodes / type ascii text
    void InjectScancode(uint8_t sc);
    int  InjectText(const char* s);           // returns characters queued
    bool InjectKeyName(const char* name);     // enter, esc, tab, backspace, up, down, left, right
}

// end of file.
