// the workshop's agent inside the Kurono under test. it runs only when the hypervisor that started
// this kernel left a channel (multiboot2 tag 0x4B43, virt/work_chan.h). it does what the Kurono
// outside asks: shell lines, programs, input, the text on the screen, and files.
#pragma once
#include "../kernel/types.h"

namespace WorkAgent {
    void SetTag(uint64_t addr, uint32_t len, uint32_t version);   // while the boot tags are read
    bool Active();                                                 // this kurono is a test guest
    void Start();                                                  // the scheduler can take processes
    void DesktopUp();
}

// end of file.
