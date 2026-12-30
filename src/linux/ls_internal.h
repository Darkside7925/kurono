// ls_internal.h - shared declarations for the split linux syscall layer
// Cross-area symbols are declared here inside namespace lsx { } and defined in
// their area's .cpp inside namespace lsx { }
#ifndef LS_INTERNAL_H
#define LS_INTERNAL_H

#include "../kernel/memcensus.h"   // region table profile on exhaustion (census builds)
#include "../kernel/kld_broker.h"  // broker mappings are not the container's to unmap
#include "../kernel/kmemx.h"      // idle compression tick at syscall exit
#include "../ui/wayland_server.h"   // census protocol trace dump
#include "uaccess.h"   // validated user-pointer access
#include "linux_syscall.h"
#include "../fs/pathbuf.h"
#include "../system/claude_host.h"   // claude exec env
#include "../system/opencode_host.h"   // opencode exec env
#include "../virt/guest_mem.h"   // vm guest ram for /proc status
#include "../kernel/dbgwatch.h"
#include "dri_dev.h"
#include "video_dev.h"
#include "../system/ktools.h"   // kdrv: marks a call from the rescue agent for /dev/kshell
#include "kpty.h"
#include "../proc/kernel_processes.h"   // the terminal exec bridge
#include "ext4.h"
#include "kls.h"
#include "ld_kurono.h"          // ExecPIE for x86_64 dynamic execve (firefox content procs)
#include "../fs/kvfs.h"
#include "../kernel/kcrash.h"   // `kos crash` user fault records
#include "../hal/hal.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../kernel/userspace.h"
#include "../kernel/vmm.h"
#include "../kernel/time.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../security/ken.h"
#include "../security/admin.h"   // privilege gate for ring-3 actions
#include "../security/ksa.h"     // secure-desktop flag for the syscall ui pump
#include "../net/unix_socket.h"
#include "linux_netbridge.h"      // af_inet tcp/udp bridge over the kurono stack
#include "../shell/shell.h"
#include "../kernel/kld_fw.h"     // on-demand firmware store from the KURONO partition
#include "../kernel/kld_broker.h"   // broker-mapped address spaces never cache mmap holes
#include "../drivers/blockdev.h"   // /dev/sd* block nodes for ring-3 recovery tools
#include "../system/installer.h"    // partition table for /dev/sda1 style names
#include "../system/logging.h"
#include "../system/power.h"        // targeted power-worker donation from the syscall valve
#include "../proc/smp.h"          // per-cpu scratch for syscall entry
#include "../drivers/cpu_detect.h"  // tsc frequency for the kls profile
#include "../proc/spinlock.h"     // futex-queue + kls locks (smp thread dispatch)
#include "../kernel/memacct.h"     // real rss / meminfo for /proc and sysinfo
#include "../kernel/taskmem.h"     // per-task kernel heap for /proc/<pid>/status
#include "../drivers/nvme.h"       // /proc/diskstats counters
#include "../net/network.h"        // live /proc/net/dev counters
#include "../fs/kfs.h"             // run-read verify stats for the mmap prefetch test mode
#include "../proc/cgroup.h"        // memory.max ledger uncharge on the smp munmap path
#include "../proc/kernel_locks.h"  // g_net_lock: the bridge's TCPStack lock, registered by lockcheck

namespace lsx {
// keep the ~8 internal uses of `current_proc` textually unchanged; each resolves
// to the calling cpu's slot. Init() seeds every slot to -1. (smp 3d)
#define current_proc (current_proc_cpu[SMP::CpuIndex()])
constexpr uint64_t USER_MMAP_BASE = 0x0000100000000000ULL;
constexpr uint64_t USER_MMAP_BASE_I386 = 0x20000000ULL;   // the i386 exec path keeps the old low arena
// kernel-side struct sigaction (x86_64): sa_handler, sa_flags, sa_restorer,
// sa_mask(8 bytes). SIG_DFL==0, SIG_IGN==1.
struct LinuxSigaction { uint64_t handler; uint64_t flags; uint64_t restorer; uint64_t mask; };
// SA_ flags we honour.
static const uint64_t L_SA_SIGINFO   = 0x00000004ull;
static const uint64_t L_SA_RESTORER  = 0x04000000ull;
static const uint64_t L_SA_NODEFER   = 0x40000000ull;
static const uint64_t L_SA_RESETHAND = 0x80000000ull;
// per thread-group handler table, keyed by the leader Process*. lazily claimed on
// the first rt_sigaction. threads of one group share ONE entry.
struct LinuxSigGroup {
    bool          used;
    Process*      leader;
    LinuxSigaction act[64];
};
static const uint32_t L_SS_ONSTACK = 1, L_SS_DISABLE = 2, L_SS_AUTODISARM = 0x80000000u;
static const uint64_t L_SA_ONSTACK = 0x08000000ull;
static const uint64_t L_MINSIGSTKSZ = 2048;
static const int UC_MCONTEXT_OFF = 40;
static const int UC_SIGMASK_OFF  = 40 + 256;    // after the 256-byte sigcontext
static const int UC_SIZE         = 40 + 256 + 128;   // + a full 128-byte sigset
// within-mcontext byte offsets (linux x86_64 struct sigcontext).
static const int MC_R8=0, MC_R9=8, MC_R10=16, MC_R11=24, MC_R12=32, MC_R13=40,
                 MC_R14=48, MC_R15=56, MC_RDI=64, MC_RSI=72, MC_RBP=80, MC_RBX=88,
                 MC_RDX=96, MC_RAX=104, MC_RCX=112, MC_RSP=120, MC_RIP=128,
                 MC_EFL=136, MC_CS=144, MC_GS=146, MC_FS=148, MC_ERR=152,
                 MC_TRAPNO=160, MC_OLDMASK=168, MC_CR2=176;

static const uint32_t L_FD_CLOEXEC = 0x80000u;
// a memfd opened again read-only (/proc/self/fd/N): it is never mapped writable, also not after a dup,
// a fork or a trip over a socket. not visible to programs.
static const uint32_t L_FD_MEM_RO = 0x40000000u;
}
// END SHARED

// each area decides which of its own syscalls run without kls, in its own file. core's kls_elide()
// asks them in its default case. every hook returns false when ls_kls_global() is set
// (kurono.kls=global) or when the area's own revert flag is set.
bool ls_kls_global();                       // kurono.kls=global: everything back under kls
bool ls_boot_flag(const char* token);       // exact token present on the boot cmdline
bool ls_mm_kls_elide(const InterruptFrame* frame);
bool ls_proc_kls_elide(const InterruptFrame* frame);
bool ls_fs_kls_elide(const InterruptFrame* frame);
bool ls_ext4rd_on();                         // ext4 read/pread without kls (kurono.kls.ext4rd=global reverts)
bool ls_ext4wr_on();                         // ext4 write/pwrite64 without kls (kurono.kls.ext4wr=global reverts)
bool ls_ext4meta_on();                       // ext4 open/stat/getdents off kls, kurono.kls.ext4meta=global reverts
bool ls_kvfsio_on();                         // kvfs read/write calls off kls (kurono.kls.kvfsio=global reverts)
bool ls_kvfsopen_on();                       // read-only kvfs open without kls (kurono.kls.kvfsopen=global reverts)
bool ls_close2_on();                         // close of a kvfs or state-free fd off kls (kurono.kls.close2=global)
bool ls_close2_type(int ty);                 // fd types covered: ls_fs.cpp sys_close, linux_syscall.cpp kls_elide
bool ls_ptyio_on();                          // pty slave read/write off kls (kurono.kls.ptyio=global reverts)
bool ls_sig_kls_elide(const InterruptFrame* frame);
// (core stays in linux_syscall.cpp; no shared declarations yet)
// END CORE

