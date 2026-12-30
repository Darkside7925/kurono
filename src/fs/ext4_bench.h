#pragma once
#include "../kernel/types.h"

// ext4_bench is a headless ext4 throughput benchmark, the ext4 twin of kfs_bench. It runs only when
// the kurono.ext4bench token is on the command line (parsed in kurono_kernel.cpp). It measures the
// ext4 driver on the attached ext4 volume, for example the qemu SATA image that ext4img.sh builds, and
// writes every number to serial:

class Ext4Bench {
public:
    //  run the suite against the mounted ext4 volume. Returns false if ext4 is
    //  not mounted or is read-only. The caller mounts/unmounts around it.
    static bool Run();
    // the runner's block callbacks report every device call here: direction, byte count,
    // whether it was a sub-sector read-modify-write, and the tsc cycles it took.
    static void DevAccount(bool write, uint32_t len, bool rmw, uint64_t cycles);
    //  device-call accounting around a block of I/O the kernel does not own end to end,
    //  e.g. the syscall-path bench the user program runs: mark before it, report after.
    //  prints the same counters as the bench phases, prefixed [EXT4UBENCH].
    static void DevMark();
    static void DevReport(const char* phase);
};
