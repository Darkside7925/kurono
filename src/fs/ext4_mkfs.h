#pragma once
// format() writes a whole ext4 filesystem through the two block callbacks in Ext4DevOps. Sizes run
// from 64 MiB to 2 TiB with 4 KiB blocks, and a 1 TiB format writes only the metadata. Every write
// must lie inside [dev.part_offset, dev.part_offset + bytes). Anything outside is refused and format
// fails.

#include "../kernel/types.h"
#include "../linux/ext4.h"   // Ext4DevOps, Ext4BlockRead/Write/Flush

// Options.  Zero means "use the default" for block_size (4096) and
// inode_ratio (16384).  journal_blocks == 0 selects the auto size from
// INTERFACES.md section 3: 64 MiB below 128 GiB, 256 MiB at or above it,
// clamped so it always fits and a 1 TiB format stays far from "write it all".
struct Ext4MkfsOpts {
    const char* label;        // volume label, at most 16 bytes (null = none)
    uint32_t block_size;      // 0 -> 4096; 2048 or 4096 accepted
    uint32_t inode_ratio;     // 0 -> 16384 bytes per inode
    uint32_t journal_blocks;  // 0 -> auto (see above)
    bool     journal;         // true -> internal jbd2 journal (inode 8)
    uint8_t  uuid[16];        // all zero -> generate one
};

namespace Ext4Mkfs {

// Format `bytes` bytes of the volume described by `dev` as ext4.  `dev.write`
// must be non-null.  Calls `progress` (if non-null) with 0..100.  Returns 0 or
// a negative errno (-22 EINVAL, -28 ENOSPC, -5 EIO).
int Format(const Ext4DevOps& dev, uint64_t bytes, const Ext4MkfsOpts& o,
           void (*progress)(uint32_t pct, void* a), void* a);

// Create the data-volume skeleton directories that INTERFACES.md section 4.2
// puts at the volume root: home root apps opt etc var srv.  Mounts the freshly
// formatted volume with the driver, mkdirs the missing ones, unmounts.  Call
// after Format.  Returns 0 or a negative errno.
int MakeLayout(const Ext4DevOps& dev);

}