// global-linkage core globals this area uses
extern bool g_cow_flush;   // vmm.cpp, kurono.cowflush=0
extern bool g_run_bits;       // scheduler.cpp, kurono.runbits=0
extern bool g_ftx_by_due;     // vmm.cpp, kurono.ftxdue=0
extern bool g_pf_stale;       // vmm.cpp
extern int g_wpcopy_test;         // vmm.cpp, test only
extern bool g_wp_copy;        // vmm.cpp
extern int g_mm_flushtest;    // vmm.cpp, test only
extern bool g_mm_flushas;  // vmm.cpp, kurono.mmflush=all
extern bool g_reap_busy;   // ls_proc.cpp, kurono.reapbusy=0
extern bool g_kill_race;   // kurono.killrace=1, test only
extern bool g_dead_guard;  // scheduler.cpp
extern bool g_keep_dead;   // scheduler.cpp, kurono.keepdead=0
extern bool g_exit_fds;    // kurono.exitfds=0
extern bool g_fftrace, g_lktrace, g_madv_lazy, g_pf_retry_window, g_sctrace, g_pflooptest;
namespace lsx {
// types exported by mm
struct VmOriginGuard {
    uint8_t prev; bool on;
    explicit VmOriginGuard(uint8_t o) : prev(0), on(KernelVMM::VmTraceOn()) {
        if (on) { prev = KernelVMM::VmOriginGet(); KernelVMM::VmOriginSet(o); }
    }
    ~VmOriginGuard() { if (on) KernelVMM::VmOriginSet(prev); }
};
struct LinuxShmObj {
    uint8_t* base;      // kernel ptr == phys addr (identity-mapped low ram)
    uint64_t size;
    uint64_t cap;       // contiguous bytes behind base: a memfd can grow up to this
    uint64_t len;       // the file's exact size: what fstat, read and lseek go by (size is whole pages)
    int      refcount;
    bool     used;
    // each SCM_RIGHTS pass of this memfd takes a pin, tracked by id so a drop removes the right pass.
    // a borrowed wrapper holds the sender's pin and drops it on close. the backing is freed only when
    // no fds, mappings or pins remain.
    uint32_t pins;
    uint32_t pin_ids[64];   // one id per live SCM_RIGHTS pass (max 64 outstanding)
    uint8_t  pin_n;
    uint32_t src_slot, src_pin;
    bool     borrowed;
    // bumped by every claim (shm_alloc_slot, under g_shm_lock): a release that scanned
    // for references outside the lock frees the slot only if it is still the same
    // object, never a memfd created in the meantime (memfd_create runs off kls).
    uint32_t gen;
};
struct LinuxShmMeta { uint32_t pid; char comm[16]; char name[24]; };
static constexpr int LINUX_SHM_SLOTS = 2048;

// globals exported by mm
extern bool g_mm_groupbump;
extern Process* g_fr_cache_owner[SMP_MAX_CPUS];
extern volatile uint64_t g_ff_meas_as;
extern uint64_t g_ff_mmap_exec_calls, g_ff_memfd_exec_maps, g_ff_memfd_dualmaps;
extern uint64_t g_ff_mprot_rx_calls, g_ff_mprot_rx_pages, g_ff_mprot_rx_ms, g_ff_mprot_flush_ms;
extern uint64_t g_ff_clock_syscalls;
extern uint32_t g_ff_nr_hist[352];
extern uint64_t g_ftx_wait_calls, g_ftx_wait_blocked, g_ftx_wait_spur, g_ftx_wait_parked;
extern uint64_t g_ftx_spur_nouphys, g_ftx_spur_valchg, g_ftx_spur_qfull, g_ftx_spur_noswitch;
extern volatile uint32_t g_ftx_spin_pid;
extern volatile uint64_t g_ftx_spin_uaddr;
extern uint64_t g_ftx_wait_eagain, g_ftx_wake_calls, g_ftx_woken_total;
extern uint32_t g_shm_pin_seq;
extern bool g_shm_poolfree;
extern uint32_t g_shm_untracked;
extern LinuxShmObj g_linux_shm[LINUX_SHM_SLOTS];
extern LinuxShmMeta* g_linux_shm_meta;

// functions exported by mm, used by core / other areas
bool broker_map_overlap(uint64_t as, uint64_t addr, uint64_t len);
// per-address-space mm lock (striped, reentrant per cpu). false from
// mm_lock_as means kls is the serializer and nothing was taken (no user
// address space, or kurono.kls.mmap=global). always pair a true acquire with
// mm_unlock_as.
bool mm_lock_as(uint64_t as);
extern uint8_t g_mm_cur[SMP_MAX_CPUS];
void mm_lost_lock(uint32_t c, uint32_t where);
extern bool g_mmlk_guard;         // kurono.mmlk.guard=0: a lost lock stays lost, a fault under a foreign one is refused (old)
extern bool g_mmlk_test;          // kurono.mmlk.test=1: a terminal read now and then finds a foreign lock on its cpu
void mm_test_foreign_lock();
static inline void mm_from_ring3(uint32_t where) {   // the first thing of a call or a fault from a program
    const uint32_t c = SMP::CpuIndex();
    if (__builtin_expect(c < SMP_MAX_CPUS && g_mm_cur[c] != 0, 0) && g_mmlk_guard) mm_lost_lock(c, where);
}
bool mm_trylock_as(uint64_t as);   // never spins: the #PF path (LOCK_ORDER 2)
bool mm_lock_as_ifoff(uint64_t as); // IF-off wait; services TLB rounds each spin
void mm_unlock_as(uint64_t as);
bool mm_lock_held_as(uint64_t as);
// a wait that rewinds its call and returns (instead of parking) says so: a handler
// without SA_RESTART must not be entered on that frame
void sig_leave_to_restart(const void* task, uint64_t rip);
bool sig_left_to_restart(LinuxProcess* p, uint64_t rip);
bool mm_lock_held_any();   // this cpu holds some mm stripe: nothing here may sleep
void mm_held_misuse(const char* what, uint64_t rip);   // logs a wait entered with one held
struct MmWaitInfo { int stripe, owner_cpu; uint64_t as, rip; };
bool mm_wait_info(uint32_t cpu, MmWaitInfo* out);      // the mm lock this cpu spins on now
void mm_log_wait(uint32_t cpu);                        // the same as log text, nothing if none
bool mm_second_stripe_held(uint64_t as);   // this cpu already holds another AS
// true when the mm locks are live (neither kurono.kls.mmap=global nor
// fault=global, nor kls=global). fork/clone may only elide kls when this holds:
// with mm reverted they would run with neither serializer.
bool mm_locks_on();
// scoped mm take for a raw user store or load. demand-zero faults are allowed here, so the scope
// holds mm across the store and lets the fault handler resolve it. do not nest above mm.
// mm. it also opens RFLAGS.AC for SMAP, unless kurono.smap=0.
bool proc_told(int idx);
void mm_proof_tick();
// ls_pcache.cpp
int  pc_get(int kfd, const void* node, uint64_t off, uint64_t len);
void pc_unpin(int i);
bool pc_is(int i, uint64_t ver);
uint64_t pc_frame(int i, uint64_t page);
void pc_forget(uint64_t ver);
void pc_tick();
struct MmUserScope {
    static constexpr uint64_t NONE = ~0ull;   // do nothing at all
    uint64_t as; bool held; bool ac;
    explicit MmUserScope(uint64_t a) : as(a), held(false), ac(false) {
        if (as == NONE) return;
        // no address space named: the caller's record lost its task (a killed process inside a
        // syscall). the copy uses the page tables this cpu has loaded, so those are the ones to
        // lock; they stay as long as the task is on the cpu. without this the copy ran with the
        // smap window shut and the machine stopped.
        if (!as) as = KernelVMM::GetCurrentAddressSpace();
        held = as && mm_lock_as(as);
        // AC even when the lock was refused (another stripe held on this cpu): the
        // plain user accesses in the scope otherwise hit SMAP and panic the OS. seen
        // as epoll_wait's copy-out while the Store ended a trial
        if (!UAccess::AcOn()) { UAccess::Stac(); ac = true; }
    }
    ~MmUserScope() { if (ac) UAccess::Clac(); if (held) mm_unlock_as(as); }
    MmUserScope(const MmUserScope&) = delete;
    MmUserScope& operator=(const MmUserScope&) = delete;
};
// the copy inside such a scope. another thread may have unmapped the page since it was checked, before the
// scope took the lock: a plain memcpy then stopped the kernel, these say no
inline bool user_put(void* d, const void* s, uint64_t n) { return UAccess::CopyToUser((uint64_t)(uintptr_t)d, s, n) == 0; }
inline bool user_get(void* d, const void* s, uint64_t n) { return UAccess::CopyFromUser(d, (uint64_t)(uintptr_t)s, n) == 0; }
Process* mm_arena(Process* t);
void mm_commit(Process* t, uint64_t end);
void rext_release_owner(Process* p);
void rext_release_as(uint64_t root);
bool rext_copy(Process* from, Process* to);
UserMemoryRegion* find_region(Process* proc, uint64_t addr);
UserMemoryRegion* add_region(Process* proc, uint64_t start, uint64_t end,
                             uint64_t page_flags, uint32_t flags);
uint64_t page_flags_from_prot(uint32_t prot);
void ff_dump_stacks();
bool ff_is_firefox(Process* task);
void mmap_dead_post(uint64_t as);
uint64_t choose_mmap_base(Process* task, uint64_t requested, uint64_t length,
                          bool allow_reuse = false, uint64_t* hole_base_out = nullptr);
int shm_alloc_slot();
LinuxShmObj* shm_slot(int idx);
LinuxShmObj* shm_for_fd(LinuxProcess* p, int fd);
void shm_maybe_release(int slot);
bool shm_set_size(LinuxShmObj* s, uint64_t size);
// memfd family off kls (kurono.kls.memfd=global reverts): ftruncate/fallocate sizing that
// commits only while fd still names the object (0, -28 ENOSPC, -9 EBADF), the recheck the
// elided bodies run under g_shm_lock, and the gate's switch.
int  shm_set_size_fd(LinuxShmObj* s, uint64_t size, LinuxProcess* p, int fd, bool only_grow = false);
int64_t shm_io(LinuxProcess* p, int fd, uint64_t ubuf, uint64_t count, const uint64_t* pos, bool write);
bool shm_fd_names(LinuxProcess* p, int fd, int slot);
bool ls_memfd_elide_on();
// file mmap of a resident (non-lazy) kvfs file off kls: the body pins the fd's kvfs
// handle (kvfs_pin, dropped with kvfs_release) and copies through KVFS::ReadHandleAt.
// kurono.kls.kvfsmap=global reverts.
bool ls_kvfsmap_elide_on();
// mmap of a LAZY kvfs file (the .so/libxul load path) runs without kls. the file is read inline
// through the pinned handle, with no mmap_prefetch read-ahead. kurono.kls.kvfsmaplazy=global
// reverts this, and it is also off when kls.kvfsmap, kls.fs or kls is reverted.
bool ls_kvfsmaplazy_on();
void kvfs_pin(int b);
bool proc_ensure_user_page(Process* task, LinuxProcess* lp, uint64_t va);
bool user_page_can_fault_in(uint64_t as, uint64_t va, bool write);
bool user_dst_writable(Process* task, LinuxProcess* lp, uint64_t ptr, uint64_t len);
uint64_t linux_vm_size_kb(LinuxProcess* lp, uint32_t rss_kb);
void write_prefetch_lazy(LinuxProcess* proc, int fd);

// core (linux_syscall.cpp) symbols this area needs
extern bool g_klsprof;   // lives inside the exported kls block
extern volatile uint32_t g_kls_word;
extern int g_kls_depth[SMP_MAX_CPUS];
extern volatile uint64_t g_kls_hold_start_ms[SMP_MAX_CPUS];
extern uint64_t g_klslong_nr[SMP_MAX_CPUS], g_klslong_a0[SMP_MAX_CPUS], g_klslong_a1[SMP_MAX_CPUS];
extern uint64_t g_kp_tpu;
extern bool g_x64_entry[SMP_MAX_CPUS];
extern InterruptFrame* g_cur_syscall_frame[SMP_MAX_CPUS];
extern Spinlock g_mmap_lock, g_shm_lock;
extern uint64_t g_mmap_pf_calls, g_mmap_pf_pages, g_mmap_pf_us;
extern bool g_mmap_pf_verify;
extern uint32_t g_mmap_pf_vchecked, g_mmap_pf_vbad;
extern LinuxFd g_dead_fds[LINUX_MAX_FDS];
uint64_t align_down_u64(uint64_t value, uint64_t align);
uint64_t align_up_u64(uint64_t value, uint64_t align);
bool as_live_here(Process* task);
bool elided_here();
void kls_acquire_spin(uint32_t cpu, uint32_t me);
bool kls_held_here();
void kls_lock();
bool kls_try_lock();   // take it only if free, never spin
void kls_unlock();
void kls_set_ctx(uint64_t nr);
void kp_pause(uint32_t cpu);
void kp_resume(uint32_t cpu);
uint64_t kp_tsc();
bool probe_has(const char* s, const char* sub);
Process* region_owner(Process* p);
void remap_note(uint8_t kind, uint64_t as, uint64_t addr, uint64_t len);
#ifndef current_syscall_frame
#define current_syscall_frame      g_cur_syscall_frame[SMP::CpuIndex()]
#endif
}
// END MM

