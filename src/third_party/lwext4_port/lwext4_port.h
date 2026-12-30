//  kurono os - lwext4 bridge (third_party/lwext4)
//
//  lwext4 is ported here for the one job Kurono's own ext4 driver does not do:
//  replaying a dirty jbd2 journal. It is a small, well-tested BSD-licensed
//  library and its replay path is what makes a writable mount of an unclean
//  ext4 safe instead of destructive. The existing driver keeps doing all
//  normal I/O (it is faster and already wired into the VFS).
//
//  Threading (step 1): lwext4 has no internal locking. Every call into this
//  bridge takes ONE global CpuGuard spinlock, so two callers can never run a
//  mount/replay at once. The lock is a plain spinlock (interrupts stay on);
//  callers do device I/O while holding it, which is acceptable because the
//  only user is mount-time recovery. Anything that needs concurrent lwext4
//  access must grow real per-fs locks first.
//
//  The bridge's block callbacks speak the same signature as Ext4BlockRead /
//  Ext4BlockWrite and receive ABSOLUTE device byte offsets (the caller passes
//  the partition's byte offset in part_off, and the callbacks already add
//  their own partition base - exactly like Ext4::Mount's callbacks do).

#pragma once

#include "../../kernel/types.h"

class LwExt4 {
public:
    typedef int (*ReadFn)(uint64_t byte_offset, uint32_t len, void* buf,
                          void* dev_ctx);
    typedef int (*WriteFn)(uint64_t byte_offset, uint32_t len,
                           const void* buf, void* dev_ctx);
    typedef bool (*FlushFn)(void* flush_ctx);

    // Replay the journal of the filesystem at part_off if it needs it.
    //   rd/wr      : block callbacks (absolute device offsets)
    //   part_off   : byte offset of the filesystem on the device
    //   part_bytes : filesystem size in bytes
    //   sector     : device physical sector size (512 or 4096)
    // Returns:
    //    1  journal had entries and was replayed (fs is clean now)
    //    0  the log was empty; nothing to do
    //   -1  replay needed but failed / unsupported feature / bad superblock
    //   -2  filesystem is unclean but has no journal (ext2): caller must
    //       stay read-only, there is nothing to replay
    // flush: the device's cache flush, used before the log is marked empty (null = none). RECOVER
    // stays set in the superblock: the mount that asked decides what the volume is now. (satoru)
    static int ReplayJournal(ReadFn rd, WriteFn wr, void* dev_ctx,
                             uint64_t part_off, uint64_t part_bytes,
                             uint32_t sector = 512, FlushFn flush = nullptr,
                             void* flush_ctx = nullptr);
    // Read one file (absolute path, e.g. "/boot/grub/custom.cfg") into buf.
    //   returns 0 ok, 1 not found, negative on error. *out_len gets the bytes.
    // Read-only mount; no write callback is needed but one may be supplied.
    static int ReadFile(ReadFn rd, WriteFn wr, void* dev_ctx,
                        uint64_t part_off, uint64_t part_bytes, uint32_t sector,
                        const char* path, void* buf, uint32_t max,
                        uint32_t* out_len);

    // Create or replace one file. lwext4 maintains the htree index and the
    // metadata checksums, which Kurono's own ext4 driver does not do. The
    // filesystem must be clean (the caller checks that). Returns 0 ok.
    static int WriteFile(ReadFn rd, WriteFn wr, void* dev_ctx,
                         uint64_t part_off, uint64_t part_bytes, uint32_t sector,
                         const char* path, const void* data, uint32_t len);

    // calls, replayed, failed
    static void Stats(uint64_t* out3);
};
