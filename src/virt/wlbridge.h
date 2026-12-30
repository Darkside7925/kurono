// kurono os: wayland bridge, guest wayland clients as native kurono windows the guest runs kwl-proxy
// (tools/alpine_guest/kwl) as its WAYLAND_DISPLAY. it relays each guest client's wire protocol over
// the third virtio console (hvc2) to here.
#pragma once
#include <stdint.h>

namespace WLBridge {
    void Reset();                                        // vm start / stop: drop every client
    void OnGuestBytes(int idx, const uint8_t* data, int n);  // hvc2 sink (vm thread)
    bool HasWork();                                      // would Poll move anything
    void Sweep();                                        // no vm runs: give buried windows' memory back
    void Poll();                                         // vm thread: server -> guest traffic
    int  Status(char* out, int max);
    int  ClientCount();
}

// end of file.