// exported from ls_proc.cpp
extern bool g_vfork_copyfix;
extern bool g_vfork_fix;
extern bool g_sig_exec_reset;
extern bool g_kvfs_trunc;
extern bool g_vfsig_own;
extern bool g_futex_sig;
extern uint32_t g_retire_pending_dbg;
extern bool g_schedtrace;
extern bool g_fault_wait;
extern bool g_exit_wait;
struct VforkLink {
    Process* child; Process* parent; bool active; uint64_t orig_sp, copy_sp, copy_len;
    bool parked;   // the parent sleeps in his vfork: only then does the child's exec or exit wake him
};
void alarm_sweep();
void apply_launch_ctx(LinuxProcess* p);
void conn_wait_clear_task(Process* t);
LinuxProcess* lp_find_pid(int pid);
bool sig_default_ignore(int sig);
void sched_trace_dump();
void sig_post(LinuxProcess* target, int sig);
// handler-entry helpers, defined in ls_proc.cpp next to the group table; every access
// is a copy under g_sig_lock.
namespace lsx {
bool sig_action_get(Process* leader, int sig, LinuxSigaction* out);
bool sig_action_set(Process* leader, int sig, const LinuxSigaction* in, LinuxSigaction* old_out);
bool sig_action_reset_if(Process* leader, int sig, uint64_t handler);
void sig_action_force_default(Process* leader, int sig);
void sig_action_default(Process* leader, int sig);
void sig_action_exec_reset(Process* leader);
void proc_killed_by_signal(LinuxProcess* target);
bool sig_group_copy_for_child(Process* leader, Process* task);
void proc_lockcheck_register();
}   // namespace lsx
void ls_lockcheck_register_sig();
namespace Kpty { void LockcheckRegister(); }
void wait_clock_clear_task(Process* t);
int lp_slot_of(const LinuxProcess* p);
extern bool g_fftrace;
extern bool g_sigchld;
extern bool g_pid_mono;
extern bool g_umask_on;
extern bool g_cc_nokvfs_destroy;
extern bool g_exit_pending_sig;
extern bool g_nocloexec;
extern uint8_t  g_proc_appprof[LINUX_MAX_PROCS];   // app sandbox profile
extern uint16_t g_proc_umask[LINUX_MAX_PROCS];   // per process, inherited at fork;
extern char g_next_cwd[LINUX_PATH_MAX];
extern Process* g_retire_ring[512];
extern uint64_t g_retire_ms[512];
extern uint32_t g_retire_n;
extern bool g_irqkill_self;
extern uint8_t g_job_stopped[LINUX_MAX_PROCS];   // this record's thread group is stopped;
extern uint8_t g_job_stopsig[LINUX_MAX_PROCS];   // leader record: the stop signal;
extern uint8_t g_job_report[LINUX_MAX_PROCS];    // leader record: 1 stop not yet waited for, 2 continue;
extern uint8_t g_wait_opts[LINUX_MAX_PROCS];     // a blocked wait4's options, by the parent's record;
extern VforkLink g_vfork_links[16];
extern bool g_vfdbg;
extern bool g_sctrace;
bool sig_is_fatal_default(LinuxProcess* p, int sig);
bool sig_is_fatal_default(LinuxProcess* p, int sig);
#define current_syscall_frame      g_cur_syscall_frame[SMP::CpuIndex()]
#define current_frame_rewritten    g_cur_frame_rewritten[SMP::CpuIndex()]
#define resume_userspace_session   g_resume_us_session[SMP::CpuIndex()]
#define resume_userspace_exit_code g_resume_us_exit[SMP::CpuIndex()]
namespace lsx {
// exported from ls_proc.cpp
// process table lock (rank between kls and mm): slot claim + publish, pid
// allocation, vfork links, the wait4/exit handshake and the g_proc_* side
// tables. exported for ls_sig.cpp's job_notify_parent.
extern Spinlock g_proc_lock;
// clear a blocked wait4's handshake for a stopped/continued child: the signal
// path's half of the handshake, under g_proc_lock. returns true when it fired.
bool proc_wait_clear_stop(Process* pt, uint32_t child_pid);
// fork and clone use a claim, fill and publish split: CreateProcess defers publishing
// when the caller sets the per-cpu flag; the caller fills the record, then publishes it,
// or releases the claim on any failure.
void proc_set_defer_publish(bool on);
// the next CreateProcess on this cpu is a thread's: counted, not logged
void proc_set_thread_new(bool on);
void proc_thread_counts(uint32_t* made, uint32_t* gone);   // since the last call
bool proc_publish_deferred(int idx, LinuxProcess* p);   // false = refused (dead child) or not claimed
void proc_slot_release(int idx, LinuxProcess* p);       // free the claim: fd table + cmdline
// true while (p, idx, lpid, gen, task) still name the same live record; call
// with g_proc_lock held for an authoritative answer (exec's rec_ok shape).
bool proc_record_alive(LinuxProcess* p, int idx, uint32_t lpid, uint32_t gen, Process* task);
uint32_t proc_gen_of(int idx);   // g_proc_gen[idx] (0 out of range): slot-reuse tag for core
// snapshot of the parent record that a fork or clone fill needs, taken under g_proc_lock. the
// record can be reaped and republished even while its task is on_cpu.
struct ProcParentSnap {
    bool     ok;
    uint32_t pid, sid, pgid, ppid, uid, gid, euid, egid;
    uint16_t umask;
    uint64_t brk_base, brk_cur, brk_max;
    uint64_t sigmask, sigblocked, pending;
    uint64_t ignore;                 // SIG_IGN bits of the parent's group
    char     name[64];
    PathBuf  cwd;
};
bool proc_snapshot_parent(int idx, LinuxProcess* p, uint32_t lpid, uint32_t gen,
                          Process* task, ProcParentSnap* out);
// inherit the parent's fds into a claimed child record under g_proc_lock, after
// revalidating the parent (share = CLONE_FILES alias, else a private copy).
bool proc_fork_inherit_fds(int idx, LinuxProcess* parent, uint32_t lpid, uint32_t gen,
                           Process* task, LinuxProcess* child, bool share);
// copy the parent's argv only while it is still the same live record (fork/clone
// fill; a republished slot would copy a stranger's cmdline).
bool proc_copy_cmdline_if_alive(LinuxProcess* dst, LinuxProcess* src, int pidx,
                                uint32_t lpid, uint32_t gen, Process* task);
struct RemapEv { uint32_t t_ms; uint8_t kind; uint64_t as; uint64_t addr; uint64_t len; };
struct KFileLock {
    bool     active;
    int16_t  type;          // 0=F_RDLCK 1=F_WRLCK
    uint64_t path_hash;
    uint64_t start, end;    // [start,end); end==~0ull means to-eof
    Process* owner;
    // the fd table is shared by CLONE_FILES threads, so a live task holding it means its lock owner
    // is alive. a crashed or group-killed process never runs close; without this check its locks
    // outlived it and the next firefox saw .parentlock held.
    const LinuxFd* owner_fds;
};
struct FutexWaiter {
    Process*  task;
    uint64_t  addr_space;
    uintptr_t uaddr;
    uint64_t  phys_key;   // physical page|offset backing uaddr, so a SHARED futex
                          // can cross-wake between processes with different address
                          // spaces / virtual addresses (e10s ipc).
    uint32_t  bitset;
    bool      active;
    uint64_t  deadline_ms;  // 0 == infinite; else absolute Timer::GetRealMs64() ms
                            // at which futex_sweep_timeouts releases the waiter with
                            // -ETIMEDOUT, so a timed FUTEX_WAIT can't block forever
                            // when no explicit FUTEX_WAKE ever arrives.
    bool      repoll;       // true when this is an originally-INFINITE wait we gave a
                            // re-poll deadline: on sweep it's released with a SPURIOUS
                            // wake (rax=0), not -ETIMEDOUT, so the caller re-tests
                            // *uaddr and re-waits (lost-wake self-heal).
    uint64_t  uphys;        // raw physical address of *uaddr, resolved at enqueue, so
                            // the repoll sweep can re-check the value WITHOUT waking
                            // userspace (a silent re-park when unchanged).
    uint32_t  expected_val; // the value the waiter is parked on; if *uaddr still equals
                            // safety net for a lost FUTEX_WAKE that did not change *uaddr: on the repoll deadline, re-park
                            // silently instead of waking userspace. the old spurious wakes drove crossbeam's recv into
                            // a use-after-free.
    uint64_t  fallback_ms;  // safety net: a lost FUTEX_WAKE that did NOT change *uaddr
                            // park_ms feeds wedge telemetry. a waiter parked long with no value change gets one
                            // spurious wake anyway to retest in ring 3. about 250 ms is rare enough not to
                            // retrigger that race and still bounds a lost-wake stall.
    uint64_t  park_ms;      // when the waiter parked - feeds the wedge telemetry: a
                            // repoll waiter silently re-parked for >30s is the startup
                            // stall signature, and the one-shot [ftxwedge] dump names
                            // the exact futex it is stuck on.
    bool      wedged;       // [ftxwedge] already emitted for this park
    uint64_t  rip, rsp;     // the frame of the futex call that parked. another frame in the task
                            // means it left this wait by other means: the slot is stale
};
constexpr int FUTEX_MAX_WAITERS = 1024;
extern int g_ftx_hi;     // highest futex slot ever used + 1: what the wake scans walk
extern int g_sleep_hi;   // same for the sleep records
constexpr int KFILE_LOCK_SLOTS = 256;
constexpr int KP_KPROC = 353;
UserMemoryRegion* add_region(Process* proc, uint64_t start, uint64_t end,                                     uint64_t page_flags, uint32_t flags);
void clone_file_descriptors(const LinuxProcess* parent, LinuxProcess* child);
// execve's argv and envp in kernel memory (linux_syscall.cpp)
constexpr int EXEC_ENV_SPARE = 64;
struct ExecArgs { char* strs; const char** av; const char** ev; int argc, envc; };
int exec_args_collect(uint64_t argv_u, uint64_t envp_u, int psize, const char* const* pre, int npre, ExecArgs* out);
void exec_args_free(ExecArgs* a);
void ext4_release(int b);
int fd_owner();
void fd_rsv_release(int owner);
LinuxFd* fdt_alloc();
void fdt_free(LinuxFd* f);
void fdt_reap();
void ff_dump_waiters_impl(uint64_t as, int maxn);
void ff_meas_sample();
int find_process_index_by_task(Process* task);
UserMemoryRegion* find_region(Process* proc, uint64_t addr);
void flock_release_table(const LinuxFd* fds);
int futex_do_wake(uint64_t addr_space, uintptr_t uaddr, uint64_t phys_key,                          int max, uint32_t bitset);
uint64_t futex_phys_key(Process* task, uintptr_t uaddr);
void futex_sweep_timeouts();
bool kls_held_here();
void kls_lock();
bool kls_try_lock();   // take it only if free, never spin
void kls_prof_dump();
void kls_relax_sleep_ms(uint32_t ms);
void kls_set_ctx(uint64_t nr);
void kls_unlock();
uint64_t kp_tsc();
void kvfs_release(int b);
bool lfd_is_pty(const LinuxFd* f);
uint32_t lpid_of_task(Process* t);
void mmap_dead_post(uint64_t as);
bool poll_try_deschedule(LinuxProcess* p, int restart_nr);
void poll_unregister(Process* task);
bool proc_ensure_user_page(Process* task, LinuxProcess* lp, uint64_t va);
void pty_fd_release(const LinuxFd* f);
void pump_ui_throttled();
Process* region_owner(Process* p);
bool rext_copy(Process* from, Process* to);
void rext_release_owner(Process* p);
void shm_maybe_release(int slot);
bool switch_to_ready_user(InterruptFrame* frame);
bool wake_blocked_to_ready(Process* t);
bool write_user_u32(Process* proc, uint64_t user_addr, uint32_t value);
extern LinuxFd g_dead_fds[LINUX_MAX_FDS];   // all closed: a destroyed slot points here;
extern uint64_t g_fork_ctid[SMP_MAX_CPUS];
extern uint8_t  g_fork_ctid_mode[SMP_MAX_CPUS];
extern Process*          g_fr_cache_owner[SMP_MAX_CPUS];
extern Spinlock g_futex_lock;
extern FutexWaiter g_futex_waiters[FUTEX_MAX_WAITERS];  // non-static: gdb-visible for wait-graph dump;
extern volatile uint64_t g_ff_meas_as;
extern uint64_t g_klslong_nr[SMP_MAX_CPUS], g_klslong_a0[SMP_MAX_CPUS], g_klslong_a1[SMP_MAX_CPUS];
extern bool g_klsprof;
extern volatile uint32_t g_kls_word;
extern Spinlock g_mmap_lock;
extern bool g_mm_groupbump;
extern volatile uint32_t g_remap_head;
extern RemapEv  g_remap_ring[512];
extern KFileLock g_file_locks[KFILE_LOCK_SLOTS];
extern Spinlock  g_flock_lock;
extern LinuxShmObj g_linux_shm[LINUX_SHM_SLOTS];
extern LinuxShmMeta* g_linux_shm_meta;
extern uint64_t g_kph_fork[8], g_kph_fork_n;
extern InterruptFrame* g_cur_syscall_frame[SMP_MAX_CPUS];
extern bool g_cur_frame_rewritten[SMP_MAX_CPUS];
extern bool g_resume_us_session[SMP_MAX_CPUS];
extern int  g_resume_us_exit[SMP_MAX_CPUS];
constexpr int SLEEP_WAIT_MAX = 768;
struct SleepWait {
    Process* task;
    uint32_t pid;          // guards a recycled Process*
    uint64_t deadline_ms;  // absolute; ~0ull = forever
    uint64_t rem_ptr;      // user timespec*, 0 = no rem
    uint8_t  rem_width;    // 0 = leave rem alone (abstime), 8/16 = timespec size
    uint8_t  active;
};
void vfork_register(Process* child, Process* parent);
bool vfork_park(Process* child, Process* parent, bool on);
void vfork_set_stack_copy(Process* child, uint64_t orig, uint64_t copy, uint64_t len);
bool vfork_wake_parent(Process* child);
bool vfork_is_child(Process* child);
int ls_slen(const char* s);
void ls_scpy(char* d, const char* s, int mx);
bool ls_seq(const char* a, const char* b);
bool ls_starts(const char* s, const char* prefix);
void ls_cat(char* d, const char* s, int mx);
void ls_itoa(int v, char* out, int base);
bool probe_has(const char* s, const char* sub);
LinuxSigGroup* sig_group_for(Process* leader, bool create);
void retire_sweep();
int proc_slot_of(const LinuxProcess* p);
void proc_copy_cmdline(LinuxProcess* dst, const LinuxProcess* src);
// /proc/<pid>/cmdline bytes, copied under ProcGuard: the pointer/len pair is
// swapped by off-kls writers now, so the kls-only reader must take the same
// lock. returns the byte count copied (0 = no cmdline).
int proc_cmdline_snapshot(int slot, char* dst, int max);
uint32_t apply_umask(LinuxProcess* p, uint32_t mode);
bool linux_irq_sig_pending(Process* task);
bool linux_irq_signal(InterruptFrame* frame);
void linux_irq_kill_finish();
void linux_task_free_hook(Process* t);
bool linux_task_referenced(Process* t);
void kls_ap_futex_maint();
bool user_span_valid(Process* t, uint64_t ptr, uint64_t len);
bool sigalt_get(Process* task, uint64_t* sp, uint64_t* size, uint32_t* flags);
bool sigalt_set(Process* task, uint64_t sp, uint64_t size, uint32_t flags);
bool sigalt_on(uint64_t rsp, uint64_t sp, uint64_t size);
extern Spinlock g_sig_lock;
extern bool g_ss_valid[LINUX_MAX_PROCS];
extern uint64_t g_ss_old[LINUX_MAX_PROCS];
extern bool g_ss_parked[LINUX_MAX_PROCS];
extern uint64_t g_ss_park_old[LINUX_MAX_PROCS];
extern SleepWait g_sleep_waits[SLEEP_WAIT_MAX];
extern Spinlock g_sleep_wait_lock;
extern char* g_proc_cmdline[LINUX_MAX_PROCS];
extern uint32_t g_proc_cmdline_len[LINUX_MAX_PROCS];
}
// definitions that live at global scope in linux_syscall.cpp keep that scope.
// they are declared here outside namespace lsx so the binding matches.
extern bool g_fftrace;
extern bool g_symlink_old;
extern bool g_getdents_nodots;
extern bool g_kvfs_trunc;
extern bool g_umask_on;
extern bool g_sctrace;

