#pragma once
//  kurono os - lockdep-lite (kurono.lockcheck=1)
//
//  a lock-order checker for the kls -> finer-locks migration.  it is a
//  side-table instrument: no field is added to Spinlock or to struct Process
//  (that would grow Process, which is forbidden).  the only cost when the flag
//  is OFF is the single predictable branch the spinlock inline hooks add:
//
//      if (__builtin_expect(g_lockcheck_on, 0)) LockCheck::OnAcquire(this, ...);
//
//  why: the plan is to replace the one big kls lock with per-subsystem
//  locks.  the intended acquisition order is
//      kls -> proc_lock -> mm_lock -> g_rext/g_shm -> g_ext4_fd -> g_vfs
//          -> g_ext4_lock (planned) -> g_futex -> g_sched
//          -> PMM/heap/cgroup/kmemx -> TLB broadcast lock.
//  lower rank = acquired earlier (outermost); kls is rank 1.  taking a lower
//  rank while holding a higher one is an inversion.  the checker also flags
//  (2) a blocking path taken with IF off or while holding a spinlock other
//  than kls, and (3) a lock released by a cpu that does not hold it.

#include "../kernel/types.h"

// the one branch the inline hooks read.  false unless kurono.lockcheck=1.
extern volatile bool g_lockcheck_on;

namespace LockCheck {

// order ranks (lower = outer, acquired first).  same rank = same tier, either
// order allowed.  RANK_UNKNOWN (0) is tracked for the blocking rule only and
// never flags an order inversion.
enum {
    RANK_UNKNOWN = 0,
    RANK_KLS     = 1,   // the big syscall lock (g_kls_word)
    RANK_GUI     = 2,   // g_gui_lock: compositor state, the gui render vs the
                        // wayland/input writers (kls step "gui", LOCK_ORDER 1c).
                        // below kls (the writers take it under kls), above proc/mm.
    RANK_PROC    = 3,   // g_proc_lock: process table
    RANK_MM      = 4,   // g_mmap_lock
    RANK_REXT    = 5,   // g_rext_lock / g_shm_lock
    RANK_SHM     = 5,
    RANK_MMSIDE  = 5,   // g_fq_lock (frame quarantine) / g_hole_lock (mmap holes): rext tier
    RANK_NET     = 5,   // g_net_lock: nests ABOVE vfs/alarm/sched (LogNetwork writes the log via KVFS,
                        // the tick preempts with IF on), BELOW mm/proc; same tier as rext/shm
    RANK_EXT4FD  = 6,   // g_ext4_fd_lock: ext4 open_files[] fd slots, LOCK_ORDER 5b, BEFORE vfs
    RANK_VFS     = 7,   // g_vfs_lock
    RANK_EXT4    = 8,   // g_ext4_lock (ext4 fs metadata: inode snapshot/publish, LOCK_ORDER 6b, AFTER vfs)
    RANK_FUTEX   = 9,   // g_futex_lock
    RANK_SIG     = 10,  // g_sig_lock (order not pinned: tracked, no order check)
    RANK_SCHED   = 11,  // g_sched_lock
    RANK_TREE    = 12,  // g_tree_lock (nests inside g_sched_lock)
    RANK_LEAF    = 13,  // other leaves
    RANK_PMM     = 15,  // custom word guards: heap / PMM / cgroup / kmemx tier
    RANK_TLB     = 16,  // TLB broadcast lock, deepest tier
};

// name a lock (by address) as class `rank`, for order checks and log lines.
// safe to call again; the last registration for an address wins.
void Register(const void* lock, int rank, const char* name);

// boot: register every global named lock lockcheck.cpp can reach (g_vfs) plus
// the linux only ones via ls_lockcheck_register().
void RegisterAll();

void Enable(bool on);
bool Enabled();

// out-of-line slow paths behind the inline hooks.
void OnAcquire(const void* lock, uint64_t caller);
void OnRelease(const void* lock);
void OnReleased();
void OnBlock(uint64_t caller);

}  // namespace LockCheck

// defined in linux_syscall.cpp: registers kls + the static g_mmap/g_shm/g_rext/
// g_futex/g_sig locks, whose symbols are file-local there.
void ls_lockcheck_register();
