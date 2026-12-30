//  kurono os - guest audio bridge
//
//  the guest's pulseaudio pipe sink writes raw pcm to /dev/hvc3. the guest
//  side (kwl-audio in tools/alpine_guest) sets the tty to raw mode,
//  sends one 16 byte format header and then interleaved frames. this side
//  turns those bytes into a normal kurono mixer stream, so guest apps are
//  heard through the same mixer, master volume and eq as native programs.
//
//  the byte ring is single producer / single consumer: the vm thread is the
//  only one that appends (the virtio console sink) and the only one that
//  drains (Pump from the vm host loop), so no lock is needed.
#pragma once
#include <stdint.h>

namespace VAudio {
    // hvc3 sink callback, called on the vm thread
    void OnGuestBytes(int idx, const uint8_t* data, int n);

    // flow control for the hvc3 virtio queue: false while the ring is full, so
    // the guest's writes block and pulseaudio paces itself to real time
    // instead of dumping a whole track into the mixer at once.
    bool CanAccept(int idx);

    // drain the ring into the audio mixer; called from the vm host loop
    void Pump();
    bool HasWork();     // samples queued or a stream open

    // close the mixer stream and forget the guest format (vm teardown)
    void Reset();

    // kurono.vaudio.trace=1: one line per second with the queue depths, and a
    // timestamped line for every full-scale click the guest sends, so the end-to-end
    // delay can be compared with the guest's own clock.
    void SetTrace(bool on);
    // kurono.vaudio.lowlat=0 restores the old deep queues (0.68 s ring + a full
    // 0.68 s mixer ring, about 2 s behind the guest's video); default is a
    // shallow queue that keeps the audio within ~0.2 s of the guest
    void SetLowLat(bool on);
    void SetSilenceClose(bool on);   // kurono.vaudio.silclose=0
    bool TraceOn();

    // human readable one line for `vm status`
    int  Status(char* out, int max);
}

// end of file.
