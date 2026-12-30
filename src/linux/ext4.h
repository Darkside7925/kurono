#pragma once
//  kurono os - ext4 filesystem driver (read/write)
//  full ext4 support for accessing the linux partition from kurono

#include "../kernel/types.h"

#define EXT4_SUPER_MAGIC       0xEF53
#define EXT4_ROOT_INO          2
#define EXT4_NAME_LEN          255
#define EXT4_NDIR_BLOCKS       12
#define EXT4_IND_BLOCK         12
#define EXT4_DIND_BLOCK        13
#define EXT4_TIND_BLOCK        14
#define EXT4_N_BLOCKS          15
#define EXT4_BLOCK_SIZE_MIN    1024
#define EXT4_BLOCK_SIZE_MAX    65536
// one table for every mounted volume. Each slot names its volume. Firefox alone keeps hundreds
// of files open on the data volume. LinuxFd keeps an int slot, so its size does not change.
#define EXT4_MAX_OPEN_FILES    1024
#define EXT4_MAX_PATH          4096
#define EXT4_DIR_ENTRY_BUF     4096
// this is the shared inode cache, keyed by ino. with 32 slots the ext4 stress
// (kurono.ext4test) hit the table, and 64 is clean.
#define EXT4_ICACHE_MAX        128
// datafs: the cache is allocated per volume at its first mount, EXT4_ICACHE_MAX entries unless
// the mount asks for more (Ext4Vol::Mount: the fd table size + EXT4_ICACHE_MAX, so every global
// fd slot can name its own inode); kurono.ext4.icache=N sets the legacy volume's size.
#define EXT4_ICACHE_LIMIT      16384
// the metadata block cache (ext4.cpp, "metadata block cache") holds blocks of up to
// this size; a filesystem with a bigger block size bypasses it. the jbd2 engine
// caps its block size with the same constant.
#define EXT4_BCACHE_BLOCK_MAX  4096

// inode flags
#define EXT4_EXTENTS_FL        0x00080000
#define EXT4_INDEX_FL          0x00001000

// file types in directory entries
#define EXT4_FT_UNKNOWN        0
#define EXT4_FT_REG_FILE       1
#define EXT4_FT_DIR            2
#define EXT4_FT_CHRDEV         3
#define EXT4_FT_BLKDEV         4
#define EXT4_FT_FIFO           5
#define EXT4_FT_SOCK           6
#define EXT4_FT_SYMLINK        7

// s_ifmt bits
#define EXT4_S_IFDIR           0x4000
#define EXT4_S_IFREG           0x8000
#define EXT4_S_IFLNK           0xA000
#define EXT4_S_IFMT            0xF000

struct Ext4Superblock {
    uint32_t s_inodes_count;          // total inodes
    uint32_t s_blocks_count_lo;       // total blocks (low 32)
    uint32_t s_r_blocks_count_lo;     // reserved blocks (low 32)
    uint32_t s_free_blocks_count_lo;  // free blocks (low 32)
    uint32_t s_free_inodes_count;     // free inodes
    uint32_t s_first_data_block;      // first data block (usually 0 or 1)
    uint32_t s_log_block_size;        // block size = 1024 << s_log_block_size
    uint32_t s_log_cluster_size;
    uint32_t s_blocks_per_group;
    uint32_t s_clusters_per_group;
    uint32_t s_inodes_per_group;
    uint32_t s_mtime;                 // last mount time
    uint32_t s_wtime;                 // last write time
    uint16_t s_mnt_count;
    uint16_t s_max_mnt_count;
    uint16_t s_magic;                 // must be 0xef53
    uint16_t s_state;
    uint16_t s_errors;
    uint16_t s_minor_rev_level;
    uint32_t s_lastcheck;
    uint32_t s_checkinterval;
    uint32_t s_creator_os;
    uint32_t s_rev_level;
    uint16_t s_def_resuid;
    uint16_t s_def_resgid;

    // ext4_dynamic_rev fields
    uint32_t s_first_ino;
    uint16_t s_inode_size;
    uint16_t s_block_group_nr;
    uint32_t s_feature_compat;
    uint32_t s_feature_incompat;
    uint32_t s_feature_ro_compat;
    uint8_t  s_uuid[16];
    char     s_volume_name[16];
    char     s_last_mounted[64];
    uint32_t s_algorithm_usage_bitmap;

    // performance hints
    uint8_t  s_prealloc_blocks;
    uint8_t  s_prealloc_dir_blocks;
    uint16_t s_reserved_gdt_blocks;

    // journaling
    uint8_t  s_journal_uuid[16];
    uint32_t s_journal_inum;
    uint32_t s_journal_dev;
    uint32_t s_last_orphan;
    uint32_t s_hash_seed[4];
    uint8_t  s_def_hash_version;
    uint8_t  s_jnl_backup_type;
    uint16_t s_desc_size;
    uint32_t s_default_mount_opts;
    uint32_t s_first_meta_bg;
    uint32_t s_mkfs_time;
    uint32_t s_jnl_blocks[17];

    // 64-bit support
    uint32_t s_blocks_count_hi;
    uint32_t s_r_blocks_count_hi;
    uint32_t s_free_blocks_count_hi;
    uint16_t s_min_extra_isize;
    uint16_t s_want_extra_isize;
    uint32_t s_flags;
    uint16_t s_raid_stride;
    uint16_t s_mmp_update_interval;
    uint64_t s_mmp_block;
    uint32_t s_raid_stripe_width;
    uint8_t  s_log_groups_per_flex;
    uint8_t  s_checksum_type;
    uint16_t s_reserved_pad;
    uint64_t s_kbytes_written;

    // the rest of the real 1024-byte superblock. these were a blind
    // uint8_t[3584] pad, which left s_checksum_seed and s_checksum (both
    // needed to write a metadata_csum filesystem) inaccessible.
    uint32_t s_snapshot_inum;
    uint32_t s_snapshot_id;
    uint64_t s_snapshot_r_blocks_count;
    uint32_t s_snapshot_list;
    uint32_t s_error_count;
    uint32_t s_first_error_time;
    uint32_t s_first_error_ino;
    uint64_t s_first_error_block;
    uint8_t  s_first_error_func[32];
    uint32_t s_first_error_line;
    uint32_t s_last_error_time;
    uint32_t s_last_error_ino;
    uint32_t s_last_error_line;
    uint64_t s_last_error_block;
    uint8_t  s_last_error_func[32];
    uint8_t  s_mount_opts[64];
    uint32_t s_usr_quota_inum;
    uint32_t s_grp_quota_inum;
    uint32_t s_overhead_clusters;
    uint32_t s_backup_bgs[2];
    uint8_t  s_encrypt_algos[4];
    uint8_t  s_encrypt_pw_salt[16];
    uint32_t s_lpf_ino;
    uint32_t s_prj_quota_inum;
    uint32_t s_checksum_seed;      // 0x270: crc32c(~0, uuid) when csum_seed
    uint32_t s_reserved[98];
    uint32_t s_checksum;           // 0x3FC: crc32c over the first 0x3FC bytes
} __attribute__((packed));
static_assert(sizeof(Ext4Superblock) == 1024, "ext4 superblock is 1024 bytes on disk");

struct Ext4GroupDesc {
    uint32_t bg_block_bitmap_lo;
    uint32_t bg_inode_bitmap_lo;
    uint32_t bg_inode_table_lo;
    uint16_t bg_free_blocks_count_lo;
    uint16_t bg_free_inodes_count_lo;
    uint16_t bg_used_dirs_count_lo;
    uint16_t bg_flags;
    uint32_t bg_exclude_bitmap_lo;
    uint16_t bg_block_bitmap_csum_lo;
    uint16_t bg_inode_bitmap_csum_lo;
    uint16_t bg_itable_unused_lo;
    uint16_t bg_checksum;

