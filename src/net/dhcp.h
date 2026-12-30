#pragma once
// a minimal dhcp client for eth0: it waits for a link, sends discover and request,
// and applies the lease. it renews at t1, rebinds at t2 and revalidates after a flap.

#include "../kernel/types.h"

class Dhcp {
public:
    static void Tick();                                   // call every ~10 ms
    static void Restart();   // the uplink changed
    // returns true if the frame was a dhcp reply for us (consumed)
    static bool OnFrame(const uint8_t* data, uint16_t length);
    static bool IsBound();

    // status for the settings page + diagnostics
    static const char* StateString();
    static uint32_t LeaseSeconds();
    static uint32_t LeaseRemainingSeconds();
    static uint32_t GetServer();
    static uint32_t GetPrimaryDNS();
    static uint32_t GetSecondaryDNS();
};
// end of file.
