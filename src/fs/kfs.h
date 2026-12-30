#pragma once
#include "../kernel/types.h"


#define KFS_MAGIC        0x4B465332u   // "KFS2" - extent-based on-disk format
#define KFS_MAGIC_V1     0x4B465331u   // "KFS1" - legacy direct/indirect format
#define KFS_VERSION      2u
#define KFS_VERSION_COW  3u   // bitmap and inode table can sit anywhere; written by a copy-on-write save
#define KFS_BLOCK_SIZE   4096u
#define KFS_INODE_SIZE   256u          // grew 128->256 to hold more inline extents
#define KFS_INODES_PER_BLOCK  (KFS_BLOCK_SIZE / KFS_INODE_SIZE)   // 16
#define KFS_NAME_MAX     55            // dirent is exactly 64 bytes
#define KFS_ROOT_INODE   1            // inode 0 reserved (means "none"); 1 = root dir

//  an extent: a contiguous run of `len` 4 KB blocks starting at block `start`.
//  len == 0 marks an unused slot.
struct KFSExtent {
    uint32_t start;   // first data block of the run
    uint32_t len;     // number of contiguous 4 KB blocks
} __attribute__((packed));

//  how many extents live inline in the inode, and how many in one overflow block.
//  with a 256-byte inode the fixed header is 72 bytes, leaving 184 bytes -> 23
//  inline extents (8 bytes each). inline data shares that same 184-byte area.
#define KFS_INLINE_EXTENTS  23
#define KFS_INLINE_MAX      (KFS_INLINE_EXTENTS * (uint32_t)sizeof(KFSExtent))  // 184 bytes inline
//  one 4 KB overflow block: a small header (next pointer + count) then extents.
//  (4096 - 8) / 8 = 511 extents per overflow block. each extent can describe a
//  run far larger than a block, so the chain is effectively unbounded.
#define KFS_EXT_PER_OVF     ((KFS_BLOCK_SIZE - 8) / (uint32_t)sizeof(KFSExtent))

enum KFSType : uint32_t { KFS_FREE = 0, KFS_FILE = 1, KFS_DIR = 2, KFS_SYMLINK = 3 };

//  inode flags.
#define KFS_FLAG_INLINE  0x1u   // file content is stored inline in the inode
#define KFS_FLAG_META    0x2u   // mode, uid, gid and mtime are the real ones (older volumes never set them)

//  superblock (block 0). carries the log-structured / checkpoint plumbing fields
//  even though the snapshot writer doesn't use them yet (they're reserved for the
//  log-structured + checkpoint layers and read back as 0 on a v2-snapshot
//  volume).
struct KFSSuper {
    uint32_t magic;          // KFS_MAGIC
    uint32_t version;
    uint32_t block_size;     // 4096
    uint32_t total_blocks;
    uint32_t inode_count;
    uint32_t bitmap_start;   // first block of the free-block bitmap
    uint32_t bitmap_blocks;
    uint32_t inode_start;    // first block of the inode table
    uint32_t inode_blocks;
    uint32_t data_start;     // first data block
    uint32_t free_blocks;    // running free-block count
    uint32_t inode_size;     // 256 in v2 (was implicitly 128 in v1)
    uint32_t checkpoint_gen; // monotonically rising; the cleaner / checkpoint use it
    uint32_t reserved[2];    // the content fingerprint, lo and hi
    uint32_t next_serial;    // KFSInode.serial of the next new inode
    uint32_t crc;            // crc32 of the fields above
} __attribute__((packed));

//  inode - exactly 256 bytes. fixed 72-byte header + 184-byte inline area that
//  holds either KFS_INLINE_EXTENTS extents OR (for a tiny file) inline data. an
//  overflow block chain extends the extent list with no size cap.
struct KFSInode {
    uint32_t type;           // KFSType
    uint16_t mode;           // unix rwxrwxrwx
    uint16_t uid;
    uint16_t gid;
    uint16_t gid_pad;        // (kept for layout symmetry)
    uint16_t flags;          // KFS_FLAG_*
    uint64_t size;           // bytes - 64-bit so files exceed 4 GB
    uint32_t ctime, mtime, atime;
    uint32_t nlink;
    uint32_t blocks;         // total data blocks across all extents
    uint32_t ext_count;      // number of valid extents (inline + overflow)
    uint32_t ext_overflow;   // first overflow block, or 0
    uint32_t serial;         // which file this is: a reused inode number gets a new one, 0 on volumes before that
    uint8_t  _hdrpad[18];    // pad the fixed header to exactly 72 bytes
    union {
        KFSExtent extent[KFS_INLINE_EXTENTS];   // inline extent list
        uint8_t   inline_data[KFS_INLINE_MAX];  // OR tiny-file content
    };
} __attribute__((packed));

//  one extent-overflow block: next-pointer + count, then a packed extent array.
//  chained off KFSInode.ext_overflow for files/dirs that exceed the inline slots.
//
struct KFSExtOverflow {
    uint32_t next;           // next overflow block, or 0
    uint32_t count;          // valid extents in this block
    KFSExtent ext[KFS_EXT_PER_OVF];
} __attribute__((packed));

//  directory entry - exactly 64 bytes; a directory's data blocks are arrays of
//  these (64 entries/block), inode==0 marks a free slot.
struct KFSDirEnt {
    uint32_t inode;          // 0 = empty slot
    uint16_t name_len;
    uint16_t type;           // KFSType hint for listings
    char     name[KFS_NAME_MAX + 1];   // 56 bytes -> 64 total
} __attribute__((packed));

//  a name longer than KFS_NAME_MAX goes on in the slots right after its entry, in the
//  same block: inode = KFS_DIRENT_CONT, name_len = 0, 56 more bytes in name.
#define KFS_DIRENT_CONT  0xFFFFFFFFu
#define KFS_LONG_NAME    255

//  one entry of a directory, for the code that works by inode number.
struct KFSItem {
    uint32_t ino;
    uint32_t type;                     // KFSType
    char     name[KFS_LONG_NAME + 1];
};

//  block i/o backend (count = number of 4 KB blocks).
typedef bool (*KFSReadFn)(uint64_t block, uint32_t count, void* buf, void* ctx);
typedef bool (*KFSWriteFn)(uint64_t block, uint32_t count, const void* buf, void* ctx);

//  benchmark / diagnostic counters the bench harness reads to show per-op extent
//  efficiency without instrumenting the driver.
struct KFSStats {
    uint64_t files_written;
    uint64_t dirs_made;
    uint64_t extents_used;     // total extents allocated (1 per contiguous file = ideal)
    uint64_t inline_files;     // files stored without any data block
    uint64_t bytes_written;
};

class KFS {
#include "kfs_class.inc"
};
//  a second, independent instance of the same code: the snapshot a save is writing
//  while KFS stays mounted and readable.
class KFSNext {
#include "kfs_class.inc"
};
// end of file.