    // 64-bit fields (when s_desc_size >= 64)
    uint32_t bg_block_bitmap_hi;
    uint32_t bg_inode_bitmap_hi;
    uint32_t bg_inode_table_hi;
    uint16_t bg_free_blocks_count_hi;
    uint16_t bg_free_inodes_count_hi;
    uint16_t bg_used_dirs_count_hi;
    uint16_t bg_itable_unused_hi;
    uint32_t bg_exclude_bitmap_hi;
    uint16_t bg_block_bitmap_csum_hi;
    uint16_t bg_inode_bitmap_csum_hi;
    uint32_t bg_reserved;
} __attribute__((packed));

struct Ext4Inode {
    uint16_t i_mode;
    uint16_t i_uid;
    uint32_t i_size_lo;
    uint32_t i_atime;
    uint32_t i_ctime;
    uint32_t i_mtime;
    uint32_t i_dtime;
    uint16_t i_gid;
    uint16_t i_links_count;
    uint32_t i_blocks_lo;       // 512-byte block count
    uint32_t i_flags;
    uint32_t i_osd1;

    union {
        uint32_t i_block[EXT4_N_BLOCKS];         // traditional block map
        struct {
            uint16_t eh_magic;    // 0xf30a
            uint16_t eh_entries;
            uint16_t eh_max;
            uint16_t eh_depth;
            uint32_t eh_generation;
            // extent entries follow
            uint8_t  extents_data[48]; // remaining space for extent entries
        } __attribute__((packed)) extent_header;
    };

    uint32_t i_generation;
    uint32_t i_file_acl_lo;
    uint32_t i_size_high;     // upper 32 bits of file size (for >2gb files)
    uint32_t i_obso_faddr;
    uint8_t  i_osd2[12];

    uint16_t i_extra_isize;
    uint16_t i_checksum_hi;
    uint32_t i_ctime_extra;
    uint32_t i_mtime_extra;
    uint32_t i_atime_extra;
    uint32_t i_crtime;
    uint32_t i_crtime_extra;
    uint32_t i_version_hi;
    uint32_t i_projid;
} __attribute__((packed));

struct Ext4ExtentHeader {
    uint16_t eh_magic;     // 0xf30a
    uint16_t eh_entries;
    uint16_t eh_max;
    uint16_t eh_depth;
    uint32_t eh_generation;
} __attribute__((packed));

struct Ext4ExtentIdx {
    uint32_t ei_block;      // logical block covered
    uint32_t ei_leaf_lo;    // pointer to child extent node
    uint16_t ei_leaf_hi;
    uint16_t ei_unused;
} __attribute__((packed));

struct Ext4Extent {
    uint32_t ee_block;      // first logical block
    uint16_t ee_len;        // number of blocks
    uint16_t ee_start_hi;   // high 16 bits of physical block
    uint32_t ee_start_lo;   // low 32 bits of physical block
} __attribute__((packed));

struct Ext4DirEntry2 {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t  name_len;
    uint8_t  file_type;
    char     name[EXT4_NAME_LEN];
} __attribute__((packed));

// shared inode cache entry, one per inode that an fd or a transient path op is using. While the
// entry is live, the inode here is the authoritative in-memory copy. Every fd on the inode points
// at it, so two writers never write back two stale copies.
struct Ext4InodeEnt {
    uint32_t  ino;
    uint32_t  gen;      // software generation: bumped on every inode change
    uint32_t  refs;     // fds + transient pins; 0 means the slot is free
    bool      used;     // slot allocated
    bool      orphan;   // i_links_count hit 0 while refs > 0: free on last release
    int32_t   hnext;    // used: next slot in its hash chain; free: next free slot; -1 = end
    struct E4RunList* defer;   // blocks a truncate cut while others held it: freed at the last release
    Ext4Inode inode;
};

class Ext4Vol;
struct Ext4File {
    Ext4Vol* vol;        // the volume of this open description; null = never used
    uint32_t inode_num;
    int32_t  ic;         // index into the shared inode cache, -1 = none
    uint32_t gen;        // per-slot generation: bumped on every (re)open
    uint32_t aliases;    // LinuxFd entries sharing this open description
    uint64_t offset;
    bool     open;
    uint8_t  flags;   // 1=read, 2=write
    Ext4Inode inode;  // kurono.ext4.legacy=1: the old private per-fd copy
};

struct Ext4DirInfo {
    char     name[EXT4_NAME_LEN + 1];
    uint32_t inode;
    uint8_t  file_type;
    uint32_t size;
    uint16_t mode;
    uint16_t uid;
    uint16_t gid;
    uint32_t place;      // start | EXT4_LIST_AT of a listing that goes on behind this entry
};
// the start of ListDir / ListDirFast is a place (bytes into the directory) and not a count of
// entries. an entry never moves when others are deleted, a count of the ones before it does
#define EXT4_LIST_AT 0x80000000u

// a split of a full extent node rewrites the old node in place and moves its upper
// half to a fresh block. the whole chain is reserved first so an ENOSPC cannot leak a half.
struct Ext4ExtResv {
    uint64_t blk[4];   // reserved block numbers (max chain: leaf + index + index + root grow)
    int      n;        // how many are reserved
    int      used;     // how many have been handed out
};

// the ext4 driver doesn't directly access hardware; it uses a registered
// block i/o callback to read/write sectors.  the kls or disk driver
// provides this at mount time.

typedef int (*Ext4BlockRead)(uint64_t byte_offset, uint32_t len, void* buf,
                              void* dev_ctx);
typedef int (*Ext4BlockWrite)(uint64_t byte_offset, uint32_t len,
                               const void* buf, void* dev_ctx);
// optional per-volume cache flush (J3): the journal's barriers must reach THIS volume's device -
// Ahci::Flush for SATA, the volume's own NVMe controller for NVMe, the USB device - not a fixed
// NVMe controller 0. A mount that passes none gets no barrier (the same as a device without a
// write cache today) and logs that once.
typedef bool (*Ext4BlockFlush)(void* ctx);

//  ext4 driver - class interface

struct E4JbdState;
// A volume's device: what Ext4Vol::Mount needs to reach it.
struct Ext4DevOps {
    Ext4BlockRead  read;         // required
    Ext4BlockWrite write;        // null = read-only device
    Ext4BlockFlush flush;        // the device's own cache flush (BlockDev::Flush); null = none
    void*          ctx;          // read/write context
    void*          flush_ctx;    // null = ctx
    uint64_t       part_offset;  // byte offset of the partition on the device
    uint32_t       dev_id;       // stable device id; (dev_id, part_offset) names the volume
};
// Ext4Vol::Mount flags
enum : uint32_t {
    E4V_RO           = 1,   // read-only mount (no write callback at all)
    E4V_JOURNAL      = 2,   // metadata journal on for this volume (the data volume)
    E4V_KURONO_OWNED = 4,   // Kurono's own data volume: the full cache budget, a full-size inode cache
    E4V_NOLOAD       = 8,   // with E4V_RO: read a volume whose journal needs recovery without replaying it (linux noload)
};
struct E4ObjLock;
struct E4Freer;
struct E4RunList;   // truncate's block runs
struct E4VolLocks;
struct E4VolSess;
struct E4MCache;
struct E4DCache;
// One mounted ext4 volume: every piece of per-volume state is an instance member.
class Ext4Vol {
    friend struct E4JbdTxGuard;   // the guard enters/leaves this volume's transaction
    friend struct E4ObjGuard; friend struct E4InoGuard; friend struct E4GrpGuard;   // the
    friend struct E4SwGuard; friend struct E4MetaGuard; friend struct E4DirGuard;   // lock guards
    friend struct E4DirPair; friend struct E4NsGuard; friend struct E4MetaWr;       // of this volume
    friend class Ext4;
public:
    int  Sync();          // commit the open journal batch, descriptor + counter flush, device flush
    int      Commit();                         // Sync without the MAP_SHARED pages
    // Sync of the volume an open slot belongs to (-9: not this volume's, or gen != 0 and the slot
    // was closed and reused since that handle's open: HandleGen)
    int  Fsync(int fd, uint32_t gen = 0);
    // the volume a global fd slot belongs to (the legacy volume for a slot never used)
    static Ext4Vol* FdVol(int fd);
    void JournalTick();   // idle-commit task: commit an old open batch