namespace lsx {
// constants (hoisted from core so the split files agree on them)
inline constexpr int BLKFD_MAX       = 8;
// one bun or node program holds two epolls, firefox a dozen. the watch lists are only allocated
// for a slot that was used once.
inline constexpr int EVENTFD_MAX     = 1024;
inline constexpr int TIMERFD_MAX     = 256;
inline constexpr int EPOLL_MAX       = 512;  // epoll instances
inline constexpr int EPOLL_MAX_WATCH = 192;  // fds watched per instance
inline constexpr uint32_t KPID_BASE  = 4000000u;
inline constexpr int READ_LAZY_NOT_TAKEN = -0x7FFF;   // read_lazy_unlocked did not take the path

// types (hoisted from core/mm for cross-TU use)
struct BlkFd {
    bool     used;
    int      dev_idx;
    uint64_t base;      // byte offset of the window within the whole disk
    uint64_t len;       // window length in bytes
    uint32_t ssz;       // sector size, for BLKSSZGET
    uint32_t refs;      // fds that name the slot, over dup and fork
};
struct EventfdState {
    bool     used;
    bool     semaphore;   // EFD_SEMAPHORE: read() decrements by 1
    uint64_t counter;     // readable when > 0
    uint32_t seq;         // bumped per write: an epollet edge
    uint32_t ctx_refs;    // container refs (SYNCOBJ_EVENTFD): the slot is not freed while one is held
    uint32_t fd_refs;     // 1 while a process fd names it; the slot frees at the last of fd/ctx refs
};
struct TimerfdState {
    bool     used;
    bool     armed;
    uint64_t expiry_ms;     // absolute ms (Timer::GetRealMs timebase)
    uint64_t interval_ms;   // 0 = one-shot
    uint64_t expirations;   // accumulated, returned + cleared on read()
    uint32_t fd_refs;       // fds that name the slot, over dup and fork
};
// the fields of a LinuxFd that readiness and the wakeups go by
struct EpTarget { int8_t ty; int backend_fd; uint32_t seals; uint32_t bgen; uint64_t offset; };
struct EpollWatch {
    bool     used;
    int      fd;        // the watched linux fd number
    uint32_t ofile;     // open-file description id the watch follows
    EpTarget t;         // and the file itself, whatever became of the fd number
    uint32_t events;    // interest mask from epoll_ctl
    uint64_t data;      // user cookie echoed back on epoll_wait
    uint32_t et_ready;  // epollet: readiness and activity seq at the last scan
    uint32_t et_seq;
    bool     disarmed;  // epolloneshot: reported once, silent until epoll_ctl MOD
    uint32_t gen;       // bumped by every ADD/MOD/DEL: a wait's write-back only applies to the watch it saw
};
struct EpollState {
    Spinlock   lk;      // watch table: epoll_ctl, the scan's state updates, create/close
    uint32_t   sgen;    // bumped when the slot is allocated: a wait in flight on a closed epfd notices a reused slot
    bool       used;
    uint32_t   fd_refs; // fds that name the slot, over dup and fork
    uint32_t   seq;     // activity counter for an epoll fd watched by another epoll
    uint8_t    parked;  // somebody waits with this epoll's key (13): a new or changed watch wakes him
    EpollWatch* watch;  // EPOLL_MAX_WATCH of them, kept with the slot
};
struct FdTabHdr {
    Spinlock lock;
    uint32_t rsv[LINUX_MAX_FDS / 32];
    uint16_t nofile_plus1;   // RLIMIT_NOFILE + 1 when lowered, 0 = the whole table
    uint8_t  pad[144 - sizeof(Spinlock) - (LINUX_MAX_FDS / 32) * 4 - 2];
};
static_assert(sizeof(FdTabHdr) == 144, "fd table header must stay 144 bytes");
struct ProcRef {
    bool ok;
    bool kernel;
    bool has_task;
    bool has_snap;
    uint32_t top_pid;      // pid named by the directory
    uint32_t shown_pid;    // pid reported in stat/status (the tid for task/<tid>)
    uint32_t tid;
    uint32_t spid;         // scheduler pid of the selected task
    LinuxProcess* lp;
    SchedulerProcessSnapshot snap;
    const char* leaf;      // remainder after /proc/<pid>[/task/<tid>]
};
struct ProcBuf {
    char* b; int n; int mx;
};

// globals defined in linux_syscall.cpp (exported there)
extern BlkFd g_blkfd[BLKFD_MAX];
extern EventfdState g_eventfd[EVENTFD_MAX];
extern TimerfdState g_timerfd[TIMERFD_MAX];
extern EpollState g_epoll[EPOLL_MAX];
extern LinuxFd g_dead_fds[LINUX_MAX_FDS];
extern FdTabHdr g_dead_hdr;
extern volatile uint32_t g_kls_word;
extern int g_kls_depth[SMP_MAX_CPUS];
extern volatile uint64_t g_kls_hold_start_ms[SMP_MAX_CPUS];
extern bool g_x64_entry[SMP_MAX_CPUS];
extern uint64_t g_ff_clock_syscalls;

// core helpers (static dropped in linux_syscall.cpp)
bool kls_held_here();
void kls_acquire_spin(uint32_t cpu, uint32_t me);
void kp_pause(uint32_t cpu);
void kp_resume(uint32_t cpu);
bool elided_here();
int  blkfd_open_name(const char* name);
void blkfd_free(int slot);
BlkFd* blkfd_of(LinuxProcess* p, int fd);
bool blkfd_lseek64(LinuxProcess* p, int fd, int64_t off, uint32_t whence, int64_t* out);
int64_t blkfd_io_at(BlkFd* b, uint64_t buf, uint64_t cnt, uint64_t pos, bool wr);
int64_t blkfd_pio(LinuxProcess* p, int fd, uint64_t buf, uint64_t cnt, uint64_t pos, bool wr);
int64_t blkfd_piov(LinuxProcess* p, int fd, uint64_t iov, uint64_t niov, uint64_t pos, bool wr);
int32_t blkfd_flush(LinuxProcess* p, int fd);
int  kshell_alloc();
void kshell_free(int slot);
void kvfs_release(int b);
void ext4_release(int b);
void ext4_release_gen(int b, uint32_t gen);   // gen-checked, for the elided ext4 close
bool lfd_is_pty(const LinuxFd* f);
void scm_reap();                                       // closes what ScmDrop queued
void pty_fd_release(const LinuxFd* f);
bool event_fd_release(const LinuxFd* f);     // one owner less of an epoll, eventfd, timerfd or block device slot; true: it was one of those
void event_fd_counts(int* ep, int* ev, int* tm, int* blk);
int  leader_exit_waits(uint32_t code, int32_t* ret);   // exit(2) of a leader whose threads go on. 0: just exit, 1: return *ret, 2: the last thread is gone, end with code *ret
void ofile_reserve(uint32_t n);
uint32_t ofile_share(LinuxFd* f);
void ofile_release(uint32_t id);
bool retain_dup_backend(const LinuxFd* f);   // one more owner of the backend handle (call under the fd table lock); false: a dma-buf ref failed
void flock_drop(Process* owner, uint64_t path_hash);
uint64_t flock_path_hash(const char* s);
Process* region_owner(Process* p);
bool ff_is_firefox(Process* task);
FdTabHdr* fdt_hdr(LinuxFd* f);
static inline bool g_sctrace_dbg() { return g_sctrace; }

// helpers owned by the other split areas (still in linux_syscall.cpp)
bool user_dst_writable(Process* task, LinuxProcess* lp, uint64_t ptr, uint64_t len);
LinuxShmObj* shm_slot(int idx);
void shm_maybe_release(int slot);
uint64_t linux_vm_size_kb(LinuxProcess* lp, uint32_t rss_kb);
uint32_t proc_display_pid(uint32_t spid);
bool proc_sched_pid_for(uint32_t dpid, uint32_t* spid);
LinuxProcess* proc_lp_by_pid(uint32_t pid);
uint32_t proc_group_lpid(LinuxProcess* lp);
void kld_fw_resolved(char* resolved, int max_len, LinuxProcess* p);
int ls_slen(const char* s);
void ls_scpy(char* d, const char* s, int mx);
bool ls_seq(const char* a, const char* b);
bool ls_starts(const char* s, const char* prefix);
void ls_cat(char* d, const char* s, int mx);
bool probe_has(const char* s, const char* sub);

// this area's exports (defined in ls_fs.cpp, used by core)
bool proc_resolve(const char* path, LinuxProcess* curp, ProcRef* r);
bool proc_numeric_pid_gone(const char* path);   // a gone numeric /proc/<pid> path
void pb_s(ProcBuf* w, const char* s);
void pb_u(ProcBuf* w, uint64_t v);
void pb_hex(ProcBuf* w, uint64_t v);
int proc_format_status(const ProcRef& r, char* out, int mx);
int proc_format_statm(const ProcRef& r, char* out, int mx);
int proc_format_stat(const ProcRef& r, char* out, int mx);
int proc_format_sys_stat(char* out, int mx);
int proc_format_uptime(char* out, int mx);
int proc_format_diskstats(char* out, int mx);
// the temporary signal mask of ppoll / pselect6 / epoll_pwait (linux_syscall.cpp)
bool MaskedWaitInner(LinuxProcess* p);
bool MaskedWaitResumes(LinuxProcess* p);
bool MaskedWaitBegin(LinuxProcess* p, uint64_t umask, uint64_t* old);
void MaskedWaitEnd(LinuxProcess* p, uint64_t old, int64_t r);
int proc_format_partitions(char* out, int mx);
void proc_format_uuid(char* out);   // 36 characters, a newline and the 0
int proc_format_netdev(char* out, int mx);
int read_lazy_unlocked(LinuxProcess* proc, LinuxFd* lfd, void* dst, uint64_t count);
// the kvfs read into a user destination with no kls.
int kvfs_read_user_nokls(LinuxProcess* proc, LinuxFd* lfd, uint8_t* dst, uint64_t count);
}  // namespace lsx
// END FS

