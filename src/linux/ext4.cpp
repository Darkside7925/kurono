//  kurono os - ext4 filesystem driver implementation
//  full read/write ext4 support for accessing the linux partition

#include "ext4.h"
#include "../system/limits.h"
#include "../fs/pathbuf.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"      // sizes the metadata block cache from RAM
#include "../drivers/serial.h"
#include "../drivers/nvme.h"
#include "../kernel/time.h"
#include "../kernel/vmm.h"      // PTE_USER and the current address space, for the DMA check
#include "../kernel/kimage.h"   // KernelPhysOf (the direct-pass contiguity check, datapath)
#include "../proc/spinlock.h"   // g_ext4_fd_lock, lock level 5b
#include "../proc/lockcheck.h"  // register g_ext4_fd_lock with lockcheck
#include "../system/kos.h"      // the kurono.ext4.legacy revert flag
#include "../third_party/lwext4_port/lwext4_port.h"  // jbd2 journal replay (dirty fs)
#include "../proc/scheduler.h"  // the writer token's owner is the current task
#include "../proc/smp.h"        // a waiter with interrupts off still serves TLB rounds while it waits.

// current unix time in whole seconds, for inode timestamps
static uint32_t e4_now_secs() {
    return (uint32_t)(TimeManager::NowUTC().us / 1000000ull);
}
// monotonic microseconds (the time manager's clock) - the transaction batch age uses it.
static uint64_t e4_now_us() { return TimeManager::NowUTC().us; }

// s_state bit 0: set means the last session ended with a consistent image. this
// driver writes metadata without a journal, so the bit is what tells linux whether
// to fsck us after a crash. mount clears it for the session and unmount sets it again.
static constexpr uint16_t E4_STATE_VALID_FS = 0x0001;
// true between the in-use write in Mount and the clean write in Unmount. Unmount must not write a
// superblock when it is called on a volume it never marked (or on nothing at all): blk_write still
// points at the last device.
#define E4GD_PEND_MAX 32u   // pending descriptor writes per volume
// per-volume state. Every Ext4Vol owns one. The legacy volume uses a static instance.
// Code reaches it as SS->name.
struct E4VolSess {
    bool g_e4_session_dirty = false;
    bool g_e4_unmounting = false;   // Unmount is past `mounted = false`, the journal still works
    uint32_t g_e4_mount_epoch = 0;
    uint32_t g_e4_sb_dirty = 0;
    uint32_t g_e4_meta_seq = 0;
    uint32_t g_e4_meta_depth = 0;
    uint64_t g_e4_sb_last_us = 0;
    uint64_t g_gd_pend[E4GD_PEND_MAX];
    uint32_t g_gd_npend = 0;
    uint32_t g_gd_must = 0;
    uint32_t g_e4_ops = 0;
    // #25: 1 while every metadata write of the session goes through the journal (see JsessBypass);
    // the number of sessions' bypass events for the log.
    uint32_t g_e4_jarmed = 0;
    uint32_t g_e4_jbypass = 0;
    bool g_e4_aborted = false;     // a write or a commit failed: Sync/Fsync must say so
    // unlinked inodes still held open, oldest first. on disk they are ext4's orphan list: the
    // superblock names the newest, each inode's i_dtime the next older one. changed only by the
    // transaction owner.
    uint32_t* g_e4_olist = nullptr;
    uint32_t g_e4_olist_n = 0, g_e4_olist_cap = 0;
    int32_t  g_e4_quar_ix[64];     // inode-cache slots holding quarantined runs (fd lock)
    uint32_t g_e4_quar_n = 0;      // listed in g_e4_quar_ix
    uint32_t g_e4_quar_cnt = 0;    // slots with quarantined runs (> quar_n: scan the cache)
    // TEST ONLY (kurono.ext4.jbdstop=1): the first live transaction is committed and left
    // uncheckpointed; its images stay as the read overlay and the volume is read-only.
    bool g_e4_jbd_frozen = false;
};

bool Ext4Vol::IsReadOnlyForced() { return read_only_forced; }

// J3: the mounted volume's own cache flush. Every journal barrier and Sync/Fsync uses this, so a
// SATA volume gets its AHCI flush and a second NVMe its own controller, not NVMe controller 0.
// A mount that passed no callback gets no barrier - the same as a device without a write cache -
// and says so once.
bool Ext4Vol::DevFlush() {
    if (blk_flush) return blk_flush(blk_flush_ctx);
    // no callback: keep the barrier every caller had before J3 (the first NVMe controller), so
    // the mounts that pass none (installer, kld disk, dual boot, grub entry, kls) lose nothing.
    // it reaches the right device only for a volume on that controller. (ext4-perf lead)
    static bool warned = false;
    if (!warned) {
        warned = true;
        SerialLogger::Log("[ext4] no cache-flush callback for this volume; journal barriers use "
                          "the first NVMe controller (old behaviour)\r\n");
    }
    return NVMe::Flush();   // R2: report a failed barrier
}

// a commit failed while its log could still be live. Falling back to in-place write-back would
// let the next mount replay the old transaction over those writes. The same failure in memory
// (staged images dropped without a checkpoint) leaves bitmaps that do not match the inode cache.
// Like Linux's journal, abort to read-only here and refuse every later device write.
void Ext4Vol::JournalAbortReadOnly(int rc) {
    if (read_only_forced) return;
    read_only_forced = true;
    SS->g_e4_aborted = true;
    SerialLogger::Log("[ext4] journal commit FAILED rc=");
    SerialLogger::LogDec(rc);
    SerialLogger::Log("; the log is live - forcing the volume READ-ONLY (no write-back fallback)\r\n");
}

// the ext4 fd-table and alias lock. it guards the open file records and cache slot
// bookkeeping, never device i/o or inode content, which kls serializes today.
static Spinlock g_ext4_fd_lock;
// the global fd table: every volume's open descriptions, under g_ext4_fd_lock. A slot
// keeps its volume pointer after a close (a stale handle then reaches the right volume and its
// gen check); the volume's Unmount clears the pointers of all its slots.
static Ext4File g_e4_files[EXT4_MAX_OPEN_FILES];
static uint32_t g_e4_files_next = 0;   // next-fit start of the free-slot search (fd lock)
static inline bool e4_live(const Ext4File* f, const Ext4Vol* v) { return f->open && f->vol == v; }
// the fs-metadata lock for lock-dropped ext4 reads. it guards the inode entry content
// copied by readers and published by writers, only memcpy and counters, never device i/o.
static Spinlock g_ext4_lock;
// the read-through metadata block cache's leaf lock. Its sections are a 4 KiB memcpy or a
// counter, never device I/O. It guards block_cache[], block_cache_blk[] and the insert epoch.
static Spinlock g_ext4_bcache_lock;
// block buffers for the transaction owner when the heap has nothing left: an operation that already
// staged part of its blocks has to be able to finish.
#define E4_RSV_N 48
alignas(4096) static uint8_t g_e4_rsv[E4_RSV_N][4096];
static uint64_t g_e4_rsv_busy = 0;
static void BFree(void* p) {
    uintptr_t a = (uintptr_t)p, b = (uintptr_t)g_e4_rsv;
    if (a >= b && a < b + sizeof(g_e4_rsv)) {
        __atomic_and_fetch(&g_e4_rsv_busy, ~(1ull << ((a - b) / 4096)), __ATOMIC_ACQ_REL);
        return;
    }
    KernelHeap::Free(p);
}
// the data block cache's leaf lock. Never hold it together with g_ext4_bcache_lock.
static Spinlock g_e4_dcache_lock;
static bool g_e4_lock_registered = false;

// one owner-word lock per object, see DESIGN-multicore.md section 2. It works like LK->g_e4_tok_owner:
// the same word, the same waiter (pause-spin, TLB service when IF-off, never sleep) and the same check
// that only the holder releases. The key is different: one lock per object instead of one per
// filesystem, so writers on different objects do not wait on each other. It is owner-recursive:
struct E4ObjLock {
    volatile uintptr_t owner;
    uint64_t acq, contended, spins;
};
static uintptr_t e4_tok_self();
static bool e4_boot_flag(const char* token);   // definition below

// per-block-group allocation lock (DESIGN-multicore.md §4): one per block group, array sized at
// mount. a volume with more groups than the cap falls back to the global token.
// (moved up with the per-volume lock state, datafs)
#define EXT4_INODE_LOCK_SLOTS 64u
#define EXT4_DIR_LOCK_SLOTS 64u
enum { E4NS_READ = 0, E4NS_WRITE = 1 };
struct E4NsState { volatile uintptr_t writer; volatile uint32_t readers; uint32_t wdepth; };
#define E4_GROUP_LOCKS_MAX 65536u
// per-volume locks. Every Ext4Vol owns one. The legacy volume uses a static instance.
// Code reaches it as LK->name.
struct E4VolLocks {
    E4ObjLock* g_e4_grp_locks = nullptr;
    uint32_t g_e4_grp_locks_n = 0;
    E4ObjLock g_e4_ino_locks[EXT4_INODE_LOCK_SLOTS];
    E4ObjLock g_e4_dir_locks[EXT4_DIR_LOCK_SLOTS];
    E4ObjLock g_e4_sw_lock;
    E4ObjLock g_e4_meta_lock;
    bool g_e4_mc = false;
    E4NsState g_e4_ns;
    volatile uintptr_t g_e4_tok_owner = 0;
    uint32_t g_e4_tok_depth = 0;
    bool g_e4_tok_registered = false;
};

// per-inode lock (DESIGN-multicore.md §3): a stripe array keyed by ino. two different inodes may
// share a stripe (false conflict) but two writers on one inode always do (correct). fixed static
// storage, no allocation.

// a per-directory lock for one directory's entry array. it is separate from inode
// locks so a namespace operation can hold the directory lock and then an inode lock
// without a cycle.

// superblock counters + WriteSb (DESIGN-multicore.md §4.2): the bump and the whole-superblock
// write are one unit (two concurrent writes would interleave two images). taken under a group.

// sub-sector metadata RMW (DESIGN-multicore.md §1.1): inode records and group descriptors are
// not sector aligned, and BlockDev does a sector read-modify-write for them, so two different
// inodes sharing one 512-byte sector would lose one image update even under per-inode locks.
// every non-whole-block WriteBytes/WriteBlock takes this innermost (it is the only thing two
// different inodes' image writes share). whole-block writes are exclusive to their object and
// do not take it, so the data path stays parallel.

static void e4_obj_lock_init(E4ObjLock* L) {
    __atomic_store_n(&L->owner, (uintptr_t)0, __ATOMIC_RELAXED);
    L->acq = L->contended = L->spins = 0;
}
static bool e4_obj_lock_rec(E4ObjLock* L) {
    uintptr_t me = e4_tok_self();
    if (__atomic_load_n(&L->owner, __ATOMIC_RELAXED) == me) return false;   // already ours: one hold
    uintptr_t z = 0;
    if (__atomic_compare_exchange_n(&L->owner, &z, me, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        __atomic_add_fetch(&L->acq, 1, __ATOMIC_RELAXED);
        return true;
    }
    __atomic_add_fetch(&L->contended, 1, __ATOMIC_RELAXED);
    uint64_t fl;
    __asm__ __volatile__("pushfq; pop %0" : "=r"(fl) :: "memory");
    const bool if_off = (fl & 0x200ULL) == 0;
    uint64_t spins = 0;
    for (;;) {
        if (__atomic_load_n(&L->owner, __ATOMIC_RELAXED) == 0) {
            z = 0;
            if (__atomic_compare_exchange_n(&L->owner, &z, me, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
        }
        __asm__ __volatile__("pause" ::: "memory");
        if ((++spins & 1023u) == 0) {
            __atomic_add_fetch(&L->spins, 1, __ATOMIC_RELAXED);
            if (if_off) SMP::ServicePendingTlbInline();
        }
    }
    __atomic_add_fetch(&L->acq, 1, __ATOMIC_RELAXED);
    return true;
}
static void e4_obj_unlock(E4ObjLock* L) {
    uintptr_t me = e4_tok_self();
    if (__atomic_load_n(&L->owner, __ATOMIC_RELAXED) != me) {   // never release someone else's lock
        static uint32_t s_badobj = 0;
        if (s_badobj++ < 4) SerialLogger::Log("[ext4] object lock released by a non-holder ignored\r\n");
        return;
    }
    __atomic_store_n(&L->owner, (uintptr_t)0, __ATOMIC_RELEASE);
}

// the rollback switch (DESIGN-multicore.md §12): kurono.ext4.mc=global makes every new guard take
// the global token instead of its object lock, i.e. the old single-writer driver, byte for byte.
// default: the object locks. an A/B runs the same image under the flag and must match.
static bool e4_mc_global() {
    static int v = -1;
    if (v < 0) v = e4_boot_flag("kurono.ext4.mc=global") ? 1 : 0;
    return v != 0;
}
// the ONE switch every guard reads: true = object locks, false = the global token. set at mount so
// a class is either all-object or all-token, never mixed (mixing would let a token holder and an
// object holder deadlock). false before mount (no writer exists yet anyway) and after unmount.

static void e4_lock_init() {
    if (g_e4_lock_registered) return;
    g_e4_lock_registered = true;
    LockCheck::Register((const void*)&g_ext4_fd_lock, LockCheck::RANK_EXT4FD, "ext4fd");
    LockCheck::Register((const void*)&g_ext4_lock, LockCheck::RANK_EXT4, "ext4");
    LockCheck::Register((const void*)&g_ext4_bcache_lock, LockCheck::RANK_LEAF, "ext4bcache");
    LockCheck::Register((const void*)&g_e4_dcache_lock, LockCheck::RANK_LEAF, "ext4dcache");
}
// publish a shared inode entry for lock-dropped readers: write the new image, then bump
// gen in one short section with no I/O. callers hold the object lock. a directory bumps gen
// on every add, remove or replace so readers revalidate.
static void e4_publish(Ext4InodeEnt* e, const Ext4Inode* work) {
    e4_lock_init();
    SpinLockCpuGuard g(g_ext4_fd_lock);
    SpinLockCpuGuard mg(g_ext4_lock);
    if (work) e->inode = *work;
    e->gen++;
}
static void e4_snapshot(Ext4InodeEnt* e, Ext4Inode* out) {
    e4_lock_init();
    SpinLockCpuGuard mg(g_ext4_lock);
    *out = e->inode;
}
// mount epoch: bumped by Mount/Unmount so a lock-dropped reader can notice a
// runtime remount.

// one recursive object guard (DESIGN-multicore.md §2). the lock word is owner-recursive: re-taking
// it from the same task is a no-op and only the outermost guard releases it, so a documented entry
// point can hold it while leaf helpers re-enter. `L == nullptr` (or the rollback flag) takes the
// global writer token instead of an object lock, which reproduces the old single-writer driver.
struct E4ObjGuard {
    Ext4Vol* v = nullptr;   // the volume the lock (or its token fallback) belongs to
    E4ObjLock* L = nullptr;
    bool held = false;
    bool tok = false;
    E4ObjGuard(Ext4Vol* vol, E4ObjLock* l) : v(vol) {
        if (!v->LK->g_e4_mc || !l) { v->WriterBegin(); tok = true; return; }
        L = l;
        held = e4_obj_lock_rec(l);
    }
    // a strictly disabled guard (`on == false`): takes nothing at all, not even the token fallback.
    // for a reader that only needs this object's lock when a condition it checks for holds.
    E4ObjGuard(Ext4Vol* vol, E4ObjLock* l, bool on) : v(vol) {
        if (!on) return;
        if (!v->LK->g_e4_mc || !l) { v->WriterBegin(); tok = true; return; }
        L = l;
        held = e4_obj_lock_rec(l);
    }
    ~E4ObjGuard() {
        if (held && L) e4_obj_unlock(L);
        if (tok) v->WriterEnd();
    }
    E4ObjGuard(const E4ObjGuard&) = delete;
    E4ObjGuard& operator=(const E4ObjGuard&) = delete;
};

E4ObjLock* Ext4Vol::e4_ino_slot(uint32_t ino) { return &LK->g_e4_ino_locks[ino % EXT4_INODE_LOCK_SLOTS]; }

// per-inode lock (DESIGN-multicore.md §3): one inode's size / extent tree / link count / image.
// an explicit "disabled" form (on=false) is a no-op, for a reader that only needs the lock when
// the inode's map turned out to be block-stored.
struct E4InoGuard {
    E4ObjGuard g;
    E4InoGuard(Ext4Vol* v, uint32_t ino) : g(v, v->e4_ino_slot(ino)) {}
    E4InoGuard(Ext4Vol* v, uint32_t ino, bool on) : g(v, v->e4_ino_slot(ino), on) {}
};
// per-block-group lock (DESIGN-multicore.md §4): one group's bitmaps + descriptor. a volume with
// no lock array (too many groups) or an out-of-range group falls back to the token.
struct E4GrpGuard {
    E4ObjGuard g;
    E4GrpGuard(Ext4Vol* v, uint32_t grp)
        : g(v, (v->LK->g_e4_grp_locks && grp < v->LK->g_e4_grp_locks_n) ? &v->LK->g_e4_grp_locks[grp] : nullptr) {}
};
// superblock counters + WriteSb (DESIGN-multicore.md §4.2): the bump and the whole-superblock
// image write are one unit.
struct E4SwGuard { E4ObjGuard g; explicit E4SwGuard(Ext4Vol* v) : g(v, &v->LK->g_e4_sw_lock) {} };
// sub-sector metadata RMW (DESIGN-multicore.md §1.1): the innermost lock, taken around a device
// write that is not a whole number of 512-byte sectors. see WriteBytes/WriteBlock.
struct E4MetaGuard { E4ObjGuard g; explicit E4MetaGuard(Ext4Vol* v) : g(v, &v->LK->g_e4_meta_lock) {} };

E4ObjLock* Ext4Vol::e4_dir_slot(uint32_t ino) { return &LK->g_e4_dir_locks[ino % EXT4_DIR_LOCK_SLOTS]; }
// per-directory entry-array lock (DESIGN-multicore.md §3.3): a directory's dirent bytes + its
// inode's size/extent tree. always taken ABOVE the inode lock (see the array comment).
struct E4DirGuard { E4ObjGuard g; E4DirGuard(Ext4Vol* v, uint32_t ino) : g(v, v->e4_dir_slot(ino)) {} };
// rename takes two directory locks; order them by SLOT, not by inode number: the array is
// striped, so ino order is not a total order on the locks (ino 2/65 vs 1/66 is a cycle).
static uint32_t e4_dir_idx(uint32_t ino) { return ino % EXT4_DIR_LOCK_SLOTS; }
// two directory locks, taken in slot order (member init order is declaration order). used by
// rename, the only place two DIRECTORY objects are held at once.
struct E4DirPair {
    E4ObjGuard a, b;
    E4DirPair(Ext4Vol* v, uint32_t i1, uint32_t i2)
        : a(v, v->e4_dir_slot(e4_dir_idx(i1) <= e4_dir_idx(i2) ? i1 : i2)),
          b(v, v->e4_dir_slot(e4_dir_idx(i1) <= e4_dir_idx(i2) ? i2 : i1)) {}
};

// namespace structural RW lock (DESIGN-multicore.md §8 step c). create/mkdir/unlink only touch
// one already-resolved parent and never change WHERE a directory lives, so several run at once
// (shared). rmdir and rename change the tree (or replace a name two paths can race on), so they
// take it exclusive. this is what keeps a mutator's PathWalk from resolving a parent that a
// concurrent rmdir/rename is removing or moving: the read side is held across resolve+mutation.
// lock rank: NS above DIR above INODE; nobody takes NS while holding DIR.
struct E4NsGuard {
    Ext4Vol* v;
    bool tok = false, w = false, rd = false;
    E4NsGuard(Ext4Vol* vol, int mode) : v(vol) {
        if (!v->LK->g_e4_mc) { v->WriterBegin(); tok = true; return; }
        uintptr_t me = e4_tok_self();
        uint64_t fl;
        __asm__ __volatile__("pushfq; pop %0" : "=r"(fl) :: "memory");
        const bool if_off = (fl & 0x200ULL) == 0;
        uint64_t spins = 0;
        if (mode == E4NS_WRITE) {
            if (__atomic_load_n(&v->LK->g_e4_ns.writer, __ATOMIC_SEQ_CST) == me) {
                v->LK->g_e4_ns.wdepth++; w = true; return;
            }
            uintptr_t z = 0;
            while (!__atomic_compare_exchange_n(&v->LK->g_e4_ns.writer, &z, me, false,
                                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                z = 0;
                __asm__ __volatile__("pause" ::: "memory");
                if ((++spins & 1023u) == 0 && if_off) SMP::ServicePendingTlbInline();
            }
            // we own the writer word, so no NEW reader can enter; drain the ones inside.
            // (a nested read in the same task must not have been taken before this - see below)
            while (__atomic_load_n(&v->LK->g_e4_ns.readers, __ATOMIC_SEQ_CST) != 0) {
                __asm__ __volatile__("pause" ::: "memory");
                if ((++spins & 1023u) == 0 && if_off) SMP::ServicePendingTlbInline();
            }
            w = true;
        } else {
            if (__atomic_load_n(&v->LK->g_e4_ns.writer, __ATOMIC_SEQ_CST) == me) {
                __atomic_add_fetch(&v->LK->g_e4_ns.readers, 1u, __ATOMIC_SEQ_CST); rd = true; return;
            }
            for (;;) {
                if (__atomic_load_n(&v->LK->g_e4_ns.writer, __ATOMIC_SEQ_CST) == 0) {
                    __atomic_add_fetch(&v->LK->g_e4_ns.readers, 1u, __ATOMIC_SEQ_CST);
                    if (__atomic_load_n(&v->LK->g_e4_ns.writer, __ATOMIC_SEQ_CST) == 0) break;
                    __atomic_sub_fetch(&v->LK->g_e4_ns.readers, 1u, __ATOMIC_SEQ_CST);
                }
                __asm__ __volatile__("pause" ::: "memory");
                if ((++spins & 1023u) == 0 && if_off) SMP::ServicePendingTlbInline();
            }
            rd = true;
        }
    }
    ~E4NsGuard() {
        if (tok) { v->WriterEnd(); return; }
        if (w) {
            if (v->LK->g_e4_ns.wdepth) v->LK->g_e4_ns.wdepth--;
            else __atomic_store_n(&v->LK->g_e4_ns.writer, (uintptr_t)0, __ATOMIC_SEQ_CST);
        } else if (rd) {
            __atomic_sub_fetch(&v->LK->g_e4_ns.readers, 1u, __ATOMIC_SEQ_CST);
        }
    }
    E4NsGuard(const E4NsGuard&) = delete;
    E4NsGuard& operator=(const E4NsGuard&) = delete;
};

//  metadata checksums (metadata_csum)
//
//  A default Debian 13 ext4 carries metadata_csum + metadata_csum_seed: the
//  superblock, every group descriptor, both bitmaps per group, every inode,
//  every block-stored extent node and every directory block carry a crc32c
//  that must be recomputed whenever the object is rewritten. The driver used
//  to rewrite them all as-is, which e2fsck reports as "checksum does not
//  match" on the next Linux mount. These helpers are the one place that
//  computes it; every metadata write goes through them.
//
//  The algorithm is the on-disk one (ext4 / lwext4's ext4_crc32c): crc32c
//  over the bytes with init ~0 and no final xor, seeded per object as below.
//  Verified bit-exact against mke2fs 1.47 images (see tools/ext4host).
#define E4_CRC_INIT 0xFFFFFFFFu

// crc32c (Castagnoli), reflected, table-driven. the table is built at compile
// time (1 KiB .rodata) so no first-call race; every metadata write of a small
// file costs a whole-block checksum, and the bit-at-a-time loop was most of the
// create path's CPU. the transform is the same polynomial and bit order, so
// the on-disk checksums are unchanged (e2fsck is the judge).
struct E4Crc32cTable {
    uint32_t v[256];
    constexpr E4Crc32cTable() : v() {
        const uint32_t poly = 0x82F63B78u;
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int b = 0; b < 8; b++)
                c = (c >> 1) ^ (poly & (uint32_t)(-(int32_t)(c & 1)));
            v[i] = c;
        }
    }
};
static constexpr E4Crc32cTable e4_crc32c_table{};

static uint32_t e4_crc32c(uint32_t crc, const void* buf, uint32_t len) {
    const uint8_t* p = (const uint8_t*)buf;
    for (uint32_t i = 0; i < len; i++)
        crc = (crc >> 8) ^ e4_crc32c_table.v[(crc ^ p[i]) & 0xFFu];
    return crc;
}

bool Ext4Vol::HasMetaCsum() {
    return (sb.s_feature_ro_compat & 0x400) != 0;   // EXT4_FRO_COM_METADATA_CSUM
}
// the per-filesystem checksum seed: s_checksum_seed when the fs carries it
// (metadata_csum_seed), else crc32c(~0, s_uuid). both are what ext4 does.
uint32_t Ext4Vol::CsumSeed() {
    if (sb.s_feature_incompat & 0x2000)   // EXT4_FINCOM_CSUM_SEED
        return sb.s_checksum_seed;
    return e4_crc32c(E4_CRC_INIT, sb.s_uuid, sizeof(sb.s_uuid));
}

// superblock: crc32c(~0, sb[0 .. 0x3FC)). s_checksum is the last 4 bytes of
// the 1024-byte superblock.
void Ext4Vol::SbCsumSet(Ext4Superblock* s) {
    if (!HasMetaCsum()) return;
    s->s_checksum = e4_crc32c(E4_CRC_INIT, s, 0x3FC);
}

// group descriptor: crc32c(seed, group_le32) then crc32c(., desc[0..desc_size]),
// with the checksum field (offset 0x1E, 2 bytes) zeroed during the crc.
uint16_t Ext4Vol::GdCsum(Ext4GroupDesc* gd, uint32_t grp) {
    uint16_t keep = gd->bg_checksum;
    gd->bg_checksum = 0;
    uint32_t c = e4_crc32c(CsumSeed(), &grp, sizeof(grp));
    c = e4_crc32c(c, gd, desc_size);
    gd->bg_checksum = keep;
    return (uint16_t)(c & 0xFFFF);
}
// block/inode bitmap: crc32c(seed, bitmap[0 .. bits/8]).
uint32_t Ext4Vol::BitmapCsum(const uint8_t* bmp, uint32_t bits) {
    return e4_crc32c(CsumSeed(), bmp, bits / 8);
}
// bg_itable_unused = how many inodes at the END of the group's inode table are
// still free. ext4 keeps it exact and e2fsck checks it ("invalid unused inodes
// count", and then treats allocated inodes as unused). recompute it from the
// inode bitmap: the longest run of clear bits at the tail. the inode bitmap is
// already in hand at the call sites.
void Ext4Vol::SetItableUnused(Ext4GroupDesc* gd, const uint8_t* ibmp, uint32_t grp) {
    uint32_t last = inodes_per_group;                  // count of inodes in this group
    if (grp == groups_count - 1 && sb.s_inodes_count) {
        uint32_t used = sb.s_inodes_count - grp * inodes_per_group;
        if (used < last) last = used;
    }
    uint32_t unused = 0;
    while (unused < last) {
        uint32_t idx = last - 1 - unused;
        if (ibmp[idx / 8] & (1 << (idx % 8))) break;   // allocated: the tail run ends
        unused++;
    }
    gd->bg_itable_unused_lo = (uint16_t)(unused & 0xFFFF);
    if (desc_size >= 64) gd->bg_itable_unused_hi = (uint16_t)(unused >> 16);
}
// the two bitmap checksums a group descriptor carries, low 16 in *_csum_lo and
// (in a 64-byte descriptor) high 16 in *_csum_hi.
void Ext4Vol::SetBlockBitmapCsum(Ext4GroupDesc* gd, const uint8_t* bmp) {
    if (!HasMetaCsum() || !bmp) return;
    uint32_t c = BitmapCsum(bmp, sb.s_blocks_per_group);
    gd->bg_block_bitmap_csum_lo = (uint16_t)(c & 0xFFFF);
    if (desc_size >= 64) gd->bg_block_bitmap_csum_hi = (uint16_t)(c >> 16);
}
void Ext4Vol::SetInodeBitmapCsum(Ext4GroupDesc* gd, const uint8_t* bmp) {
    if (!HasMetaCsum() || !bmp) return;
    uint32_t c = BitmapCsum(bmp, inodes_per_group);
    gd->bg_inode_bitmap_csum_lo = (uint16_t)(c & 0xFFFF);
    if (desc_size >= 64) gd->bg_inode_bitmap_csum_hi = (uint16_t)(c >> 16);
}

// inode: crc32c(seed, ino_le32), crc32c(., gen_le32), crc32c(., inode[0..isz]),
// with both checksum fields zeroed. lo -> offset 0x7C, hi -> 0x82 (only when
// the inode is larger than the 128-byte minimum). hashes the WHOLE inode.
void Ext4Vol::InodeCsumSetBytes(uint8_t* p, uint32_t isz, uint32_t ino, uint32_t gen) {
    if (!HasMetaCsum() || !p) return;
    if (isz < 128 || isz > 256) return;
    // the hi half exists only when i_extra_isize reaches past it: a record without extras (a freed
    // one) has the low half alone, and what lies at 0x82 is hashed like any other byte
    const bool has_hi = isz > 128 && *(const uint16_t*)(p + 0x80) >= 4;
    *(uint16_t*)(p + 0x7C) = 0;
    if (has_hi) *(uint16_t*)(p + 0x82) = 0;
    uint32_t c = e4_crc32c(CsumSeed(), &ino, sizeof(ino));
    c = e4_crc32c(c, &gen, sizeof(gen));
    c = e4_crc32c(c, p, isz);
    *(uint16_t*)(p + 0x7C) = (uint16_t)(c & 0xFFFF);
    if (has_hi) *(uint16_t*)(p + 0x82) = (uint16_t)(c >> 16);
}
// the same for the 160-byte struct image the callers hold: pad to a full inode
// with the on-disk tail (read back by the caller when it matters). this is used
// where the inode is freshly built and its tail is all zero anyway.
void Ext4Vol::InodeCsumSet(Ext4Inode* in, uint32_t ino) {
    if (!HasMetaCsum() || !in) return;
    uint8_t img[256];
    memset(img, 0, sizeof(img));
    memcpy(img, in, sizeof(Ext4Inode));
    InodeCsumSetBytes(img, inode_size > 256 ? 256 : inode_size, ino, in->i_generation);
    memcpy(in, img, sizeof(Ext4Inode));
}

// block-stored extent node: a 4-byte crc at 12 + 12*eh_max. the inline root
// (in i_block) has no tail, so callers only use this for block nodes.
void Ext4Vol::ExtBlockCsumSet(uint8_t* node, uint32_t ino, uint32_t gen) {
    if (!HasMetaCsum() || !node) return;
    const Ext4ExtentHeader* eh = (const Ext4ExtentHeader*)node;
    uint32_t tail = (uint32_t)(sizeof(Ext4ExtentHeader) +
                               (uint32_t)sizeof(Ext4Extent) * eh->eh_max);
    if (tail + 4 > block_size) return;
    uint32_t c = e4_crc32c(CsumSeed(), &ino, sizeof(ino));
    c = e4_crc32c(c, &gen, sizeof(gen));
    c = e4_crc32c(c, node, tail);
    memcpy(node + tail, &c, 4);
}

// directory block: crc32c(seed, ino_le32), crc32c(., gen_le32), crc32c(.,
// entries[0 .. block_size-12]), stored in the fake dirent tail (file_type
// 0xDE) that every metadata_csum directory block ends with.
void Ext4Vol::DirBlockCsumSet(uint8_t* blk, uint32_t dir_ino, uint32_t gen) {
    if (!HasMetaCsum() || !blk || block_size < 12) return;
    uint32_t tail = block_size - 12;
    uint8_t* t = blk + tail;
    t[4] = 12; t[5] = 0;           // rec_len = 12
    t[6] = 0;                      // name_len = 0
    t[7] = 0xDE;                   // EXT4_DIRENTRY_DIR_CSUM
    uint32_t c = e4_crc32c(CsumSeed(), &dir_ino, sizeof(dir_ino));
    c = e4_crc32c(c, &gen, sizeof(gen));
    c = e4_crc32c(c, blk, tail);
    memcpy(t + 8, &c, 4);
}

uint32_t Ext4Vol::DirTailBytes() {
    return HasMetaCsum() ? 12 : 0;
}

// write-behind counter cache: set when an allocation changes the free counts but the superblock
// still holds old numbers. WriteSb always writes current counts, so clearing the flag only
// skips a redundant write. checksummed descriptors use stamp then write, never bare WriteBytes.
void Ext4Vol::WriteSb() {
    SbCsumSet(&sb);
    // in place: mount, unmount and sessions without a journal. a journaled session keeps RECOVER set
    // from mount to unmount, like linux, and its superblock changes travel in the commit
    // (e4jbd_stage_sb), so the only copy on the disk is never half rewritten beside an empty log.
    WriteBytes(1024, 1024, &sb);   // the real 1 KB: sizeof(sb) is 1024 now
    // this image carries the current counters, so the deferred flush (if any) is satisfied.
    __atomic_store_n(&SS->g_e4_sb_dirty, 0u, __ATOMIC_RELAXED);
}
// Flush the deferred superblock counters: one whole-superblock write per outermost mutator instead
// of one per allocation. The counter edits themselves happen under LK->g_e4_sw_lock, and this takes the
// same lock around "dirty? -> write -> clear", so a concurrent allocator cannot lose its bump
// (it either lands before the write, or sets dirty again after it). A no-op when clean, when the
// volume is read-only (no write callback), or when nothing is mounted.
void Ext4Vol::SbFlush() {
    if (!blk_write) return;
    if (!__atomic_load_n(&SS->g_e4_sb_dirty, __ATOMIC_RELAXED)) return;
    if (__atomic_load_n(&SS->g_e4_jarmed, __ATOMIC_ACQUIRE)) return;   // the next commit carries it
    E4SwGuard sg(this);
    if (!SS->g_e4_sb_dirty) return;
    WriteSb();     // writes the current counters + checksum; clears the dirty flag itself
}
// #25: see the header. The superblock lock is a leaf here (nothing is taken under it),
// so a caller holding group / inode / meta locks may call this. Concurrent bypassers wait on that
// lock until the marker is durable; the armed flag drops only after the flush.
int Ext4Vol::JsessBypass() {
    if (!__atomic_load_n(&SS->g_e4_jarmed, __ATOMIC_ACQUIRE)) return 0;
    E4SwGuard sg(this);
    if (!__atomic_load_n(&SS->g_e4_jarmed, __ATOMIC_ACQUIRE)) return 0;
    if (!blk_write || read_only_forced) return -5;
    sb.s_state &= (uint16_t)~E4_STATE_VALID_FS;
    WriteSb();
    if (!DevFlush()) {
        // the in-use marker is not durable: the in-place write must not land beside a superblock
        // that still says clean. stop writing, like a failed journal commit.
        SerialLogger::Log("[ext4] could not flush the in-use marker before an in-place metadata write\r\n");
        JournalAbortReadOnly(-5);
        return -5;
    }
    __atomic_store_n(&SS->g_e4_jarmed, 0u, __ATOMIC_RELEASE);
    uint32_t n = ++SS->g_e4_jbypass;
    if (n <= 4) {
        SerialLogger::Log("[ext4] a metadata write outside the journal (caller ");
        SerialLogger::LogHex((uint64_t)(uintptr_t)__builtin_return_address(0));
        SerialLogger::Log("): volume marked in use until unmount\r\n");
    }
    return 0;
}

void Ext4Vol::WriteGd(uint32_t grp, Ext4GroupDesc* gd) {
    gd->bg_checksum = GdCsum(gd, grp);
    uint64_t gdt_block = (block_size == 1024) ? 2 : 1;
    uint64_t at = gdt_block * block_size + (uint64_t)grp * desc_size;
    // a deferred descriptor is written at the end of the op (descriptor write coalescing). A change
    // that later writes rely on (bg_flags, a smaller bg_itable_unused) is marked must-precede. The
    // caller holds this group's lock, so the cached image is the current one.
    if (GdDeferOn() && JsessBypass() == 0) {   // a deferred descriptor lands in place (#25, datafs)
        Ext4GroupDesc old;
        if (GetGroupDesc(grp, &old) == 0) {
            uint32_t ou = old.bg_itable_unused_lo, nu = gd->bg_itable_unused_lo;
            if (desc_size >= 64) { ou |= (uint32_t)old.bg_itable_unused_hi << 16; nu |= (uint32_t)gd->bg_itable_unused_hi << 16; }
            bool must = old.bg_flags != gd->bg_flags || nu < ou;
            if (GdDefer(at, desc_size, gd, must) == 0) return;
        }
    }
    MetaWriteBytes(at, desc_size, gd);   // updates the cached block
}

// the namespace seqlock. directory and bitmap mutators hold E4MetaWr for their whole body, making
// the sequence odd; lock-dropped path walks read it before and after and retry if it moved. the
// deferred inode free can run from a reader's unpin, so its depth is guarded by g_ext4_lock.
static uint64_t g_e4_st_mretry = 0, g_e4_st_mbusy = 0, g_e4_st_mwalk = 0;
struct E4MetaWr {
    Ext4Vol* v;
    explicit E4MetaWr(Ext4Vol* vol) : v(vol) {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_lock);
        if (v->SS->g_e4_meta_depth++ == 0) __atomic_add_fetch(&v->SS->g_e4_meta_seq, 1u, __ATOMIC_SEQ_CST);
    }
    ~E4MetaWr() {
        SpinLockCpuGuard g(g_ext4_lock);
        if (--v->SS->g_e4_meta_depth == 0) __atomic_add_fetch(&v->SS->g_e4_meta_seq, 1u, __ATOMIC_SEQ_CST);
    }
};
uint32_t Ext4Vol::MetaSeq() { return __atomic_load_n(&SS->g_e4_meta_seq, __ATOMIC_SEQ_CST); }
void Ext4Vol::MetaStats(uint64_t* out2) {   // out2 has 3 slots
    out2[0] = __atomic_load_n(&g_e4_st_mretry, __ATOMIC_RELAXED);
    out2[1] = __atomic_load_n(&g_e4_st_mbusy, __ATOMIC_RELAXED);
    out2[2] = __atomic_load_n(&g_e4_st_mwalk, __ATOMIC_RELAXED);
}

// kurono.kls.ext4=global restores the old ext4 model with a private inode copy per fd, immediate
// FreeInode and no deferred free; kurono.kls=global implies it. the same token gates the ls_fs
// elisions. the DMA bounce and level-5b fd lock stay in both modes.
static bool e4_boot_flag(const char* token) {
    const char* s = Kos::Cmdline();
    if (!s || !token || !*token) return false;
    size_t n = 0; while (token[n]) n++;
    for (const char* p = s; *p; p++) {
        if (p != s && p[-1] != ' ') continue;
        size_t i = 0; while (i < n && p[i] == token[i]) i++;
        if (i == n && (p[n] == 0 || p[n] == ' ')) return true;
    }
    return false;
}
// kurono.ext4.<key>=N: the decimal value, or `def` when the token is absent/malformed.
static int e4_boot_int(const char* key, int def) {
    const char* s = Kos::Cmdline();
    if (!s || !key || !*key) return def;
    size_t n = 0; while (key[n]) n++;
    for (const char* p = s; *p; p++) {
        if (p != s && p[-1] != ' ') continue;
        size_t i = 0; while (i < n && p[i] == key[i]) i++;
        if (i != n || p[n] != '=') continue;
        int v = 0; bool any = false;
        for (const char* q = p + n + 1; *q >= '0' && *q <= '9'; q++) {
            v = v * 10 + (*q - '0');
            if (v > 1000000) v = 1000000;
            any = true;
        }
        return any ? v : def;
    }
    return def;
}
static bool e4_ext4_global() {
    static int v = -1;
    if (v < 0) v = (e4_boot_flag("kurono.kls.ext4=global") ||
                    e4_boot_flag("kurono.kls=global")) ? 1 : 0;
    return v != 0;
}
// kurono.ext4.nobcache=1 bypasses metadata read caches so reads hit the device. test only
// and transparent: it exists because cached reads hide torn-read interleavings.
static bool e4_nocache() {
    static int v = -1;
    if (v < 0) v = e4_boot_flag("kurono.ext4.nobcache=1") ? 1 : 0;
    return v != 0;
}
// kurono.ext4.holeprobe=1 (TEST ONLY): count reads that fall in a hole below the inode's i_size.
// An appended file this driver wrote is never sparse, so such a read is the exact signature of the
// "size visible before the bytes/mapping" flake; the count is what a gated run asserts is zero.
static uint64_t g_e4_holes = 0;
// TEST ONLY (tools/ext4host fault phase): fail the Nth block allocation from now, so the deep-split
// reservation can be checked all-or-nothing at every point. 0 = disabled, negative = count only (a
// dry run: never fail but count every allocation so a test can enumerate the points).
static int g_e4_alloc_fail = 0;     // the target index (1-based); 0/negative as above
static int g_e4_alloc_seen = 0;     // allocations attempted since SetAllocFail
static bool e4_alloc_should_fail() {
    if (g_e4_alloc_fail == 0) return false;
    ++g_e4_alloc_seen;
    return g_e4_alloc_fail > 0 && g_e4_alloc_seen == g_e4_alloc_fail;
}
static bool e4_hole_probe() {
    static int v = -1;
    if (v < 0) v = e4_boot_flag("kurono.ext4.holeprobe=1") ? 1 : 0;
    return v != 0;
}
// kurono.ext4.journal=1 sends metadata writes through jbd2, one transaction per mutator,
// with a staged overlay for reads. default off because the write-back path is the e2fsck-clean
// default and stays byte-identical for A/B.
static bool e4_journal_on() {
    static int v = -1;
    if (v < 0) v = e4_boot_flag("kurono.ext4.journal=1") ? 1 : 0;
    return v != 0;
}
// kurono.ext4.jbdstop=1 (test only): the first live transaction commits without checkpointing,
// leaving a committed log and old final blocks. later transactions refuse the dirty log and fall
// back to write-back.
static bool e4_jbdstop() {
    static int v = -1;
    if (v < 0) v = e4_boot_flag("kurono.ext4.jbdstop=1") ? 1 : 0;
    return v != 0;
}
// kurono.ext4.lazysplit=1 (TEST ONLY): reproduce the OLD split ordering. ExtentInsert then skips
// the up-front reservation and each split helper allocates its sibling block lazily as it goes, so
// an ENOSPC partway through a deep split orphans the upper half of a node already rewritten in
// place (the bug this work fixes). Only the fault-injection phase sets it, to prove the new fault
// test bites: with it on, deep3fault must FAIL; with it off (the default), it must PASS.
static bool e4_lazy_split() {
    static int v = -1;
    if (v < 0) v = e4_boot_flag("kurono.ext4.lazysplit=1") ? 1 : 0;
    return v != 0;
}
// kurono.ext4.lazyopen=1 (test only) reproduces the old open order: resolve path, drop dir
// lock, then acquire inode. a concurrent unlink can reap and reuse the ino, so open returns an
// fd to another file. openrace fails with this on.
static bool e4_lazy_open() {
    static int v = -1;
    if (v < 0) v = e4_boot_flag("kurono.ext4.lazyopen=1") ? 1 : 0;
    return v != 0;
}
// group commit: several operations share one jbd2 transaction, paying descriptor and flush costs
// once per batch, while the commit record stays atomic. kurono.ext4.jbdbatch=N sets the
// block limit (default 32); kurono.ext4.jbdage=MS sets the age limit (default 1000).
static uint32_t e4_jbd_batch_blocks() {
    static int v = -2;
    if (v == -2) v = e4_boot_int("kurono.ext4.jbdbatch", 32);
    return v > 0 ? (uint32_t)v : 0;
}
static uint32_t e4_jbd_batch_age_ms() {
    static int v = -2;
    if (v == -2) v = e4_boot_int("kurono.ext4.jbdage", 1000);
    return v > 0 ? (uint32_t)v : 0;
}
// the metadata block cache stays on with the journal. It reads the staged overlay first, so a
// task's own staged images are seen.
void Ext4Vol::e4_sb_flush_op() {
    static int sbe = -1;
    if (sbe < 0) sbe = e4_boot_flag("kurono.ext4.sbeveryop=1") ? 1 : 0;
    const int every = (sbe || JournalOn()) ? 1 : 0;   // the journal is per volume now
    if (!__atomic_load_n(&SS->g_e4_sb_dirty, __ATOMIC_RELAXED)) return;
    uint64_t now = TimeManager::NowUTC().us;
    if (!every && now - __atomic_load_n(&SS->g_e4_sb_last_us, __ATOMIC_RELAXED) < 1000000ull) return;
    __atomic_store_n(&SS->g_e4_sb_last_us, now, __ATOMIC_RELAXED);
    SbFlush();
}
// transaction layer, defined with the jbd2 engine further below (they read JS->g_e4_jbd):
static void e4jbd_commit_task();                    // idle-batch timer task
// outermost mutators hold the transaction for their body and nested helpers join it. the outer
// release flushes deferred superblock counters; without a journal at most once a second, with
// fsync and unmount flushing them. kurono.ext4.sbeveryop=1 restores every-operation writes.
#define E4_MAX_VOLS 8
static Ext4Vol* g_e4_vols[E4_MAX_VOLS];
static void e4_vol_register(Ext4Vol* v) {
    for (int i = 0; i < E4_MAX_VOLS; i++) {
        Ext4Vol* z = nullptr;
        if (__atomic_load_n(&g_e4_vols[i], __ATOMIC_ACQUIRE) == v) return;
        if (__atomic_compare_exchange_n(&g_e4_vols[i], &z, v, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    }
}
static void e4_vol_each(void (*fn)(Ext4Vol*, void*), void* a) {
    for (int i = 0; i < E4_MAX_VOLS; i++) {
        Ext4Vol* v = __atomic_load_n(&g_e4_vols[i], __ATOMIC_ACQUIRE);
        if (v) fn(v, a);
    }
}
static void e4jbd_spawn_task_once();
#define E4JBD_TX_NONE  0
#define E4JBD_TX_OUTER 1
#define E4JBD_TX_INNER 2
// with the journal off, the guard also brackets an op scope for the deferred descriptor writes
// (descriptor write coalescing). Entering counts an op in flight, and leaving writes every pending
// descriptor block (Ext4::OpScopeEnd). A nested guard is just an earlier flush point.
struct E4JbdTxGuard {
    Ext4Vol* v;   // the volume whose transaction this operation runs in
    int r;
    explicit E4JbdTxGuard(Ext4Vol* vol) : v(vol), r(vol->e4jbd_tx_enter()) { if (r == E4JBD_TX_NONE) vol->e4_op_scope_begin(); }
    ~E4JbdTxGuard() {
        if (r != 0) v->e4jbd_tx_leave();
        else v->OpScopeEnd();
        // nested entry: the outer release flushes. A batched transaction still open here has not
        // committed its bitmaps yet, so its superblock counters must wait for the commit.
        if (r != E4JBD_TX_INNER && !v->e4jbd_tx_open_now()) v->e4_sb_flush_op();
    }
    E4JbdTxGuard(const E4JbdTxGuard&) = delete;
    E4JbdTxGuard& operator=(const E4JbdTxGuard&) = delete;
};

// each writer claims a slot for its call, so writers with per-inode locks do not share one
// bounce buffer and one stop reason. A holder never yields. The .bss slots are physically
// contiguous and 4 KB aligned.
#define E4_WB_SLOTS 16
struct E4WrSlot { uint8_t buf[EXT4_BLOCK_SIZE_MAX]; };
alignas(4096) static E4WrSlot g_e4_wr_slots[E4_WB_SLOTS];
static uint32_t g_e4_wr_busy = 0;
static int e4_wb_claim() {
    for (;;) {
        uint32_t m = __atomic_load_n(&g_e4_wr_busy, __ATOMIC_RELAXED);
        if (m != (1u << E4_WB_SLOTS) - 1u) {
            int i = __builtin_ctz(~m);
            if (__atomic_compare_exchange_n(&g_e4_wr_busy, &m, m | (1u << i), false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return i;
            continue;
        }
        __asm__ __volatile__("pause" ::: "memory");
    }
}
static void e4_wb_put(int i) { __atomic_and_fetch(&g_e4_wr_busy, ~(1u << i), __ATOMIC_RELEASE); }

// lock-dropped readers run on several cpus, so they claim a slot from this bounce pool instead of
// sharing g_e4_bounce. slots are physically contiguous .bss and 4 KB aligned. a claim spins only
// while every slot is taken, and readers are in a bounded device read.
#define E4_RB_SLOTS 8
alignas(4096) static uint8_t g_e4_rb[E4_RB_SLOTS][EXT4_BLOCK_SIZE_MAX];
static uint32_t g_e4_rb_busy = 0;
static uint64_t g_e4_st_reads = 0, g_e4_st_regen = 0, g_e4_st_poolwait = 0, g_e4_st_eio = 0;
static uint64_t g_e4_st_writes = 0, g_e4_st_wfail = 0;   // WriteFd calls, and the ones that stopped short
static int e4_rb_claim() {
    bool waited = false;
    for (;;) {
        uint32_t m = __atomic_load_n(&g_e4_rb_busy, __ATOMIC_RELAXED);
        if (m != (1u << E4_RB_SLOTS) - 1u) {
            int i = __builtin_ctz(~m);
            if (__atomic_compare_exchange_n(&g_e4_rb_busy, &m, m | (1u << i), false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                if (waited) __atomic_add_fetch(&g_e4_st_poolwait, 1, __ATOMIC_RELAXED);
                return i;
            }
            continue;
        }
        waited = true;
        __asm__ __volatile__("pause" ::: "memory");
    }
}
static void e4_rb_put(int i) { __atomic_and_fetch(&g_e4_rb_busy, ~(1u << i), __ATOMIC_RELEASE); }

#define E4MC_SLOT     4096u
#define E4MC_STRIPES  1024u
struct E4McEnt {
    uint64_t blk;        // (uint64_t)-1 = empty slot
    uint32_t hnext;      // hash chain: index + 1, 0 = end
    uint8_t  ref;        // clock bit
    uint8_t  dirty;      // a deferred descriptor write is pending: never evicted or dropped
    uint8_t  dmask;      // which 512-byte sectors of the block are dirty
    uint8_t  pad;
};
enum { MC_HIT, MC_MISS, MC_FILL, MC_NOFILL, MC_STORE, MC_EVICT, MC_DROP, MC_FULL, MC_NST };
// per-volume locks. Every Ext4Vol owns one. The legacy volume uses a static instance.
// Code reaches it as MC->name.
struct E4MCache {
    uint8_t* g_mc_data = nullptr;
    E4McEnt* g_mc_ent = nullptr;
    uint32_t* g_mc_head = nullptr;
    uint32_t g_mc_cap = 0;
    uint32_t g_mc_hbits = 0;
    uint32_t g_mc_hand = 0;
    uint32_t g_mc_bs = 0;
    uint32_t g_mc_sgen[E4MC_STRIPES];
    uint64_t g_mc_st[MC_NST];
};
// slice-write scratch: the block image a slice writer patches. guarded by LK->g_e4_meta_lock (rule 4),
// kernel .bss so the block layer can DMA from it. One per volume slot (the meta lock is per volume
// now, so two volumes' slice writers run at once).
#define E4_VOL_SLOTS 8
alignas(4096) static uint8_t g_e4_slice_pool[E4_VOL_SLOTS][E4MC_SLOT];
static uint64_t g_gd_st_defer = 0, g_gd_st_flush = 0, g_gd_st_must = 0;   // descriptor coalescing counters


inline uint32_t Ext4Vol::mc_hash(uint64_t b) {
    return (uint32_t)((b * 0x9E3779B97F4A7C15ull) >> (64 - MC->g_mc_hbits));
}
static inline uint32_t mc_stripe(uint64_t b) { return (uint32_t)(b % E4MC_STRIPES); }
inline uint8_t* Ext4Vol::mc_slot(uint32_t i) { return MC->g_mc_data + (uint64_t)i * E4MC_SLOT; }
int Ext4Vol::mc_find_l(uint64_t b) {
    for (uint32_t i = MC->g_mc_head[mc_hash(b)]; i; i = MC->g_mc_ent[i - 1].hnext)
        if (MC->g_mc_ent[i - 1].blk == b) return (int)(i - 1);
    return -1;
}
void Ext4Vol::mc_unlink_l(uint32_t idx) {
    uint32_t* pp = &MC->g_mc_head[mc_hash(MC->g_mc_ent[idx].blk)];
    while (*pp) {
        if (*pp == idx + 1) { *pp = MC->g_mc_ent[idx].hnext; break; }
        pp = &MC->g_mc_ent[*pp - 1].hnext;
    }
    MC->g_mc_ent[idx].blk = (uint64_t)-1;
    MC->g_mc_ent[idx].hnext = 0;
    MC->g_mc_ent[idx].ref = 0;
    MC->g_mc_ent[idx].dirty = 0;
    MC->g_mc_ent[idx].dmask = 0;
}
// a free slot, or the first unreferenced one the clock hand finds (second chance)
int Ext4Vol::mc_victim_l() {
    for (uint32_t s = 0; s < 2 * MC->g_mc_cap; s++) {
        uint32_t i = MC->g_mc_hand;
        MC->g_mc_hand = (MC->g_mc_hand + 1 == MC->g_mc_cap) ? 0 : MC->g_mc_hand + 1;
        E4McEnt& e = MC->g_mc_ent[i];
        if (e.blk == (uint64_t)-1) return (int)i;
        if (e.dirty) continue;
        if (e.ref) { e.ref = 0; continue; }
        mc_unlink_l(i);
        MC->g_mc_st[MC_EVICT]++;
        return (int)i;
    }
    MC->g_mc_st[MC_FULL]++;
    return -1;
}
int Ext4Vol::mc_insert_l(uint64_t b) {
    int v = mc_victim_l();
    if (v < 0) return -1;
    E4McEnt& e = MC->g_mc_ent[v];
    uint32_t h = mc_hash(b);
    e.blk = b;
    e.hnext = MC->g_mc_head[h];
    e.ref = 1;
    MC->g_mc_head[h] = (uint32_t)v + 1;
    return v;
}
// hit: copy [off, off+len) of block b to dst. miss: *gen_out = the stripe generation to pass to
// mc_fill after the device read (rule 2).
bool Ext4Vol::mc_get(uint64_t b, uint32_t off, uint32_t len, void* dst, uint32_t* gen_out) {
    e4_lock_init();
    SpinLockCpuGuard g(g_ext4_bcache_lock);
    if (!MC->g_mc_bs || off + len > MC->g_mc_bs) return false;
    int i = mc_find_l(b);
    if (i < 0) {
        MC->g_mc_st[MC_MISS]++;
        if (gen_out) *gen_out = MC->g_mc_sgen[mc_stripe(b)];
        return false;
    }
    memcpy(dst, mc_slot((uint32_t)i) + off, len);
    MC->g_mc_ent[i].ref = 1;
    MC->g_mc_st[MC_HIT]++;
    return true;
}
// a reader's insert after its device read: only if no write touched the stripe since the sample.
void Ext4Vol::mc_fill(uint64_t b, const void* img, uint32_t gen) {
    e4_lock_init();
    SpinLockCpuGuard g(g_ext4_bcache_lock);
    if (!MC->g_mc_bs) return;
    if (MC->g_mc_sgen[mc_stripe(b)] != gen) { MC->g_mc_st[MC_NOFILL]++; return; }
    if (mc_find_l(b) >= 0) return;            // another reader filled it with the same bytes
    int i = mc_insert_l(b);
    if (i < 0) return;
    memcpy(mc_slot((uint32_t)i), img, MC->g_mc_bs);
    MC->g_mc_st[MC_FILL]++;
}
// a writer's store of the image its device write just landed (insert when absent).
void Ext4Vol::mc_store(uint64_t b, const void* img) {
    e4_lock_init();
    SpinLockCpuGuard g(g_ext4_bcache_lock);
    if (!MC->g_mc_bs) return;
    MC->g_mc_sgen[mc_stripe(b)]++;
    int i = mc_find_l(b);
    if (i < 0) i = mc_insert_l(b);
    if (i < 0) return;
    memcpy(mc_slot((uint32_t)i), img, MC->g_mc_bs);
    MC->g_mc_ent[i].ref = 1;
    MC->g_mc_st[MC_STORE]++;
}
// forget blocks [first, first+n): a failed write, a block handed out by the allocator, a block a
// non-cache write went over.
void Ext4Vol::mc_drop_range(uint64_t first, uint64_t n) {
    if (!n || !__atomic_load_n(&MC->g_mc_bs, __ATOMIC_RELAXED)) return;
    e4_lock_init();
    SpinLockCpuGuard g(g_ext4_bcache_lock);
    if (!MC->g_mc_bs) return;
    if (n <= 64) {
        for (uint64_t b = first; b < first + n; b++) {
            MC->g_mc_sgen[mc_stripe(b)]++;
            int i = mc_find_l(b);
            if (i >= 0 && !MC->g_mc_ent[i].dirty) { mc_unlink_l((uint32_t)i); MC->g_mc_st[MC_DROP]++; }
        }
        return;
    }
    for (uint32_t s = 0; s < E4MC_STRIPES; s++) MC->g_mc_sgen[s]++;
    for (uint32_t i = 0; i < MC->g_mc_cap; i++) {
        uint64_t b = MC->g_mc_ent[i].blk;
        if (b != (uint64_t)-1 && b >= first && b - first < n && !MC->g_mc_ent[i].dirty) { mc_unlink_l(i); MC->g_mc_st[MC_DROP]++; }
    }
}
void Ext4Vol::mc_drop(uint64_t b) { mc_drop_range(b, 1); }
// a deferred descriptor write: store the patched image and mark its sectors dirty. false = the block
// could not be cached (the caller writes through instead).
bool Ext4Vol::mc_store_dirty(uint64_t b, const void* img, uint8_t mask) {
    e4_lock_init();
    SpinLockCpuGuard g(g_ext4_bcache_lock);
    if (!MC->g_mc_bs) return false;
    MC->g_mc_sgen[mc_stripe(b)]++;
    int i = mc_find_l(b);
    if (i < 0) i = mc_insert_l(b);
    if (i < 0) return false;
    memcpy(mc_slot((uint32_t)i), img, MC->g_mc_bs);
    MC->g_mc_ent[i].ref = 1;
    MC->g_mc_ent[i].dirty = 1;
    MC->g_mc_ent[i].dmask |= mask;
    MC->g_mc_st[MC_STORE]++;
    return true;
}
// the cache is on for this block size (the caller then knows a block is one slot)
inline bool Ext4Vol::mc_on(uint32_t bs) {
    uint32_t c = __atomic_load_n(&MC->g_mc_bs, __ATOMIC_RELAXED);
    return c && c == bs;
}

#define E4DC_SLOT      4096u
#define E4DC_STRIPES   1024u
#define E4DC_READ_MAX  (64u * 1024u)
#define E4DC_STREAM    (256u * 1024u)
#define E4DC_WINS_MAX  (16u * 1024u)
#define E4DC_SCR       8
struct E4DcEnt {
    uint64_t blk;        // (uint64_t)-1 = empty
    uint32_t hnext;      // index + 1, 0 = end
    uint8_t  ref;
    uint8_t  pad[3];
};
enum { DC_HIT, DC_MISS, DC_FILL, DC_NOFILL, DC_WUPD, DC_WINS, DC_EVICT, DC_DROP, DC_BYPASS, DC_NOSCR,
       DC_RAHIT, DC_RAFILL, DC_RAINV, DC_NST };
alignas(4096) static uint8_t g_dc_scr[E4DC_SCR][E4DC_SLOT];   // sub-block miss scratch (DMA target)
static uint32_t  g_dc_scr_busy = 0;
// read-ahead windows (rule 9): a small read of a stream past E4DC_STREAM is served from one of
// these 64 KiB windows, filled by one device read, instead of one device call per small read. The
// windows are NOT the cache: a stream never evicts cached blocks. A window holds device bytes like
// a cache slot: every DevWrite that overlaps it invalidates it (dc lock), and a fill whose blocks'
// stripe generations moved during its device read is not published.
#define E4DC_RA_N    4
#define E4DC_RA_LEN  (64u * 1024u)
#define E4DC_RA_REQ  (32u * 1024u)                              // reads up to this use a window
struct E4DcRa { uint64_t off; uint32_t len; uint32_t stamp; uint32_t busy; const void* own; };   // own: its volume's cache
alignas(4096) static uint8_t g_dc_ra_buf[E4DC_RA_N][E4DC_RA_LEN];
static E4DcRa    g_dc_ra[E4DC_RA_N];                           // dc lock
static uint32_t  g_dc_ra_stamp = 0;                            // dc lock
// per-volume locks. Every Ext4Vol owns one. The legacy volume uses a static instance.
// Code reaches it as DC->name.
struct E4DCache {
    uint8_t* g_dc_data = nullptr;
    E4DcEnt* g_dc_ent = nullptr;
    uint32_t* g_dc_head = nullptr;
    uint32_t g_dc_cap = 0;
    uint32_t g_dc_hbits = 0;
    uint32_t g_dc_hand = 0;
    uint32_t g_dc_bs = 0;
    uint32_t g_dc_sgen[E4DC_STRIPES];
    uint64_t g_dc_st[DC_NST];
    uint64_t g_dc_rnext = 0;
    uint64_t g_dc_rrun = 0;
    uint64_t g_dc_vol_bytes = 0;
};

inline uint32_t Ext4Vol::dc_hash(uint64_t b) {
    return (uint32_t)((b * 0x9E3779B97F4A7C15ull) >> (64 - DC->g_dc_hbits));
}
static inline uint32_t dc_stripe(uint64_t b) { return (uint32_t)(b % E4DC_STRIPES); }
inline uint8_t* Ext4Vol::dc_slot(uint32_t i) { return DC->g_dc_data + (uint64_t)i * E4DC_SLOT; }
inline bool Ext4Vol::dc_on(uint32_t bs) {
    uint32_t c = __atomic_load_n(&DC->g_dc_bs, __ATOMIC_RELAXED);
    return c && c == bs;
}
inline void Ext4Vol::dc_stat(int k) { __atomic_add_fetch(&DC->g_dc_st[k], 1, __ATOMIC_RELAXED); }
int Ext4Vol::dc_find_l(uint64_t b) {
    for (uint32_t i = DC->g_dc_head[dc_hash(b)]; i; i = DC->g_dc_ent[i - 1].hnext)
        if (DC->g_dc_ent[i - 1].blk == b) return (int)(i - 1);
    return -1;
}
void Ext4Vol::dc_unlink_l(uint32_t idx) {
    uint32_t* pp = &DC->g_dc_head[dc_hash(DC->g_dc_ent[idx].blk)];
    while (*pp) {
        if (*pp == idx + 1) { *pp = DC->g_dc_ent[idx].hnext; break; }
        pp = &DC->g_dc_ent[*pp - 1].hnext;
    }
    DC->g_dc_ent[idx].blk = (uint64_t)-1;
    DC->g_dc_ent[idx].hnext = 0;
    DC->g_dc_ent[idx].ref = 0;
}
// windows overlapping blocks [first, last] lose their bytes (a write went over them). dc lock held.
void Ext4Vol::dc_ra_inval_l(uint64_t first, uint64_t last, uint32_t bs) {
    for (int k = 0; k < E4DC_RA_N; k++) {
        E4DcRa& w = g_dc_ra[k];
        if (!w.len || w.own != DC) continue;
        uint64_t wf = w.off / bs, wl = (w.off + w.len - 1) / bs;
        if (wf <= last && first <= wl) { w.len = 0; DC->g_dc_st[DC_RAINV]++; }
    }
}
int Ext4Vol::dc_insert_l(uint64_t b, uint8_t ref) {
    int v = -1;
    for (uint32_t s = 0; s < 2 * DC->g_dc_cap + 1; s++) {
        uint32_t i = DC->g_dc_hand;
        DC->g_dc_hand = (DC->g_dc_hand + 1 == DC->g_dc_cap) ? 0 : DC->g_dc_hand + 1;
        E4DcEnt& e = DC->g_dc_ent[i];
        if (e.blk == (uint64_t)-1) { v = (int)i; break; }
        if (e.ref) { e.ref = 0; continue; }
        dc_unlink_l(i);
        DC->g_dc_st[DC_EVICT]++;
        v = (int)i;
        break;
    }
    if (v < 0) return -1;
    E4DcEnt& e = DC->g_dc_ent[v];
    uint32_t h = dc_hash(b);
    e.blk = b;
    e.hnext = DC->g_dc_head[h];
    e.ref = ref;
    DC->g_dc_head[h] = (uint32_t)v + 1;
    return v;
}
bool Ext4Vol::dc_get(uint64_t b, uint32_t off, uint32_t len, void* dst, uint32_t* gen_out) {
    SpinLockCpuGuard g(g_e4_dcache_lock);
    if (!DC->g_dc_bs || off + len > DC->g_dc_bs) return false;
    int i = dc_find_l(b);
    if (i < 0) {
        DC->g_dc_st[DC_MISS]++;
        if (gen_out) *gen_out = DC->g_dc_sgen[dc_stripe(b)];
        return false;
    }
    memcpy(dst, dc_slot((uint32_t)i) + off, len);
    DC->g_dc_ent[i].ref = 1;
    DC->g_dc_st[DC_HIT]++;
    return true;
}
void Ext4Vol::dc_fill(uint64_t b, const void* img, uint32_t gen) {
    SpinLockCpuGuard g(g_e4_dcache_lock);
    if (!DC->g_dc_bs) return;
    if (DC->g_dc_sgen[dc_stripe(b)] != gen) { DC->g_dc_st[DC_NOFILL]++; return; }
    if (dc_find_l(b) >= 0) return;
    int i = dc_insert_l(b, 1);
    if (i < 0) return;
    memcpy(dc_slot((uint32_t)i), img, DC->g_dc_bs);
    DC->g_dc_st[DC_FILL]++;
}
// forget blocks [first, first+n) (a failed write, an outside writer)
void Ext4Vol::dc_drop_range(uint64_t first, uint64_t n) {
    if (!n || !__atomic_load_n(&DC->g_dc_bs, __ATOMIC_RELAXED)) return;
    SpinLockCpuGuard g(g_e4_dcache_lock);
    if (!DC->g_dc_bs) return;
    dc_ra_inval_l(first, first + n - 1, DC->g_dc_bs);
    if (n <= 64) {
        for (uint64_t b = first; b < first + n; b++) {
            DC->g_dc_sgen[dc_stripe(b)]++;
            int i = dc_find_l(b);
            if (i >= 0) { dc_unlink_l((uint32_t)i); DC->g_dc_st[DC_DROP]++; }
        }
        return;
    }
    for (uint32_t s = 0; s < E4DC_STRIPES; s++) DC->g_dc_sgen[s]++;
    for (uint32_t i = 0; i < DC->g_dc_cap; i++) {
        uint64_t b = DC->g_dc_ent[i].blk;
        if (b != (uint64_t)-1 && b >= first && b - first < n) { dc_unlink_l(i); DC->g_dc_st[DC_DROP]++; }
    }
}
// a device write of [off, off+len) landed: patch every cached block it covers (rule 3), insert the
// whole blocks of a small write cold (rule 6), move every covered stripe (rule 2). one short lock
// section per block; a big write (> 64 blocks) drops instead of patching.
void Ext4Vol::dc_wupdate(uint64_t off, uint32_t len, const void* src, bool insert) {
    const uint32_t bs = __atomic_load_n(&DC->g_dc_bs, __ATOMIC_RELAXED);
    if (!bs || !len) return;
    // kurono.ext4.dcbreak=1: TEST ONLY (the host dcrace phase proves it bites): no write update.
    static int brk = -1;
    if (brk < 0) brk = e4_boot_flag("kurono.ext4.dcbreak=1") ? 1 : 0;
    if (brk) return;
    uint64_t first = off / bs, last = (off + len - 1) / bs;
    if (last - first + 1 > 64) { dc_drop_range(first, last - first + 1); return; }
    const uint8_t* sp = (const uint8_t*)src;
    for (uint64_t b = first; b <= last; b++) {
        uint64_t bstart = b * bs;
        uint64_t lo = off > bstart ? off : bstart;
        uint64_t hi = (off + len) < bstart + bs ? (off + len) : bstart + bs;
        SpinLockCpuGuard g(g_e4_dcache_lock);
        if (DC->g_dc_bs != bs) return;
        if (b == first) dc_ra_inval_l(first, last, bs);
        DC->g_dc_sgen[dc_stripe(b)]++;
        int i = dc_find_l(b);
        if (i >= 0) {
            memcpy(dc_slot((uint32_t)i) + (lo - bstart), sp + (lo - off), (size_t)(hi - lo));
            DC->g_dc_st[DC_WUPD]++;
        } else if (insert && hi - lo == bs) {
            i = dc_insert_l(b, 0);
            if (i >= 0) { memcpy(dc_slot((uint32_t)i), sp + (lo - off), bs); DC->g_dc_st[DC_WINS]++; }
        }
    }
}
// rule 5: may a read of [off, off+len) fill? no for big reads and for a sequential stream past
// E4DC_STREAM (the detector is one racy pair of words: a wrong guess only costs a fill or a hit).
int Ext4Vol::dc_fill_why(uint64_t off, uint32_t len) {
    if (len > E4DC_READ_MAX) { dc_stat(DC_BYPASS); return 1; }
    uint64_t prev = __atomic_exchange_n(&DC->g_dc_rnext, off + len, __ATOMIC_RELAXED);
    uint64_t run;
    if (off == prev) run = __atomic_add_fetch(&DC->g_dc_rrun, len, __ATOMIC_RELAXED);
    else { run = len; __atomic_store_n(&DC->g_dc_rrun, run, __ATOMIC_RELAXED); }
    if (run > E4DC_STREAM) { dc_stat(DC_BYPASS); return 2; }
    return 0;
}
// a small read inside a window: copy it out. dc lock.
bool Ext4Vol::dc_ra_get(uint64_t off, uint32_t len, void* dst) {
    SpinLockCpuGuard g(g_e4_dcache_lock);
    if (!DC->g_dc_bs) return false;
    for (int k = 0; k < E4DC_RA_N; k++) {
        E4DcRa& w = g_dc_ra[k];
        if (w.len && !w.busy && w.own == DC && off >= w.off && off + len <= w.off + w.len) {
            memcpy(dst, g_dc_ra_buf[k] + (off - w.off), len);
            w.stamp = ++g_dc_ra_stamp;
            DC->g_dc_st[DC_RAHIT]++;
            return true;
        }
    }
    return false;
}
static int dc_scr_claim() {
    for (;;) {
        uint32_t m = __atomic_load_n(&g_dc_scr_busy, __ATOMIC_RELAXED);
        if (m == (1u << E4DC_SCR) - 1u) return -1;
        int i = __builtin_ctz(~m);
        if (__atomic_compare_exchange_n(&g_dc_scr_busy, &m, m | (1u << i), false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return i;
    }
}
static void dc_scr_put(int i) { __atomic_and_fetch(&g_dc_scr_busy, ~(1u << i), __ATOMIC_RELEASE); }
// empty + disable (BlockCacheReset); returns the session's counters
uint32_t Ext4Vol::dc_reset(uint64_t* st) {
    SpinLockCpuGuard g(g_e4_dcache_lock);
    __atomic_store_n(&DC->g_dc_bs, 0u, __ATOMIC_RELAXED);
    for (uint32_t s = 0; s < E4DC_STRIPES; s++) DC->g_dc_sgen[s]++;
    if (DC->g_dc_ent) {
        for (uint32_t i = 0; i < DC->g_dc_cap; i++) { DC->g_dc_ent[i].blk = (uint64_t)-1; DC->g_dc_ent[i].hnext = 0; DC->g_dc_ent[i].ref = 0; }
        for (uint32_t h = 0; h < (1u << DC->g_dc_hbits); h++) DC->g_dc_head[h] = 0;
    }
    DC->g_dc_hand = 0;
    for (int k = 0; k < E4DC_RA_N; k++) if (g_dc_ra[k].own == DC) g_dc_ra[k].len = 0;
    for (int k = 0; k < DC_NST; k++) { st[k] = DC->g_dc_st[k]; DC->g_dc_st[k] = 0; }
    return DC->g_dc_cap;
}
// allocate once (1/64 of RAM, 8..64 MiB) and turn on for block size bs
void Ext4Vol::dc_enable(uint32_t bs, uint64_t vol_bytes) {
    static int off = -1;
    if (off < 0) off = e4_boot_flag("kurono.ext4.dcache=0") ? 1 : 0;
    if (off || !bs || bs > E4DC_SLOT) return;
    if (!DC->g_dc_data) {
        uint64_t bytes = PMM::GetTotalMemory() / 64;
        if (bytes < (8ull << 20)) bytes = 8ull << 20;
        if (bytes > (64ull << 20)) bytes = 64ull << 20;
        bytes /= cache_div ? cache_div : 1;   // a secondary volume's share
        // kurono.ext4.dcsmall=1: TEST ONLY, 64 slots, so a host race test keeps evicting, missing,
        // filling and streaming through the read-ahead windows instead of only hitting.
        if (e4_boot_flag("kurono.ext4.dcsmall=1")) bytes = 64ull * E4DC_SLOT;
        uint32_t cap = (uint32_t)(bytes / E4DC_SLOT);
        uint32_t hbits = 1;
        while ((1u << hbits) < cap * 2 && hbits < 24) hbits++;
        void* raw = KernelHeap::Alloc((size_t)cap * E4DC_SLOT + E4DC_SLOT);
        E4DcEnt* ent = (E4DcEnt*)KernelHeap::Alloc(sizeof(E4DcEnt) * cap);
        uint32_t* head = (uint32_t*)KernelHeap::Alloc(sizeof(uint32_t) * (1u << hbits));
        if (!raw || !ent || !head) {
            if (raw) BFree(raw);
            if (ent) BFree(ent);
            if (head) BFree(head);
            SerialLogger::Log("[ext4] dcache: no memory, data cache off\r\n");
            return;
        }
        for (uint32_t i = 0; i < cap; i++) { ent[i].blk = (uint64_t)-1; ent[i].hnext = 0; ent[i].ref = 0; }
        for (uint32_t h = 0; h < (1u << hbits); h++) head[h] = 0;
        SpinLockCpuGuard g(g_e4_dcache_lock);
        DC->g_dc_data = (uint8_t*)(((uintptr_t)raw + E4DC_SLOT - 1) & ~(uintptr_t)(E4DC_SLOT - 1));
        DC->g_dc_ent = ent;
        DC->g_dc_head = head;
        DC->g_dc_hbits = hbits;
        DC->g_dc_cap = cap;
    }
    {
        SpinLockCpuGuard g(g_e4_dcache_lock);
        for (uint32_t s = 0; s < E4DC_STRIPES; s++) DC->g_dc_sgen[s]++;
        __atomic_store_n(&DC->g_dc_rnext, 0ull, __ATOMIC_RELAXED);
        __atomic_store_n(&DC->g_dc_rrun, 0ull, __ATOMIC_RELAXED);
        DC->g_dc_vol_bytes = vol_bytes;
        for (int k = 0; k < E4DC_RA_N; k++) if (g_dc_ra[k].own == DC) { g_dc_ra[k].len = 0; g_dc_ra[k].busy = 0; }
        __atomic_store_n(&DC->g_dc_bs, bs, __ATOMIC_RELAXED);
    }
    SerialLogger::Log("[ext4] dcache: on, ");
    SerialLogger::LogDec((int)DC->g_dc_cap);
    SerialLogger::Log(" x ");
    SerialLogger::LogDec((int)bs);
    SerialLogger::Log(" B data blocks\r\n");
}

static int e4_slen(const char* s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static void e4_scpy(char* d, const char* s, int mx) {
    int i = 0;
    while (s && s[i] && i < mx - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}

static bool e4_seq(const char* a, const char* b) {
    while (*a && *b) { if (*a != *b) return false; a++; b++; }
    return *a == 0 && *b == 0;
}

static bool e4_seqn(const char* a, const char* b, int n) {
    for (int i = 0; i < n; i++) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

// DMA buffer invariant. The block layer turns a buffer address into a PRP with dma_phys(). A KDF
// region is resolved there, but everything else falls through KernelPhysOf(), which returns a
// non-image, non-direct VA unchanged.
static constexpr uint32_t EXT4_DMA_MAX = 512u * 1024u * 1024u;
bool Ext4Vol::user_va_range(const void* buf, uint32_t len) {
    if (!buf || len == 0) return false;
    if (len > EXT4_DMA_MAX) return true;
    uint64_t a = (uint64_t)(uintptr_t)buf;
    uint64_t end = a + (uint64_t)len;
    if (end < a) return true;                        // wrap: refuse
    uint64_t as = KernelVMM::GetCurrentAddressSpace();
    for (uint64_t va = a & ~(uint64_t)(PAGE_SIZE - 1); va < end; va += PAGE_SIZE) {
        uint64_t fl = KernelVMM::QueryPageFlagsInAddressSpace(as, va);
        if (!(fl & PTE_PRESENT)) return true;        // not mapped here: fail closed
        if (fl & PTE_USER) return true;              // user-mapped page
    }
    return false;
}

// true when [buf, buf+len) is one physically contiguous run, so the block layer can take the whole
// range in one call (one DMA descriptor chain) instead of bouncing it. KernelPhysOf is not a
// translator for everything.
static bool e4_dma_linear(const void* buf, uint32_t len) {
    if (!buf) return false;
    if (len < 2) return true;
    const uint64_t page = (uint64_t)(PAGE_SIZE - 1);
    uint64_t va = (uint64_t)(uintptr_t)buf;
    uint64_t end = va + len;
    if (end < va) return false;                      // wrap
    const uint64_t as = KernelVMM::GetCurrentAddressSpace();
    uint64_t prev = 0;
    bool first = true;
    for (uint64_t v = va & ~page; v < end; v += PAGE_SIZE) {
        const uint64_t pa = KernelVMM::QueryMappingInAddressSpace(as, v) & ~page;
        const uint64_t want = KernelPhysOf((const void*)v) & ~page;
        if (!pa) return false;                        // not mapped here: fail closed
        if (pa != want) return false;                 // mapped somewhere else: a bounce is required
        if (!first && pa != prev + PAGE_SIZE) return false;
        prev = pa;
        first = false;
    }
    return true;
}

bool Ext4Vol::DmaSafe(const void* buf, uint32_t len) {
    if (!user_va_range(buf, len)) return true;
    static uint32_t s_logs = 0;
    if (s_logs++ < 8) {
        SerialLogger::Log("[ext4] REFUSED user-VA DMA buffer va=");
        SerialLogger::LogHex64((uint64_t)(uintptr_t)buf);
        SerialLogger::Log(" len=");
        SerialLogger::LogDec((int)len);
        SerialLogger::Log(" (bounce to a kernel buffer)\r\n");
    }
    return false;
}

//  low-level i/o

// raw device access: no overlay, no cache. the DMA check stays at this chokepoint.
int Ext4Vol::DevRead(uint64_t offset, uint32_t len, void* buf) {
    if (!blk_read) return -1;
    if (!DmaSafe(buf, len)) return -1;   // never DMA from a user address, refuse it
    return blk_read(partition_offset + offset, len, buf, blk_ctx);
}

int Ext4Vol::DevWrite(uint64_t offset, uint32_t len, const void* buf, bool dc_insert) {
    if (!blk_write) return -1;
    // J2: a failed journal commit forced the volume read-only. Refuse everything, so no in-place
    // metadata write can race the live log the next mount will replay.
    if (read_only_forced) return -1;
    if (!DmaSafe(buf, len)) return -1;   // never DMA from a user address, refuse it
    // sub-sector write: BlockDev does a read-modify-write of the straddled 512-byte sectors, so
    // two writers of different objects that share a sector must serialize here or one image update
    // is lost (DESIGN-multicore.md §1.1). a whole-sector-aligned write is exclusive to its object
    // (its whole block was reserved for it) and does not take the lock.
    const uint32_t ssz = 512;
    int r;
    if ((offset % ssz) == 0 && (len % ssz) == 0) {
        r = blk_write(partition_offset + offset, len, buf, blk_ctx);
    } else {
        E4MetaGuard mg(this);
        r = blk_write(partition_offset + offset, len, buf, blk_ctx);
    }
    // the data block cache mirrors the device. Every write updates what it covers, and a failed write
    // drops it.
    if (len && dc_on(block_size)) {
        if (r == 0) dc_wupdate(offset, len, buf, dc_insert);
        else dc_drop_range(offset / block_size, (offset + len - 1) / block_size - offset / block_size + 1);
    }
    return r;
}

int Ext4Vol::ReadBytes(uint64_t offset, uint32_t len, void* buf) {
    // a read-modify-write inside the running transaction must see the current task's own staged
    // images, not the old on-disk ones (e.g. ReadInode then write it back; a bitmap read then set
    // another bit). the overlay is checked first and returns whole blocks.
    if (e4jbd_overlay_read(block_size, offset, len, buf)) return 0;
    // a read inside one block is served from the metadata cache when that block is cached (it is
    // then metadata, rule 6): pointer words, inode tails, a dirent block read through any path.
    // a miss does NOT insert: this path also carries file data.
    if (len && mc_on(block_size)) {
        uint64_t b = offset / block_size;
        uint32_t o = (uint32_t)(offset % block_size);
        if (o + len <= block_size && mc_get(b, o, len, buf, nullptr)) return 0;
    }
    // then the data block cache, for file data and every other plain read. A hit is a memcpy. A miss
    // that may fill the cache reads whole blocks.
    if (len && dc_on(block_size)) {
        int r = DataCacheRead(offset, len, buf);
        if (r != 1) return r;
    }
    return DevRead(offset, len, buf);
}

// read-ahead for a small read of a stream. It is served from a window, or one 64 KiB device read fills
// the least recently used free window. It only tries: when all windows are busy it returns 1 and the
// caller reads the device itself. The window is published only if no write moved its blocks' stripes
// meanwhile. Returns 1 when the read is not handled, otherwise the result of the read.
int Ext4Vol::DataReadAhead(uint64_t offset, uint32_t len, void* dst) {
    if (len > E4DC_RA_REQ) return 1;
    if (dc_ra_get(offset, len, dst)) return 0;
    const uint32_t bs = block_size;
    if (!DC->g_dc_vol_bytes) return 1;
    uint64_t ab = offset / bs;
    uint64_t abytes = ab * bs;
    uint64_t wl = E4DC_RA_LEN;
    if (DC->g_dc_vol_bytes && abytes + wl > DC->g_dc_vol_bytes) wl = DC->g_dc_vol_bytes > abytes ? DC->g_dc_vol_bytes - abytes : 0;
    wl -= wl % bs;
    if (offset + len > abytes + wl) return 1;
    uint32_t nb = (uint32_t)(wl / bs);
    uint32_t gens[64];
    if (nb > 64) return 1;
    int k = -1;
    {
        SpinLockCpuGuard g(g_e4_dcache_lock);
        if (!DC->g_dc_bs) return 1;
        uint32_t best = 0xFFFFFFFFu;
        for (int i = 0; i < E4DC_RA_N; i++)
            if (!g_dc_ra[i].busy && g_dc_ra[i].stamp <= best) { best = g_dc_ra[i].stamp; k = i; }
        if (k < 0) return 1;
        g_dc_ra[k].busy = 1;
        g_dc_ra[k].len = 0;
        for (uint32_t i = 0; i < nb; i++) gens[i] = DC->g_dc_sgen[dc_stripe(ab + i)];
    }
    int r = DevRead(abytes, (uint32_t)wl, g_dc_ra_buf[k]);
    SpinLockCpuGuard g(g_e4_dcache_lock);
    if (r != 0) { g_dc_ra[k].busy = 0; return 1; }   // the window failed: the caller reads just its bytes
    {
        memcpy(dst, g_dc_ra_buf[k] + (offset - abytes), len);
        bool ok = DC->g_dc_bs == bs;
        for (uint32_t i = 0; ok && i < nb; i++) if (gens[i] != DC->g_dc_sgen[dc_stripe(ab + i)]) ok = false;
        if (ok) {
            g_dc_ra[k].own = DC;
            g_dc_ra[k].off = abytes;
            g_dc_ra[k].len = (uint32_t)wl;
            g_dc_ra[k].stamp = ++g_dc_ra_stamp;
            DC->g_dc_st[DC_RAFILL]++;
        }
    }
    g_dc_ra[k].busy = 0;
    return r;
}

// the read side of the data block cache. It returns 1 when it does not handle the read,
// so the caller reads the device as before. Otherwise it returns the result of the read.
int Ext4Vol::DataCacheRead(uint64_t offset, uint32_t len, void* buf) {
    const uint32_t bs = block_size;
    uint64_t b0 = offset / bs;
    uint32_t o = (uint32_t)(offset % bs);
    bool one = o + len <= bs;
    bool run = !one && o == 0 && (len % bs) == 0 && len <= E4DC_READ_MAX && len / bs <= 64;
    if (!one && !run) { if (len > E4DC_READ_MAX) dc_stat(DC_BYPASS); return 1; }
    if (user_va_range(buf, len)) return 1;        // DevRead refuses it, exactly as before (rule 7)
    uint8_t* d = (uint8_t*)buf;
    if (one) {
        uint32_t gen = 0;
        if (dc_get(b0, o, len, d, &gen)) return 0;
        int why = dc_fill_why(offset, len);
        if (why == 2) return DataReadAhead(offset, len, d);
        if (why) return 1;
        if (len == bs) {
            int r = DevRead(offset, len, d);
            if (r == 0) dc_fill(b0, d, gen);
            return r;
        }
        int sl = dc_scr_claim();
        if (sl < 0) { dc_stat(DC_NOSCR); return 1; }
        int r = DevRead(b0 * bs, bs, g_dc_scr[sl]);
        if (r == 0) {
            dc_fill(b0, g_dc_scr[sl], gen);
            memcpy(d, g_dc_scr[sl] + o, len);
        }
        dc_scr_put(sl);
        return r;
    }
    uint32_t n = len / bs;
    uint32_t gens[64];
    uint64_t miss = 0;
    for (uint32_t i = 0; i < n; i++)
        if (!dc_get(b0 + i, 0, bs, d + (uint64_t)i * bs, &gens[i])) miss |= 1ull << i;
    if (!miss) return 0;
    int why = dc_fill_why(offset, len);
    if (why == 2 && len <= E4DC_RA_REQ) return DataReadAhead(offset, len, d);
    bool fill = why == 0;
    int r = DevRead(offset, len, d);                 // one call for the whole run, hits included
    if (r == 0 && fill)
        for (uint32_t i = 0; i < n; i++)
            if (miss & (1ull << i)) dc_fill(b0 + i, d + (uint64_t)i * bs, gens[i]);
    return r;
}

// every write that does not go through the metadata cache's own path (file data, the superblock,
// a straddling metadata write, the journal's fallbacks) forgets the cached blocks it covers, so
// the cache never serves bytes older than the device (rule 6).
int Ext4Vol::WriteBytes(uint64_t offset, uint32_t len, const void* buf) {
    int r = DevWrite(offset, len, buf, len <= E4DC_WINS_MAX);
    if (len && mc_on(block_size))
        mc_drop_range(offset / block_size, (offset + len - 1) / block_size - offset / block_size + 1);
    return r;
}

// a metadata slice [offset, offset+len) inside one block, through the cache: a hit is a memcpy,
// a miss reads the WHOLE block once (a reader-pool slot: lock-free readers call this on several
// cpus) and caches it, so the next record of the same inode-table / descriptor block is a hit.
// anything else (cache off, a straddling range) is a plain ReadBytes.
int Ext4Vol::MetaRead(uint64_t offset, uint32_t len, void* buf) {
    const uint32_t bs = block_size;
    if (!len || !mc_on(bs)) { int q = ReadBytes(offset, len, buf); if (q) OpFault(); return q; }
    uint64_t b = offset / bs;
    uint32_t o = (uint32_t)(offset % bs);
    if (o + len > bs) { int q = ReadBytes(offset, len, buf); if (q) OpFault(); return q; }
    // a staged (journal) image is the newest state and is served first, exactly as ReadBytes does
    if (e4jbd_overlay_read(bs, offset, len, buf)) return 0;
    uint32_t gen = 0;
    if (mc_get(b, o, len, buf, &gen)) return 0;
    int slot = e4_rb_claim();
    uint8_t* img = g_e4_rb[slot];
    int r = DevRead(b * bs, bs, img);
    if (r == 0) {
        mc_fill(b, img, gen);
        memcpy(buf, img + o, len);
    }
    e4_rb_put(slot);
    if (r) OpFault();
    return r;
}

// a whole metadata block through the cache (directory blocks, extent nodes, bitmaps). the caller's
// buffer is a kernel block buffer, so a miss reads straight into it and caches a copy.
int Ext4Vol::ReadBlock(uint64_t block_num, void* buf) {
    if (block_num == E4_MAP_ERR) { OpFault(); return -5; }   // the map of this block could not be read
    const uint32_t bs = block_size;
    if (!mc_on(bs)) { int q = ReadBytes(block_num * bs, bs, buf); if (q) OpFault(); return q; }
    if (e4jbd_overlay_read(bs, block_num * bs, bs, buf)) return 0;   // staged image first (journal)
    uint32_t gen = 0;
    if (mc_get(block_num, 0, bs, buf, &gen)) return 0;
    int r = DevRead(block_num * bs, bs, buf);
    if (r == 0) mc_fill(block_num, buf, gen);
    else OpFault();
    return r;
}

int Ext4Vol::WriteBlock(uint64_t block_num, const void* buf) {
    // step d: a metadata block written inside a running transaction is staged, not landed; the
    // commit makes it durable. MetaWriteBytes falls through to the plain (cached) write when no
    // task owns a transaction here. the cache update is MetaWriteBytes'
    return MetaWriteBytes(block_num * block_size, block_size, buf);
}

// empty AND disable the cache (mount start, unmount, after an lwext4 replay wrote the device).
// every stripe generation moves, so a reader still inside a device read cannot insert the
// previous volume's bytes. the slots stay allocated (rule 7). prints the session's counters.
void Ext4Vol::BlockCacheReset() {
    GdFlush();   // pending descriptor writes land before the cache forgets them
    uint64_t st[MC_NST];
    uint32_t cap;
    {
        e4_lock_init();
        SpinLockCpuGuard g(g_ext4_bcache_lock);
        __atomic_store_n(&MC->g_mc_bs, 0u, __ATOMIC_RELAXED);
        for (uint32_t s = 0; s < E4MC_STRIPES; s++) MC->g_mc_sgen[s]++;
        if (MC->g_mc_ent) {
            for (uint32_t i = 0; i < MC->g_mc_cap; i++) { MC->g_mc_ent[i].blk = (uint64_t)-1; MC->g_mc_ent[i].hnext = 0; MC->g_mc_ent[i].ref = 0; MC->g_mc_ent[i].dirty = 0; MC->g_mc_ent[i].dmask = 0; }
            for (uint32_t h = 0; h < (1u << MC->g_mc_hbits); h++) MC->g_mc_head[h] = 0;
        }
        MC->g_mc_hand = 0;
        for (int k = 0; k < MC_NST; k++) { st[k] = MC->g_mc_st[k]; MC->g_mc_st[k] = 0; }
        cap = MC->g_mc_cap;
    }
    {
        uint64_t ds[DC_NST];
        uint32_t dcap = dc_reset(ds);
        if (ds[DC_HIT] || ds[DC_MISS] || ds[DC_WUPD] || ds[DC_WINS]) {
            static const char* dn[DC_NST] = { " hit=", " miss=", " fill=", " nofill=", " wupd=", " wins=",
                                              " evict=", " drop=", " bypass=", " noscr=",
                                              " rahit=", " rafill=", " rainv=" };
            SerialLogger::Log("[ext4] dcache: slots=");
            SerialLogger::LogDec((int)dcap);
            for (int k = 0; k < DC_NST; k++) { SerialLogger::Log(dn[k]); SerialLogger::LogDec((int)ds[k]); }
            SerialLogger::Log("\r\n");
        }
    }
    if (st[MC_HIT] || st[MC_MISS] || st[MC_STORE]) {
        static const char* nm[MC_NST] = { " hit=", " miss=", " fill=", " nofill=", " store=", " evict=", " drop=", " full=" };
        SerialLogger::Log("[ext4] mcache: slots=");
        SerialLogger::LogDec((int)cap);
        for (int k = 0; k < MC_NST; k++) { SerialLogger::Log(nm[k]); SerialLogger::LogDec((int)st[k]); }
        SerialLogger::Log(" gd_defer="); SerialLogger::LogDec((int)g_gd_st_defer);
        SerialLogger::Log(" gd_flush="); SerialLogger::LogDec((int)g_gd_st_flush);
        SerialLogger::Log(" gd_must="); SerialLogger::LogDec((int)g_gd_st_must);
        SerialLogger::Log("\r\n");
        g_gd_st_defer = g_gd_st_flush = g_gd_st_must = 0;
    }
}

// turn the cache on for the mounted volume (called once the mount succeeded, before it is
// published). the slots are allocated on the first call: 1/512 of RAM, 1..16 MiB.
// kurono.ext4.mcache=0 keeps it off (a no-rebuild rollback); the journal and nobcache keep it off.
void Ext4Vol::MetaCacheEnable() {
    static int off = -1;
    if (off < 0) off = e4_boot_flag("kurono.ext4.mcache=0") ? 1 : 0;
    // with the journal on the cache stays on too (rule 8): reads check the staged overlay first,
    // staging drops the block, the checkpoint's write drops it again. kurono.ext4.jcache=0 = the old
    // "journal on: no metadata cache" behaviour.
    static int joff = -1;
    if (joff < 0) joff = e4_boot_flag("kurono.ext4.jcache=0") ? 1 : 0;
    if (e4_nocache() || (joff && JournalOn())) return;
    e4_lock_init();
    dc_enable(block_size, (((sb.s_feature_incompat & 0x80) ? ((uint64_t)sb.s_blocks_count_hi << 32) : 0)
                           | sb.s_blocks_count_lo) * block_size);   // the data block cache, off with kurono.ext4.dcache=0
    if (off || !block_size || block_size > E4MC_SLOT) return;
    if (!MC->g_mc_data) {
        uint64_t bytes = PMM::GetTotalMemory() / 512;
        if (bytes < (1ull << 20)) bytes = 1ull << 20;
        if (bytes > (16ull << 20)) bytes = 16ull << 20;
        bytes /= cache_div ? cache_div : 1;   // a secondary volume's share
        uint32_t cap = (uint32_t)(bytes / E4MC_SLOT);
        uint32_t hbits = 1;
        while ((1u << hbits) < cap * 2 && hbits < 24) hbits++;
        void* raw = KernelHeap::Alloc((size_t)cap * E4MC_SLOT + E4MC_SLOT);
        E4McEnt* ent = (E4McEnt*)KernelHeap::Alloc(sizeof(E4McEnt) * cap);
        uint32_t* head = (uint32_t*)KernelHeap::Alloc(sizeof(uint32_t) * (1u << hbits));
        if (!raw || !ent || !head) {
            if (raw) BFree(raw);
            if (ent) BFree(ent);
            if (head) BFree(head);
            SerialLogger::Log("[ext4] mcache: no memory, metadata cache off\r\n");
            return;
        }
        for (uint32_t i = 0; i < cap; i++) { ent[i].blk = (uint64_t)-1; ent[i].hnext = 0; ent[i].ref = 0; ent[i].dirty = 0; ent[i].dmask = 0; }
        for (uint32_t h = 0; h < (1u << hbits); h++) head[h] = 0;
        e4_lock_init();
        SpinLockCpuGuard g(g_ext4_bcache_lock);
        MC->g_mc_data = (uint8_t*)(((uintptr_t)raw + E4MC_SLOT - 1) & ~(uintptr_t)(E4MC_SLOT - 1));
        MC->g_mc_ent = ent;
        MC->g_mc_head = head;
        MC->g_mc_hbits = hbits;
        MC->g_mc_cap = cap;
    }
    {
        e4_lock_init();
        SpinLockCpuGuard g(g_ext4_bcache_lock);
        for (uint32_t s = 0; s < E4MC_STRIPES; s++) MC->g_mc_sgen[s]++;
        __atomic_store_n(&MC->g_mc_bs, block_size, __ATOMIC_RELAXED);
    }
    SerialLogger::Log("[ext4] mcache: on, ");
    SerialLogger::LogDec((int)MC->g_mc_cap);
    SerialLogger::Log(" x ");
    SerialLogger::LogDec((int)block_size);
    SerialLogger::Log(" B metadata blocks\r\n");
}

// an inode record was written: the metadata write path already updated the cached block. kept as
// a no-op for its callers.
void Ext4Vol::InodeCacheWritten(uint32_t ino) { (void)ino; }

// shared inode cache. Do not give each fd its own Ext4Inode copy. WriteInodeData writes the whole
// inode back, so two fds opened before either write each wrote a stale copy over the other. That gave
// a double allocation of one logical block, one physical block leaked, and a size regression. One
// shared entry per inode number makes all of its fds change the same object.

// SetMeta / Truncate / FtruncateFd (datafs, sup #52/#55): chmod, chown, utimensat, truncate,
// ftruncate for the mount layer, backup restore and the KFS -> ext4 migration.

// a list of block runs, kept until they may be freed (truncate's "inode first, then free" order,
// or the last reference of an inode that readers still had pinned). heap chunks.
struct E4RunList {
    uint64_t   start[60];
    uint32_t   cnt[60];
    uint32_t   n;
    E4RunList* next;
};
static bool e4_runs_add(Ext4Vol* v, E4RunList** head, uint64_t start, uint32_t cnt) {
    if (!cnt) return true;
    E4RunList* l = *head;
    if (l && l->n && l->start[l->n - 1] + l->cnt[l->n - 1] == start && l->cnt[l->n - 1] + cnt > l->cnt[l->n - 1]) {
        l->cnt[l->n - 1] += cnt;   // contiguous with the last run
        return true;
    }
    if (!l || l->n == 60) {
        E4RunList* nl = (E4RunList*)v->BAlloc(sizeof(E4RunList));
        if (!nl) return false;
        nl->n = 0;
        nl->next = l;
        *head = nl;
        l = nl;
    }
    l->start[l->n] = start;
    l->cnt[l->n] = cnt;
    l->n++;
    return true;
}
static uint64_t e4_runs_blocks(const E4RunList* l) {
    uint64_t t = 0;
    for (; l; l = l->next)
        for (uint32_t i = 0; i < l->n; i++) t += l->cnt[i];
    return t;
}
static void e4_runs_drop(E4RunList* l) {
    while (l) { E4RunList* nx = l->next; BFree(l); l = nx; }
}

// i_osd2 (linux2 layout): l_i_blocks_high at 0, l_i_file_acl_high at 2, l_i_uid_high at 4,
// l_i_gid_high at 6
static uint16_t e4_osd2_get(const Ext4Inode* in, int off) {
    return (uint16_t)(in->i_osd2[off] | ((uint16_t)in->i_osd2[off + 1] << 8));
}
static void e4_osd2_set(Ext4Inode* in, int off, uint16_t v) {
    in->i_osd2[off] = (uint8_t)v;
    in->i_osd2[off + 1] = (uint8_t)(v >> 8);
}

static uint32_t e4_ic_hash(uint32_t ino) { return ino * 2654435761u; }
Ext4InodeEnt* Ext4Vol::ic_find(uint32_t ino) {
    if (!ic_head) return nullptr;
    for (int32_t i = ic_head[e4_ic_hash(ino) & ic_hmask]; i >= 0; i = inode_cache[i].hnext)
        if (inode_cache[i].used && inode_cache[i].ino == ino) return &inode_cache[i];
    return nullptr;
}
// #25 quarantine: see the header.
bool Ext4Vol::e4_quar_contains(uint64_t b) {
    if (!__atomic_load_n(&SS->g_e4_quar_cnt, __ATOMIC_ACQUIRE)) return false;
    e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
    auto in = [b](const E4RunList* l) {
        for (; l; l = l->next)
            for (uint32_t i = 0; i < l->n; i++)
                if (b >= l->start[i] && b < l->start[i] + l->cnt[i]) return true;
        return false;
    };
    if (SS->g_e4_quar_n == SS->g_e4_quar_cnt) {
        for (uint32_t k = 0; k < SS->g_e4_quar_n; k++)
            if (in(inode_cache[SS->g_e4_quar_ix[k]].defer)) return true;
        return false;
    }
    for (uint32_t i = 0; i < ic_cap; i++)
        if (inode_cache[i].defer && in(inode_cache[i].defer)) return true;
    return false;
}

void Ext4Vol::IcUnlink(Ext4InodeEnt* e) {
    int32_t idx = (int32_t)(e - inode_cache);
    int32_t* pp = &ic_head[e4_ic_hash(e->ino) & ic_hmask];
    while (*pp >= 0 && *pp != idx) pp = &inode_cache[*pp].hnext;
    if (*pp == idx) *pp = e->hnext;
}
void Ext4Vol::IcReset() {
    ic_free = -1;
    for (int32_t i = (int32_t)ic_cap - 1; i >= 0; i--) {
        if (inode_cache[i].defer) { e4_runs_drop(inode_cache[i].defer); inode_cache[i].defer = nullptr; }
        if (i == 0) { SS->g_e4_quar_n = 0; __atomic_store_n(&SS->g_e4_quar_cnt, 0u, __ATOMIC_RELEASE); SS->g_e4_olist_n = 0; }
        inode_cache[i].used = false;
        inode_cache[i].refs = 0;
        inode_cache[i].orphan = false;
        inode_cache[i].hnext = ic_free;
        ic_free = i;
    }
    for (uint32_t b = 0; b <= ic_hmask && ic_head; b++) ic_head[b] = -1;
}
int Ext4Vol::IcAlloc() {
    if (inode_cache) return 0;
    uint32_t cap = ic_want ? ic_want : EXT4_MAX_OPEN_FILES + EXT4_ICACHE_MAX;   // every slot + transients
    if (cap > EXT4_ICACHE_LIMIT) cap = EXT4_ICACHE_LIMIT;
    uint32_t nb = 64;
    while (nb < cap) nb <<= 1;
    Ext4InodeEnt* t = (Ext4InodeEnt*)KernelHeap::Alloc(sizeof(Ext4InodeEnt) * cap);
    int32_t* hd = (int32_t*)KernelHeap::Alloc(sizeof(int32_t) * nb);
    if (!t || !hd) {
        if (t) BFree(t);
        if (hd) BFree(hd);
        return -12;
    }
    memset(t, 0, sizeof(Ext4InodeEnt) * cap);
    e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
    ic_head = hd;
    ic_hmask = nb - 1;
    inode_cache = t;
    ic_cap = cap;
    IcReset();
    return 0;
}

// return the shared entry for ino with a fresh reference. a miss reads the
// inode from disk (device I/O) BEFORE taking any lock - the cache lock is a
// leaf and must not be held across I/O.
Ext4InodeEnt* Ext4Vol::ic_acquire(uint32_t ino) {
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        Ext4InodeEnt* hit = ic_find(ino);
        if (hit) { __atomic_add_fetch(&hit->refs, 1u, __ATOMIC_SEQ_CST); return hit; }
    }
    Ext4Inode disk;
    if (ReadInode(ino, &disk) != 0) return nullptr;
    // an inode with link count 0 has no name left. a path lookup can acquire it after a concurrent
    // unlink already freed its blocks and bit, so refuse it. the cached path differs: an unlinked
    // inode held by an fd is an orphan and stays acquirable until last release.
    if (disk.i_links_count == 0) return nullptr;
    e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
    Ext4InodeEnt* hit = ic_find(ino);        // another fd loaded it meanwhile
    if (hit) { __atomic_add_fetch(&hit->refs, 1u, __ATOMIC_SEQ_CST); return hit; }
    if (ic_free >= 0) {
        Ext4InodeEnt* e = &inode_cache[ic_free];
        ic_free = e->hnext;
        e->used = true;
        e->ino = ino;
        e->gen = 1;
        e->refs = 1;
        e->orphan = false;
        e->defer = nullptr;
        e->inode = disk;
        uint32_t b = e4_ic_hash(ino) & ic_hmask;
        e->hnext = ic_head[b];
        ic_head[b] = (int32_t)(e - inode_cache);
        return e;
    }
    return nullptr;   // table full: only >= ic_cap open inodes
}

// drop a reference; the last one frees the slot, and an unlinked (orphan) ino
// is freed only now. FreeInode does device I/O, so it runs after the lock.
void Ext4Vol::ic_release(Ext4InodeEnt* e) {
    if (!e) return;
    bool free_ino = false;
    uint32_t ino = 0;
    Ext4Inode dead;   // the dead inode image, kept for its block map
    E4RunList* dl = nullptr;   // blocks a truncate cut while this was shared
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        if (e->refs == 0) return;
        if (--e->refs == 0) {
            if (e->orphan) { free_ino = true; ino = e->ino; dead = e->inode; }
            dl = e->defer;
            e->defer = nullptr;
            if (dl) {   // its quarantine ends (the blocks were freed on disk by the truncate)
                int32_t me = (int32_t)(e - inode_cache);
                for (uint32_t k = 0; k < SS->g_e4_quar_n; k++)
                    if (SS->g_e4_quar_ix[k] == me) { SS->g_e4_quar_ix[k] = SS->g_e4_quar_ix[--SS->g_e4_quar_n]; break; }
                __atomic_sub_fetch(&SS->g_e4_quar_cnt, 1u, __ATOMIC_RELEASE);
            }
            IcUnlink(e);
            e->used = false;
            e->orphan = false;
            e->hnext = ic_free;
            ic_free = (int32_t)(e - inode_cache);
        }
    }
    if (dl) e4_runs_drop(dl);   // nobody reads through the old map any more: reusable now
    if (free_ino) {
        {
            // one transaction: the blocks, the inode and its place on the orphan list
            E4JbdTxGuard jtx(this);
            ReapInode(ino, &dead);
        }
        // Per-file diagnostic. It is ~50 serial chars per unlink, and the UART inb/outb in QEMU
        // costs ~1 ms per line, so a bulk unlink (512 files) spent most of its wall time printing
        // this line instead of freeing. Off by default; kurono.ext4.freelog=1 re-enables it.
        static int freelog = -1;
        if (freelog < 0) freelog = e4_boot_flag("kurono.ext4.freelog=1") ? 1 : 0;
        if (freelog) {
            SerialLogger::Log("[ext4] deferred free ino=");
            SerialLogger::LogDec((int)ino);
            SerialLogger::Log(" (last fd closed)\r\n");
        }
    }
}

// persist an inode image. the disk inode is larger than Ext4Inode, so keep the tail and checksum
// the whole record: read the disk copy, overlay the struct bytes, then checksum.
int Ext4Vol::inode_write_back(uint32_t ino, const Ext4Inode* in) {
    // an inode image write is keyed by ino, so it takes that inode's lock, not the global token. The
    // caller usually holds it already (WriteInodeData, TruncateFd, DropLink and so on), which makes
    // this a no-op re-entry. A namespace operation holds the parent's directory lock and calls in here
    // for a fresh inode. Directory before inode is the legal order.
    E4InoGuard ig(this, ino);
    return inode_write_raw(ino, in);
}
int Ext4Vol::inode_write_raw(uint32_t ino, const Ext4Inode* in) {
    uint64_t blk;
    uint32_t off;
    if (GetInodeBlock(ino, &blk, &off) != 0) return -5;
    const uint32_t isz = inode_size;
    uint8_t img[256];
    if (isz > sizeof(img)) return -5;                       // 256 is the largest ext4 inode
    if (FreshTake(ino)) memset(img, 0, isz);             // a new inode: no tail to keep
    else if (MetaRead(blk * block_size + off, isz, img) != 0) return -5;   // the tail, from the cache
    uint32_t copy = sizeof(Ext4Inode) < isz ? (uint32_t)sizeof(Ext4Inode) : isz;
    memcpy(img, in, copy);
    OrphanLink(ino, img);
    Ext4Inode full;
    memset(&full, 0, sizeof(full));
    memcpy(&full, img, copy);
    InodeCsumSetBytes(img, isz, ino, full.i_generation);
    return MetaWriteBytes(blk * block_size + off, isz, img);   // updates the cached block
}
int Ext4Vol::FreeUnusedInode(uint32_t ino) {
    Ext4Inode z;
    memset(&z, 0, sizeof(z));
    z.i_dtime = DTime();
    int r = inode_write_back(ino, &z);
    if (r != 0) return r;
    FreeInode(ino);
    return 0;
}

// a deletion time. e2fsck takes one below the inode count for an orphan link, so a machine whose
// clock starts in 1970 must not write it.
uint32_t Ext4Vol::DTime() const {
    uint32_t t = e4_now_secs();
    return t > sb.s_inodes_count ? t : sb.s_inodes_count + 1;
}
// the orphan list (the transaction owner only). an unlinked inode that is still open would leak its
// blocks if the power went: ext4 lists such inodes on disk and the next mount frees them.
void Ext4Vol::OrphanAdd(uint32_t ino) {
    if (SS->g_e4_olist_n == SS->g_e4_olist_cap) {
        uint32_t nc = SS->g_e4_olist_cap ? SS->g_e4_olist_cap * 2 : 256;
        uint32_t* nl = (uint32_t*)KernelHeap::Alloc(nc * sizeof(uint32_t));
        if (!nl) { SerialLogger::Log("[ext4] orphan list: no memory, the inode is not listed\r\n"); return; }
        if (SS->g_e4_olist_n) memcpy(nl, SS->g_e4_olist, SS->g_e4_olist_n * sizeof(uint32_t));
        if (SS->g_e4_olist) BFree(SS->g_e4_olist);
        SS->g_e4_olist = nl;
        SS->g_e4_olist_cap = nc;
    }
    SS->g_e4_olist[SS->g_e4_olist_n++] = ino;
    E4SwGuard sg(this);
    sb.s_last_orphan = ino;
    __atomic_store_n(&SS->g_e4_sb_dirty, 1u, __ATOMIC_RELAXED);
}
// on the list i_dtime is the link to the next inode, whatever the caller's image says
void Ext4Vol::OrphanLink(uint32_t ino, uint8_t* img) {
    for (uint32_t i = 0; i < SS->g_e4_olist_n; i++)
        if (SS->g_e4_olist[i] == ino) {
            uint32_t nx = i ? SS->g_e4_olist[i - 1] : 0;
            memcpy(img + 0x14, &nx, 4);
            return;
        }
}
bool Ext4Vol::OrphanDel(uint32_t ino) {
    uint32_t i = SS->g_e4_olist_n;
    while (i && SS->g_e4_olist[i - 1] != ino) i--;
    if (!i) return false;
    i--;
    for (uint32_t k = i + 1; k < SS->g_e4_olist_n; k++) SS->g_e4_olist[k - 1] = SS->g_e4_olist[k];
    SS->g_e4_olist_n--;
    if (i == SS->g_e4_olist_n) {   // it was the newest: the superblock points past it
        E4SwGuard sg(this);
        sb.s_last_orphan = i ? SS->g_e4_olist[i - 1] : 0;
        __atomic_store_n(&SS->g_e4_sb_dirty, 1u, __ATOMIC_RELAXED);
    } else {                       // the next newer one pointed to it: write that link again
        Ext4Inode p;
        if (ReadInode(SS->g_e4_olist[i], &p) == 0) inode_write_raw(SS->g_e4_olist[i], &p);
    }
    return true;
}
// free what the last session left on the orphan list: at a read-write mount, after the replay. an
// inode that still has a name was being truncated by linux: cut it to its size. each inode is one
// transaction with its step off the list, so a cut in here is just a shorter list.
void Ext4Vol::OrphanCleanup() {
    uint32_t ino = sb.s_last_orphan, n = 0, freed = 0, cut = 0;
    if (!ino) return;
    const uint32_t first = sb.s_rev_level >= 1 && sb.s_first_ino ? sb.s_first_ino : 11;
    SS->g_e4_olist_n = 0;
    bool ok = true;
    while (ino) {
        Ext4Inode in;
        ok = ino >= first && ino <= sb.s_inodes_count && n < sb.s_inodes_count && ReadInode(ino, &in) == 0 && in.i_mode != 0;
        for (uint32_t i = 0; ok && i < SS->g_e4_olist_n; i++) if (SS->g_e4_olist[i] == ino) ok = false;   // a loop
        if (!ok) break;
        OrphanAdd(ino);
        if (SS->g_e4_olist_n != ++n) { ok = false; break; }   // no memory
        ino = in.i_dtime;
    }
    if (!ok) SerialLogger::Log("[ext4] orphan list: a bad link, the rest is left to fsck\r\n");
    for (uint32_t i = 0; i < n / 2; i++) {                    // the list is kept oldest first
        uint32_t t = SS->g_e4_olist[i];
        SS->g_e4_olist[i] = SS->g_e4_olist[n - 1 - i];
        SS->g_e4_olist[n - 1 - i] = t;
    }
    while (SS->g_e4_olist_n && !IsReadOnly()) {
        E4JbdTxGuard jtx(this);
        ino = SS->g_e4_olist[SS->g_e4_olist_n - 1];
        Ext4Inode in;
        if (ReadInode(ino, &in) != 0) break;
        if (in.i_links_count == 0) {
            ReapInode(ino, &in);
            freed++;
            continue;
        }
        Ext4InodeEnt* ent = ic_acquire(ino);
        if (ent) {
            E4InoGuard ig(this, ino);
            if ((in.i_mode & EXT4_S_IFMT) == EXT4_S_IFREG)
                TruncateEnt(ent, ino, in.i_size_lo | ((uint64_t)in.i_size_high << 32));
        }
        OrphanDel(ino);
        if (ReadInode(ino, &in) == 0) { in.i_dtime = 0; inode_write_raw(ino, &in); if (ent) e4_publish(ent, &in); }
        if (ent) ic_release(ent);
        cut++;
    }
    SerialLogger::Log("[ext4] orphans of the last session: freed ");
    SerialLogger::LogDec((int)freed);
    SerialLogger::Log(" deleted, trimmed ");
    SerialLogger::LogDec((int)cut);
    SerialLogger::Log("\r\n");
}

// caller-buffer reads/writes go through g_e4_bounce in <= block chunks, so the
// block layer only ever sees kernel, physically contiguous memory.
int Ext4Vol::rd_bounced(Ext4Inode* inode, uint64_t offset, uint32_t len, void* dst) {
    // path readers (exec, ReadWholeFile, ReadLink) run under kls while writers hold only the token, so
    // the shared g_e4_bounce cannot belong to them alone. The read goes through a pool slot. A kernel,
    // physically contiguous destination takes the whole range in one call: one block layer read per
    // extent run, with no bounce copy per 64 KiB.
    if (DmaSafe(dst, len) && e4_dma_linear(dst, len)) return ReadInodeData(inode, offset, len, dst);
    uint8_t* d = (uint8_t*)dst;
    uint32_t done = 0;
    int slot = e4_rb_claim();
    uint8_t* bb = g_e4_rb[slot];
    // the bounce buffer is the maximum block size, so take all of it: one
    // ReadInodeData per 64 KiB instead of one per block.
    uint32_t chunk = EXT4_BLOCK_SIZE_MAX;
    while (done < len) {
        uint32_t n = len - done;
        if (n > chunk) n = chunk;
        int r = ReadInodeData(inode, offset + done, n, bb);
        if (r <= 0) { e4_rb_put(slot); return done ? (int)done : r; }
        memcpy(d + done, bb, (size_t)r);
        done += (uint32_t)r;
        if ((uint32_t)r < n) break;
    }
    e4_rb_put(slot);
    return (int)done;
}

int Ext4Vol::wr_bounced(Ext4Inode* inode, uint32_t ino, uint64_t offset, uint32_t len, const void* src, int* err) {
    if (err) *err = 0;
    if (!len) return 0;
    // datapath: a kernel, physically contiguous source (every caller hands us one; the syscall and
    // path layers bounce a user VA before this) goes straight down in ONE WriteInodeData. The run
    // fast path in WriteInodeData then allocates the whole run, streams it with one block-layer call
    // and links it with one extent insert for the CALL, instead of once per 64 KiB bounce chunk.
    // The abort/ordering contract is WriteInodeData's and unchanged: bytes land before the extent
    // that reaches them, a failure frees what was never linked. (datapath)
    if (DmaSafe(src, len) && e4_dma_linear(src, len)) {
        int e = 0;
        int r = WriteInodeData(inode, ino, offset, len, src, &e);
        if (err) *err = e;
        return r;
    }
    const uint8_t* s = (const uint8_t*)src;
    uint32_t done = 0;
    // several writers run at once under per-inode locks, so each call claims its own bounce
    // slot instead of sharing one global buffer. The slot is held for the whole call, since a
    // writer never yields. That is what the block layer's kernel buffer requirement needs.
    int slot = e4_wb_claim();
    uint8_t* wb = g_e4_wr_slots[slot].buf;
    // fragmented fallback: 64 KiB per call (see the direct path above for why that is a fallback)
    uint32_t chunk = EXT4_BLOCK_SIZE_MAX;
    while (done < len) {
        uint32_t n = len - done;
        if (n > chunk) n = chunk;
        memcpy(wb, s + done, n);
        int r = WriteInodeData(inode, ino, offset + done, n, wb, err);
        if (r <= 0) { e4_wb_put(slot); return done ? (int)done : r; }
        done += (uint32_t)r;
        if ((uint32_t)r < n) break;
    }
    e4_wb_put(slot);
    return (int)done;
}

// linux refuses the mount when an INCOMPAT bit is unknown, since the layout may not be readable. An
// unknown RO_COMPAT bit mounts read-only, because a writer that does not maintain it would corrupt
// checksums or flags. COMPAT features can be ignored for reading, but a writer still has to keep the
// structures they imply consistent.
static constexpr uint32_t E4_FINCOMP_OK =
    0x0002u /*filetype*/ | 0x0004u /*recover*/ | 0x0040u /*extents*/ |
    0x0080u /*64bit*/    | 0x0200u /*flex_bg*/ | 0x2000u /*csum_seed*/;
static constexpr uint32_t E4_FRO_OK =
    0x0001u /*sparse_super*/ | 0x0002u /*large_file*/ | 0x0008u /*huge_file*/ |
    0x0020u /*dir_nlink*/    | 0x0040u /*extra_isize*/ | 0x0400u /*metadata_csum*/;
static constexpr uint32_t E4_FRO_ORPHAN_PRESENT = 0x10000u;

namespace {
// kind: 0 compat, 1 incompat, 2 ro_compat. action: 0 write ok, 1 read-only, 2 refuse.
struct E4FeatureName { int kind; uint32_t bit; const char* name; int action; };
const E4FeatureName kE4FeatureNames[] = {
    {0, 0x0004u, "has_journal", 0},   {0, 0x0008u, "ext_attr", 0},
    {0, 0x0010u, "resize_inode", 0},  {0, 0x0020u, "dir_index", 0},
    {0, 0x0200u, "sparse_super2", 0}, {0, 0x1000u, "orphan_file", 0},
    {1, 0x0002u, "filetype", 0},      {1, 0x0004u, "recover", 0},
    {1, 0x0008u, "journal_dev", 2},   {1, 0x0010u, "meta_bg", 2},
    {1, 0x0040u, "extents", 0},       {1, 0x0080u, "64bit", 0},
    {1, 0x0100u, "mmp", 2},           {1, 0x0200u, "flex_bg", 0},
    {1, 0x0400u, "ea_inode", 2},      {1, 0x1000u, "dirdata", 2},
    {1, 0x2000u, "csum_seed", 0},     {1, 0x4000u, "large_dir", 2},
    {1, 0x8000u, "inline_data", 2},   {1, 0x10000u, "encrypt", 2},
    {1, 0x20000u, "casefold", 2},
    {2, 0x0001u, "sparse_super", 0},  {2, 0x0002u, "large_file", 0},
    {2, 0x0004u, "btree_dir", 1},     {2, 0x0008u, "huge_file", 0},
    {2, 0x0010u, "gdt_csum", 1},      {2, 0x0020u, "dir_nlink", 0},
    {2, 0x0040u, "extra_isize", 0},   {2, 0x0100u, "quota", 1},
    {2, 0x0200u, "bigalloc", 1},      {2, 0x0400u, "metadata_csum", 0},
    {2, 0x0800u, "replica", 1},       {2, 0x1000u, "read_only", 1},
    {2, 0x2000u, "project", 1},       {2, 0x8000u, "verity", 1},
    {2, 0x10000u, "orphan_present", 1},
};
inline const char* e4_feat_action(int a) {
    return a == 2 ? "refuse" : (a == 1 ? "read-only" : "ok (write)");
}
}  // namespace

//  mount / unmount

// identity of the legacy (facade) volume, slot 0 of the pool's identity table. A legacy
// mount of a volume a pool mount holds is refused (-16) exactly like the reverse; the identity of
// a legacy mount is (read callback, ctx, partition offset) - it has no dev_id.
static int  e4_ident_legacy_claim(Ext4BlockRead rd, void* ctx, uint64_t off);
static void e4_ident_legacy_release();

int Ext4Vol::Mount(Ext4BlockRead read_fn, Ext4BlockWrite write_fn,
                void* dev_ctx, uint64_t part_offset,
                Ext4BlockFlush flush_fn, void* flush_ctx) {
    if (vslot != 0) return MountImpl(read_fn, write_fn, dev_ctx, part_offset, false, flush_fn, flush_ctx);
    int c = e4_ident_legacy_claim(read_fn, dev_ctx, part_offset);
    if (c) return c;
    int r = MountImpl(read_fn, write_fn, dev_ctx, part_offset, false, flush_fn, flush_ctx);
    if (r != 0) e4_ident_legacy_release();   // MountImpl failed: nothing is mounted here
    return r;
}

// explicit read-only mount: hand the mount body no write callback at all, and tell it to refuse
// rather than silently downgrade.
int Ext4Vol::MountRo(Ext4BlockRead read_fn, void* dev_ctx, uint64_t part_offset) {
    if (vslot != 0) return MountImpl(read_fn, nullptr, dev_ctx, part_offset, true);
    int c = e4_ident_legacy_claim(read_fn, dev_ctx, part_offset);
    if (c) return c;
    int r = MountImpl(read_fn, nullptr, dev_ctx, part_offset, true);
    if (r != 0) e4_ident_legacy_release();
    return r;
}

// R1: a journal abort (read_only_forced) is read-only too, not only a mount without a write path
bool Ext4Vol::IsReadOnly() { return !blk_write || read_only_forced; }

int Ext4Vol::MountImpl(Ext4BlockRead read_fn, Ext4BlockWrite write_fn,
                    void* dev_ctx, uint64_t part_offset, bool explicit_ro,
                    Ext4BlockFlush flush_fn, void* flush_ctx) {
    Ext4WriterGuard wg(this);   // no writer runs across a remount
    if (mounted) { remounting = true; Unmount(); remounting = false; }   // keeps the identity claim
    read_only_forced = false;   // R3: a previous session's abort never carries over
    // the shared inode cache: allocated once, at the first mount of this volume
    if (!inode_cache) {
        if (!ic_want) {
            int n = e4_boot_int("kurono.ext4.icache", 0);
            if (n > 0) ic_want = (uint32_t)n;
        }
        if (IcAlloc() != 0) {
            SerialLogger::Log("[ext4] Mount: no memory for the inode cache\r\n");
            return -12;
        }
    }

    blk_read = read_fn;
    // an explicit read-only mount has no write path for the WHOLE session, so even the paths
    // below that only write "for safety" (the in-use marker, a journal replay) cannot run.
    blk_write = explicit_ro ? nullptr : write_fn;
    blk_ctx = dev_ctx;
    // J3: the volume's own barrier (null = none, logged once by DevFlush).
    blk_flush = explicit_ro ? nullptr : flush_fn;
    blk_flush_ctx = flush_ctx;
    partition_offset = part_offset;
    BlockCacheReset();

    // read superblock at offset 1024
    if (ReadBytes(1024, sizeof(Ext4Superblock), &sb) != 0) {
        SerialLogger::Log("[ext4] Failed to read superblock\r\n");
        return -1;
    }

    if (sb.s_magic != EXT4_SUPER_MAGIC) {
        SerialLogger::Log("[ext4] Bad magic: 0x");
        SerialLogger::LogHex(sb.s_magic);
        SerialLogger::Log("\r\n");
        return -2;
    }

    // a writable mount needs a filesystem that can be safely written. s_state bit 0 (VALID_FS) clear
    // means it was not cleanly unmounted, and s_feature_incompat bit 2 (NEEDS_RECOVERY) means the
    // journal still has entries to replay. Either one makes a write unsafe.
    constexpr uint16_t EXT4_VALID_FS          = 0x0001;
    constexpr uint32_t EXT4_FEATURE_INCOMPAT_RECOVER = 0x0004;
    bool unclean = !(sb.s_state & EXT4_VALID_FS) ||
                   (sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_RECOVER);

    // s_log_block_size is attacker-controlled; a large value overflows the
    // 1024<<n shift (and the result would size the read buffers absurdly). cap
    // it so block_size lands in [MIN,MAX].
    if (sb.s_log_block_size > 16) {
        SerialLogger::Log("[ext4] Bad s_log_block_size\r\n");
        return -3;
    }
    block_size = EXT4_BLOCK_SIZE_MIN << sb.s_log_block_size;
    if (block_size < EXT4_BLOCK_SIZE_MIN || block_size > EXT4_BLOCK_SIZE_MAX) {
        SerialLogger::Log("[ext4] Block size too large\r\n");
        return -3;
    }

    // reject a superblock with zero blocks or inodes per group, since they are divisors in group and
    // inode math. inodes per group must also fit one block's inode bitmap.
    if (sb.s_blocks_per_group == 0 || sb.s_inodes_per_group == 0 ||
        sb.s_inodes_per_group > block_size * 8) {
        SerialLogger::Log("[ext4] Bad per-group counts (blocks/group or "
                          "inodes/group); refusing mount\r\n");
        return -4;
    }

    inodes_per_group = sb.s_inodes_per_group;
    inode_size = (sb.s_rev_level >= 1) ? sb.s_inode_size : 128;
    desc_size = (sb.s_feature_incompat & 0x80) ? sb.s_desc_size : 32;
    if (desc_size < 32) desc_size = 32;
    // ext4 caps a group descriptor at 64 bytes, which is sizeof(Ext4GroupDesc).
    // s_desc_size is on-disk: a larger value would make GetGroupDesc read past
    // the caller's descriptor struct (and the GD cache) into whatever follows.
    if (desc_size > 64) desc_size = 64;

    // calculate group count
    uint64_t total_blocks = sb.s_blocks_count_lo;
    if (sb.s_feature_incompat & 0x80)  // 64-bit
        total_blocks |= ((uint64_t)sb.s_blocks_count_hi << 32);
    groups_count = (uint32_t)((total_blocks + sb.s_blocks_per_group - 1)
                              / sb.s_blocks_per_group);

    // feature gate: refuse an unknown incompat layout, drop to read-only for an
    // ro_compat (or write-unsafe compat) this driver does not maintain. runs
    // before the journal replay so nothing writes to a volume we cannot write.
    // kurono.ext4.features=1 lists every set bit and its action.
    bool feature_ro = false;
    {
        const uint32_t fco = sb.s_feature_compat;
        const uint32_t fin = sb.s_feature_incompat;
        const uint32_t fro = sb.s_feature_ro_compat;
        const uint32_t unknown_incompat = fin & ~E4_FINCOMP_OK;
        const uint32_t unsafe_ro = fro & ~(E4_FRO_OK | E4_FRO_ORPHAN_PRESENT);
        const bool orphan_pending = (fro & E4_FRO_ORPHAN_PRESENT) != 0;
        const bool verbose = e4_boot_flag("kurono.ext4.features=1");
        const bool warn = unknown_incompat || unsafe_ro || orphan_pending;
        if (verbose || warn) {
            SerialLogger::Log("[ext4] features compat=");
            SerialLogger::LogHex(fco);
            SerialLogger::Log(" incompat=");
            SerialLogger::LogHex(fin);
            SerialLogger::Log(" ro=");
            SerialLogger::LogHex(fro);
            SerialLogger::Log("\r\n");
            uint32_t seen_c = 0, seen_i = 0, seen_r = 0;
            for (const E4FeatureName& f : kE4FeatureNames) {
                uint32_t m = f.kind == 0 ? fco : (f.kind == 1 ? fin : fro);
                if (!(m & f.bit)) continue;
                if (f.kind == 0) seen_c |= f.bit;
                else if (f.kind == 1) seen_i |= f.bit;
                else seen_r |= f.bit;
                int act = f.action;
                if (f.kind == 2 && f.bit == E4_FRO_ORPHAN_PRESENT && orphan_pending) act = 1;
                if (!verbose && act == 0) continue;
                SerialLogger::Log("[ext4] features: ");
                SerialLogger::Log(f.name);
                SerialLogger::Log(" -> ");
                SerialLogger::Log(e4_feat_action(act));
                SerialLogger::Log("\r\n");
            }
            if (verbose) {
                uint32_t uc = fco & ~seen_c, ui = fin & ~seen_i, ur = fro & ~seen_r;
                if (uc) { SerialLogger::Log("[ext4] features: unknown compat="); SerialLogger::LogHex(uc); SerialLogger::Log(" (ignored)\r\n"); }
                if (ui) { SerialLogger::Log("[ext4] features: unknown incompat="); SerialLogger::LogHex(ui); SerialLogger::Log("\r\n"); }
                if (ur) { SerialLogger::Log("[ext4] features: unknown ro_compat="); SerialLogger::LogHex(ur); SerialLogger::Log("\r\n"); }
                if (!warn) SerialLogger::Log("[ext4] features: all known, read-write\n");
            }
        }
        if (unknown_incompat) {
            SerialLogger::Log("[ext4] REFUSED MOUNT: unsupported incompat feature mask=");
            SerialLogger::LogHex(unknown_incompat);
            SerialLogger::Log(" (this driver cannot interpret that layout)\r\n");
            blk_read = nullptr;
            blk_write = nullptr;
            return -22;   // EINVAL, as linux's ext4_fill_super does
        }
        if (unsafe_ro || orphan_pending) {
            SerialLogger::Log(orphan_pending
                ? "[ext4] READ-ONLY: orphan_file has pending orphans (ORPHAN_PRESENT)\r\n"
                : "[ext4] READ-ONLY: unsupported ro_compat feature (see the list above)\r\n");
            blk_write = nullptr;   // nothing may write; replay included
            feature_ro = true;
        }
    }

    // read-only mount refuses a volume whose journal needs recovery, since it cannot replay. a volume
    // merely not unmounted with an empty log has nothing to replay and is allowed.
    uint32_t jstart = 0;
    const int jlog = JournalEmpty(&jstart) ? 0 : (jstart ? 1 : -1);   // 0 empty, 1 live, -1 no journal or unreadable
    if (explicit_ro && !(vflags & E4V_NOLOAD) && (sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) && jlog != 0) {
        SerialLogger::Log("[ext4] READ-ONLY REFUSED: the journal still needs recovery "
                          "(s_feature_incompat RECOVER set); replaying it would write. run fsck\r\n");
        blk_read = nullptr;
        blk_write = nullptr;
        return -30;   // EROFS
    }
    if (explicit_ro && !(sb.s_state & EXT4_VALID_FS)) {
        SerialLogger::Log("[ext4] read-only mount of a volume that was NOT cleanly unmounted "
                          "(no journal to replay, nothing will be written)\r\n");
    }

    // replay a dirty journal before any write is allowed. lwext4's jbd2 recovery is the only
    // journal replay in the tree. On success it rewrites the superblock (VALID_FS set,
    // NEEDS_RECOVERY clear), so the superblock is read again and the decision is made from the
    // on-disk state. A filesystem that is unclean but has no journal (ext2) cannot be made safe
    // this way and stays read-only. kurono.ext4.noreplay=1 switches the replay off.
    //
    // The log decides, the same way linux does (ext4_load_and_init_journal):
    //  - RECOVER set, log live: the cut came inside a commit. Replay it.
    //  - RECOVER set, log empty: the cut came between two commits. Everything is in place.
    //  - RECOVER clear, log live: the blocks in place are final, since RECOVER is cleared last.
    //    An old log must never be replayed over what is written from now on, so it is wiped.
    //  - VALID_FS clear with nothing to replay: the session wrote metadata in place without a
    //    journal. It may be torn, and only fsck can tell, so the mount stays read-only.
    const bool recover = (sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) != 0;
    bool want_replay = unclean && jlog != 0 && blk_write && !e4_boot_flag("kurono.ext4.noreplay=1");
    const bool log_empty = jlog == 0 && !(sb.s_state & EXT4_VALID_FS);   // for the read-only message
    if (jlog == 0 && recover) {
        SerialLogger::Log("[ext4] the last session did not unmount; its journal is empty, nothing to replay\r\n");
        unclean = !(sb.s_state & EXT4_VALID_FS);
    } else if (jlog == 0 && unclean) {
        SerialLogger::Log("[ext4] UNCLEAN but the journal log is EMPTY (start=0): nothing to "
                          "replay, refusing to bless possibly torn metadata\r\n");
    } else if (jlog == 1 && !unclean && blk_write && !JbdWipe(false)) {
        SerialLogger::Log("[ext4] could not empty the old journal; mounting read-only\r\n");
        unclean = true;
        want_replay = false;
    }
    if (want_replay) {
        SerialLogger::Log("[ext4] UNCLEAN filesystem (s_state=");
        SerialLogger::LogHex(sb.s_state);
        SerialLogger::Log(" incompat=");
        SerialLogger::LogHex(sb.s_feature_incompat);
        SerialLogger::Log(") - asking lwext4 to replay the journal\r\n");
        int rr = LwExt4::ReplayJournal(blk_read, blk_write, blk_ctx,
                                       partition_offset,
                                       total_blocks * (uint64_t)block_size, 512,
                                       blk_flush, blk_flush_ctx);
        if (rr == 1) {
            Ext4Superblock after;
            if (ReadBytes(1024, sizeof(after), &after) == 0 &&
                after.s_magic == EXT4_SUPER_MAGIC) {
                sb = after;   // RECOVER is still set: this session's own marker replaces it below
                uint32_t left = 1;
                unclean = !(sb.s_state & EXT4_VALID_FS) || !JournalEmpty(&left);
            }
            SerialLogger::Log("[ext4] journal replayed\r\n");
        } else if (rr == -2) {
            SerialLogger::Log("[ext4] no journal to replay (ext2 or journal off)\r\n");
        } else {
            SerialLogger::Log("[ext4] journal replay failed; staying read-only\r\n");
        }
        // lwext4 wrote the device directly: nothing it touched may stay cached.
        BlockCacheReset();
    }

    if (unclean && blk_write) {
        SerialLogger::Log("[ext4] UNCLEAN and journal not replayed (s_state=");
        SerialLogger::LogHex(sb.s_state);
        SerialLogger::Log(" incompat=");
        SerialLogger::LogHex(sb.s_feature_incompat);
        SerialLogger::Log(") - mounting READ-ONLY; writing would corrupt it\r\n");
        if (log_empty)
            SerialLogger::Log("[ext4] cause: a previous session did not unmount (the in-use bit "
                              "is clear) and logged nothing to replay - run fsck to clear it\r\n");
        else if (sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_RECOVER)
            SerialLogger::Log("[ext4] cause: the journal still needs recovery (replay failed or "
                              "was disabled); the volume is read-only until one succeeds\r\n");
        else
            SerialLogger::Log("[ext4] cause: the volume was not cleanly unmounted and there is no "
                              "journal to replay it from - run fsck\r\n");
        blk_write = nullptr;
        read_only_forced = true;
    } else {
        read_only_forced = feature_ro;   // a feature gate above dropped the write callback
    }

    // mark the volume in use at a read-write mount and clear the mark at a clean unmount.
    // Otherwise a crash leaves the volume claiming to be clean, and linux then skips recovery
    // and fsck.
    SS->g_e4_session_dirty = false;
    __atomic_store_n(&SS->g_e4_sb_dirty, 0u, __ATOMIC_RELAXED);   // fresh superblock: nothing pending
    if (blk_write) {
        // ext4-perf: the superblock's free block/inode totals are a write-behind summary (flushed
        // at most once a second, and at Sync/Unmount), so after a power cut they can lag the group
        // descriptors. recompute them from the descriptors at every read-write mount, as Linux does
        // (ext4_fill_super sums the groups into its percpu counters); FreeBlocks()/statfs and the next
        // flush then carry the true numbers. kurono.ext4.sbrecount=0 = trust the superblock (old).
        if (!e4_boot_flag("kurono.ext4.sbrecount=0")) {
            uint64_t fb = 0, fi = 0;
            bool ok = true;
            for (uint32_t g = 0; g < groups_count && ok; g++) {
                Ext4GroupDesc gd;
                if (GetGroupDesc(g, &gd) != 0) { ok = false; break; }
                fb += gd.bg_free_blocks_count_lo;
                fi += gd.bg_free_inodes_count_lo;
                if (desc_size >= 64) {
                    fb += (uint64_t)gd.bg_free_blocks_count_hi << 16;
                    fi += (uint64_t)gd.bg_free_inodes_count_hi << 16;
                }
            }
            uint64_t ob = sb.s_free_blocks_count_lo;
            if (sb.s_feature_incompat & 0x80) ob |= (uint64_t)sb.s_free_blocks_count_hi << 32;
            if (ok && (fb != ob || fi != sb.s_free_inodes_count)) {
                sb.s_free_blocks_count_lo = (uint32_t)fb;
                if (sb.s_feature_incompat & 0x80) sb.s_free_blocks_count_hi = (uint32_t)(fb >> 32);
                sb.s_free_inodes_count = (uint32_t)fi;
                SerialLogger::Log("[ext4] superblock free totals recounted from the group descriptors\r\n");
            }
        }
        // a session whose every metadata write goes through the journal keeps VALID_FS and RECOVER until
        // unmount, and the first in-place write ends that. JbdWipe drops linux's journal checksum flags
        // while the log is empty.
        __atomic_store_n(&SS->g_e4_jarmed, 0u, __ATOMIC_RELEASE);
        SS->g_e4_jbypass = 0;
        SS->g_e4_aborted = false;
        SS->g_e4_jbd_frozen = false;
        const bool jarm = JournalOn() && !e4_mc_global() && JbdWipe(true) && JbdLoad(true) == 0;
        // the data volume never runs without its journal: a damaged journal means no plain
        // in-place writes, since a power cut would tear the volume. nothing is written
        // here; the mount turns read-only and datafs offers the repair.
        const bool must = (vflags & E4V_JOURNAL) && (vflags & E4V_KURONO_OWNED) && !e4_mc_global();
        if (must && !jarm) {
            SerialLogger::Log("[ext4] the journal is missing or damaged; mounting read-only\r\n");
            blk_write = nullptr;
            read_only_forced = true;
        } else {
        if (jarm) { sb.s_state |= E4_STATE_VALID_FS; sb.s_feature_incompat |= EXT4_FEATURE_INCOMPAT_RECOVER; }
        else { sb.s_state &= (uint16_t)~E4_STATE_VALID_FS; sb.s_feature_incompat &= ~EXT4_FEATURE_INCOMPAT_RECOVER; }
        sb.s_wtime = e4_now_secs();
        WriteSb();
        if (DevFlush()) {
            SS->g_e4_session_dirty = true;
            if (jarm) {
                __atomic_store_n(&SS->g_e4_jarmed, 1u, __ATOMIC_RELEASE);
                SerialLogger::Log("[ext4] journaled session: every metadata write goes through the journal\r\n");
            } else {
                SerialLogger::Log("[ext4] volume marked in use (s_state bit 0 clear)\r\n");
            }
        } else if (jarm) {
            // the clean-for-now superblock may not be durable either way: fall back to the old
            // marker (in use for the whole session) and say so.
            sb.s_state &= (uint16_t)~E4_STATE_VALID_FS;
            sb.s_feature_incompat &= ~EXT4_FEATURE_INCOMPAT_RECOVER;
            WriteSb();
            DevFlush();
            SerialLogger::Log("[ext4] WARNING: could not flush the superblock at mount; volume left marked in use\r\n");
        } else {
            // the marker did not reach the device: a crash could still leave a "clean" superblock.
            // the metadata itself is fine (write-back), so do not refuse the mount; just say so.
            SerialLogger::Log("[ext4] WARNING: could not flush the in-use marker\r\n");
        }
        }
    }

    // one allocation lock per block group, the per-inode stripes, the superblock lock and the
    // sub-sector metadata lock are (re)initialised here. That happens before the filesystem is
    // published as mounted, so no writer can see a half-made lock. LK->g_e4_mc is the one switch every
    // guard reads. When it is set, the guards take the object locks.
    if (LK->g_e4_grp_locks) { BFree(LK->g_e4_grp_locks); LK->g_e4_grp_locks = nullptr; LK->g_e4_grp_locks_n = 0; }
    LK->g_e4_mc = !e4_mc_global();
    if (LK->g_e4_mc) {
        for (uint32_t i = 0; i < EXT4_INODE_LOCK_SLOTS; i++) e4_obj_lock_init(&LK->g_e4_ino_locks[i]);
        for (uint32_t i = 0; i < EXT4_DIR_LOCK_SLOTS; i++) e4_obj_lock_init(&LK->g_e4_dir_locks[i]);
        __atomic_store_n(&LK->g_e4_ns.writer, (uintptr_t)0, __ATOMIC_RELAXED);
        __atomic_store_n(&LK->g_e4_ns.readers, 0u, __ATOMIC_RELAXED);
        LK->g_e4_ns.wdepth = 0;
        e4_obj_lock_init(&LK->g_e4_sw_lock);
        e4_obj_lock_init(&LK->g_e4_meta_lock);
        if (groups_count > 0 && groups_count <= E4_GROUP_LOCKS_MAX) {
            E4ObjLock* a = (E4ObjLock*)KernelHeap::Alloc(sizeof(E4ObjLock) * groups_count);
            if (a) {
                for (uint32_t i = 0; i < groups_count; i++) e4_obj_lock_init(&a[i]);
                LK->g_e4_grp_locks = a;
                LK->g_e4_grp_locks_n = groups_count;
            }
        }
        SerialLogger::Log("[ext4] multicore locks on (per-inode/group/sb/meta)\r\n");
    } else {
        SerialLogger::Log("[ext4] multicore locks OFF: single writer token (kurono.ext4.mc=global)\r\n");
    }

    MetaCacheEnable();   // the metadata block cache, now that the geometry is known

    // publish the new fs state + clear the tables under the fd lock; the
    // superblock read above stays outside it.
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        for (int i = 0; i < EXT4_MAX_OPEN_FILES; i++)
            if (g_e4_files[i].vol == this) { g_e4_files[i].open = false; g_e4_files[i].vol = nullptr; }
        if (inode_cache) IcReset();
        for (uint32_t fi = 0; fi < E4_FRESH_MAX; fi++) fresh_ino[fi] = 0;
        __atomic_add_fetch(&SS->g_e4_mount_epoch, 1u, __ATOMIC_RELAXED);
        mounted = true;
    }

    SerialLogger::Log("[ext4] Mounted: ");
    SerialLogger::Log(sb.s_volume_name[0] ? sb.s_volume_name : "(unnamed)");
    SerialLogger::Log("  blksz=");
    SerialLogger::LogDec((int)block_size);
    SerialLogger::Log("  groups=");
    SerialLogger::LogDec((int)groups_count);
    SerialLogger::Log("  inodes/grp=");
    SerialLogger::LogDec((int)inodes_per_group);
    SerialLogger::Log("\r\n");

    if (blk_write && SS->g_e4_session_dirty) OrphanCleanup();
    return 0;
}

void Ext4Vol::Unmount() {
    unmount_rc = 0;   // set before any early return
    // lock order: the transaction lock is the OUTERMOST lock of every mutator
    // (E4JbdTxGuard, then E4NsGuard). the batch commit at the end of Unmount takes it too, so take
    // it HERE, before NS(write): a mutator holding the tx lock and waiting for NS would otherwise
    // deadlock against this Unmount waiting for the tx lock. journal off => nothing taken.
    struct JbdHold { Ext4Vol* v; bool h; JbdHold(Ext4Vol* vv) : v(vv), h(vv->e4jbd_unmount_hold()) {} ~JbdHold() { v->e4jbd_unmount_release(h); } } jhold(this);
    E4NsGuard ns(this, E4NS_WRITE);   // quiesce namespace operations, which never take the token
    Ext4WriterGuard wg(this);   // metadata mutator, recursive
    // files still open here give their preallocated windows back before mounted is cleared and
    // BlockCacheReset runs. On a live volume this happens inside the transaction the caller holds,
    // with the lock order transaction, namespace, token, inode. The fd table is only peeked at. The
    // teardown below still ends every slot the same way.
    if (!IsReadOnly()) {
        for (int i = 0; i < EXT4_MAX_OPEN_FILES; i++) {
            Ext4InodeEnt* ent = nullptr;
            {
                e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
                Ext4File* f = &g_e4_files[i];
                if (e4_live(f, this) && f->ic >= 0 && f->ic < (int32_t)ic_cap) {
                    ent = &inode_cache[f->ic];
                    __atomic_add_fetch(&ent->refs, 1u, __ATOMIC_SEQ_CST);   // our pin
                }
            }
            if (!ent) continue;
            {
                E4JbdTxGuard jtx(this);       // Unmount owns the transaction: join it, never unlock
                E4InoGuard ig(this, ent->ino);
                GiveBackWindow(ent->ino, ent);
            }
            ic_release(ent);
        }
    }
    // unmount: remove each open slot under the lock, then drop its inode-cache ref outside it because
    // that can FreeInode and do I/O. mounted clears first under open's lock, so no new
    // slot appears.
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        SS->g_e4_unmounting = mounted;
        mounted = false;
    }
    for (int i = 0; i < EXT4_MAX_OPEN_FILES; i++) {
        uint32_t ino = 0;
        {
            e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
            Ext4File* f = &g_e4_files[i];
            if (f->vol != this) continue;
            if (e4_live(f, this)) ino = f->inode_num;
        }
        Ext4InodeEnt* ent = nullptr;
        {
            // L3: a WriteFd/TruncateFd already inside this inode finishes before the slot closes;
            // one that comes later sees `mounted` false under this lock and writes nothing
            E4InoGuard ig(this, ino, ino != 0);
            e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
            Ext4File* f = &g_e4_files[i];
            if (f->vol == this) {
                if (e4_live(f, this) && f->ic >= 0 && f->ic < (int32_t)ic_cap) ent = &inode_cache[f->ic];
                f->open = false;
                f->aliases = 0;
                f->ic = -1;
                f->gen = f->gen + 1 ? f->gen + 1 : 1;
                f->vol = nullptr;
            }
        }
        if (ent) ic_release(ent);
    }
    // outside the fd lock (it takes the cache leaf lock), and AFTER the slots: a data writer that
    // was already inside an inode when the unmount began has finished now (L3), so no deferred
    // descriptor it leaves in the cache can be wiped after the flush below
    BlockCacheReset();
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        if (inode_cache) IcReset();
        SS->g_e4_mount_epoch++;
    }
    // no allocator may see a lock array from a dead volume. A writer is already excluded by
    // the token this Unmount holds, so clearing the array here is safe.
    if (LK->g_e4_grp_locks) { BFree(LK->g_e4_grp_locks); LK->g_e4_grp_locks = nullptr; LK->g_e4_grp_locks_n = 0; }
    // step d: end a clean journal session (start=0, sequence=next, RECOVER clear). no outermost
    // mutator can still hold the running transaction here: Unmount takes NS(write) and the token,
    // so every mutator has committed and released.
    e4jbd_tx_reset();
    SS->g_e4_unmounting = false;
    // clean unmount: persist final counters, set the in-use bit, then flush the device. order matters
    // so a crash during flush leaves it dirty, never clean but not durable. only a session that
    // cleared the bit restores it.
    __atomic_store_n(&SS->g_e4_jarmed, 0u, __ATOMIC_RELEASE);   // the clean write below ends it (#25, datafs)
    if (!read_only_forced) sb.s_feature_incompat &= (uint32_t)~0x0004u;   // the log is empty and flushed
    if (SS->g_e4_jbypass) {
        SerialLogger::Log("[ext4] metadata writes outside the journal this session: ");
        SerialLogger::LogDec((int)SS->g_e4_jbypass);
        SerialLogger::Log("\r\n");
    }
    SbFlush();
    if (SS->g_e4_session_dirty && read_only_forced) {
        // the journal aborted: the log is live and must be replayed by the next mount, so the
        // volume stays marked in use (DevWrite refuses the write anyway).
        SS->g_e4_session_dirty = false;
        unmount_rc = -5;
        SerialLogger::Log("[ext4] journal aborted this session: volume left marked in use\r\n");
    }
    if (SS->g_e4_session_dirty) {
        SS->g_e4_session_dirty = false;
        sb.s_state |= E4_STATE_VALID_FS;
        sb.s_wtime = e4_now_secs();
        WriteSb();
        if (DevFlush()) SerialLogger::Log("[ext4] volume marked clean (s_state bit 0 set)\r\n");
        else { unmount_rc = -5; SerialLogger::Log("[ext4] WARNING: could not flush the clean marker\r\n"); }
    }
    // J3: the session's barrier goes with the session; a stale flush callback must never be used
    // by a later mount's error path.
    blk_flush = nullptr;
    blk_flush_ctx = nullptr;
    read_only_forced = false;   // R3: the abort ends with its session
    if (vslot == 0 && !remounting) e4_ident_legacy_release();
    SerialLogger::Log("[ext4] Unmounted\r\n");
}

bool Ext4Vol::IsMounted() { return mounted; }

// the metadata-writer token stores owner and depth in one word. a holder never yields while
// holding it, so waiters pause-spin; a waiter may hold kls, must not sleep and services TLB
// flushes when interrupts are off. kls -> token is allowed.
static uint64_t g_e4_tok_acq = 0, g_e4_tok_contended = 0, g_e4_tok_spins = 0;
static uintptr_t e4_tok_self() {
    Process* t = Scheduler::GetCurrentProcess();
    if (t) return (uintptr_t)t;
    return (uintptr_t)SMP::CpuIndex() + 1u;   // never a Process pointer (those are >= 4 KB)
}

// one owner-word lock per object. It works like LK->g_e4_tok_owner: the same owner word and waiter
// (pause-spin, TLB service when interrupts are off, never sleeps), and the same check against
// releasing from a non-holder. The difference is that it locks one block group instead of the whole
// filesystem, so allocators in different groups do not wait on each other.

void Ext4Vol::WriterBegin() {
    uintptr_t me = e4_tok_self();
    if (__atomic_load_n(&LK->g_e4_tok_owner, __ATOMIC_RELAXED) == me) { LK->g_e4_tok_depth++; return; }
    if (!LK->g_e4_tok_registered) {
        LK->g_e4_tok_registered = true;
        LockCheck::Register((const void*)&LK->g_e4_tok_owner, LockCheck::RANK_PROC, "ext4tok");
    }
    KURONO_LC_ACQ((const void*)&LK->g_e4_tok_owner);
    uintptr_t z = 0;
    if (!__atomic_compare_exchange_n(&LK->g_e4_tok_owner, &z, me, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        __atomic_add_fetch(&g_e4_tok_contended, 1, __ATOMIC_RELAXED);
        uint64_t fl;
        __asm__ __volatile__("pushfq; pop %0" : "=r"(fl) :: "memory");
        const bool if_off = (fl & 0x200ULL) == 0;
        uint64_t spins = 0;
        for (;;) {
            if (__atomic_load_n(&LK->g_e4_tok_owner, __ATOMIC_RELAXED) == 0) {
                z = 0;
                if (__atomic_compare_exchange_n(&LK->g_e4_tok_owner, &z, me, false,
                                                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
            }
            __asm__ __volatile__("pause" ::: "memory");
            if ((++spins & 1023u) == 0) {
                __atomic_add_fetch(&g_e4_tok_spins, 1, __ATOMIC_RELAXED);
                if (if_off) SMP::ServicePendingTlbInline();
            }
        }
    }
    LK->g_e4_tok_depth = 1;
    __atomic_add_fetch(&g_e4_tok_acq, 1, __ATOMIC_RELAXED);
}
void Ext4Vol::WriterEnd() {
    uintptr_t me = e4_tok_self();
    if (__atomic_load_n(&LK->g_e4_tok_owner, __ATOMIC_RELAXED) != me) {
        static uint32_t s_bad = 0;   // unbalanced end: never release someone else's token
        if (s_bad++ < 4) SerialLogger::Log("[ext4] WriterEnd by a non-holder ignored\r\n");
        return;
    }
    if (LK->g_e4_tok_depth > 1) { LK->g_e4_tok_depth--; return; }
    LK->g_e4_tok_depth = 0;
    KURONO_LC_REL((const void*)&LK->g_e4_tok_owner);
    __atomic_store_n(&LK->g_e4_tok_owner, (uintptr_t)0, __ATOMIC_RELEASE);
}
bool Ext4Vol::WriterHeldHere() {
    return __atomic_load_n(&LK->g_e4_tok_owner, __ATOMIC_RELAXED) == e4_tok_self();
}
void Ext4Vol::TokStats(uint64_t* out3) {
    out3[0] = __atomic_load_n(&g_e4_tok_acq, __ATOMIC_RELAXED);
    out3[1] = __atomic_load_n(&g_e4_tok_contended, __ATOMIC_RELAXED);
    out3[2] = __atomic_load_n(&g_e4_tok_spins, __ATOMIC_RELAXED);
}

//  group descriptors and inodes

int Ext4Vol::GetGroupDesc(uint32_t group, Ext4GroupDesc* out) {
    // a slice of the descriptor table block, through the metadata cache
    memset(out, 0, sizeof(Ext4GroupDesc));
    // group descriptor table starts at the block after the superblock
    uint64_t gdt_block = (block_size == 1024) ? 2 : 1;
    uint64_t offset = gdt_block * block_size + (uint64_t)group * desc_size;
    return MetaRead(offset, desc_size, out);
}

int Ext4Vol::GetInodeBlock(uint32_t ino, uint64_t* block_out,
                        uint32_t* offset_out) {
    if (ino == 0) return -1;
    // sup #7: a volume with no geometry (never mounted, or a failed mount) must not
    // divide by it (#DE on inodes_per_group = 0), and an inode past the table is corrupt input
    if (inodes_per_group == 0 || block_size == 0 || desc_size == 0) return -19;
    uint32_t group = (ino - 1) / inodes_per_group;
    uint32_t index = (ino - 1) % inodes_per_group;
    if (group >= groups_count) return -5;

    Ext4GroupDesc gd;
    memset(&gd, 0, sizeof(gd));
    if (GetGroupDesc(group, &gd) != 0) return -1;

    uint64_t inode_table = gd.bg_inode_table_lo;
    if (desc_size >= 64)
        inode_table |= ((uint64_t)gd.bg_inode_table_hi << 32);

    uint64_t byte_off = inode_table * block_size + (uint64_t)index * inode_size;
    *block_out = byte_off / block_size;
    *offset_out = (uint32_t)(byte_off % block_size);
    return 0;
}

int Ext4Vol::ReadInode(uint32_t ino, Ext4Inode* out) {
    if (ino == 0) return -1;   // GetInodeBlock's own guard

    uint64_t blk;
    uint32_t off;
    if (GetInodeBlock(ino, &blk, &off) != 0) return -1;

    // a slice of the inode-table block, through the metadata cache
    uint64_t byte_offset = blk * block_size + off;
    memset(out, 0, sizeof(Ext4Inode));
    return MetaRead(byte_offset, (inode_size < sizeof(Ext4Inode))
                    ? inode_size : sizeof(Ext4Inode), out);
}

// is the jbd2 log empty? the journal superblock has magic 0xc03b3998, blocktype 3 or 4, and start
// at 0x1C. start 0 means no transactions, so mount must not treat our write-back crash as needing
// recovery.
bool Ext4Vol::JournalEmpty(uint32_t* start_out) {
    if (!block_size || sb.s_magic != EXT4_SUPER_MAGIC || !sb.s_journal_inum) return false;
    // read the journal inode straight from the table: Mount calls this before it publishes the
    // shared inode cache, and the answer must not depend on a previous volume's cache entries.
    uint64_t iblk; uint32_t ioff;
    if (GetInodeBlock(sb.s_journal_inum, &iblk, &ioff) != 0) return false;
    Ext4Inode jsb_in;
    memset(&jsb_in, 0, sizeof(jsb_in));
    if (ReadBytes(iblk * block_size + ioff,
                  (inode_size < sizeof(Ext4Inode)) ? inode_size : sizeof(Ext4Inode),
                  &jsb_in) != 0) return false;
    uint64_t phys = (jsb_in.i_flags & EXT4_EXTENTS_FL)
                        ? ExtentLogicalToPhysical(&jsb_in, 0) : BlockMapLogical(&jsb_in, 0);
    if (!phys) return false;                                  // a hole: damage, not "empty"
    uint8_t b[64];
    if (ReadBytes(phys * block_size, sizeof(b), b) != 0) return false;
    auto be32 = [](const uint8_t* p, uint32_t o) {
        return (uint32_t)p[o] << 24 | (uint32_t)p[o + 1] << 16 |
               (uint32_t)p[o + 2] << 8 | (uint32_t)p[o + 3];
    };
    if (be32(b, 0) != 0xc03b3998u) return false;              // not a jbd2 superblock
    uint32_t type = be32(b, 4);
    if (type != 3 && type != 4) return false;
    uint32_t start = be32(b, 0x1C);
    if (start_out) *start_out = start;
    return start == 0;
}

// the journal superblock's block on the device, read into s[1024]. 0 = no usable journal.
uint64_t Ext4Vol::JbdSbRead(uint8_t* s) {
    if (!block_size || !sb.s_journal_inum) return 0;
    uint64_t iblk; uint32_t ioff;
    if (GetInodeBlock(sb.s_journal_inum, &iblk, &ioff) != 0) return 0;
    Ext4Inode jin;
    memset(&jin, 0, sizeof(jin));
    if (ReadBytes(iblk * block_size + ioff, (inode_size < sizeof(Ext4Inode)) ? inode_size : sizeof(Ext4Inode), &jin) != 0)
        return 0;
    uint64_t p0 = (jin.i_flags & EXT4_EXTENTS_FL) ? ExtentLogicalToPhysical(&jin, 0) : BlockMapLogical(&jin, 0);
    if (!p0 || ReadBytes(p0 * block_size, 1024, s) != 0) return 0;
    return p0;
}
// mount only. features = false: throw a live log away. features = true: an empty log's superblock
// loses the flags this engine does not write (linux turns csum v3 on at its first mount of a
// metadata_csum volume), so the next transaction is valid in every reader. false = i/o error.
bool Ext4Vol::JbdWipe(bool features) {
    auto g = [](const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; };
    auto w = [](uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; };
    uint8_t s[1024];
    const uint64_t p0 = JbdSbRead(s);
    if (!p0) return features;               // no journal: JbdLoad says so
    if (g(s) != 0xc03b3998u || g(s + 4) != 4) return true;
    if (features) {
        if (g(s + 28) != 0 || (!(g(s + 0x28) & ~1u) && !g(s + 0x24))) return true;
        SerialLogger::Log("[ext4] journal features ");
        SerialLogger::LogHex(g(s + 0x28));
        SerialLogger::Log(" (used by linux): back to the plain format while the log is empty\r\n");
        w(s + 0x24, 0);                     // compat: checksum
        w(s + 0x28, g(s + 0x28) & 1u);      // incompat: only revoke stays
        s[0x50] = 0;                        // checksum type
        w(s + 0x54, 0);                     // fast commit blocks
        w(s + 0xFC, 0);                     // checksum
    } else {
        w(s + 28, 0);
    }
    w(s + 24, g(s + 24) + g(s + 16) + 1);   // past every id that can still lie in the log
    return DevFlush() && WriteBytes(p0 * block_size, sizeof(s), s) == 0 && DevFlush();
}

#define E4_JBD_MAGIC            0xc03b3998u
enum { E4_JBD_T_DESC = 1, E4_JBD_T_COMMIT = 2, E4_JBD_T_SB = 3, E4_JBD_T_SB_V2 = 4 };
enum { E4_JBD_F_ESCAPE = 1, E4_JBD_F_SAME_UUID = 2, E4_JBD_F_DELETED = 4, E4_JBD_F_LAST = 8 };
enum { E4_JBD_INCOMPAT_REVOKE = 0x1, E4_JBD_INCOMPAT_64BIT = 0x2, E4_JBD_INCOMPAT_ASYNC = 0x4,
       E4_JBD_INCOMPAT_CSUM_V2 = 0x8, E4_JBD_INCOMPAT_CSUM_V3 = 0x10 };
#define E4_JBD_INCOMPAT_UNSUPPORTED (~(uint32_t)E4_JBD_INCOMPAT_REVOKE)   // 8-byte tags, no checksums
// blocks one transaction can carry. deleting a file touches one bitmap per 128 MiB of it, and an
// operation that does not fit is committed in two halves, so this is large; the journal's own size
// limits it further (E4JbdRun::cap).
#define E4_JBD_MAX_HANDLES 4096
#define E4_JBD_POOL 64   // block images kept for the next transaction: a commit must not need the heap

static inline void e4jb_put32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static inline uint32_t e4jb_get32(const uint8_t* p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static inline void e4jb_put16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline uint16_t e4jb_get16(const uint8_t* p) { return (uint16_t)((uint16_t)p[0] << 8 | p[1]); }

struct E4JbdRun {
    bool     ready;      // Begin succeeded: geometry loaded, a session is open
    uint64_t ino;        // journal inode number
    Ext4Inode jin;       // its image, for logical->physical (the journal inode never changes)
    uint32_t bs;         // fs block size == journal blocksize
    uint32_t first;      // first block of the log (jbd sb `first`)
    uint32_t maxlen;     // blocks in the journal file
    uint32_t next_seq;   // sequence to stamp on the NEXT transaction (jbd sb `sequence`+1 style)
    uint32_t last;       // next free log iblock (starts at `first`)
    uint32_t start;      // this log's start iblock (== first at Begin)
    uint32_t n;          // staged handles
    uint32_t cap;        // how many this journal can take in one transaction
    uint8_t  uuid[16];   // the log's uuid (first tag of each descriptor carries it)
    struct H { uint64_t lba; uint8_t* img; }* h;   // E4_JBD_MAX_HANDLES of them, made at the first use
    uint16_t* ix;        // hash of lba -> handle + 1, twice as many slots
};
// per-volume state. Every Ext4Vol owns one of these. The legacy volume uses a static
// instance. The fields are reached as JS->name.
#define E4_FREED_SET 1024   // the freed-in-transaction set (moved up with its state, datafs)
struct E4JbdState {
    E4JbdRun g_e4_jbd;
    E4ObjLock g_e4_jbd_tx_lock;
    bool g_e4_jbd_tx_init = false;
    bool g_e4_jbd_tx_open = false;
    bool op_fault = false, op_staged = false;   // of the outermost operation
    uintptr_t g_e4_jbd_tx_owner = 0;
    uint32_t g_e4_jbd_tx_depth = 0;
    uint64_t g_e4_jbd_tx_since_us = 0;
    uint64_t g_e4_freed[E4_FREED_SET];
    uint32_t g_e4_freed_n = 0;
    bool g_e4_freed_full = false;
    uint8_t* pool[E4_JBD_POOL];   // free block images (g_ext4_bcache_lock)
    uint32_t npool = 0;
};
static inline uint32_t jh_slot(uint64_t lba) { return (uint32_t)((lba * 0x9E3779B97F4A7C15ull) >> 51); }   // 13 bits
static_assert(E4_JBD_MAX_HANDLES * 2 == 1u << 13, "jh_slot gives 13 bits");
// all under g_ext4_bcache_lock
static int jh_find(const E4JbdRun& j, uint64_t lba) {
    if (!j.n) return -1;
    for (uint32_t k = jh_slot(lba);; k = (k + 1) & (E4_JBD_MAX_HANDLES * 2 - 1)) {
        if (!j.ix[k]) return -1;
        if (j.h[j.ix[k] - 1].lba == lba) return j.ix[k] - 1;
    }
}
static void jh_index(E4JbdRun& j, uint32_t i) {
    uint32_t k = jh_slot(j.h[i].lba);
    while (j.ix[k]) k = (k + 1) & (E4_JBD_MAX_HANDLES * 2 - 1);
    j.ix[k] = (uint16_t)(i + 1);
}
static void jh_clear(E4JbdRun& j) { if (j.ix) memset(j.ix, 0, E4_JBD_MAX_HANDLES * 2 * sizeof(uint16_t)); }
uint8_t* Ext4Vol::JbdImg() {
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_bcache_lock);
        if (JS->npool) return JS->pool[--JS->npool];
    }
    return (uint8_t*)KernelHeap::Alloc(EXT4_BCACHE_BLOCK_MAX);
}
void Ext4Vol::JbdImgFree(uint8_t* p) {
    if (!p) return;
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_bcache_lock);
        if (JS->npool < E4_JBD_POOL) { JS->pool[JS->npool++] = p; return; }
    }
    BFree(p);
}

void Ext4Vol::e4jbd_drop_handles() {
    // the handle table is the shared write-back buffer (a concurrent reader may be copying an image
    // in e4jbd_overlay_read under g_e4_bcache_lock). clear n first under the lock so no new reader
    // enters the loop, then free outside it - a reader that already copied a pointer has finished
    // its memcpy while it held the lock.
    E4JbdRun& j = JS->g_e4_jbd;
    uint32_t n;
    e4_lock_init();
    {
        SpinLockCpuGuard g(g_ext4_bcache_lock);
        n = j.n;
        __atomic_store_n(&j.n, 0u, __ATOMIC_RELEASE);
        if (n) jh_clear(j);
    }
    for (uint32_t i = 0; i < n; i++) {
        JbdImgFree(j.h[i].img);
        j.h[i].img = nullptr;
    }
}
// allocate one log iblock from the running transaction, wrapping inside [first,maxlen). the whole
// log is this transaction's log (start == first), so running into `first` again means full.
static int e4jbd_alloc(E4JbdRun* j, uint32_t* out) {
    uint32_t b = j->last;
    uint32_t nxt = b + 1;
    if (nxt >= j->maxlen) nxt -= (j->maxlen - j->first);
    if (nxt == j->first) return -28;   // ENOSPC: do not overwrite the start of the log
    j->last = nxt;
    *out = b;
    return 0;
}

int Ext4Vol::JbdBegin() {
    // the unmount itself still frees files that were deleted while open
    if ((!mounted && !SS->g_e4_unmounting) || !blk_write) return -30;             // EROFS
    return JbdLoad(false);
}
int Ext4Vol::JbdLoad(bool probe) {
    if (!blk_write) return -30;                          // EROFS
    if (JS->g_e4_jbd.ready) return -16;                      // EBUSY: a session is already open
    if (!sb.s_journal_inum) return -95;                  // ENOTSUP: no journal
    if (block_size > EXT4_BCACHE_BLOCK_MAX) return -95;  // staging buffers are bounded, so larger blocks are refused
    uint64_t iblk; uint32_t ioff;
    if (GetInodeBlock(sb.s_journal_inum, &iblk, &ioff) != 0) return -5;
    Ext4Inode jin;
    memset(&jin, 0, sizeof(jin));
    if (ReadBytes(iblk * block_size + ioff,
                  (inode_size < sizeof(Ext4Inode)) ? inode_size : sizeof(Ext4Inode), &jin) != 0)
        return -5;
    uint64_t p0 = (jin.i_flags & EXT4_EXTENTS_FL) ? ExtentLogicalToPhysical(&jin, 0)
                                                  : BlockMapLogical(&jin, 0);
    if (!p0) return -5;
    uint8_t s[1024];
    if (ReadBytes(p0 * block_size, sizeof(s), s) != 0) return -5;
    if (e4jb_get32(s + 0) != E4_JBD_MAGIC) return -95;
    uint32_t type = e4jb_get32(s + 4);
    if (type != E4_JBD_T_SB && type != E4_JBD_T_SB_V2) return -95;
    uint32_t jbs = e4jb_get32(s + 12), maxlen = e4jb_get32(s + 16), first = e4jb_get32(s + 20);
    uint32_t seq = e4jb_get32(s + 24), start = e4jb_get32(s + 28);
    uint32_t incompat = type == E4_JBD_T_SB_V2 ? e4jb_get32(s + 0x28) : 0;
    if (jbs != block_size) return -95;                    // journal blocksize must equal fs blocksize
    if (incompat & E4_JBD_INCOMPAT_UNSUPPORTED) return -95;   // we do not write checksummed journals
    if ((sb.s_feature_incompat & 0x80) && sb.s_blocks_count_hi) return -95;   // 32-bit tags
    if (start != 0) return -16;                           // a dirty log: Mount must replay it first
    if (first == 0 || maxlen < first + 64) return -95;
    E4JbdRun keep = JS->g_e4_jbd;                         // the table outlives the transactions
    if (!keep.h) {
        keep.h = (E4JbdRun::H*)KernelHeap::Alloc(sizeof(E4JbdRun::H) * E4_JBD_MAX_HANDLES);
        keep.ix = (uint16_t*)KernelHeap::Alloc(E4_JBD_MAX_HANDLES * 2 * sizeof(uint16_t));
        if (!keep.h || !keep.ix) {
            if (keep.h) BFree(keep.h);
            if (keep.ix) BFree(keep.ix);
            return -12;
        }
        memset(keep.h, 0, sizeof(E4JbdRun::H) * E4_JBD_MAX_HANDLES);
        jh_clear(keep);
        JS->g_e4_jbd.h = keep.h;
        JS->g_e4_jbd.ix = keep.ix;
        while (JS->npool < E4_JBD_POOL) {
            uint8_t* p = (uint8_t*)KernelHeap::Alloc(EXT4_BCACHE_BLOCK_MAX);
            if (!p) break;
            JS->pool[JS->npool++] = p;
        }
    }
    if (probe) return 0;   // Mount's question only: nothing is opened
    JS->g_e4_jbd = E4JbdRun();
    JS->g_e4_jbd.h = keep.h;
    JS->g_e4_jbd.ix = keep.ix;
    {
        // the log holds the images, a descriptor per ~bs/8 of them and the commit record
        const uint32_t room = maxlen - first - 2, per = block_size / 8 - 8;
        uint32_t c = room - room / per - 2;
        JS->g_e4_jbd.cap = c < E4_JBD_MAX_HANDLES ? c : E4_JBD_MAX_HANDLES;
    }
    JS->g_e4_jbd.ino = sb.s_journal_inum;
    JS->g_e4_jbd.jin = jin;
    JS->g_e4_jbd.bs = block_size;
    JS->g_e4_jbd.first = first;
    JS->g_e4_jbd.maxlen = maxlen;
    JS->g_e4_jbd.next_seq = seq + 1;    // like jbd_journal_start: trans_id = on-disk sequence + 1
    JS->g_e4_jbd.last = first;
    JS->g_e4_jbd.start = first;
    memcpy(JS->g_e4_jbd.uuid, s + 0x30, 16);
    JS->g_e4_jbd.ready = true;
    return 0;
}

int Ext4Vol::JbdStage(uint64_t lba, const void* image) {
    if (!JS->g_e4_jbd.ready) return -22;
    if (!image || lba == 0) return -22;                  // block 0 is never journalled here
    return JbdPut(lba, (const uint8_t*)image, 0);
}
// the block's newest image into the running transaction, leaving `spare` slots. the superblock is
// the only block that may use the last one.
int Ext4Vol::JbdPut(uint64_t lba, const uint8_t* image, uint32_t spare) {
    E4JbdRun& j = JS->g_e4_jbd;
    e4_lock_init();
    {
        SpinLockCpuGuard g(g_ext4_bcache_lock);
        int i = jh_find(j, lba);
        if (i >= 0) { memcpy(j.h[i].img, image, block_size); return 0; }   // newest image wins
    }
    // allocate and copy unlocked, publish under lock;
    if (j.n + spare >= j.cap) return -28;
    uint8_t* c = JbdImg();
    if (!c) return -12;
    memcpy(c, image, block_size);
    SpinLockCpuGuard g(g_ext4_bcache_lock);
    j.h[j.n].lba = lba;
    j.h[j.n].img = c;
    jh_index(j, j.n);
    __atomic_store_n(&j.n, j.n + 1, __ATOMIC_RELEASE);
    return 0;
}
// a journaled session's superblock (free totals, the head of the orphan list) goes with the commit
// that made it true. RECOVER is set in every copy: only a clean unmount clears it.
int Ext4Vol::JbdStageSb() {
    if (!__atomic_load_n(&SS->g_e4_jarmed, __ATOMIC_ACQUIRE)) return 0;
    if (!__atomic_load_n(&SS->g_e4_sb_dirty, __ATOMIC_RELAXED)) return 0;
    const uint64_t b = 1024 / block_size;
    uint8_t* t = JbdImg();
    if (!t) return -12;
    int rc = ReadBytes(b * block_size, block_size, t) == 0 ? 0 : -5;
    if (rc == 0) {
        E4SwGuard sg(this);
        SbCsumSet(&sb);
        memcpy(t + 1024 % block_size, &sb, 1024);
        __atomic_store_n(&SS->g_e4_sb_dirty, 0u, __ATOMIC_RELAXED);
    }
    if (rc == 0) rc = JbdPut(b, t, 0);
    JbdImgFree(t);
    return rc;
}

int Ext4Vol::JbdCommit(bool checkpoint) {
    return JbdCommitAt(checkpoint ? 1 : 0);
}

// mode 0 = commit then leave the log for replay (the crash-at-commit-boundary state);
// mode 1 = commit, checkpoint the final blocks, and end the log clean (start=0);
// mode 2 = TEST ONLY: write descriptor + data but NOT the commit record, leave the log sb alone,
//          so a crash here proves the commit record is the commit point. returns 0 or -errno.
int Ext4Vol::JbdCommitAt(int mode) {
    if (!JS->g_e4_jbd.ready || JS->g_e4_jbd.n == 0) return -22;
    if (mode != 2) { int e = JbdStageSb(); if (e) return e; }
    const bool armed = __atomic_load_n(&SS->g_e4_jarmed, __ATOMIC_ACQUIRE) != 0;   // RECOVER is on the disk already
    E4JbdRun& j = JS->g_e4_jbd;
    const uint32_t bs = j.bs, cap = bs;                  // tag table spans [12, bs) of each descriptor
    uint32_t seq = j.next_seq;
    uint8_t* blk = (uint8_t*)BAlloc(bs);
    if (!blk) return -12;
    auto jmap = [&](uint32_t ib) -> uint64_t {
        return (j.jin.i_flags & EXT4_EXTENTS_FL) ? ExtentLogicalToPhysical(&j.jin, ib)
                                                : BlockMapLogical(&j.jin, ib);
    };
    // a fs block whose first 4 bytes are the magic must be written with those bytes zeroed, or
    // recovery would read it as a journal header (jbd2 rule).
    auto esc = [&](uint32_t i) { return e4jb_get32(j.h[i].img) == E4_JBD_MAGIC; };

    // 1) into the log: a descriptor, the blocks it names, the next descriptor and so on. a descriptor
    //    holds tags from offset 12; the first tag of EACH descriptor carries the uuid (no SAME_UUID),
    //    the rest are SAME_UUID, the last one of each says so.
    uint32_t di = 0;                                     // next handle to describe
    int rc = 0;
    while (di < j.n && rc == 0) {
        uint32_t desc_ib;
        rc = e4jbd_alloc(&j, &desc_ib);
        if (rc) break;
        uint64_t dphys = jmap(desc_ib);
        if (!dphys) { rc = -5; break; }
        memset(blk, 0, bs);
        e4jb_put32(blk + 0, E4_JBD_MAGIC);
        e4jb_put32(blk + 4, E4_JBD_T_DESC);
        e4jb_put32(blk + 8, seq);
        uint32_t o = 12;
        const uint32_t d0 = di;
        bool first_in_block = true;
        while (di < j.n) {
            uint32_t tsz = 8 + (first_in_block ? 16 : 0);
            if (o + tsz > cap) break;                   // next descriptor block
            bool last = (di == j.n - 1) || o + tsz + 8 > cap;
            e4jb_put32(blk + o, (uint32_t)j.h[di].lba);
            e4jb_put16(blk + o + 4, 0);                  // checksum (unused: no csum feature)
            uint16_t flags = 0;
            if (!first_in_block) flags |= E4_JBD_F_SAME_UUID;
            if (last) flags |= E4_JBD_F_LAST;
            if (esc(di)) flags |= E4_JBD_F_ESCAPE;
            e4jb_put16(blk + o + 6, flags);
            if (first_in_block) memcpy(blk + o + 8, j.uuid, 16);
            o += tsz;
            first_in_block = false;
            di++;
        }
        if (WriteBytes(dphys * bs, bs, blk) != 0) { rc = -5; break; }
        for (uint32_t i = d0; i < di && rc == 0; i++) {
            uint32_t da;
            rc = e4jbd_alloc(&j, &da);
            if (rc) break;
            dphys = jmap(da);
            if (!dphys) { rc = -5; break; }
            const uint8_t* src = j.h[i].img;
            if (esc(i)) { memcpy(blk, src, bs); memset(blk, 0, 4); src = blk; }
            if (WriteBytes(dphys * bs, bs, src) != 0) rc = -5;
        }
    }
    if (rc) { BFree(blk); SS->g_e4_jbd_frozen = true; return rc; }   // the images stay: what the programs saw
    // the payload must be durable before the commit record can make it real
    if (!DevFlush()) { BFree(blk); SS->g_e4_jbd_frozen = true; return -5; }

    if (mode != 2) {
        // 2) the commit record - the commit point
        uint32_t ci;
        rc = e4jbd_alloc(&j, &ci);
        uint64_t cphys = rc ? 0 : jmap(ci);
        if (!rc && !cphys) rc = -5;
        if (!rc) {
            memset(blk, 0, bs);
            e4jb_put32(blk + 0, E4_JBD_MAGIC);
            e4jb_put32(blk + 4, E4_JBD_T_COMMIT);
            e4jb_put32(blk + 8, seq);
            if (WriteBytes(cphys * bs, bs, blk) != 0) rc = -5;
        }
        if (!rc) {
            // 3) the log is now committed: publish it in the jbd sb and mark the fs for replay,
            //    in that order and then flush, so a crash can never leave "recoverable" dangling.
            uint64_t p0 = jmap(0);
            if (!p0) rc = -5;
            if (!rc) {
                uint8_t s[1024];
                if (ReadBytes(p0 * bs, sizeof(s), s) != 0) rc = -5;
                if (!rc) {
                    e4jb_put32(s + 24, seq);             // sequence = the committed transaction id
                    e4jb_put32(s + 28, j.start);         // start   = where it begins in the log
                    if (WriteBytes(p0 * bs, sizeof(s), s) != 0) rc = -5;
                }
            }
            // set RECOVER for a committed but uncheckpointed transaction so a real mount replays it before
            // touching final blocks. without it a mount sees a half-updated tree.
            if (!rc && !armed) {
                sb.s_feature_incompat |= 0x0004u;      // NEEDS_RECOVERY
                WriteSb();
            }
            if (!rc && !DevFlush()) rc = -5;
        }
        if (rc) { BFree(blk); SS->g_e4_jbd_frozen = true; return rc; }   // the images stay: what the programs saw
        j.next_seq = seq + 1;
    }

    // mode 2 crashes after the descriptor and data tail but before the commit record. publish the log
    // superblock as uncheckpointed while leaving the commit block unwritten, so recovery scans the
    // descriptor and refuses it.
    if (mode == 2) {
        uint64_t p0 = jmap(0);
        uint8_t s[1024];
        if (!p0 || ReadBytes(p0 * bs, sizeof(s), s) != 0) rc = -5;
        if (!rc) {
            e4jb_put32(s + 24, seq);
            e4jb_put32(s + 28, j.start);
            if (WriteBytes(p0 * bs, sizeof(s), s) != 0) rc = -5;
        }
        if (!rc && !DevFlush()) rc = -5;
        BFree(blk); e4jbd_drop_handles(); j.ready = false; return rc;
    }
    if (mode == 0) { BFree(blk); e4jbd_drop_handles(); j.ready = false; return 0; }
    // mode 3 (TEST ONLY, kurono.ext4.jbdstop=1 on the live path): mode 0, but the staged images
    // stay as the read overlay - the committed state the volume really holds - and the session
    // stays open so JbdClose leaves the log for replay. The caller makes the volume read-only:
    // nothing may land in place beside a committed, uncheckpointed log.
    if (mode == 3) { BFree(blk); SS->g_e4_jbd_frozen = true; return 0; }

    // 4) checkpoint: write each staged image to its final fs block, then end the log clean.
    //    replay is idempotent (it re-writes the same bytes), so a crash before the clean jbd sb
    //    just replays this same transaction again.
    for (uint32_t i = 0; i < j.n && rc == 0; i++)
        if (WriteBytes(j.h[i].lba * bs, bs, j.h[i].img) != 0) rc = -5;
    if (!rc && !DevFlush()) rc = -5;
    if (!rc) {
        if (!armed) {
            sb.s_feature_incompat &= (uint32_t)~0x0004u;     // no replay needed any more
            WriteSb();
        }
        uint64_t p0 = jmap(0);
        uint8_t s[1024];
        if (!p0 || ReadBytes(p0 * bs, sizeof(s), s) != 0) rc = -5;
        if (!rc) {
            e4jb_put32(s + 24, seq + 1);                 // next unused transaction id
            e4jb_put32(s + 28, 0);                       // log empty
            if (WriteBytes(p0 * bs, sizeof(s), s) != 0) rc = -5;
        }
        if (!rc && !DevFlush()) rc = -5;
    }
    BFree(blk);
    if (rc) { SS->g_e4_jbd_frozen = true; return rc; }
    e4jbd_drop_handles();
    j.ready = false;
    return 0;
}

void Ext4Vol::JbdClose() {
    if (!JS->g_e4_jbd.ready) return;
    E4JbdRun& j = JS->g_e4_jbd;
    if (j.n) {   // a committed-but-uncheckpointed transaction must not be silently dropped
        SerialLogger::Log("[ext4] JbdClose with staged handles; the log stays for replay\r\n");
        e4jbd_drop_handles();
        j.ready = false;
        return;
    }
    uint64_t p0 = (j.jin.i_flags & EXT4_EXTENTS_FL) ? ExtentLogicalToPhysical(&j.jin, 0)
                                                    : BlockMapLogical(&j.jin, 0);
    if (p0) {
        uint8_t s[1024];
        if (ReadBytes(p0 * j.bs, sizeof(s), s) == 0) {
            e4jb_put32(s + 24, j.next_seq);               // next unused transaction id
            e4jb_put32(s + 28, 0);                        // log empty
            if (WriteBytes(p0 * j.bs, sizeof(s), s) == 0) DevFlush();
        }
    }
    sb.s_feature_incompat &= (uint32_t)~0x0004u;
    WriteSb();
    DevFlush();
    j.ready = false;
}

// the live transaction layer, which sends the write path through the jbd2 engine above. An outermost
// metadata mutator (WriteFile, CreateFile, Mkdir, Unlink, Rmdir, Rename, TruncateFd, and the growth of
// WriteFd) holds the running transaction for its whole body. A nested entry point joins the
// transaction its outer caller opened.

void Ext4Vol::e4jbd_tx_init_once() {
    if (JS->g_e4_jbd_tx_init) return;
    e4_obj_lock_init(&JS->g_e4_jbd_tx_lock);
    JS->g_e4_jbd_tx_init = true;
    // one idle-batch timer for the session: without it a batch that no operation extends (the
    // fs went idle) would never reach the disk. It is only needed when batching is on.
    if (e4_jbd_batch_blocks() != 0 && e4_jbd_batch_age_ms() != 0)
        e4jbd_spawn_task_once();
}
bool Ext4Vol::e4jbd_tx_active() {
    // the engine itself refuses to begin on a read-only mount or a volume without a journal, and
    // ensures_open then falls back to the plain write-back path, so only the two switches matter here.
    return JournalOn() && LK->g_e4_mc;
}
bool Ext4Vol::e4jbd_tx_held_here() {
    return JS->g_e4_jbd_tx_init && e4jbd_tx_active() &&
           __atomic_load_n(&JS->g_e4_jbd_tx_owner, __ATOMIC_RELAXED) == e4_tok_self();
}
// a batched transaction outlives the operation that opened it (no owner between operations). the
// guard's destructor asks this before flushing the superblock counters: they must not reach the
// disk ahead of the bitmaps that the open batch has not committed yet.
void* Ext4Vol::BAlloc(size_t n) {
    void* p = KernelHeap::Alloc(n);
    if (p || !JS || !e4jbd_tx_held_here()) return p;
    if (n <= 4096) {
        uint64_t b = __atomic_load_n(&g_e4_rsv_busy, __ATOMIC_ACQUIRE);
        for (uint32_t i = 0; i < E4_RSV_N; ) {
            if (b & (1ull << i)) { i++; continue; }
            if (__atomic_compare_exchange_n(&g_e4_rsv_busy, &b, b | (1ull << i), false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return g_e4_rsv[i];
        }
    }
    OpFault();
    return nullptr;
}
// the running operation could not read its metadata or get memory. if it staged blocks before that
// (or does after), it is half done and must not be committed.
void Ext4Vol::OpFault() {
    if (JS && e4jbd_tx_held_here()) JS->op_fault = true;
}
bool Ext4Vol::e4jbd_tx_open_now() { return JS->g_e4_jbd_tx_open; }

// 0 = journal not active here (the caller's metadata writes take the plain write-back path);
// 1 = this task now OWNS the running transaction (it will commit on release);
// 2 = nested entry: this task already owns it, only the depth moves.
int Ext4Vol::e4jbd_tx_enter() {
    if (!e4jbd_tx_active()) return E4JBD_TX_NONE;
    e4jbd_tx_init_once();
    if (__atomic_load_n(&JS->g_e4_jbd_tx_owner, __ATOMIC_RELAXED) == e4_tok_self()) {
        JS->g_e4_jbd_tx_depth++;
        return E4JBD_TX_INNER;
    }
    e4_obj_lock_rec(&JS->g_e4_jbd_tx_lock);          // waits for the previous owner to commit
    __atomic_store_n(&JS->g_e4_jbd_tx_owner, e4_tok_self(), __ATOMIC_RELEASE);
    JS->g_e4_jbd_tx_depth = 1;
    JS->op_fault = JS->op_staged = false;
    return E4JBD_TX_OUTER;
}

void Ext4Vol::e4jbd_tx_leave() {
    if (JS->g_e4_jbd_tx_depth > 1) { JS->g_e4_jbd_tx_depth--; return; }
    JS->g_e4_jbd_tx_depth = 0;
    if (JS->op_fault && JS->op_staged && JS->g_e4_jbd_tx_open) {
        // half an operation: linux aborts the journal here too. the disk stays at the last commit.
        SerialLogger::Log("[ext4] an operation failed half way (read error or no memory)\r\n");
        JournalAbortReadOnly(-5);
        JS->g_e4_jbd_tx_open = false;
    }
    // the operation's metadata is staged now. commit when this is the batch's last operation
    // (jbdbatch=0, the old per-op behaviour), when the batch reached its block or age cap, and
    // otherwise leave the transaction open so the next operation joins it. a batch can only be
    // left open with n>0 (an operation that opened nothing never sets tx_open).
    if (JS->g_e4_jbd_tx_open) {
        uint32_t n = __atomic_load_n(&JS->g_e4_jbd.n, __ATOMIC_RELAXED);
        if (n == 0) {
            // the operation opened the session but staged nothing (every write took a fallback):
            // nothing to commit and no reason to hold an empty batch open for the next operation.
            JS->g_e4_jbd_tx_open = false;
        } else {
            uint32_t lim = e4_jbd_batch_blocks();
            bool due = (lim == 0) || e4_freed_full_pending();   // a full freed-set must commit to recycle
            if (!due) {
                uint32_t age = e4_jbd_batch_age_ms();
                if (n >= lim) due = true;
                else if (age && JS->g_e4_jbd_tx_since_us &&
                         e4_now_us() - JS->g_e4_jbd_tx_since_us >= (uint64_t)age * 1000u) due = true;
            }
            if (due) {
                // TEST ONLY (kurono.ext4.jbdstop=1): commit but do NOT checkpoint, so the phase's crash
                // lands with the live operation committed-in-log and its final blocks still OLD.
                int rc = e4_jbdstop() ? JbdCommitAt(3) : JbdCommit(true);
                if (rc == 0 && SS->g_e4_jbd_frozen) {
                    // a lookup must still see what the transaction made (the routing probe's
                    // create, #25): the images stay; the volume stops writing.
                    SerialLogger::Log("[ext4] jbdstop: transaction committed and left uncheckpointed; "
                                      "volume read-only from here (test lever)\r\n");
                    read_only_forced = true;
                }
                if (rc != 0) {
                    SerialLogger::Log("[ext4] jbd commit failed rc=");
                    SerialLogger::LogDec(rc);
                    SerialLogger::Log("; the log stays for the next mount to replay\r\n");
                    JournalAbortReadOnly(rc);   // J2: never continue with in-place writes
                }
                JS->g_e4_jbd_tx_open = false;
                e4_freed_clear();   // every free this batch noted is durable now (or the batch is gone)
                // the commit checkpointed the batch; NOW the deferred free counters are safe to land.
                SbFlush();
            }
        }
    }
    __atomic_store_n(&JS->g_e4_jbd_tx_owner, (uintptr_t)0, __ATOMIC_RELEASE);
    e4_obj_unlock(&JS->g_e4_jbd_tx_lock);
}

// Unmount: no transaction can be open (every mutator committed and released), so this only ends a
// clean jbd2 session - start=0, sequence=next, RECOVER clear - if the journal was ever begun. it is
// a no-op when the journal is off, so the default unmount path writes nothing extra.
bool Ext4Vol::e4jbd_unmount_hold() {
    // journal off: nothing to hold. journal on but no journaled op yet this session: initialise the
    // tx layer now, so a nested guard inside Unmount cannot take the lock after NS(write).
    if (!e4jbd_tx_active()) return false;
    e4jbd_tx_init_once();
    if (!e4_obj_lock_rec(&JS->g_e4_jbd_tx_lock)) return false;
    // become the transaction OWNER, not just the lock holder: a nested E4JbdTxGuard inside Unmount
    // (ic_release -> ReapInode, a window give-back) must enter as INNER. With only the raw lock it
    // entered as OUTER (owner != self) and its tx_leave unlocked Unmount's hold, reopening the
    // tx -> NS inversion until tx_reset re-took it.
    __atomic_store_n(&JS->g_e4_jbd_tx_owner, e4_tok_self(), __ATOMIC_RELEASE);
    JS->g_e4_jbd_tx_depth = 1;
    return true;
}
void Ext4Vol::e4jbd_unmount_release(bool held) {
    if (!held) return;
    JS->g_e4_jbd_tx_depth = 0;
    __atomic_store_n(&JS->g_e4_jbd_tx_owner, (uintptr_t)0, __ATOMIC_RELEASE);
    e4_obj_unlock(&JS->g_e4_jbd_tx_lock);
}

void Ext4Vol::e4jbd_tx_reset() {
    // the idle-commit task commits under JS->g_e4_jbd_tx_lock and does not take the namespace lock or
    // the token Unmount holds: take the transaction lock so the two commits never overlap.
    const bool locked = JS->g_e4_jbd_tx_init && e4_obj_lock_rec(&JS->g_e4_jbd_tx_lock);
    if (JS->g_e4_jbd_tx_open) {
        // a batched transaction still holds operations' metadata: commit it before ending.
        int rc = JbdCommit(true);
        if (rc != 0) JournalAbortReadOnly(rc);   // J2
        JS->g_e4_jbd_tx_open = false;
    }
    e4_freed_clear();
    if (JournalOn() && LK->g_e4_mc) JbdClose();
    if (locked) e4_obj_unlock(&JS->g_e4_jbd_tx_lock);
}

// commit a deferred batch now (sync/fsync semantics). a task inside its own mutator must not
// commit mid-operation - its guard's release decides - so that case is a no-op. journal off or no
// open batch: nothing to do, so the default path is untouched.
void Ext4Vol::e4jbd_tx_flush() {
    if (!e4jbd_tx_active()) return;
    if (e4jbd_tx_held_here()) return;
    e4jbd_tx_init_once();
    e4_obj_lock_rec(&JS->g_e4_jbd_tx_lock);
    if (JS->g_e4_jbd_tx_open) {
        int rc = JbdCommit(true);
        if (rc != 0) {
            SerialLogger::Log("[ext4] jbd fsync commit failed rc=");
            SerialLogger::LogDec(rc);
            SerialLogger::Log("\r\n");
            JournalAbortReadOnly(rc);   // J2: never continue with in-place writes
        }
        JS->g_e4_jbd_tx_open = false;
        e4_freed_clear();
        SbFlush();
    }
    e4_obj_unlock(&JS->g_e4_jbd_tx_lock);
}

// idle-batch timer: commit an open batch once it is older than jbdage, even if no further
// operation arrives to do it at leave. It only decides when to call the same flush() that sync/
// fsync use (which commits under the transaction lock), so it can race a busy operation safely.
// The unlocked reads below are hints only: a stale "open" just makes flush() find nothing to do.
// one volume's share of the idle-batch timer: commit its open batch once it is older
// than jbdage. Unlocked reads are hints; flush() takes the volume's transaction lock.
void Ext4Vol::JournalTick() {
    uint32_t age = e4_jbd_batch_age_ms();
    if (!JS || !e4jbd_tx_active() || !JS->g_e4_jbd_tx_open || !mounted) return;
    uint64_t since = JS->g_e4_jbd_tx_since_us;
    if (!age || !since) return;
    if (e4_now_us() - since < (uint64_t)age * 1000u) return;
    e4jbd_tx_flush();
}
static bool g_e4_jbd_task = false;   // the idle-commit task runs once per session
static void e4jbd_commit_task();
static void e4jbd_spawn_task_once() {
    if (__atomic_exchange_n(&g_e4_jbd_task, true, __ATOMIC_ACQ_REL)) return;
    Scheduler::SpawnKernelProcess("jbdcommit", e4jbd_commit_task, PRIO_LOW, 64, 32);
}
static void e4jbd_commit_task() {
    for (;;) {
        uint32_t age = e4_jbd_batch_age_ms();
        uint32_t nap = age ? (age / 2 > 50 ? age / 2 : 50) : 500;
        Scheduler::SleepMs(nap);
        e4_vol_each([](Ext4Vol* v, void*) { v->JournalTick(); }, nullptr);
    }
}

// begin the running transaction on the first metadata write of the outermost mutator, so an
// operation that writes nothing never touches the journal. a batch left open by the previous
// operation is joined here (no JbdBegin: its staged images are still the current ones). returns
// 0 / -errno.
int Ext4Vol::e4jbd_ensure_open() {
    if (JS->g_e4_jbd_tx_open && JS->g_e4_jbd.ready && e4jbd_tx_held_here()) return 0;
    // an open batch whose engine is gone (a failed commit closed it) cannot be extended: start over
    // from a fresh JbdBegin, which will refuse if the on-disk log is dirty (then write-back follows).
    if (JS->g_e4_jbd_tx_open) JS->g_e4_jbd_tx_open = false;
    int rc = JbdBegin();
    if (rc != 0) {
        static uint32_t s_nolog = 0;
        if (s_nolog++ < 2) {
            SerialLogger::Log("[ext4] jbd: cannot open a transaction rc=");
            SerialLogger::LogDec(rc);
            SerialLogger::Log("; metadata writes fall back to write-back\r\n");
        }
        return rc;
    }
    JS->g_e4_jbd_tx_open = true;
    JS->g_e4_jbd_tx_since_us = e4_now_us();
    // NOTE: the freed-in-transaction set is deliberately NOT cleared here. A free noted just before
    // the first staged write of an operation precedes this Begin, and clearing would make that block
    // reusable inside the same transaction. The set is cleared at every commit (and flush/reset);
    // a stale entry only keeps a block unavailable a little longer, which is safe.
    return 0;
}

// stage one whole metadata block by its logical block number. A block written twice in one operation
// keeps only its newest image, so the journal never carries an intermediate state. The handle table is
// the shared write-back buffer.
int Ext4Vol::e4jbd_stage(uint32_t bs, uint64_t lba, const uint8_t* img) {
    (void)bs;
    int rc = JbdPut(lba, img, 1);
    if (rc == -28) {
        // the handle table is full mid-operation: checkpoint what is staged (still atomic
        // as a prefix) and continue this operation in a fresh transaction. a single
        // mutator normally stages a handful of blocks.
        int crc = JbdCommit(true);
        if (crc == 0) {
            JS->g_e4_jbd_tx_open = false;
            if (e4jbd_ensure_open() == 0) return e4jbd_stage(bs, lba, img);
        } else {
            JournalAbortReadOnly(crc);   // J2: no in-place fallback beside a live log
        }
    }
    return rc;
}

// a staged block is the newest intended image, so every reader sees the overlay, not the
// old on-disk extent or dirent. the handle table is guarded by g_e4_bcache_lock.
bool Ext4Vol::e4jbd_overlay_read(uint32_t bs, uint64_t off, uint32_t len, void* dst) {
    if (!e4jbd_tx_active() || !bs) return false;
    uint64_t lba = off / bs;
    uint32_t boff = (uint32_t)(off % bs);
    if ((uint64_t)boff + len > bs) return false;   // straddles a block: not served (falls through)
    if (__atomic_load_n(&JS->g_e4_jbd.n, __ATOMIC_RELAXED) == 0) return false;   // fast path: nothing staged
    e4_lock_init();
    SpinLockCpuGuard g(g_ext4_bcache_lock);
    E4JbdRun& j = JS->g_e4_jbd;
    int i = jh_find(j, lba);
    if (i < 0) return false;
    memcpy(dst, j.h[i].img + boff, len);
    return true;
}

// blocks freed inside the current, uncommitted transaction may not be handed out again before it
// commits. Data writes go straight to their final block (ordered journaling), but a free lives only in
// the staged bitmap. If the block were reused, a crash could keep the data write and lose the free,
// and the last committed owner (for example a live directory) would then hold overwritten bytes.
static inline uint32_t e4_freed_hash(uint64_t b) {
    return (uint32_t)((b * 2654435761ull) % E4_FREED_SET);
}
void Ext4Vol::e4_freed_note(uint64_t b) {
    if (!e4jbd_tx_active() || b == 0 || JS->g_e4_freed_full) return;
    uint32_t h = e4_freed_hash(b);
    for (uint32_t i = 0; i < E4_FREED_SET; i++) {
        uint32_t k = (h + i) % E4_FREED_SET;
        if (JS->g_e4_freed[k] == b) return;
        if (JS->g_e4_freed[k] == 0) {
            JS->g_e4_freed[k] = b;
            JS->g_e4_freed_n++;
            return;
        }
    }
    JS->g_e4_freed_full = true;   // too many: the batch commits at this operation's leave
}
bool Ext4Vol::e4_freed_contains(uint64_t b) {
    if (JS->g_e4_freed_n == 0) return false;
    uint32_t h = e4_freed_hash(b);
    for (uint32_t i = 0; i < E4_FREED_SET; i++) {
        uint64_t v = JS->g_e4_freed[(h + i) % E4_FREED_SET];
        if (v == b) return true;
        if (v == 0) return false;
    }
    return false;
}
void Ext4Vol::e4_freed_clear() {
    if (JS->g_e4_freed_n)
        for (uint32_t i = 0; i < E4_FREED_SET; i++) JS->g_e4_freed[i] = 0;
    JS->g_e4_freed_n = 0;
    JS->g_e4_freed_full = false;
}
bool Ext4Vol::e4_freed_full_pending() { return JS->g_e4_freed_full; }

// drop the staged images for [first, last]. Data writes go straight to their final block and are never
// staged, so an earlier staged metadata image for the same LBA (an extent or directory block that was
// freed and then reused as file data) would be written over the new data by the commit's checkpoint.
void Ext4Vol::e4jbd_drop_range(uint64_t first, uint64_t last) {
    if (!e4jbd_tx_active()) return;
    E4JbdRun& j = JS->g_e4_jbd;
    if (__atomic_load_n(&j.n, __ATOMIC_RELAXED) == 0) return;
    uint8_t* gone[32];
    uint32_t ng;
    e4_lock_init();
    do {
        ng = 0;
        {
            SpinLockCpuGuard g(g_ext4_bcache_lock);
            uint32_t i = 0;
            while (i < j.n && ng < 32) {
                if (j.h[i].lba < first || j.h[i].lba > last) { i++; continue; }
                gone[ng++] = j.h[i].img;
                j.h[i] = j.h[j.n - 1];            // index i now holds the moved entry
                j.h[j.n - 1].img = nullptr;
                __atomic_store_n(&j.n, j.n - 1, __ATOMIC_RELEASE);
            }
            if (ng) {
                jh_clear(j);
                for (uint32_t k = 0; k < j.n; k++) jh_index(j, k);
            }
        }
        for (uint32_t k = 0; k < ng; k++) JbdImgFree(gone[k]);
    } while (ng == 32);
}

// no transaction: the metadata cache's write path. A whole block is written as it is and stored. A
// slice patches the block's cached image (one whole-block read on a miss) under LK->g_e4_meta_lock,
// then writes only the whole 512-byte sectors that hold it, so BlockDev never does a
// read-modify-write. A write that straddles two blocks takes the normal write path.
int Ext4Vol::MetaWriteCached(uint64_t offset, uint32_t len, const void* buf, bool bitmap) {
    // descriptor coalescing rule (b): a must-precede descriptor change lands before any metadata
    // write that could reference what it made valid. bitmap writes are exempt.
    if (!bitmap && __atomic_load_n(&SS->g_gd_must, __ATOMIC_RELAXED)) GdFlush();
    const uint32_t bs = MC->g_mc_bs;
    uint64_t b = offset / bs;
    uint32_t o = (uint32_t)(offset % bs);
    if (o + len > bs) return WriteBytes(offset, len, buf);
    if (o == 0 && len == bs) {
        int r = DevWrite(offset, len, buf);
        if (r == 0) mc_store(b, buf); else mc_drop(b);
        return r;
    }
    E4MetaGuard mg(this);
    uint8_t* img = g_e4_slice_pool[vslot];
    uint32_t gen = 0;
    if (!e4jbd_overlay_read(bs, b * bs, bs, img) && !mc_get(b, 0, bs, img, &gen)) {
        int r = DevRead(b * bs, bs, img);
        if (r != 0) return r;
    }
    memcpy(img + o, buf, len);
    uint32_t s0 = o & ~511u, s1 = (o + len + 511u) & ~511u;
    if (s1 > bs) s1 = bs;
    int r = DevWrite(b * bs + s0, s1 - s0, img + s0);
    if (r == 0) mc_store(b, img); else mc_drop(b);
    return r;
}

// descriptor write coalescing. With the journal off and the metadata cache on, WriteGd patches the
// cached descriptor block and marks its sectors dirty. The dirty sectors are written once: when the op
// scope ends, before another metadata write that is not a bitmap write and has a must-precede change
// pending, or at Sync, Fsync, Unmount, BlockCacheReset, or when the pending table is full.

void Ext4Vol::e4_op_scope_begin() { __atomic_add_fetch(&SS->g_e4_ops, 1u, __ATOMIC_SEQ_CST); }

bool Ext4Vol::GdDeferOn() {
    static int off = -1;
    if (off < 0) off = e4_boot_flag("kurono.ext4.gddefer=0") ? 1 : 0;
    return !off && LK->g_e4_mc && mc_on(block_size) && !e4jbd_tx_held_here();   // object-lock mode only
}

// defer one descriptor write. 0 = deferred; -1 = not possible, the caller writes it through.
int Ext4Vol::GdDefer(uint64_t offset, uint32_t len, const void* buf, bool must) {
    const uint32_t bs = block_size;
    uint64_t b = offset / bs;
    uint32_t o = (uint32_t)(offset % bs);
    if (o + len > bs || !mc_on(bs)) return -1;
    E4MetaGuard mg(this);
    // no op scope open anywhere: nobody would flush it soon. (an op that is open flushes after it
    // decremented the count, under this lock, so either it sees this entry or this sees count 0.)
    if (__atomic_load_n(&SS->g_e4_ops, __ATOMIC_SEQ_CST) == 0) return -1;
    bool listed = false;
    for (uint32_t k = 0; k < SS->g_gd_npend; k++) if (SS->g_gd_pend[k] == b) { listed = true; break; }
    if (!listed && SS->g_gd_npend == E4GD_PEND_MAX) GdFlush();
    uint8_t* img = g_e4_slice_pool[vslot];
    if (!mc_get(b, 0, bs, img, nullptr)) {
        if (DevRead(b * bs, bs, img) != 0) return -1;
    }
    memcpy(img + o, buf, len);
    uint8_t mask = 0;
    for (uint32_t sct = o / 512; sct <= (o + len - 1) / 512; sct++) mask |= (uint8_t)(1u << sct);
    if (!mc_store_dirty(b, img, mask)) return -1;
    if (!listed) { SS->g_gd_pend[SS->g_gd_npend] = b; __atomic_store_n(&SS->g_gd_npend, SS->g_gd_npend + 1, __ATOMIC_SEQ_CST); }
    if (must) { __atomic_store_n(&SS->g_gd_must, 1u, __ATOMIC_RELAXED); g_gd_st_must++; }
    g_gd_st_defer++;
    return 0;
}

// write every pending descriptor block (its dirty sectors, one call per block). 0 or the last error;
// a block whose write failed stays pending (its image is the newest state, nothing else has it).
int Ext4Vol::GdFlush() {
    if (!__atomic_load_n(&SS->g_gd_npend, __ATOMIC_RELAXED)) return 0;
    E4MetaGuard mg(this);
    int rc = 0;
    uint32_t keep = 0;
    const uint32_t bs = MC->g_mc_bs ? MC->g_mc_bs : block_size;
    for (uint32_t k = 0; k < SS->g_gd_npend; k++) {
        uint64_t b = SS->g_gd_pend[k];
        uint8_t mask = 0;
        {
            e4_lock_init();
            SpinLockCpuGuard g(g_ext4_bcache_lock);
            int i = mc_find_l(b);
            if (i >= 0 && MC->g_mc_ent[i].dirty) {
                memcpy(g_e4_slice_pool[vslot], mc_slot((uint32_t)i), bs);
                mask = MC->g_mc_ent[i].dmask;
                MC->g_mc_ent[i].dirty = 0;
                MC->g_mc_ent[i].dmask = 0;
            }
        }
        if (!mask) continue;
        uint32_t lo = (uint32_t)__builtin_ctz(mask), hi = 31u - (uint32_t)__builtin_clz((uint32_t)mask);
        int r = DevWrite(b * bs + lo * 512u, (hi - lo + 1) * 512u, g_e4_slice_pool[vslot] + lo * 512u);
        g_gd_st_flush++;
        if (r != 0) {
            rc = r;
            e4_lock_init();
            SpinLockCpuGuard g(g_ext4_bcache_lock);
            int i = mc_find_l(b);
            if (i >= 0) { MC->g_mc_ent[i].dirty = 1; MC->g_mc_ent[i].dmask |= mask; }
            SS->g_gd_pend[keep++] = b;
        }
    }
    __atomic_store_n(&SS->g_gd_npend, keep, __ATOMIC_SEQ_CST);
    if (!keep) __atomic_store_n(&SS->g_gd_must, 0u, __ATOMIC_RELAXED);
    return rc;
}

// the end of an op scope (journal off): leave the count first, then flush under the meta lock, so a
// deferral racing this end is either seen by the flush or saw the count drop and wrote through.
void Ext4Vol::OpScopeEnd() {
    __atomic_sub_fetch(&SS->g_e4_ops, 1u, __ATOMIC_SEQ_CST);
    // One that starts later reads the decremented count and does not depend on this scope.
    uintptr_t o = __atomic_load_n(&LK->g_e4_meta_lock.owner, __ATOMIC_SEQ_CST);
    uint32_t n = __atomic_load_n(&SS->g_gd_npend, __ATOMIC_SEQ_CST);
    if (o == 0 && n == 0) return;
    E4MetaGuard mg(this);
    GdFlush();
}

// a bitmap block write: exempt from rule (b) (allocation depends on nothing; see the contract).
int Ext4Vol::WriteBitmapBlock(uint64_t block_num, const void* buf) {
    if (!e4jbd_tx_held_here() && mc_on(block_size)) {
        if (JsessBypass() != 0) return -5;      // #25
        return MetaWriteCached(block_num * block_size, block_size, buf, true);
    }
    return WriteBlock(block_num, buf);
}

// route a metadata byte write through the running transaction, staging the whole fs block(s) that
// carry it. the final block is not touched until the commit checkpoints it. the filesystem
// superblock block (and block 0, which jbd2 never journals) stays direct: its RECOVER bit and
// counters are owned by the engine's commit (see JbdCommit), and routing it here would let a staged
// copy overwrite a RECOVER the engine just set.
int Ext4Vol::MetaWriteBytes(uint64_t offset, uint32_t len, const void* buf) {
    // #25: the superblock (and block 0) is never journalled and never a bypass; every other
    // metadata write that is about to land in place first ends a fully-journaled session.
    const bool sbw = offset < 1024 + 1024 && offset + len > 1024;
    if (!e4jbd_tx_held_here() || !block_size || len == 0) {
        if (len && !sbw && JsessBypass() != 0) return -5;
        if (len && mc_on(block_size)) return MetaWriteCached(offset, len, buf);
        return WriteBytes(offset, len, buf);
    }
    // the filesystem superblock (offset 1024) and block 0 itself are engine-owned / never journalled.
    if (sbw) return WriteBytes(offset, len, buf);
    uint64_t first = offset / block_size, last = (offset + len - 1) / block_size;
    if (first == 0) return WriteBytes(offset, len, buf);
    if (int oe = e4jbd_ensure_open()) {
        // a journaled session never writes metadata beside its log: stop, and the next mount is
        // back at the last commit. only a volume without a usable journal goes in place.
        if (__atomic_load_n(&SS->g_e4_jarmed, __ATOMIC_ACQUIRE)) { JournalAbortReadOnly(oe); return -5; }
        int r = WriteBytes(offset, len, buf);   // no log: plain write-back
        mc_drop_range(first, last - first + 1);
        return r;
    }
    const bool aligned = (offset % block_size) == 0 && (len % block_size) == 0;
    uint8_t* tmp = aligned ? nullptr : (uint8_t*)BAlloc(block_size);
    if (!aligned && !tmp) return -12;
    int rc = 0;
    for (uint64_t b = first; b <= last && rc == 0; b++) {
        if (b == 0) continue;                     // never journal block 0
        if (aligned) {
            rc = e4jbd_stage(block_size, b, (const uint8_t*)buf + (b - first) * block_size);
        } else {
            if (ReadBytes(b * block_size, block_size, tmp) != 0) { rc = -5; break; }
            uint64_t lo = offset > b * block_size ? offset : b * block_size;
            uint64_t hi = (offset + len < (b + 1) * block_size) ? offset + len : (b + 1) * block_size;
            memcpy(tmp + (lo - b * block_size),
                   (const uint8_t*)buf + (lo - offset), (size_t)(hi - lo));
            rc = e4jbd_stage(block_size, b, tmp);
        }
    }
    if (tmp) BFree(tmp);
    if (rc == 0) JS->op_staged = true;
    if (rc != 0) {
        // staging failed (ENOMEM, or the block could not be read): the operation is half staged
        if (__atomic_load_n(&SS->g_e4_jarmed, __ATOMIC_ACQUIRE)) { JournalAbortReadOnly(rc); return -5; }
        int r = WriteBytes(offset, len, buf);
        mc_drop_range(first, last - first + 1);
        return r;
    }
    // the final block still holds its OLD image, so a cached copy of it would lie until commit.
    mc_drop_range(first, last - first + 1);
    return 0;
}

//  extent tree

uint64_t Ext4Vol::ExtentLogicalToPhysical(Ext4Inode* inode,
                                        uint32_t logical_block) {
    uint32_t ls = 0, len = 0;
    uint64_t ps = 0;
    int r = ExtentFind(inode, logical_block, &ls, &ps, &len, nullptr, nullptr);
    return r < 0 ? E4_MAP_ERR : r ? ps + (logical_block - ls) : 0;
}

// find the extent containing logical in one walk, validating decreasing depth and clamping to
// node capacity. 1 means mapped, 0 a hole with its length in *hole, and a negative value means
// unreadable, never a hole.
int Ext4Vol::ExtentFind(Ext4Inode* inode, uint32_t logical, uint32_t* lstart,
                         uint64_t* pstart, uint32_t* len, bool* uninit, uint32_t* hole) {
    if (!inode || !lstart || !pstart || !len) return -22;
    if (uninit) *uninit = false;
    uint32_t next = 0xFFFFFFFFu;                  // the first mapped block after `logical`
    const uint32_t inline_cap =
        (uint32_t)(sizeof(((Ext4Inode*)0)->i_block) - sizeof(Ext4ExtentHeader))
        / (uint32_t)sizeof(Ext4Extent);
    uint8_t* buf = nullptr;                       // the node block we are in, if not inline
    Ext4ExtentHeader* h = (Ext4ExtentHeader*)inode->i_block;
    uint32_t cap = inline_cap;
    if (h->eh_magic != 0xF30A || h->eh_depth > 5) return -5;

    for (int depth = (int)h->eh_depth; depth > 0; depth--) {
        uint16_t n = h->eh_entries;
        if (n == 0 || n > cap || n > h->eh_max) { if (buf) BFree(buf); return -5; }
        Ext4ExtentIdx* ix = (Ext4ExtentIdx*)(h + 1);
        int at = -1;
        for (uint16_t i = 0; i < n; i++) {
            if (logical >= ix[i].ei_block) at = i;
            else { if (ix[i].ei_block < next) next = ix[i].ei_block; break; }
        }
        if (at < 0) {
            if (buf) BFree(buf);
            if (hole) *hole = next - logical;
            return 0;
        }
        uint64_t child = ix[at].ei_leaf_lo | ((uint64_t)ix[at].ei_leaf_hi << 32);
        if (!child) { if (buf) BFree(buf); return -5; }
        uint8_t* nb = (uint8_t*)BAlloc(block_size);
        if (!nb) { if (buf) BFree(buf); return -12; }
        if (ReadBlock(child, nb) != 0) {
            BFree(nb);
            if (buf) BFree(buf);
            return -5;
        }
        if (buf) BFree(buf);
        buf = nb;
        h = (Ext4ExtentHeader*)buf;
        if (h->eh_magic != 0xF30A) { BFree(buf); return -5; }
        if ((int)h->eh_depth >= depth) {          // must strictly decrease
            BFree(buf);
            return -5;
        }
        cap = (block_size - (uint32_t)sizeof(Ext4ExtentHeader)) / (uint32_t)sizeof(Ext4Extent);
    }

    int found = -5;
    uint16_t n = h->eh_entries;
    if (h->eh_depth == 0 && n <= cap) {
        found = 0;
        Ext4Extent* ext = (Ext4Extent*)(h + 1);
        for (uint16_t i = 0; i < n; i++) {
            uint32_t start = ext[i].ee_block;
            uint32_t elen = ext[i].ee_len;
            if (start > logical && start < next) next = start;
            bool unw = elen > 32768;
            if (unw) elen -= 32768;               // unwritten: same length semantics as the walker
            if (logical >= start && logical < start + elen) {
                *lstart = start;
                *pstart = ext[i].ee_start_lo | ((uint64_t)ext[i].ee_start_hi << 32);
                *len = elen;
                if (uninit) *uninit = unw;
                found = 1;
                break;
            }
        }
    }
    if (buf) BFree(buf);
    if (hole) *hole = next - logical;
    return found;
}

//  extent tree insertion
//
//  The driver could only read extent trees, so WriteInodeData refused every
//  unmapped logical block and writing a new file failed outright ("cannot grow
//  extent inode"). ExtentInsert grows one leaf. It first tries to merge the new
//  block into the extent that physically precedes it (sequential writes stay one
//  extent, ee_len <= 32768 blocks), else it inserts a 1-block extent; a full
//  inline root (depth 0, 4 entries) grows a block-stored leaf (depth 1). A leaf
//  that is itself full is refused cleanly (the caller frees its data block) -
//  that takes >340 non-mergeable extents in one file, which only a heavily
//  fragmented write produces, and a wrong split would be corruption. Every
//  block node written is checksummed.

// extents adjacent in logical AND physical space merge into one
static bool e4_ext_mergeable(const Ext4Extent* a, const Ext4Extent* b) {
    uint32_t alen = a->ee_len;
    if (alen > 32768) return false;                 // unwritten extents never merge here
    if (b->ee_len == 0 || b->ee_len > 32768) return false;
    uint64_t astart = a->ee_start_lo | ((uint64_t)a->ee_start_hi << 32);
    uint64_t bstart = b->ee_start_lo | ((uint64_t)b->ee_start_hi << 32);
    if ((uint64_t)a->ee_block + alen == b->ee_block && astart + alen == bstart) {
        uint32_t blen = b->ee_len <= 32768 ? b->ee_len : 0;
        return alen + blen <= 32768;
    }
    uint32_t blen = b->ee_len;
    if (blen > 32768) return false;
    return (uint64_t)b->ee_block + blen == a->ee_block && bstart + blen == astart &&
           alen + blen <= 32768;
}
// does `ne` merge into any of ext[0..n) without mutating anything? the const twin of
// e4_ext_try_merge, used by the split-counting pre-pass.
static bool e4_ext_would_merge(const Ext4Extent* ext, uint16_t n, const Ext4Extent& ne) {
    for (uint16_t i = 0; i < n; i++)
        if (e4_ext_mergeable(&ext[i], &ne)) return true;
    return false;
}
// merge `ne` into the extent it abuts in ext[0..n) (append or prepend), growing
// that extent. returns true when it did; otherwise the caller inserts.
static bool e4_ext_try_merge(Ext4Extent* ext, uint16_t n, const Ext4Extent& ne) {
    for (uint16_t i = 0; i < n; i++) {
        Ext4Extent a = ext[i];
        if (e4_ext_mergeable(&a, &ne)) {
            uint64_t astart = a.ee_start_lo | ((uint64_t)a.ee_start_hi << 32);
            if ((uint64_t)a.ee_block + a.ee_len == ne.ee_block && astart + a.ee_len ==
                (ne.ee_start_lo | ((uint64_t)ne.ee_start_hi << 32))) {
                ext[i].ee_len = (uint16_t)(a.ee_len + ne.ee_len);      // append
            } else {
                ext[i].ee_block = ne.ee_block;                          // prepend
                ext[i].ee_len = (uint16_t)(a.ee_len + ne.ee_len);
                ext[i].ee_start_lo = ne.ee_start_lo;
                ext[i].ee_start_hi = ne.ee_start_hi;
            }
            return true;
        }
    }
    return false;
}
// insert a 1-block extent into the leaf array in logical order
static int e4_ext_leaf_insert(Ext4Extent* ext, uint16_t* n, uint32_t cap,
                              const Ext4Extent& e) {
    if (*n >= cap) return -1;
    int at = (int)*n;
    for (int i = 0; i < (int)*n; i++) {
        if (ext[i].ee_block > e.ee_block) { at = i; break; }
    }
    for (int i = (int)*n; i > at; i--) ext[i] = ext[i - 1];
    ext[at] = e;
    (*n)++;
    return at;
}
static int e4_ext_idx_find(const Ext4ExtentIdx* ix, uint16_t n, uint32_t logical) {
    int found = 0;
    for (int i = 0; i < (int)n; i++) {
        if (ix[i].ei_block <= logical) found = i;
        else break;
    }
    return found;
}
// capacity of a node's entry array (root = inline i_block, else one block)
static uint32_t e4_ext_cap(bool root, uint32_t block_size) {
    uint32_t bytes = root ? (uint32_t)sizeof(((Ext4Inode*)0)->i_block) : block_size;
    return (bytes - (uint32_t)sizeof(Ext4ExtentHeader)) / (uint32_t)sizeof(Ext4Extent);
}

#define E4_APPEND_PREALLOC 64u          // blocks linked ahead by one append; 256 KiB at 4 KiB blocks
#define E4_PREALLOC_MIN 4u              // no window for a file smaller than this many blocks

// append the unwritten tail [logical, logical+count) -> phys. false = no room / not depth 0 /
// not representable, and nothing changed. count <= 32767 (that is the unwritten-encoding limit).
static bool e4_ext_root_add_unwritten(Ext4Inode* in, uint32_t logical, uint64_t phys, uint32_t count) {
    if (!in || !count || count > 32767 || phys > 0xFFFFFFFFull) return false;
    Ext4ExtentHeader* h = (Ext4ExtentHeader*)in->i_block;
    if (h->eh_magic != 0xF30A || h->eh_depth != 0) return false;
    const uint32_t cap = e4_ext_cap(true, 0);
    uint16_t n = h->eh_entries;
    if (n > cap) return false;
    Ext4Extent* ex = (Ext4Extent*)(h + 1);
    for (uint16_t i = 0; i < n; i++) {
        if (ex[i].ee_len <= 32768) continue;
        uint32_t ln = (uint32_t)ex[i].ee_len - 32768;
        uint64_t st = ex[i].ee_start_lo | ((uint64_t)ex[i].ee_start_hi << 32);
        if ((uint64_t)ex[i].ee_block + ln == logical && st + ln == phys && ln + count <= 32767) {
            ex[i].ee_len = (uint16_t)(ex[i].ee_len + count);         // extend this window
            return true;
        }
    }
    Ext4Extent ne;
    ne.ee_block = logical;
    ne.ee_len = (uint16_t)(count + 32768);
    ne.ee_start_lo = (uint32_t)phys;
    ne.ee_start_hi = (uint16_t)(phys >> 32);
    if (e4_ext_leaf_insert(ex, &n, cap, ne) < 0) return false;
    h->eh_entries = n;
    return true;
}

// mark the first `nblocks` blocks of the unwritten extent that contains `logical` as written.
// commit=false only answers "how many could be converted" (and their physical start), changing
// nothing - the caller writes the data first and converts second, so a failed data write leaves
// the extent unwritten and the file unreadable there, never a written extent over stale bytes.
// 0 = no unwritten extent at `logical` (or no room in the root, in which case the caller keeps
// the allocate-per-write path). (datapath)
static uint32_t e4_ext_root_take_written(Ext4Inode* in, uint32_t logical, uint32_t nblocks,
                                         uint64_t* pstart, bool commit) {
    if (!in || !nblocks || !pstart) return 0;
    Ext4ExtentHeader* h = (Ext4ExtentHeader*)in->i_block;
    if (h->eh_magic != 0xF30A || h->eh_depth != 0) return 0;
    const uint32_t cap = e4_ext_cap(true, 0);
    uint16_t n = h->eh_entries;
    if (n > cap) return 0;
    Ext4Extent* ex = (Ext4Extent*)(h + 1);
    for (uint16_t i = 0; i < n; i++) {
        if (ex[i].ee_len <= 32768) continue;
        const uint32_t s = ex[i].ee_block;
        const uint32_t len = (uint32_t)ex[i].ee_len - 32768;
        if (logical < s || logical - s >= len) continue;
        const uint32_t pre = logical - s;                        // still-unwritten prefix blocks
        const uint32_t avail = len - pre;
        uint32_t conv = nblocks < avail ? nblocks : avail;
        if (conv > 32768) conv = 32768;
        if (!conv) return 0;
        const uint64_t st = ex[i].ee_start_lo | ((uint64_t)ex[i].ee_start_hi << 32);
        const uint64_t wstart = st + pre;
        if (wstart + conv > 0x100000000ull) return 0;
        const uint32_t add = (pre ? 1u : 0u) + (avail > conv ? 1u : 0u);
        // room: if the piece this write covers abuts a written extent on its left, it is folded
        // into it below and costs no entry. Counting that credit is what lets a FULL inline root
        // (4 entries, e.g. a sparse file with a live window) still take a sequential append.
        bool fold_left = false;
        if (add && i > 0) {
            const uint64_t ps0 = ex[i - 1].ee_start_lo | ((uint64_t)ex[i - 1].ee_start_hi << 32);
            fold_left = ex[i - 1].ee_len <= 32768 &&
                        (uint64_t)ex[i - 1].ee_block + ex[i - 1].ee_len == logical &&
                        ps0 + ex[i - 1].ee_len == wstart &&
                        (uint32_t)ex[i - 1].ee_len + conv <= 32768;
        }
        if ((uint32_t)n + add - (fold_left ? 1u : 0u) > cap) return 0;
        *pstart = wstart;
        if (!commit) return conv;
        const Ext4Extent orig = ex[i];
        // build the new root in a local array: with the fold-left credit n + add can be cap + 1
        // BEFORE the fold, and the inline root has no slot past ex[cap - 1] (the next 12 bytes are
        // i_generation / i_file_acl_lo / i_size_high).
        Ext4Extent t[8];
        uint32_t m = 0;
        for (uint16_t k = 0; k < i; k++) t[m++] = ex[k];
        if (pre) {                                               // unwritten prefix stays
            Ext4Extent b = orig;
            b.ee_len = (uint16_t)(pre + 32768);
            t[m++] = b;
        }
        const uint32_t pw = m;
        Ext4Extent w;                                            // the part this write covers
        w.ee_block = logical;
        w.ee_len = (uint16_t)conv;
        w.ee_start_lo = (uint32_t)wstart;
        w.ee_start_hi = (uint16_t)(wstart >> 32);
        t[m++] = w;
        if (avail > conv) {                                      // the rest of the window
            Ext4Extent a;
            a.ee_block = logical + conv;
            a.ee_len = (uint16_t)((avail - conv) + 32768);
            const uint64_t ast = wstart + conv;
            a.ee_start_lo = (uint32_t)ast;
            a.ee_start_hi = (uint16_t)(ast >> 32);
            t[m++] = a;
        }
        for (uint16_t k = (uint16_t)(i + 1); k < n; k++) t[m++] = ex[k];
        // fold the written piece into a physically adjacent written extent on its left: a
        // sequential append file then keeps ONE written extent plus its window, instead of
        // adding an entry per window until the inline root overflows.
        if (pw > 0) {
            const uint32_t pl = pw - 1;
            const uint64_t ps = t[pl].ee_start_lo | ((uint64_t)t[pl].ee_start_hi << 32);
            if (t[pl].ee_len <= 32768 &&
                (uint64_t)t[pl].ee_block + t[pl].ee_len == t[pw].ee_block &&
                ps + t[pl].ee_len == wstart && (uint32_t)t[pl].ee_len + conv <= 32768) {
                t[pl].ee_len = (uint16_t)(t[pl].ee_len + conv);
                for (uint32_t k = pw; k + 1 < m; k++) t[k] = t[k + 1];
                m--;
            }
        }
        if (m > cap) return 0;            // the room check above makes this unreachable
        for (uint32_t k = 0; k < m; k++) ex[k] = t[k];
        h->eh_entries = (uint16_t)m;
        return conv;
    }
    return 0;
}

// give the UNWRITTEN window that contains `logical` back: remove it from the inline root and
// report its blocks so the caller frees them. 0 = no window there, or the tree is not inline
// (the WriteInodeData caller treats that as an invariant break: a window must never outlive a
// depth-0 root, see e4_ext_root_drop_all_unwritten). (datapath)
static uint32_t e4_ext_root_drop_unwritten(Ext4Inode* in, uint32_t logical,
                                           uint64_t* phys, uint32_t* count) {
    if (!in || !phys || !count) return 0;
    Ext4ExtentHeader* h = (Ext4ExtentHeader*)in->i_block;
    if (h->eh_magic != 0xF30A || h->eh_depth != 0) return 0;
    const uint32_t cap = e4_ext_cap(true, 0);
    uint16_t n = h->eh_entries;
    if (n > cap) return 0;
    Ext4Extent* ex = (Ext4Extent*)(h + 1);
    for (uint16_t i = 0; i < n; i++) {
        if (ex[i].ee_len <= 32768) continue;
        const uint32_t s = ex[i].ee_block;
        const uint32_t len = (uint32_t)ex[i].ee_len - 32768;
        if (logical < s || logical - s >= len) continue;
        *phys = ex[i].ee_start_lo | ((uint64_t)ex[i].ee_start_hi << 32);
        *count = len;
        for (uint16_t k = i; k + 1 < n; k++) ex[k] = ex[k + 1];
        h->eh_entries = (uint16_t)(n - 1);
        return len;
    }
    return 0;
}
// drop EVERY unwritten window in the inline root, reporting their blocks to the caller (which
// frees them: FreeBlock is not reachable from a free function) and shrinking i_blocks.
// ExtentInsert calls this right before a full root grows its first block-stored level: the
// boundary-move fast path only edits the inline root, so "an unwritten window implies depth 0"
// is the invariant that keeps every window convertible. (datapath)
static uint32_t e4_ext_root_drop_all_unwritten(Ext4Inode* in, uint64_t* phys, uint32_t* cnt,
                                               uint32_t max_pairs, uint32_t spb) {
    if (!in || !phys || !cnt) return 0;
    Ext4ExtentHeader* h = (Ext4ExtentHeader*)in->i_block;
    if (h->eh_magic != 0xF30A || h->eh_depth != 0) return 0;
    const uint32_t cap = e4_ext_cap(true, 0);
    uint16_t n = h->eh_entries;
    if (n > cap) return 0;
    Ext4Extent* ex = (Ext4Extent*)(h + 1);
    uint16_t k = 0;
    uint32_t np = 0;
    for (uint16_t i = 0; i < n; i++) {
        if (ex[i].ee_len > 32768) {
            const uint32_t len = (uint32_t)ex[i].ee_len - 32768;
            if (np < max_pairs) {
                phys[np] = ex[i].ee_start_lo | ((uint64_t)ex[i].ee_start_hi << 32);
                cnt[np] = len;
                np++;
            }
            const uint32_t sec = len * spb;
            if (in->i_blocks_lo > sec) in->i_blocks_lo -= sec;
            continue;
        }
        ex[k++] = ex[i];
    }
    h->eh_entries = k;
    return np;
}

// give a file's preallocated (unwritten) window back. It is called at the last fd close of that inode,
// and for files still open at Unmount, so a plain append session leaves no preallocation behind. The
// inode image is written without the window first, and only then are the blocks freed.
int Ext4Vol::GiveBackWindow(uint32_t ino, Ext4InodeEnt* ent) {
    // datafs: never on a volume whose unmount finished, or after a journal abort (R1)
    if (!ent || !mounted || IsReadOnly() || !block_size) return 0;
    Ext4Inode work;
    {
        e4_lock_init(); SpinLockCpuGuard mg(g_ext4_lock);
        work = ent->inode;
    }
    Ext4ExtentHeader* h = (Ext4ExtentHeader*)work.i_block;
    if (h->eh_magic != 0xF30A || h->eh_depth != 0) return 0;   // windows live inline only
    uint64_t wp[4];
    uint32_t wc[4];
    uint32_t np = e4_ext_root_drop_all_unwritten(&work, wp, wc, 4, block_size / 512);
    if (!np) return 0;
    // L2: do NOT touch i_mtime. Giving preallocation back is an allocation change, not a content
    // change - Linux never bumps mtime when it drops its PA, and git/make/rsync would see a
    // modified file. The map and i_blocks change; the timestamps stay.
    inode_write_back(ino, &work);
    // publish exactly like WriteFd does (fd lock AND the inode-image lock, so a lock-free reader
    // never copies a torn i_block/gen pair): the entry image and its gen bump.
    e4_publish(ent, &work);
    uint32_t n = 0;
    for (uint32_t p = 0; p < np; p++)
        for (uint32_t j = 0; j < wc[p]; j++) { FreeBlock(wp[p] + j); n++; }
    static uint32_t s_gb = 0;   // once per window is enough evidence (all volumes); do not spam a close storm
    if (s_gb++ < 8) {
        SerialLogger::Log("[ext4] gave back "); SerialLogger::LogDec((int)n);
        SerialLogger::Log(" preallocated block(s) ino="); SerialLogger::LogDec((int)ino);
        SerialLogger::Log(" i_blocks now "); SerialLogger::LogDec((int)work.i_blocks_lo);
        SerialLogger::Log("\r\n");
    }
    return (int)n;
}

// Take the next split-sibling block. The fixed path draws it from the reservation `r` the insert
// made before any write, so it cannot fail. kurono.ext4.lazysplit=1 (test only) restores the old
// ordering: a lazy AllocBlock right here, mid-chain, i.e. after earlier nodes were rewritten in
// place - which is what let an ENOSPC orphan their upper halves.
int Ext4Vol::TakeSplitBlock(uint32_t hgrp, Ext4ExtResv* r, uint64_t* out) {
    if (e4_lazy_split() || !r) {
        uint64_t b = 0;
        if (AllocBlock(hgrp, &b) != 0) return -28;
        *out = b;
        return 0;
    }
    if (r->used >= r->n) return -28;
    *out = r->blk[r->used++];
    return 0;
}

// count blocks a split would need before allocating. the chain rewrites full nodes
// and moves upper halves up to a root that may grow a level; a depth-4 tree would be refused with
// -28. a leaf with room or a merge needs none.
int Ext4Vol::ExtentCountSplitEx(Ext4Inode* inode, uint32_t logical, const Ext4Extent* ne) {
    const Ext4ExtentHeader* re = (const Ext4ExtentHeader*)inode->i_block;
    if (re->eh_magic != 0xF30A) return -5;
    const uint32_t cap = e4_ext_cap(false, block_size);
    if (re->eh_depth == 0) {
        uint32_t rcap0 = e4_ext_cap(true, block_size);
        uint16_t n0 = re->eh_entries;
        if (n0 > rcap0) return -5;
        const Ext4Extent* ex0 = (const Ext4Extent*)(re + 1);
        if (ne && e4_ext_would_merge(ex0, n0, *ne)) return 0;
        return n0 < rcap0 ? 0 : 1;                 // a full inline leaf grows one block-stored leaf
    }
    if (re->eh_depth > 3) return -95;
    const uint32_t rcap = e4_ext_cap(true, block_size);
    const uint16_t rn = re->eh_entries;
    if (rn == 0 || rn > rcap) return -5;
    const Ext4ExtentIdx* rix = (const Ext4ExtentIdx*)(re + 1);

    // descend the path to the leaf, recording whether each block-stored index node (depth 1..D-1)
    // is full (a full node on the path is one the split has to copy upward)
    bool node_full[4] = {false, false, false, false};
    int at = e4_ext_idx_find(rix, rn, logical);
    uint64_t child = rix[at].ei_leaf_lo | ((uint64_t)rix[at].ei_leaf_hi << 32);
    if (!child) return -5;
    uint8_t* buf = (uint8_t*)BAlloc(block_size);
    if (!buf) return -12;
    int rc = 0;
    const int D = (int)re->eh_depth;
    for (int h = D - 1; h >= 1 && rc == 0; h--) {
        if (ReadBlock(child, buf) != 0) { rc = -5; break; }
        const Ext4ExtentHeader* nh = (const Ext4ExtentHeader*)buf;
        if (nh->eh_magic != 0xF30A || nh->eh_depth != (uint16_t)h) { rc = -5; break; }
        uint16_t nn = nh->eh_entries;
        if (nn == 0 || nn > cap) { rc = -5; break; }
        node_full[h] = (nn >= cap);
        const Ext4ExtentIdx* nix = (const Ext4ExtentIdx*)(nh + 1);
        int a = e4_ext_idx_find(nix, nn, logical);
        child = nix[a].ei_leaf_lo | ((uint64_t)nix[a].ei_leaf_hi << 32);
        if (!child) { rc = -5; break; }
    }
    if (rc == 0) {
        if (ReadBlock(child, buf) != 0) rc = -5;
        else {
            const Ext4ExtentHeader* lh = (const Ext4ExtentHeader*)buf;
            if (lh->eh_magic != 0xF30A || lh->eh_depth != 0) rc = -5;
            else {
                uint16_t ln = lh->eh_entries;
                if (ln > lh->eh_max) rc = -5;
                else {
                    const Ext4Extent* lex = (const Ext4Extent*)(lh + 1);
                    bool merges = ne && e4_ext_would_merge(lex, ln, *ne);
                    if (merges || ln < lh->eh_max) {
                        rc = 0;                        // the leaf takes it: no split anywhere
                    } else {
                        int need = 1;                  // the leaf splits once
                        int h = 0;
                        for (h = 1; h <= D - 1; h++) { // then each full index node on the path
                            if (!node_full[h]) break;  // a node with room absorbs: stop here
                            need++;
                        }
                        if (h > D - 1) {               // every index node below the root is full
                            if (rn < rcap) rc = need;  // the inline root absorbs
                            else if (re->eh_depth >= 3) rc = -28;   // would need depth 4
                            else rc = need + 1;        // the inline root grows one level
                        } else {
                            rc = need;
                        }
                    }
                }
            }
        }
    }
    BFree(buf);
    return rc;
}

int Ext4Vol::ExtentCountSplit(Ext4Inode* inode, uint32_t logical) {
    return ExtentCountSplitEx(inode, logical, nullptr);
}

// Reserve (allocate) exactly the blocks the split will need, before the insert writes anything.
// On ENOSPC partway the blocks taken so far are given back, so the caller sees -28 with the
// filesystem and the tree untouched.
int Ext4Vol::ExtentReserveSplit(uint32_t ino, Ext4Inode* inode, uint32_t logical,
                             const Ext4Extent& ne, Ext4ExtResv* r) {
    r->n = 0;
    r->used = 0;
    int need = ExtentCountSplitEx(inode, logical, &ne);
    if (need <= 0) return need;                    // 0 = nothing splits, negative = error
    const uint32_t hgrp = (ino - 1) / inodes_per_group;
    for (int i = 0; i < need; i++) {
        uint64_t b = 0;
        if (AllocBlock(hgrp, &b) != 0) {
            for (int j = 0; j < i; j++) FreeBlock(r->blk[j]);
            r->n = 0;
            return -28;
        }
        if (b > 0xFFFFFFFFull) {
            FreeBlock(b);
            for (int j = 0; j < i; j++) FreeBlock(r->blk[j]);
            r->n = 0;
            return -27;
        }
        r->blk[i] = b;
    }
    r->n = need;
    return 0;
}

// split a full depth-0 leaf plus `ne` at the median of the combined sequence.
// The split must be a true median: a lookup finds the last leaf whose key is <=
// the wanted block, so an entry below the median placed in the upper half would
// be unreachable. Both leaves are written before the caller publishes the new
// key (the new leaf block first, then the old one).
int Ext4Vol::ExtentSplitLeaf(uint32_t ino, Ext4Inode* inode, uint64_t child,
                          uint8_t* leaf, const Ext4Extent& ne,
                          uint32_t* new_leaf, uint32_t* new_key, Ext4ExtResv* r) {
    Ext4ExtentHeader* lh = (Ext4ExtentHeader*)leaf;
    uint16_t ln = lh->eh_entries;
    // the sibling block comes from the reservation the caller made for this whole chain (or, under
    // the lazysplit test lever, a lazy alloc right here), so an ENOSPC cannot land between the
    // in-place rewrite below and this block.
    uint64_t nb = 0;
    if (TakeSplitBlock((ino - 1) / inodes_per_group, r, &nb) != 0) return -28;
    if (nb > 0xFFFFFFFFull) return -27;
    uint8_t* rl = (uint8_t*)BAlloc(block_size);
    if (!rl) { FreeBlock(nb); return -12; }
    memset(rl, 0, block_size);
    Ext4ExtentHeader* rh = (Ext4ExtentHeader*)rl;
    rh->eh_magic = 0xF30A;
    rh->eh_depth = 0;
    rh->eh_generation = lh->eh_generation;
    rh->eh_max = lh->eh_max;
    Ext4Extent* rex = (Ext4Extent*)(rh + 1);
    Ext4Extent* lex = (Ext4Extent*)(lh + 1);

    // position `ne` would take, then split the combined (ln+1) sequence at its
    // median. (ln+1) entries always fit one block: eh_max is exactly
    // (block_size - header) / sizeof(entry).
    uint16_t p = ln;
    for (uint16_t i = 0; i < ln; i++) {
        if (lex[i].ee_block > ne.ee_block) { p = i; break; }
    }
    const uint16_t total = (uint16_t)(ln + 1);
    const uint16_t half = (uint16_t)(total / 2);
    Ext4Extent* all = (Ext4Extent*)BAlloc(block_size);
    if (!all) { BFree(rl); FreeBlock(nb); return -12; }
    for (uint16_t i = 0; i < total; i++) {
        if (i < p) all[i] = lex[i];
        else if (i == p) all[i] = ne;
        else all[i] = lex[i - 1];
    }
    for (uint16_t i = 0; i < half; i++) lex[i] = all[i];
    memcpy(rex, all + half, (size_t)(total - half) * sizeof(Ext4Extent));
    lh->eh_entries = half;
    rh->eh_entries = (uint16_t)(total - half);
    BFree(all);

    ExtBlockCsumSet(rl, ino, inode->i_generation);
    ExtBlockCsumSet(leaf, ino, inode->i_generation);
    const uint32_t key = rex[0].ee_block;         // read before rl is freed
    int wr1 = WriteBlock(nb, rl);
    BFree(rl);
    if (wr1 != 0) { FreeBlock(nb); return -5; }
    int wr2 = WriteBlock(child, leaf);
    if (wr2 != 0) { FreeBlock(nb); return -5; }
    *new_leaf = (uint32_t)nb;
    *new_key = key;
    inode->i_blocks_lo += block_size / 512;       // the new leaf is this file's block
    return 0;
}

// add an index entry to a block-stored node. if full, split at the median, keep the lower half
// in place and put the upper half in a fresh block. the old node is rewritten, so readers hold
// inode lock across block-stored walks.
int Ext4Vol::ExtentNodeAdd(uint32_t ino, Ext4Inode* inode, uint64_t lba, uint8_t* node,
                        int at, uint32_t key, uint64_t blk,
                        uint32_t* up_key, uint64_t* up_blk, Ext4ExtResv* r) {
    Ext4ExtentHeader* h = (Ext4ExtentHeader*)node;
    const uint32_t cap = e4_ext_cap(false, block_size);
    uint16_t n = h->eh_entries;
    if (h->eh_magic != 0xF30A || h->eh_depth == 0 || n > cap) return -5;
    Ext4ExtentIdx* ix = (Ext4ExtentIdx*)(h + 1);
    int pos = at + 1;
    if (pos < 0) pos = 0;
    if (pos > (int)n) pos = (int)n;
    if (n < cap) {
        for (int i = (int)n; i > pos; i--) ix[i] = ix[i - 1];
        ix[pos].ei_block = key;
        ix[pos].ei_leaf_lo = (uint32_t)(blk & 0xFFFFFFFF);
        ix[pos].ei_leaf_hi = (uint16_t)(blk >> 32);
        ix[pos].ei_unused = 0;
        h->eh_entries = (uint16_t)(n + 1);
        ExtBlockCsumSet(node, ino, inode->i_generation);
        return WriteBlock(lba, node) == 0 ? 0 : -5;
    }
    // full: a true median split of n+1 entries, same reasoning as ExtentSplitLeaf (a lookup takes
    // the last key <= wanted, so an entry below the median in the upper node would be unreachable)
    const uint16_t total = (uint16_t)(n + 1);
    Ext4ExtentIdx* tmp = (Ext4ExtentIdx*)BAlloc(block_size);
    if (!tmp) return -12;
    for (uint16_t i = 0; i < total; i++) {
        if ((int)i < pos) tmp[i] = ix[i];
        else if ((int)i == pos) {
            tmp[i].ei_block = key;
            tmp[i].ei_leaf_lo = (uint32_t)(blk & 0xFFFFFFFF);
            tmp[i].ei_leaf_hi = (uint16_t)(blk >> 32);
            tmp[i].ei_unused = 0;
        } else tmp[i] = ix[i - 1];
    }
    const uint16_t half = (uint16_t)(total / 2);
    // the sibling block comes from the reservation the caller made for this whole chain (or, under
    // the lazysplit test lever, a lazy alloc), so this split cannot run out of space after it has
    // begun rewriting `node` in place.
    uint64_t nb = 0;
    if (TakeSplitBlock((ino - 1) / inodes_per_group, r, &nb) != 0) { BFree(tmp); return -28; }
    if (nb > 0xFFFFFFFFull) { BFree(tmp); return -27; }
    uint8_t* rl = (uint8_t*)BAlloc(block_size);
    if (!rl) { BFree(tmp); return -12; }
    memset(rl, 0, block_size);
    Ext4ExtentHeader* rh = (Ext4ExtentHeader*)rl;
    rh->eh_magic = 0xF30A;
    rh->eh_depth = h->eh_depth;                 // the sibling is the same level as this node
    rh->eh_generation = h->eh_generation;
    rh->eh_max = (uint16_t)cap;
    for (uint16_t i = 0; i < half; i++) ix[i] = tmp[i];
    memcpy((Ext4ExtentIdx*)(rh + 1), tmp + half, (size_t)(total - half) * sizeof(Ext4ExtentIdx));
    rh->eh_entries = (uint16_t)(total - half);
    h->eh_entries = half;
    const uint32_t upk = tmp[half].ei_block;
    BFree(tmp);
    ExtBlockCsumSet(rl, ino, inode->i_generation);
    int wr1 = WriteBlock(nb, rl);               // new sibling first (as the leaf split does)
    BFree(rl);
    if (wr1 != 0) { FreeBlock(nb); return -5; }
    ExtBlockCsumSet(node, ino, inode->i_generation);
    if (WriteBlock(lba, node) != 0) { FreeBlock(nb); return -5; }
    inode->i_blocks_lo += block_size / 512;     // the new index block is this file's too
    *up_key = upk;
    *up_blk = nb;
    return 1;
}

// insert `ne` under the block-stored index node `node` (block `lba`, depth >= 1). at depth 1 the
// children are leaves; above that they are index nodes one level shallower, so this recurses and
// propagates a split one level up. everything runs under the inode lock the caller holds, so the
// in-place rewrites of a leaf or index node can never be seen half done.
int Ext4Vol::ExtentInsertNode(uint32_t ino, Ext4Inode* inode, uint64_t lba, uint8_t* node,
                           const Ext4Extent& ne, uint32_t* up_key, uint64_t* up_blk,
                           Ext4ExtResv* r) {
    Ext4ExtentHeader* h = (Ext4ExtentHeader*)node;
    if (h->eh_magic != 0xF30A || h->eh_depth == 0 || h->eh_depth > 3) return -5;
    const uint32_t cap = e4_ext_cap(false, block_size);
    uint16_t n = h->eh_entries;
    if (n == 0 || n > cap) return -5;
    Ext4ExtentIdx* ix = (Ext4ExtentIdx*)(h + 1);
    const int at = e4_ext_idx_find(ix, n, ne.ee_block);
    const uint64_t child = ix[at].ei_leaf_lo | ((uint64_t)ix[at].ei_leaf_hi << 32);
    if (!child) return -5;
    uint8_t* cbuf = (uint8_t*)BAlloc(block_size);
    if (!cbuf) return -12;
    if (ReadBlock(child, cbuf) != 0) { BFree(cbuf); return -5; }
    Ext4ExtentHeader* ch = (Ext4ExtentHeader*)cbuf;
    if (ch->eh_magic != 0xF30A) { BFree(cbuf); return -5; }

    if (h->eh_depth == 1) {                     // child is a leaf
        if (ch->eh_depth != 0) { BFree(cbuf); return -5; }
        uint16_t ln = ch->eh_entries;
        if (ln > ch->eh_max) { BFree(cbuf); return -5; }
        Ext4Extent* lex = (Ext4Extent*)(ch + 1);
        if (e4_ext_try_merge(lex, ln, ne)) {
            ExtBlockCsumSet(cbuf, ino, inode->i_generation);
            int wr = WriteBlock(child, cbuf);
            BFree(cbuf);
            return wr == 0 ? 0 : -5;
        }
        if (ln < ch->eh_max) {
            if (e4_ext_leaf_insert(lex, &ln, ch->eh_max, ne) < 0) {
                BFree(cbuf);
                return -28;
            }
            ch->eh_entries = ln;
            ExtBlockCsumSet(cbuf, ino, inode->i_generation);
            int wr = WriteBlock(child, cbuf);
            BFree(cbuf);
            return wr == 0 ? 0 : -5;
        }
        uint32_t nleaf = 0, nkey = 0;
        int sr = ExtentSplitLeaf(ino, inode, child, cbuf, ne, &nleaf, &nkey, r);
        BFree(cbuf);
        if (sr != 0) return sr;
        return ExtentNodeAdd(ino, inode, lba, node, at, nkey, nleaf, up_key, up_blk, r);
    }

    // child is an index node one level shallower: recurse, then absorb its split
    if (ch->eh_depth != (uint16_t)(h->eh_depth - 1)) { BFree(cbuf); return -5; }
    uint32_t ckey = 0;
    uint64_t cblk = 0;
    int rr = ExtentInsertNode(ino, inode, child, cbuf, ne, &ckey, &cblk, r);
    BFree(cbuf);                     // the recursion wrote it (or left it unchanged)
    if (rr < 0) return rr;
    if (rr == 0) return 0;
    return ExtentNodeAdd(ino, inode, lba, node, at, ckey, cblk, up_key, up_blk, r);
}

// an index entry's key is the first block below it. an extent put in front of everything lowers it
// on the whole left edge of the tree: a lookup trusts the keys and would not find the new blocks.
int Ext4Vol::ExtentInsert(Ext4Inode* inode, uint32_t ino, uint32_t logical,
                        uint64_t phys_block, uint32_t count, Ext4DropRuns* drop) {
    int rc = ExtentInsertAt(inode, ino, logical, phys_block, count, drop);
    Ext4ExtentHeader* h = (Ext4ExtentHeader*)inode->i_block;
    if (rc != 0 || h->eh_depth == 0) return rc;
    Ext4ExtentIdx* ix = (Ext4ExtentIdx*)(h + 1);
    if (ix[0].ei_block <= logical) return 0;
    ix[0].ei_block = logical;
    uint8_t* b = h->eh_depth > 1 ? (uint8_t*)BAlloc(block_size) : nullptr;
    for (int d = (int)h->eh_depth - 1; d > 0; d--) {
        const uint64_t at = ix[0].ei_leaf_lo | ((uint64_t)ix[0].ei_leaf_hi << 32);
        Ext4ExtentHeader* nh = (Ext4ExtentHeader*)b;
        bool ok = b && ReadBlock(at, b) == 0 && nh->eh_magic == 0xF30A && nh->eh_depth == d;
        if (ok) {
            ix = (Ext4ExtentIdx*)(nh + 1);
            if (ix[0].ei_block > logical) {
                ix[0].ei_block = logical;
                ExtBlockCsumSet(b, ino, inode->i_generation);
                ok = WriteBlock(at, b) == 0;
            }
        }
        if (!ok) { JournalAbortReadOnly(-5); rc = -5; break; }   // the tree is half changed: do not commit it
    }
    if (b) BFree(b);
    return rc;
}

int Ext4Vol::ExtentInsertAt(Ext4Inode* inode, uint32_t ino, uint32_t logical,
                        uint64_t phys_block, uint32_t count, Ext4DropRuns* drop) {
    Ext4ExtentHeader* re = (Ext4ExtentHeader*)inode->i_block;
    if (re->eh_magic != 0xF30A) return -5;
    if (phys_block > 0xFFFFFFFFull) return -27;
    // ee_len > 32768 marks an unwritten extent, so 32768 blocks is the longest
    // initialised extent (the run allocator caps at the same value).
    if (count == 0 || count > 32768) return -27;
    Ext4Extent ne;
    ne.ee_block = logical;
    ne.ee_len = (uint16_t)count;
    ne.ee_start_hi = (uint16_t)(phys_block >> 32);
    ne.ee_start_lo = (uint32_t)(phys_block & 0xFFFFFFFF);
    const uint32_t hgrp = (ino - 1) / inodes_per_group;

    // depth 0: the inline i_block is the leaf
    if (re->eh_depth == 0) {
        uint16_t n = re->eh_entries;
        uint32_t cap = e4_ext_cap(true, block_size);
        if (n > cap) return -5;
        Ext4Extent* ex = (Ext4Extent*)(re + 1);
        if (e4_ext_try_merge(ex, n, ne)) return 0;
        if (n < cap) {
            if (e4_ext_leaf_insert(ex, &n, cap, ne) < 0) return -28;
            re->eh_entries = n;
            return 0;
        }
        // when the inline root is full, grow a block-stored leaf and turn the root into a one-entry index
        // node. any prewritten window must be given back first, since the append path can only
        // edit the inline root.
        {
            uint64_t wp[4];
            uint32_t wc[4];
            uint32_t np = e4_ext_root_drop_all_unwritten(inode, wp, wc, 4, block_size / 512);
            for (uint32_t p = 0; p < np; p++) {
                if (drop && drop->n < 8) {
                    drop->run[drop->n] = wp[p];
                    drop->cnt[drop->n] = wc[p];
                    drop->n++;
                } else {
                    for (uint32_t j = 0; j < wc[p]; j++) FreeBlock(wp[p] + j);
                }
            }
        }
        n = re->eh_entries;
        if (n < cap) {
            if (e4_ext_leaf_insert(ex, &n, cap, ne) < 0) return -28;
            re->eh_entries = n;
            return 0;
        }
        uint64_t nb = 0;
        if (AllocBlock(hgrp, &nb) != 0) return -28;
        if (nb > 0xFFFFFFFFull) { FreeBlock(nb); return -27; }
        uint8_t* leaf = (uint8_t*)BAlloc(block_size);
        if (!leaf) { FreeBlock(nb); return -12; }
        memset(leaf, 0, block_size);
        Ext4ExtentHeader* lh = (Ext4ExtentHeader*)leaf;
        lh->eh_magic = 0xF30A;
        lh->eh_depth = 0;
        lh->eh_generation = re->eh_generation;
        lh->eh_max = (uint16_t)e4_ext_cap(false, block_size);
        uint16_t ln = n;
        Ext4Extent* lex = (Ext4Extent*)(lh + 1);
        memcpy(lex, ex, (size_t)n * sizeof(Ext4Extent));
        if (!e4_ext_try_merge(lex, ln, ne) &&
            e4_ext_leaf_insert(lex, &ln, lh->eh_max, ne) < 0) {
            BFree(leaf); FreeBlock(nb); return -28;
        }
        lh->eh_entries = ln;
        ExtBlockCsumSet(leaf, ino, inode->i_generation);
        const uint16_t lgen0 = lh->eh_generation;     // read before the buffer is freed
        const uint32_t key0 = lex[0].ee_block;
        int wr = WriteBlock(nb, leaf);
        BFree(leaf);
        if (wr != 0) { FreeBlock(nb); return -5; }
        // the new leaf is a block of this file too: count it, or e2fsck reports
        // i_blocks one block short the moment the inode is live.
        inode->i_blocks_lo += block_size / 512;
        memset(ex, 0, sizeof(((Ext4Inode*)0)->i_block));
        re->eh_magic = 0xF30A;
        re->eh_depth = 1;
        re->eh_entries = 1;
        re->eh_generation = lgen0;
        re->eh_max = (uint16_t)e4_ext_cap(true, block_size);
        Ext4ExtentIdx* ix = (Ext4ExtentIdx*)(re + 1);
        ix[0].ei_block = key0;
        ix[0].ei_leaf_lo = (uint32_t)(nb & 0xFFFFFFFF);
        ix[0].ei_leaf_hi = (uint16_t)(nb >> 32);
        ix[0].ei_unused = 0;
        return 0;
    }

    // reserve every block the split chain needs before the first in-place write. otherwise an ENOSPC
    // partway leaves upper halves orphaned. with the reservation the insert is all-or-nothing.
    Ext4ExtResv r;
    r.n = r.used = 0;
    if (!e4_lazy_split()) {
        int rv = ExtentReserveSplit(ino, inode, logical, ne, &r);
        if (rv < 0) return rv;
    }
    // free any reserved block the chain ends up not needing (a device error mid-chain, or a count
    // that was an over-estimate); on the normal split path every reserved block is used.
    struct ResvRelease {
        Ext4Vol* v;
        Ext4ExtResv* r;
        ~ResvRelease() { for (int i = r->used; i < r->n; i++) v->FreeBlock(r->blk[i]); }
    } resv_release{this, &r};

    // depth 2 or 3: root and index blocks above the leaves. a full index node splits and root
    // grows from depth 2 to 3; a depth-3 split would need depth 4 and is refused.
    if (re->eh_depth >= 2) {
        if (re->eh_depth > 3) return -95;
        uint32_t rcap2 = e4_ext_cap(true, block_size);
        uint16_t rn2 = re->eh_entries;
        if (rn2 == 0 || rn2 > rcap2) return -5;
        Ext4ExtentIdx* ix2 = (Ext4ExtentIdx*)(re + 1);
        int at2 = e4_ext_idx_find(ix2, rn2, logical);
        uint64_t ib = ix2[at2].ei_leaf_lo | ((uint64_t)ix2[at2].ei_leaf_hi << 32);
        if (!ib) return -5;
        uint8_t* ibuf = (uint8_t*)BAlloc(block_size);
        if (!ibuf) return -12;
        if (ReadBlock(ib, ibuf) != 0) { BFree(ibuf); return -5; }
        Ext4ExtentHeader* ih = (Ext4ExtentHeader*)ibuf;
        if (ih->eh_magic != 0xF30A || ih->eh_depth != (uint16_t)(re->eh_depth - 1)) {
            BFree(ibuf);
            return -5;
        }
        uint32_t ukey = 0;
        uint64_t ublk = 0;
        int ir = ExtentInsertNode(ino, inode, ib, ibuf, ne, &ukey, &ublk, &r);
        BFree(ibuf);                 // written by the call (or left unchanged)
        if (ir < 0) return ir;
        if (ir == 0) return 0;
        // the root's child index node split: add its upper sibling to the inline root
        if (rn2 < rcap2) {
            for (int i = (int)rn2; i > at2 + 1; i--) ix2[i] = ix2[i - 1];
            ix2[at2 + 1].ei_block = ukey;
            ix2[at2 + 1].ei_leaf_lo = (uint32_t)(ublk & 0xFFFFFFFF);
            ix2[at2 + 1].ei_leaf_hi = (uint16_t)(ublk >> 32);
            ix2[at2 + 1].ei_unused = 0;
            re->eh_entries = (uint16_t)(rn2 + 1);
            return 0;
        }
        // root full too: grow it one level - move every root entry plus the new one into a fresh
        // index block at the root's old depth, then make the inline root point at it. the block was
        // reserved up front, so this cannot run out of space after the split above was written.
        if (re->eh_depth >= 3) {
            SerialLogger::Log("[ext4] ExtentInsert: depth-3 root full - refusing\r\n");
            return -28;
        }
        const uint16_t D = re->eh_depth;
        const uint16_t rgen = re->eh_generation;
        uint64_t nb = 0;
        if (TakeSplitBlock(hgrp, &r, &nb) != 0) return -28;
        if (nb > 0xFFFFFFFFull) return -27;
        uint8_t* nbuf = (uint8_t*)BAlloc(block_size);
        if (!nbuf) return -12;
        memset(nbuf, 0, block_size);
        Ext4ExtentHeader* nh = (Ext4ExtentHeader*)nbuf;
        nh->eh_magic = 0xF30A;
        nh->eh_depth = D;                       // its children are the old root's children
        nh->eh_generation = rgen;
        nh->eh_max = (uint16_t)e4_ext_cap(false, block_size);
        Ext4ExtentIdx* nix = (Ext4ExtentIdx*)(nh + 1);
        const uint32_t root_key = ix2[0].ei_block;
        const uint16_t total = (uint16_t)(rn2 + 1);
        for (uint16_t i = 0; i < total; i++) {
            if ((int)i < at2 + 1) nix[i] = ix2[i];
            else if ((int)i == at2 + 1) {
                nix[i].ei_block = ukey;
                nix[i].ei_leaf_lo = (uint32_t)(ublk & 0xFFFFFFFF);
                nix[i].ei_leaf_hi = (uint16_t)(ublk >> 32);
                nix[i].ei_unused = 0;
            } else nix[i] = ix2[i - 1];
        }
        nh->eh_entries = total;
        ExtBlockCsumSet(nbuf, ino, inode->i_generation);
        int wr = WriteBlock(nb, nbuf);           // reachable only once the new root points at it
        BFree(nbuf);
        if (wr != 0) { FreeBlock(nb); return -5; }
        inode->i_blocks_lo += block_size / 512;
        memset(re, 0, sizeof(((Ext4Inode*)0)->i_block));
        re->eh_magic = 0xF30A;
        re->eh_depth = (uint16_t)(D + 1);
        re->eh_entries = 1;
        re->eh_generation = rgen;
        re->eh_max = (uint16_t)rcap2;
        Ext4ExtentIdx* nrx = (Ext4ExtentIdx*)(re + 1);
        nrx[0].ei_block = root_key;
        nrx[0].ei_leaf_lo = (uint32_t)(nb & 0xFFFFFFFF);
        nrx[0].ei_leaf_hi = (uint16_t)(nb >> 32);
        nrx[0].ei_unused = 0;
        return 0;
    }

    // depth 1: the inline root indexes block-stored leaf nodes
    if (re->eh_depth != 1) return -95;             // deeper trees are not grown here
    uint32_t rcap = e4_ext_cap(true, block_size);
    uint16_t rn = re->eh_entries;
    if (rn == 0 || rn > rcap) return -5;
    Ext4ExtentIdx* ix = (Ext4ExtentIdx*)(re + 1);
    int at = e4_ext_idx_find(ix, rn, logical);
    uint64_t child = ix[at].ei_leaf_lo | ((uint64_t)ix[at].ei_leaf_hi << 32);
    if (!child) return -5;
    uint8_t* leaf = (uint8_t*)BAlloc(block_size);
    if (!leaf) return -12;
    if (ReadBlock(child, leaf) != 0) { BFree(leaf); return -5; }
    Ext4ExtentHeader* lh = (Ext4ExtentHeader*)leaf;
    if (lh->eh_magic != 0xF30A || lh->eh_depth != 0) { BFree(leaf); return -5; }
    uint16_t ln = lh->eh_entries;
    if (ln > lh->eh_max) { BFree(leaf); return -5; }
    Ext4Extent* lex = (Ext4Extent*)(lh + 1);
    if (e4_ext_try_merge(lex, ln, ne)) {
        ExtBlockCsumSet(leaf, ino, inode->i_generation);
        int wr = WriteBlock(child, leaf);
        BFree(leaf);
        return wr == 0 ? 0 : -5;
    }
    if (ln < lh->eh_max) {
        if (e4_ext_leaf_insert(lex, &ln, lh->eh_max, ne) < 0) { BFree(leaf); return -28; }
        lh->eh_entries = ln;
        ExtBlockCsumSet(leaf, ino, inode->i_generation);
        int wr = WriteBlock(child, leaf);
        BFree(leaf);
        return wr == 0 ? 0 : -5;
    }

    // the leaf is full: split it at the median of the old entries PLUS the new
    // one, so a scrambled write (no two blocks mergeable) keeps growing. both
    // halves are written before the parent key appears, and the inode is
    // published last, so no reader can see a dangling index.
    const uint16_t lgen = lh->eh_generation;
    uint32_t nleaf = 0, nkey = 0;
    int sr = ExtentSplitLeaf(ino, inode, child, leaf, ne, &nleaf, &nkey, &r);
    BFree(leaf);
    if (sr != 0) return sr;

    if (rn < rcap) {
        // room in the inline root: add a root index for the new leaf, in
        // logical order (right after `at`)
        for (int i = (int)rn; i > at + 1; i--) ix[i] = ix[i - 1];
        ix[at + 1].ei_block = nkey;
        ix[at + 1].ei_leaf_lo = (uint32_t)(nleaf & 0xFFFFFFFF);
        ix[at + 1].ei_leaf_hi = 0;     // ExtentSplitLeaf refuses a block >= 2^32
        ix[at + 1].ei_unused = 0;
        re->eh_entries = (uint16_t)(rn + 1);
        return 0;
    }

    // when the root is full, grow a depth-2 tree with one index block. a full index block refuses
    // rather than corrupting. the block was reserved before the split.
    uint64_t ib = 0;
    if (TakeSplitBlock(hgrp, &r, &ib) != 0) return -28;
    if (ib > 0xFFFFFFFFull) return -27;
    uint8_t* ibuf = (uint8_t*)BAlloc(block_size);
    if (!ibuf) return -12;
    memset(ibuf, 0, block_size);
    Ext4ExtentHeader* ih = (Ext4ExtentHeader*)ibuf;
    ih->eh_magic = 0xF30A;
    ih->eh_depth = 1;
    ih->eh_generation = lgen;
    ih->eh_max = (uint16_t)e4_ext_cap(false, block_size);
    Ext4ExtentIdx* nix = (Ext4ExtentIdx*)(ih + 1);
    const uint32_t root_key = ix[0].ei_block;     // read before i_block is cleared
    for (uint16_t i = 0; i < (uint16_t)(rn + 1); i++) {
        if (i < at + 1) nix[i] = ix[i];
        else if (i == at + 1) {
            nix[i].ei_block = nkey;
            nix[i].ei_leaf_lo = nleaf;
            nix[i].ei_leaf_hi = 0;
            nix[i].ei_unused = 0;
        } else nix[i] = ix[i - 1];
    }
    ih->eh_entries = (uint16_t)(rn + 1);
    ExtBlockCsumSet(ibuf, ino, inode->i_generation);
    int wr = WriteBlock(ib, ibuf);                // the index block first (reachable only via the root)
    BFree(ibuf);
    if (wr != 0) { FreeBlock(ib); FreeBlock(nleaf); return -5; }
    inode->i_blocks_lo += block_size / 512;       // the index block belongs to this file too
    memset(re, 0, sizeof(((Ext4Inode*)0)->i_block));
    re->eh_magic = 0xF30A;
    re->eh_depth = 2;
    re->eh_entries = 1;
    re->eh_generation = lgen;
    re->eh_max = (uint16_t)rcap;
    Ext4ExtentIdx* rix = (Ext4ExtentIdx*)(re + 1);
    rix[0].ei_block = root_key;
    rix[0].ei_leaf_lo = (uint32_t)(ib & 0xFFFFFFFF);
    rix[0].ei_leaf_hi = (uint16_t)(ib >> 32);
    rix[0].ei_unused = 0;
    return 0;
}

//  traditional block map (for non-extent inodes)

uint64_t Ext4Vol::BlockMapLogical(Ext4Inode* inode, uint32_t logical_block) {
    uint32_t ptrs_per_block = block_size / 4;

    // direct blocks (0..11)
    if (logical_block < EXT4_NDIR_BLOCKS) {
        return inode->i_block[logical_block];
    }

    // single indirect (12..12+ppb-1)
    logical_block -= EXT4_NDIR_BLOCKS;
    if (logical_block < ptrs_per_block) {
        uint32_t ind_block = inode->i_block[EXT4_IND_BLOCK];
        if (ind_block == 0) return 0;
        uint32_t val = 0;
        if (ReadBytes((uint64_t)ind_block * block_size +
                  logical_block * 4, 4, &val) != 0) return E4_MAP_ERR;
        return val;
    }

    // double indirect
    logical_block -= ptrs_per_block;
    if (logical_block < ptrs_per_block * ptrs_per_block) {
        uint32_t dind = inode->i_block[EXT4_DIND_BLOCK];
        if (dind == 0) return 0;
        uint32_t idx1 = logical_block / ptrs_per_block;
        uint32_t idx2 = logical_block % ptrs_per_block;
        uint32_t ind = 0;
        if (ReadBytes((uint64_t)dind * block_size + idx1 * 4, 4, &ind) != 0) return E4_MAP_ERR;
        if (ind == 0) return 0;
        uint32_t val = 0;
        if (ReadBytes((uint64_t)ind * block_size + idx2 * 4, 4, &val) != 0) return E4_MAP_ERR;
        return val;
    }

    // triple indirect
    logical_block -= ptrs_per_block * ptrs_per_block;
    uint32_t tind = inode->i_block[EXT4_TIND_BLOCK];
    if (tind == 0) return 0;
    uint32_t ppb2 = ptrs_per_block * ptrs_per_block;
    uint32_t i1 = logical_block / ppb2;
    uint32_t rem = logical_block % ppb2;
    uint32_t i2 = rem / ptrs_per_block;
    uint32_t i3 = rem % ptrs_per_block;

    uint32_t dind = 0;
    if (ReadBytes((uint64_t)tind * block_size + i1 * 4, 4, &dind) != 0) return E4_MAP_ERR;
    if (dind == 0) return 0;
    uint32_t ind = 0;
    if (ReadBytes((uint64_t)dind * block_size + i2 * 4, 4, &ind) != 0) return E4_MAP_ERR;
    if (ind == 0) return 0;
    uint32_t val = 0;
    if (ReadBytes((uint64_t)ind * block_size + i3 * 4, 4, &val) != 0) return E4_MAP_ERR;
    return val;
}

//  generic inode data read

int Ext4Vol::ReadInodeData(Ext4Inode* inode, uint64_t offset,
                         uint32_t len, void* buf) {
    uint64_t file_size = inode->i_size_lo |
                         ((uint64_t)inode->i_size_high << 32);
    if (offset >= file_size) return 0;
    if (offset + len > file_size)
        len = (uint32_t)(file_size - offset);

    bool use_extents = (inode->i_flags & EXT4_EXTENTS_FL) != 0;
    uint8_t* dst = (uint8_t*)buf;
    uint32_t total = 0;

    while (len > 0) {
        uint32_t logical = (uint32_t)(offset / block_size);
        uint32_t blk_off = (uint32_t)(offset % block_size);
        uint32_t to_read = block_size - blk_off;
        if (to_read > len) to_read = len;

        uint64_t phys = 0;
        uint32_t take = to_read;
        if (use_extents) {
            // one tree walk answers both the mapping and the run length, so a
            // sequential file reads with one block-layer call per extent run
            // instead of one per block (and one leaf re-read per block).
            uint32_t lstart = 0, elen = 0;
            uint64_t pstart = 0;
            bool uninit = false;
            int fr = ExtentFind(inode, logical, &lstart, &pstart, &elen, &uninit, nullptr);
            if (fr < 0) return -5;
            if (fr && elen) {
                phys = pstart + (logical - lstart);
                if (blk_off == 0 && to_read == block_size) {
                    uint32_t avail = elen - (logical - lstart);   // >= 1
                    uint32_t want = len / block_size;
                    if (avail > want) avail = want;
                    if (avail > 32768u) avail = 32768u;
                    take = avail * block_size;
                }
                // datapath: a preallocated (unwritten) extent reads as ZEROS - its blocks were
                // never written with this file's data (see e4_ext_root_add_unwritten). (datapath)
                if (uninit) {
                    memset(dst, 0, take);
                    dst += take; offset += take; len -= take; total += take;
                    continue;
                }
            }
        } else {
            phys = BlockMapLogical(inode, logical);
            if (phys == E4_MAP_ERR) return -5;
        }

        if (phys == 0) {
            // sparse block - zeros. On a file this driver wrote, a hole strictly inside the
            // claimed size is the "size published before the bytes/mapping" signature the
            // appended-record flake shows; flag it when the test-only probe is on.
            if (e4_hole_probe()) {
                static uint32_t s_hole = 0;
                if (s_hole++ < 8) {
                    SerialLogger::Log("[ext4hole] hole inside i_size off=");
                    SerialLogger::LogDec((int)(offset >> 32)); SerialLogger::LogDec((int)(offset & 0xFFFFFFFF));
                    SerialLogger::Log(" len="); SerialLogger::LogDec((int)to_read);
                    SerialLogger::Log("\r\n");
                }
                __atomic_add_fetch(&g_e4_holes, 1, __ATOMIC_RELAXED);
            }
            memset(dst, 0, to_read);
        } else {
            // data reads never go through the journal overlay. a block freed earlier in an open batch may
            // already be reallocated as file data while its dead metadata image is still in the handle table,
            // so read the device.
            const uint64_t off = phys * block_size + blk_off;
            if (!DmaSafe(dst, take)) return -1;
            int dr = dc_on(block_size) ? DataCacheRead(off, take, dst) : 1;
            if (dr == 1) { if (DevRead(off, take, dst) != 0) return -1; }
            else if (dr != 0) return -1;
        }

        dst += take;
        offset += take;
        len -= take;
        total += take;
    }

    return (int)total;
}

int Ext4Vol::WriteInodeData(Ext4Inode* inode, uint32_t ino,
                          uint64_t offset, uint32_t len,
                          const void* buf, int* err) {
    // write file data, growing it by linking new blocks into the direct or indirect map. extent
    // inodes needing a brand-new block are rejected. a fresh block gets its bytes before linking,
    // and missing indirect blocks are written whole before the pointer that reaches them, so a reader
    // reader sees new bytes. failed pointer writes are read back, and only linked blocks move i_size.
    if (err) *err = 0;
    int w_err = 0;   // the local stand-in for the old g_e4_wr_err
    auto SETERR = [&](int e) { w_err = e; if (err) *err = e; };
    // undo log for a failed inode write-back: the blocks linked and the on-disk pointer words stored.
    // one entry covers a contiguous range, not one block, so a big write does not overflow the log.
    // overflow only disables undo.
    constexpr uint32_t E4_UNDO = 128;
    struct { uint32_t r0[E4_UNDO], rn[E4_UNDO]; uint32_t pc[E4_UNDO], pi[E4_UNDO]; uint32_t nb, np; bool over; } un;
    un.nb = un.np = 0; un.over = false;
    auto un_blk = [&](uint32_t b) {
        if (un.nb && un.r0[un.nb - 1] + un.rn[un.nb - 1] == b) { un.rn[un.nb - 1]++; return; }
        if (un.nb < E4_UNDO) { un.r0[un.nb] = b; un.rn[un.nb] = 1; un.nb++; } else un.over = true;
    };
    auto un_ptr = [&](uint32_t c, uint32_t i) { if (un.np < E4_UNDO) { un.pc[un.np] = c; un.pi[un.np] = i; un.np++; } else un.over = true; };
    const Ext4Inode orig = *inode;
    bool use_extents = (inode->i_flags & EXT4_EXTENTS_FL) != 0;
    const uint8_t* src = (const uint8_t*)buf;
    uint32_t total = 0;
    uint32_t hint_group = (ino - 1) / inodes_per_group;

    // count of 512-byte sectors newly allocated (data and indirect metadata). i_blocks_lo is
    // bumped once, at the end.
    uint32_t sectors_added = 0;
    bool dirty = false;
    const uint32_t ppb = block_size / 4;
    const uint32_t sectors_per_block = block_size / 512;

    // store one pointer word on disk. 1 = it is there, 0 = it is not, -1 = unknown
    auto put_ptr = [&](uint32_t container, uint32_t index, uint32_t val) -> int {
        uint64_t at = (uint64_t)container * block_size + (uint64_t)index * 4;
        if (MetaWriteBytes(at, 4, &val) == 0) return 1;
        uint32_t back = 0xFFFFFFFFu;
        if (ReadBytes(at, 4, &back) != 0) return -1;
        if (back == val) return 1;
        return back == 0 ? 0 : -1;
    };

    // link the already written data block `phys32` at logical index `lb` into the
    // classic block map. 1 = linked, 0 = not linked and nothing new is reachable (the
    // indirect blocks allocated here are freed again; phys32 stays the caller's),
    // -1 = outcome unknown (blocks left allocated).
    auto link_block = [&](uint32_t lb, uint32_t phys32) -> int {
        if (lb < EXT4_NDIR_BLOCKS) {           // direct: the private inode copy
            inode->i_block[lb] = phys32;
            return 1;
        }
        uint64_t l = (uint64_t)lb - EXT4_NDIR_BLOCKS;
        const uint64_t p1 = ppb, p2 = (uint64_t)ppb * ppb, p3 = p2 * ppb;
        uint32_t idx[3] = {0, 0, 0};
        int levels, slot;
        if (l < p1) { levels = 1; slot = EXT4_IND_BLOCK; idx[0] = (uint32_t)l; }
        else if ((l -= p1) < p2) { levels = 2; slot = EXT4_DIND_BLOCK; idx[0] = (uint32_t)(l / p1); idx[1] = (uint32_t)(l % p1); }
        else if ((l -= p2) < p3) { levels = 3; slot = EXT4_TIND_BLOCK; idx[0] = (uint32_t)(l / p2);
                                   idx[1] = (uint32_t)((l / p1) % p1); idx[2] = (uint32_t)(l % p1); }
        else { SETERR(-27); return 0; }  // past the triple-indirect range: EFBIG

        // walk down to the first missing container; c[j] is the level-j indirect block
        uint32_t c[3] = {0, 0, 0};
        c[0] = inode->i_block[slot];
        int m = levels;
        if (c[0] == 0) m = 0;
        for (int j = 0; m == levels && j + 1 < levels; j++) {
            uint32_t v = 0;
            if (ReadBytes((uint64_t)c[j] * block_size + (uint64_t)idx[j] * 4, 4, &v) != 0) { SETERR(-5); return 0; }
            if (v == 0) m = j + 1; else c[j + 1] = v;
        }
        if (m == levels) {
            // every container exists. the lookup said unmapped; never overwrite a live
            // pointer if that lookup lost a read error
            uint32_t cur = 0xFFFFFFFFu;
            uint64_t at = (uint64_t)c[levels - 1] * block_size + (uint64_t)idx[levels - 1] * 4;
            if (ReadBytes(at, 4, &cur) != 0 || cur != 0) { SETERR(-5); return 0; }
            int lk = put_ptr(c[levels - 1], idx[levels - 1], phys32);
            if (lk == 0) SETERR(-5);
            if (lk == 1) un_ptr(c[levels - 1], idx[levels - 1]);
            return lk;
        }
        // allocate the missing containers m..levels-1, then write them bottom-up
        uint32_t nb[3] = {0, 0, 0};
        auto free_new = [&]() { for (int j = m; j < levels; j++) if (nb[j]) { FreeBlock(nb[j]); nb[j] = 0; } };
        for (int j = m; j < levels; j++) {
            uint64_t b = 0;
            if (AllocBlock(hint_group, &b) != 0) { free_new(); SETERR(-28); return 0; }
            if (b > 0xFFFFFFFFull) { FreeBlock(b); free_new(); SETERR(-27); return 0; }
            nb[j] = (uint32_t)b;
        }
        uint8_t* z = (uint8_t*)BAlloc(block_size);
        if (!z) { free_new(); SETERR(-12); return 0; }
        for (int j = levels - 1; j >= m; j--) {
            memset(z, 0, block_size);
            uint32_t child = (j == levels - 1) ? phys32 : nb[j + 1];
            memcpy(z + (size_t)idx[j] * 4, &child, 4);
            if (MetaWriteBytes((uint64_t)nb[j] * block_size, block_size, z) != 0) {
                BFree(z); free_new(); SETERR(-5); return 0;
            }
        }
        BFree(z);
        int lk;
        if (m == 0) { inode->i_block[slot] = nb[0]; lk = 1; }   // published with the inode
        else lk = put_ptr(c[m - 1], idx[m - 1], nb[m]);
        if (lk == 1) {
            sectors_added += (uint32_t)(levels - m) * sectors_per_block;
            for (int j = m; j < levels; j++) un_blk(nb[j]);
            if (m > 0) un_ptr(c[m - 1], idx[m - 1]);
            return 1;
        }
        if (lk == 0) { free_new(); SETERR(-5); return 0; }
        SETERR(-5);
        SerialLogger::Log("[ext4] WriteInodeData: indirect pointer write failed and unreadable; blocks left allocated\r\n");
        return -1;
    };

    // ranges that an extent edit unlinked from the tree: a preallocated window given back, or one
    // dropped so a full inline root could grow. They are freed only after the inode image that no
    // longer maps them has been written, below. Freeing earlier lets another file claim them while the
    // on-disk inode still maps them, and a crash then leaves them claimed twice (e2fsck pass 1B).
    Ext4DropRuns drops;
    drops.n = 0;
    bool ino_landed = false;      // the changed inode image is ON DISK (write-back proved it)

    while (len > 0) {
        uint64_t lg = offset / block_size;
        if (lg > 0xFFFFFFFFull) { SETERR(-27); break; }
        uint32_t logical = (uint32_t)lg;
        uint32_t blk_off = (uint32_t)(offset % block_size);
        uint32_t to_write = block_size - blk_off;
        if (to_write > len) to_write = len;

        // one lookup answers both the mapping and whether the covering extent is unwritten (a
        // preallocated window). A window that is not in the inline root cannot be converted here,
        // because the boundary move only edits the inline root.
        uint32_t ls = 0, elen = 0;
        uint64_t ps = 0;
        bool ext_uninit = false;
        uint32_t hole = 0;
        const int fr = use_extents ? ExtentFind(inode, logical, &ls, &ps, &elen, &ext_uninit, &hole) : 0;
        if (fr < 0) { SETERR(fr); break; }
        bool have = fr && elen;
        if (have && ext_uninit && ((const Ext4ExtentHeader*)inode->i_block)->eh_depth != 0) {
            static uint32_t s_uwref = 0;
            if (s_uwref++ < 8) {
                SerialLogger::Log("[ext4] write into an unwritten extent outside the inline root "
                                  "refused (no leaf conversion yet)\r\n");
            }
            SETERR(-95);                     // EOPNOTSUPP: not silent data loss
            break;
        }
        uint64_t u_ps = have ? ps + (uint64_t)(logical - ls) : 0;
        bool was_unwritten = have && ext_uninit;

        // datapath: append fast path. This block-aligned write lands inside a preallocated
        // (unwritten) window: put the bytes into blocks that are already mapped, THEN move the
        // extent's written/unwritten boundary (dry run first, so a window that cannot take the
        // write is left untouched). No bitmap read/write, no group descriptor, no superblock
        // counter, no extent insert; the boundary change travels in the inode image this call
        // writes back last, i.e. after the bytes. (datapath)
        if (was_unwritten && blk_off == 0 && len >= block_size) {
            uint32_t maxb = len / block_size;
            if (maxb > 32768) maxb = 32768;
            uint32_t pre = logical - ls;
            uint32_t avail = elen - pre;
            uint32_t conv = maxb < avail ? maxb : avail;
            uint64_t wstart = ps + pre;
            if (conv && e4_ext_root_take_written(inode, logical, conv, &wstart, false) == conv) {
                if (WriteBytes(wstart * block_size, conv * block_size, src) != 0) {
                    SETERR(-5);
                    break;
                }
                if (e4_ext_root_take_written(inode, logical, conv, &wstart, true) != conv) {
                    SETERR(-5);
                    break;
                }
                uint32_t bytes = conv * block_size;   // i_blocks was counted at prealloc
                src += bytes;
                offset += bytes;
                len -= bytes;
                total += bytes;
                dirty = true;
                continue;
            }
            // The window cannot take this write: a full inline root with no written neighbour to
            // fold into. Give the window back (collected, freed after the write-back) so no byte
            // lands in blocks the tree still calls unwritten, then allocate normally below.
            uint64_t dphys = 0;
            uint32_t dcount = 0;
            if (!e4_ext_root_drop_unwritten(inode, logical, &dphys, &dcount)) {
                // depth 0 was checked above, so this is a corrupt root: do not write through it.
                SerialLogger::Log("[ext4] WriteInodeData: unwritten extent not convertible\r\n");
                SETERR(-5);
                break;
            }
            if (drops.n < 8) {
                drops.run[drops.n] = dphys;
                drops.cnt[drops.n] = dcount;
                drops.n++;
            } else {
                for (uint32_t j = 0; j < dcount; j++) FreeBlock(dphys + j);   // cannot happen
            }
            const uint32_t drop_sec = dcount * sectors_per_block;
            if (inode->i_blocks_lo >= drop_sec) inode->i_blocks_lo -= drop_sec;
            dirty = true;
            have = false;
            was_unwritten = false;
            u_ps = 0;
            const int hr = ExtentFind(inode, logical, &ls, &ps, &elen, &ext_uninit, &hole);   // it is a hole now
            if (hr != 0) { SETERR(-5); break; }
        }

        uint64_t phys = have ? (ps + (uint64_t)(logical - ls))
                             : (use_extents ? 0 : BlockMapLogical(inode, logical));
        if (phys == E4_MAP_ERR) { SETERR(-5); break; }
        bool fresh = false;
        if (phys == 0) {
            // a block-aligned run of whole unmapped blocks in an extent inode is allocated in one metadata
            // round-trip, one block-layer write and one extent insert. the bytes still
            // land before the extent that reaches them.
            if (use_extents && blk_off == 0 && len >= block_size) {
                uint32_t maxb = len / block_size;
                if (maxb > 32768) maxb = 32768;
                // only up to the next mapped block: a run linked over it gave those blocks two
                // places in the file, and a read found the old one.
                if (maxb > hole) maxb = hole;
                // a write that starts at EOF in a depth-0 file asks for a whole preallocation window.
                // It writes only its own bytes and links the rest as unwritten. The window is only
                // asked for once the file is an appender, that is size >= 2 blocks (the third block or
                // later).
                const uint64_t fsz = inode->i_size_lo | ((uint64_t)inode->i_size_high << 32);
                const Ext4ExtentHeader* rh = (const Ext4ExtentHeader*)inode->i_block;
                // a window is kept on disk after close, so it is sized by the file:
                // none below E4_PREALLOC_MIN blocks (a small file written once costs what it holds),
                // then at most the file's own size, capped at E4_APPEND_PREALLOC. A file therefore
                // never holds more than about twice its size, and a 64-block window only from 256 KiB.
                const uint64_t fsz_blk = (fsz + block_size - 1) / block_size;
                bool prealloc = offset == fsz && maxb <= 8 && fsz_blk >= E4_PREALLOC_MIN &&
                                rh->eh_magic == 0xF30A && rh->eh_depth == 0 &&
                                (uint32_t)rh->eh_entries + 2 <= e4_ext_cap(true, block_size);
                uint32_t win = fsz_blk < E4_APPEND_PREALLOC ? (uint32_t)fsz_blk : E4_APPEND_PREALLOC;
                uint32_t ask = prealloc ? (win > maxb ? win : maxb) : maxb;
                if (ask > hole) ask = hole;
                uint64_t run0 = 0;
                uint32_t got = 0;
                if (AllocBlockRun(hint_group, ask, &run0, &got) == 0 && got) {
                    uint32_t wb_n = got < maxb ? got : maxb;   // blocks this call has bytes for
                    uint32_t tail = got - wb_n;                // preallocated beyond the call
                    uint32_t bytes = wb_n * block_size;
                    e4jbd_drop_range(run0, run0 + got - 1);   // data wins over any stale staged image (journal)
                    bool wrote = WriteBytes(run0 * block_size, bytes, src) == 0;
                    if (wrote && ExtentInsert(inode, ino, logical, run0, wb_n, &drops) == 0) {
                        uint32_t linked_tail = 0;
                        if (tail) {
                            if (e4_ext_root_add_unwritten(inode, logical + wb_n, run0 + wb_n, tail)) {
                                linked_tail = tail;
                                sectors_added += tail * sectors_per_block;
                            } else {
                                for (uint32_t j = 0; j < tail; j++) FreeBlock(run0 + wb_n + j);
                            }
                        }
                        for (uint32_t j = 0; j < wb_n + linked_tail; j++) un_blk((uint32_t)(run0 + j));
                        sectors_added += wb_n * sectors_per_block;
                        src += bytes;
                        offset += bytes;
                        len -= bytes;
                        total += bytes;
                        dirty = true;
                        continue;
                    }
                    SETERR(-5);               // never linked: free the run again
                    for (uint32_t j = 0; j < got; j++) FreeBlock(run0 + j);
                    break;
                }
            }
            // unmapped logical block - must allocate and LINK it
            if (AllocBlock(hint_group, &phys) != 0) { SETERR(-28); break; }
            if (phys > 0xFFFFFFFFull) { FreeBlock(phys); SETERR(-27); break; }
            fresh = true;
        }

        // the bytes first; a fresh block written only partially starts from zeros,
        // not stale disk contents
        e4jbd_drop_range(phys, phys);   // a data write supersedes any stale staged metadata image
        bool ok;
        if (blk_off != 0 || to_write != block_size) {
            // partial block - read-modify-write
            uint8_t* tmp = (uint8_t*)BAlloc(block_size);
            if (!tmp) { ok = false; SETERR(-12); }
            else {
                // datapath: a preallocated block has no data of ours in it, so its tail
                // starts from zeros, not from stale disk contents (same reason as `fresh`).
                if (fresh || was_unwritten) { memset(tmp, 0, block_size); ok = true; }
                else {
                    // a DATA block: the device's bytes (through the data cache), never the
                    // overlay; the stale-staged-image rule above. (journal)
                    const uint64_t off = phys * block_size;
                    ok = DmaSafe(tmp, block_size);
                    if (ok) {
                        int dr = dc_on(block_size) ? DataCacheRead(off, block_size, tmp) : 1;
                        ok = (dr == 0) || (dr == 1 && DevRead(off, block_size, tmp) == 0);
                    }
                }
                if (ok) {
                    memcpy(tmp + blk_off, src, to_write);
                    ok = WriteBytes(phys * block_size, block_size, tmp) == 0;
                }
                BFree(tmp);
            }
        } else {
            ok = WriteBytes(phys * block_size, to_write, src) == 0;
        }
        if (!ok) {
            if (!w_err) SETERR(-5);
            if (fresh) FreeBlock(phys);      // never linked: nothing can reach it
            break;
        }
        if (was_unwritten) {
            // the bytes for this block are in place; now it may be called readable. if the root
            // has no room to split it off, fail the write rather than leave data behind a
            // still-unwritten block (a read there would return zeros).
            uint64_t w2 = u_ps;
            if (e4_ext_root_take_written(inode, logical, 1, &w2, true) != 1) {
                SETERR(-5);
                break;
            }
            dirty = true;
        }
        if (fresh) {
            int lk;
            if (use_extents) {
                // the bytes are already there; link them into the extent tree. on
                // failure the block is unreachable, so free it again.
                lk = ExtentInsert(inode, ino, logical, phys, 1, &drops) == 0 ? 1 : 0;
                if (lk == 0) FreeBlock(phys);
            } else {
                lk = link_block(logical, (uint32_t)phys);
                if (lk == 0) { FreeBlock(phys); break; }   // couldn't wire it in: release it
                if (lk < 0) break;                          // unknown: leave it allocated
            }
            if (lk == 0) break;
            sectors_added += sectors_per_block;
            un_blk((uint32_t)phys);
            dirty = true;
        }

        src += to_write;
        offset += to_write;
        len -= to_write;
        total += to_write;
    }

    // update size if needed
    uint64_t new_size = offset;
    uint64_t old_size = inode->i_size_lo |
                        ((uint64_t)inode->i_size_high << 32);
    if (new_size > old_size) {
        inode->i_size_lo = (uint32_t)(new_size & 0xFFFFFFFF);
        inode->i_size_high = (uint32_t)(new_size >> 32);
        dirty = true;
    }

    // account newly allocated sectors and stamp mtime
    if (sectors_added > 0) {
        inode->i_blocks_lo += sectors_added;
        dirty = true;
    }
    if (total > 0) {
        inode->i_mtime = e4_now_secs();
        dirty = true;
    }

    // write the inode back if anything changed
    if (dirty) {
        uint64_t blk;
        uint32_t off;
        if (GetInodeBlock(ino, &blk, &off) == 0) {
            const uint32_t isz = inode_size;
            const uint64_t iat = blk * block_size + off;
            // full-size read-modify-write image (the struct covers only the
            // first 160 bytes of a 256-byte inode; the checksum covers all of
            // it). the read-back undo below compares against this image.
            uint8_t img[256];
            bool ok_img = isz <= sizeof(img);
            if (ok_img && FreshTake(ino)) memset(img, 0, isz);   // a new inode (CreateFileWithData)
            else ok_img = ok_img && ReadBytes(iat, isz, img) == 0;
            if (ok_img) {
                memcpy(img, inode, sizeof(Ext4Inode) < isz ? sizeof(Ext4Inode) : isz);
                OrphanLink(ino, img);
                InodeCsumSetBytes(img, isz, ino, inode->i_generation);
            }
            bool wrote = ok_img && MetaWriteBytes(iat, isz, img) == 0;
            if (wrote) ino_landed = true;   // datapath: the dropped runs may be freed (below)
            InodeCacheWritten(ino);   // dropped even on failure: the old record is just a miss
            if (!wrote) {
                // the inode write may not have landed, so read it back. new image means it landed; old means undo
                // the pointer words and free the linked blocks. anything else leaves the blocks allocated.
                uint8_t back[256];
                bool rd = isz <= sizeof(back) && ReadBytes(iat, isz, back) == 0;
                uint8_t orig_img[256];
                if (rd) {
                    memcpy(orig_img, img, isz);
                    memcpy(orig_img, &orig, sizeof(Ext4Inode) < isz ? sizeof(Ext4Inode) : isz);
                    InodeCsumSetBytes(orig_img, isz, ino, orig.i_generation);   // the pre-call image
                }
                if (rd && memcmp(back, img, isz) == 0) {
                    // landed
                    ino_landed = true;
                } else if (rd && memcmp(back, orig_img, isz) == 0 && !un.over) {
                    bool undone = true;
                    for (uint32_t u = un.np; u > 0 && undone; u--)
                        undone = put_ptr(un.pc[u - 1], un.pi[u - 1], 0) == 1;
                    if (undone) for (uint32_t u = 0; u < un.nb; u++)
                        for (uint32_t j = 0; j < un.rn[u]; j++) FreeBlock((uint64_t)un.r0[u] + j);
                    else SerialLogger::Log("[ext4] WriteInodeData: undo write failed; blocks left allocated\r\n");
                    *inode = orig;
                    total = 0;
                    SETERR(-5);
                    return -1;
                } else {
                    SerialLogger::Log("[ext4] WriteInodeData: inode write-back failed and unverifiable\r\n");
                    SETERR(-5);
                }
            }
        }
    }

    // the runs this call unlinked are freed only once the inode image without them has landed.
    // On the undo path `*inode = orig` puts the windows back, so the undo does not free them:
    // it frees only what this call allocated. If nothing provably landed, the blocks stay
    // allocated. A leak is safer than a block that is both linked and free.
    if (drops.n) {
        if (ino_landed) {
            for (uint32_t p = 0; p < drops.n; p++)
                for (uint32_t j = 0; j < drops.cnt[p]; j++) FreeBlock(drops.run[p] + j);
        } else {
            SerialLogger::Log("[ext4] WriteInodeData: dropped window not freed "
                              "(inode write-back unproved)\r\n");
        }
    }

    // if we couldn't write everything the caller asked for, surface an error
    // unless we made partial progress (which we report as the byte count).
    //
    if (total == 0 && len > 0) return -1;
    return (int)total;
}

//  directory operations

// does this block look like an htree (dx) block? The root's ".." covers the rest of the block and
// is followed by a dx_root_info (info_length 8); an index node's whole block is one fake dirent
// {inode=0, rec_len=block_size, name_len=0, file_type=0}. A linear dirent block never has both
// rec_len==block_size and file_type==0 (a deleted entry keeps its old file_type), and a fresh
// linear block 0 has a zeroed slack where the dx_root_info would be (info_length 0).
static bool e4_dir_block_is_dx(const uint8_t* b, uint32_t bs, uint64_t logical) {
    if (!b || bs < 32 || bs > 32768) return false;   // rec_len is u16; >32K handled linearly
    auto rd16 = [](const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); };
    auto rd32 = [](const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                                              ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); };
    const uint32_t ino0 = rd32(b);
    const uint16_t rec0 = rd16(b + 4);
    const uint8_t nl0 = b[6], ft0 = b[7];
    if (logical == 0 && ino0 != 0 && rec0 == 12 && nl0 == 1 && b[8] == '.') {
        const uint8_t* d = b + 12;
        const uint32_t ino1 = rd32(d);
        const uint16_t rec1 = rd16(d + 4);
        const uint8_t nl1 = d[6];
        if (ino1 != 0 && nl1 == 2 && d[8] == '.' && d[9] == '.' &&
            (uint32_t)rec1 == bs - 12) {
            // dx_root_info at +24: reserved_zero=0, hash_version, info_length=8, indirect_levels
            if (rd32(b + 24) == 0 && b[29] == 8 && b[30] <= 5) return true;
        }
    }
    if (ino0 == 0 && nl0 == 0 && ft0 == 0 && (uint32_t)rec0 == bs) return true;   // dx_node
    return false;
}

int Ext4Vol::DirLookup(Ext4Inode* dir_inode, const char* name,
                     uint32_t* ino_out, Ext4DirSlot* slot_out) {
    // a null dir inode dereferences below; reject defensively so no caller can
    // turn a bad path into a null-deref crash.
    if (!dir_inode) return -1;
    uint64_t dir_size = dir_inode->i_size_lo |
                        ((uint64_t)dir_inode->i_size_high << 32);
    int name_len = e4_slen(name);

    uint8_t* buf = (uint8_t*)BAlloc(block_size);
    if (!buf) return -1;

    uint64_t pos = 0;
    while (pos < dir_size) {
        uint32_t logical = (uint32_t)(pos / block_size);
        bool use_extents = (dir_inode->i_flags & EXT4_EXTENTS_FL) != 0;
        uint64_t phys = use_extents
                        ? ExtentLogicalToPhysical(dir_inode, logical)
                        : BlockMapLogical(dir_inode, logical);
        if (phys == 0) { pos += block_size; continue; }
        if (ReadBlock(phys, buf) != 0) { BFree(buf); return -5; }   // not "no such name"

        uint32_t off = 0;
        uint32_t prev = E4_DIRSLOT_NONE;
        while (off < block_size) {
            Ext4DirEntry2* de = (Ext4DirEntry2*)(buf + off);
            // validate the on-disk rec_len BEFORE trusting it to advance: a
            // dirent header is 8 bytes, the record must fit the rest of the
            // block, and the name must fit inside the record. a corrupt rec_len
            // would otherwise OOB-read and either loop forever or desync the
            // walk. stop the walk on any violation.
            if (de->rec_len < 8 || off + de->rec_len > block_size ||
                (uint32_t)8 + de->name_len > de->rec_len) { BFree(buf); return -5; }   // corrupt record: an error, never a short listing
            // (no 0xDE tail break here: the tail has inode 0, so it can never match, and the
            // extra compare per dirent measurably slowed a big-directory lookup.)
            if (de->inode != 0 && de->name_len == name_len &&
                e4_seqn(de->name, name, name_len)) {
                *ino_out = de->inode;
                if (slot_out) { slot_out->phys = phys; slot_out->off = off; slot_out->prev = prev; }
                BFree(buf);
                return 0;
            }
            if (slot_out) prev = off;   // only Unlink asks for the slot; keep the hot path lean
            off += de->rec_len;
        }
        pos += block_size;
    }

    BFree(buf);
    return -1;  // not found
}

int Ext4Vol::DirAddEntry(uint32_t dir_ino, uint32_t new_ino,
                       const char* name, uint8_t file_type,
                       uint32_t* existing_out) {
    // shared inode: an open dir fd (or a sibling mutation) must see this one
    // object, not a private copy that gets written back wholesale.
    E4DirGuard dg(this, dir_ino);   // locks this directory's entry array
    E4InoGuard ig(this, dir_ino);   // locks this directory's size and extent tree
    Ext4InodeEnt* dent = ic_acquire(dir_ino);
    if (!dent) return -1;
    auto drop = [&]() { if (dent) { ic_release(dent); dent = nullptr; } };
    // an htree directory becomes linear before we touch it (see DirClearIndex)
    DirClearIndex(dir_ino, dent);
    // works on a private copy and publishes it with the generation bump, so readers that hold
    // no lock never see a half-updated extent header or size.
    Ext4Inode work;
    e4_snapshot(dent, &work);
    Ext4Inode* dp = &work;

    uint64_t dir_size = dp->i_size_lo |
                        ((uint64_t)dp->i_size_high << 32);
    int name_len = e4_slen(name);
    uint16_t needed = (uint16_t)(8 + name_len + 3) & ~3;  // align to 4

    uint8_t* buf = (uint8_t*)BAlloc(block_size);
    if (!buf) { drop(); return -1; }

    // the existence check has to see the whole directory before anything is inserted. A name
    // further on (a later block, or later in the same block) must not be missed, because the
    // syscall layer takes -17 from create as 'it exists'. So the first free slot is only
    // remembered, and the insert happens after the scan.
    uint64_t pos = 0;
    uint64_t slot_phys = 0;      // the first block with room (0 = none yet)
    uint32_t slot_off = 0;
    bool slot_reuse = false;     // a deleted entry big enough (else: split a live entry's slack)
    while (pos < dir_size) {
        uint32_t logical = (uint32_t)(pos / block_size);
        bool use_extents = (dp->i_flags & EXT4_EXTENTS_FL) != 0;
        uint64_t phys = use_extents
                        ? ExtentLogicalToPhysical(dp, logical)
                        : BlockMapLogical(dp, logical);
        if (phys == 0) { pos += block_size; continue; }
        if (ReadBlock(phys, buf) != 0) { BFree(buf); drop(); return -5; }   // the name may be in it
        // never insert into / split / reuse a dx (htree) block: its slack is the index and it ends
        // with a dx_tail, not the 12-byte dirent tail. skip it and use a leaf or append.
        if (e4_dir_block_is_dx(buf, block_size, logical)) { pos += block_size; continue; }

        uint32_t off = 0;
        while (off < block_size) {
            Ext4DirEntry2* de = (Ext4DirEntry2*)(buf + off);
            // validate the on-disk rec_len before using it (header is 8 bytes,
            // record fits the block, name fits the record). without this a
            // corrupt rec_len makes `slack` underflow and the split path writes
            // an entry out of bounds. stop the walk on violation.
            if (de->rec_len < 8 || off + de->rec_len > block_size ||
                (uint32_t)8 + de->name_len > de->rec_len) break;
            // metadata_csum blocks end with a fake dirent (file_type 0xDE) that
            // holds the checksum: never reuse or split it as a live entry.
            if (de->file_type == 0xDE) break;

            // the name is already here: this is EEXIST, not a slot to fill. the caller (create)
            // can then open the existing ino instead of inserting a duplicate. it also lets a
            // create fuse its existence check into this single directory pass.
            if (de->inode != 0 && de->name_len == (uint8_t)name_len &&
                e4_seqn(de->name, name, name_len)) {
                if (existing_out) *existing_out = de->inode;
                BFree(buf);
                drop();
                return -17;
            }

            if (!slot_phys) {
                uint16_t actual = (uint16_t)(8 + de->name_len + 3) & ~3;
                // `actual` rounds up; if it overruns the record there is no usable
                // slack here - skip this entry rather than underflow.
                uint16_t slack = (actual <= de->rec_len)
                                 ? (uint16_t)(de->rec_len - actual) : 0;
                if (de->inode == 0 && de->rec_len >= needed) {
                    slot_phys = phys; slot_off = off; slot_reuse = true;
                } else if (de->inode != 0 && slack >= needed) {
                    slot_phys = phys; slot_off = off; slot_reuse = false;
                }
            }
            off += de->rec_len;
        }
        pos += block_size;
    }

    if (slot_phys) {
        // the directory lock is held across the scan, so the remembered slot is still what it was;
        // the block is read again because `buf` now holds the last block scanned.
        if (ReadBlock(slot_phys, buf) != 0) { BFree(buf); drop(); return -1; }
        Ext4DirEntry2* de = (Ext4DirEntry2*)(buf + slot_off);
        if (slot_reuse) {
            // reuse deleted entry
            de->inode = new_ino;
            de->name_len = (uint8_t)name_len;
            de->file_type = file_type;
            memcpy(de->name, name, name_len);
        } else {
            // split this entry
            uint16_t actual = (uint16_t)(8 + de->name_len + 3) & ~3;
            uint16_t slack = (uint16_t)(de->rec_len - actual);
            de->rec_len = actual;
            Ext4DirEntry2* ne = (Ext4DirEntry2*)(buf + slot_off + actual);
            ne->inode = new_ino;
            ne->rec_len = slack;
            ne->name_len = (uint8_t)name_len;
            ne->file_type = file_type;
            memcpy(ne->name, name, name_len);
        }
        DirBlockCsumSet(buf, dir_ino, dp->i_generation);
        int wr = WriteBlock(slot_phys, buf);
        BFree(buf);
        if (wr == 0) e4_publish(dent, nullptr);   // dir gen bump
        drop();
        return wr == 0 ? 0 : -1;
    }

    // no existing block has room - extend the directory with a new block whose
    // single entry spans the whole block, then write our dirent there.
    bool use_extents = (dp->i_flags & EXT4_EXTENTS_FL) != 0;

    // build the new directory block: one entry covering the whole usable block.
    // reuse `buf` (block-sized) as the staging buffer.
    memset(buf, 0, block_size);
    Ext4DirEntry2* nd = (Ext4DirEntry2*)buf;
    nd->inode = new_ino;
    // stop before the checksum tail (see DirTailBytes); a whole-block rec_len
    // swallows it and e2fsck then sees a block with no checksum.
    nd->rec_len = (uint16_t)(block_size - DirTailBytes());
    nd->name_len = (uint8_t)name_len;
    nd->file_type = file_type;
    memcpy(nd->name, name, name_len);

    if (!use_extents) {
        // classic block-map directory: append the block via WriteInodeData,
        // which allocates + links it into the block map, grows i_size, updates
        // i_blocks/i_mtime, and persists the inode.
        DirBlockCsumSet(buf, dir_ino, dp->i_generation);
        int w = WriteInodeData(dp, dir_ino, dir_size,
                               block_size, buf, nullptr);
        BFree(buf);
        if (w != (int)block_size) {
            SerialLogger::Log("[ext4] DirAddEntry: block-map extend failed\r\n");
            drop();
            return -1;
        }
        e4_publish(dent, &work);
        drop();
        return 0;
    }

    // extent directory: append one block at the logical index past the end. ExtentInsert
    // merges into a preceding extent, takes a free inline slot, or grows the inline root
    // into a leaf block, so a directory can continue past 4 blocks at 1 KiB.
    uint64_t new_blk = 0;
    uint32_t grp = (dir_ino - 1) / inodes_per_group;
    if (AllocBlock(grp, &new_blk) != 0) {
        BFree(buf);
        drop();
        return -1;
    }

    // write the prepared dirent block to the freshly allocated block
    DirBlockCsumSet(buf, dir_ino, dp->i_generation);
    if (WriteBlock(new_blk, buf) != 0) {
        FreeBlock(new_blk);
        BFree(buf);
        drop();
        return -1;
    }
    BFree(buf);

    if (ExtentInsert(dp, dir_ino, (uint32_t)(dir_size / block_size), new_blk) != 0) {
        FreeBlock(new_blk);   // the entry's block is unreachable without the map
        drop();
        return -1;
    }

    // grow size, account the block, stamp mtime, persist inode
    uint64_t nsz = dir_size + block_size;
    dp->i_size_lo = (uint32_t)(nsz & 0xFFFFFFFF);
    dp->i_size_high = (uint32_t)(nsz >> 32);
    dp->i_blocks_lo += block_size / 512;
    dp->i_mtime = e4_now_secs();

    inode_write_back(dir_ino, dp);
    e4_publish(dent, &work);
    drop();
    return 0;
}

int Ext4Vol::DirRemoveEntry(uint32_t dir_ino, const char* name) {
    // shared inode (see DirAddEntry); the walk only reads the block map.
    E4DirGuard dg(this, dir_ino);   // locks this directory's entry array
    E4InoGuard ig(this, dir_ino);   // the dir's size/map are read from the shared entry; DIR -> INO order
    Ext4InodeEnt* dent = ic_acquire(dir_ino);
    if (!dent) return -1;
    auto drop = [&]() { if (dent) { ic_release(dent); dent = nullptr; } };
    DirClearIndex(dir_ino, dent);   // linear before we touch it
    Ext4Inode* dp = &dent->inode;

    uint64_t dir_size = dp->i_size_lo |
                        ((uint64_t)dp->i_size_high << 32);
    int name_len = e4_slen(name);

    uint8_t* buf = (uint8_t*)BAlloc(block_size);
    if (!buf) { drop(); return -1; }

    uint64_t pos = 0;
    while (pos < dir_size) {
        uint32_t logical = (uint32_t)(pos / block_size);
        bool use_extents = (dp->i_flags & EXT4_EXTENTS_FL) != 0;
        uint64_t phys = use_extents
                        ? ExtentLogicalToPhysical(dp, logical)
                        : BlockMapLogical(dp, logical);
        if (phys == 0) { pos += block_size; continue; }
        if (ReadBlock(phys, buf) != 0) { BFree(buf); drop(); return -5; }
        if (e4_dir_block_is_dx(buf, block_size, logical)) { pos += block_size; continue; }

        Ext4DirEntry2* prev = nullptr;
        uint32_t off = 0;
        while (off < block_size) {
            Ext4DirEntry2* de = (Ext4DirEntry2*)(buf + off);
            // validate rec_len before trusting it (header 8 bytes, fits the
            // block, name fits the record). a corrupt rec_len would OOB-read /
            // desync the walk, and coalescing prev->rec_len += de->rec_len on
            // garbage would write a bogus length back to disk.
            if (de->rec_len < 8 || off + de->rec_len > block_size ||
                (uint32_t)8 + de->name_len > de->rec_len) break;
            if (de->file_type == 0xDE) break;   // metadata_csum tail, not an entry

            if (de->inode != 0 && de->name_len == name_len &&
                e4_seqn(de->name, name, name_len)) {
                if (prev) {
                    prev->rec_len += de->rec_len;
                } else {
                    de->inode = 0;
                }
                DirBlockCsumSet(buf, dir_ino, dp->i_generation);
                int wr = WriteBlock(phys, buf);
                BFree(buf);
                if (wr == 0) e4_publish(dent, nullptr);   // dir gen bump
                drop();
                return wr == 0 ? 0 : -1;
            }
            prev = de;
            off += de->rec_len;
        }
        pos += block_size;
    }

    BFree(buf);
    drop();
    return -1;
}

// remove the entry at a slot a DirLookup just returned, without scanning the directory again.
// the caller holds this directory's DIR lock across the lookup (Unlink does), so the slot is
// stable; the block is re-read (normally a cache hit) and the same coalescing DirRemoveEntry does
// is applied: fold the record into its predecessor, or zero its inode when it is first.
int Ext4Vol::DirRemoveAt(uint32_t dir_ino, const Ext4DirSlot* slot) {
    if (!slot) return -1;
    E4DirGuard dg(this, dir_ino);
    E4InoGuard ig(this, dir_ino);
    Ext4InodeEnt* dent = ic_acquire(dir_ino);
    if (!dent) return -1;
    DirClearIndex(dir_ino, dent);   // linear before we touch it
    Ext4Inode work;
    e4_snapshot(dent, &work);
    uint8_t* buf = (uint8_t*)BAlloc(block_size);
    if (!buf) { ic_release(dent); return -1; }
    int rc = -1;
    if (ReadBlock(slot->phys, buf) == 0 && slot->off + 8 <= block_size &&
        !e4_dir_block_is_dx(buf, block_size, 1)) {   // never patch an htree node in place
        Ext4DirEntry2* de = (Ext4DirEntry2*)(buf + slot->off);
        if (de->rec_len >= 8 && slot->off + de->rec_len <= block_size) {
            if (slot->prev != E4_DIRSLOT_NONE && slot->prev + 8 <= block_size) {
                Ext4DirEntry2* prev = (Ext4DirEntry2*)(buf + slot->prev);
                prev->rec_len = (uint16_t)(prev->rec_len + de->rec_len);
            } else {
                de->inode = 0;
            }
            DirBlockCsumSet(buf, dir_ino, work.i_generation);
            rc = WriteBlock(slot->phys, buf) == 0 ? 0 : -1;
        }
    }
    BFree(buf);
    if (rc == 0) e4_publish(dent, nullptr);   // dir gen bump
    ic_release(dent);
    return rc;
}

// is the directory empty (only "." and "..")? scans the dirent blocks and stops at the first real
// entry; it never reads a child inode. Rmdir used ListDir for this, which re-walked the path and
// read every child inode just to find out it was non-empty.
bool Ext4Vol::DirIsEmpty(uint32_t dir_ino, const Ext4Inode* dir) {
    (void)dir_ino;
    if (!dir) return false;
    Ext4Inode d = *dir;
    uint64_t dir_size = d.i_size_lo | ((uint64_t)d.i_size_high << 32);
    const bool use_extents = (d.i_flags & EXT4_EXTENTS_FL) != 0;
    uint8_t* buf = (uint8_t*)BAlloc(block_size);
    if (!buf) return false;
    bool empty = true;
    for (uint64_t pos = 0; pos < dir_size && empty; pos += block_size) {
        uint32_t logical = (uint32_t)(pos / block_size);
        uint64_t phys = use_extents ? ExtentLogicalToPhysical(&d, logical)
                                    : BlockMapLogical(&d, logical);
        if (phys == 0) continue;
        if (ReadBlock(phys, buf) != 0) { empty = false; break; }   // unknown is not empty
        uint32_t off = 0;
        while (off < block_size) {
            Ext4DirEntry2* de = (Ext4DirEntry2*)(buf + off);
            if (de->rec_len < 8 || off + de->rec_len > block_size ||
                (uint32_t)8 + de->name_len > de->rec_len) break;
            if (de->file_type == 0xDE) break;
            if (de->inode != 0) {
                bool dot = (de->name_len == 1 && de->name[0] == '.');
                bool dotdot = (de->name_len == 2 && de->name[0] == '.' && de->name[1] == '.');
                if (!dot && !dotdot) { empty = false; break; }
            }
            off += de->rec_len;
        }
    }
    BFree(buf);
    return empty;
}

// a namespace change must not touch an htree (dx) index, or Linux hides every name and e2fsck aborts.
// This driver writes directories linearly, so an indexed directory is first converted to linear
// blocks. The dx_root becomes a plain '.' and '..' block, each dx_node becomes one free dirent block,
// and EXT4_INDEX_FL is cleared before the inode is written back.
void Ext4Vol::DirClearIndex(uint32_t dir_ino, Ext4InodeEnt* e) {
    if (!e) return;
    Ext4Inode copy;
    bool was = false;
    {
        e4_lock_init();
        SpinLockCpuGuard g(g_ext4_fd_lock);
        SpinLockCpuGuard mg(g_ext4_lock);
        if (e->inode.i_flags & EXT4_INDEX_FL) {
            e->inode.i_flags &= ~(uint32_t)EXT4_INDEX_FL;
            e->gen++;
            was = true;
        }
        copy = e->inode;
    }
    if (!was) return;

    const uint64_t dsz = copy.i_size_lo | ((uint64_t)copy.i_size_high << 32);
    const bool ext = (copy.i_flags & EXT4_EXTENTS_FL) != 0;
    const uint32_t tail = DirTailBytes();
    uint8_t* buf = (uint8_t*)BAlloc(block_size);
    if (buf) {
        for (uint64_t pos = 0; pos < dsz; pos += block_size) {
            uint32_t logical = (uint32_t)(pos / block_size);
            uint64_t phys = ext ? ExtentLogicalToPhysical(&copy, logical)
                                : BlockMapLogical(&copy, logical);
            if (phys == 0) continue;
            if (ReadBlock(phys, buf) != 0) continue;
            if (!e4_dir_block_is_dx(buf, block_size, logical)) continue;
            if (logical == 0) {
                // keep "." and ".."; make ".." a valid linear record and drop the index bytes
                Ext4DirEntry2* dotdot = (Ext4DirEntry2*)(buf + 12);
                dotdot->rec_len = (uint16_t)(block_size - 12 - tail);
                if (block_size > 24 + tail) memset(buf + 24, 0, block_size - 24 - tail);
            } else {
                // dx_node -> one free dirent covering the usable block (no names live here)
                uint32_t usable = block_size - tail;
                memset(buf, 0, usable);
                Ext4DirEntry2* de = (Ext4DirEntry2*)buf;
                de->inode = 0;
                de->rec_len = (uint16_t)usable;
                de->name_len = 0;
                de->file_type = 0;
            }
            // DirBlockCsumSet writes rec_len/name/type/checksum into the last 12 bytes but leaves
            // the tail's inode word alone; a converted block still carries the old dx bytes there,
            // so zero the tail region (e2fsck read a non-zero inode as a zero-length dirent).
            if (tail) memset(buf + block_size - tail, 0, tail);
            DirBlockCsumSet(buf, dir_ino, copy.i_generation);
            WriteBlock(phys, buf);
        }
        BFree(buf);
    }
    inode_write_back(dir_ino, &copy);
    static uint32_t s_logged = 0;
    if (s_logged++ < 8) {
        SerialLogger::Log("[ext4] dir ino=");
        SerialLogger::LogDec((int)dir_ino);
        SerialLogger::Log(" was htree-indexed; de-indexed to linear\r\n");
    }
}

// re-points an existing entry of dir_ino at new_ino. It serves a rename over an existing
// target and the '..' fix-up of a moved directory. The entry keeps its place in the block,
// so a reader sees either the old inode or the new one, never neither. ftype 0xFF keeps the
// old file_type. Returns 0, or -2 when the name is not there.
int Ext4Vol::DirSetEntry(uint32_t dir_ino, const char* name, uint32_t new_ino,
                      uint8_t ftype, uint32_t* old_ino) {
    E4DirGuard dg(this, dir_ino);   // locks this directory's entry array
    E4InoGuard ig(this, dir_ino);   // locks this directory's size and extent tree
    Ext4InodeEnt* dent = ic_acquire(dir_ino);
    if (!dent) return -5;
    DirClearIndex(dir_ino, dent);   // linear before we touch it
    Ext4Inode work;
    e4_snapshot(dent, &work);
    uint64_t dir_size = work.i_size_lo | ((uint64_t)work.i_size_high << 32);
    int name_len = e4_slen(name);
    uint8_t* buf = (uint8_t*)BAlloc(block_size);
    if (!buf) { ic_release(dent); return -12; }
    bool use_extents = (work.i_flags & EXT4_EXTENTS_FL) != 0;
    int rc = -2;
    for (uint64_t pos = 0; pos < dir_size && rc == -2; pos += block_size) {
        uint32_t logical = (uint32_t)(pos / block_size);
        uint64_t phys = use_extents ? ExtentLogicalToPhysical(&work, logical)
                                    : BlockMapLogical(&work, logical);
        if (phys == 0) continue;
        if (ReadBlock(phys, buf) != 0) { rc = -5; break; }
        if (e4_dir_block_is_dx(buf, block_size, logical)) continue;
        uint32_t off = 0;
        while (off < block_size) {
            Ext4DirEntry2* de = (Ext4DirEntry2*)(buf + off);
            if (de->rec_len < 8 || off + de->rec_len > block_size ||
                (uint32_t)8 + de->name_len > de->rec_len) break;
            if (de->file_type == 0xDE) break;   // metadata_csum tail, not an entry
            if (de->inode != 0 && de->name_len == name_len && e4_seqn(de->name, name, name_len)) {
                if (old_ino) *old_ino = de->inode;
                de->inode = new_ino;
                if (ftype != 0xFF) de->file_type = ftype;
                DirBlockCsumSet(buf, dir_ino, work.i_generation);
                rc = WriteBlock(phys, buf) == 0 ? 0 : -5;
                break;
            }
            off += de->rec_len;
        }
    }
    BFree(buf);
    if (rc == 0) e4_publish(dent, nullptr);   // dir gen bump
    ic_release(dent);
    return rc;
}

// adds delta to an inode's link count in the shared cache, then writes it back to disk
// with no lock held. Used for the link count of a directory's parent.
void Ext4Vol::AdjustLinks(uint32_t ino, int delta) {
    // the link count is part of the inode image, so this takes that inode's lock. A namespace
    // op that already holds the token gets here, and taking the token before the inode lock is
    // the legal order.
    E4InoGuard ig(this, ino);
    Ext4InodeEnt* e = ic_acquire(ino);
    if (!e) return;
    Ext4Inode copy;
    e4_snapshot(e, &copy);
    int nl = (int)copy.i_links_count + delta;
    copy.i_links_count = (uint16_t)(nl < 0 ? 0 : nl);
    copy.i_ctime = e4_now_secs();
    copy.i_mtime = copy.i_ctime;
    e4_publish(e, &copy);
    inode_write_back(ino, &copy);
    ic_release(e);
}

//  path walking

// a single component over 255 bytes is ENAMETOOLONG, never cut to its first 255 bytes
static bool e4_name_too_long(const char* path) {
    if (!path) return false;
    int n = 0;
    for (const char* p = path; ; p++) {
        if (*p == '/' || *p == 0) {
            if (n > EXT4_NAME_LEN) return true;
            n = 0;
            if (*p == 0) return false;
        } else n++;
    }
}

int Ext4Vol::PathWalk(const char* path, uint32_t* ino_out) {
    if (!mounted) return -19;   // sup #7: ENODEV before any inode read
    if (!path || path[0] != '/') return -1;

    uint32_t cur_ino = EXT4_ROOT_INO;
    Ext4Inode cur;
    if (ReadInode(cur_ino, &cur) != 0) return -1;

    const char* p = path + 1;  // skip leading '/'
    if (*p == 0) {
        *ino_out = cur_ino;
        return 0;
    }

    while (*p) {
        // skip slashes
        while (*p == '/') p++;
        if (*p == 0) break;

        // extract component: an over-long one is ENAMETOOLONG, never cut
        char component[EXT4_NAME_LEN + 1];
        int ci = 0;
        while (*p && *p != '/') {
            if (ci < EXT4_NAME_LEN) component[ci] = *p;
            ci++;
            p++;
        }
        if (ci > EXT4_NAME_LEN) return -36;
        component[ci] = 0;

        // current must be a directory
        if ((cur.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) return -1;

        // handle symlinks
        if ((cur.i_mode & EXT4_S_IFMT) == EXT4_S_IFLNK) {
            // simplified: skip symlink resolution in path walk
        }

        // the dirent scan must not overlap another mutator's in-place split of the same directory block,
        // or it can desync on a torn rec_len and miss an entry. take the directory lock around read and
        // scan, never across the next component. in global-token mode the walk stays lock-free.
        uint32_t child_ino;
        int look;
        if (LK->g_e4_mc) {
            E4DirGuard dg(this, cur_ino);
            if (ReadInode(cur_ino, &cur) != 0) return -1;   // re-read under the lock: size/map match the scan
            if ((cur.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) return -1;
            look = DirLookup(&cur, component, &child_ino);
        } else {
            look = DirLookup(&cur, component, &child_ino);
        }
        if (look != 0) return -1;

        cur_ino = child_ino;
        if (ReadInode(cur_ino, &cur) != 0) return -1;
    }

    *ino_out = cur_ino;
    return 0;
}

void Ext4Vol::SplitPath(const char* path, char* parent, char* basename) {
    int len = e4_slen(path);
    // find last '/'
    int last_slash = -1;
    for (int i = len - 1; i >= 0; i--) {
        if (path[i] == '/') { last_slash = i; break; }
    }

    if (last_slash <= 0) {
        parent[0] = '/';
        parent[1] = 0;
        e4_scpy(basename, (last_slash == 0) ? path + 1 : path, EXT4_NAME_LEN + 1);
    } else {
        // copy parent
        for (int i = 0; i < last_slash; i++)
            parent[i] = path[i];
        parent[last_slash] = 0;
        e4_scpy(basename, path + last_slash + 1, EXT4_NAME_LEN + 1);
    }
}

int Ext4Vol::LookupInode(const char* path, uint32_t* ino_out) {
    if (!mounted) return -1;
    return PathWalk(path, ino_out);
}

int Ext4Vol::ReadInodeByPath(const char* path, Ext4Inode* out) {
    uint32_t ino;
    if (LookupInode(path, &ino) != 0) return -1;
    return ReadInode(ino, out);
}

//  block / inode allocation (simplified bitmap-based)

int Ext4Vol::AllocBlock(uint32_t hint_group, uint64_t* block_out) {
    // TEST ONLY: a fault-injected ENOSPC at a chosen allocation point (see SetAllocFail).
    if (e4_alloc_should_fail()) return -1;
    // the group lock is taken on the group that is actually changed, inside the scan. The hint is only
    // a starting point. The group and superblock guards replace the global writer token, so writers
    // allocating in different groups do not wait on each other. With kurono.ext4.mc=global the guards
    // take the token instead, which gives the single-writer behaviour.
    uint8_t* bmp = (uint8_t*)BAlloc(block_size);
    if (!bmp) return -1;
    const uint64_t total_blocks = sb.s_blocks_count_lo |
                                  ((sb.s_feature_incompat & 0x80) ? ((uint64_t)sb.s_blocks_count_hi << 32) : 0);

    for (uint32_t g = 0; g < groups_count; g++) {
        uint32_t grp = (hint_group + g) % groups_count;
        E4GrpGuard gg(this, grp);   // serialize this group's bitmap + descriptor
        Ext4GroupDesc gd;
        memset(&gd, 0, sizeof(gd));
        if (GetGroupDesc(grp, &gd) != 0) continue;
        if (gd.bg_free_blocks_count_lo == 0) continue;

        uint64_t bmp_blk = gd.bg_block_bitmap_lo;
        if (desc_size >= 64) bmp_blk |= ((uint64_t)gd.bg_block_bitmap_hi << 32);
        // EXT4_BG_BLOCK_UNINIT: the bitmap on disk is undefined - ext4 derives
        // it instead. Such a group holds no metadata at all (mkfs only clears
        // the flag where that is true), so it starts all-free: build a zero
        // bitmap and clear the flag, or we would allocate blocks e2fsck still
        // believes are free ("blocks in use but group is marked BLOCK_UNINIT").
        if (gd.bg_flags & 0x0002) {
            memset(bmp, 0, block_size);
            gd.bg_flags &= (uint16_t)~0x0002;
            SetBlockBitmapCsum(&gd, bmp);
            if (WriteBitmapBlock(bmp_blk, bmp) != 0) continue;
            WriteGd(grp, &gd);
        } else if (ReadBlock(bmp_blk, bmp) != 0) {
            continue;
        }

        for (uint32_t i = 0; i < sb.s_blocks_per_group; i++) {
            uint64_t phys_no = (uint64_t)grp * sb.s_blocks_per_group +
                               sb.s_first_data_block + i;
            if (phys_no >= total_blocks) break;   // the last group is short
            uint32_t byte_idx = i / 8;
            uint8_t bit = 1 << (i % 8);
            if (!(bmp[byte_idx] & bit) && !e4_freed_contains(phys_no) && !e4_quar_contains(phys_no)) {
                bmp[byte_idx] |= bit;
                SetBlockBitmapCsum(&gd, bmp);
                if (WriteBitmapBlock(bmp_blk, bmp) != 0) {
                    // the bit may or may not have landed; read it back. set means ours, clear means not
                    // allocated, unreadable means give up. at worst this leaks a block, never hands
                    // one out twice.
                    uint8_t back = 0;
                    if (ReadBytes(bmp_blk * block_size + byte_idx, 1, &back) != 0 || !(back & bit)) {
                        BFree(bmp);
                        return -1;
                    }
                }
                // update group descriptor
                gd.bg_free_blocks_count_lo--;
                WriteGd(grp, &gd);
                // update superblock free count (+ the image) under the sb lock
                { E4SwGuard sg(this); sb.s_free_blocks_count_lo--; __atomic_store_n(&SS->g_e4_sb_dirty, 1u, __ATOMIC_RELAXED); }

                *block_out = phys_no;
                mc_drop(phys_no);   // a block changing hands is never served from the metadata cache
                BFree(bmp);
                return 0;
            }
        }
    }

    BFree(bmp);
    return -1;  // no free blocks
}

// allocate up to want consecutive free blocks from one group. this does one bitmap read, bitmap
// write, descriptor and superblock write for the run instead of per block. a run never
// crosses a group, and the last short group is bounded by s_blocks_count.
int Ext4Vol::AllocBlockRun(uint32_t hint_group, uint32_t want, uint64_t* first_out,
                        uint32_t* got_out) {
    // the group lock is taken on the chosen group inside the scan, see AllocBlock.
    if (!want || !first_out || !got_out) return -1;
    if (want > 32768) want = 32768;               // longest initialised extent
    uint8_t* bmp = (uint8_t*)BAlloc(block_size);
    if (!bmp) return -1;
    const uint64_t total_blocks = sb.s_blocks_count_lo |
                                  ((sb.s_feature_incompat & 0x80) ? ((uint64_t)sb.s_blocks_count_hi << 32) : 0);

    for (uint32_t g = 0; g < groups_count; g++) {
        uint32_t grp = (hint_group + g) % groups_count;
        E4GrpGuard gg(this, grp);   // serialize this group's bitmap + descriptor
        Ext4GroupDesc gd;
        memset(&gd, 0, sizeof(gd));
        if (GetGroupDesc(grp, &gd) != 0) continue;
        if (gd.bg_free_blocks_count_lo == 0) continue;

        uint64_t bmp_blk = gd.bg_block_bitmap_lo;
        if (desc_size >= 64) bmp_blk |= ((uint64_t)gd.bg_block_bitmap_hi << 32);
        const bool uninit = (gd.bg_flags & 0x0002) != 0;
        if (uninit) memset(bmp, 0, block_size);     // derived all-free bitmap (see AllocBlock)
        else if (ReadBlock(bmp_blk, bmp) != 0) continue;

        const uint64_t gstart = (uint64_t)grp * sb.s_blocks_per_group + sb.s_first_data_block;
        uint32_t limit = sb.s_blocks_per_group;
        if (gstart >= total_blocks) continue;
        if ((uint64_t)limit > total_blocks - gstart) limit = (uint32_t)(total_blocks - gstart);
        uint32_t cap = gd.bg_free_blocks_count_lo < want ? gd.bg_free_blocks_count_lo : want;
        if (cap > limit) cap = limit;
        if (!cap) continue;

        // longest run of clear bits in this group, capped at `cap`
        uint32_t best_at = 0, best_len = 0, run_at = 0, run_len = 0;
        for (uint32_t i = 0; i < limit; i++) {
            // a block freed in this open transaction is not free to hand out yet (see e4_freed_note)
            if ((bmp[i >> 3] & (1u << (i & 7))) || e4_freed_contains(gstart + i) || e4_quar_contains(gstart + i)) { run_len = 0; continue; }
            if (!run_len) run_at = i;
            if (++run_len > best_len) { best_len = run_len; best_at = run_at; }
            if (best_len >= cap) break;
        }
        if (!best_len) continue;

        for (uint32_t i = 0; i < best_len; i++)
            bmp[(best_at + i) >> 3] |= (uint8_t)(1u << ((best_at + i) & 7));
        gd.bg_flags &= (uint16_t)~0x0002;
        SetBlockBitmapCsum(&gd, bmp);
        if (WriteBitmapBlock(bmp_blk, bmp) != 0) {
            // like AllocBlock: the bits may or may not have landed. re-read the
            // first bit; only a block we really marked may be handed out.
            uint8_t back = 0;
            if (ReadBytes(bmp_blk * block_size + best_at / 8, 1, &back) != 0 ||
                !(back & (1u << (best_at & 7)))) {
                BFree(bmp);
                return -1;
            }
        }
        gd.bg_free_blocks_count_lo = (uint16_t)(gd.bg_free_blocks_count_lo - best_len);
        WriteGd(grp, &gd);
        { E4SwGuard sg(this); sb.s_free_blocks_count_lo -= best_len; __atomic_store_n(&SS->g_e4_sb_dirty, 1u, __ATOMIC_RELAXED); }

        *first_out = gstart + best_at;
        *got_out = best_len;
        mc_drop_range(gstart + best_at, best_len);   // blocks changing hands (metadata cache rule 6)
        BFree(bmp);
        return 0;
    }

    BFree(bmp);
    return -1;
}

int Ext4Vol::AllocInode(uint32_t hint_group, uint32_t* ino_out) {
    // the group lock is taken on the chosen group inside the scan, see AllocBlock.
    uint8_t* bmp = (uint8_t*)BAlloc(block_size);
    if (!bmp) return -1;

    for (uint32_t g = 0; g < groups_count; g++) {
        uint32_t grp = (hint_group + g) % groups_count;
        E4GrpGuard gg(this, grp);   // serialize this group's inode bitmap + descriptor
        Ext4GroupDesc gd;
        memset(&gd, 0, sizeof(gd));
        if (GetGroupDesc(grp, &gd) != 0) continue;
        if (gd.bg_free_inodes_count_lo == 0) continue;

        uint64_t bmp_blk = gd.bg_inode_bitmap_lo;
        if (desc_size >= 64) bmp_blk |= ((uint64_t)gd.bg_inode_bitmap_hi << 32);
        // EXT4_BG_INODE_UNINIT (0x0001) means the on-disk inode bitmap is undefined and every inode of
        // the group is free. mke2fs with uninit_bg or metadata_csum sets it on every group past the
        // first ones, and so does our kernel mkfs. Start from an all-free bitmap with the padding bits
        // past inodes_per_group set, the way ext4_init_inode_bitmap builds it.
        const bool ino_uninit = (gd.bg_flags & 0x0001) != 0;
        if (ino_uninit) {
            memset(bmp, 0, block_size);
            for (uint32_t b = inodes_per_group; b < block_size * 8; b++) bmp[b / 8] |= (uint8_t)(1u << (b % 8));
        } else if (ReadBlock(bmp_blk, bmp) != 0) {
            continue;
        }

        // the scan starts where the group's sequential allocations begin. bg_itable_unused counts the
        // free inodes at the end of this group's table, so the first free inode is at (valid -
        // unused). Starting there avoids a scan of the whole used prefix on every create.
        uint32_t valid = inodes_per_group;
        if (grp == groups_count - 1 && sb.s_inodes_count) {
            uint32_t used = sb.s_inodes_count - grp * inodes_per_group;
            if (used < valid) valid = used;
        }
        if (valid == 0) continue;
        uint32_t unused = gd.bg_itable_unused_lo;
        if (desc_size >= 64) unused |= ((uint32_t)gd.bg_itable_unused_hi << 16);
        uint32_t start = (unused < valid) ? (valid - unused) : 0;
        if (start >= valid) start = 0;

        uint32_t chosen = E4_DIRSLOT_NONE;
        for (uint32_t n = 0; n < valid; n++) {
            uint32_t i = start + n;
            if (i >= valid) i -= valid;
            uint32_t byte_idx = i / 8;
            uint8_t bit = (uint8_t)(1 << (i % 8));
            if (!(bmp[byte_idx] & bit)) { chosen = i; break; }
        }
        if (chosen != E4_DIRSLOT_NONE) {
            uint32_t i = chosen;
            uint32_t byte_idx = i / 8;
            uint8_t bit = (uint8_t)(1 << (i % 8));
            bmp[byte_idx] |= bit;
            if (ino_uninit) gd.bg_flags &= (uint16_t)~0x0001;   // the bitmap below is now real
            SetInodeBitmapCsum(&gd, bmp);
            // bg_itable_unused: in the sequential case we take the FIRST inode of the tail free
            // run (chosen == start), so the run shrinks by exactly one; a hole below the run
            // leaves it unchanged. This avoids re-scanning the bitmap tail on every alloc
            // (ext4 checks the count, so it must stay exact: start is the first clear bit of the
            // run and the stored value was exact).
            // datafs: any inode INSIDE the tail run moves its start past the chosen inode, so no
            // record of a never-initialised table below it becomes "in use" for e2fsck (an
            // uninit group's run is the whole group, so its first inode leaves ipg - 1).
            if (unused > 0 && chosen >= valid - (unused < valid ? unused : valid)) {
                uint32_t nu = valid - chosen - 1;
                gd.bg_itable_unused_lo = (uint16_t)(nu & 0xFFFF);
                if (desc_size >= 64) gd.bg_itable_unused_hi = (uint16_t)(nu >> 16);
            }
            WriteBlock(bmp_blk, bmp);
            gd.bg_free_inodes_count_lo--;
            WriteGd(grp, &gd);
            { E4SwGuard sg(this); sb.s_free_inodes_count--; __atomic_store_n(&SS->g_e4_sb_dirty, 1u, __ATOMIC_RELAXED); }

            *ino_out = grp * inodes_per_group + i + 1;
            BFree(bmp);
            if (!FreshAdd(*ino_out)) {
                // too many creates in flight: zero the record on disk now (one extra write)
                uint64_t iblk;
                uint32_t ioff;
                uint8_t z[256];
                memset(z, 0, sizeof(z));
                if (inode_size <= sizeof(z) && GetInodeBlock(*ino_out, &iblk, &ioff) == 0)
                    MetaWriteBytes(iblk * block_size + ioff, inode_size, z);
            }
            return 0;
        }
    }

    BFree(bmp);
    return -1;
}

bool Ext4Vol::FreshAdd(uint32_t ino) {
    e4_lock_init(); SpinLockCpuGuard g(g_ext4_lock);
    for (uint32_t i = 0; i < E4_FRESH_MAX; i++)
        if (fresh_ino[i] == 0) { fresh_ino[i] = ino; return true; }
    return false;
}
bool Ext4Vol::FreshTake(uint32_t ino) {
    e4_lock_init(); SpinLockCpuGuard g(g_ext4_lock);
    for (uint32_t i = 0; i < E4_FRESH_MAX; i++)
        if (fresh_ino[i] == ino) { fresh_ino[i] = 0; return true; }
    return false;
}

void Ext4Vol::FreeBlock(uint64_t block) {
    // takes the group lock of this block's group and the superblock lock for the counters,
    // see AllocBlock.
    uint32_t grp = (uint32_t)((block - sb.s_first_data_block) /
                               sb.s_blocks_per_group);
    uint32_t idx = (uint32_t)((block - sb.s_first_data_block) %
                               sb.s_blocks_per_group);
    E4GrpGuard gg(this, grp);

    Ext4GroupDesc gd;
    memset(&gd, 0, sizeof(gd));
    if (GetGroupDesc(grp, &gd) != 0) return;

    // EXT4_BG_BLOCK_UNINIT: the group's on-disk bitmap is undefined and the group
    // is all-free by definition (mkfs only marks a group UNINIT where it holds no
    // metadata). Freeing a block there changes nothing, and bumping the counter
    // would push it past the group's block count. AllocBlock clears the flag
    // before it hands out a block, so a block WE allocated never lands here.
    if (gd.bg_flags & 0x0002) return;

    uint64_t bmp_blk = gd.bg_block_bitmap_lo;
    if (desc_size >= 64) bmp_blk |= ((uint64_t)gd.bg_block_bitmap_hi << 32);

    uint8_t* bmp = (uint8_t*)BAlloc(block_size);
    if (!bmp) return;

    if (ReadBlock(bmp_blk, bmp) == 0) {
        if (bmp[idx / 8] & (1 << (idx % 8))) {      // only clear a bit that is set
            e4_freed_note(block);                   // not reusable until this transaction commits
            bmp[idx / 8] &= (uint8_t)~(1 << (idx % 8));
            SetBlockBitmapCsum(&gd, bmp);
            WriteBitmapBlock(bmp_blk, bmp);
            gd.bg_free_blocks_count_lo++;
            WriteGd(grp, &gd);
            { E4SwGuard sg(this); sb.s_free_blocks_count_lo++; __atomic_store_n(&SS->g_e4_sb_dirty, 1u, __ATOMIC_RELAXED); }
        }
    }

    BFree(bmp);
}

void Ext4Vol::FreeInode(uint32_t ino) {
    // takes the group lock of this inode's group and the superblock lock, see AllocBlock.
    uint32_t grp = (ino - 1) / inodes_per_group;
    uint32_t idx = (ino - 1) % inodes_per_group;
    E4GrpGuard gg(this, grp);

    Ext4GroupDesc gd;
    memset(&gd, 0, sizeof(gd));
    FreshTake(ino);   // a create that failed before its first image write
    if (GetGroupDesc(grp, &gd) != 0) return;
    // INODE_UNINIT: every inode of the group is free by definition and the bitmap is undefined;
    // AllocInode clears the flag before it hands one out, so an inode WE allocated never lands
    // here, and bumping the count would push it past inodes_per_group (FreeBlock's rule).
    if (gd.bg_flags & 0x0001) return;

    uint64_t bmp_blk = gd.bg_inode_bitmap_lo;
    if (desc_size >= 64) bmp_blk |= ((uint64_t)gd.bg_inode_bitmap_hi << 32);

    uint8_t* bmp = (uint8_t*)BAlloc(block_size);
    if (!bmp) return;

    if (ReadBlock(bmp_blk, bmp) == 0 && (bmp[idx / 8] & (1 << (idx % 8)))) {   // only a set bit
        bmp[idx / 8] &= ~(1 << (idx % 8));
        SetInodeBitmapCsum(&gd, bmp);
        // bg_itable_unused: freeing an inode only extends the tail free run when it is the inode
        // just BELOW the run (idx+1 == start); any other freed inode leaves the run (and so the
        // count) unchanged. Scan only in that case, instead of O(inodes_per_group) on every free.
        // A stored value that is larger than this group's valid count is repaired by the scan.
        uint32_t last = inodes_per_group;
        if (grp == groups_count - 1 && sb.s_inodes_count) {
            uint32_t used = sb.s_inodes_count - grp * inodes_per_group;
            if (used < last) last = used;
        }
        uint32_t oldu = gd.bg_itable_unused_lo;
        if (desc_size >= 64) oldu |= (uint32_t)gd.bg_itable_unused_hi << 16;
        uint32_t start = (oldu <= last) ? last - oldu : 0;
        if (oldu > last || idx + 1 == start) SetItableUnused(&gd, bmp, grp);
        WriteBitmapBlock(bmp_blk, bmp);
        gd.bg_free_inodes_count_lo++;
        WriteGd(grp, &gd);
        { E4SwGuard sg(this); sb.s_free_inodes_count++; __atomic_store_n(&SS->g_e4_sb_dirty, 1u, __ATOMIC_RELAXED); }
    }

    BFree(bmp);
}

// gives back the data blocks of an unlinked or truncated inode. Unlink alone only clears the inode
// bitmap, so without this the blocks would leak. The freer batches the bitmap read-modify-write per
// block group and updates the group and superblock counters once. Every block is range-checked and
// cleared only when its bit is set, so a corrupt pointer cannot double-count or walk off the table.
struct E4Freer {
    uint8_t* bmp;
    uint32_t grp;
    uint64_t bmp_blk;
    uint32_t cnt;        // bits cleared in the loaded group
    uint64_t total;      // bits cleared overall
    bool     loaded;
    bool     dirty;
    bool     bad;
    // the group lock is held from the bitmap load to the flush. The freer clears many bits
    // across many FreerBlock calls. An allocator in the same group that got in between would
    // set or clear a different bit, and this stale image would then be written back and lose
    // it, which allocates a block twice. Token mode holds the writer token over the same span.
    E4ObjLock* glock;
    bool        gheld;    // an object group lock is held
    bool        tokh;     // the writer token is held (token mode)
};
// enter/leave the group section: object group lock, or the writer token under kurono.ext4.mc=global
void Ext4Vol::e4_freer_enter(E4Freer* f, uint32_t grp) {
    if (!LK->g_e4_mc) { WriterBegin(); f->tokh = true; return; }
    if (LK->g_e4_grp_locks && grp < LK->g_e4_grp_locks_n) {
        f->glock = &LK->g_e4_grp_locks[grp];
        e4_obj_lock_rec(f->glock);   // outermost for this group (flush precedes a switch)
        f->gheld = true;
    }
}
void Ext4Vol::e4_freer_leave(E4Freer* f) {
    if (f->tokh) { WriterEnd(); f->tokh = false; }
    if (f->gheld) { e4_obj_unlock(f->glock); f->gheld = false; f->glock = nullptr; }
}
void Ext4Vol::FreerFlush(E4Freer* f) {
    if (!f->loaded) { e4_freer_leave(f); return; }
    if (f->dirty) {
        Ext4GroupDesc gd;
        memset(&gd, 0, sizeof(gd));
        if (GetGroupDesc(f->grp, &gd) == 0) {
            SetBlockBitmapCsum(&gd, f->bmp);
            WriteBitmapBlock(f->bmp_blk, f->bmp);
            gd.bg_free_blocks_count_lo = (uint16_t)(gd.bg_free_blocks_count_lo + f->cnt);
            WriteGd(f->grp, &gd);
        } else {
            WriteBitmapBlock(f->bmp_blk, f->bmp);   // no descriptor to stamp: still land the bits
        }
    }
    f->loaded = false; f->dirty = false; f->cnt = 0;
    e4_freer_leave(f);
}
void Ext4Vol::FreerBlock(E4Freer* f, uint64_t block) {
    uint64_t total = sb.s_blocks_count_lo;
    if (sb.s_feature_incompat & 0x80) total |= ((uint64_t)sb.s_blocks_count_hi << 32);
    if (block < sb.s_first_data_block || block >= total) { f->bad = true; return; }
    uint32_t grp = (uint32_t)((block - sb.s_first_data_block) / sb.s_blocks_per_group);
    uint32_t idx = (uint32_t)((block - sb.s_first_data_block) % sb.s_blocks_per_group);
    if (grp >= groups_count) { f->bad = true; return; }
    if (!f->loaded || f->grp != grp) {
        FreerFlush(f);                         // writes back + LEAVES the previous group section
        e4_freer_enter(f, grp);                // holds this group from the load to the flush
        Ext4GroupDesc gd;
        memset(&gd, 0, sizeof(gd));
        if (GetGroupDesc(grp, &gd) != 0) { f->bad = true; e4_freer_leave(f); return; }
        uint64_t bb = gd.bg_block_bitmap_lo;
        if (desc_size >= 64) bb |= ((uint64_t)gd.bg_block_bitmap_hi << 32);
        // EXT4_BG_BLOCK_UNINIT: undefined bitmap, all-free by definition, so the
        // block was never allocated and there is nothing to clear. Freeing it
        // would push the group's free count past its size.
        if (gd.bg_flags & 0x0002) { f->grp = grp; f->loaded = false; e4_freer_leave(f); return; }
        if (ReadBlock(bb, f->bmp) != 0) { f->bad = true; e4_freer_leave(f); return; }
        f->grp = grp; f->bmp_blk = bb; f->loaded = true; f->dirty = false; f->cnt = 0;
    }
    if (!(f->bmp[idx / 8] & (1 << (idx % 8)))) { f->bad = true; return; }   // not allocated: never double free
    e4_freed_note(block);              // not reusable until this transaction commits
    f->bmp[idx / 8] &= (uint8_t)~(1 << (idx % 8));
    f->dirty = true; f->cnt++; f->total++;
}
// free the blocks an indirect pointer block names (level 1 = data pointers), then itself
void Ext4Vol::FreerIndirect(E4Freer* f, uint32_t blk, int level) {
    if (blk == 0) return;
    uint8_t* b = (uint8_t*)BAlloc(block_size);
    if (b) {
        if (ReadBlock(blk, b) == 0) {
            uint32_t n = block_size / 4;
            for (uint32_t i = 0; i < n; i++) {
                uint32_t p = ((uint32_t*)b)[i];
                if (!p) continue;
                if (level > 1) FreerIndirect(f, p, level - 1);
                else FreerBlock(f, p);
            }
        }
        BFree(b);
    }
    FreerBlock(f, blk);
}
// extent node: the 12-byte entries after the header at 'node' (inline i_block or a block)
void Ext4Vol::FreerExtents(E4Freer* f, const uint8_t* node, uint32_t cap, int depth) {
    if (depth < 0 || depth > 5) return;
    const Ext4ExtentHeader* eh = (const Ext4ExtentHeader*)node;
    if (eh->eh_magic != 0xF30A) return;
    uint32_t n = eh->eh_entries;
    if (n > cap) n = cap;
    if (eh->eh_depth == 0) {
        const Ext4Extent* ex = (const Ext4Extent*)(eh + 1);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t len = ex[i].ee_len;
            if (len > 32768) len -= 32768;
            uint64_t st = ex[i].ee_start_lo | ((uint64_t)ex[i].ee_start_hi << 32);
            for (uint32_t k = 0; k < len; k++) FreerBlock(f, st + k);
        }
        return;
    }
    const Ext4ExtentIdx* ix = (const Ext4ExtentIdx*)(eh + 1);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t child = ix[i].ei_leaf_lo | ((uint64_t)ix[i].ei_leaf_hi << 32);
        uint8_t* b = (uint8_t*)BAlloc(block_size);
        if (b) {
            if (ReadBlock(child, b) == 0)
                FreerExtents(f, b, (block_size - (uint32_t)sizeof(Ext4ExtentHeader)) / (uint32_t)sizeof(Ext4Extent), depth - 1);
            BFree(b);
        }
        FreerBlock(f, child);
    }
}
// free every data/metadata block 'in' maps. returns the count freed; special files, fast symlinks
// and inline-data inodes keep text/dev numbers in i_block and are left alone.
uint64_t Ext4Vol::FreeInodeBlocks(const Ext4Inode* in) {
    // kurono.ext4.blockfree=0 turns freeing off (a no-rebuild rollback).
    static int bf = -1;
    if (bf < 0) bf = e4_boot_flag("kurono.ext4.blockfree=0") ? 0 : 1;
    if (!bf) return 0;
    uint16_t fmt = in->i_mode & EXT4_S_IFMT;
    if (fmt != EXT4_S_IFREG && fmt != EXT4_S_IFDIR && fmt != EXT4_S_IFLNK) return 0;
    if (fmt == EXT4_S_IFLNK && in->i_blocks_lo == 0) return 0;     // fast symlink: text in i_block
    if (in->i_flags & 0x10000000u) return 0;                        // EXT4_INLINE_DATA_FL
    E4Freer f;
    memset(&f, 0, sizeof(f));
    f.bmp = (uint8_t*)BAlloc(block_size);
    if (!f.bmp) return 0;
    if (in->i_flags & EXT4_EXTENTS_FL) {
        const Ext4ExtentHeader* eh = (const Ext4ExtentHeader*)in->i_block;
        if (eh->eh_magic == 0xF30A && eh->eh_depth <= 5 && eh->eh_entries <= 4)
            FreerExtents(&f, (const uint8_t*)in->i_block, 4, eh->eh_depth);
    } else {
        for (int i = 0; i < EXT4_NDIR_BLOCKS; i++)
            if (in->i_block[i]) FreerBlock(&f, in->i_block[i]);
        FreerIndirect(&f, in->i_block[EXT4_IND_BLOCK], 1);
        FreerIndirect(&f, in->i_block[EXT4_DIND_BLOCK], 2);
        FreerIndirect(&f, in->i_block[EXT4_TIND_BLOCK], 3);
    }
    FreerFlush(&f);
    if (f.total) {
        E4SwGuard sg(this);   // locks the superblock image
        sb.s_free_blocks_count_lo += (uint32_t)f.total;
        __atomic_store_n(&SS->g_e4_sb_dirty, 1u, __ATOMIC_RELAXED);
    }
    BFree(f.bmp);
    if (f.bad) SerialLogger::Log("[ext4] FreeInodeBlocks: skipped a bad/unallocated block pointer\r\n");
    return f.total;
}
// the last reference to a dead inode is gone: its blocks, its used-dirs count, then the inode.
void Ext4Vol::ReapInode(uint32_t ino, const Ext4Inode* in) {
    // this runs from ic_release, which can be called by a data writer holding the inode lock, so it
    // must not take the global token. the inode is dead and orphaned, so no per-inode
    // lock and frees through group then superblock locks. it may also run from a reader's unpin.
    E4JbdTxGuard jtx(this);
    E4MetaWr mw(this);   // bitmap and inode table change, so the namespace seqlock is raised
    if (in) {
        FreeInodeBlocks(in);
        if ((in->i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR) AdjustUsedDirs((ino - 1) / inodes_per_group, -1);
    }
    FreeInode(ino);
    if (in && OrphanDel(ino)) {   // off the list i_dtime is a time again (e2fsck reads small ones as links)
        Ext4Inode d = *in;
        d.i_dtime = DTime();
        inode_write_raw(ino, &d);
    }
}
void Ext4Vol::ic_release_pub(Ext4InodeEnt* e) { ic_release(e); }
// free every block of the list (group-batched, like FreeInodeBlocks) and the list itself
void Ext4Vol::FreeRunList(E4RunList* l, bool keep) {
    if (!l) return;
    E4JbdTxGuard jtx(this);   // joins the caller's transaction, or opens one (a reader's unpin)
    E4Freer f;
    memset(&f, 0, sizeof(f));
    f.bmp = (uint8_t*)BAlloc(block_size);
    if (f.bmp) {
        for (E4RunList* p = l; p; p = p->next)
            for (uint32_t i = 0; i < p->n; i++)
                for (uint32_t k = 0; k < p->cnt[i]; k++) FreerBlock(&f, p->start[i] + k);
        FreerFlush(&f);
        if (f.total) {
            E4SwGuard sg(this);
            sb.s_free_blocks_count_lo += (uint32_t)f.total;
            __atomic_store_n(&SS->g_e4_sb_dirty, 1u, __ATOMIC_RELAXED);
        }
        BFree(f.bmp);
        if (f.bad) SerialLogger::Log("[ext4] truncate: skipped a bad/unallocated block\r\n");
    }
    if (!keep) e4_runs_drop(l);
}

// every block a subtree maps, and its node blocks, into the list (read only)
int Ext4Vol::ExtCollectAll(const uint8_t* node, uint32_t cap, int depth, E4RunList** L) {
    if (depth < 0 || depth > 5) return -5;
    const Ext4ExtentHeader* eh = (const Ext4ExtentHeader*)node;
    if (eh->eh_magic != 0xF30A || eh->eh_entries > cap) return -5;
    if (eh->eh_depth == 0) {
        const Ext4Extent* ex = (const Ext4Extent*)(eh + 1);
        for (uint32_t i = 0; i < eh->eh_entries; i++) {
            uint32_t len = ex[i].ee_len > 32768 ? ex[i].ee_len - 32768u : ex[i].ee_len;
            if (!e4_runs_add(this, L, ex[i].ee_start_lo | ((uint64_t)ex[i].ee_start_hi << 32), len)) return -12;
        }
        return 0;
    }
    const Ext4ExtentIdx* ix = (const Ext4ExtentIdx*)(eh + 1);
    const uint32_t ccap = (block_size - (uint32_t)sizeof(Ext4ExtentHeader)) / (uint32_t)sizeof(Ext4Extent);
    uint8_t* b = (uint8_t*)BAlloc(block_size);
    if (!b) return -12;
    int rc = 0;
    for (uint32_t i = 0; i < eh->eh_entries && rc == 0; i++) {
        uint64_t child = ix[i].ei_leaf_lo | ((uint64_t)ix[i].ei_leaf_hi << 32);
        if (ReadBlock(child, b) != 0) { rc = -5; break; }
        rc = ExtCollectAll(b, ccap, depth - 1, L);
        if (rc == 0 && !e4_runs_add(this, L, child, 1)) rc = -12;
    }
    BFree(b);
    return rc;
}

// cut an extent node down to the logical blocks below `keep`: entries past it leave (their blocks
// and node blocks go to the list), the entry across it is shortened, a child that ends up empty is
// dropped, a changed child node is written back in place (with its checksum) before the caller
// writes its parent. Nothing is freed here. *changed reports an edit of THIS node.
int Ext4Vol::ExtTrimNode(uint8_t* node, uint32_t cap, int depth, uint32_t keep, uint32_t ino,
                         const Ext4Inode* in, E4RunList** L, bool* changed) {
    if (depth < 0 || depth > 5) return -5;
    Ext4ExtentHeader* eh = (Ext4ExtentHeader*)node;
    if (eh->eh_magic != 0xF30A || eh->eh_entries > cap) return -5;
    uint32_t n = eh->eh_entries;
    if (eh->eh_depth == 0) {
        Ext4Extent* ex = (Ext4Extent*)(eh + 1);
        uint32_t kept = 0;
        for (uint32_t i = 0; i < n; i++) {
            const bool uw = ex[i].ee_len > 32768;
            const uint32_t len = uw ? ex[i].ee_len - 32768u : ex[i].ee_len;
            const uint32_t s = ex[i].ee_block;
            const uint64_t ps = ex[i].ee_start_lo | ((uint64_t)ex[i].ee_start_hi << 32);
            if (s >= keep) {
                if (!e4_runs_add(this, L, ps, len)) return -12;
                *changed = true;
                continue;
            }
            if ((uint64_t)s + len > keep) {
                const uint32_t nl = keep - s;
                if (!e4_runs_add(this, L, ps + nl, len - nl)) return -12;
                ex[i].ee_len = (uint16_t)(uw ? nl + 32768u : nl);
                *changed = true;
            }
            if (kept != i) ex[kept] = ex[i];
            kept++;
        }
        eh->eh_entries = (uint16_t)kept;
        return 0;
    }
    Ext4ExtentIdx* ix = (Ext4ExtentIdx*)(eh + 1);
    uint32_t kept = 0;
    while (kept < n && ix[kept].ei_block < keep) kept++;
    const uint32_t ccap = (block_size - (uint32_t)sizeof(Ext4ExtentHeader)) / (uint32_t)sizeof(Ext4Extent);
    uint8_t* b = (uint8_t*)BAlloc(block_size);
    if (!b) return -12;
    int rc = 0;
    for (uint32_t i = kept; i < n && rc == 0; i++) {   // whole subtrees past `keep`
        uint64_t child = ix[i].ei_leaf_lo | ((uint64_t)ix[i].ei_leaf_hi << 32);
        if (ReadBlock(child, b) != 0) { rc = -5; break; }
        rc = ExtCollectAll(b, ccap, depth - 1, L);
        if (rc == 0 && !e4_runs_add(this, L, child, 1)) rc = -12;
        *changed = true;
    }
    if (rc == 0 && kept > 0) {   // only the last kept subtree can reach past `keep`
        uint64_t child = ix[kept - 1].ei_leaf_lo | ((uint64_t)ix[kept - 1].ei_leaf_hi << 32);
        bool cc = false;
        if (ReadBlock(child, b) != 0) rc = -5;
        else rc = ExtTrimNode(b, ccap, depth - 1, keep, ino, in, L, &cc);
        if (rc == 0 && cc) {
            if (((Ext4ExtentHeader*)b)->eh_entries == 0) {
                if (!e4_runs_add(this, L, child, 1)) rc = -12;
                kept--;
                *changed = true;
            } else {
                ExtBlockCsumSet(b, ino, in->i_generation);
                if (WriteBlock(child, b) != 0) rc = -5;
            }
        }
    }
    BFree(b);
    if (rc == 0) eh->eh_entries = (uint16_t)kept;
    return rc;
}

// the classic block map: indirect block *slot covers logical [base, base + per^level); keep below `keep`
int Ext4Vol::MapTrimInd(uint32_t* slot, uint64_t base, int level, uint32_t keep, E4RunList** L, bool* changed) {
    if (*slot == 0) return 0;
    const uint32_t per = block_size / 4;
    uint64_t span = 1;
    for (int k = 1; k < level; k++) span *= per;   // logical blocks per entry
    uint8_t* b = (uint8_t*)BAlloc(block_size);
    if (!b) return -12;
    if (ReadBlock(*slot, b) != 0) { BFree(b); return -5; }
    uint32_t* p = (uint32_t*)b;
    bool mod = false;
    int rc = 0;
    for (uint32_t i = 0; i < per && rc == 0; i++) {
        if (!p[i]) continue;
        const uint64_t cb = base + (uint64_t)i * span;
        if (level == 1) {
            if (cb >= keep) { if (!e4_runs_add(this, L, p[i], 1)) rc = -12; p[i] = 0; mod = true; }
        } else if (cb >= keep) {
            rc = MapTrimInd(&p[i], cb, level - 1, 0, L, &mod);   // keep 0: the whole subtree
        } else if (cb + span > keep) {
            rc = MapTrimInd(&p[i], cb, level - 1, keep, L, &mod);
        }
    }
    if (rc == 0 && mod) {
        bool empty = true;
        for (uint32_t i = 0; i < per; i++) if (p[i]) { empty = false; break; }
        if (empty) {
            if (!e4_runs_add(this, L, *slot, 1)) rc = -12;
            *slot = 0;
            *changed = true;
        } else if (WriteBlock(*slot, b) != 0) {
            rc = -5;
        }
    }
    BFree(b);
    return rc;
}

// zero the bytes of the block holding byte `at` from `at` to the block's end, when the block is
// mapped and written (POSIX: a later extension must read zeros there, not the cut-off bytes)
int Ext4Vol::ZeroBlockTail(const Ext4Inode* in, uint64_t at) {
    const uint32_t off = (uint32_t)(at % block_size);
    if (off == 0) return 0;
    const uint32_t lg = (uint32_t)(at / block_size);
    uint64_t phys = 0;
    if (in->i_flags & EXT4_EXTENTS_FL) {
        uint32_t ls = 0, len = 0;
        uint64_t ps = 0;
        bool uw = false;
        Ext4Inode tmp = *in;
        const int fr = ExtentFind(&tmp, lg, &ls, &ps, &len, &uw, nullptr);
        if (fr < 0) return fr;
        if (!fr || !len || uw) return 0;   // hole/unwritten: zeros already
        phys = ps + (lg - ls);
    } else {
        Ext4Inode tmp = *in;
        phys = BlockMapLogical(&tmp, lg);
    }
    if (phys == E4_MAP_ERR) return -5;
    if (!phys) return 0;
    uint8_t* b = (uint8_t*)BAlloc(block_size);
    if (!b) return -12;
    int rc = ReadBytes(phys * block_size, block_size, b);
    if (rc == 0) {
        bool dirty = false;
        for (uint32_t i = off; i < block_size; i++) if (b[i]) { dirty = true; break; }
        if (dirty) {
            memset(b + off, 0, block_size - off);
            e4jbd_drop_range(phys, phys);
            rc = WriteBytes(phys * block_size, block_size, b);
        }
    }
    BFree(b);
    return rc == 0 ? 0 : -5;
}

// the shared core: `ent` pinned by the caller, its inode lock held, the transaction entered.
int Ext4Vol::TruncateEnt(Ext4InodeEnt* ent, uint32_t ino, uint64_t size, uint32_t own) {
    Ext4Inode old;
    e4_snapshot(ent, &old);
    const uint16_t fmt = old.i_mode & EXT4_S_IFMT;
    if (fmt == EXT4_S_IFDIR) return -21;
    if (fmt != EXT4_S_IFREG) return -22;
    if (old.i_flags & 0x10000000u) return -95;   // inline data: not written by this driver
    if (old.i_flags & 0x40000u) return -95;      // HUGE_FILE: i_blocks in fs blocks
    const uint64_t cur = old.i_size_lo | ((uint64_t)old.i_size_high << 32);
    const bool ext = (old.i_flags & EXT4_EXTENTS_FL) != 0;
    uint64_t maxb = 0xFFFFFFFFull;
    if (!ext) {
        const uint64_t p1 = block_size / 4;
        const uint64_t m = EXT4_NDIR_BLOCKS + p1 + p1 * p1 + p1 * p1 * p1;
        if (m < maxb) maxb = m;
    }
    if ((size + block_size - 1) / block_size > maxb) return -27;   // EFBIG
    Ext4Inode nw = old;
    E4RunList* L = nullptr;
    int rc = 0;
    bool changed = false;
    if (size > cur) {
        rc = ZeroBlockTail(&old, cur);   // whatever lies past the old end must read as zeros
        if (rc != 0) return rc;
    } else {
        const uint64_t keep64 = (size + block_size - 1) / block_size;
        const uint32_t keep = (uint32_t)keep64;
        if (ext) {
            Ext4ExtentHeader* eh = (Ext4ExtentHeader*)nw.i_block;
            if (eh->eh_magic != 0xF30A) return -5;
            rc = ExtTrimNode((uint8_t*)nw.i_block, 4, eh->eh_depth, keep, ino, &nw, &L, &changed);
            if (rc == 0 && eh->eh_depth > 0 && eh->eh_entries == 0) {
                eh->eh_depth = 0;   // the whole tree went: an empty inline leaf again
                eh->eh_max = 4;
            }
        } else {
            for (uint32_t i = keep; i < EXT4_NDIR_BLOCKS; i++)
                if (nw.i_block[i]) { if (!e4_runs_add(this, &L, nw.i_block[i], 1)) rc = -12; nw.i_block[i] = 0; }
            const uint64_t per = block_size / 4;
            uint64_t base = EXT4_NDIR_BLOCKS;
            const int lvl[3] = { 1, 2, 3 };
            const int idx[3] = { EXT4_IND_BLOCK, EXT4_DIND_BLOCK, EXT4_TIND_BLOCK };
            uint64_t span = per;
            for (int k = 0; k < 3 && rc == 0; k++) {
                if (base + span > keep) {
                    uint32_t slot = nw.i_block[idx[k]];   // not a pointer into the packed inode
                    rc = MapTrimInd(&slot, base, lvl[k], base >= keep ? 0 : keep, &L, &changed);
                    nw.i_block[idx[k]] = slot;
                }
                base += span;
                span *= per;
            }
        }
        if (rc == 0 && size % block_size && size < cur) rc = ZeroBlockTail(&nw, size);
        if (rc != 0) { e4_runs_drop(L); return rc; }   // nodes already rewritten keep valid maps: a leak at worst
        if (size == cur && !L && !changed) return 0;   // nothing past the end: no write, no time change
        const uint64_t freed = e4_runs_blocks(L) * (block_size / 512);
        uint64_t ib = nw.i_blocks_lo | ((uint64_t)e4_osd2_get(&nw, 0) << 32);
        ib = ib > freed ? ib - freed : 0;
        nw.i_blocks_lo = (uint32_t)ib;
        e4_osd2_set(&nw, 0, (uint16_t)(ib >> 32));
    }
    nw.i_size_lo = (uint32_t)size;
    nw.i_size_high = (uint32_t)(size >> 32);
    nw.i_mtime = nw.i_ctime = e4_now_secs();
    inode_write_back(ino, &nw);   // the map without the cut blocks lands first ...
    // Freeing them at the last release would be a second transaction, and a power cut in between would
    // leave blocks marked used that nothing maps. While another holder may still read through the old
    // map (more refs than the caller's own: its pin, plus its fd for TruncateFd/FtruncateFd), the
    // freed runs stay in a quarantine on the inode entry.
    bool excl;
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        excl = (ent->refs <= own);
        if (!excl && L) {
            if (!ent->defer) {
                int32_t me = (int32_t)(ent - inode_cache);
                if (SS->g_e4_quar_n == SS->g_e4_quar_cnt && SS->g_e4_quar_n < 64) SS->g_e4_quar_ix[SS->g_e4_quar_n++] = me;
                __atomic_add_fetch(&SS->g_e4_quar_cnt, 1u, __ATOMIC_RELEASE);
                ent->defer = L;
            } else {
                E4RunList* t = ent->defer;   // append: L's own chain stays the tail (freed below)
                while (t->next) t = t->next;
                t->next = L;
            }
        }
    }
    e4_publish(ent, &nw);
    if (L) FreeRunList(L, !excl);   // ... then they are freed (kept as the quarantine when shared)
    if (size != cur && g_e4_map_wrote) g_e4_map_sized(dev_id, ino, cur, size);
    return 0;
}

int Ext4Vol::Truncate(const char* path, uint64_t size) {
    if (!mounted) return -19;
    if (IsReadOnly()) return -30;
    if (!path) return -22;
    E4JbdTxGuard jtx(this);
    E4NsGuard ns(this, E4NS_READ);   // a path resolution, like the other path ops
    uint32_t ino;
    if (PathWalk(path, &ino) != 0) return -2;
    Ext4InodeEnt* ent = ic_acquire(ino);
    if (!ent) return -2;
    int r;
    {
        E4InoGuard ig(this, ino);
        r = mounted ? TruncateEnt(ent, ino, size) : -19;
    }
    ic_release(ent);
    return r;
}

int Ext4Vol::FtruncateFd(int fd, uint64_t size) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES) return -9;
    if (!mounted) return -9;
    if (IsReadOnly()) return -30;
    E4JbdTxGuard jtx(this);
    Ext4InodeEnt* ent = nullptr;
    uint32_t ino = 0;
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        Ext4File* f = &g_e4_files[fd];
        if (!e4_live(f, this) || f->ic < 0 || f->ic >= (int32_t)ic_cap) return -9;
        if (!(f->flags & 2)) return -22;   // not open for writing: EINVAL, like Linux ftruncate
        ent = &inode_cache[f->ic];
        ino = ent->ino;
        __atomic_add_fetch(&ent->refs, 1u, __ATOMIC_SEQ_CST);
    }
    int r;
    {
        E4InoGuard ig(this, ino);
        bool gone;
        { e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock); gone = !mounted; }   // L3
        r = gone ? -9 : TruncateEnt(ent, ino, size, 2);   // the fd + our pin
    }
    ic_release(ent);
    return r;
}

// ext4 time: 32-bit seconds plus 2 epoch bits in the low bits of the _extra word (nsec above)
static uint32_t e4_time_epoch(int64_t t) {
    return (uint32_t)(((t - (int64_t)(int32_t)(uint32_t)t) >> 32) & 3);
}

int Ext4Vol::SetMeta(const char* path, int32_t mode, int64_t uid, int64_t gid, int64_t atime_s, int64_t mtime_s) {
    if (!mounted) return -19;
    if (IsReadOnly()) return -30;
    if (!path) return -22;
    if ((uid >= 0 && uid > 0xFFFFFFFFll) || (gid >= 0 && gid > 0xFFFFFFFFll)) return -22;
    E4JbdTxGuard jtx(this);
    E4NsGuard ns(this, E4NS_READ);
    uint32_t ino;
    if (PathWalk(path, &ino) != 0) return -2;
    Ext4InodeEnt* ent = ic_acquire(ino);
    if (!ent) return -2;
    {
        E4InoGuard ig(this, ino);
        Ext4Inode w;
        e4_snapshot(ent, &w);
        const bool ex = inode_size > 128 && w.i_extra_isize >= 16;   // the _extra time words exist
        if (mode >= 0) w.i_mode = (uint16_t)((w.i_mode & EXT4_S_IFMT) | ((uint32_t)mode & 07777));
        if (uid >= 0) { w.i_uid = (uint16_t)uid; e4_osd2_set(&w, 4, (uint16_t)((uint64_t)uid >> 16)); }
        if (gid >= 0) { w.i_gid = (uint16_t)gid; e4_osd2_set(&w, 6, (uint16_t)((uint64_t)gid >> 16)); }
        if (atime_s >= 0) { w.i_atime = (uint32_t)atime_s; if (ex) w.i_atime_extra = e4_time_epoch(atime_s); }
        if (mtime_s >= 0) { w.i_mtime = (uint32_t)mtime_s; if (ex) w.i_mtime_extra = e4_time_epoch(mtime_s); }
        const int64_t now = (int64_t)e4_now_secs();   // any change sets ctime
        w.i_ctime = (uint32_t)now;
        if (ex) w.i_ctime_extra = e4_time_epoch(now);
        if (mounted) {
            inode_write_back(ino, &w);
            e4_publish(ent, &w);
        }
    }
    ic_release(ent);
    return mounted ? 0 : -19;
}
// bg_used_dirs_count: mkdir/rmdir kept no count, so e2fsck flagged every group they touched
void Ext4Vol::AdjustUsedDirs(uint32_t grp, int delta) {
    E4GrpGuard gg(this, grp);   // locks this group's descriptor
    Ext4GroupDesc gd;
    memset(&gd, 0, sizeof(gd));
    if (GetGroupDesc(grp, &gd) != 0) return;
    int v = (int)gd.bg_used_dirs_count_lo + delta;
    gd.bg_used_dirs_count_lo = (uint16_t)(v < 0 ? 0 : v);
    WriteGd(grp, &gd);
}

//  file-level operations

// under the fd lock: this fd's inode object. legacy mode keeps the old private
// per-fd copy in Ext4File; the shared-cache mode points at the cache entry.
//
Ext4Inode* Ext4Vol::fd_inode_locked(Ext4File* f, Ext4InodeEnt** ent) {
    if (ent) *ent = nullptr;
    if (!f || !e4_live(f, this)) return nullptr;
    if (e4_ext4_global()) return &f->inode;
    if (f->ic < 0 || f->ic >= (int32_t)ic_cap) return nullptr;
    if (ent) *ent = &inode_cache[f->ic];
    return &inode_cache[f->ic].inode;
}

int Ext4Vol::Open(const char* path, uint8_t flags) {
    if (!mounted) return -1;
    if (!path || path[0] != '/') return -1;   // PathWalk's contract: only absolute paths
    if (e4_name_too_long(path)) return -36;

    // legacy: the old private per-fd inode copy (read before the lock; the read
    // is device I/O).
    if (e4_ext4_global()) {
        uint32_t ino;
        if (PathWalk(path, &ino) != 0) return -1;
        Ext4Inode disk;
        if (ReadInode(ino, &disk) != 0) return -1;
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        if (!mounted) return -1;   // a runtime unmount landed while we read
        for (int k = 0; k < EXT4_MAX_OPEN_FILES; k++) {
            int i = (int)((g_e4_files_next + (uint32_t)k) % EXT4_MAX_OPEN_FILES);
            Ext4File* f = &g_e4_files[i];
            if (f->open) continue;
            g_e4_files_next = (uint32_t)i + 1;
            f->vol = this;
            f->inode_num = ino;
            f->ic = -1;
            f->inode = disk;
            uint32_t ng = f->gen + 1; f->gen = ng ? ng : 1;
            f->aliases = 1;
            f->offset = 0;
            f->flags = flags;
            f->open = true;
            return i;
        }
        return -1;
    }

    // this resolves the final component under the parent's directory lock and pins the
    // inode there. resolving first let unlink reap the inode and AllocInode reuse its number.
    uint32_t ino = 0;
    Ext4InodeEnt* ent = nullptr;
    if (e4_lazy_open()) {
        // TEST ONLY: the OLD ordering, for the openrace A/B. resolve the whole path (dir lock taken
        // and released inside PathWalk), spin to widen the reap+reissue window, then acquire.
        if (PathWalk(path, &ino) != 0) return -1;
        for (volatile uint32_t s = 0; s < 20000u; s++) { __asm__ __volatile__("pause" ::: "memory"); }
        ent = ic_acquire(ino);
    } else {
        PathBuf ppath;
        char base[EXT4_NAME_LEN + 1];
        if (!ppath.ok()) return -12;
        SplitPath(path, ppath, base);
        if (base[0]) {
            uint32_t pino = 0;
            if (PathWalk(ppath, &pino) != 0) return -1;
            E4DirGuard dg(this, pino);
            Ext4Inode pd;
            if (ReadInode(pino, &pd) != 0) return -5;
            if ((pd.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) return -20;
            if (DirLookup(&pd, base, &ino) != 0) return -1;
            ent = ic_acquire(ino);       // pinned under the dir lock: the ino cannot be recycled
        } else {
            // trailing slash or the root: there is no final component to lock a parent for. the
            // resolved inode is a directory (never reaped while reachable) or root (never reaped).
            if (PathWalk(path, &ino) != 0) return -1;
            ent = ic_acquire(ino);
        }
    }
    if (!ent) {
        static uint32_t s_ic = 0;
        if (s_ic++ < 4) { SerialLogger::Log("[ext4] Open: inode cache full\r\n"); }
        return -1;
    }

    int fd = -1;
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        if (mounted) {               // a runtime unmount may have landed while we read
            for (int k = 0; k < EXT4_MAX_OPEN_FILES; k++) {   // next-fit
                int i = (int)((g_e4_files_next + (uint32_t)k) % EXT4_MAX_OPEN_FILES);
                if (!g_e4_files[i].open) { fd = i; g_e4_files_next = (uint32_t)i + 1; break; }
            }
        }
        if (fd < 0) Limits::Full(Limits::E4FILES);
        if (fd >= 0) {
            Limits::Used(Limits::E4FILES, (uint32_t)fd + 1);
            Ext4File* f = &g_e4_files[fd];
            f->vol = this;
            f->inode_num = ino;
            f->ic = (int32_t)(ent - inode_cache);
            // a new (re)use of this slot gets a fresh generation, so a close
            // carrying the previous generation can never end it.
            uint32_t ng = f->gen + 1;
            f->gen = ng ? ng : 1;
            f->aliases = 1;              // this LinuxFd owns the description
            f->offset = 0;
            f->flags = flags;
            f->open = true;
        }
    }
    if (fd < 0) ic_release(ent);
    if (fd < 0) {
        static uint32_t s_fd = 0;
        if (s_fd++ < 4) SerialLogger::Log("[ext4] Open: every open_files slot is busy\r\n");
        return -1;
    }
    return fd;
}

uint32_t Ext4Vol::HandleGen(int fd) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES) return 0;
    e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
    return e4_live(&g_e4_files[fd], this) ? g_e4_files[fd].gen : 0;
}

int Ext4Vol::Retain(int fd) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES) return -1;
    e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
    if (!e4_live(&g_e4_files[fd], this)) return -1;
    // saturating: an unmatched extra Retain must not wrap to 0 and close a slot
    if (g_e4_files[fd].aliases != 0xFFFFFFFFu) g_e4_files[fd].aliases++;
    return 0;
}

int Ext4Vol::Release(int fd, uint32_t gen) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES) return -2;
    Ext4InodeEnt* ent = nullptr;
    bool closed = false;
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        Ext4File* f = &g_e4_files[fd];
        if (!e4_live(f, this)) return 0;                 // already closed: harmless
        if (f->gen != gen) return -2;           // stale handle: never close a recycled slot
        if (f->aliases > 0) f->aliases--;
        if (f->aliases == 0) {
            if (f->ic >= 0 && f->ic < (int32_t)ic_cap) ent = &inode_cache[f->ic];
            f->open = false;
            uint32_t ng = f->gen + 1;           // retire this generation
            f->gen = ng ? ng : 1;
            f->ic = -1;
            closed = true;
        }
    }
    if (ent) ic_release(ent);
    return closed ? 1 : 0;
}

int Ext4Vol::Close(int fd) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES) return -1;
    Ext4InodeEnt* ent = nullptr;
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        if (!mounted) return -1;     // runtime unmount
        Ext4File* f = &g_e4_files[fd];
        if (!e4_live(f, this)) return -1;
        if (f->ic >= 0 && f->ic < (int32_t)ic_cap) ent = &inode_cache[f->ic];
        // the legacy core counts aliases itself and calls Close once; an
        // explicit Close always ends the whole description (Unmount too).
        f->open = false;
        f->aliases = 0;
        uint32_t ng = f->gen + 1;
        f->gen = ng ? ng : 1;
        f->ic = -1;
    }
    // the last fd on this inode gives its preallocated window back. The image is peeked first, since
    // most closes have no window and should not pay for a transaction. Then the lock order, jbd and
    // then inode, is taken, and the fd lock is checked again so that nobody else holds or reopened the
    // inode.
    if (ent) {
        bool may = false;
        {
            e4_lock_init(); SpinLockCpuGuard g(g_ext4_lock);
            const Ext4ExtentHeader* h = (const Ext4ExtentHeader*)ent->inode.i_block;
            if (h->eh_magic == 0xF30A && h->eh_depth == 0 && h->eh_entries <= 4) {
                const Ext4Extent* ex = (const Ext4Extent*)(h + 1);
                for (uint16_t i = 0; i < h->eh_entries; i++)
                    if (ex[i].ee_len > 32768) { may = true; break; }
            }
        }
        if (may) {
            E4JbdTxGuard jtx(this);
            E4InoGuard ig(this, ent->ino);
            bool last;
            { e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock); last = (ent->refs == 1) && mounted; }
            if (last) GiveBackWindow(ent->ino, ent);
        }
    }
    if (ent) ic_release(ent);
    return 0;
}

// the gen-checked close that an elided sys_close uses. The fd slot is snapshotted under the fd table
// lock, and the last alias drops the backend here with no kls lock held. If the slot was closed and
// reopened in between, gen has moved on, and without the check this call would end the new
// description. rd_fd applies the same rule on the read side.
int Ext4Vol::CloseGen(int fd, uint32_t gen) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES) return -1;
    Ext4InodeEnt* ent = nullptr;
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        if (!mounted) return -1;     // runtime unmount
        Ext4File* f = &g_e4_files[fd];
        if (!e4_live(f, this)) return -1;
        if (gen && f->gen != gen) return -9;   // reopened since this fd named it: EBADF
        if (f->ic >= 0 && f->ic < (int32_t)ic_cap) ent = &inode_cache[f->ic];
        f->open = false;
        f->aliases = 0;
        uint32_t ng = f->gen + 1;
        f->gen = ng ? ng : 1;
        f->ic = -1;
    }
    // the same window give-back as Close, see there.
    if (ent) {
        bool may = false;
        {
            e4_lock_init(); SpinLockCpuGuard g(g_ext4_lock);
            const Ext4ExtentHeader* h = (const Ext4ExtentHeader*)ent->inode.i_block;
            if (h->eh_magic == 0xF30A && h->eh_depth == 0 && h->eh_entries <= 4) {
                const Ext4Extent* ex = (const Ext4Extent*)(h + 1);
                for (uint16_t i = 0; i < h->eh_entries; i++)
                    if (ex[i].ee_len > 32768) { may = true; break; }
            }
        }
        if (may) {
            E4JbdTxGuard jtx(this);
            E4InoGuard ig(this, ent->ino);
            bool last;
            { e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock); last = (ent->refs == 1) && mounted; }
            if (last) GiveBackWindow(ent->ino, ent);
        }
    }
    if (ent) ic_release(ent);
    return 0;
}

int Ext4Vol::StatByFd(int fd, Ext4Inode* out) {
    if (!out || fd < 0 || fd >= EXT4_MAX_OPEN_FILES) return -1;
    e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
    if (!mounted) return -1;         // runtime unmount
    Ext4Inode* in = fd_inode_locked(&g_e4_files[fd], nullptr);
    if (!in) return -1;
    *out = *in;
    return 0;
}

uint32_t Ext4Vol::InodeGen(int fd) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES) return 0;
    e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
    Ext4InodeEnt* ent = nullptr;
    if (!fd_inode_locked(&g_e4_files[fd], &ent) || !ent) return 0;
    return ent->gen;
}

uint32_t Ext4Vol::MountEpoch() { return __atomic_load_n(&SS->g_e4_mount_epoch, __ATOMIC_RELAXED); }

// a depth 1 or deeper extent tree keeps its leaves in blocks and ExtentSplitLeaf
// rewrites one in place. a lock-free reader can find a hole inside st_size.
static bool e4_tree_in_blocks(const Ext4Inode* in) {
    if (!in) return false;
    if (!(in->i_flags & EXT4_EXTENTS_FL)) return false;
    const Ext4ExtentHeader* h = (const Ext4ExtentHeader*)in->i_block;
    return h->eh_magic == 0xF30A && h->eh_depth >= 1;
}

// this reads an open fd without kls or a spinlock across I/O: reserve the offset,
// snapshot the inode, then read blocks through a bounce slot. kbuf is a kernel buffer.
int Ext4Vol::rd_fd(int fd, bool advance, uint64_t pos, void* kbuf, uint32_t len, uint32_t gen) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES || !kbuf) return -1;
    if (e4_ext4_global()) return advance ? Read(fd, kbuf, len) : -22;   // legacy per-fd inode: old path
    if (len == 0) return 0;
    Ext4InodeEnt* ent = nullptr;
    uint64_t off = pos, want = len;
    uint32_t slot_gen = 0, epoch0 = 0, ino = 0;
    bool in_blocks = false;
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        if (!mounted) return -1;
        Ext4File* f = &g_e4_files[fd];
        if (!e4_live(f, this) || f->ic < 0 || f->ic >= (int32_t)ic_cap) return -1;
        if (gen && f->gen != gen) return -9;   // the slot was closed and reopened since this fd opened it, so EBADF
        ent = &inode_cache[f->ic];
        __atomic_add_fetch(&ent->refs, 1u, __ATOMIC_SEQ_CST);   // pin: the entry cannot be recycled under us
        ino = ent->ino;
        in_blocks = e4_tree_in_blocks(&ent->inode);
        slot_gen = f->gen;
        epoch0 = MountEpoch();
        if (advance) {
            off = f->offset;
            uint64_t sz = ent->inode.i_size_lo | ((uint64_t)ent->inode.i_size_high << 32);
            want = off >= sz ? 0 : (sz - off < len ? sz - off : len);
            f->offset = off + want;
        }
    }
    int r = 0;
    if (want > 0) {
        Ext4Inode in;
        uint32_t g0;
        // datapath: a kernel, physically contiguous kbuf is read straight into - one block-layer
        // call per extent run for the whole reservation, no 64 KiB chunk and no bounce copy (the
        // 12-24% dev% this phase spends outside the block device was mostly that copy). a buffer
        // that needs a bounce still claims its slot BEFORE the inode lock: the slot spin-waits and
        // never sleeps, while the guard can sleep (TLB service, IF off), so holding it while
        // spinning on a slot would invert priority with a writer.
        const bool direct = DmaSafe(kbuf, (uint32_t)want) && e4_dma_linear(kbuf, (uint32_t)want);
        int slot = direct ? -1 : e4_rb_claim();
        // block-stored tree: hold THIS inode's lock for the walk and snapshot under it, so the
        // tree cannot be split/rewritten underneath us. owner-recursive, so it is a no-op if this
        // task already holds the lock (e.g. a path reader reached from a mutator).
        E4InoGuard ig(this, ino, in_blocks);
        {
            SpinLockCpuGuard mg(g_ext4_lock);
            in = ent->inode;
            g0 = ent->gen;
        }
        // the map can only have become block-stored (never the reverse) between the section above
        // and this snapshot, so widening here is monotone and safe.
        if (!in_blocks && e4_tree_in_blocks(&in)) in_blocks = true;
        uint8_t* bb = direct ? nullptr : g_e4_rb[slot];
        uint32_t chunk = direct ? (uint32_t)want
                         : ((block_size && block_size < EXT4_BLOCK_SIZE_MAX) ? block_size : EXT4_BLOCK_SIZE_MAX);
        uint8_t* d = (uint8_t*)kbuf;
        uint32_t done = 0;
        while (done < (uint32_t)want) {
            uint32_t n = (uint32_t)want - done;
            if (n > chunk) n = chunk;
            int rr = ReadInodeData(&in, off + done, n, direct ? d + done : bb);
            if (rr <= 0) { r = done ? (int)done : rr; goto out_put; }
            if (!direct) memcpy(d + done, bb, (size_t)rr);
            done += (uint32_t)rr;
            if ((uint32_t)rr < n) break;
        }
        r = (int)done;
    out_put:
        if (slot >= 0) e4_rb_put(slot);
        __atomic_add_fetch(&g_e4_st_reads, 1, __ATOMIC_RELAXED);
        {
            SpinLockCpuGuard mg(g_ext4_lock);
            if (ent->gen != g0) __atomic_add_fetch(&g_e4_st_regen, 1, __ATOMIC_RELAXED);
        }
        if (MountEpoch() != epoch0) { r = -5; __atomic_add_fetch(&g_e4_st_eio, 1, __ATOMIC_RELAXED); }
        if (r > 0 && g_e4_map_wrote) g_e4_map_overlay(dev_id, ino, off, kbuf, (uint32_t)r);
    }
    if (advance && (r < 0 || (uint64_t)r < want)) {
        uint64_t got = r > 0 ? (uint64_t)r : 0;
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        Ext4File* f = &g_e4_files[fd];
        if (e4_live(f, this) && f->gen == slot_gen && f->offset == off + want) f->offset = off + got;
    }
    ic_release(ent);
    return r;
}

int Ext4Vol::ReadFd(int fd, void* kbuf, uint32_t len, uint32_t gen) { return rd_fd(fd, true, 0, kbuf, len, gen); }
int Ext4Vol::PReadFd(int fd, uint64_t off, void* kbuf, uint32_t len, uint32_t gen) { return rd_fd(fd, false, off, kbuf, len, gen); }

// lock-free walks run the read-only walk with no lock held. They keep the answer only when the
// namespace seqlock and the mount epoch did not move across it. An odd seqlock means a namespace
// mutator is in flight, so the walk waits briefly and retries, at most E4_META_TRIES times. If the
// seqlock never settles, one exclusive walk runs under NS(write).
#define E4_META_TRIES 8

// wait briefly for an in-flight namespace mutator (seq odd) to finish, so the next validated
// attempt starts from an even snapshot. bounded; the caller freezes if it never settles.
void Ext4Vol::e4_meta_settle() {
    for (uint32_t i = 0; i < 1024u; i++) {
        if ((__atomic_load_n(&SS->g_e4_meta_seq, __ATOMIC_SEQ_CST) & 1u) == 0) return;
        __asm__ __volatile__("pause" ::: "memory");
    }
}

int Ext4Vol::StatPathFast(const char* path, Ext4Inode* out) {
    if (!path || !out) return -2;
    __atomic_add_fetch(&g_e4_st_mwalk, 1, __ATOMIC_RELAXED);
    for (int a = 0; a < E4_META_TRIES; a++) {
        uint32_t s0 = MetaSeq();
        if (s0 & 1u) { e4_meta_settle(); continue; }
        uint32_t e0 = MountEpoch();
        if (!mounted) return -2;
        Ext4Inode in;
        uint32_t ino = 0;
        int r = PathWalk(path, &ino);
        if (r == 0) r = ReadInode(ino, &in);
        if (MetaSeq() == s0 && MountEpoch() == e0 && mounted) {
            if (r != 0) return -2;
            *out = in;
            return 0;
        }
        __atomic_add_fetch(&g_e4_st_mretry, 1, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch(&g_e4_st_mbusy, 1, __ATOMIC_RELAXED);
    E4NsGuard ns(this, E4NS_WRITE);
    if (!mounted) return -2;
    Ext4Inode in;
    uint32_t ino = 0;
    if (PathWalk(path, &ino) != 0 || ReadInode(ino, &in) != 0) return -2;
    *out = in;
    return 0;
}

int Ext4Vol::ListDirFast(const char* path, Ext4DirInfo* entries, int max, uint32_t start) {
    if (!path || !entries || max <= 0) return -2;
    __atomic_add_fetch(&g_e4_st_mwalk, 1, __ATOMIC_RELAXED);
    for (int a = 0; a < E4_META_TRIES; a++) {
        uint32_t s0 = MetaSeq();
        if (s0 & 1u) { e4_meta_settle(); continue; }
        uint32_t e0 = MountEpoch();
        if (!mounted) return -1;
        int n = ListDir(path, entries, max, start);
        if (MetaSeq() == s0 && MountEpoch() == e0 && mounted) return n < 0 ? -1 : n;
        __atomic_add_fetch(&g_e4_st_mretry, 1, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch(&g_e4_st_mbusy, 1, __ATOMIC_RELAXED);
    E4NsGuard ns(this, E4NS_WRITE);
    if (!mounted) return -1;
    int n = ListDir(path, entries, max, start);
    return n < 0 ? -1 : n;
}

// open without kls: the walk and the inode load are validated like the stat. a slot taken by an
// overlapped attempt is closed again before the retry (the unpin gives a pinned orphan back to
// the deferred free, which is the right outcome if an unlink did land).
int Ext4Vol::OpenFast(const char* path, uint8_t flags) {
    if (!path) return -1;
    __atomic_add_fetch(&g_e4_st_mwalk, 1, __ATOMIC_RELAXED);
    for (int a = 0; a < E4_META_TRIES; a++) {
        uint32_t s0 = MetaSeq();
        if (s0 & 1u) { e4_meta_settle(); continue; }
        uint32_t e0 = MountEpoch();
        if (!mounted) return -1;
        int fd = Open(path, flags);
        if (MetaSeq() == s0 && MountEpoch() == e0 && mounted) return fd >= 0 ? fd : -1;
        if (fd >= 0) Close(fd);
        __atomic_add_fetch(&g_e4_st_mretry, 1, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch(&g_e4_st_mbusy, 1, __ATOMIC_RELAXED);
    E4NsGuard ns(this, E4NS_WRITE);
    if (!mounted) return -1;
    return Open(path, flags);
}

// counters for the ext4test report: reads, gen changes seen at revalidation, pool waits, eio
void Ext4Vol::RdStats(uint64_t* out4) {
    out4[0] = __atomic_load_n(&g_e4_st_reads, __ATOMIC_RELAXED);
    out4[1] = __atomic_load_n(&g_e4_st_regen, __ATOMIC_RELAXED);
    out4[2] = __atomic_load_n(&g_e4_st_poolwait, __ATOMIC_RELAXED);
    out4[3] = __atomic_load_n(&g_e4_st_eio, __ATOMIC_RELAXED);
}

int Ext4Vol::Read(int fd, void* buf, uint32_t len) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES) return -1;
    if (!DmaSafe(buf, len)) return -14;          // never read a user buffer through DMA
    Ext4Inode in;
    uint64_t off;
    uint32_t slot_gen = 0, ino = 0;
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        if (!mounted) return -1;     // runtime unmount
        Ext4File* f = &g_e4_files[fd];
        Ext4InodeEnt* ent = nullptr;
        Ext4Inode* src = fd_inode_locked(f, &ent);
        if (!src) return -1;
        in = *src;                               // snapshot; a concurrent write is a legal read race
        if (ent) ino = ent->ino;                 // a block-stored tree is re-walked under the inode lock below
        off = f->offset;
        slot_gen = f->gen;
    }
    // a block-stored extent tree is walked under this inode's lock (see e4_tree_in_blocks).
    E4InoGuard ig(this, ino, ino && e4_tree_in_blocks(&in));
    int r = rd_bounced(&in, off, len, buf);
    if (r > 0 && ino && g_e4_map_wrote) g_e4_map_overlay(dev_id, ino, off, buf, (uint32_t)r);
    if (r > 0) {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        Ext4File* f = &g_e4_files[fd];
        if (e4_live(f, this) && f->gen == slot_gen) f->offset = off + (uint64_t)r;
    }
    return r;
}

int Ext4Vol::Write(int fd, const void* buf, uint32_t len) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES) return -1;
    if (!DmaSafe(buf, len)) return -14;          // the block layer only takes kernel buffers
    E4JbdTxGuard jtx(this);                            // step d: one user operation == one jbd2 transaction
    Ext4Inode* pin = nullptr;
    Ext4InodeEnt* ent = nullptr;
    uint64_t off = 0;
    uint32_t ino = 0;
    uint32_t slot_gen = 0;
    bool temp_ref = false;
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        if (!mounted) return -1;     // runtime unmount
        Ext4File* f = &g_e4_files[fd];
        pin = fd_inode_locked(f, &ent);
        if (!pin) return -1;
        if (!(f->flags & 2)) return -1;          // not writable
        off = f->offset;
        ino = ent ? ent->ino : f->inode_num;
        slot_gen = f->gen;
        // a concurrent close of the last alias, followed by an Open that reuses the slot, could free
        // the shared entry while the DMA is in flight. It also pins legacy slots.
        if (ent) { __atomic_add_fetch(&ent->refs, 1u, __ATOMIC_SEQ_CST); temp_ref = true; }
    }
    // takes this inode's lock, not the global token. A second fd on the same inode waits here,
    // so neither one clobbers the other.
    int r;
    {
        E4InoGuard ig(this, ino);
        if (ent) {
            // readers without a lock copy ent->inode under g_ext4_lock, so the write works on a private
            // copy. The copy is published with the generation bump in one short section under 5b and 6b.
            // A reader sees the whole old inode or the whole new one, never a half-linked block map.
            // No lock is held across the device writes inside wr_bounced.
            Ext4Inode work;
            { e4_lock_init(); SpinLockCpuGuard mg(g_ext4_lock); work = ent->inode; }
            const uint64_t sz0 = work.i_size_lo | ((uint64_t)work.i_size_high << 32);
            r = wr_bounced(&work, ino, off, len, buf, nullptr);
            if (r > 0 && g_e4_map_wrote) g_e4_map_wrote(dev_id, ino, sz0, off, buf, (uint32_t)r);
            {
                e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
                SpinLockCpuGuard mg(g_ext4_lock);
                ent->inode = work;
                ent->gen++;
            }
        } else {
            r = wr_bounced(pin, ino, off, len, buf, nullptr);
        }
    }
    if (r > 0) {
        if (ent) {
            e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
            Ext4File* f = &g_e4_files[fd];
            if (e4_live(f, this) && f->gen == slot_gen) f->offset = off + (uint64_t)r;
        } else {
            e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
            Ext4File* f = &g_e4_files[fd];
            if (e4_live(f, this) && f->gen == slot_gen) f->offset = off + (uint64_t)r;
        }
    }
    if (temp_ref) ic_release(ent);
    return r;
}

// the writer token makes this the only writer of fs metadata and this inode.
int Ext4Vol::WriteFd(int fd, uint32_t gen, bool append, uint64_t pos, const void* kbuf, uint32_t len) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES) return -9;
    if (!kbuf) return -14;
    if (len == 0) return 0;
    if (!DmaSafe(kbuf, len)) return -14;          // the block layer only takes kernel buffers
    if (e4_ext4_global()) return -22;             // legacy per-fd inode model: Write() under kls
    if (IsReadOnly()) return -30;                 // read-only (dirty journal, or a journal abort: R1): EROFS
    E4JbdTxGuard jtx(this);                             // step d: grow + publish this write atomically
    Ext4InodeEnt* ent = nullptr;
    uint32_t ino = 0, slot_gen = 0;
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        if (!mounted) return -5;
        Ext4File* f = &g_e4_files[fd];
        if (!e4_live(f, this) || f->ic < 0 || f->ic >= (int32_t)ic_cap) return -9;
        if (gen && f->gen != gen) return -9;      // closed + reopened since this LinuxFd opened it
        if (!(f->flags & 2)) return -9;           // not open for writing: EBADF like linux
        ent = &inode_cache[f->ic];
        __atomic_add_fetch(&ent->refs, 1u, __ATOMIC_SEQ_CST);   // pin across the I/O
        ino = ent->ino;
        slot_gen = f->gen;
    }
    // this inode's lock, not the global token. Writers on different files run their allocation,
    // extent insert and write-back in parallel. Two writers on the same inode still wait here,
    // so the snapshot below cannot lose an update. The data path takes no token under the
    // per-inode locks, but the namespace ops still take it.
    E4InoGuard ig(this, ino);
    // L3: an unmount that started while this write waited for the inode lock. With the
    // journal off nothing else orders the two (the write holds no namespace lock or token), and a
    // forced unmount may be an eject: nothing may reach the device after it. Unmount takes each
    // open slot's inode lock before closing it, so a write that got the lock first finishes first.
    {
        bool gone;
        {
            e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
            gone = !mounted;
        }
        if (gone) { ic_release(ent); return -9; }
    }
    Ext4Inode work;
    e4_snapshot(ent, &work);
    int r;
    if ((work.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR) {
        r = -21;                                  // EISDIR
    } else {
        uint64_t sz = work.i_size_lo | ((uint64_t)work.i_size_high << 32);
        uint64_t at = append ? sz : pos;
        // the classic map reaches 12 + p + p^2 + p^3 blocks, an extent file 2^32
        uint64_t p1 = block_size / 4, maxb = 0xFFFFFFFFull;
        if (!(work.i_flags & EXT4_EXTENTS_FL)) {
            uint64_t m = EXT4_NDIR_BLOCKS + p1 + p1 * p1 + p1 * p1 * p1;
            if (m < maxb) maxb = m;
        }
        uint64_t end = at + (uint64_t)len;
        if (end < at || (end + block_size - 1) / block_size > maxb) {
            r = -27;                              // EFBIG
        } else {
            const uint8_t* s = (const uint8_t*)kbuf;
            uint32_t done = 0;
            int err = 0;
            // datapath: wr_bounced takes the whole kbuf straight down when it is one contiguous
            // kernel range (it is: DmaSafe verified above), so this fd write is one allocation +
            // one extent insert + one inode write-back, not one per 64 KiB. (datapath)
            int w = wr_bounced(&work, ino, at, len, s, &err);
            if (w > 0) done = (uint32_t)w;
            if (w <= 0 || done < len) err = err ? err : -5;
            // publish even after a failure: the blocks that did get linked and their
            // i_blocks are in work, and work is what WriteInodeData wrote back
            e4_publish(ent, &work);
            if (done && g_e4_map_wrote) g_e4_map_wrote(dev_id, ino, sz, at, s, done);
            if (append && done) {
                e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
                Ext4File* f = &g_e4_files[fd];
                if (e4_live(f, this) && f->gen == slot_gen) f->offset = at + done;
            }
            if (err) __atomic_add_fetch(&g_e4_st_wfail, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&g_e4_st_writes, 1, __ATOMIC_RELAXED);
            r = done ? (int)done : err;
        }
    }
    ic_release(ent);
    return r;
}

// the shared pages of mapped files live in ls_e4map.cpp; null until the first MAP_SHARED mapping
// of a file on a volume. wrote and sized run under the inode lock.
void (*g_e4_map_wrote)(uint32_t dev, uint32_t ino, uint64_t old_size, uint64_t off, const void* data, uint32_t len) = nullptr;
void (*g_e4_map_sized)(uint32_t dev, uint32_t ino, uint64_t old_size, uint64_t new_size) = nullptr;
void (*g_e4_map_overlay)(uint32_t dev, uint32_t ino, uint64_t off, void* buf, uint32_t len) = nullptr;
void (*g_e4_map_sync)(Ext4Vol* v, bool yield) = nullptr;

int Ext4Vol::FdIdent(int fd, uint32_t gen, uint32_t* dev, uint32_t* ino) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES || e4_ext4_global()) return -9;
    e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
    const Ext4File* f = &g_e4_files[fd];
    if (!e4_live(f, this) || (gen && f->gen != gen) || f->ic < 0 || f->ic >= (int32_t)ic_cap) return -9;
    *dev = dev_id;
    *ino = inode_cache[f->ic].ino;
    return 0;
}

// a second description of the file an open slot names, whatever its path is by now
int Ext4Vol::OpenSame(int fd, uint32_t gen, uint8_t flags) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES || e4_ext4_global()) return -9;
    e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
    const Ext4File* o = &g_e4_files[fd];
    if (!mounted || !e4_live(o, this) || (gen && o->gen != gen) || o->ic < 0 || o->ic >= (int32_t)ic_cap) return -9;
    for (int k = 0; k < EXT4_MAX_OPEN_FILES; k++) {
        const int i = (int)((g_e4_files_next + (uint32_t)k) % EXT4_MAX_OPEN_FILES);
        Ext4File* f = &g_e4_files[i];
        if (f->open) continue;
        g_e4_files_next = (uint32_t)i + 1;
        f->vol = this;
        f->inode_num = o->inode_num;
        f->ic = o->ic;
        __atomic_add_fetch(&inode_cache[f->ic].refs, 1u, __ATOMIC_SEQ_CST);
        const uint32_t ng = f->gen + 1; f->gen = ng ? ng : 1;
        f->aliases = 1;
        f->offset = 0;
        f->flags = flags;
        f->open = true;
        return i;
    }
    return -23;
}

// a mapped page back to its file, never past its end. `src` hands out the bytes once the inode
// lock is held, so no write(2) lands between the copy and the write; null = nothing to do.
int Ext4Vol::WriteBackFd(int fd, uint32_t gen, uint64_t pos, uint32_t len, const void* (*src)(void*), void* ctx) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES || e4_ext4_global()) return -9;
    if (IsReadOnly()) return -30;
    E4JbdTxGuard jtx(this);
    Ext4InodeEnt* ent = nullptr;
    uint32_t ino = 0;
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        const Ext4File* f = &g_e4_files[fd];
        if (!mounted || !e4_live(f, this) || f->gen != gen || f->ic < 0 || f->ic >= (int32_t)ic_cap) return -9;
        ent = &inode_cache[f->ic];
        __atomic_add_fetch(&ent->refs, 1u, __ATOMIC_SEQ_CST);
        ino = ent->ino;
    }
    int r = 0;
    {
        E4InoGuard ig(this, ino);
        bool gone;
        { e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock); gone = !mounted; }
        Ext4Inode work;
        e4_snapshot(ent, &work);
        const uint64_t sz = work.i_size_lo | ((uint64_t)work.i_size_high << 32);
        const void* p = nullptr;
        if (gone) r = -9;
        else if (pos < sz && (p = src(ctx)) != nullptr) {
            if (len > sz - pos) len = (uint32_t)(sz - pos);
            int err = 0;
            const int w = wr_bounced(&work, ino, pos, len, p, &err);
            e4_publish(ent, &work);
            r = w == (int)len ? 0 : err ? err : -5;
        }
    }
    ic_release(ent);
    return r;
}

// plain write(): claims [off, off+len) of the shared fd offset up front, so two threads on
// one fd write disjoint ranges.
int Ext4Vol::WrReserve(int fd, uint32_t gen, uint64_t len, uint64_t* off_out, uint32_t* slot_gen_out) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES || !off_out || !slot_gen_out) return -9;
    e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
    if (!mounted) return -5;
    Ext4File* f = &g_e4_files[fd];
    if (!e4_live(f, this) || f->ic < 0 || f->ic >= (int32_t)ic_cap) return -9;
    if (gen && f->gen != gen) return -9;
    if (!(f->flags & 2)) return -9;
    uint64_t off = f->offset;
    if (off + len < off) return -27;
    f->offset = off + len;
    *off_out = off;
    *slot_gen_out = f->gen;
    return 0;
}

void Ext4Vol::WrStats(uint64_t* out2) {
    out2[0] = __atomic_load_n(&g_e4_st_writes, __ATOMIC_RELAXED);
    out2[1] = __atomic_load_n(&g_e4_st_wfail, __ATOMIC_RELAXED);
}
// kurono.ext4.holeprobe=1: reads that fell in a hole below i_size (see e4_hole_probe)
void Ext4Vol::HoleStats(uint64_t* out) {
    if (out) *out = __atomic_load_n(&g_e4_holes, __ATOMIC_RELAXED);
}

// TEST ONLY (tools/ext4host fault phase): arm a fault-injected ENOSPC at the Nth block allocation
// from now (0 = never; negative = dry run, count only), and read back how many were attempted.
void Ext4Vol::SetAllocFail(int nth) { g_e4_alloc_fail = nth; g_e4_alloc_seen = 0; }
int  Ext4Vol::AllocFailCount() { return g_e4_alloc_seen; }

// TEST ONLY: how many fresh blocks an insert of `logical` into `ino`'s extent tree would need
// (0 = fits, no split; negative = errno). Reads the inode and runs the reservation's own count.
int Ext4Vol::CountSplitFor(uint32_t ino, uint32_t logical) {
    Ext4Inode in;
    if (ReadInode(ino, &in) != 0) return -1;
    if ((in.i_flags & EXT4_EXTENTS_FL) == 0) return -5;
    return ExtentCountSplit(&in, logical);
}

// TEST ONLY: insert a one-block extent [logical] -> phys into `ino`'s live inode, run the real
// ExtentInsert (so a split happens exactly as a data write's link step would), then write the inode
// back. the caller has already allocated `phys` and reserved/zeroed its data block. returns 0 on
// success or the ExtentInsert errno (in which case the tree is unchanged).
int Ext4Vol::InsertFor(uint32_t ino, uint32_t logical, uint64_t phys) {
    if (!mounted || IsReadOnly()) return -30;
    E4InoGuard ig(this, ino);
    Ext4Inode in;
    if (ReadInode(ino, &in) != 0) return -1;
    int rc = ExtentInsert(&in, ino, logical, phys, 1);
    if (rc != 0) return rc;
    // ExtentInsert counts only the metadata (split) blocks it allocates; the one-block DATA extent
    // it just linked is this file's too, and i_size must cover it (or e2fsck reports blocks beyond
    // EOF). A real data write does both itself; here a test drives the link step directly.
    in.i_blocks_lo += block_size / 512;
    uint64_t end = ((uint64_t)logical + 1) * block_size;
    uint64_t sz = in.i_size_lo | ((uint64_t)in.i_size_high << 32);
    if (end > sz) {
        in.i_size_lo = (uint32_t)(end & 0xFFFFFFFF);
        in.i_size_high = (uint32_t)(end >> 32);
    }
    inode_write_back(ino, &in);
    return 0;
}

// TEST ONLY: fold the extent map that `logical` falls under into `acc`: the inline root's i_block
// and the bytes of every block-stored node on the descent path to the target leaf. A split
// rewrites those nodes in place, so a failed insert that changes this digest orphaned an upper
// half - the corruption the reservation fixes. O(depth) reads.
int Ext4Vol::ExtentPathDigest(uint32_t ino, uint32_t logical, uint64_t* acc) {
    Ext4Inode in;
    if (ReadInode(ino, &in) != 0) return -2;
    const Ext4ExtentHeader* re = (const Ext4ExtentHeader*)in.i_block;
    if (re->eh_magic != 0xF30A) return -4;
    uint64_t x = *acc;
    for (uint32_t i = 0; i < EXT4_N_BLOCKS; i++) x = (x ^ in.i_block[i]) * 0x100000001B3ull;
    uint64_t child = 0;
    if (re->eh_depth >= 1) {
        const Ext4ExtentIdx* rix = (const Ext4ExtentIdx*)(re + 1);
        uint16_t rn = re->eh_entries;
        if (rn == 0 || rn > e4_ext_cap(true, block_size)) { *acc = x; return -5; }
        int at = e4_ext_idx_find(rix, rn, logical);
        child = rix[at].ei_leaf_lo | ((uint64_t)rix[at].ei_leaf_hi << 32);
    }
    uint8_t* buf = (uint8_t*)BAlloc(block_size);
    if (!buf) { *acc = x; return -12; }
    for (int h = (int)re->eh_depth - 1; h >= 1 && child; h--) {
        if (ReadBlock(child, buf) != 0) { BFree(buf); *acc = x; return -5; }
        const Ext4ExtentHeader* nh = (const Ext4ExtentHeader*)buf;
        if (nh->eh_magic != 0xF30A || nh->eh_depth != (uint16_t)h) {
            BFree(buf); *acc = x; return -5;
        }
        for (uint32_t i = 0; i < block_size; i++) x = (x ^ buf[i]) * 0x100000001B3ull;
        uint16_t nn = nh->eh_entries;
        if (nn == 0 || nn > e4_ext_cap(false, block_size)) { BFree(buf); *acc = x; return -5; }
        const Ext4ExtentIdx* ix = (const Ext4ExtentIdx*)(nh + 1);
        int a = e4_ext_idx_find(ix, nn, logical);
        child = ix[a].ei_leaf_lo | ((uint64_t)ix[a].ei_leaf_hi << 32);
    }
    if (child) {                              // fold the target leaf too
        if (ReadBlock(child, buf) == 0)
            for (uint32_t i = 0; i < block_size; i++) x = (x ^ buf[i]) * 0x100000001B3ull;
    }
    BFree(buf);
    *acc = x;
    return 0;
}

// TEST ONLY: drive one whole deep-split step with an ENOSPC armed at the k-th allocation, and
// classify the outcome for the fault phase. The map on the target descent path is digested before
// and after; an ENOSPC insert that leaves it unchanged means the reservation did its job.
int Ext4Vol::SplitFaultTest(uint32_t ino, uint32_t logical, int k) {
    if (!mounted || IsReadOnly()) return -30;
    uint64_t before = 0;
    if (ExtentPathDigest(ino, logical, &before) != 0) return -3;

    // allocate a data block for the new extent, then run the real insert under the fault
    uint64_t phys = 0;
    if (AllocBlock((ino - 1) / inodes_per_group, &phys) != 0) return -6;
    SetAllocFail(k);
    int rc = InsertFor(ino, logical, phys);
    SetAllocFail(0);

    uint64_t after = 0;
    if (ExtentPathDigest(ino, logical, &after) != 0) return -7;

    if (rc == 0) return 1;                 // the insert succeeded
    FreeBlock(phys);                       // the new extent was not linked: do not leak its block
    if (after == before) return 0;         // failed AND the path is exactly as before: the fix
    return -1;                             // failed AND the path changed: orphaned upper half
}

// give the unwritten tail of a reservation back, if nobody moved the offset since
void Ext4Vol::WrSettle(int fd, uint32_t slot_gen, uint64_t off, uint64_t want, uint64_t got) {
    if (got >= want || fd < 0 || fd >= EXT4_MAX_OPEN_FILES) return;
    e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
    Ext4File* f = &g_e4_files[fd];
    if (e4_live(f, this) && f->gen == slot_gen && f->offset == off + want) f->offset = off + got;
}

int Ext4Vol::Seek(int fd, int64_t offset, int whence) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES) return -1;
    e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
    if (!mounted) return -1;         // runtime unmount
    Ext4File* f = &g_e4_files[fd];
    Ext4Inode* in = fd_inode_locked(f, nullptr);
    if (!in) return -1;

    uint64_t sz = in->i_size_lo | ((uint64_t)in->i_size_high << 32);

    int64_t new_pos;
    if (whence == 0) new_pos = offset;
    else if (whence == 1) new_pos = (int64_t)f->offset + offset;
    else if (whence == 2) new_pos = (int64_t)sz + offset;
    else return -1;

    if (new_pos < 0) new_pos = 0;
    f->offset = (uint64_t)new_pos;
    return 0;
}

int64_t Ext4Vol::FileSize(const char* path) {
    Ext4Inode in;
    if (ReadInodeByPath(path, &in) != 0) return -1;
    return (int64_t)(in.i_size_lo | ((uint64_t)in.i_size_high << 32));
}

//  directory listing

int Ext4Vol::ListDir(const char* path, Ext4DirInfo* entries, int max, uint32_t start) {
    if (!mounted) return -1;

    uint32_t dir_ino;
    if (PathWalk(path, &dir_ino) != 0) return -1;

    Ext4Inode dir;
    if (ReadInode(dir_ino, &dir) != 0) return -1;
    if ((dir.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) return -1;

    uint64_t dir_size = dir.i_size_lo |
                        ((uint64_t)dir.i_size_high << 32);
    int count = 0;
    uint32_t seen = 0;   // valid entries walked, so getdents can resume past `start`

    uint8_t* buf = (uint8_t*)BAlloc(block_size);
    if (!buf) return -1;

    const bool at = (start & EXT4_LIST_AT) != 0;
    const uint32_t from = start & ~EXT4_LIST_AT;
    uint64_t pos = at ? from / block_size * (uint64_t)block_size : 0;
    while (pos < dir_size && count < max) {
        uint32_t logical = (uint32_t)(pos / block_size);
        bool use_extents = (dir.i_flags & EXT4_EXTENTS_FL) != 0;
        uint64_t phys = use_extents
                        ? ExtentLogicalToPhysical(&dir, logical)
                        : BlockMapLogical(&dir, logical);
        if (phys == 0) { pos += block_size; continue; }
        if (ReadBlock(phys, buf) != 0) { BFree(buf); return -5; }   // a failed block is an error, never the end of the listing

        uint32_t off = 0;
        while (off < block_size && count < max) {
            Ext4DirEntry2* de = (Ext4DirEntry2*)(buf + off);
            // validate rec_len before trusting it (header 8 bytes, fits the
            // block, name fits the record). a corrupt rec_len/name_len would
            // OOB-read the name out of the block or desync the walk.
            if (de->rec_len < 8 || off + de->rec_len > block_size ||
                (uint32_t)8 + de->name_len > de->rec_len) { BFree(buf); return -5; }   // corrupt record: an error, never a short listing

            if (de->inode != 0) {
                if (at ? pos + off < from : seen++ < start) { off += de->rec_len; continue; }   // resume past getdents' cursor
                // copy entry info
                int nl = de->name_len;
                if (nl > EXT4_NAME_LEN) nl = EXT4_NAME_LEN;
                memcpy(entries[count].name, de->name, nl);
                entries[count].name[nl] = 0;
                entries[count].inode = de->inode;
                entries[count].file_type = de->file_type;
                entries[count].place = (uint32_t)(pos + off) + 1;

                // read child inode for size/mode; a failed stat ends the listing with an error
                Ext4Inode child;
                if (ReadInode(de->inode, &child) != 0) { BFree(buf); return -5; }
                entries[count].size = child.i_size_lo;
                entries[count].mode = child.i_mode;
                entries[count].uid = child.i_uid;
                entries[count].gid = child.i_gid;
                count++;
            }
            off += de->rec_len;
        }
        pos += block_size;
    }

    BFree(buf);
    return count;
}

//  high-level metadata ops

int Ext4Vol::Stat(const char* path, Ext4Inode* out) {
    if (!mounted) return -19;   // sup #7
    return ReadInodeByPath(path, out);
}

bool Ext4Vol::Exists(const char* path) {
    uint32_t ino;
    return PathWalk(path, &ino) == 0;
}

bool Ext4Vol::IsDir(const char* path) {
    Ext4Inode in;
    if (ReadInodeByPath(path, &in) != 0) return false;
    return (in.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR;
}

bool Ext4Vol::IsFile(const char* path) {
    Ext4Inode in;
    if (ReadInodeByPath(path, &in) != 0) return false;
    return (in.i_mode & EXT4_S_IFMT) == EXT4_S_IFREG;
}

// a path reader pins the inode-cache entry for its whole read. the deferred free
// of an unlinked inode waits for this pin like it waits for open fds.
Ext4InodeEnt* Ext4Vol::PinPath(const char* path, Ext4Inode* snap) {
    uint32_t ino;
    if (PathWalk(path, &ino) != 0) return nullptr;
    Ext4InodeEnt* ent = ic_acquire(ino);
    if (!ent) return nullptr;
    e4_snapshot(ent, snap);
    bool orphan;
    { e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock); orphan = ent->orphan; }
    if (!orphan && snap->i_links_count == 0) { ic_release(ent); return nullptr; }
    return ent;
}

int Ext4Vol::ReadLink(const char* path, char* buf, int max) {
    if (!buf || max <= 0) return -1;
    if (!DmaSafe(buf, (uint32_t)max)) return -14;
    Ext4Inode in;
    Ext4InodeEnt* pin = e4_ext4_global() ? nullptr : PinPath(path, &in);
    if (!pin && ReadInodeByPath(path, &in) != 0) return -1;
    struct PinDrop { Ext4Vol* v; Ext4InodeEnt* e; ~PinDrop() { if (e) v->ic_release_pub(e); } } pd{this, pin};
    if ((in.i_mode & EXT4_S_IFMT) != EXT4_S_IFLNK) return -1;

    uint64_t sz = in.i_size_lo;
    if (sz > (uint64_t)(max - 1)) sz = max - 1;

    // fast symlink: target stored inline in i_block
    if (sz < 60 && !(in.i_flags & EXT4_EXTENTS_FL)) {
        memcpy(buf, in.i_block, (uint32_t)sz);
        buf[sz] = 0;
        return (int)sz;
    }

    // slow symlink: data in blocks. a block-stored extent tree is walked under the inode lock
    // (see e4_tree_in_blocks); the pin above keeps the entry, so its ino is stable.
    const bool blk = pin && e4_tree_in_blocks(&in);
    E4InoGuard ig(this, pin ? pin->ino : 0u, blk);
    int r = rd_bounced(&in, 0, (uint32_t)sz, buf);
    if (r > 0) buf[r] = 0;
    return r;
}

//  write operations (create, unlink, mkdir)

// the file_type byte of a dirent for an inode mode.
static uint8_t e4_ftype_of(uint16_t mode) {
    switch (mode & EXT4_S_IFMT) {
        case EXT4_S_IFDIR: return EXT4_FT_DIR;
        case EXT4_S_IFREG: return EXT4_FT_REG_FILE;
        case EXT4_S_IFLNK: return EXT4_FT_SYMLINK;
        case 0x2000: return EXT4_FT_CHRDEV;
        case 0x6000: return EXT4_FT_BLKDEV;
        case 0x1000: return EXT4_FT_FIFO;
        case 0xC000: return EXT4_FT_SOCK;
        default: return EXT4_FT_UNKNOWN;
    }
}

// a fresh in-memory inode. on a filesystem WITHOUT the extents feature it is a classic block-map
// inode (EXT4_EXTENTS_FL would be an e2fsck error there and the map could never be read by
// anything else); with extents it carries a valid empty depth-0 header so the readers do not
// misparse zeroes.
void Ext4Vol::InitInode(Ext4Inode* in, uint16_t mode, uint16_t links) {
    memset(in, 0, sizeof(*in));
    in->i_mode = mode;
    in->i_links_count = links;
    uint32_t now = e4_now_secs();
    in->i_atime = in->i_ctime = in->i_mtime = now;
    if (inode_size >= 160) { in->i_extra_isize = 32; in->i_crtime = now; }
    if (sb.s_feature_incompat & 0x40) {
        in->i_flags = EXT4_EXTENTS_FL;
        Ext4ExtentHeader* eh = (Ext4ExtentHeader*)in->i_block;
        eh->eh_magic = 0xF30A;
        eh->eh_entries = 0;
        eh->eh_max = 4;
        eh->eh_depth = 0;
    }
}

// one name's worth of link goes away from a shared entry: publish under 5b->6b, mark it orphan
// when it hit zero (the blocks and the inode are reaped by the last ic_release), write the image
// back with nothing held. the caller holds a reference and releases it afterwards.
void Ext4Vol::DropLink(Ext4InodeEnt* e, bool is_dir) {
    // the link count and timestamps are part of this inode's image, so its lock is taken.
    E4InoGuard ig(this, e->ino);
    Ext4Inode copy;
    bool list = false;
    {
        e4_lock_init();
        SpinLockCpuGuard g(g_ext4_fd_lock);
        SpinLockCpuGuard mg(g_ext4_lock);
        Ext4Inode* fp = &e->inode;
        if (is_dir) fp->i_links_count = 0;
        else if (fp->i_links_count > 0) fp->i_links_count--;
        fp->i_ctime = e4_now_secs();
        if (fp->i_links_count == 0) {
            // POSIX: an unlinked inode with open fds stays allocated until the last close
            // (deferred free in ic_release). unlike before, that free now returns its blocks.
            fp->i_dtime = DTime();
            list = !e->orphan;
            e->orphan = true;
        }
        e->gen++;
        copy = *fp;
    }
    if (list && e4jbd_tx_held_here()) OrphanAdd(e->ino);   // the last ic_release takes it off again
    inode_write_back(e->ino, &copy);
}

// true when dir 'anc' is 'dir' or one of its ancestors (walks ".." to the root, bounded)
bool Ext4Vol::IsAncestor(uint32_t anc, uint32_t dir) {
    for (int i = 0; i < 256; i++) {
        if (dir == anc) return true;
        if (dir == EXT4_ROOT_INO) return false;
        Ext4Inode d;
        if (ReadInode(dir, &d) != 0) return true;       // unreadable: refuse the move
        uint32_t up = 0;
        if (DirLookup(&d, "..", &up) != 0 || up == dir || up == 0) return true;
        dir = up;
    }
    return true;
}

// the caller must already hold the namespace read lock and the parent's directory
// lock. taking the namespace lock again would spin behind a waiting writer.
int Ext4Vol::CreateFileAt(uint32_t parent_ino, const char* name, uint16_t mode,
                       uint32_t* ino_out) {
    if (!mounted) return -1;
    if (!name || name[0] == 0) return -22;
    if (e4_seq(name, ".") || e4_seq(name, "..")) return -17;
    E4MetaWr mw(this);   // namespace seqlock for the lock-free walks
    E4DirGuard dg(this, parent_ino);   // this directory's entry array: lookup+create is atomic per dir

    Ext4Inode pd;
    if (ReadInode(parent_ino, &pd) != 0) return -5;
    if ((pd.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) return -20;

    // allocate new inode
    uint32_t grp = (parent_ino - 1) / inodes_per_group;
    uint32_t new_ino;
    if (AllocInode(grp, &new_ino) != 0) return -28;

    // initialize inode
    Ext4Inode new_in;
    InitInode(&new_in, (uint16_t)(EXT4_S_IFREG | (mode & 07777)), 1);

    // write inode (full size, with its metadata checksum)
    inode_write_back(new_ino, &new_in);

    // add directory entry. DirAddEntry checks for the name in the same pass, so a create no
    // longer needs a separate EEXIST directory scan in front of it. -17 = the name already
    // exists (a racing creator): give the inode back and report the existing ino.
    uint32_t existing = 0;
    int ar = DirAddEntry(parent_ino, new_ino, name, EXT4_FT_REG_FILE, &existing);
    if (ar == -17) {
        int fr = FreeUnusedInode(new_ino);
        if (fr != 0) return fr;
        if (ino_out) *ino_out = existing;
        return -17;
    }
    if (ar != 0) {
        int fr = FreeUnusedInode(new_ino);
        return fr != 0 ? fr : -28;
    }
    if (ino_out) *ino_out = new_ino;
    return 0;
}

// creates a new regular file that already holds `data`, for the new-file path of WriteFile. The write
// order is the reachability contract: inode bit, block bits, data, the descriptors (once, coalesced),
// the inode image once with its extent and size, and the dirent last.
#define E4_CREATE_DATA_MAX (64u * 1024u)
static bool e4_createdata_on() {
    static int v = -1;
    if (v < 0) v = e4_boot_flag("kurono.ext4.createdata=0") ? 0 : 1;
    return v != 0;
}
int Ext4Vol::CreateFileWithData(uint32_t parent_ino, const char* name, uint16_t mode,
                             const void* data, uint32_t len, uint32_t* ino_out) {
    if (!mounted) return -1;
    if (!name || name[0] == 0 || !data || len == 0 || len > E4_CREATE_DATA_MAX) return -22;
    if (e4_seq(name, ".") || e4_seq(name, "..")) return -17;
    E4MetaWr mw(this);                     // namespace seqlock for the lock-dropped walks
    E4DirGuard dg(this, parent_ino);       // recursive: the caller holds it
    Ext4Inode pd;
    if (ReadInode(parent_ino, &pd) != 0) return -5;
    if ((pd.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) return -20;
    uint32_t grp = (parent_ino - 1) / inodes_per_group;
    uint32_t new_ino;
    if (AllocInode(grp, &new_ino) != 0) return -28;
    Ext4Inode in;
    // a regular file, or (Symlink) a slow symlink whose target is the data
    const bool lnk = (mode & EXT4_S_IFMT) == EXT4_S_IFLNK;
    InitInode(&in, (uint16_t)((lnk ? EXT4_S_IFLNK : EXT4_S_IFREG) | (mode & 07777)), 1);
    int r;
    {
        // nobody can reach new_ino yet; the inode lock is for the helpers' recursive guards
        // (DIR -> INO is the legal order).
        E4InoGuard ig(this, new_ino);
        int err = 0;
        r = wr_bounced(&in, new_ino, 0, len, data, &err);   // blocks, data, then the inode image
    }
    if (r <= 0) {
        // nothing linked (WriteInodeData freed what it allocated): give the inode bit back.
        int fr = FreeUnusedInode(new_ino);
        if (fr != 0) return fr;
        return r < 0 ? r : -5;
    }
    if (DirAddEntry(parent_ino, new_ino, name, lnk ? EXT4_FT_SYMLINK : EXT4_FT_REG_FILE) != 0) {
        // no name: free its blocks and clear the written inode before freeing its bit
        FreeInodeBlocks(&in);
        int fr = FreeUnusedInode(new_ino);
        return fr != 0 ? fr : -28;
    }
    if (ino_out) *ino_out = new_ino;
    return r;
}

// symlink(2): a target under 60 bytes lives in i_block (a fast symlink, no extent flag, no
// blocks, the way mke2fs/Linux write it); a longer one is a one-block slow symlink written like a
// small new file (inode bit, block bit, data, inode image, dirent last). -17 the name exists,
// -36 a target of a block or more, -2 an empty target or a missing parent.
int Ext4Vol::Symlink(const char* target, const char* path) {
    if (!mounted) return -1;
    if (IsReadOnly()) return -30;
    if (!target || !path) return -22;
    if (e4_name_too_long(path)) return -36;
    uint32_t tl = 0;
    while (target[tl] && tl < 4096) tl++;
    if (tl == 0) return -2;
    if (tl >= 4096 || tl >= block_size) return -36;
    E4JbdTxGuard jtx(this);
    E4NsGuard ns(this, E4NS_READ);   // a create: a namespace reader
    E4MetaWr mw(this);
    PathBuf parent_path;
    char basename[EXT4_NAME_LEN + 1];
    if (!parent_path.ok()) return -12;
    SplitPath(path, parent_path, basename);
    if (basename[0] == 0) return -17;
    if (e4_seq(basename, ".") || e4_seq(basename, "..")) return -17;
    uint32_t pino;
    if (PathWalk(parent_path, &pino) != 0) return -2;
    E4DirGuard dg(this, pino);
    Ext4Inode pd;
    if (ReadInode(pino, &pd) != 0) return -5;
    if ((pd.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) return -20;
    uint32_t existing = 0;
    if (DirLookup(&pd, basename, &existing) == 0) return -17;
    if (tl >= 60) {
        int r = CreateFileWithData(pino, basename, (uint16_t)(EXT4_S_IFLNK | 0777), target, tl, nullptr);
        return r < 0 ? r : 0;
    }
    uint32_t grp = (pino - 1) / inodes_per_group;
    uint32_t ino;
    if (AllocInode(grp, &ino) != 0) return -28;
    Ext4Inode in;
    InitInode(&in, (uint16_t)(EXT4_S_IFLNK | 0777), 1);
    in.i_flags &= ~EXT4_EXTENTS_FL;
    memset(in.i_block, 0, sizeof(in.i_block));
    memcpy(in.i_block, target, tl);
    in.i_size_lo = tl;
    {
        E4InoGuard ig(this, ino);
        inode_write_back(ino, &in);
    }
    if (DirAddEntry(pino, ino, basename, EXT4_FT_SYMLINK) != 0) {
        int fr = FreeUnusedInode(ino);
        return fr != 0 ? fr : -28;
    }
    return 0;
}

int Ext4Vol::CreateFile(const char* path, uint16_t mode) {
    if (!mounted) return -1;
    if (IsReadOnly()) return -30;   // R1: EROFS, also after a journal abort
    if (!path) return -22;
    if (e4_name_too_long(path)) return -36;
    E4JbdTxGuard jtx(this);   // step d: one user operation == one jbd2 transaction (journal off: no-op)
    E4NsGuard ns(this, E4NS_READ);   // creates run concurrently in different directories
    E4MetaWr mw(this);   // namespace seqlock for the lock-free walks

    PathBuf parent_path;
    char basename[EXT4_NAME_LEN + 1];
    if (!parent_path.ok()) return -12;
    SplitPath(path, parent_path, basename);
    if (basename[0] == 0) return -21;
    if (e4_seq(basename, ".") || e4_seq(basename, "..")) return -17;

    uint32_t parent_ino;
    if (PathWalk(parent_path, &parent_ino) != 0) return -2;
    E4DirGuard dg(this, parent_ino);   // hold the parent dir across the create
    // CreateFileAt now detects an existing name inside its single directory pass (-17), so the
    // separate EEXIST DirLookup that scanned the whole directory is gone.
    return CreateFileAt(parent_ino, basename, mode, nullptr);
}

int Ext4Vol::WriteFile(const char* path, const void* data, uint32_t len) {
    if (!mounted) return -1;
    if (IsReadOnly()) return -30;   // R1: EROFS, also after a journal abort
    if (e4_name_too_long(path)) return -36;
    if (!DmaSafe(data, len)) return -14;   // block layer only takes kernel buffers
    E4JbdTxGuard jtx(this);   // step d: one user operation == one jbd2 transaction (journal off: no-op)

    // one directory scan decides create or open, under the directory lock.
    uint32_t ino = 0;
    bool looked_up = false;
    // this pins the inode entry while the parent's directory lock is still held.
    // acquiring it after lookup let unlink reap the inode and reuse its number.
    Ext4InodeEnt* ent = nullptr;
    int cw = 0;   // > 0: the file was created holding the data (CreateFileWithData)
    {
        E4NsGuard ns(this, E4NS_READ);   // a create takes the namespace lock as a reader
        E4MetaWr mw(this);
        PathBuf parent_path;
        char basename[EXT4_NAME_LEN + 1];
        if (!parent_path.ok()) return -12;
        SplitPath(path, parent_path, basename);
        if (basename[0]) {
            uint32_t pino = 0;
            if (PathWalk(parent_path, &pino) == 0) {
                E4DirGuard dg(this, pino);
                Ext4Inode pd;
                if (ReadInode(pino, &pd) == 0 && (pd.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR) {
                    looked_up = true;
                    if (DirLookup(&pd, basename, &ino) != 0) {
                        ino = 0;
                        // a small NEW file: one create that writes data + inode before the dirent
                        // (6 device writes instead of 8; see CreateFileWithData).
                        if (!e4_ext4_global() && e4_createdata_on() && len > 0 && len <= E4_CREATE_DATA_MAX) {
                            cw = CreateFileWithData(pino, basename, 0644, data, len, &ino);
                            if (cw <= 0) return cw == -28 ? -28 : -1;   // ENOSPC (no inode or block) reaches the caller
                            return cw;   // the inode image already holds the data; nothing to publish
                        }
                        { int cr = CreateFileAt(pino, basename, 0644, &ino); if (cr != 0) return cr == -28 ? -28 : -1; }
                    }
                    if (!e4_ext4_global() && ino) ent = ic_acquire(ino);   // pin under the dir lock
                }
            }
        }
        // the odd-path fallback below takes the read lock again through CreateFile, so it runs
        // after this scope (no reader-under-reader acquisition).
    }
    if (!looked_up) {
        // odd path (empty parent, etc): the old route, with its own error codes
        if (PathWalk(path, &ino) != 0) {
            if (CreateFile(path, 0644) != 0) return -1;
            if (PathWalk(path, &ino) != 0) return -1;
        }
    }

    if (e4_ext4_global()) {
        Ext4Inode in;
        if (ReadInode(ino, &in) != 0) return -1;
        return WriteInodeData(&in, ino, 0, len, data, nullptr);
    }
    // shares the inode with any open fd on the same ino.
    if (!ent) ent = ic_acquire(ino);            // only the odd-path fallback lands here
    if (!ent) return -1;
    // the data section runs under this inode's lock, so a concurrent WriteFd on the same ino cannot
    // publish between our snapshot and our publish. No namespace lock is held here, since it was
    // released above. A WriteFd only ever waits on the inode lock, so no cycle can form.
    Ext4Inode work;
    {
        E4InoGuard ig(this, ino);
        // by now the namespace locks are released, so an unlink can have orphaned the
        // inode. DropLink sets that under this inode's lock, so not writing is correct.
        bool orphan;
        { e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock); orphan = ent->orphan; }
        e4_snapshot(ent, &work);
        if (orphan || work.i_links_count == 0) { ic_release(ent); return -2; }
        // the change goes to a private copy, published under 5b and 6b with the generation bump. The
        // shared entry is never changed in place, since a lock-free reader takes its snapshot under 6b.
        const uint64_t sz0 = work.i_size_lo | ((uint64_t)work.i_size_high << 32);
        int r = wr_bounced(&work, ino, 0, len, data, nullptr);
        e4_publish(ent, &work);
        if (r > 0 && g_e4_map_wrote) g_e4_map_wrote(dev_id, ino, sz0, 0, data, (uint32_t)r);
        ic_release(ent);
        return r;
    }
}

int Ext4Vol::Mkdir(const char* path, uint16_t mode) {
    if (!mounted) return -1;
    if (IsReadOnly()) return -30;   // R1: EROFS, also after a journal abort
    if (!path) return -22;
    if (e4_name_too_long(path)) return -36;
    E4JbdTxGuard jtx(this);
    E4NsGuard ns(this, E4NS_READ);   // adding a child does not move a directory, so a read lock is enough
    E4MetaWr mw(this);   // namespace seqlock for the lock-free walks

    PathBuf parent_path;
    char basename[EXT4_NAME_LEN + 1];
    if (!parent_path.ok()) return -12;
    SplitPath(path, parent_path, basename);
    if (basename[0] == 0) return -2;
    if (e4_seq(basename, ".") || e4_seq(basename, "..")) return -17;

    uint32_t parent_ino;
    if (PathWalk(parent_path, &parent_ino) != 0) return -2;
    E4DirGuard dg(this, parent_ino);   // EEXIST lookup + dirent add are atomic per parent

    // check doesn't already exist. DirLookup dereferences the dir inode, so it
    // must get the PARENT inode - passing nullptr here was a guaranteed
    // null-deref crash. read the parent first.
    Ext4Inode parent_dir;
    if (ReadInode(parent_ino, &parent_dir) != 0) return -5;
    if ((parent_dir.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) return -20;
    uint32_t existing;
    if (DirLookup(&parent_dir, basename, &existing) == 0) return -17;

    uint32_t grp = (parent_ino - 1) / inodes_per_group;
    uint32_t new_ino;
    if (AllocInode(grp, &new_ino) != 0) return -28;
    uint32_t new_grp = (new_ino - 1) / inodes_per_group;
    AdjustUsedDirs(new_grp, +1);

    // initialize directory inode
    Ext4Inode new_in;
    InitInode(&new_in, (uint16_t)(EXT4_S_IFDIR | (mode & 07777)), 2);  // . and the parent's entry
    new_in.i_size_lo = block_size;

    // allocate a block for directory entries
    uint64_t dir_block;
    if (AllocBlock(grp, &dir_block) != 0) {
        AdjustUsedDirs(new_grp, -1);
        FreeInode(new_ino);
        return -28;
    }

    if (new_in.i_flags & EXT4_EXTENTS_FL) {
        // set up extent for the directory data block
        Ext4ExtentHeader* eh = (Ext4ExtentHeader*)new_in.i_block;
        eh->eh_entries = 1;
        Ext4Extent* ext = (Ext4Extent*)(eh + 1);
        ext->ee_block = 0;
        ext->ee_len = 1;
        ext->ee_start_lo = (uint32_t)(dir_block & 0xFFFFFFFF);
        ext->ee_start_hi = (uint16_t)(dir_block >> 32);
    } else {
        new_in.i_block[0] = (uint32_t)dir_block;   // classic block map, no extents feature
    }

    new_in.i_blocks_lo = block_size / 512;

    // creates the '.' and '..' entries in the new directory block. The directory data block must
    // be on disk before the inode that maps it. If power is cut between the two, a written inode
    // could be left without its block 0, and e2fsck then aborts with rc 12. Written in this order,
    // the worst case is an allocated inode that no dirent names, and fsck frees it.
    uint8_t* dbuf = (uint8_t*)BAlloc(block_size);
    if (!dbuf) {
        FreeBlock(dir_block);
        AdjustUsedDirs(new_grp, -1);
        FreeInode(new_ino);
        return -12;
    }
    memset(dbuf, 0, block_size);
    Ext4DirEntry2* dot = (Ext4DirEntry2*)dbuf;
    dot->inode = new_ino;
    dot->rec_len = 12;
    dot->name_len = 1;
    dot->file_type = EXT4_FT_DIR;
    dot->name[0] = '.';

    Ext4DirEntry2* dotdot = (Ext4DirEntry2*)(dbuf + 12);
    dotdot->inode = parent_ino;
    // the last live entry must stop before the checksum tail, or the tail's
    // 12 bytes sit inside ".." and e2fsck reports the block has no checksum.
    dotdot->rec_len = (uint16_t)(block_size - 12 - DirTailBytes());
    dotdot->name_len = 2;
    dotdot->file_type = EXT4_FT_DIR;
    dotdot->name[0] = '.';
    dotdot->name[1] = '.';

    DirBlockCsumSet(dbuf, new_ino, new_in.i_generation);
    int bwr = WriteBlock(dir_block, dbuf);
    BFree(dbuf);
    if (bwr != 0) {
        FreeBlock(dir_block);
        AdjustUsedDirs(new_grp, -1);
        FreeInode(new_ino);
        return -5;
    }

    // the block is durable; now the inode that maps it (full size, with its metadata checksum)
    inode_write_back(new_ino, &new_in);

    // add to parent directory
    if (DirAddEntry(parent_ino, new_ino, basename, EXT4_FT_DIR) != 0) {
        FreeBlock(dir_block);
        AdjustUsedDirs(new_grp, -1);
        int fr = FreeUnusedInode(new_ino);
        return fr != 0 ? fr : -28;
    }

    // increment parent link count (through the shared inode when it is cached)
    if (!e4_ext4_global()) {
        AdjustLinks(parent_ino, +1);
    } else {
        Ext4Inode parent_in;
        if (ReadInode(parent_ino, &parent_in) == 0) {
            parent_in.i_links_count++;
            inode_write_back(parent_ino, &parent_in);
        }
    }

    return 0;
}

int Ext4Vol::Unlink(const char* path) {
    if (!mounted) return -1;
    if (IsReadOnly()) return -30;   // R1: EROFS, also after a journal abort
    if (!path) return -22;
    if (e4_name_too_long(path)) return -36;
    E4JbdTxGuard jtx(this);
    E4NsGuard ns(this, E4NS_READ);   // removing a file does not move a directory, so a read lock is enough
    E4MetaWr mw(this);   // namespace seqlock for the lock-free walks

    PathBuf parent_path;
    char basename[EXT4_NAME_LEN + 1];
    if (!parent_path.ok()) return -12;
    SplitPath(path, parent_path, basename);
    if (basename[0] == 0 || e4_seq(basename, ".") || e4_seq(basename, "..")) return -21;

    uint32_t parent_ino;
    if (PathWalk(parent_path, &parent_ino) != 0) return -2;
    E4DirGuard dg(this, parent_ino);   // lookup + dirent removal are atomic per parent

    uint32_t file_ino;
    Ext4Inode parent_in;
    if (ReadInode(parent_ino, &parent_in) != 0) return -5;
    // keep the entry's exact slot from this one scan; the main path below removes it in place
    // instead of scanning the whole directory a second time in DirRemoveEntry.
    Ext4DirSlot slot;
    if (DirLookup(&parent_in, basename, &file_ino, &slot) != 0) return -2;

    if (e4_ext4_global()) {
        // old model: private copy + immediate free (revert path).
        Ext4Inode file_in;
        if (ReadInode(file_ino, &file_in) != 0) return -1;
        if ((file_in.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR) return -1;
        DirRemoveEntry(parent_ino, basename);
        if (file_in.i_links_count > 0) file_in.i_links_count--;
        file_in.i_ctime = e4_now_secs();
        if (file_in.i_links_count == 0) {
            file_in.i_dtime = DTime();
            inode_write_back(file_ino, &file_in);
            FreeInode(file_ino);
        } else {
            inode_write_back(file_ino, &file_in);
        }
        return 0;
    }

    // take the SHARED inode BEFORE removing the dirent: an open fd on this ino
    // must keep using the same object, and a failed acquire must not leave a
    // removed dirent with a leaked ino.
    Ext4InodeEnt* ent = ic_acquire(file_ino);
    if (!ent) return -5;
    if ((ent->inode.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR) { ic_release(ent); return -21; }

    if (DirRemoveAt(parent_ino, &slot) != 0) { ic_release(ent); return -2; }

    DropLink(ent, false);
    ic_release(ent);   // last ref + orphan -> blocks and inode freed now
    return 0;
}

int Ext4Vol::Rmdir(const char* path) {
    if (!mounted) return -1;
    if (IsReadOnly()) return -30;   // R1: EROFS, also after a journal abort
    if (!path) return -22;
    if (e4_name_too_long(path)) return -36;
    E4JbdTxGuard jtx(this);
    E4NsGuard ns(this, E4NS_WRITE);   // removing a directory is structural, so it takes the write lock
    E4MetaWr mw(this);   // namespace seqlock for the lock-free walks

    PathBuf parent_path;
    char basename[EXT4_NAME_LEN + 1];
    if (!parent_path.ok()) return -12;
    SplitPath(path, parent_path, basename);
    if (e4_seq(basename, ".")) return -22;
    if (e4_seq(basename, "..")) return -39;

    uint32_t dir_ino;
    if (PathWalk(path, &dir_ino) != 0) return -2;
    if (dir_ino == EXT4_ROOT_INO) return -16;

    Ext4Inode dir;
    if (ReadInode(dir_ino, &dir) != 0) return -5;
    if ((dir.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) return -20;

    // empty means only "." and "..". scan the dirent blocks directly: ListDir(path) here used to
    // walk the path again and read EVERY child inode just to discover it was non-empty.
    if (!DirIsEmpty(dir_ino, &dir)) return -39;  // ENOTEMPTY

    uint32_t parent_ino;
    if (PathWalk(parent_path, &parent_ino) != 0) return -2;
    E4DirGuard dg(this, parent_ino);   // dirent removal + link count drop

    if (e4_ext4_global()) {
        DirRemoveEntry(parent_ino, basename);
        FreeInode(dir_ino);
        Ext4Inode parent_in;
        if (ReadInode(parent_ino, &parent_in) == 0) {
            if (parent_in.i_links_count > 0) parent_in.i_links_count--;
            inode_write_back(parent_ino, &parent_in);
        }
        return 0;
    }

    // acquire BEFORE the dirent removal: on a cache miss/failure do not remove
    // the entry and then free an ino a live dir fd may still name (rev-b).
    Ext4InodeEnt* dent = ic_acquire(dir_ino);
    if (!dent) return -5;
    if ((dent->inode.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) { ic_release(dent); return -20; }

    if (DirRemoveEntry(parent_ino, basename) != 0) { ic_release(dent); return -2; }

    DropLink(dent, true);                  // orphan: the last ref reaps the dir block + inode

    // decrement the parent link count through the same shared cache
    AdjustLinks(parent_ino, -1);
    ic_release(dent);   // frees now when no fd holds it
    return 0;
}

// rename(2). runs entirely inside the writer token, so no other mutator interleaves; readers see
// the target's entry flip from the old inode to the new one in a single directory-block write
// (DirSetEntry), and both directories' gens are bumped by each entry change.
// a second name for a file, a symlink or a device node; directories have one name. the namespace
// writer keeps an unlink of the old name away while the count goes up.
int Ext4Vol::Link(const char* oldpath, const char* newpath) {
    if (!mounted) return -1;
    if (IsReadOnly()) return -30;
    if (!oldpath || !newpath) return -22;
    if (e4_name_too_long(oldpath) || e4_name_too_long(newpath)) return -36;
    if (e4_ext4_global()) return -95;
    E4JbdTxGuard jtx(this);
    E4NsGuard ns(this, E4NS_WRITE);
    E4MetaWr mw(this);
    PathBuf npp;
    char nnm[EXT4_NAME_LEN + 1];
    if (!npp.ok()) return -12;
    SplitPath(newpath, npp, nnm);
    uint32_t src, np_ino, there = 0;
    if (PathWalk(oldpath, &src) != 0 || PathWalk(npp, &np_ino) != 0) return -2;
    if (nnm[0] == 0 || e4_seq(nnm, ".") || e4_seq(nnm, "..")) return -17;
    E4DirGuard dg(this, np_ino);
    Ext4Inode npd;
    if (ReadInode(np_ino, &npd) != 0) return -5;
    if ((npd.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) return -20;
    if (DirLookup(&npd, nnm, &there) == 0) return -17;
    Ext4InodeEnt* e = ic_acquire(src);
    if (!e) return -5;
    Ext4Inode in;
    e4_snapshot(e, &in);
    int r = 0;
    if ((in.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR) r = -1;
    else if (in.i_links_count == 0) r = -2;
    else if (in.i_links_count >= 65000) r = -31;
    else if (DirAddEntry(np_ino, src, nnm, e4_ftype_of(in.i_mode)) != 0) r = -28;
    if (r == 0) {
        E4InoGuard ig(this, src);
        e4_snapshot(e, &in);
        in.i_links_count++;
        in.i_ctime = e4_now_secs();
        e4_publish(e, &in);
        inode_write_back(src, &in);
    }
    ic_release(e);
    return r;
}

int Ext4Vol::Rename(const char* oldpath, const char* newpath) {
    if (!mounted) return -1;
    if (IsReadOnly()) return -30;   // R1: EROFS, also after a journal abort
    if (!oldpath || !newpath) return -22;
    if (e4_name_too_long(oldpath) || e4_name_too_long(newpath)) return -36;
    E4JbdTxGuard jtx(this);
    E4NsGuard ns(this, E4NS_WRITE);   // a rename can move a directory, so it takes the write lock
    E4MetaWr mw(this);   // namespace seqlock

    PathBuf opp, npp;
    char onm[EXT4_NAME_LEN + 1], nnm[EXT4_NAME_LEN + 1];
    if (!opp.ok() || !npp.ok()) return -12;
    SplitPath(oldpath, opp, onm);
    SplitPath(newpath, npp, nnm);
    if (!onm[0] || !nnm[0]) return -22;
    if (e4_seq(onm, ".") || e4_seq(onm, "..") || e4_seq(nnm, ".") || e4_seq(nnm, "..")) return -22;

    uint32_t op_ino, np_ino;
    if (PathWalk(opp, &op_ino) != 0) return -2;
    if (PathWalk(npp, &np_ino) != 0) return -2;
    // both directory locks, in slot order (the only two-DIRECTORY hold in the driver). the NS
    // writer is exclusive, so the later DirSetEntry on the moved directory (src, for "..") cannot
    // meet another namespace holder - it is a third lock but not a cross-thread ordering.
    E4DirPair dg(this, op_ino, np_ino);
    Ext4Inode opd, npd;
    if (ReadInode(op_ino, &opd) != 0 || ReadInode(np_ino, &npd) != 0) return -5;
    if ((opd.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR || (npd.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) return -20;

    uint32_t src;
    if (DirLookup(&opd, onm, &src) != 0) return -2;
    Ext4Inode sin;
    if (ReadInode(src, &sin) != 0) return -5;
    bool sdir = (sin.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR;

    uint32_t dst = 0;
    bool have_dst = (DirLookup(&npd, nnm, &dst) == 0);
    if (have_dst && dst == src) return 0;                       // same inode: nothing to do
    if (sdir && IsAncestor(src, np_ino)) return -22;            // a dir into its own subtree

    Ext4InodeEnt* dent = nullptr;       // the displaced target, referenced before anything changes
    bool ddir = false;
    if (have_dst) {
        Ext4Inode din;
        if (ReadInode(dst, &din) != 0) return -5;
        ddir = (din.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR;
        if (sdir && !ddir) return -20;
        if (!sdir && ddir) return -21;
        if (ddir) {
            Ext4DirInfo ent4[4];
            int n = ListDir(newpath, ent4, 4);
            if (n < 0) return -5;   // could not prove the target is empty
            for (int i = 0; i < n; i++)
                if (!e4_seq(ent4[i].name, ".") && !e4_seq(ent4[i].name, "..")) return -39;
        }
        if (!e4_ext4_global()) {
            dent = ic_acquire(dst);
            if (!dent) return -5;
        }
    }

    uint8_t ft = e4_ftype_of(sin.i_mode);
    int r;
    if (have_dst) r = DirSetEntry(np_ino, nnm, src, ft, nullptr);
    else          r = (DirAddEntry(np_ino, src, nnm, ft) == 0) ? 0 : -28;
    if (r != 0) { if (dent) ic_release(dent); return r; }

    if (DirRemoveEntry(op_ino, onm) != 0) {
        // both names now exist: a hard link, not a lost file. report it
        if (dent) { DropLink(dent, ddir); ic_release(dent); }
        return -5;
    }

    if (sdir && op_ino != np_ino) {
        DirSetEntry(src, "..", np_ino, 0xFF, nullptr);
        AdjustLinks(op_ino, -1);
        if (!have_dst) AdjustLinks(np_ino, +1);     // replacing a dir: its ".." link is swapped, net zero
    } else if (sdir && have_dst) {
        AdjustLinks(np_ino, -1);                    // same parent: the replaced dir's ".." link is gone
    }

    if (dent) {
        DropLink(dent, ddir);
        ic_release(dent);                           // last ref -> blocks and inode reaped
    } else if (have_dst) {
        // legacy model: no shared entry; free the displaced inode like the old unlink did
        Ext4Inode din;
        if (ReadInode(dst, &din) == 0) {
            din.i_links_count = 0; din.i_dtime = DTime();
            inode_write_back(dst, &din);
            FreeInode(dst);
        }
    }
    return 0;
}

// O_TRUNC on an open ext4 fd: size 0 and the map cleared, published with the generation bump.
// The freed blocks go back to the bitmap only when this fd holds the only reference. A lock-free
// reader or a second fd could still hold a snapshot of the old map, and a reused block would show
// it another file's bytes. Otherwise the blocks are leaked.
int Ext4Vol::TruncateFd(int fd) {
    if (!mounted || fd < 0 || fd >= EXT4_MAX_OPEN_FILES) return -9;
    if (IsReadOnly()) return -30;   // R1
    E4JbdTxGuard jtx(this);   // step d: truncate's frees + inode image are one transaction
    Ext4InodeEnt* ent = nullptr;
    uint32_t ino = 0;
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        if (!mounted) return -9;
        Ext4File* f = &g_e4_files[fd];
        if (!e4_live(f, this) || e4_ext4_global() || f->ic < 0 || f->ic >= (int32_t)ic_cap) return -9;
        ent = &inode_cache[f->ic];
        ino = ent->ino;
        __atomic_add_fetch(&ent->refs, 1u, __ATOMIC_SEQ_CST);     // our pin
    }
    // the size and map are this inode's image, so its own lock is taken, not the global token.
    // Blocks are then freed through FreeInodeBlocks, which takes the group and superblock locks in
    // the order inode, group, superblock.
    E4InoGuard ig(this, ino);
    {
        bool gone;   // L3: see WriteFd
        {
            e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
            gone = !mounted;
        }
        if (gone) { ic_release(ent); return -9; }
    }
    // the shared truncate core. An inode that other fds or readers still hold keeps its old blocks
    // until the last release, which frees them. A non-regular inode is left alone and gives 0.
    int r = TruncateEnt(ent, ino, 0, 2);   // this fd + our pin
    ic_release(ent);
    return (r == -21 || r == -22) ? 0 : r;
}

//  convenience helpers

int Ext4Vol::ReadWholeFile(const char* path, void* buf, uint32_t max_len) {
    uint32_t ino;
    if (PathWalk(path, &ino) != 0) return -1;
    if (!DmaSafe(buf, max_len)) return -14;   // block layer only takes kernel buffers
    if (e4_ext4_global()) {
        Ext4Inode in;
        if (ReadInode(ino, &in) != 0) return -1;
        uint64_t sz = in.i_size_lo | ((uint64_t)in.i_size_high << 32);
        if (sz > max_len) sz = max_len;
        return rd_bounced(&in, 0, (uint32_t)sz, buf);
    }
    Ext4Inode snap;
    Ext4InodeEnt* ent = PinPath(path, &snap);   // pinned for the whole read
    if (!ent) return -1;
    // a block-stored extent tree is walked under this inode's lock (see e4_tree_in_blocks): a
    // concurrent ExtentSplitLeaf rewrites the old leaf in place before the gen bumps. the pin is
    // taken above, so the entry (and ino) is stable; only the walk needs the lock.
    E4InoGuard ig(this, ino, e4_tree_in_blocks(&snap));
    uint64_t sz = snap.i_size_lo | ((uint64_t)snap.i_size_high << 32);
    if (sz > max_len) sz = max_len;
    int r = rd_bounced(&snap, 0, (uint32_t)sz, buf);
    if (r > 0 && g_e4_map_wrote) g_e4_map_overlay(dev_id, ino, 0, buf, (uint32_t)r);
    ic_release(ent);
    return r;
}

int Ext4Vol::ReadString(const char* path, char* buf, int max_len) {
    int r = ReadWholeFile(path, buf, max_len - 1);
    if (r >= 0) buf[r] = 0;
    return r;
}

int Ext4Vol::WriteString(const char* path, const char* str) {
    int len = e4_slen(str);
    return WriteFile(path, str, len);
}

uint64_t Ext4Vol::TotalBlocks() {
    if (!mounted) return 0;
    uint64_t t = sb.s_blocks_count_lo;
    if (sb.s_feature_incompat & 0x80) t |= ((uint64_t)sb.s_blocks_count_hi << 32);
    return t;
}

uint64_t Ext4Vol::FreeBlocks() {
    if (!mounted) return 0;
    uint64_t f = sb.s_free_blocks_count_lo;
    if (sb.s_feature_incompat & 0x80) f |= ((uint64_t)sb.s_free_blocks_count_hi << 32);
    return f;
}

uint32_t Ext4Vol::BlockSize() { return mounted ? block_size : 0; }

const char* Ext4Vol::VolumeName() {
    return mounted ? sb.s_volume_name : "";
}

//  durability / flush
//
//  this driver is write-through: every mutation (inode, block + inode bitmaps,
//  group descriptors, superblock) is pushed to the block layer via WriteBytes
//  the moment it happens. so a sync only needs to drive a device-level cache
//  flush to guarantee those writes have actually reached stable storage. these
//  are free functions (not Ext4 members) so the public header doesn't change;
//  callers forward-declare and invoke them.

// flush the whole device write cache (general sync). returns 0 on success,
// -1 if nothing is mounted, -2 if the device flush command failed.
int Ext4Vol::Sync() {
    if (!mounted) return -1;
    if (g_e4_map_wrote) g_e4_map_sync(this, !e4jbd_tx_held_here());   // MAP_SHARED pages first
    return Commit();
}
int Ext4Vol::Commit() {
    if (!mounted) return -1;
    if (SS->g_e4_aborted) return -5;   // nothing since the last commit is safe, and nothing will be
    // kurono.ext4.synclog=1 (diagnostic, datafs): one line per Sync with what it had to commit
    static int slog = -1;
    if (slog < 0) slog = e4_boot_flag("kurono.ext4.synclog=1") ? 1 : 0;
    const bool open0 = JS && JS->g_e4_jbd_tx_open;
    const uint32_t n0 = JS ? __atomic_load_n(&JS->g_e4_jbd.n, __ATOMIC_RELAXED) : 0;
    e4jbd_tx_flush();               // a deferred batch is part of this sync: commit it first
    GdFlush();                       // deferred descriptor writes
    SbFlush();                       // write-behind counters: make the latest counts durable too
    const bool ok = DevFlush() && !SS->g_e4_aborted;   // the commit above may have failed
    if (slog) {
        SerialLogger::Log("[ext4] sync vol=");
        SerialLogger::LogDec((int)vslot);
        SerialLogger::Log(open0 ? " batch=open handles=" : " batch=none handles=");
        SerialLogger::LogDec((int)n0);
        SerialLogger::Log(JS && JS->g_e4_jbd_tx_open ? " after=open" : " after=none");
        SerialLogger::Log(ok ? " flush=ok\r\n" : " flush=FAIL\r\n");
    }
    return ok ? 0 : -5;
}
int Ext4Sync() { return Ext4::Legacy()->Sync(); }   // the legacy volume

// statfs(2) numbers of this volume: the in-memory superblock counters, which the
// allocators keep current (the on-disk copy is written behind).
int Ext4Vol::StatFs(uint64_t* blocks, uint64_t* bfree, uint64_t* files, uint64_t* ffree, uint32_t* bsize) {
    if (!mounted) return -22;
    if (blocks) *blocks = TotalBlocks();
    if (bfree) *bfree = FreeBlocks();
    if (files) *files = sb.s_inodes_count;
    if (ffree) *ffree = sb.s_free_inodes_count;
    if (bsize) *bsize = block_size;
    return 0;
}

bool Ext4Vol::JournalOn() { return vslot == 0 ? e4_journal_on() : (vflags & E4V_JOURNAL) != 0; }

// the volume pool. Slot 0 is the legacy facade volume, and Ext4Vol::Mount hands out slots 1 to
// E4_VOL_SLOTS-1. Volume objects are never freed, so a stale Ext4Vol* or fd slot reaches a valid
// object whose mounted and slot checks answer. The identity table refuses a second mount of one
// volume, since two drivers writing one filesystem would corrupt it.
struct E4Place {};
inline void* operator new(size_t, E4Place, void* p) noexcept { return p; }
inline void operator delete(void*, E4Place, void*) noexcept {}
alignas(Ext4Vol) static unsigned char g_e4_vol_pool_mem[E4_VOL_SLOTS - 1][sizeof(Ext4Vol)];
static bool g_e4_vol_pool_built[E4_VOL_SLOTS];   // a slot's object exists (built once, never destroyed)
struct E4VolId { bool used; uint32_t dev_id; Ext4BlockRead rd; void* ctx; uint64_t off; };
static E4VolId g_e4_vol_id[E4_VOL_SLOTS];
static Spinlock g_e4_vol_lock;

static int e4_ident_legacy_claim(Ext4BlockRead rd, void* ctx, uint64_t off) {
    SpinLockCpuGuard g(g_e4_vol_lock);
    for (uint32_t i = 1; i < E4_VOL_SLOTS; i++) {
        const E4VolId& id = g_e4_vol_id[i];
        if (id.used && id.off == off && id.rd == rd && id.ctx == ctx) return -16;
    }
    g_e4_vol_id[0] = E4VolId{true, 0, rd, ctx, off};
    return 0;
}
static void e4_ident_legacy_release() {
    SpinLockCpuGuard g(g_e4_vol_lock);
    g_e4_vol_id[0].used = false;
}

static void* e4_zalloc(size_t n) {
    void* p = KernelHeap::Alloc(n);
    if (p) memset(p, 0, n);
    return p;
}

Ext4Vol* Ext4Vol::Mount(const Ext4DevOps& ops, uint32_t flags, int* err) {
    int dummy = 0;
    if (!err) err = &dummy;
    *err = 0;
    if (!ops.read) { *err = -22; return nullptr; }
    if (!ops.write) flags |= E4V_RO;
    Ext4Vol* leg = Ext4::Legacy();
    uint32_t slot = 0;
    {
        SpinLockCpuGuard g(g_e4_vol_lock);
        for (uint32_t i = 0; i < E4_VOL_SLOTS; i++) {   // 0 = the legacy volume
            const E4VolId& id = g_e4_vol_id[i];
            if (id.used && id.off == ops.part_offset &&
                ((ops.dev_id && id.dev_id == ops.dev_id) || (id.rd == ops.read && id.ctx == ops.ctx))) {
                *err = -16;
                return nullptr;
            }
        }
        for (uint32_t i = 1; i < E4_VOL_SLOTS && !slot; i++) {
            if (g_e4_vol_id[i].used) continue;
            g_e4_vol_id[i] = E4VolId{true, ops.dev_id, ops.read, ops.ctx, ops.part_offset};
            slot = i;
        }
    }
    if (!slot) { *err = -24; return nullptr; }
    // the slot is ours (claimed above): build its object at its first mount
    if (!g_e4_vol_pool_built[slot]) {
        new (E4Place{}, g_e4_vol_pool_mem[slot - 1]) Ext4Vol();
        g_e4_vol_pool_built[slot] = true;
    }
    Ext4Vol* v = (Ext4Vol*)g_e4_vol_pool_mem[slot - 1];
    auto release = [&]() { SpinLockCpuGuard g(g_e4_vol_lock); g_e4_vol_id[slot].used = false; };
    if (!v->wired) {
        v->JS = (E4JbdState*)e4_zalloc(sizeof(E4JbdState));
        v->LK = (E4VolLocks*)e4_zalloc(sizeof(E4VolLocks));
        v->SS = (E4VolSess*)e4_zalloc(sizeof(E4VolSess));
        v->mc_own = (E4MCache*)e4_zalloc(sizeof(E4MCache));
        v->dc_own = (E4DCache*)e4_zalloc(sizeof(E4DCache));
        if (!v->JS || !v->LK || !v->SS || !v->mc_own || !v->dc_own) {
            // keep what was allocated for the next try; the slot is not wired
            release();
            *err = -12;
            return nullptr;
        }
        v->vslot = slot;
        v->wired = true;
        e4_vol_register(v);
    }
    v->MC = v->mc_own;
    v->DC = v->dc_own;
    // TEST ONLY (host phase volalias): every volume shares the legacy volume's caches, i.e. a block
    // number names a cache slot no matter which volume it belongs to. The phase must then FAIL.
    if (e4_boot_flag("kurono.ext4.cachealias=1")) { v->MC = leg->MC; v->DC = leg->DC; }
    v->vflags = flags;
    v->dev_id = ops.dev_id;
    const bool own = (flags & E4V_KURONO_OWNED) != 0;
    v->cache_div = own ? 1 : 8;
    if (!v->inode_cache) v->ic_want = own ? EXT4_MAX_OPEN_FILES + EXT4_ICACHE_MAX : 256 + EXT4_ICACHE_MAX;
    int r = (flags & E4V_RO)
        ? v->MountRo(ops.read, ops.ctx, ops.part_offset)
        : v->Mount(ops.read, ops.write, ops.ctx, ops.part_offset, ops.flush,
                   ops.flush_ctx ? ops.flush_ctx : ops.ctx);
    if (r != 0) {
        release();
        *err = r < 0 ? r : -5;
        return nullptr;
    }
    return v;
}

int Ext4Vol::Unmount(bool force) {
    if (mounted && g_e4_map_wrote) g_e4_map_sync(this, false);   // and lets go of files nobody maps
    if (vslot == 0) { Unmount(); return 0; }   // the legacy volume: the facade's semantics
    if (!mounted) return -22;
    if (!force) {
        // best effort: a slot opened right after this check is closed by the unmount like a
        // forced one would close it
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        for (int i = 0; i < EXT4_MAX_OPEN_FILES; i++)
            if (e4_live(&g_e4_files[i], this)) return -16;
    }
    Unmount();   // closes this volume's slots, commits, marks clean, flushes the device
    int r = unmount_rc;   // unmounted either way; -5: its last state may not be on the disk
    SpinLockCpuGuard g(g_e4_vol_lock);
    g_e4_vol_id[vslot].used = false;
    return r;
}
Ext4Vol* Ext4Vol::FdVol(int fd) {
    Ext4Vol* v = nullptr;
    if (fd >= 0 && fd < EXT4_MAX_OPEN_FILES) v = __atomic_load_n(&g_e4_files[fd].vol, __ATOMIC_ACQUIRE);
    return v ? v : Ext4::Legacy();
}
int Ext4Vol::Fsync(int fd, uint32_t gen) {
    if (fd < 0 || fd >= EXT4_MAX_OPEN_FILES) return -9;
    {
        e4_lock_init(); SpinLockCpuGuard g(g_ext4_fd_lock);
        if (!e4_live(&g_e4_files[fd], this) || (gen && g_e4_files[fd].gen != gen)) {
            if (e4_boot_flag("kurono.ext4.synclog=1")) SerialLogger::Log("[ext4] fsync: the slot is not open on this volume (-9)\r\n");
            return -9;
        }
    }
    return Commit();   // the caller wrote this file's mapped pages, others can wait
}

// force durability for a single file's data + metadata. since all writes are
// already write-through to the block layer, this is a device-cache barrier.
// the inode number is accepted for api symmetry/logging. returns 0 on success,
// -1 if not mounted, -2 if the device flush failed.
int Ext4Fsync(uint32_t inode_num) {
    (void)inode_num;
    return Ext4::Legacy()->Sync();   // the legacy volume; fd-based fsync comes with the fd table
}

// ext4-perf bench helpers (see ext4.h). the bench only calls these on a qemu test volume.
int Ext4Vol::BenchDevIo(bool write, uint64_t off, uint32_t len, void* buf) {
    if (!mounted || !buf || !len) return -1;
    if (!DmaSafe(buf, len)) return -1;
    if (write) {
        if (!blk_write) return -1;
        int r = blk_write(partition_offset + off, len, buf, blk_ctx);
        // an outside writer of the volume's blocks: neither cache may keep what it covered
        uint64_t fb = off / block_size, nb = (off + len - 1) / block_size - fb + 1;
        dc_drop_range(fb, nb);
        mc_drop_range(fb, nb);
        return r;
    }
    return blk_read ? blk_read(partition_offset + off, len, buf, blk_ctx) : -1;
}

int Ext4Vol::BenchFileRun(const char* path, uint64_t* off, uint32_t* len) {
    if (!mounted || !off || !len) return -1;
    Ext4Inode in;
    if (Stat(path, &in) != 0) return -1;
    if (!(in.i_flags & EXT4_EXTENTS_FL)) return -1;
    uint32_t lstart = 0, elen = 0;
    uint64_t pstart = 0;
    if (ExtentFind(&in, 0, &lstart, &pstart, &elen, nullptr, nullptr) != 1 || !elen || lstart != 0) return -1;
    *off = pstart * block_size;
    *len = elen * block_size;
    return 0;
}

// end of file.


//  the facade: today's static API on the legacy volume

// the legacy volume and its state: raw storage, built at the first Legacy() call (see E4Place)
alignas(Ext4Vol) static unsigned char g_e4_legacy_mem[sizeof(Ext4Vol)];
alignas(E4JbdState) static unsigned char g_e4_leg_js_mem[sizeof(E4JbdState)];   // journal state
alignas(E4VolLocks) static unsigned char g_e4_leg_lk_mem[sizeof(E4VolLocks)];   // locks, writer token
alignas(E4VolSess) static unsigned char g_e4_leg_ss_mem[sizeof(E4VolSess)];     // session state
alignas(E4MCache) static unsigned char g_e4_leg_mc_mem[sizeof(E4MCache)];       // metadata block cache
alignas(E4DCache) static unsigned char g_e4_leg_dc_mem[sizeof(E4DCache)];       // data block cache
static int g_e4_legacy_state;   // 0 not built, 1 building, 2 ready (zeroed .bss, no constructor)
// WIRE: every per-volume state object of the legacy volume (tomember.py adds one line per set)
void Ext4Vol::WireLegacy() {
    if (!JS) JS = (E4JbdState*)g_e4_leg_js_mem;
    if (!LK) LK = (E4VolLocks*)g_e4_leg_lk_mem;
    if (!SS) SS = (E4VolSess*)g_e4_leg_ss_mem;
    if (!MC) MC = (E4MCache*)g_e4_leg_mc_mem;
    if (!DC) DC = (E4DCache*)g_e4_leg_dc_mem;
}
Ext4Vol* Ext4::Legacy() {
    Ext4Vol* v = (Ext4Vol*)g_e4_legacy_mem;
    if (__builtin_expect(__atomic_load_n(&g_e4_legacy_state, __ATOMIC_ACQUIRE) != 2, 0)) {
        int z = 0;
        if (__atomic_compare_exchange_n(&g_e4_legacy_state, &z, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            new (E4Place{}, g_e4_leg_js_mem) E4JbdState();
            new (E4Place{}, g_e4_leg_lk_mem) E4VolLocks();
            new (E4Place{}, g_e4_leg_ss_mem) E4VolSess();
            new (E4Place{}, g_e4_leg_mc_mem) E4MCache();
            new (E4Place{}, g_e4_leg_dc_mem) E4DCache();
            new (E4Place{}, g_e4_legacy_mem) Ext4Vol();
            v->WireLegacy();
            __atomic_store_n(&v->wired, true, __ATOMIC_RELEASE);
            e4_vol_register(v);
            __atomic_store_n(&g_e4_legacy_state, 2, __ATOMIC_RELEASE);
        } else {
            while (__atomic_load_n(&g_e4_legacy_state, __ATOMIC_ACQUIRE) != 2) __builtin_ia32_pause();
        }
    }
    return v;
}
int Ext4::Mount(Ext4BlockRead read_fn, Ext4BlockWrite write_fn, void* dev_ctx, uint64_t part_offset, Ext4BlockFlush flush_fn, void* flush_ctx) { return Ext4::Legacy()->Mount(read_fn, write_fn, dev_ctx, part_offset, flush_fn, flush_ctx); }
int Ext4::MountRo(Ext4BlockRead read_fn, void* dev_ctx, uint64_t part_offset) { return Ext4::Legacy()->MountRo(read_fn, dev_ctx, part_offset); }
void Ext4::Unmount() { Ext4::Legacy()->Unmount(); }
bool Ext4::IsMounted() { return Ext4::Legacy()->IsMounted(); }
bool Ext4::IsReadOnly() { return Ext4::Legacy()->IsReadOnly(); }
bool Ext4::DevFlush() { return Ext4::Legacy()->DevFlush(); }
void Ext4::JournalAbortReadOnly(int rc) { Ext4::Legacy()->JournalAbortReadOnly(rc); }
void Ext4::WriterBegin() { Ext4::Legacy()->WriterBegin(); }
void Ext4::WriterEnd() { Ext4::Legacy()->WriterEnd(); }
bool Ext4::WriterHeldHere() { return Ext4::Legacy()->WriterHeldHere(); }
void Ext4::TokStats(uint64_t* out3) { Ext4::Legacy()->TokStats(out3); }
int Ext4::LookupInode(const char* path, uint32_t* ino_out) { return Ext4::Legacy()->LookupInode(path, ino_out); }
int Ext4::ReadInode(uint32_t ino, Ext4Inode* out) { return Ext4::Legacy()->ReadInode(ino, out); }
bool Ext4::JournalEmpty(uint32_t* start_out) { return Ext4::Legacy()->JournalEmpty(start_out); }
int Ext4::JbdBegin() { return Ext4::Legacy()->JbdBegin(); }
int Ext4::JbdStage(uint64_t lba, const void* image) { return Ext4::Legacy()->JbdStage(lba, image); }
int Ext4::JbdCommit(bool checkpoint) { return Ext4::Legacy()->JbdCommit(checkpoint); }
int Ext4::JbdCommitAt(int mode) { return Ext4::Legacy()->JbdCommitAt(mode); }
void Ext4::JbdClose() { Ext4::Legacy()->JbdClose(); }
int Ext4::ReadInodeByPath(const char* path, Ext4Inode* out) { return Ext4::Legacy()->ReadInodeByPath(path, out); }
int Ext4::Open(const char* path, uint8_t flags) { return Ext4::Legacy()->Open(path, flags); }
int Ext4::Read(int fd, void* buf, uint32_t len) { return Ext4Vol::FdVol(fd)->Read(fd, buf, len); }
int Ext4::Write(int fd, const void* buf, uint32_t len) { return Ext4Vol::FdVol(fd)->Write(fd, buf, len); }
int Ext4::Seek(int fd, int64_t offset, int whence) { return Ext4Vol::FdVol(fd)->Seek(fd, offset, whence); }
int Ext4::Close(int fd) { return Ext4Vol::FdVol(fd)->Close(fd); }
int Ext4::CloseGen(int fd, uint32_t gen) { return Ext4Vol::FdVol(fd)->CloseGen(fd, gen); }
int64_t Ext4::FileSize(const char* path) { return Ext4::Legacy()->FileSize(path); }
uint32_t Ext4::HandleGen(int fd) { return Ext4Vol::FdVol(fd)->HandleGen(fd); }
int Ext4::Retain(int fd) { return Ext4Vol::FdVol(fd)->Retain(fd); }
int Ext4::Release(int fd, uint32_t gen) { return Ext4Vol::FdVol(fd)->Release(fd, gen); }
int Ext4::StatByFd(int fd, Ext4Inode* out) { return Ext4Vol::FdVol(fd)->StatByFd(fd, out); }
uint32_t Ext4::InodeGen(int fd) { return Ext4Vol::FdVol(fd)->InodeGen(fd); }
uint32_t Ext4::MountEpoch() { return Ext4::Legacy()->MountEpoch(); }
bool Ext4::DmaSafe(const void* buf, uint32_t len) { return Ext4::Legacy()->DmaSafe(buf, len); }
int Ext4::ReadFd(int fd, void* kbuf, uint32_t len, uint32_t gen) { return Ext4Vol::FdVol(fd)->ReadFd(fd, kbuf, len, gen); }
int Ext4::PReadFd(int fd, uint64_t off, void* kbuf, uint32_t len, uint32_t gen) { return Ext4Vol::FdVol(fd)->PReadFd(fd, off, kbuf, len, gen); }
int Ext4::StatPathFast(const char* path, Ext4Inode* out) { return Ext4::Legacy()->StatPathFast(path, out); }
int Ext4::ListDirFast(const char* path, Ext4DirInfo* entries, int max, uint32_t start) { return Ext4::Legacy()->ListDirFast(path, entries, max, start); }
int Ext4::OpenFast(const char* path, uint8_t flags) { return Ext4::Legacy()->OpenFast(path, flags); }
uint32_t Ext4::MetaSeq() { return Ext4::Legacy()->MetaSeq(); }
void Ext4::MetaStats(uint64_t* out3) { Ext4::Legacy()->MetaStats(out3); }
int Ext4::WriteFd(int fd, uint32_t gen, bool append, uint64_t pos, const void* kbuf, uint32_t len) { return Ext4Vol::FdVol(fd)->WriteFd(fd, gen, append, pos, kbuf, len); }
int Ext4::FdIdent(int fd, uint32_t gen, uint32_t* dev, uint32_t* ino) { return Ext4Vol::FdVol(fd)->FdIdent(fd, gen, dev, ino); }
int Ext4::OpenSame(int fd, uint32_t gen, uint8_t flags) { return Ext4Vol::FdVol(fd)->OpenSame(fd, gen, flags); }
int Ext4::WriteBackFd(int fd, uint32_t gen, uint64_t pos, uint32_t len, const void* (*src)(void*), void* ctx) { return Ext4Vol::FdVol(fd)->WriteBackFd(fd, gen, pos, len, src, ctx); }
int Ext4::WrReserve(int fd, uint32_t gen, uint64_t len, uint64_t* off_out, uint32_t* slot_gen_out) { return Ext4Vol::FdVol(fd)->WrReserve(fd, gen, len, off_out, slot_gen_out); }
void Ext4::WrSettle(int fd, uint32_t slot_gen, uint64_t off, uint64_t want, uint64_t got) { Ext4Vol::FdVol(fd)->WrSettle(fd, slot_gen, off, want, got); }
void Ext4::WrStats(uint64_t* out2) { Ext4::Legacy()->WrStats(out2); }
void Ext4::SbFlush() { Ext4::Legacy()->SbFlush(); }
int Ext4::GdFlush() { return Ext4::Legacy()->GdFlush(); }
void Ext4::OpScopeEnd() { Ext4::Legacy()->OpScopeEnd(); }
void Ext4::HoleStats(uint64_t* out) { Ext4::Legacy()->HoleStats(out); }
void Ext4::RdStats(uint64_t* out4) { Ext4::Legacy()->RdStats(out4); }
int Ext4::BenchDevIo(bool write, uint64_t off, uint32_t len, void* buf) { return Ext4::Legacy()->BenchDevIo(write, off, len, buf); }
int Ext4::BenchFileRun(const char* path, uint64_t* off, uint32_t* len) { return Ext4::Legacy()->BenchFileRun(path, off, len); }
void Ext4::SetAllocFail(int nth) { Ext4::Legacy()->SetAllocFail(nth); }
int Ext4::AllocFailCount() { return Ext4::Legacy()->AllocFailCount(); }
int Ext4::CountSplitFor(uint32_t ino, uint32_t logical) { return Ext4::Legacy()->CountSplitFor(ino, logical); }
int Ext4::InsertFor(uint32_t ino, uint32_t logical, uint64_t phys) { return Ext4::Legacy()->InsertFor(ino, logical, phys); }
int Ext4::SplitFaultTest(uint32_t ino, uint32_t logical, int k) { return Ext4::Legacy()->SplitFaultTest(ino, logical, k); }
int Ext4::ListDir(const char* path, Ext4DirInfo* entries, int max, uint32_t start) { return Ext4::Legacy()->ListDir(path, entries, max, start); }
int Ext4::Stat(const char* path, Ext4Inode* out) { return Ext4::Legacy()->Stat(path, out); }
bool Ext4::Exists(const char* path) { return Ext4::Legacy()->Exists(path); }
bool Ext4::IsDir(const char* path) { return Ext4::Legacy()->IsDir(path); }
bool Ext4::IsFile(const char* path) { return Ext4::Legacy()->IsFile(path); }
int Ext4::ReadLink(const char* path, char* buf, int max) { return Ext4::Legacy()->ReadLink(path, buf, max); }
int Ext4::CreateFile(const char* path, uint16_t mode) { return Ext4::Legacy()->CreateFile(path, mode); }
int Ext4::WriteFile(const char* path, const void* data, uint32_t len) { return Ext4::Legacy()->WriteFile(path, data, len); }
int Ext4::Mkdir(const char* path, uint16_t mode) { return Ext4::Legacy()->Mkdir(path, mode); }
int Ext4::Unlink(const char* path) { return Ext4::Legacy()->Unlink(path); }
int Ext4::Rmdir(const char* path) { return Ext4::Legacy()->Rmdir(path); }
int Ext4::Rename(const char* oldpath, const char* newpath) { return Ext4::Legacy()->Rename(oldpath, newpath); }
void Ext4::ic_release_pub(Ext4InodeEnt* e) { Ext4::Legacy()->ic_release_pub(e); }
int Ext4::TruncateFd(int fd) { return Ext4Vol::FdVol(fd)->TruncateFd(fd); }
int Ext4::ReadWholeFile(const char* path, void* buf, uint32_t max_len) { return Ext4::Legacy()->ReadWholeFile(path, buf, max_len); }
int Ext4::ReadString(const char* path, char* buf, int max_len) { return Ext4::Legacy()->ReadString(path, buf, max_len); }
int Ext4::WriteString(const char* path, const char* str) { return Ext4::Legacy()->WriteString(path, str); }
uint64_t Ext4::TotalBlocks() { return Ext4::Legacy()->TotalBlocks(); }
uint64_t Ext4::FreeBlocks() { return Ext4::Legacy()->FreeBlocks(); }
uint32_t Ext4::BlockSize() { return Ext4::Legacy()->BlockSize(); }
const char* Ext4::VolumeName() { return Ext4::Legacy()->VolumeName(); }
bool Ext4::IsReadOnlyForced() { return Ext4::Legacy()->IsReadOnlyForced(); }
int Ext4::Fsync(int fd, uint32_t gen) { return Ext4Vol::FdVol(fd)->Fsync(fd, gen); }
int Ext4::StatFs(uint64_t* blocks, uint64_t* bfree, uint64_t* files, uint64_t* ffree, uint32_t* bsize) { return Ext4::Legacy()->StatFs(blocks, bfree, files, ffree, bsize); }
int Ext4::Symlink(const char* target, const char* path) { return Ext4::Legacy()->Symlink(target, path); }
int Ext4::Link(const char* oldpath, const char* newpath) { return Ext4::Legacy()->Link(oldpath, newpath); }
int Ext4::SetMeta(const char* path, int32_t mode, int64_t uid, int64_t gid, int64_t atime_s, int64_t mtime_s) { return Ext4::Legacy()->SetMeta(path, mode, uid, gid, atime_s, mtime_s); }
int Ext4::Truncate(const char* path, uint64_t size) { return Ext4::Legacy()->Truncate(path, size); }
int Ext4::FtruncateFd(int fd, uint64_t size) { return Ext4Vol::FdVol(fd)->FtruncateFd(fd, size); }