    // several volumes (datafs, DESIGN-volumes.md)
    // Mount a volume from the pool (8 slots, slot 0 is the legacy facade volume). nullptr and *err
    // (-errno) on failure: -16 the same (dev_id or read+ctx, part_offset) is already mounted, -24 no
    // free slot, -12 no memory, else the mount's own code (-30 a dirty journal on a read-only mount).
    static Ext4Vol* Mount(const Ext4DevOps& ops, uint32_t flags, int* err);
    // 0, or -16 while slots are open and !force. force: every open slot of this volume is closed
    // (later calls on it answer EBADF), the journal commits, the clean marker and a device flush
    // follow. After 0 the pointer must not be used again (the object returns to the pool).
    int      Unmount(bool force);
    int      StatFs(uint64_t* blocks, uint64_t* bfree, uint64_t* files, uint64_t* ffree, uint32_t* bsize);
    int      Symlink(const char* target, const char* path);   // fast symlink < 60 bytes, else one block
    int      Link(const char* oldpath, const char* newpath);   // a second name, link(2)
    // chmod/chown/utimensat in one call (sup #52): a field < 0 is left as it is. mode = the
    // permission bits (& 07777, the type stays), uid/gid 32-bit, times in seconds since 1970 (the
    // nanoseconds are stored as 0). ctime becomes now. The path is not followed through a final
    // symlink (this driver never follows symlinks). 0, -2 no such path, -19 not mounted, -30 EROFS.
    int      SetMeta(const char* path, int32_t mode, int64_t uid, int64_t gid, int64_t atime_s, int64_t mtime_s);
    // truncate(2). Growing makes a hole and zeroes the tail of the old last block. While another fd or
    // reader holds the inode, they are freed at its last release. A size equal to the current one
    // still drops blocks past the end (preallocation), as in Linux.
    int      Truncate(const char* path, uint64_t size);
    int      FtruncateFd(int fd, uint64_t size);   // the same on an open slot (-9 EBADF, -22 not writable)
    uint32_t DevId() const { return dev_id; }
    uint32_t Flags() const { return vflags; }
    bool     JournalOn();   // legacy: kurono.ext4.journal=1; a pool volume: E4V_JOURNAL
    // flush_fn is optional. Pass the volume's own cache flush (BlockDev::Flush(idx)) so the
    // journal barriers reach the right controller. A null flush_fn means no barrier, which
    // is logged once. Devices other than NVMe run that way, and NVMe callers should pass one.
    int  Mount(Ext4BlockRead read_fn, Ext4BlockWrite write_fn,
                      void* dev_ctx, uint64_t part_offset = 0,
                      Ext4BlockFlush flush_fn = nullptr, void* flush_ctx = nullptr);
    // Explicit read-only mount: the driver is given NO write callback, so for the whole session
    // it cannot issue a single device write - no journal replay, no in-use marker, no atime, no
    // orphan cleanup. It REFUSES (returns -30) a volume whose journal still needs recovery, since
    // reading it without replaying is not a trustworthy picture and replaying it would be a write.
    // This is the mode for browsing a real Linux partition from the rescue shell.
    int  MountRo(Ext4BlockRead read_fn, void* dev_ctx, uint64_t part_offset = 0);
    void Unmount();
    // the last Unmount(): 0, or -5 when the session's end is not durable (the clean marker's
    // device flush failed, or the journal aborted so the volume stays in use)
    int  unmount_rc;
    bool IsMounted();
    // true while the mounted fs has no write path: an explicit MountRo or a Mount() that dropped
    // its write callback because the volume was unclean.
    bool IsReadOnly();
    // J3: drive the mounted volume's cache flush (the Mount callback). No callback = no barrier,
    // logged once, true. Every journal barrier and Sync/Fsync goes through this.
    bool DevFlush();
    // J2: a journal commit failed and its log may still be live. Do not fall back to in-place
    // write-back (the next mount would replay the old transaction over it); force the volume
    // read-only, like an unreplayed crash.
    void JournalAbortReadOnly(int rc);
    void* BAlloc(size_t n);
    void OpFault();

    // the per-fs metadata writer token. Every metadata mutator holds it across its device I/O, and
    // readers never take it. The token is recursive per holder task. The order is the token first,
    // then E4MetaWr, 5b and 6b. kls may be held when taking it, but a holder never takes kls, never
    // yields, and never takes it with a spinlock held. The design is in designs/ext4_writer_token.md.
    void WriterBegin();
    void WriterEnd();
    bool WriterHeldHere();
    void TokStats(uint64_t* out3);   // fresh acquires, contended acquires, wait spins / 1024

    // path operations
    int  LookupInode(const char* path, uint32_t* ino_out);
    int  ReadInode(uint32_t ino, Ext4Inode* out);
    // true when this filesystem HAS a journal whose log is empty (jbd2 superblock start == 0).
    // Mount uses it to tell "another OS crashed with transactions to replay" from "this driver's
    // own write-back crash, nothing logged": replaying the latter does no recovery, it only marks
    // the volume clean again, which would silently bless possibly torn metadata. false on any
    // doubt (no journal inode, unreadable block), so the caller keeps its conservative path.
    bool JournalEmpty(uint32_t* start_out);
    // this is the jbd2 log: a mutator stages metadata images, Commit writes them and
    // then checkpoints, and a crash before the commit record leaves the old state.
    int  JbdBegin();
    // the checks of JbdBegin without opening anything: 0 = this volume's journal can take every
    // metadata write (Mount uses it before the volume is published).
    int  JbdLoad(bool probe);
    // #25: the fully-journaled session. While armed, the superblock on disk says VALID_FS (clean):
    // every metadata write so far went through the journal, so the last checkpoint plus the log is
    // a consistent image and an empty log after a power cut has nothing to replay. The first
    // metadata write that would land in place outside a transaction calls this first: it clears
    // VALID_FS on disk and flushes BEFORE that write, so a crash after it needs fsck as before.
    // 0, or -5 when the marker could not be made durable (the write must not happen).
    int  JsessBypass();
    // blocks a truncate freed while another holder may still read through the old map: free on
    // disk already, not handed out again until that inode's last release
    bool e4_quar_contains(uint64_t b);
    int  JbdStage(uint64_t lba, const void* image);
    int  JbdCommit(bool checkpoint);
    // the phased form the host phases drive: 0 commit-uncheckpointed (crash boundary), 1 commit +
    // checkpoint + clean log, 2 TEST ONLY - descriptor+data but NO commit record (a crash there).
    int  JbdCommitAt(int mode);
    void JbdClose();
    int  ReadInodeByPath(const char* path, Ext4Inode* out);

