// a multiboot2 loader that boots the kernel as a guest of its own hypervisor. it
// enters the guest the way grub does, with a command line, memory map and a
// framebuffer inside guest ram so the host can read the screen.
#pragma once
#include "../kernel/types.h"

namespace MB2Boot {
    // framebuffer geometry the guest is given
    constexpr uint32_t FB_W = 1280, FB_H = 800, FB_BPP = 32;
    constexpr uint32_t FB_PITCH = FB_W * 4;

    // copy the PT_LOAD segments of `elf` to their physical addresses in guest
    // RAM (bss zeroed), build the multiboot2 info right after the image and
    // report where to enter. guest RAM must already exist (CreateVM). false,
    // with a reason in Error(), when the image is not a usable multiboot2
    // ELF64 or does not fit.
    bool Load(const uint8_t* elf, uint64_t size, const char* cmdline,
              uint32_t* entry, uint32_t* mbi);
    const char* Error();
    // guest-physical framebuffer address (valid after Load), 0 if none
    uint64_t FramebufferGPA();
    // the workshop's channel (work_chan.h): Load places it when asked before, 0 = none
    void WantChannel(bool on);
    uint64_t ChannelGPA();
}

// end of file.
