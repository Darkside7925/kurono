// kurono os - virtio-console host device (hvc0 / hvc1 in the guest) a plain (single port, no
// multiport) virtio console. queue 0 carries host to guest bytes, queue 1 guest to host bytes.
#pragma once
#include <stdint.h>

namespace GuestConsole {
    static const int MAX_CONSOLES = 4;   // hvc0 login, hvc1 guest agent, hvc2 wayland bridge, hvc3 guest audio

    bool Init(int idx, uint8_t irq, const char* name);   // vm creation, vm thread
    bool HasWork(int idx);                               // input for the guest is waiting
    void Poll(int idx);                                  // vm thread: deliver pending input

    // any thread
    int  Write(int idx, const void* data, int n);        // host -> guest, returns bytes queued
    // guest -> host bytes are handed to this sink on the vm thread
    void SetSink(int idx, void (*sink)(int idx, const uint8_t* data, int n));
    // optional gate for the guest -> host queue: while it returns false the
    // pending transmit buffers are left in the queue, so the guest blocks
    void SetFlow(int idx, bool (*ready)(int idx));
    int  InputSpace(int idx);
    bool DriverReady(int idx);                           // guest driver is up (DRIVER_OK)
    void SetSize(int idx, int cols, int rows);           // terminal size, sent as a config change
    uint64_t BytesOut(int idx);
    uint64_t BytesIn(int idx);
    void ResetRings(int idx);
    void ReleaseAll();                                   // vm teardown
}

// end of file.