    // file operations
    int  Open(const char* path, uint8_t flags);   // returns fd or <0
    int  Read(int fd, void* buf, uint32_t len);
    int  Write(int fd, const void* buf, uint32_t len);
    int  Seek(int fd, int64_t offset, int whence);
    int  Close(int fd);
    int  CloseGen(int fd, uint32_t gen);   // gen-checked close (elided sys_close); gen 0 = unconditional
    int64_t FileSize(const char* path);

    // one open description is shared by every dup and fork alias. The fd slot generation makes
    // a stale close harmless, because it cannot close a recycled slot. The alias refcount lets
    // the last close be the one that ends the description. Store HandleGen() with the LinuxFd
    // and use Retain() and Release() instead of the core g_ext4_extra count.
    uint32_t HandleGen(int fd);                // 0 when the slot is closed
    int      Retain(int fd);                   // +1 alias; 0 ok, -1 not open
    int      Release(int fd, uint32_t gen);    // -1 alias; 1 closed, 0 still open, -2 stale
    // fstat-by-fd without any device I/O: the shared cached inode
    int      StatByFd(int fd, Ext4Inode* out);
    // shared-inode generation for a lock-dropped reader to revalidate, and the
    // runtime mount epoch (bumped by Mount/Unmount).
    uint32_t InodeGen(int fd);
    uint32_t MountEpoch();
    // the DMA invariant: false for a buffer any page of which is user-mapped.
    // the block layer must only ever see kernel, physically contiguous memory.
    bool     DmaSafe(const void* buf, uint32_t len);
    // reads an open fd without taking kls (ls_fs_kls_elide). kurono.kls.ext4rd=global turns
    // that off. kbuf is a kernel buffer. ReadFd advances the fd offset, which is reserved up
    // front, so two threads on one fd read disjoint ranges. PReadFd is positional and leaves
    // the offset alone. No spinlock is held across the device read; see rd_fd in ext4.cpp.
    int      ReadFd(int fd, void* kbuf, uint32_t len, uint32_t gen = 0);
    int      PReadFd(int fd, uint64_t off, void* kbuf, uint32_t len, uint32_t gen = 0);
    // path stat, listing and open run without kls, validated by a metadata seqlock. an
    // overlapped walk is retried and then returns busy; StatPathFast returns 0, -2 or 1.
    int      StatPathFast(const char* path, Ext4Inode* out);
    int      ListDirFast(const char* path, Ext4DirInfo* entries, int max, uint32_t start = 0);
    int      OpenFast(const char* path, uint8_t flags);
    uint32_t MetaSeq();
    void     MetaStats(uint64_t* out3);   // walk retries, busy answers, walks started
    // this writes an open fd with no kls (kurono.kls.ext4wr=global reverts). it
    // publishes size, blocks and map once with a gen bump, and a gen mismatch is -9.
    int      WriteFd(int fd, uint32_t gen, bool append, uint64_t pos, const void* kbuf, uint32_t len);
    // for the shared pages of mapped files (ls_e4map.cpp): which inode a slot names, one more
    // description of it, and a page written back under the inode lock
    int      FdIdent(int fd, uint32_t gen, uint32_t* dev, uint32_t* ino);
    int      OpenSame(int fd, uint32_t gen, uint8_t flags);
    int      WriteBackFd(int fd, uint32_t gen, uint64_t pos, uint32_t len, const void* (*src)(void*), void* ctx);
    int      WrReserve(int fd, uint32_t gen, uint64_t len, uint64_t* off_out, uint32_t* slot_gen_out);
    void     WrSettle(int fd, uint32_t slot_gen, uint64_t off, uint64_t want, uint64_t got);
    void     WrStats(uint64_t* out2);   // WriteFd calls, calls that stopped short
    // allocation and free bump the in-memory superblock counters and mark the block
    // dirty, written at the end of the outermost mutator or at Sync. a stale group
    // descriptor is fatal, so that one is never deferred.
    void     SbFlush();
    // ext4-perf: write the deferred group-descriptor blocks / end an op scope (journal off).
    int      GdFlush();
    void     OpScopeEnd();
    void     HoleStats(uint64_t* out);  // kurono.ext4.holeprobe=1: hole-below-size reads
    void     RdStats(uint64_t* out4);   // reads, gen changes, pool waits, eio
    // ext4-perf bench only (src/fs/ext4_bench.cpp): raw device i/o on the mounted volume at a byte
    // offset inside the partition, straight to the block callbacks (no journal overlay, no caches),
    // and the first extent run of a regular file as a volume byte offset + length.
    int      BenchDevIo(bool write, uint64_t off, uint32_t len, void* buf);
    int      BenchFileRun(const char* path, uint64_t* off, uint32_t* len);

    // test only: failat = N makes the Nth block allocation fail as if the device were
    // full, so the deep-split reservation is tested at every point.
    void     SetAllocFail(int nth);           // 0 = never fail
    int      AllocFailCount();                // allocations attempted since the last reset
    int      CountSplitFor(uint32_t ino, uint32_t logical);
    int      InsertFor(uint32_t ino, uint32_t logical, uint64_t phys);
    // TEST ONLY: one whole fault-injection step for a deep split. Snapshot `ino`'s extent map, arm
    // an ENOSPC at the k-th block allocation of the insert of `logical`, insert it, then compare the
    // map again. Returns: 1 = the insert succeeded and the map is before+new; 0 = it failed with
    // ENOSPC and the map is EXACTLY as before (the invariant); -1 = it failed and the map changed
    // (the corruption this work fixes: an orphaned upper half); other negative = setup error.
    int      SplitFaultTest(uint32_t ino, uint32_t logical, int k);

    // directory listing. start skips that many entries before the first one is copied, so
    // getdents can page through a directory bigger than one listing buffer (the walk is still
    // from the top; start entries only cost their dirent scan, not an inode read).
    int  ListDir(const char* path, Ext4DirInfo* entries, int max, uint32_t start = 0);

    // metadata
    int  Stat(const char* path, Ext4Inode* out);
    bool Exists(const char* path);
    bool IsDir(const char* path);
    bool IsFile(const char* path);
    int  ReadLink(const char* path, char* buf, int max);

    // write operations
    int  CreateFile(const char* path, uint16_t mode);
    int  WriteFile(const char* path, const void* data, uint32_t len);
    int  Mkdir(const char* path, uint16_t mode);
    int  Unlink(const char* path);
    int  Rmdir(const char* path);
    // rename replaces an existing target atomically for readers. TruncateFd handles O_TRUNC of
    // an open fd. Both return 0 or a negative errno. Rename takes the namespace RW lock and
    // both directory locks, and TruncateFd takes the inode lock.
    int  Rename(const char* oldpath, const char* newpath);
    void ic_release_pub(Ext4InodeEnt* e);   // for RAII pins
    int  TruncateFd(int fd);

    // whole-file read helper
    int  ReadWholeFile(const char* path, void* buf, uint32_t max_len);
    int  ReadString(const char* path, char* buf, int max_len);
    int  WriteString(const char* path, const char* str);

    // info
    uint64_t TotalBlocks();
    uint64_t FreeBlocks();
    uint32_t BlockSize();
    const char* VolumeName();