namespace lsx {
// user sigset_t bit (signo-1) <-> the kernel's internal bit signo (1..63).
static inline uint64_t sigset_from_user(uint64_t u) {
    return (u << 1) & 0xFFFFFFFFFFFFFFFEull;
}
static inline uint64_t sigset_to_user(uint64_t k) {
    return (k >> 1) & 0x3FFFFFFFFFFFFFFFull;
}

// park-restart wait clocks: kinds (moved here so core can name them)
enum { WC_FCNTL = 1, WC_FLOCK = 2, WC_PTY_WRITE = 3 };
extern bool g_pty_legacy;
void pty_attach_slave(LinuxProcess* p, LinuxFd* lfd, int t, uint32_t flags, const char* path);

// imports from core/proc/mm/fs
int fd_alloc_locked(LinuxFd* t, FdTabHdr* h, int minfd);
void futex_release_for_signal(Process* task);
uint32_t poll_obj_key(uint8_t type, int id);
void poll_register_fdlist(Process* task, LinuxProcess* p, const int* fds, int nfds, const uint32_t* events = nullptr);
bool poll_signal_deliverable(const LinuxProcess* p);
bool poll_try_deschedule(LinuxProcess* p, int restart_nr);
void poll_unregister(Process* task);
void poll_wake_key(uint32_t key);
void poll_wake_task(Process* task);
bool proc_ensure_user_page(Process* task, LinuxProcess* lp, uint64_t va);
void pump_ui_throttled();
int rd_restart(int nr);
Process* region_owner(Process* p);
bool switch_to_ready_user(InterruptFrame* frame);
bool wake_blocked_claim(Process* t);
bool wake_blocked_to_ready(Process* t);
void wake_publish_ready(Process* t);
void kls_relax();
void kls_relax_sleep_ms(uint32_t ms);
FdTabHdr* fdt_hdr(LinuxFd* f);
bool vfork_is_child(Process* child);
LinuxSigGroup* sig_group_for(Process* leader, bool create);
bool sigalt_get(Process* task, uint64_t* sp, uint64_t* size, uint32_t* flags);
bool sigalt_set(Process* task, uint64_t sp, uint64_t size, uint32_t flags);
bool sigalt_on(uint64_t rsp, uint64_t sp, uint64_t size);
bool user_span_valid(Process* t, uint64_t ptr, uint64_t len);
void ls_scpy(char* d, const char* s, int mx);
void ls_cat(char* d, const char* s, int mx);
void ls_itoa(int v, char* out, int base);
extern InterruptFrame* g_cur_syscall_frame[SMP_MAX_CPUS];
extern bool g_cur_frame_rewritten[SMP_MAX_CPUS];
extern bool g_resume_us_session[SMP_MAX_CPUS];
extern int  g_resume_us_exit[SMP_MAX_CPUS];
extern bool g_read_direct[SMP_MAX_CPUS];
extern bool g_write_direct[SMP_MAX_CPUS];
// set by writev around a pty write: 1 = may park and restart the writev (nothing written
// yet), 2 = bytes are out, a full ring ends the call short
extern uint8_t g_pty_vec[SMP_MAX_CPUS];
extern uint64_t g_sleep_parked;
extern bool g_x64_entry[SMP_MAX_CPUS];
extern bool g_ss_valid[LINUX_MAX_PROCS];
extern uint64_t g_ss_old[LINUX_MAX_PROCS];

// exports of this area (used by core, proc, fs, mm)
bool conn_signal_acts(LinuxProcess* lp);
bool conn_wait_get(int slot, Process* t, int* fd, int* backend, uint32_t* inst, uint64_t* dl);
bool pgrp_in_session(int pgid, int sid);
bool sig_read_user(Process* task, uint64_t va, void* dst, uint64_t n);
bool sig_wakes_waiter(LinuxProcess* p, int sig);
extern bool g_ptytrace;
int32_t alarm_getitimer(LinuxProcess* lp, uint64_t oldp);
int32_t ptimer_create(LinuxProcess* lp, int clockid, uint64_t sevp, uint64_t idp);
int32_t ptimer_settime(int id, int flags, uint64_t newp, uint64_t oldp);
int32_t ptimer_gettime(int id, uint64_t curp);
int32_t ptimer_getoverrun(int id);
int32_t ptimer_delete(int id);
int32_t sig_timedwait(LinuxProcess* lp, uint64_t setp, uint64_t infop, uint64_t tsp, uint64_t setsize);
bool sig_timedwait_wants(int slot, int sig);
void ptimer_exec(Process* leader);
void klkl_task_gone(Process* t);
bool klkl_write_grant(const BlkFd* b, Process* cur, uint64_t* lo, uint64_t* end);
bool klkl_holds_lba(uint64_t lba);
bool ptimer_take_siginfo(int slot, uint32_t pid, int sig, uint8_t* info);
void ptimer_task_gone(Process* t);
void poll_register_task_only(Process* task);
int32_t alarm_setitimer(LinuxProcess* lp, uint64_t newp, uint64_t oldp);
int32_t conn_wait_loop(LinuxProcess* lp, int fd, int slot, uint64_t deadline_ms);
// an elided pty slave read or write holds an fget-style pair reference instead of kls. the pin is
// dropped before any park and retaken if the park returns in place. the master side still needs
// kls because its line discipline can signal and hang up.
struct PtyIoRef {
    int t = -1;
    bool held = false;
    bool hold(LinuxProcess* p, int fd);   // fd lock: same pty slave still there? +1 slave ref
    void drop();                          // -1 slave ref (lock-free: only wakes a master reader)
};
int32_t pty_read(LinuxProcess* p, LinuxFd* lfd, int fd, uintptr_t buf, uint64_t count, PtyIoRef* pin);
int32_t pty_write(LinuxProcess* p, LinuxFd* lfd, int fd, uintptr_t buf, uint64_t count, PtyIoRef* pin);
int32_t pty_read_nokls(LinuxProcess* p, int fd, uintptr_t buf, uint64_t count);   // snapshot + pin
int32_t pty_write_nokls(LinuxProcess* p, int fd, uintptr_t buf, uint64_t count);  // snapshot + pin
int32_t tty_ioctl(LinuxProcess* p, LinuxFd* lfd, int t, bool master, uint32_t cmd, uint64_t arg);
uint64_t alarm_set_ms(LinuxProcess* lp, uint64_t ms);
uint64_t wait_clock_arm(int slot, Process* t, uint8_t kind, uint64_t ms);
void conn_wait_clear(int slot);
void conn_wait_set(int slot, Process* t, int fd, int backend, uint32_t inst, uint64_t dl);
void sig_force_segv(Process* task, LinuxProcess* p);
Process* sig_table_owner(Process* task);   // its thread group, or a vfork child with handlers of its own
void wait_clock_clear(int slot);
}

