#pragma once
#include "../kernel/types.h"

// DumpAll logs the cpu, pci, usb, display, block and network. Heartbeat logs
// uptime and input counters so the log can tell frozen from a dead input device.
namespace HwInfo {
    void NoteScancode(uint8_t sc);     // ps/2 keyboard byte
    void NoteUsbKeyboard();
    void NoteMouseEvent();             // any mouse event reaching the ring
    void NoteUsbMouse();
    void NotePoll();                   // desktop input loop polled the keyboard
    void DumpAll();
    // read-only dump of the Intel display engine (pipes, planes, transcoder DDI
    // function, DDI buffers, power wells) for 8086:7D67. maps BAR0 uncached through
    // kdf and only ever READS; nothing is written. grep "[idisp]".
    void DumpIntelDisplay();
    void Heartbeat();
    // one-shot log of every keyboard candidate: i8042 state + what the ps/2 keyboard
    // answered at init, usb keyboards bound, interrupt transfers completed per device.
    // `sample` is 1 or 2 (a second look later in the boot).
    void KbDiag(int sample);
    // `kos hwreport`: the plain-text hardware report (format in docs/developers/
    // hwreport.md, same lines as tools/hwreport/linux-hwreport.sh). writes into
    // buf (NUL terminated) and returns its length, or 0 when another report is
    // already running. read only: config reads through the kld broker's lock,
    // nothing is written to hardware.
    int Report(char* buf, int cap);
}

// end of file.