    // true when Mount() dropped the write callback because the filesystem had a
    // dirty journal and this driver has no replay. callers should surface this
    // rather than let a write silently fail.
    bool IsReadOnlyForced();

private:
    // the one mount body; explicit_ro is MountRo (no write callback, refuses needs_recovery).
    int  MountImpl(Ext4BlockRead read_fn, Ext4BlockWrite write_fn,
                          void* dev_ctx, uint64_t part_offset, bool explicit_ro,
                          Ext4BlockFlush flush_fn = nullptr, void* flush_ctx = nullptr);
    bool           mounted = false;
    // set when Mount() dropped the write callback because the fs had a dirty
    // journal and this driver has no replay. exposed so callers can say WHY a
    // write was refused instead of just failing.
    bool           read_only_forced = false;
    Ext4Superblock  sb;
    Ext4BlockRead   blk_read = nullptr;
    Ext4BlockWrite  blk_write = nullptr;
    void*           blk_ctx = nullptr;
    Ext4BlockFlush  blk_flush = nullptr;      // J3: the mounted volume's cache flush (null = none)
    void*           blk_flush_ctx = nullptr;
    uint64_t        partition_offset = 0;
    uint32_t        block_size = 0;
    uint32_t        groups_count = 0;
    uint32_t        inodes_per_group = 0;
    uint32_t        inode_size = 128;
    uint16_t        desc_size = 32;

    // the inode cache is shared by every reader of the volume. It is sized and allocated at
    // the first mount and kept for the life of the volume, because a reader that dropped its
    // lock may still hold an entry pointer.
    Ext4InodeEnt*   inode_cache = nullptr;
    uint32_t        ic_cap = 0;          // entries in inode_cache
    int32_t*        ic_head = nullptr;   // hash heads (ino -> first slot), -1 = empty
    uint32_t        ic_hmask = 0;        // buckets - 1
    int32_t         ic_free = -1;        // free list head
    uint32_t        ic_want = 0;         // the size the next allocation uses (0 = default)
    int             IcAlloc();           // allocate the cache (first mount); 0 or -12
    void            IcReset();           // every slot free, empty index (fd lock held)
    void            IcUnlink(Ext4InodeEnt* e);   // take a used entry out of its chain (fd lock)

    // the metadata block cache (ext4.cpp "metadata block cache"): its state is file-local.
    // BlockCacheReset empties and disables it (mount start / unmount), MetaCacheEnable turns
    // it on once the volume geometry is known.
    void            BlockCacheReset();
    void            MetaCacheEnable();
    void            InodeCacheWritten(uint32_t ino);   // a no-op now: writes update the cache
    // raw device access (no cache lookup, no cache update), and a metadata slice read through
    // the cache (a miss reads the whole block once and caches it).
    int  DevRead(uint64_t offset, uint32_t len, void* buf);
    int  DevWrite(uint64_t offset, uint32_t len, const void* buf, bool dc_insert = false);
    int  DataCacheRead(uint64_t offset, uint32_t len, void* buf);   // data block cache
    int  DataReadAhead(uint64_t offset, uint32_t len, void* dst);   // its read-ahead windows
    int  MetaRead(uint64_t offset, uint32_t len, void* buf);
    int  MetaWriteCached(uint64_t offset, uint32_t len, const void* buf, bool bitmap = false);
    int  WriteBitmapBlock(uint64_t block_num, const void* buf);
    bool GdDeferOn();
    int  GdDefer(uint64_t offset, uint32_t len, const void* buf, bool must);

    // internal helpers
    Ext4InodeEnt* ic_find(uint32_t ino);
    Ext4Inode*    fd_inode_locked(Ext4File* f, Ext4InodeEnt** ent);
    Ext4InodeEnt* ic_acquire(uint32_t ino);
    void          ic_release(Ext4InodeEnt* e);
    int           rd_bounced(Ext4Inode* inode, uint64_t offset,
                                    uint32_t len, void* dst);
    int           wr_bounced(Ext4Inode* inode, uint32_t ino,
                                    uint64_t offset, uint32_t len,
                                    const void* src, int* err);
    bool          user_va_range(const void* buf, uint32_t len);
    int           rd_fd(int fd, bool advance, uint64_t pos, void* kbuf, uint32_t len, uint32_t gen);
    int           inode_write_back(uint32_t ino, const Ext4Inode* in);
    int           inode_write_raw(uint32_t ino, const Ext4Inode* in);   // the caller excludes other writers
    // free an inode whose failed create may have written its image: write the unused record first
    int           FreeUnusedInode(uint32_t ino);
    // ext4's on-disk list of unlinked inodes that are still open
    uint32_t      DTime() const;
    void          OrphanAdd(uint32_t ino);
    bool          OrphanDel(uint32_t ino);
    void          OrphanLink(uint32_t ino, uint8_t* img);
    void          OrphanCleanup();
    uint64_t      JbdSbRead(uint8_t* s);
    bool          JbdWipe(bool features);
    int           JbdPut(uint64_t lba, const uint8_t* image, uint32_t spare);
    int           JbdStageSb();
    uint8_t*      JbdImg();
    void          JbdImgFree(uint8_t* p);
    int  ReadBlock(uint64_t block_num, void* buf);
    int  WriteBlock(uint64_t block_num, const void* buf);
    int  ReadBytes(uint64_t offset, uint32_t len, void* buf);
    int  WriteBytes(uint64_t offset, uint32_t len, const void* buf);
    // route a metadata write through the running jbd2 transaction when one is open (step d):
    // the final block is not touched, the image is staged and becomes durable atomically with
    // every other metadata write of the transaction. falls back to WriteBytes when no journal
    // is active (kurono.ext4.journal=0, no journal inode, or a non-journalled block 0).
    int  MetaWriteBytes(uint64_t offset, uint32_t len, const void* buf);
    int  GetGroupDesc(uint32_t group, Ext4GroupDesc* out);
    int  GetInodeBlock(uint32_t ino, uint64_t* block_out,
                              uint32_t* offset_out);