// global-scope exports and boot flags
LinuxProcess* lp_find_pid(int pid);
bool sig_default_ignore(int sig);
bool sig_is_fatal_default(LinuxProcess* p, int sig);
extern uint8_t g_job_report[LINUX_MAX_PROCS];
extern uint8_t g_job_stopped[LINUX_MAX_PROCS];
extern uint8_t g_job_stopsig[LINUX_MAX_PROCS];
extern uint8_t g_wait_opts[LINUX_MAX_PROCS];
int lp_slot_of(const LinuxProcess* p);
void alarm_sweep();
void apply_launch_ctx(LinuxProcess* p);
void conn_wait_clear_task(Process* t);
void sig_post(LinuxProcess* target, int sig);
void wait_clock_clear_task(Process* t);
extern bool g_futex_sig;
extern bool g_job_park;
extern bool g_pty_park;
extern bool g_pgrp_zombies;
extern bool g_conn_park;
// per-cpu syscall frame + rewrite/resume flags (core arrays, wrapped into lsx)
#define current_syscall_frame      g_cur_syscall_frame[SMP::CpuIndex()]
#define current_frame_rewritten    g_cur_frame_rewritten[SMP::CpuIndex()]
#define resume_userspace_session   g_resume_us_session[SMP::CpuIndex()]
#define resume_userspace_exit_code g_resume_us_exit[SMP::CpuIndex()]
namespace lsx {
// kill family phase A / B (ls_sig.cpp): A runs without kls, B under kls
struct SigKillCtx { int slot; uint32_t pid; uint32_t gen; int sig; bool wake; };
enum { SIG_KILL_NEED_KLS = 0x7fff0001 };
int32_t sig_kill_a(int kind, int pidarg, int sig, SigKillCtx* c);
void sig_kill_b(const SigKillCtx* c);
// does phase B need kls? true for SIGCONT (job_continue_group) or kurono.kls.killwake=global
bool sig_kill_b_needs_kls(const SigKillCtx* c);
// hazard slots of in-flight signal wakes: free-later must not free a Process listed here
bool sig_wake_hp_held(Process* t);
void proc_lock_ensure_registered();
}
// END SIG

using namespace lsx;   // pulls the shared declarations above into every splitter .cpp

#endif  // LS_INTERNAL_H
