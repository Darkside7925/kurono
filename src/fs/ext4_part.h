#pragma once
// finds an ext4 volume that lives in a GPT partition instead of on a whole disk. The finder walks the
// GPT of every registered block device and asks each entry for an ext4 superblock. A real nvme disk
// keeps its ext4 in a partition (the installed guest's KURONO-LINUX), so a lookup at byte 1024 of a
// whole device is not enough. The caller checks the disk model for the qemu-only rules. It only reads:
#include "../kernel/types.h"

struct Ext4PartLoc {
    int      bd;           // BlockDev index
    uint64_t start_lba;    // partition's first lba
    uint64_t sectors;      // partition length in sectors
    uint32_t sector_size;  // bytes per sector of the disk
    char     name[37];     // gpt name, truncated to ascii
    uint64_t byte_offset() const { return start_lba * (uint64_t)sector_size; }
};

class Ext4Part {
public:
    // first GPT partition named `want` (exact, null = any name) whose superblock
    // magic is ext4's. 0 = found, -1 = none.
    static int FindNamed(const char* want, Ext4PartLoc* out);
};

// end of file.