    // extent tree walking
    uint64_t ExtentLogicalToPhysical(Ext4Inode* inode,
                                             uint32_t logical_block);
    static constexpr uint64_t E4_MAP_ERR = ~0ull;   // a mapping lookup: the tree could not be read
    // this finds the extent entry containing logical and returns its first logical
    // block, physical start and length. 1 is mapped, 0 a hole, negative unreadable.
    int  ExtentFind(Ext4Inode* inode, uint32_t logical,
                              uint32_t* lstart, uint64_t* pstart, uint32_t* len,
                              bool* uninit, uint32_t* hole);
    // this grows an extent inode by mapping a run into an adjacent extent or the
    // inline root. an unlinked run is freed after the inode write-back succeeds.
    struct Ext4DropRuns { uint64_t run[8]; uint32_t cnt[8]; uint32_t n; };
    int  ExtentInsert(Ext4Inode* inode, uint32_t ino, uint32_t logical,
                             uint64_t phys_block, uint32_t count = 1,
                             Ext4DropRuns* drop = nullptr);
    int  ExtentInsertAt(Ext4Inode* inode, uint32_t ino, uint32_t logical,
                             uint64_t phys_block, uint32_t count,
                             Ext4DropRuns* drop);
    // gives a file's preallocated (unwritten) window back, at the last fd close of the inode or for a
    // file still open at unmount. A plain append never leaves one behind. Without this, 200 one-block
    // files would pin 12801 blocks. The inode image is written without the window first, and the
    // blocks are freed after that. No locks are taken here.
    int  GiveBackWindow(uint32_t ino, Ext4InodeEnt* ent);
    // Reserve (allocate) every block a split of the node that `logical` falls under will need, up
    // the chain to the root, BEFORE any in-place write: exactly one per full node on the descent
    // path plus, if a full root has to grow a level (depth < 3), one for it. `ne` is the extent to
    // insert, so a merge into an existing leaf extent (which needs no split at all) is detected.
    // Returns 0 and fills `r`, or -28/-errno with nothing allocated. Read-only on the tree.
    int  ExtentReserveSplit(uint32_t ino, Ext4Inode* inode, uint32_t logical,
                                   const Ext4Extent& ne, Ext4ExtResv* r);
    // exact number of fresh blocks ExtentInsert(logical) needs if it splits: one per full node on
    // the descent path plus a root-grow block; 0 if the entry fits (or merges) everywhere, so no
    // split happens. -28 when a full depth-3 root would need depth 4 (refused).
    int  ExtentCountSplit(Ext4Inode* inode, uint32_t logical);
    // count with the real `ne` (merge-aware) or, when ne==nullptr, worst case (assume no merge).
    int  ExtentCountSplitEx(Ext4Inode* inode, uint32_t logical, const Ext4Extent* ne);
    // take the next split sibling block: from the reservation `r` when it has one (the fixed path),
    // else (only kurono.ext4.lazysplit=1, the old ordering, TEST) a lazy AllocBlock.
    int  TakeSplitBlock(uint32_t hgrp, Ext4ExtResv* r, uint64_t* out);
    // split a full depth-0 leaf node `leaf` (block `child`) plus the new extent
    // `ne` into two leaves: the lower half stays in `leaf`, the upper half goes
    // to a fresh block. both leaves are written (new one first). fills the new
    // block + its first logical key. the caller publishes it in the parent. the
    // sibling block comes from `r` (reserved up front), never a lazy AllocBlock.
    int  ExtentSplitLeaf(uint32_t ino, Ext4Inode* inode, uint64_t child,
                                uint8_t* leaf, const Ext4Extent& ne,
                                uint32_t* new_leaf, uint32_t* new_key, Ext4ExtResv* r);
    // split a full block-stored index node (depth >= 1) at the median, exactly like a leaf:
    // the lower half stays in `node` (block `lba`, rewritten in place), the upper half goes to a
    // fresh block. returns 1 with the new block + its first logical key for the caller to insert
    // into its parent; 0 when the entry fit; negative on error. the sibling comes from `r`.
    int  ExtentNodeAdd(uint32_t ino, Ext4Inode* inode, uint64_t lba, uint8_t* node,
                              int at, uint32_t key, uint64_t blk,
                              uint32_t* up_key, uint64_t* up_blk, Ext4ExtResv* r);
    // insert `ne` into the subtree rooted at the block-stored index node `node` (block `lba`,
    // depth >= 1), splitting leaves and index nodes as needed. returns 0 (done), 1 (this node
    // split: *up_key/*up_blk go to its parent) or a negative errno. split siblings come from
    // `r`, which the caller filled with exactly this chain's blocks first.
    int  ExtentInsertNode(uint32_t ino, Ext4Inode* inode, uint64_t lba, uint8_t* node,
                                 const Ext4Extent& ne, uint32_t* up_key, uint64_t* up_blk,
                                 Ext4ExtResv* r);
    // TEST ONLY: fold the extent map that `logical` falls under - the inline root's i_block and the
    // bytes of every block-stored node on the descent path - into `acc`. A split rewrites nodes on
    // that path in place, so this digest changing across a failed insert is exactly the corruption
    // (an orphaned upper half) the reservation prevents. O(depth) reads.
    int  ExtentPathDigest(uint32_t ino, uint32_t logical, uint64_t* acc);

    // traditional block map
    uint64_t BlockMapLogical(Ext4Inode* inode, uint32_t logical_block);

    // read inode data (either extent or block-map)
    int  ReadInodeData(Ext4Inode* inode, uint64_t offset,
                               uint32_t len, void* buf);
    int  WriteInodeData(Ext4Inode* inode, uint32_t ino,
                                uint64_t offset, uint32_t len,
                                const void* buf, int* err);

    // directory helpers
    // the exact place a name was found, so a caller can remove it without scanning the directory
    // a second time (Unlink held the DIR lock across the lookup, so the slot is stable). `prev` is
    // the offset of the preceding dirent in the same block, or E4_DIRSLOT_NONE.
    static constexpr uint32_t E4_DIRSLOT_NONE = 0xFFFFFFFFu;
    struct Ext4DirSlot { uint64_t phys; uint32_t off; uint32_t prev; };
    int  DirLookup(Ext4Inode* dir_inode, const char* name,
                           uint32_t* ino_out, Ext4DirSlot* slot_out = nullptr);
    // same pass as an add: if `name` already exists, return -17 and the existing ino (no entry
    // written). otherwise add the new entry.
    int  DirAddEntry(uint32_t dir_ino, uint32_t new_ino,
                             const char* name, uint8_t file_type,
                             uint32_t* existing_out = nullptr);
    int  DirRemoveEntry(uint32_t dir_ino, const char* name);
    // remove the entry at a slot DirLookup just returned (one scan total per unlink)
    int  DirRemoveAt(uint32_t dir_ino, const Ext4DirSlot* slot);
    // true if the directory holds no entry besides "." and ".." (scan dirents only, no child
    // inode reads) -- Rmdir used ListDir, which re-walked the path and read every child inode.
    bool DirIsEmpty(uint32_t dir_ino, const Ext4Inode* dir);
    // Linux makes a multi-block directory an htree (dx). This driver writes directories linearly,
    // so before its FIRST modification of such a directory it clears EXT4_INDEX_FL on the inode
    // (Linux then reads it linear; e2fsck -fD can rebuild the index). The dx_root / dx_node blocks
    // are never reused/split and never get a dirent-tail checksum.
    void DirClearIndex(uint32_t dir_ino, Ext4InodeEnt* e);
    // namespace mutator helpers. The public entry points (CreateFile, Mkdir, Unlink, Rmdir and
    // Rename) take the namespace RW lock and the parent's directory lock. These helpers take
    // the directory lock themselves, recursively for the caller.
    int  DirSetEntry(uint32_t dir_ino, const char* name, uint32_t new_ino,
                            uint8_t ftype, uint32_t* old_ino);
    void AdjustLinks(uint32_t ino, int delta);
    void AdjustUsedDirs(uint32_t grp, int delta);
    void FreerFlush(struct E4Freer* f);
    void FreerBlock(struct E4Freer* f, uint64_t block);
    void FreerIndirect(struct E4Freer* f, uint32_t blk, int level);
    void FreerExtents(struct E4Freer* f, const uint8_t* node, uint32_t cap, int depth);
    // truncate's pieces
    void FreeRunList(struct E4RunList* l, bool keep = false);   // keep: free the bits, keep the list
    int  ExtCollectAll(const uint8_t* node, uint32_t cap, int depth, struct E4RunList** L);
    int  ExtTrimNode(uint8_t* node, uint32_t cap, int depth, uint32_t keep, uint32_t ino,
                     const Ext4Inode* in, struct E4RunList** L, bool* changed);
    int  MapTrimInd(uint32_t* slot, uint64_t base, int level, uint32_t keep, struct E4RunList** L, bool* changed);
    int  ZeroBlockTail(const Ext4Inode* in, uint64_t at);
    int  TruncateEnt(Ext4InodeEnt* ent, uint32_t ino, uint64_t size, uint32_t own = 1);   // own: refs the caller holds
    uint64_t FreeInodeBlocks(const Ext4Inode* in);
    void ReapInode(uint32_t ino, const Ext4Inode* in);
    Ext4InodeEnt* PinPath(const char* path, Ext4Inode* snap);
    bool IsAncestor(uint32_t anc, uint32_t dir);
    void InitInode(Ext4Inode* in, uint16_t mode, uint16_t links);
    void DropLink(Ext4InodeEnt* e, bool is_dir);

