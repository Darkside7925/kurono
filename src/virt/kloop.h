#pragma once
#include "../kernel/types.h"

// the kernel dev loop in one shell command. it starts the alpine build vm, installs
// the transfer tool, builds the kernel inside the guest, boots it as a guest and
// records its log and screen, then returns a summary.
namespace KLoop {
    int Run(uint32_t boot_secs, uint32_t ram_mb, bool clean, const char* guest_cmdline, char* out, int mx);
    // ktest: boot a built kernel (a vfs path) as a guest for boot_secs, snap its
    // screen, judge its log; returns the output length, sets the shell exit status
    // (0 pass, 1 fail, 2 usage). the linux build guest is stopped first.
    int Test(const char* elf, uint32_t boot_secs, uint32_t ram_mb, const char* guest_cmdline, char* out, int mx, int cpus = 1);
}

// end of file.