    // allocation
    int  AllocBlock(uint32_t hint_group, uint64_t* block_out);
    // up to `want` consecutive free blocks in one group, with one bitmap /
    // descriptor / superblock round-trip instead of one per block. a
    // sequential writer that allocates a whole run this way keeps the metadata
    // I/O per byte down. returns 0 and at least one block on success.
    int  AllocBlockRun(uint32_t hint_group, uint32_t want,
                              uint64_t* first_out, uint32_t* got_out);
    int  AllocInode(uint32_t hint_group, uint32_t* ino_out);
    void FreeBlock(uint64_t block);
    void FreeInode(uint32_t ino);
    // a NEW inode's first image write starts from zeros, not from the on-disk record: an inode
    // table that was never zeroed (INODE_UNINIT / no ITABLE_ZEROED: Linux lazy init, our kernel
    // mkfs) holds garbage there, and a reused record holds the dead inode's in-inode xattrs.
    // Linux zeroes the whole raw inode of a new inode the same way (EXT4_STATE_NEW). AllocInode
    // records the ino here; inode_write_back / WriteInodeData take it at the first write. Up to
    // E4_FRESH_MAX allocations in flight; past that AllocInode zeroes the record on disk.
    static const uint32_t E4_FRESH_MAX = 16;
    uint32_t fresh_ino[E4_FRESH_MAX] = {};
    bool FreshAdd(uint32_t ino);
    bool FreshTake(uint32_t ino);

    // metadata checksums (metadata_csum / metadata_csum_seed). every write of
    // a superblock, group descriptor, bitmap, inode, block-stored extent node
    // or directory block goes through one of these.
    bool     HasMetaCsum();
    uint32_t CsumSeed();
    void     SbCsumSet(Ext4Superblock* s);
    uint16_t GdCsum(Ext4GroupDesc* gd, uint32_t grp);
    uint32_t BitmapCsum(const uint8_t* bmp, uint32_t bits);
    void     SetBlockBitmapCsum(Ext4GroupDesc* gd, const uint8_t* bmp);
    void     SetInodeBitmapCsum(Ext4GroupDesc* gd, const uint8_t* bmp);
    void     SetItableUnused(Ext4GroupDesc* gd, const uint8_t* ibmp, uint32_t grp);
    void     InodeCsumSet(Ext4Inode* in, uint32_t ino);
    void     InodeCsumSetBytes(uint8_t* img, uint32_t isz, uint32_t ino, uint32_t gen);
    void     ExtBlockCsumSet(uint8_t* node, uint32_t ino, uint32_t gen);
    void     DirBlockCsumSet(uint8_t* blk, uint32_t dir_ino, uint32_t gen);
    // bytes at the end of a directory block that the live entries must not cover:
    // the 12-byte fake dirent holding the checksum on metadata_csum, else 0.
    uint32_t DirTailBytes();
    void     WriteSb();
    void     WriteGd(uint32_t grp, Ext4GroupDesc* gd);

    // path parsing
    int  PathWalk(const char* path, uint32_t* ino_out);
    void SplitPath(const char* path, char* parent, char* basename);
    // a NEW regular file holding `data` (<= 64 KiB), written data + inode before the dirent
    int  CreateFileWithData(uint32_t parent_ino, const char* name, uint16_t mode,
                                   const void* data, uint32_t len, uint32_t* ino_out);
    // creates `name` in `parent_ino` without scanning the directory for an existing entry. The
    // caller has already done that under the parent's directory lock, so WriteFile's second
    // scan is skipped. The caller must hold the namespace read lock and the parent's directory
    // lock. Returns 0 and the new inode, or -17 if the name is not a plain name.
    int  CreateFileAt(uint32_t parent_ino, const char* name, uint16_t mode,
                             uint32_t* ino_out);
    void WireLegacy();       // the legacy volume's state objects
    bool wired = false;      // WireLegacy done
    uint32_t vslot = 0;      // pool slot: 0 = the legacy volume; picks the per-slot .bss buffers
    uint32_t vflags = 0;     // E4V_* of the current mount
    uint32_t dev_id = 0;     // Ext4DevOps::dev_id of the current mount
    bool     remounting = false;   // MountImpl's own Unmount: the legacy identity stays claimed
    uint32_t cache_div = 1;  // the block caches get 1/cache_div of the default budget
    E4MCache* mc_own = nullptr;   // this slot's own caches (MC/DC may point elsewhere only under
    E4DCache* dc_own = nullptr;   // the kurono.ext4.cachealias=1 test lever)
    // jbd
    E4JbdState* JS = nullptr;
    void e4jbd_drop_handles();
    void e4jbd_tx_init_once();
    bool e4jbd_tx_active();
    bool e4jbd_tx_held_here();
    bool e4jbd_tx_open_now();
    int e4jbd_tx_enter();
    void e4jbd_tx_leave();
    bool e4jbd_unmount_hold();
    void e4jbd_unmount_release(bool held);
    void e4jbd_tx_reset();
    void e4jbd_tx_flush();
    int e4jbd_ensure_open();
    int e4jbd_stage(uint32_t bs, uint64_t lba, const uint8_t* img);
    bool e4jbd_overlay_read(uint32_t bs, uint64_t off, uint32_t len, void* dst);
    void e4_freed_note(uint64_t b);
    bool e4_freed_contains(uint64_t b);
    void e4_freed_clear();
    bool e4_freed_full_pending();
    void e4jbd_drop_range(uint64_t first, uint64_t last);
    // lk
    E4VolLocks* LK = nullptr;
    E4ObjLock* e4_ino_slot(uint32_t ino);
    E4ObjLock* e4_dir_slot(uint32_t ino);
    void e4_freer_enter(E4Freer* f, uint32_t grp);
    void e4_freer_leave(E4Freer* f);
    // ss
    E4VolSess* SS = nullptr;
    void e4_sb_flush_op();
    void e4_op_scope_begin();
    void e4_meta_settle();
    // mc
    E4MCache* MC = nullptr;
    uint32_t mc_hash(uint64_t b);
    uint8_t* mc_slot(uint32_t i);
    int mc_find_l(uint64_t b);
    void mc_unlink_l(uint32_t idx);
    int mc_victim_l();
    int mc_insert_l(uint64_t b);
    bool mc_get(uint64_t b, uint32_t off, uint32_t len, void* dst, uint32_t* gen_out);
    void mc_fill(uint64_t b, const void* img, uint32_t gen);
    void mc_store(uint64_t b, const void* img);
    void mc_drop_range(uint64_t first, uint64_t n);
    bool mc_store_dirty(uint64_t b, const void* img, uint8_t mask);
    bool mc_on(uint32_t bs);
    void mc_drop(uint64_t b);
    // dc
    E4DCache* DC = nullptr;
    uint32_t dc_hash(uint64_t b);
    uint8_t* dc_slot(uint32_t i);
    bool dc_on(uint32_t bs);
    void dc_stat(int k);
    int dc_find_l(uint64_t b);
    void dc_unlink_l(uint32_t idx);
    void dc_ra_inval_l(uint64_t first, uint64_t last, uint32_t bs);
    int dc_insert_l(uint64_t b, uint8_t ref);
    bool dc_get(uint64_t b, uint32_t off, uint32_t len, void* dst, uint32_t* gen_out);
    void dc_fill(uint64_t b, const void* img, uint32_t gen);
    void dc_drop_range(uint64_t first, uint64_t n);
    void dc_wupdate(uint64_t off, uint32_t len, const void* src, bool insert);
    int dc_fill_why(uint64_t off, uint32_t len);
    bool dc_ra_get(uint64_t off, uint32_t len, void* dst);
    uint32_t dc_reset(uint64_t* st);
    void dc_enable(uint32_t bs, uint64_t vol_bytes);
};

// The old all-static API, kept as a facade over ONE legacy volume (the one Ext4::Mount
// mounts, with today's replace semantics). Every caller outside the driver keeps compiling
// unchanged; new code takes an Ext4Vol* instead.
class Ext4 {
public:
    static Ext4Vol* Legacy();   // the facade's volume
    static int  Mount(Ext4BlockRead read_fn, Ext4BlockWrite write_fn, void* dev_ctx, uint64_t part_offset = 0, Ext4BlockFlush flush_fn = nullptr, void* flush_ctx = nullptr);
    static int  MountRo(Ext4BlockRead read_fn, void* dev_ctx, uint64_t part_offset = 0);
    static void Unmount();
    static bool IsMounted();
    static bool IsReadOnly();
    static bool DevFlush();
    static void JournalAbortReadOnly(int rc);
    static void WriterBegin();
    static void WriterEnd();
    static bool WriterHeldHere();
    static void TokStats(uint64_t* out3);
    static int  LookupInode(const char* path, uint32_t* ino_out);
    static int  ReadInode(uint32_t ino, Ext4Inode* out);
    static bool JournalEmpty(uint32_t* start_out);
    static int  JbdBegin();
    static int  JbdStage(uint64_t lba, const void* image);
    static int  JbdCommit(bool checkpoint);
    static int  JbdCommitAt(int mode);
    static void JbdClose();
    static int  ReadInodeByPath(const char* path, Ext4Inode* out);
    static int  Open(const char* path, uint8_t flags);
    static int  Read(int fd, void* buf, uint32_t len);
    static int  Write(int fd, const void* buf, uint32_t len);
    static int  Seek(int fd, int64_t offset, int whence);
    static int  Close(int fd);
    static int  CloseGen(int fd, uint32_t gen);
    static int64_t FileSize(const char* path);
    static uint32_t HandleGen(int fd);
    static int      Retain(int fd);
    static int      Release(int fd, uint32_t gen);
    static int      StatByFd(int fd, Ext4Inode* out);
    static uint32_t InodeGen(int fd);
    static uint32_t MountEpoch();
    static bool     DmaSafe(const void* buf, uint32_t len);
    static int      ReadFd(int fd, void* kbuf, uint32_t len, uint32_t gen = 0);
    static int      PReadFd(int fd, uint64_t off, void* kbuf, uint32_t len, uint32_t gen = 0);
    static int      StatPathFast(const char* path, Ext4Inode* out);
    static int      ListDirFast(const char* path, Ext4DirInfo* entries, int max, uint32_t start = 0);
    static int      OpenFast(const char* path, uint8_t flags);
    static uint32_t MetaSeq();
    static void     MetaStats(uint64_t* out3);
    static int      WriteFd(int fd, uint32_t gen, bool append, uint64_t pos, const void* kbuf, uint32_t len);
    static int      FdIdent(int fd, uint32_t gen, uint32_t* dev, uint32_t* ino);
    static int      OpenSame(int fd, uint32_t gen, uint8_t flags);
    static int      WriteBackFd(int fd, uint32_t gen, uint64_t pos, uint32_t len, const void* (*src)(void*), void* ctx);
    static int      WrReserve(int fd, uint32_t gen, uint64_t len, uint64_t* off_out, uint32_t* slot_gen_out);
    static void     WrSettle(int fd, uint32_t slot_gen, uint64_t off, uint64_t want, uint64_t got);
    static void     WrStats(uint64_t* out2);
    static void     SbFlush();
    static int      GdFlush();
    static void     OpScopeEnd();
    static void     HoleStats(uint64_t* out);
    static void     RdStats(uint64_t* out4);
    static int      BenchDevIo(bool write, uint64_t off, uint32_t len, void* buf);
    static int      BenchFileRun(const char* path, uint64_t* off, uint32_t* len);
    static void     SetAllocFail(int nth);
    static int      AllocFailCount();
    static int      CountSplitFor(uint32_t ino, uint32_t logical);
    static int      InsertFor(uint32_t ino, uint32_t logical, uint64_t phys);
    static int      SplitFaultTest(uint32_t ino, uint32_t logical, int k);
    static int  ListDir(const char* path, Ext4DirInfo* entries, int max, uint32_t start = 0);
    static int  Stat(const char* path, Ext4Inode* out);
    static bool Exists(const char* path);
    static bool IsDir(const char* path);
    static bool IsFile(const char* path);
    static int  ReadLink(const char* path, char* buf, int max);
    static int  CreateFile(const char* path, uint16_t mode);
    static int  WriteFile(const char* path, const void* data, uint32_t len);
    static int  Mkdir(const char* path, uint16_t mode);
    static int  Unlink(const char* path);
    static int  Rmdir(const char* path);
    static int  Rename(const char* oldpath, const char* newpath);
    static void ic_release_pub(Ext4InodeEnt* e);
    static int  TruncateFd(int fd);
    static int  ReadWholeFile(const char* path, void* buf, uint32_t max_len);
    static int  ReadString(const char* path, char* buf, int max_len);
    static int  WriteString(const char* path, const char* str);
    static uint64_t TotalBlocks();
    static uint64_t FreeBlocks();
    static uint32_t BlockSize();
    static const char* VolumeName();
    static bool IsReadOnlyForced();
    static int  Fsync(int fd, uint32_t gen = 0);   // the slot's volume: commit + flush; gen as ReadFd
    static int  StatFs(uint64_t* blocks, uint64_t* bfree, uint64_t* files, uint64_t* ffree, uint32_t* bsize);
    static int  Symlink(const char* target, const char* path);
    static int  Link(const char* oldpath, const char* newpath);
    static int  SetMeta(const char* path, int32_t mode, int64_t uid, int64_t gid, int64_t atime_s, int64_t mtime_s);
    static int  Truncate(const char* path, uint64_t size);
    static int  FtruncateFd(int fd, uint64_t size);   // the slot's volume
};

// RAII for the metadata-writer token (see Ext4::WriterBegin)
struct Ext4WriterGuard {   // one volume's token
    Ext4Vol* v;
    explicit Ext4WriterGuard(Ext4Vol* vv) : v(vv) { v->WriterBegin(); }
    ~Ext4WriterGuard() { v->WriterEnd(); }
};

// see ls_e4map.cpp; null until a file on a volume is mapped shared
extern void (*g_e4_map_wrote)(uint32_t dev, uint32_t ino, uint64_t old_size, uint64_t off, const void* data, uint32_t len);
extern void (*g_e4_map_sized)(uint32_t dev, uint32_t ino, uint64_t old_size, uint64_t new_size);
extern void (*g_e4_map_overlay)(uint32_t dev, uint32_t ino, uint64_t off, void* buf, uint32_t len);
extern void (*g_e4_map_sync)(Ext4Vol* v, bool yield);
