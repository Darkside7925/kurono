//  kurono os - linux syscall abi translation layer - implementation
//  intercepts int 0x80 and translates linux syscalls to kurono operations

#include "../virt/hypervisor.h"   // guest cpus park here
#include "../net/ipv6.h"
#include "../system/limits.h"
#include "../net/tcpip.h"   // multicast membership
#include "../system/opencode_host.h"   // [oc] terminal lines
#include "ls_internal.h"   // shared decls for the split syscall layer
#include "ls_ipc.h"
#include "ls_fifo.h"
#include "../kernel/time.h"
#include "../system/power.h"   // reboot(2)
#include "ls_mm.h"         // ext4 MAP_SHARED coherence hooks
#include "ls_inotify.h"
#include "ls_netlink.h"
#include "ls_proclim.h"
#include "ls_async.h"
#include "ls_seccomp.h"
#include "../fs/fs_hooks.h"
#include "../fs/mount_table.h"   // datafs mount table routing
#include "../store/app_sandbox.h"
#include "../drivers/nvme.h"   // the LKL write grant
#include "../system/kos.h"   // Kos::Cmdline for ls_boot_flag
#include "../ui/kcast.h"
#include "../system/freezerec.h"   // freeze monitor from a kls waiter
#include "../fs/datafs.h"   // sync(2): which store holds the user tree
#include "../fs/persist.h"   // why a sync failed
#include "../kernel/kld_dri.h"

// fixed-size path-buffer cache: PathBuf/HeapPath allocate once per CPU workload
// and reuse the block instead of calling the kernel heap on every syscall.
struct PbCache { void* p[16]; int n; };
static PbCache g_pb_cache[3];
static Spinlock g_pb_cache_lock;
static int pathbuf_class(int n) {
    if (n == 4096) return 0;
    if (n == 4097) return 1;
    if (n == 8192) return 2;
    return -1;
}
void* pathbuf_alloc(int n) {
    if (n <= 0) return nullptr;
    int c = pathbuf_class(n);
    if (c >= 0) {
        SpinLockGuard g(g_pb_cache_lock);
        if (g_pb_cache[c].n) return g_pb_cache[c].p[--g_pb_cache[c].n];
    }
    return KernelHeap::Alloc((size_t)n);
}
void pathbuf_free(void* p, int n) {
    if (!p) return;
    int c = pathbuf_class(n);
    if (c >= 0) {
        SpinLockGuard g(g_pb_cache_lock);
        if (g_pb_cache[c].n < 16) { g_pb_cache[c].p[g_pb_cache[c].n++] = p; return; }
    }
    KernelHeap::Free(p);
}


// ext4 journal (group commit): fsync/fdatasync of an ext4 fd commits the open batch (ext4.cpp). (ds/journal)
int Ext4Fsync(uint32_t inode_num);
int Ext4Sync();   // ext4.cpp: commit + flush the legacy volume
int64_t linux_lseek64_impl(int fd, int64_t offset, uint32_t whence);   // ls_fs.cpp



LinuxProcess LinuxSyscall::procs[LINUX_MAX_PROCS];
int LinuxSyscall::current_proc_cpu[SMP_MAX_CPUS] = {};

// /proc/<pid> lookups used by ResolvePath and kill() before the procfs
// helpers appear: declared in ls_internal.h (fs section).

// console output capture ring buffer
char LinuxSyscall::console_buf[CONSOLE_BUF_SIZE];
int  LinuxSyscall::console_head = 0;
int  LinuxSyscall::console_tail = 0;

// stdin injection ring buffer
char LinuxSyscall::stdin_buf[STDIN_BUF_SIZE];
int  LinuxSyscall::stdin_head = 0;
int  LinuxSyscall::stdin_tail = 0;

// the uart busy-waits about 23.6 us per byte, so firefox debug probes cost real
// time and are off by default. kurono.fftrace=1 turns them on; the count and markers stay.
bool g_fftrace = false;
char g_strace_name[16] = {0};   // kurono.strace=NAME
extern bool g_pflooptest;   // kurono.pflooptest=1, kurono_kernel.cpp
// kurono.lktrace=1: log advisory locks and -shm maps on opencode/sqlite paths
bool g_lktrace = false;
volatile bool g_wltrace = false;        // kurono.wltrace=1 wayland protocol trace
extern uint32_t g_retire_pending_dbg;
Process* g_retire_ring[512];
uint64_t g_retire_ms[512];
uint32_t g_retire_n = 0;
volatile uint32_t g_ffsnap_secs = 0;   // kurono.ffsnap=N census snapshots
extern bool g_sctrace;
bool g_cc_nokvfs_destroy = false;   // kurono.cc.nokvfs=1: a/b switch for the exit-time kvfs close
bool g_as_flush = true;          // kurono.asflush=0: local tlb flush by process identity
bool g_pf_retry_window = true;   // kurono.pfretry=0: lifetime stale-tlb retry count
bool g_cc_nopidfd = false;          // kurono.cc.nopidfd=1: a/b switch for the real pidfd readiness

// defined after the anon namespace; the ring-0 timer preempt below calls it.
void alarm_sweep();


extern bool g_futex_sig;   // kurono.futexsig
extern bool g_sched_fx_eager;   // kurono.fxeager, proc/scheduler.cpp: rt_sigreturn restores the sigframe's fpstate
// kurono.zcopy=old brings back the in-kernel sendfile/copy_file_range loops
// (defined out here, the anonymous namespace below would hide it)
bool g_zcopy_einval = true;
// kurono.symlinks=old makes lstat and readlink follow every link, and absolute targets are
// stored untranslated.
bool g_symlink_old = false;
// kurono.getdents=nodots: no "." / ".." entries in a kvfs directory listing
bool g_getdents_nodots = false;
bool g_sigchld = true;   // kurono.sigchld=0, see post_sigchld
bool g_exit_pending_sig = true;   // kurono.exitsig=0: exit ignores a pending fatal signal
bool g_umask_on = true;   // kurono.umask=0: new files/dirs keep the mode asked for
uint16_t g_proc_umask[LINUX_MAX_PROCS];   // per process, inherited at fork
uint8_t  g_proc_appprof[LINUX_MAX_PROCS]; // app sandbox profile id, inherited at fork/clone
// pids got reused instantly so kill $pid could hit literally anything. fixed dont touch
bool g_pid_mono = true;   // kurono.pidmono=0: pid = table slot + 100 again
bool g_pgrp_zombies = true;   // kurono.pgrpzombie=0: an exited child leaves its group at once
// pipe used to just give up past 64k lol. now it waits like a normal pipe
bool g_pipe_block = true;   // kurono.pipeblock=0: a full pipe answers EAGAIN, no SIGPIPE
bool g_sigsus_yield = true;   // kurono.sigsusyield=0: rt_sigsuspend does not yield

// a wait that holds its cpu in ring 0 never ends on a 2-cpu machine when the thread it
// waits for needs that cpu (one program cpu): flock, F_SETLKW and a full pty froze the
// machine. they park and restart, like the connect park. =0 gives the old loop back.
bool g_lock_park = true;    // kurono.lockpark=0: fcntl F_SETLKW / flock hold the cpu
bool g_pty_park  = true;    // kurono.ptypark=0: a full pty holds the cpu
bool g_job_park  = false;   // kurono.jobpark=1: stopped-job bsp wait yields
bool g_sigsus_park = false; // kurono.sigsus=1: rt_sigsuspend park
bool g_poll_sig_pre = true; // kurono.pollsig=0: old check placement (after the park attempt)
// an x64 SYSCALL entry can restart with x64 syscall numbers; an int 0x80 entry
// (i386 numbering) cannot, so the restarting parks are x64-only.
namespace lsx {
bool g_x64_entry[SMP_MAX_CPUS];
}

static void sig_group_release(Process* leader);   // defined below the anonymous namespace; used by the wait paths
uint64_t* KphCloneAcc();   // scheduler.cpp [klsphase]
extern uint64_t g_kph_exec[8], g_kph_exec_n;   // ls_proc.cpp [klsphase] exec
namespace {

// each cpu has its own syscall-entry frame pointer and rewrite flags, so two cores
// can be in int 0x80 at once. the cpu does not migrate mid-syscall.
}
namespace lsx {
InterruptFrame* g_cur_syscall_frame[SMP_MAX_CPUS] = {};
bool g_cur_frame_rewritten[SMP_MAX_CPUS]  = {};
bool g_resume_us_session[SMP_MAX_CPUS]    = {};
int  g_resume_us_exit[SMP_MAX_CPUS]       = {};
}
namespace {
#define current_syscall_frame      g_cur_syscall_frame[SMP::CpuIndex()]
#define current_frame_rewritten    g_cur_frame_rewritten[SMP::CpuIndex()]
#define resume_userspace_session   g_resume_us_session[SMP::CpuIndex()]
#define resume_userspace_exit_code g_resume_us_exit[SMP::CpuIndex()]

}
namespace lsx {
// this is the kls lock, one recursive per-cpu-owner lock serializing linux syscall
// bodies across cores. with kurono.apthreads ring 3 stays parallel while ring 0 serializes.
volatile uint32_t g_kls_word  = 0;
int               g_kls_depth[SMP_MAX_CPUS] = {};
// when each cpu FRESH-acquired the kls (depth 0->1), for the BSP-wedge
// watchdog: a firefox thread that enters a syscall on the bsp, takes the kls,
// and wedges without yielding starves the cooperative GUIProcess -> the whole
// guest hangs (the mstate-diagnosed ~73s early-stall). the irq0 timer samples
// this to name the wedged syscall (kls_timer_preempt). 0 = not held.
volatile uint64_t g_kls_hold_start_ms[SMP_MAX_CPUS] = {};
volatile uint8_t  g_kls_waiting[SMP_MAX_CPUS] = {};   // cpu is spinning for kls
static bool g_kls_nosteal = false;                     // freeze test 2

// this is the shared acquire spin with the liveness-gated orphan steal. contention
// time is read only on the contended path.
static uint64_t g_kls_acq = 0;        // fresh acquires
static uint64_t g_kls_contended = 0;  // fresh acquires that had to spin
static uint64_t g_kls_spin_ms = 0;    // total wall-time spinning for the lock

// under sched=2 the bsp's kernel processes take kls too, and a waiting bsp raises
// this flag so contended aps hold off until it has a turn.
static volatile uint32_t g_kls_bsp_wants = 0;

void kls_acquire_spin(uint32_t cpu, uint32_t me) {
    // fast path: uncontended acquire, no clock read. it must honour a waiting
    // service cpu's flag exactly like the spin loop below does, or an ap that
    // arrives just as the holder lets go walks straight past the desktop's
    // claim and cpu0 waits another whole critical section. the flag is almost
    // always 0, so the extra check costs one load.
    uint32_t fast_wants = __atomic_load_n(&g_kls_bsp_wants, __ATOMIC_ACQUIRE);
    bool fast_ok = fast_wants == 0 || !Scheduler::SchedV2() ||
                   (Scheduler::KernelProcCpu(cpu) && (cpu == 0 || cpu != Scheduler::VmCpu()));
    if (fast_ok) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&g_kls_word, &expected, me, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            g_kls_acq++;
            __atomic_store_n(&g_kls_waiting[cpu < SMP_MAX_CPUS ? cpu : 0], 0, __ATOMIC_RELEASE);
            return;
        }
    }
    // contended: account it and time the spin.
    g_kls_acq++;
    __atomic_store_n(&g_kls_waiting[cpu < SMP_MAX_CPUS ? cpu : 0], 1, __ATOMIC_RELEASE);
    g_kls_contended++;
    uint64_t spin_t0 = Timer::GetRealMs64();
    bool bsp_prio = Scheduler::SchedV2();
    // the waiting cpu runs kernel procs: cpu 0, or a service cpu under
    // kurono.svccpu (the desktop, audio, the vm host). one bit per such cpu, so
    // two waiting service cpus cannot clear each other's claim.
    // (not the vm cpu: the vm host re-takes kls after every guest exit and would
    // keep the programs' syscalls queued behind it.)
    bool i_prio = bsp_prio && Scheduler::KernelProcCpu(cpu) && (cpu == 0 || cpu != Scheduler::VmCpu());
    uint32_t my_bit = 1u << (cpu & 31u);
    if (i_prio) __atomic_or_fetch(&g_kls_bsp_wants, my_bit, __ATOMIC_RELEASE);
    uint64_t heal_start = 0, heal_spins = 0;
    uint32_t last_owner = 0;
    // a waiter running with IF off (a kernel-mode fault or an IF-off section) cannot take the
    // TLB broadcast IPI. It services a pending round while it spins, so a fork's demotion
    // shootdown can complete.
    uint64_t fl_spin;
    __asm__ __volatile__("pushfq; pop %0" : "=r"(fl_spin) :: "memory");
    const bool kls_if_off = (fl_spin & 0x200ULL) == 0;
    uint32_t tlb_serv = 0;
    for (;;) {
        uint32_t expected = 0;
        bool yield_to_bsp = bsp_prio && !i_prio &&
                            __atomic_load_n(&g_kls_bsp_wants, __ATOMIC_ACQUIRE);
        if (!yield_to_bsp &&
            __atomic_compare_exchange_n(&g_kls_word, &expected, me, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            if (i_prio) __atomic_and_fetch(&g_kls_bsp_wants, ~my_bit, __ATOMIC_RELEASE);
            g_kls_spin_ms += Timer::GetRealMs64() - spin_t0;
            __atomic_store_n(&g_kls_waiting[cpu < SMP_MAX_CPUS ? cpu : 0], 0, __ATOMIC_RELEASE);
            return;
        }
        for (;;) {
            __asm__ __volatile__("pause" ::: "memory");
            if (kls_if_off && ((++tlb_serv & 0x3FFu) == 0)) SMP::ServicePendingTlbInline();
            uint32_t w = __atomic_load_n(&g_kls_word, __ATOMIC_RELAXED);
            if (w == 0 && !(bsp_prio && !i_prio &&
                            __atomic_load_n(&g_kls_bsp_wants, __ATOMIC_ACQUIRE)))
                break;                         // freed - go retry the cas
            // sample the clock cheaply (every 65536 spins, not every iteration).
            if ((++heal_spins & 0xFFFF) == 0) {
                FreezeRec::Poll();   // every monitor proc may be blocked on kls too
                uint64_t now = Timer::GetRealMs64();
                // the elapsed window measures ONE owner's hold, not this
                // waiter's total starvation: reset whenever the lock changes
                // hands, or heavy contention would hard-steal from an innocent
                // fresh owner after 3s of cumulative short healthy holds.
                if (heal_start == 0 || w != last_owner) { heal_start = now; last_owner = w; }
                else if (w != 0 && w != me) {
                    // steal gate: owner cpu parked offline (containment) = provably
                    // dead, steal after 200ms. anything else: only after the 3s hard
                    // bound (nmi-watchdog backstop), loudly - a live steal hands the
                    // kls serializer to two cores at once.
                    PerCpu* oc = ((w - 1u) < SMP_MAX_CPUS) ? SMP::ByIndex(w - 1u) : nullptr;
                    bool owner_dead = (oc && !oc->online);
                    bool hard_bound = (now - heal_start > 3000);
                    if ((owner_dead && now - heal_start > 200) || hard_bound) {
                        if (g_kls_nosteal) continue;
                        uint32_t victim = w;
                        if (__atomic_compare_exchange_n(&g_kls_word, &victim, me, false,
                                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                            if (i_prio) __atomic_and_fetch(&g_kls_bsp_wants, ~my_bit, __ATOMIC_RELEASE);
                            int vdepth = (victim - 1u) < SMP_MAX_CPUS ? g_kls_depth[victim - 1u] : -1;
                            if ((victim - 1u) < SMP_MAX_CPUS) g_kls_depth[victim - 1u] = 0;
                            SerialLogger::Log(owner_dead
                                ? "[kls] stole lock from parked-dead cpu\r\n"
                                : "[kls] HARD steal: live owner held >3s - hunt this hold\r\n");
                            {
                                uint32_t vc = victim - 1u;
                                PerCpu* vp = (vc < SMP_MAX_CPUS) ? SMP::ByIndex(vc) : nullptr;
                                Process* vt = vp ? vp->current : nullptr;
                                SerialLogger::Log("[kls] victim cpu="); SerialLogger::LogDec((int)vc);
                                SerialLogger::Log(" ctx="); SerialLogger::LogDec(-1);
                                SerialLogger::Log(" task="); SerialLogger::LogDec(vt ? (int)vt->pid : -1);
                                SerialLogger::Log(" kproc="); SerialLogger::LogDec(vt ? (int)vt->is_kernel_proc : -1);
                                SerialLogger::Log(" name="); SerialLogger::Log(vt ? vt->name : "-");
                                SerialLogger::Log(" depth="); SerialLogger::LogDec(vdepth);
                                SerialLogger::Log(" held_ms="); SerialLogger::LogDec(vc < SMP_MAX_CPUS && g_kls_hold_start_ms[vc] ? (int)(now - g_kls_hold_start_ms[vc]) : -1);
                                SerialLogger::Log(" nr="); SerialLogger::LogDec(vt ? (int)vt->user_frame.rax : -1);
                                SerialLogger::Log(" urip="); SerialLogger::LogHex64(vt ? vt->user_frame.rip : 0);
                                SerialLogger::Log(" wants="); SerialLogger::LogDec((int)g_kls_bsp_wants);
                                mm_log_wait(vc);   // the lock the victim itself waits for
                                SerialLogger::Log("\r\n");
                            }
                            __atomic_store_n(&g_kls_waiting[cpu < SMP_MAX_CPUS ? cpu : 0], 0, __ATOMIC_RELEASE);
                            return;
                        }
                        heal_start = now;      // lost the steal race - re-arm
                    }
                }
            }
        }
    }
}

// the kls profile (kurono.klsprof=1) records per syscall how often the serializer
// was taken, how long it was held and how long the acquirer spun.
constexpr int KP_NR = 352, KP_FAULT = 352, KP_OTHER = 354, KP_SLOTS = 355;
bool g_klsprof = false;
static uint16_t g_kls_ctx[SMP_MAX_CPUS];
static uint64_t g_kls_t0[SMP_MAX_CPUS];
static uint16_t g_kls_held_ctx[SMP_MAX_CPUS];
static uint64_t g_kp_cnt[KP_SLOTS], g_kp_hold[KP_SLOTS], g_kp_max[KP_SLOTS], g_kp_spin[KP_SLOTS];
// hold-time distribution per context (kurono.klsprof=1): decade buckets
// <10us <100us <1ms <10ms <100ms <1s >=1s, so a seconds-long hold shows up even
// when the mean hides it. side table, filled where the hold closes.
constexpr int KP_HB = 7;
static uint32_t g_kp_hist[KP_SLOTS][KP_HB];
// the same holds in log2 buckets (bucket b = [2^b, 2^(b+1)) us, b 0 also < 1 us,
// 24 buckets to ~16 s), so [klsp99] can name a p99 per context and per kernel
// proc, not just a decade. waits: the longest single acquire spin per waiter
// context and the spin per kernel proc (the gui waiting behind a holder is the
// desktop stall). kurono.klsprof=1, side tables.
constexpr int KP_L2 = 24;
static uint32_t g_kp_l2[KP_SLOTS][KP_L2];
static uint64_t g_kp_wmax[KP_SLOTS];
static uint32_t g_kp_w20[KP_SLOTS];   // acquires that waited >= 20 ms
static inline int kp_l2b(uint64_t us) { int b = 0; while (b < KP_L2 - 1 && us >= (2ull << b)) b++; return b; }
uint64_t g_kp_tpu = 0;   // tsc ticks per us, set with the profile flag
static inline void kp_hist(uint16_t x, uint64_t ticks) {
    if (x >= KP_SLOTS) x = KP_OTHER;
    uint64_t us = g_kp_tpu ? ticks / g_kp_tpu : 0;
    int b = 0;
    for (uint64_t lim = 10; b < KP_HB - 1 && us >= lim; lim *= 10) b++;
    g_kp_hist[x][b]++;
    g_kp_l2[x][kp_l2b(us)]++;
}
uint64_t kp_tsc() { uint32_t lo, hi; __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }
// result classes for the hot waiters (read 0, poll 7, epoll_wait 232, ppoll
// 271, nanosleep 35, recvmsg 47): 0 = >0, 1 = ==0, 2 = -EAGAIN, 3 = other <0,
// 4 = frame rewritten (parked / restarted / switched). read also by fd type.
static uint64_t g_kp_res[6][5];
static uint64_t g_kp_rdtype[24][5];
static uint64_t g_kp_fdt_n[3][24], g_kp_fdt_t[3][24], g_kp_fdt_m[3][24];   // [klsfd] mmap/ftruncate/close by fd type
static inline int kp_hot(uint64_t nr) {
    switch (nr) { case 0: return 0; case 7: return 1; case 232: return 2; case 271: return 3; case 35: return 4; case 47: return 5; }
    return -1;
}
void kls_set_ctx(uint64_t nr) {
    uint32_t c = SMP::CpuIndex(); if (c >= SMP_MAX_CPUS) c = 0;
    g_kls_ctx[c] = (uint16_t)(nr < (uint64_t)KP_SLOTS ? nr : (uint64_t)KP_OTHER);
}

// a relax drops the lock mid-body: close the hold there and reopen it after the
// re-acquire, so the profile counts only time actually held.
void kp_pause(uint32_t cpu) {
    if (!g_klsprof || !g_kls_t0[cpu]) return;
    uint64_t h = kp_tsc() - g_kls_t0[cpu];
    uint16_t x = g_kls_held_ctx[cpu];
    g_kp_hold[x] += h; if (h > g_kp_max[x]) g_kp_max[x] = h;
    kp_hist(x, h);
    g_kls_t0[cpu] = 0;
}
void kp_resume(uint32_t cpu) { if (g_klsprof) g_kls_t0[cpu] = kp_tsc(); }

// the kernel-proc share of kls by proc (the "kproc" context), kurono.klsprof=1:
// kernel procs are spawned early, so their pids fit a small table.
static uint64_t g_kpk_hold[128], g_kpk_max[128];
static uint32_t g_kpk_cnt[128];
static uint32_t g_kpk_l2[128][KP_L2];             // hold distribution per kernel proc
static uint64_t g_kpk_spin[128], g_kpk_wmax[128];  // waits per kernel proc
// slot per kernel proc pid: open addressing, so a late proc (the vm host and its
// vcpus get pids in the hundreds) still gets its own row. claimed under kls.
static uint32_t g_kpk_pid[128];
static inline uint32_t kp_kslot(uint32_t pid) {
    for (uint32_t k = 0; k < 128; k++) {
        uint32_t i = (pid + k) & 127u;
        if (g_kpk_pid[i] == pid) return i;
        if (g_kpk_pid[i] == 0) { g_kpk_pid[i] = pid; return i; }
    }
    return 0;
}
static inline void kp_kproc_note(uint64_t h) {
    Process* cp = Scheduler::GetCurrentProcess();
    uint32_t pid = kp_kslot(cp ? cp->pid : 0);
    g_kpk_hold[pid] += h; g_kpk_cnt[pid]++;
    if (h > g_kpk_max[pid]) g_kpk_max[pid] = h;
    g_kpk_l2[pid][kp_l2b(g_kp_tpu ? h / g_kp_tpu : 0)]++;
}

// dont remove this lock cuz it looks slow. it is slow, it's also the only thing holding this together rn
extern "C" bool kls_busy_elsewhere() {
    const uint32_t w = __atomic_load_n(&g_kls_word, __ATOMIC_RELAXED);
    return w && w != SMP::CpuIndex() + 1u;
}
void kls_lock() {
    if (__builtin_expect(g_lockcheck_on, 0)) LockCheck::OnAcquire((const void*)&g_kls_word, (uint64_t)__builtin_return_address(0));   // lockdep-lite
    uint32_t cpu = SMP::CpuIndex();
    if (cpu >= SMP_MAX_CPUS) cpu = 0;
    uint32_t me = cpu + 1u;
    if (__atomic_load_n(&g_kls_word, __ATOMIC_RELAXED) == me) { g_kls_depth[cpu]++; return; }
    if (__builtin_expect(mm_lock_held_any(), 0)) mm_held_misuse("kls wanted", (uint64_t)__builtin_return_address(0));
    if (g_klsprof) {
        // who holds it as we start waiting: named by [klswait] if the wait is long.
        uint32_t hw = __atomic_load_n(&g_kls_word, __ATOMIC_RELAXED);
        uint32_t hc = hw ? hw - 1u : 0;
        uint16_t hx = (hw && hc < SMP_MAX_CPUS) ? g_kls_held_ctx[hc] : (uint16_t)0;
        uint64_t a = kp_tsc();
        kls_acquire_spin(cpu, me);
        uint64_t b = kp_tsc();
        uint16_t x = g_kls_ctx[cpu];
        if (x >= KP_SLOTS) x = KP_OTHER;
        g_kls_held_ctx[cpu] = x;
        g_kp_spin[x] += b - a;
        if (b - a > g_kp_wmax[x]) g_kp_wmax[x] = b - a;
        if (x == KP_KPROC) {
            Process* cp = Scheduler::GetCurrentProcess();
            uint32_t pid = kp_kslot(cp ? cp->pid : 0);
            g_kpk_spin[pid] += b - a;
            if (b - a > g_kpk_wmax[pid]) g_kpk_wmax[pid] = b - a;
        }
        if (hw && g_kp_tpu && (b - a) >= 20000ull * g_kp_tpu) {
            // [klswait]: an acquire that waited >= 20 ms, with the waiter and the
            // holder seen when the wait began (its context and task). logged with
            // the hold clock not yet started, bounded.
            g_kp_w20[x]++;
            static uint32_t s_wl = 0;
            if (s_wl < 300) {
                s_wl++;
                Process* wt = Scheduler::GetCurrentProcess();
                PerCpu* hp = hc < SMP_MAX_CPUS ? SMP::ByIndex(hc) : nullptr;
                Process* ht = hp ? hp->current : nullptr;
                SerialLogger::Log("[klswait] ms="); SerialLogger::LogDec((int)((b - a) / g_kp_tpu / 1000));
                SerialLogger::Log(" waiter=");
                if (x == KP_KPROC) SerialLogger::Log("kproc"); else if (x == KP_FAULT) SerialLogger::Log("pf");
                else if (x == KP_OTHER) SerialLogger::Log("other"); else SerialLogger::LogDec((int)x);
                SerialLogger::Log(":"); SerialLogger::Log(wt ? wt->name : "?");
                SerialLogger::Log(" cpu="); SerialLogger::LogDec((int)cpu);
                SerialLogger::Log(" holder=");
                if (hx == KP_KPROC) SerialLogger::Log("kproc"); else if (hx == KP_FAULT) SerialLogger::Log("pf");
                else if (hx == KP_OTHER) SerialLogger::Log("other"); else SerialLogger::LogDec((int)hx);
                SerialLogger::Log(":"); SerialLogger::Log(ht ? ht->name : "?");
                SerialLogger::Log(" hcpu="); SerialLogger::LogDec((int)hc);
                SerialLogger::Log("\r\n");
                b = kp_tsc();
            }
        }
        g_kls_t0[cpu] = b;
        g_kls_depth[cpu] = 1;
        g_kls_hold_start_ms[cpu] = Timer::GetRealMs64();
        return;
    }
    // this heals an orphaned lock only when its cpu owner is offline and can never
    // unlock. a live hold past 200 ms goes to the 3 s watchdog, because stealing it
    // puts two cores in the kls body.
    kls_acquire_spin(cpu, me);
    g_kls_depth[cpu] = 1;
    g_kls_hold_start_ms[cpu] = Timer::GetRealMs64();   // bsp-wedge watchdog
}

// one compare and swap: taken when free (or already held by this cpu), else
// false at once. for a kernel proc that has something better to do than spin,
// the input process on the gui's cpu.
bool kls_try_lock() {
    uint32_t cpu = SMP::CpuIndex();
    if (cpu >= SMP_MAX_CPUS) cpu = 0;
    const uint32_t me = cpu + 1u;
    if (__atomic_load_n(&g_kls_word, __ATOMIC_RELAXED) == me) { g_kls_depth[cpu]++; return true; }
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&g_kls_word, &expected, me, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return false;
    if (__builtin_expect(g_lockcheck_on, 0)) LockCheck::OnAcquire((const void*)&g_kls_word, (uint64_t)__builtin_return_address(0));
    g_kls_acq++;
    g_kls_depth[cpu] = 1;
    g_kls_hold_start_ms[cpu] = Timer::GetRealMs64();
    if (g_klsprof) { g_kls_held_ctx[cpu] = KP_KPROC; g_kls_t0[cpu] = kp_tsc(); }
    return true;
}

// [klslong] (kurono.klsprof=1): every kls hold of >= 20 ms, with the syscall,
// its first two arguments and the fd's path, so the long holders that stall the
// gui (it waits ~100 ms behind them) can be named. per-cpu side table.
uint64_t g_klslong_nr[SMP_MAX_CPUS], g_klslong_a0[SMP_MAX_CPUS], g_klslong_a1[SMP_MAX_CPUS];
static void klslong_note(uint32_t cpu, uint64_t ms) {
    static uint32_t s_n = 0;
    if (s_n >= 300) return;
    s_n++;
    uint64_t nr = g_klslong_nr[cpu];
    Process* t = Scheduler::GetCurrentProcess();
    SerialLogger::Log("[klslong] ms="); SerialLogger::LogDec((int)ms);
    if (nr == (uint64_t)KP_KPROC) SerialLogger::Log(" kproc");
    else if (nr == (uint64_t)KP_FAULT) SerialLogger::Log(" pf");
    else { SerialLogger::Log(" nr="); SerialLogger::LogDec((int)nr); }
    SerialLogger::Log(" who="); SerialLogger::Log(t ? t->name : "?");
    SerialLogger::Log(" a0="); SerialLogger::LogHex64(g_klslong_a0[cpu]);
    SerialLogger::Log(" a1="); SerialLogger::LogHex64(g_klslong_a1[cpu]);
    switch (nr) {   // fd syscalls: name the file
        case 0: case 1: case 3: case 5: case 8: case 16: case 17: case 18: case 19: case 20:
        case 40: case 72: case 74: case 75: case 77: case 217: case 285: case 295: case 296: case 327: case 328: {
            int fd = (int)(int64_t)g_klslong_a0[cpu];
            LinuxProcess* lp = LinuxSyscall::Current();
            if (lp && fd >= 0 && fd < LINUX_MAX_FDS && lp->fds[fd].open) {
                SerialLogger::Log(" type="); SerialLogger::LogDec((int)lp->fds[fd].type);
                SerialLogger::Log(" path="); SerialLogger::Log(fd_path(&lp->fds[fd]));
            }
            break;
        }
        default: break;
    }
    SerialLogger::Log("\r\n");
}

void kls_unlock() {
    uint32_t cpu = SMP::CpuIndex();
    if (cpu >= SMP_MAX_CPUS) cpu = 0;
    uint32_t me = cpu + 1u;
    if (__atomic_load_n(&g_kls_word, __ATOMIC_RELAXED) != me) return;  // never taken (bsp boot paths)
    if (--g_kls_depth[cpu] > 0) return;             // recursive hold
    uint64_t kls_hs_saved = g_kls_hold_start_ms[cpu];   // [klslong]
    g_kls_hold_start_ms[cpu] = 0;                    // released - watchdog off
    if (g_klsprof && g_kls_t0[cpu]) {
        uint64_t h = kp_tsc() - g_kls_t0[cpu];
        uint16_t x = g_kls_held_ctx[cpu];
        g_kp_cnt[x]++; g_kp_hold[x] += h; if (h > g_kp_max[x]) g_kp_max[x] = h;
        kp_hist(x, h);
        if (x == KP_KPROC) kp_kproc_note(h);   // which kernel proc held it
        g_kls_t0[cpu] = 0;
        if (kls_hs_saved) { uint64_t ms = Timer::GetRealMs64() - kls_hs_saved; if (ms >= 20) klslong_note(cpu, ms); }
    }
    if (__builtin_expect(g_lockcheck_on, 0)) LockCheck::OnRelease((const void*)&g_kls_word);   // lockdep-lite
    { uint32_t kls_exp = me; __atomic_compare_exchange_n(&g_kls_word, &kls_exp, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED); }   // cas, not a store: a hard steal may have taken it since we checked; never erase the thief
}

bool kls_held_here() {
    uint32_t c = SMP::CpuIndex(); if (c >= SMP_MAX_CPUS) c = 0;
    return __atomic_load_n(&g_kls_word, __ATOMIC_RELAXED) == c + 1u;
}
// set by the x64 entry for a syscall it runs without kls through kls_elide (not for the
// always-exempt futex family). a body that finds, after the gate looked, that it needs kls
// (the fd turned out to be a file, an inet socket, or SCM_RIGHTS traffic is involved) takes it
// itself with a KlsRescue, released when the scope ends.
static bool g_kls_elided[SMP_MAX_CPUS];
bool elided_here() { uint32_t c = SMP::CpuIndex(); return g_kls_elided[c < SMP_MAX_CPUS ? c : 0]; }
struct KlsRescue {
    bool taken = false;
    void take() { if (!taken && !kls_held_here()) { kls_lock(); taken = true; } }
    void takeIf(bool cond) { if (cond) take(); }
    ~KlsRescue() { if (taken) kls_unlock(); }
};
static void inet_put(int sd) {
    if (!LinuxNetBridge::DropRef(sd)) { KlsRescue kr; kr.take(); LinuxNetBridge::Close(sd); }
}
// [klsphase] (kurono.klsprof=1): tsc per phase of a long holder, accumulated
// under kls, printed with [klsp99] as name=avg_us per phase. fork: log, clone
// (Scheduler::CloneUserProcess), rext, create (CreateProcess), fill, fds, tail.
constexpr int KPH_N = 8;
uint64_t g_kph_fork[KPH_N], g_kph_fork_n;
struct KpPhase {
    uint64_t* acc; uint64_t t; int i;
    explicit KpPhase(uint64_t* a) : acc(g_klsprof ? a : nullptr), t(acc ? kp_tsc() : 0), i(0) {}
    void mark() { if (!acc) return; uint64_t n = kp_tsc(); if (i < KPH_N) acc[i] += n - t; i++; t = n; }
};
uint64_t g_mmap_pf_calls = 0, g_mmap_pf_pages = 0, g_mmap_pf_us = 0;   // mmap_prefetch counters
bool g_mmap_pf_verify = false;   // kurono.mmappfverify=1 (test only)
uint32_t g_mmap_pf_vchecked = 0, g_mmap_pf_vbad = 0;
// one [klsprof] line pair every 10 s: totals, then the top 12 contexts by hold
// time as nr:count:hold_ms:max_us:spin_ms.
void kls_prof_dump() {
    if (!g_klsprof) return;
    static uint64_t s_last = 0;
    uint64_t now = Timer::GetRealMs64();
    if (now - s_last < 10000) return;
    s_last = now;
    uint64_t f = CPUDetect::GetInfo().frequency.tsc_frequency;
    uint64_t per_us = f >= 1000000ull ? f / 1000000ull : 1;
    uint64_t th = 0, ts = 0, tc = 0;
    for (int i = 0; i < KP_SLOTS; i++) { th += g_kp_hold[i]; ts += g_kp_spin[i]; tc += g_kp_cnt[i]; }
    SerialLogger::Log("[klsprof] t="); SerialLogger::LogDec((int)now);
    SerialLogger::Log(" acq="); SerialLogger::LogDec((int)tc);
    SerialLogger::Log(" hold_ms="); SerialLogger::LogDec((int)(th / per_us / 1000));
    SerialLogger::Log(" spin_ms="); SerialLogger::LogDec((int)(ts / per_us / 1000));
    SerialLogger::Log(" top:");
    bool used[KP_SLOTS] = {};
    for (int k = 0; k < 12; k++) {
        int best = -1;
        for (int i = 0; i < KP_SLOTS; i++)
            if (!used[i] && g_kp_cnt[i] && (best < 0 || g_kp_hold[i] + g_kp_spin[i] > g_kp_hold[best] + g_kp_spin[best])) best = i;
        if (best < 0) break;
        used[best] = true;
        SerialLogger::Log(" ");
        if (best == KP_FAULT) SerialLogger::Log("pf");
        else if (best == KP_KPROC) SerialLogger::Log("kproc");
        else if (best == KP_OTHER) SerialLogger::Log("other");
        else SerialLogger::LogDec(best);
        SerialLogger::Log(":"); SerialLogger::LogDec((int)g_kp_cnt[best]);
        SerialLogger::Log(":"); SerialLogger::LogDec((int)(g_kp_hold[best] / per_us / 1000));
        SerialLogger::Log(":"); SerialLogger::LogDec((int)(g_kp_max[best] / per_us));
        SerialLogger::Log(":"); SerialLogger::LogDec((int)(g_kp_spin[best] / per_us / 1000));
    }
    SerialLogger::Log("\r\n");
    // the distribution: every context with a hold >= 1 ms, as
    // nr=<10us/<100us/<1ms/<10ms/<100ms/<1s/>=1s.
    {
        SerialLogger::Log("[klshist]");
        for (int i = 0; i < KP_SLOTS; i++) {
            if (!(g_kp_hist[i][3] | g_kp_hist[i][4] | g_kp_hist[i][5] | g_kp_hist[i][6])) continue;
            SerialLogger::Log(" ");
            if (i == KP_FAULT) SerialLogger::Log("pf");
            else if (i == KP_KPROC) SerialLogger::Log("kproc");
            else if (i == KP_OTHER) SerialLogger::Log("other");
            else SerialLogger::LogDec(i);
            SerialLogger::Log("=");
            for (int b = 0; b < KP_HB; b++) { if (b) SerialLogger::Log("/"); SerialLogger::LogDec((int)g_kp_hist[i][b]); }
        }
        SerialLogger::Log(" | mmappf n="); SerialLogger::LogDec((int)g_mmap_pf_calls);
        SerialLogger::Log(" pages="); SerialLogger::LogDec((int)g_mmap_pf_pages);
        SerialLogger::Log(" io_ms="); SerialLogger::LogDec((int)(g_mmap_pf_us / 1000));
        if (g_mmap_pf_verify) {
            uint32_t kc = 0, kb = 0; KFS::RunVerifyStats(&kc, &kb);
            SerialLogger::Log(" verify pages="); SerialLogger::LogDec((int)g_mmap_pf_vchecked);
            SerialLogger::Log(" bad="); SerialLogger::LogDec((int)g_mmap_pf_vbad);
            SerialLogger::Log(" kfsrun blocks="); SerialLogger::LogDec((int)kc);
            SerialLogger::Log(" bad="); SerialLogger::LogDec((int)kb);
        }
        SerialLogger::Log("\r\n");
    }
    // the kernel procs behind "kproc": name:count:hold_ms:max_us, top 6.
    {
        SerialLogger::Log("[klsprof] kproc:");
        bool kused[128] = {};
        for (int k = 0; k < 6; k++) {
            int best = -1;
            for (int i = 0; i < 128; i++)
                if (!kused[i] && g_kpk_cnt[i] && (best < 0 || g_kpk_hold[i] > g_kpk_hold[best])) best = i;
            if (best < 0) break;
            kused[best] = true;
            Process* bp = Scheduler::FindProcessByPid(g_kpk_pid[best]);
            SerialLogger::Log(" "); SerialLogger::Log(bp ? bp->name : "?");
            SerialLogger::Log(":"); SerialLogger::LogDec((int)g_kpk_cnt[best]);
            SerialLogger::Log(":"); SerialLogger::LogDec((int)(g_kpk_hold[best] / per_us / 1000));
            SerialLogger::Log(":"); SerialLogger::LogDec((int)(g_kpk_max[best] / per_us));
        }
        SerialLogger::Log("\r\n");
    }
    // [klsp99] holders: the top 12 contexts by hold as ctx:holds:hold_ms:p99_us:max_us;
    // waiters: the top 8 by spin as ctx:spin_ms:max_wait_us:waits>=20ms; then the
    // kernel procs as name:hold_ms:p99_us:max_us:spin_ms:max_wait_us. a p99 is the
    // upper edge of its log2 bucket.
    {
        auto p99 = [](const uint32_t* l2) -> uint64_t {
            uint64_t tot = 0; for (int b = 0; b < KP_L2; b++) tot += l2[b];
            if (!tot) return 0;
            uint64_t lim = tot - tot / 100, cum = 0;
            for (int b = 0; b < KP_L2; b++) { cum += l2[b]; if (cum >= lim) return 2ull << b; }
            return 2ull << (KP_L2 - 1);
        };
        auto ctxname = [](int i) {
            if (i == KP_FAULT) SerialLogger::Log("pf");
            else if (i == KP_KPROC) SerialLogger::Log("kproc");
            else if (i == KP_OTHER) SerialLogger::Log("other");
            else SerialLogger::LogDec(i);
        };
        SerialLogger::Log("[klsp99] hold:");
        bool u2[KP_SLOTS] = {};
        for (int k = 0; k < 12; k++) {
            int best = -1;
            for (int i = 0; i < KP_SLOTS; i++)
                if (!u2[i] && g_kp_cnt[i] && (best < 0 || g_kp_hold[i] > g_kp_hold[best])) best = i;
            if (best < 0) break;
            u2[best] = true;
            SerialLogger::Log(" "); ctxname(best);
            SerialLogger::Log(":"); SerialLogger::LogDec((int)g_kp_cnt[best]);
            SerialLogger::Log(":"); SerialLogger::LogDec((int)(g_kp_hold[best] / per_us / 1000));
            SerialLogger::Log(":"); SerialLogger::LogDec((int)p99(g_kp_l2[best]));
            SerialLogger::Log(":"); SerialLogger::LogDec((int)(g_kp_max[best] / per_us));
        }
        SerialLogger::Log(" | wait:");
        bool u3[KP_SLOTS] = {};
        for (int k = 0; k < 8; k++) {
            int best = -1;
            for (int i = 0; i < KP_SLOTS; i++)
                if (!u3[i] && g_kp_spin[i] && (best < 0 || g_kp_spin[i] > g_kp_spin[best])) best = i;
            if (best < 0) break;
            u3[best] = true;
            SerialLogger::Log(" "); ctxname(best);
            SerialLogger::Log(":"); SerialLogger::LogDec((int)(g_kp_spin[best] / per_us / 1000));
            SerialLogger::Log(":"); SerialLogger::LogDec((int)(g_kp_wmax[best] / per_us));
            SerialLogger::Log(":"); SerialLogger::LogDec((int)g_kp_w20[best]);
        }
        {   // uart cost: lines and the mean flush time (a laptop without a uart pays ~0).
            uint64_t sl = 0, st = 0; SerialLogger::FlushStats(&sl, &st);
            SerialLogger::Log(" | ser lines="); SerialLogger::LogDec((int)sl);
            SerialLogger::Log(" ms="); SerialLogger::LogDec((int)(st / per_us / 1000));
            SerialLogger::Log(" us_per_line="); SerialLogger::LogDec(sl ? (int)(st / per_us / sl) : 0);
            SerialLogger::Log(" dropped="); SerialLogger::LogDec((int)SerialLogger::UartDropped());
        }
        if (g_kph_fork_n) {   // [klsphase] fork
            static const char* const FN[7] = { "log", "clone", "rext", "create", "fill", "fds", "tail" };
            SerialLogger::Log(" | fork_us n="); SerialLogger::LogDec((int)g_kph_fork_n);
            for (int k = 0; k < 7; k++) {
                SerialLogger::Log(" "); SerialLogger::Log(FN[k]); SerialLogger::Log("=");
                SerialLogger::LogDec((int)(g_kph_fork[k] / per_us / g_kph_fork_n));
            }
            uint64_t* g_kph_clone = KphCloneAcc();
            static const char* const CN[6] = { "alloc", "log", "init", "as", "kstack", "copy" };
            {
                uint64_t ct = 0, ce = 0, cl = 0; KernelVMM::CloneStats(&ct, &ce, &cl);
                SerialLogger::Log(" | as tables="); SerialLogger::LogDec((int)(ct / g_kph_fork_n));
                SerialLogger::Log(" empty="); SerialLogger::LogDec((int)(ce / g_kph_fork_n));
                SerialLogger::Log(" leaves="); SerialLogger::LogDec((int)(cl / g_kph_fork_n));
            }
            SerialLogger::Log(" | clone_us");
            for (int k = 0; k < 6; k++) {
                SerialLogger::Log(" "); SerialLogger::Log(CN[k]); SerialLogger::Log("=");
                SerialLogger::LogDec((int)(g_kph_clone[k] / per_us / g_kph_fork_n));
            }
        }
        {   // [klsphase] exec (ls_proc.cpp xph_*)
            if (::g_kph_exec_n) {
                static const char* const XN[8] = { "pre", "args", "as", "chk", "reg", "retire", "tail", "cloexec" };
                SerialLogger::Log(" | exec_us n="); SerialLogger::LogDec((int)g_kph_exec_n);
                for (int k = 0; k < 8; k++) {
                    SerialLogger::Log(" "); SerialLogger::Log(XN[k]); SerialLogger::Log("=");
                    SerialLogger::LogDec((int)(::g_kph_exec[k] / per_us / ::g_kph_exec_n));
                }
            }
        }
        SerialLogger::Log("\r\n[klsp99] kproc:");
        bool u4[128] = {};
        for (int k = 0; k < 8; k++) {
            int best = -1;
            for (int i = 0; i < 128; i++)
                if (!u4[i] && (g_kpk_cnt[i] || g_kpk_spin[i]) &&
                    (best < 0 || g_kpk_hold[i] + g_kpk_spin[i] > g_kpk_hold[best] + g_kpk_spin[best])) best = i;
            if (best < 0) break;
            u4[best] = true;
            Process* bp = Scheduler::FindProcessByPid(g_kpk_pid[best]);
            SerialLogger::Log(" "); SerialLogger::Log(bp ? bp->name : "?");
            SerialLogger::Log(":"); SerialLogger::LogDec((int)(g_kpk_hold[best] / per_us / 1000));
            SerialLogger::Log(":"); SerialLogger::LogDec((int)p99(g_kpk_l2[best]));
            SerialLogger::Log(":"); SerialLogger::LogDec((int)(g_kpk_max[best] / per_us));
            SerialLogger::Log(":"); SerialLogger::LogDec((int)(g_kpk_spin[best] / per_us / 1000));
            SerialLogger::Log(":"); SerialLogger::LogDec((int)(g_kpk_wmax[best] / per_us));
        }
        SerialLogger::Log("\r\n");
    }
    static const char* const HN[6] = { "read", "poll", "epoll", "ppoll", "nsleep", "recvmsg" };
    {   // [klsfd] type:n:ms:max_us per call
        static const char* const FN3[3] = { "mmap", "ftrunc", "close" };
        SerialLogger::Log("[klsfd]");
        for (int r = 0; r < 3; r++) {
            SerialLogger::Log(" "); SerialLogger::Log(FN3[r]); SerialLogger::Log(":");
            for (int t = 0; t < 24; t++) {
                if (!g_kp_fdt_n[r][t]) continue;
                SerialLogger::Log(" t"); SerialLogger::LogDec(t); SerialLogger::Log("=");
                SerialLogger::LogDec((int)g_kp_fdt_n[r][t]); SerialLogger::Log(":");
                SerialLogger::LogDec((int)(g_kp_fdt_t[r][t] / per_us / 1000)); SerialLogger::Log(":");
                SerialLogger::LogDec((int)(g_kp_fdt_m[r][t] / per_us));
            }
        }
        SerialLogger::Log("\r\n");
    }
    SerialLogger::Log("[klsprof] res(>0/0/eagain/err/parked):");
    for (int h = 0; h < 6; h++) {
        SerialLogger::Log(" "); SerialLogger::Log(HN[h]); SerialLogger::Log("=");
        for (int k = 0; k < 5; k++) { if (k) SerialLogger::Log("/"); SerialLogger::LogDec((int)g_kp_res[h][k]); }
    }
    SerialLogger::Log(" | read by fdtype:");
    for (int t = 0; t < 24; t++) {
        uint64_t tot = 0; for (int k = 0; k < 5; k++) tot += g_kp_rdtype[t][k];
        if (!tot) continue;
        SerialLogger::Log(" t"); SerialLogger::LogDec(t); SerialLogger::Log("=");
        for (int k = 0; k < 5; k++) { if (k) SerialLogger::Log("/"); SerialLogger::LogDec((int)g_kp_rdtype[t][k]); }
    }
    SerialLogger::Log("\r\n");
}

// these syscalls carry their own locking or touch no kls state, so they could run
// without the global lock. it is disabled: firefox hangs early with futex exempt,
// because the real futex handshake relied on kls ordering. return false until fixed.
static inline bool syscall_x64_kls_exempt(uint64_t nr) {
    switch (nr) {
        case 202: return true;   // futex - self-locked via g_futex_lock + wake_blocked_claim ordering
        case 0x4B564350: return true;   // a guest cpu runs in here for milliseconds (virt/vcpu_run.cpp)
        // the nanosleep dispatch stays kls-serialized: exempting 35/230 and descheduling
        // SleepMs64 hangs boots pre-KX2 in the glib thread-pool handshake, with the
        // pool-spawner wait-spin and a gmain ring-3 spin.
        default:  return false;  // every other call is still serialized by kls.
    }
}

// fully release the kls lock, breathe, reacquire at the same depth - for the
// in-kernel wait loops (poll/epoll with no sibling to switch to): holding the
// lock across a spin-until-ready loop would starve every other core's syscalls
// (and on an ap there is no PumpUI/SleepMs to yield into).
void kls_relax() {
    uint32_t cpu = SMP::CpuIndex();
    if (cpu >= SMP_MAX_CPUS) cpu = 0;
    uint32_t me = cpu + 1u;
    if (__atomic_load_n(&g_kls_word, __ATOMIC_RELAXED) != me) {
        __asm__ __volatile__("pause" ::: "memory");
        return;
    }
    int depth = g_kls_depth[cpu];
    kp_pause(cpu);
    { uint32_t kls_exp = me; __atomic_compare_exchange_n(&g_kls_word, &kls_exp, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED); }   // cas, not a store: a hard steal may have taken it since we checked; never erase the thief
    for (int i = 0; i < 128; i++) __asm__ __volatile__("pause" ::: "memory");
    // same liveness-gated self-heal as kls_lock (shared spin).
    kls_acquire_spin(cpu, me);
    g_kls_depth[cpu] = depth;
    kp_resume(cpu);
}

// a lock relax with a real sleep while the kls lock is released, for waits like flock
// that can spin for seconds. the old shape slept while holding the lock, starving
// other cores and risking a deadlock.
void kls_relax_sleep_ms(uint32_t ms) {
    Scheduler::WakeLatNoteRing0((uint64_t)(uintptr_t)__builtin_return_address(0));
    uint32_t cpu = SMP::CpuIndex();
    if (cpu >= SMP_MAX_CPUS) cpu = 0;
    uint32_t me = cpu + 1u;
    if (__atomic_load_n(&g_kls_word, __ATOMIC_RELAXED) != me) {
        // an elided syscall on the bsp (poll, pipe/socket reads run without kls) must still give the
        // cooperative kernel procs their slice, they are the producers it waits on: same donation as
        // the entry valve's exempt arm. when there is nothing to donate (donation is default off)
        // fall back to a real hlt sleep, not a no-op: otherwise the in-kernel wait loops that call
        // this (do_poll_wait's bsp fallback) spin the whole bsp at full speed.
        if (cpu == 0 && g_kls_elided[0]) {
            if (!PowerManager::PumpKick() && !Scheduler::DonateToKernelProcs(ms))
                Scheduler::SleepMs(ms);
            return;
        }
        // just wait unlocked.
        uint64_t until = Timer::GetRealMs64() + ms;
        while (Timer::GetRealMs64() < until) __asm__ __volatile__("pause" ::: "memory");
        return;
    }
    int depth = g_kls_depth[cpu];
    kp_pause(cpu);
    { uint32_t kls_exp = me; __atomic_compare_exchange_n(&g_kls_word, &kls_exp, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED); }   // cas, not a store: a hard steal may have taken it since we checked; never erase the thief
    if (cpu == 0) {
        // the wake path donates a real slice to the kernel tasks, because the old sleep just
        // halted the cpu and donated nothing. kls is already released here.
        bool kicked = PowerManager::PumpKick();
        if (!kicked && !Scheduler::DonateToKernelProcs(ms)) {
            Scheduler::SleepMs(ms);
        }
    } else {
        uint64_t until = Timer::GetRealMs64() + ms;
        while (Timer::GetRealMs64() < until) __asm__ __volatile__("pause" ::: "memory");
    }
    kls_acquire_spin(cpu, me);
    g_kls_depth[cpu] = depth;
    kp_resume(cpu);
}
}
uint32_t LinuxSyscall::KlsOwnerCpu() {
    uint32_t w = __atomic_load_n(&lsx::g_kls_word, __ATOMIC_ACQUIRE);
    return w ? w - 1u : 0xFFFFFFFFu;
}
uint64_t LinuxSyscall::KlsHoldMs(uint32_t cpu) {
    if (cpu >= SMP_MAX_CPUS) return 0;
    uint64_t s = __atomic_load_n(&lsx::g_kls_hold_start_ms[cpu], __ATOMIC_ACQUIRE);
    if (!s) return 0;
    uint64_t now = Timer::GetRealMs64();
    return now > s ? now - s : 0;
}
uint32_t LinuxSyscall::KlsWaitingMask() {
    uint32_t m = 0;
    for (uint32_t c = 0; c < SMP_MAX_CPUS; c++)
        if (__atomic_load_n(&lsx::g_kls_waiting[c], __ATOMIC_ACQUIRE)) m |= (1u << (c & 31u));
    return m;
}
void LinuxSyscall::SetTestNoKlsSteal(bool on) { lsx::g_kls_nosteal = on; }
namespace {

// /dev/kshell is the rescue-agent command channel.


#define KSHELL_SESSIONS   8
#define KSHELL_OUT_MAX    32768
#define KSHELL_CMD_MAX    512

struct KShellSession {
    bool     used;
    bool     status_mode;   // caller wants the trailing \x02<exit>\x02 trailer
    bool     busy;          // a command is running in this slot with kls released; set/cleared under kls
    bool     free_pending;  // the last fd closed while busy: kshell_run frees the slot when the command ends
    int      status;
    uint32_t seq;        // open order (bumped again by each command), so the oldest session can be recycled
    int      out_len;
    int      out_pos;
    char     cmd[KSHELL_CMD_MAX];
    char     out[KSHELL_OUT_MAX];
};

// 8 * ~33 kb of shell-session output. allocated when a ksh session is opened
// and returned when the last one closes.
static KShellSession* g_kshell = nullptr;
static const size_t KSHELL_BYTES = sizeof(KShellSession) * KSHELL_SESSIONS;

// every command the shell registers is reachable through this device. the kernel
// still enforces one command with no shell metacharacters, and privileged commands go
// through the admin gate.
static const char* kshell_first_token(const char* cmd, int* out_len) {
    while (*cmd == ' ' || *cmd == '\t') cmd++;
    int n = 0;
    while (cmd[n] && cmd[n] != ' ' && cmd[n] != '\t') n++;
    *out_len = n;
    return cmd;
}

static uint32_t g_kshell_seq = 0;

// a process that exits without closing its session (a script that never runs
// `exec 3>&-`) would otherwise leak the slot for good and a later open would fail
// with EMFILE, so when every slot is taken the oldest one is recycled.
}  // split: exported below
namespace lsx {
int kshell_alloc() {
    if (!g_kshell) {
        g_kshell = (KShellSession*)PMM::AllocBytes(KSHELL_BYTES);
        if (!g_kshell) return -1;
        memset(g_kshell, 0, KSHELL_BYTES);
    }
    int pick = -1;
    for (int i = 0; i < KSHELL_SESSIONS; i++) {
        if (g_kshell[i].busy) continue;   // its command is still writing the buffers, never recycle it
        if (!g_kshell[i].used) { pick = i; break; }
        if (pick < 0 || (int32_t)(g_kshell[i].seq - g_kshell[pick].seq) < 0) pick = i;
    }
    if (pick < 0) return -1;
    g_kshell[pick].used = true;
    g_kshell[pick].status_mode = false;
    g_kshell[pick].free_pending = false;
    g_kshell[pick].status = 0;
    g_kshell[pick].seq = ++g_kshell_seq;
    g_kshell[pick].out_len = 0;
    g_kshell[pick].out_pos = 0;
    g_kshell[pick].cmd[0] = 0;
    return pick;
}

void kshell_free(int slot) {
    if (slot >= 0 && slot < KSHELL_SESSIONS && g_kshell) {
        // a command of this session is running on another cpu with kls released
        // (a sibling thread or a fork child closed the fd): it still reads cmd and
        // writes out, so the slot and the array stay until it ends.
        if (g_kshell[slot].busy) { g_kshell[slot].free_pending = true; return; }
        g_kshell[slot].used = false;
        g_kshell[slot].out_len = 0;
        g_kshell[slot].out_pos = 0;
        for (int i = 0; i < KSHELL_SESSIONS; i++) if (g_kshell[i].used || g_kshell[i].busy) return;
        PMM::FreeBytes(g_kshell, KSHELL_BYTES);
        g_kshell = nullptr;
    }
}
}  // namespace lsx
namespace {

// the shape check: one bare command name, no shell metacharacters. pipes and
// redirection belong to the caller's real shell (busybox sh), not here - this
// device executes exactly one registered kernel command and returns its output.
//
static bool kshell_shape_ok(const char* cmd) {
    for (const char* p = cmd; *p; p++) {
        char c = *p;
        if (c == ';' || c == '|' || c == '&' || c == '>' || c == '<' ||
            c == '`' || c == '$' || c == '\n' || c == '\r')
            return false;
    }
    int n = 0;
    const char* first = kshell_first_token(cmd, &n);
    if (!n) return false;
    for (int i = 0; i < n; i++) if (first[i] == '/') return false;
    return true;
}

static void kshell_out_puts(KShellSession* s, const char* msg) {
    int i = s->out_len;
    while (msg && *msg && i < KSHELL_OUT_MAX - 1) s->out[i++] = *msg++;
    s->out[i] = 0;
    s->out_len = i;
}

static void kshell_finish(KShellSession* s) {
    if (!s || !s->status_mode) return;
    // binary trailer the ksh-run client strips: 0x02 <exit> 0x02 newline. it
    // must be appended on EVERY path, including the early refusals, or the
    // client cannot tell a denial/unknown command from success.
    char tr[24]; int t = 0;
    tr[t++] = (char)0x02;
    char digits[12]; int nd = 0; int v = s->status;
    if (v == 0) digits[nd++] = '0';
    while (v > 0 && nd < 11) { digits[nd++] = (char)('0' + v % 10); v /= 10; }
    while (nd > 0) tr[t++] = digits[--nd];
    tr[t++] = (char)0x02;
    tr[t++] = '\n';
    for (int i = 0; i < t && s->out_len < KSHELL_OUT_MAX - 1; i++) s->out[s->out_len++] = tr[i];
    s->out[s->out_len] = 0;
}

static void kshell_run_body(int slot) {
    if (slot < 0 || slot >= KSHELL_SESSIONS) return;
    KShellSession* s = &g_kshell[slot];
    s->out_pos = 0;
    s->out_len = 0;
    s->out[0] = 0;
    s->status = 0;

    if (!kshell_shape_ok(s->cmd)) {
        kshell_out_puts(s,
            "refused: not executed. /dev/kshell runs ONE kurono command: no "
            "pipes, no redirection, no ; && ||, no $, and no path-qualified "
            "binaries. run shell pipelines in busybox sh and call this device "
            "for the kurono built-ins (ksys, kdrv, kinit, audio, ...).\n");
        s->status = 126;
        return;
    }

    int toklen = 0;
    const char* tok = kshell_first_token(s->cmd, &toklen);
    char name[40];
    if (toklen >= (int)sizeof(name)) toklen = (int)sizeof(name) - 1;
    for (int i = 0; i < toklen; i++) name[i] = tok[i];
    name[toklen] = 0;

    // unknown command: name the mistake, do not run anything.
    if (!KuronoShell::FindCommand(name)) {
        kshell_out_puts(s, "refused: ksh: command not found: ");
        kshell_out_puts(s, name);
        kshell_out_puts(s, "\n");
        s->status = 127;
        return;
    }

    // a privileged builtin asks the desktop operator first. the gate is called
    // with kls held (it reads the caller's record and grant under it) and
    // releases kls itself around the modal (admin.cpp KlsRelax).
    bool late = false;
    if (!AdminGate::AuthorizeShellCommand(s->cmd, &late)) {
        kshell_out_puts(s, late ? "refused: approval timed out, nobody answered the prompt: "
                                : "refused: administrator approval denied for: ");
        kshell_out_puts(s, s->cmd);
        kshell_out_puts(s, "\n");
        s->status = 126;
        return;
    }

    // drop kls_lock across the command - see constraint 2 above. every level,
    // and it stays released until Execute returns: the terminal workers run the
    // same commands with no kls at all, and the ones that reach the linux layer
    // take LayerLock themselves.
    int kls_depth = LinuxSyscall::KlsDropAll();
    KTools::SetAgentCaller(true);   // kdrv refuses the self-cutting actions for this caller
    KuronoShell::TakeExitStatus();   // a stale status from a console command is not ours
    int n = KuronoShell::Execute(s->cmd, s->out, KSHELL_OUT_MAX - 1);
    int st = KuronoShell::TakeExitStatus();
    KTools::SetAgentCaller(false);
    LinuxSyscall::KlsRestore(kls_depth);   // out_len / status below are read by read() under kls
    if (st > 0 && st < 256) s->status = st;   // kos / vm xrun report a real exit code
    if (n < 0) { s->status = 1; n = 0; }
    if (n > KSHELL_OUT_MAX - 1) n = KSHELL_OUT_MAX - 1;
    s->out[n] = 0;
    s->out_len = n;

}

static void kshell_run(int slot) {
    if (slot < 0 || slot >= KSHELL_SESSIONS) return;
    KShellSession* s = &g_kshell[slot];
    // pin the slot: the admin modal and the command both run with kls released,
    // and a close (kshell_free) or an open that recycles the oldest slot on
    // another cpu must not take cmd / out away under them. the caller holds kls
    // here and again when the body returns.
    s->busy = true;
    kshell_run_body(slot);
    kshell_finish(s);
    s->seq = ++g_kshell_seq;   // just answered and not read yet: not the next slot an open recycles
    s->busy = false;
    if (s->free_pending) { s->free_pending = false; kshell_free(slot); }
}

// /dev/sda, /dev/sda1, /dev/nvme0n1p1 and so on are raw block devices for ring 3. Prebuilt linux
// recovery tools need them. Without these nodes, ntfsfix reports ENOENT and calls a good volume
// corrupt. This maps the BlockDev registry and the installer's partition table into the kls, so the
// tools can reach the hardware. A partition fd is a window:

}  // split: exported below
namespace lsx {
BlkFd g_blkfd[BLKFD_MAX];

static int blkfd_alloc(int dev, uint64_t base, uint64_t len, uint32_t ssz) {
    for (int i = 0; i < BLKFD_MAX; i++) {
        if (!g_blkfd[i].used) {
            g_blkfd[i].used = true;
            g_blkfd[i].dev_idx = dev;
            g_blkfd[i].base = base;
            g_blkfd[i].len = len;
            g_blkfd[i].ssz = ssz ? ssz : 512u;
            g_blkfd[i].refs = 1;
            return i;
        }
    }
    return -1;
}

void blkfd_free(int slot) {
    // a fork child that inherited /dev/sda and closed it took the slot away from its parent
    if (slot >= 0 && slot < BLKFD_MAX && (!g_blkfd[slot].refs || __atomic_sub_fetch(&g_blkfd[slot].refs, 1u, __ATOMIC_SEQ_CST) == 0)) g_blkfd[slot].used = false;
}

// resolve a bare device name ("sda", "sda1", "nvme0n1p1") to a window. returns
// the slot, or -1. whole-disk names hit the BlockDev registry directly;
// partition names come from the installer scan, which already implements the
// udev "p" separator rule (nvme0n1p1 vs sda1).
int blkfd_open_name(const char* name) {
    if (!name || !name[0]) return -1;

    BlockDevice* whole = BlockDev::FindByName(name);
    if (whole) {
        int idx = -1;
        for (int i = 0; i < BlockDev::Count(); i++) {
            if (BlockDev::Get(i) == whole) { idx = i; break; }
        }
        if (idx < 0) return -1;
        return blkfd_alloc(idx, 0,
                           whole->capacity_lba * (uint64_t)whole->sector_size,
                           whole->sector_size);
    }

    for (int i = 0; i < Installer::GetPartitionCount(); i++) {
        InstallerPartitionInfo* p = Installer::GetPartition(i);
        if (!p || !p->present) continue;
        // local compare: ls_seq is defined further down this file
        bool same = true;
        int k = 0;
        for (;; k++) {
            if (p->name[k] != name[k]) { same = false; break; }
            if (!name[k]) break;
        }
        if (!same) continue;
        BlockDevice* bd = BlockDev::Get(p->disk_index);
        if (!bd) return -1;
        uint32_t ssz = bd->sector_size ? bd->sector_size : 512u;
        return blkfd_alloc(p->disk_index, p->start_lba * (uint64_t)ssz,
                           p->size_bytes, ssz);
    }
    return -1;
}

// the block fd behind fd, or null.
BlkFd* blkfd_of(LinuxProcess* p, int fd) {
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS || !p->fds[fd].open || p->fds[fd].type != LFD_BLOCKDEV) return nullptr;
    int slot = p->fds[fd].backend_fd;
    if (slot < 0 || slot >= BLKFD_MAX || !g_blkfd[slot].used) return nullptr;
    return &g_blkfd[slot];
}

// lseek with a 64-bit offset and result. the generic lseek is 32-bit end to end,
// so SEEK_END on a partition past 2 GB came back truncated and a disk library
// (LKL sizes its disk this way) saw a wrong, even negative, size.
bool blkfd_lseek64(LinuxProcess* p, int fd, int64_t off, uint32_t whence, int64_t* out) {
    BlkFd* b = blkfd_of(p, fd);
    if (!b) return false;
    LinuxFd* lfd = &p->fds[fd];
    int64_t base;
    if (whence == 0)      base = 0;
    else if (whence == 1) base = (int64_t)lfd->offset;
    else if (whence == 2) base = (int64_t)b->len;
    else { *out = -22; return true; }
    if ((off > 0 && base > (int64_t)0x7FFFFFFFFFFFFFFFll - off) || (off < 0 && base + off < 0)) { *out = -22; return true; }
    int64_t np = base + off;
    if ((uint64_t)np > b->len) { *out = -22; return true; }   // past the end: -EINVAL, as linux
    lfd->offset = (uint64_t)np;
    *out = np;
    return true;
}

// positional read/write of a block fd at a 64-bit offset: the fd offset is not
// touched (the pread emulation for other fds seeks, which is 32-bit and races a
// sibling thread's io on the same fd). clamped to the partition window.
int64_t blkfd_io_at(BlkFd* b, uint64_t buf, uint64_t cnt, uint64_t pos, bool wr) {
    if (!b) return -9;
    if (cnt > 0x7FFFF000ull) cnt = 0x7FFFF000ull;
    if (wr ? !UAccess::AccessOk(buf, cnt) : !UAccess::OutOk(buf, cnt)) return -14;
    if (pos >= b->len) return wr ? -28 : 0;   // -ENOSPC past the window, eof for reads
    uint64_t avail = b->len - pos;
    uint64_t want = cnt < avail ? cnt : avail;
    if (!want) return 0;
    // through a kernel bounce: BlockDev's aligned fast path hands the buffer to
    // the controller as is, and a ring-3 virtual address is not a dma address,
    // so an aligned read() of /dev/nvme0n1pN landed somewhere else and the
    // caller got stale bytes (ntfs3: "Primary boot signature is not NTFS").
    const uint64_t CH = 256u * 1024u;
    uint64_t bsz = want < CH ? want : CH;
    uint8_t* kb = (uint8_t*)KernelHeap::Alloc(bsz);
    if (!kb) return -12;
    uint64_t done = 0;
    int64_t err = 0;
    // the user side is copied like sys_read's: range-checked above, then a plain
    // copy under the mm scope so a demand-zero page (a fresh mmap, where a disk
    // library keeps its page cache) is faulted in. UAccess::CopyToUser refuses a
    // not-yet-present page, which turned every first read into -EFAULT.
    LinuxProcess* cp = LinuxSyscall::Current();
    Process* ct = cp ? cp->task : nullptr;
    uint64_t as = ct ? ct->address_space : 0ull;
    // the plain copies below need what sys_read / ext4_write_user check first:
    // every page of the user range mapped (and writable for a read), or a bad
    // pointer is a ring-0 fault with no recovery frame.
    if (!wr && !user_dst_writable(ct, cp, buf, want)) { KernelHeap::Free(kb); return -14; }
    // the big lock is let go between two pieces: one read of 100 mb of a disk held every other
    // program for 100 to 380 ms (laptop, ntfscat). the slot stays while we do.
    const uint32_t mypid = cp ? cp->pid : 0;
    __atomic_add_fetch(&b->refs, 1u, __ATOMIC_SEQ_CST);
    struct Unref { BlkFd* b; ~Unref() { blkfd_free((int)(b - g_blkfd)); } } unref{b};
    while (done < want) {
        if (done && cp) {
            kls_relax();
            if (LinuxSyscall::Current() != cp || cp->pid != mypid || !cp->task) { KernelHeap::Free(kb); return done ? (int64_t)done : -4; }
        }
        uint64_t n = want - done; if (n > bsz) n = bsz;
        if (wr) {
            if (!user_span_valid(ct, buf + done, n)) { err = -14; break; }
            { MmUserScope _um(as); if (!user_get(kb, (const void*)(uintptr_t)(buf + done), n)) { err = -14; break; } }
            // an LKL server writing its allowed, read-write mounted partition passes
            // the foreign / protect lists for exactly that window, for this one call
            uint64_t glo = 0, gend = 0;
            bool grant = klkl_write_grant(b, ct, &glo, &gend);
            uint32_t gc = SMP::CpuIndex(); if (gc >= SMP_MAX_CPUS) grant = false;
            if (grant) NVMe::SetTaskBypass((int)gc, ct, glo, gend);
            bool wok = BlockDev::WriteBytes(b->dev_idx, b->base + pos + done, (uint32_t)n, kb);
            if (grant) NVMe::SetTaskBypass((int)gc, nullptr, 0, 0);
            if (!wok) { err = -5; break; }
        } else {
            if (!BlockDev::ReadBytes(b->dev_idx, b->base + pos + done, (uint32_t)n, kb)) { err = -5; break; }
            if (done && !user_dst_writable(ct, cp, buf + done, n)) { err = -14; break; }   // another thread may have unmapped it meanwhile
            { MmUserScope _um(as); if (!user_put((void*)(uintptr_t)(buf + done), kb, n)) { err = -14; break; } }
        }
        done += n;
    }
    KernelHeap::Free(kb);
    if (done) return (int64_t)done;
    return err;
}

int64_t blkfd_pio(LinuxProcess* p, int fd, uint64_t buf, uint64_t cnt, uint64_t pos, bool wr) {
    return blkfd_io_at(blkfd_of(p, fd), buf, cnt, pos, wr);
}

// preadv/pwritev on a block fd: each iovec in turn at the running offset.
int64_t blkfd_piov(LinuxProcess* p, int fd, uint64_t iov, uint64_t niov, uint64_t pos, bool wr) {
    if (niov > 1024) return -22;
    int64_t total = 0;
    for (uint64_t i = 0; i < niov; i++) {
        uint64_t v[2];
        if (UAccess::CopyFromUser(v, iov + i * 16, sizeof(v)) != 0) return total ? total : -14;
        if (!v[1]) continue;
        int64_t r = blkfd_pio(p, fd, v[0], v[1], pos, wr);
        if (r < 0) return total ? total : r;
        total += r; pos += (uint64_t)r;
        if ((uint64_t)r < v[1]) break;   // short: the window end
    }
    return total;
}

// fsync/fdatasync of a block fd: flush the device's write cache.
int32_t blkfd_flush(LinuxProcess* p, int fd) {
    BlkFd* b = blkfd_of(p, fd);
    if (!b) return 0;
    return BlockDev::Flush(b->dev_idx) ? 0 : -5;
}
}  // namespace lsx
namespace {

// the futex wait-queue lock. it is the one kls structure also touched from interrupt
// context, so it has its own short lock. the only allowed nesting is futex lock then
// scheduler lock.
}  // split: exported below
namespace lsx {
Spinlock g_futex_lock;
}  // namespace lsx
namespace {

}
namespace lsx {
// serializes mmap across cores. threads share a page table but each has its own bump
// pointer and region list, so concurrent maps can choose the same address. this lock
// makes the choose, map and reserve atomic.
Spinlock g_mmap_lock;

// serializes the memfd table across cores. concurrent threads could claim the same
// slot or corrupt a refcount. it is a leaf lock used only in process context.
Spinlock g_shm_lock;

uint64_t align_down_u64(uint64_t value, uint64_t align) {
    return value & ~(align - 1);
}

uint64_t align_up_u64(uint64_t value, uint64_t align) {
    return (value + align - 1) & ~(align - 1);
}
}
namespace {

}  // split: exported below
namespace lsx {
int find_process_index_by_task(Process* task) {
    if (!task) return -1;

    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* proc = LinuxSyscall::GetProcess(i);
        if (proc && proc->task == task) return i;
    }
    return -1;
}
}  // namespace lsx
namespace {

static uint8_t kvfs_open_flags(uint32_t flags) {
    uint8_t kvfs_flags = 0;
    if ((flags & 3) == L_O_RDONLY) kvfs_flags = 1;
    else if ((flags & 3) == L_O_WRONLY) kvfs_flags = 2;
    else if ((flags & 3) == L_O_RDWR) kvfs_flags = 3;
    if (flags & L_O_APPEND) kvfs_flags |= 4;
    return kvfs_flags;
}

static uint8_t ext4_open_flags(uint32_t flags) {
    if ((flags & 3) == L_O_RDONLY) return 1;
    if ((flags & 3) == L_O_WRONLY) return 2;
    return 3;
}

// epoll / eventfd / timerfd backing tables
// firefox's main loop is glib's epoll loop: it eventfd-wakes a worker thread,
// arms timerfds for timeouts, and epoll_waits on wayland/pulse/dbus unix
// sockets. these tables give those fds real state so epoll_wait/poll return
// actual readiness instead of an empty set (the old dead loop).

// x86_64 epoll_event is packed: 4-byte events + 8-byte data = 12 bytes
struct LinuxEpollEvent {
    uint32_t events;
    uint64_t data;   // epoll_data_t (u64 / ptr / fd) opaque cookie
} __attribute__((packed));
static_assert(sizeof(LinuxEpollEvent) == 12, "epoll_event must be 12 bytes packed");

// epoll readiness bits we actually compute
static const uint32_t L_EPOLLIN  = 0x001;
static const uint32_t L_EPOLLOUT = 0x004;
static const uint32_t L_EPOLLERR = 0x008;
static const uint32_t L_EPOLLHUP = 0x010;
static const uint32_t L_EPOLLET  = 0x80000000u;
static const uint32_t L_EPOLLONESHOT = 0x40000000u;   // disarm after one report until EPOLL_CTL_MOD

}  // split: exported below
namespace lsx {
EventfdState g_eventfd[EVENTFD_MAX];

TimerfdState g_timerfd[TIMERFD_MAX];

// what one epoll_wait pass copies out of the table under the lock, so fd_readiness (which may take
// other locks, even kls) and the user-memory writes run with no epoll lock held.
struct EpSnap { int idx; int fd; uint32_t ofile; EpTarget t; uint32_t events; uint64_t data; uint32_t et_ready, et_seq; bool disarmed; uint32_t gen; };
EpollState g_epoll[EPOLL_MAX];

// open file ids. an epoll watch belongs to the open file, not to the fd number: dup, fork and
// SCM_RIGHTS keep it, the last close removes it. an entry without an id is the only one of its open
// file: whoever makes a second one gives the first an id before (ofile_share), so nothing has to
// look for aliases and an open or a close of an unwatched file does not come by here. ids carry a
// generation, a stale one matches nothing.
struct OfileRec {
    uint32_t refs, gen, next;
    uint16_t ep[3];      // the epoll slots that watch it or did
    uint8_t  nep;        // 4: more than fit, look at all
};
static constexpr uint32_t OF_CHUNK = 1024, OF_CHUNKS = 512;
static OfileRec* g_of_chunk[OF_CHUNKS];
static void epoll_changed(int slot);
static uint32_t  g_of_chunks = 0, g_of_head = 0, g_of_free = 0;   // head: index + 1
static Spinlock  g_ofile_lock;                                    // leaf

static OfileRec* of_rec(uint32_t id) {
    const uint32_t i = id & 0xFFFFFu;
    if (!id || i >= OF_CHUNK * OF_CHUNKS) return nullptr;
    OfileRec* c = __atomic_load_n(&g_of_chunk[i / OF_CHUNK], __ATOMIC_ACQUIRE);
    if (!c) return nullptr;
    OfileRec* r = &c[i % OF_CHUNK];
    return r->gen == (id >> 20) ? r : nullptr;
}
// room for n more ids. allocates, so before any lock
void ofile_reserve(uint32_t n) {
    while (__atomic_load_n(&g_of_free, __ATOMIC_RELAXED) < n) {
        OfileRec* c = (OfileRec*)KernelHeap::Alloc(sizeof(OfileRec) * OF_CHUNK);
        if (!c) return;
        memset(c, 0, sizeof(OfileRec) * OF_CHUNK);
        bool used = false;
        {
            SpinLockGuard g(g_ofile_lock);
            if (g_of_chunks < OF_CHUNKS && g_of_free < n) {
                const uint32_t base = g_of_chunks * OF_CHUNK;
                for (uint32_t i = 0; i < OF_CHUNK; i++) { c[i].gen = 1; c[i].next = i + 1 < OF_CHUNK ? base + i + 2 : g_of_head; }
                g_of_head = base + 1;
                g_of_free += OF_CHUNK;
                __atomic_store_n(&g_of_chunk[g_of_chunks++], c, __ATOMIC_RELEASE);
                used = true;
            }
        }
        if (!used) { KernelHeap::Free(c); return; }
    }
}
// one more reference to the open file of a table entry, for a second name of it or for the time of
// a call. under the lock of that table. 0: no id to be had
uint32_t ofile_share(LinuxFd* f) {
    if (f->ofile) {
        OfileRec* r = of_rec(f->ofile);
        if (r) __atomic_add_fetch(&r->refs, 1u, __ATOMIC_ACQ_REL);
        return f->ofile;
    }
    SpinLockGuard g(g_ofile_lock);
    if (!g_of_head) return 0;
    const uint32_t i = g_of_head - 1;
    OfileRec* r = &g_of_chunk[i / OF_CHUNK][i % OF_CHUNK];
    g_of_head = r->next;
    g_of_free--;
    r->refs = 2; r->nep = 0;
    f->ofile = r->gen << 20 | i;
    return f->ofile;
}
static void ofile_drop_watches(int e, uint32_t id) {
    if (!__atomic_load_n(&g_epoll[e].watch, __ATOMIC_ACQUIRE)) return;
    SpinLockGuard eg(g_epoll[e].lk);
    if (!g_epoll[e].watch) return;
    for (int w = 0; w < EPOLL_MAX_WATCH; w++) {
        EpollWatch& W = g_epoll[e].watch[w];
        if (W.used && W.ofile == id) { W.used = false; W.gen++; }
    }
}
// before the backend goes: a watch must not outlive it
void ofile_release(uint32_t id) {
    OfileRec* r = of_rec(id);
    if (!r || __atomic_sub_fetch(&r->refs, 1u, __ATOMIC_ACQ_REL)) return;
    // nobody has it any more, so nobody adds a watch now: epoll_ctl holds a reference
    if (r->nep > 3) { for (int e = 0; e < EPOLL_MAX; e++) ofile_drop_watches(e, id); }
    else for (int k = 0; k < r->nep; k++) ofile_drop_watches(r->ep[k], id);
    SpinLockGuard g(g_ofile_lock);
    r->gen = r->gen >= 0xFFFu ? 1 : r->gen + 1;
    r->next = g_of_head;
    g_of_head = (id & 0xFFFFFu) + 1;
    g_of_free++;
}
static void ofile_note_epoll(uint32_t id, int slot) {
    OfileRec* r = of_rec(id);
    if (!r) return;
    SpinLockGuard g(g_ofile_lock);
    for (int k = 0; k < r->nep && k < 3; k++) if (r->ep[k] == (uint16_t)slot) return;
    if (r->nep < 3) r->ep[r->nep] = (uint16_t)slot;
    if (r->nep < 4) r->nep++;
}
// signalfd with a new mask: all names of the open file have it, and its watches
static void ofile_set_offset(uint32_t id, uint64_t v) {
    if (!id) return;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (!q || !q->fds || q->fds == g_dead_fds) continue;
        SpinLockGuard fg(fdt_hdr(q->fds)->lock);
        for (int f = 0; f < LINUX_MAX_FDS; f++)
            if (q->fds[f].open && q->fds[f].ofile == id) q->fds[f].offset = v;
    }
    for (int e = 0; e < EPOLL_MAX; e++) {
        if (!__atomic_load_n(&g_epoll[e].watch, __ATOMIC_ACQUIRE)) continue;
        {
            SpinLockGuard eg(g_epoll[e].lk);
            for (int w = 0; g_epoll[e].used && w < EPOLL_MAX_WATCH; w++) {
                EpollWatch& W = g_epoll[e].watch[w];
                if (W.used && W.ofile == id) { W.t.offset = v; W.gen++; }
            }
        }
        epoll_changed(e);
    }
}
static EpTarget ep_target_of(const LinuxFd& f) {
    return { (int8_t)f.type, f.backend_fd, f.seals, f.bgen, f.offset };
}
static LinuxFd ep_target_fd(const EpTarget& t) {
    LinuxFd f;
    memset(&f, 0, sizeof(f));
    f.type = (LinuxFdType)t.ty; f.backend_fd = t.backend_fd; f.seals = t.seals; f.bgen = t.bgen; f.offset = t.offset;
    f.open = true;
    return f;
}
}  // namespace lsx
namespace {

static int eventfd_alloc() {
    for (int i = 0; i < (int)Limits::Cap(Limits::EVENTFD); i++)
        if (!g_eventfd[i].used) {
            Limits::Used(Limits::EVENTFD, (uint32_t)i + 1);
            g_eventfd[i].used = true;
            g_eventfd[i].semaphore = false;
            g_eventfd[i].counter = 0;
            g_eventfd[i].ctx_refs = 0;
            g_eventfd[i].fd_refs = 1;
            return i;
        }
    Limits::Full(Limits::EVENTFD);
    return -1;
}

static int timerfd_alloc() {
    for (int i = 0; i < (int)Limits::Cap(Limits::TIMERFD); i++)
        if (!g_timerfd[i].used) {
            Limits::Used(Limits::TIMERFD, (uint32_t)i + 1);
            g_timerfd[i].used = true;
            g_timerfd[i].armed = false;
            g_timerfd[i].expiry_ms = 0;
            g_timerfd[i].interval_ms = 0;
            g_timerfd[i].expirations = 0;
            g_timerfd[i].fd_refs = 1;
            return i;
        }
    Limits::Full(Limits::TIMERFD);
    return -1;
}

static int epoll_alloc() {
    for (int i = 0; i < (int)Limits::Cap(Limits::EPOLL); i++)
        if (!g_epoll[i].used) {
            if (!g_epoll[i].watch) {
                EpollWatch* nw = (EpollWatch*)KernelHeap::Alloc(sizeof(EpollWatch) * EPOLL_MAX_WATCH);
                if (!nw) return -1;
                memset(nw, 0, sizeof(EpollWatch) * EPOLL_MAX_WATCH);
                EpollWatch* none = nullptr;
                if (!__atomic_compare_exchange_n(&g_epoll[i].watch, &none, nw, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) KernelHeap::Free(nw);
            }
            Limits::Used(Limits::EPOLL, (uint32_t)i + 1);
            SpinLockGuard eg(g_epoll[i].lk);
            if (g_epoll[i].used) continue;
            g_epoll[i].used = true;
            g_epoll[i].sgen++;
            g_epoll[i].fd_refs = 1;
            for (int w = 0; w < EPOLL_MAX_WATCH; w++) g_epoll[i].watch[w].used = false;
            return i;
        }
    Limits::Full(Limits::EPOLL);
    return -1;
}

// roll a timerfd forward: count how many intervals have elapsed since the
// stored expiry and re-arm if periodic. call before reading readiness.
static void timerfd_tick(int slot) {
    if (slot < 0 || slot >= TIMERFD_MAX) return;
    TimerfdState* t = &g_timerfd[slot];
    if (!t->used || !t->armed) return;
    uint64_t now = (uint64_t)Timer::GetRealMs();
    if (now < t->expiry_ms) return;
    if (t->interval_ms == 0) {
        // one-shot: a single expiration, then disarm
        t->expirations += 1;
        t->armed = false;
        return;
    }
    // periodic: account every interval boundary we've crossed
    uint64_t elapsed = now - t->expiry_ms;
    uint64_t n = elapsed / t->interval_ms + 1;
    t->expirations += n;
    t->expiry_ms += n * t->interval_ms;
}

// computes the ready event mask for one fd, shared by poll and epoll. it must be
// correct with or without the big lock: each branch reads a self-locking object, an
// atomic word or a constant.
static bool parse_sin(const uint8_t* sa, uint32_t* ip_host, uint16_t* port_host) {
    if (!sa) return false;
    uint16_t fam = (uint16_t)(sa[0] | (sa[1] << 8));
    if (fam != 2) return false;
    if (port_host) *port_host = (uint16_t)((sa[2] << 8) | sa[3]);           // big-endian on the wire
    if (ip_host)   *ip_host   = ((uint32_t)sa[4] << 24) | ((uint32_t)sa[5] << 16) |
                                ((uint32_t)sa[6] << 8)  |  (uint32_t)sa[7];
    return true;
}
static void write_sin(uint8_t* sa, uint32_t ip_host, uint16_t port_host) {
    if (!sa) return;
    sa[0] = 2; sa[1] = 0;                                // AF_INET
    sa[2] = (uint8_t)(port_host >> 8); sa[3] = (uint8_t)port_host;
    sa[4] = (uint8_t)(ip_host >> 24);  sa[5] = (uint8_t)(ip_host >> 16);
    sa[6] = (uint8_t)(ip_host >> 8);   sa[7] = (uint8_t)ip_host;
    for (int z = 8; z < 16; z++) sa[z] = 0;
}

// an AF_INET6 socket's sockaddr in the bridge's 32 bit form and back (net/ipv6.h). the
// AF_INET paths do not come through here
static int inet6_in(int sd, const void* ua, uint64_t alen, bool connecting, LinuxSockaddrIn* out) {
    uint8_t b[24];
    if (alen < sizeof(b)) return -22;
    if (UAccess::CopyFromUser(b, (uint64_t)(uintptr_t)ua, sizeof(b)) != 0) return -14;
    if ((b[0] | (b[1] << 8)) != 10) return -97;
    IPv6::Addr a;
    memcpy(a.b, b + 8, 16);
    if (LinuxNetBridge::IsV6Only(sd) && IPv6Core::IsV4Mapped(a)) return -101;
    uint32_t ip = 0;
    int r = IPv6::FromAddr(a, connecting, &ip);
    if (r) return connecting ? r : -99;
    memset(out, 0, sizeof(*out));
    out->sin_family = 2;
    out->sin_port = (uint16_t)(b[2] | (b[3] << 8));
    out->sin_addr = __builtin_bswap32(ip);
    return 0;
}
// writes the socket's kind of sockaddr into sa (28 bytes), returns its length
static uint32_t inet_sa_out(int sd, uint32_t ip_host, uint16_t port_host, uint8_t* sa) {
    if (!LinuxNetBridge::IsV6(sd)) { write_sin(sa, ip_host, port_host); return 16; }
    memset(sa, 0, 28);
    sa[0] = 10;
    sa[2] = (uint8_t)(port_host >> 8); sa[3] = (uint8_t)port_host;
    IPv6::Addr a;
    IPv6::ToAddr(ip_host, &a);
    memcpy(sa + 8, a.b, 16);
    return 28;
}
// getsockname and getpeername of an AF_INET6 socket: up to the caller's length
static int64_t inet6_name_out(int sd, uint32_t ip_host, uint16_t port_host, void* sa, void* alen) {
    uint8_t b[28];
    uint32_t full = inet_sa_out(sd, ip_host, port_host, b), room = 0;
    if (!alen || UAccess::CopyFromUser(&room, (uint64_t)(uintptr_t)alen, sizeof(room)) != 0) return -14;
    if (room > full) room = full;
    if ((room && UAccess::CopyToUser((uint64_t)(uintptr_t)sa, b, room) != 0) ||
        UAccess::CopyToUser((uint64_t)(uintptr_t)alen, &full, sizeof(full)) != 0) return -14;
    return 0;
}

static int epoll_ready_scan(int slot, LinuxProcess* p, int depth, int* stack, int sp);
static uint32_t fd_event_seq_of(int ty, int bfd, int depth = 0);
static uint32_t fd_readiness_lfd(LinuxProcess* p, const LinuxFd* lfd, uint32_t interest, int depth, int* stack, int sp) {
    uint32_t ready = 0;
    // a pidfd turns readable (EPOLLIN) when its process has exited or is already gone: bun waits
    // for exactly that edge to notice a finished child.
    if (lfd->type == LFD_DEVNULL && lfd->seals == 0x50494446u && !g_cc_nopidfd) {
        bool alive = false;
        for (int qi = 0; qi < LINUX_MAX_PROCS; qi++) {
            LinuxProcess* qp = LinuxSyscall::GetProcess(qi);
            if (qp && qp->pid == (uint32_t)lfd->offset) { alive = !qp->exited; break; }
        }
        return alive ? 0 : (interest & L_EPOLLIN);
    }
    switch (lfd->type) {
        case LFD_EPOLL: {
            int s = lfd->backend_fd;
            if (interest & L_EPOLLIN) {
                bool seen = false;
                for (int i = 0; i < sp; i++) if (stack[i] == s) seen = true;
                if (!seen && depth < 4 && sp < 16) {
                    stack[sp] = s;
                    if (epoll_ready_scan(s, p, depth + 1, stack, sp + 1)) ready |= L_EPOLLIN;
                }
            }
            break;
        }
        case LFD_INOTIFY:
            if (lsx::ino_pending(lfd->backend_fd)) ready |= L_EPOLLIN;
            break;
        case LFD_NETLINK:
            if (lsnet::Pending(lfd)) ready |= L_EPOLLIN;
            ready |= L_EPOLLOUT;
            break;
        case LFD_SOCKET:
            { // debug probe: samples socket polls of child processes
              // we see which fd the spinning child waits on + its pending bytes.
              static uint64_t _dbg = 0;
              if (false && p->pid >= 100 && ((++_dbg & 8191) == 0)) {  // gated off
                  SerialLogger::Log("[sockchk] pid="); SerialLogger::LogDec((int)p->pid);
                  SerialLogger::Log(" fd="); SerialLogger::LogDec(lfd->backend_fd);
                  SerialLogger::Log(" sd="); SerialLogger::LogDec(lfd->backend_fd);
                  SerialLogger::Log(" pend="); SerialLogger::LogDec(UnixSocket::PendingBytes(lfd->backend_fd));
                  SerialLogger::Log(" conn="); SerialLogger::LogDec(UnixSocket::HasPendingConnection(lfd->backend_fd) ? 1 : 0);
                  SerialLogger::Log("\r\n");
              }
            }
            // socket readability: bytes on the ring, or a pending connection for a listening fd.
            // a closed peer gives hang-up, and a full peer ring gives writable only when there is room.
            { uint32_t ur = UnixSocket::Readiness(lfd->backend_fd);
              if (ur & UnixSocket::UN_READY_IN)  ready |= L_EPOLLIN;
              if (ur & UnixSocket::UN_READY_OUT) ready |= L_EPOLLOUT;
              if (ur & UnixSocket::UN_READY_HUP) ready |= L_EPOLLHUP; }
            break;
        case LFD_PIPE:
            // pipes are socketpair-backed: same readiness
            { uint32_t ur = UnixSocket::Readiness(lfd->backend_fd);
              if (ur & UnixSocket::UN_READY_IN)  ready |= L_EPOLLIN;
              if (ur & UnixSocket::UN_READY_OUT) ready |= L_EPOLLOUT;
              if (ur & UnixSocket::UN_READY_HUP) ready |= L_EPOLLHUP; }  // writer gone
            break;
        case LFD_INET:
            { // (the settle below is a single-word CONNECTING->CONNECTED store, idempotent, safe unlocked)
            // af_inet tcp/udp: the bridge's lock-free readiness (LNET_POLL*
            // values match L_EPOLL*). this is what wakes firefox's non-blocking
            // connect (POLLOUT on established, ERR|HUP on refused).
            ready |= LinuxNetBridge::Readiness(lfd->backend_fd);
            }
            break;
        case LFD_EVENTFD: {
            int s = lfd->backend_fd;
            if (s >= 0 && s < EVENTFD_MAX && g_eventfd[s].counter > 0) ready |= L_EPOLLIN;
            ready |= L_EPOLLOUT;   // writable unless counter saturated
            break;
        }
        case LFD_TIMERFD: {
            KlsRescue kls_rescue; kls_rescue.takeIf(elided_here());   // timerfd_tick advances the timer
            int s = lfd->backend_fd;
            timerfd_tick(s);
            if (s >= 0 && s < TIMERFD_MAX && g_timerfd[s].expirations > 0) ready |= L_EPOLLIN;
            break;
        }
        case LFD_SIGNALFD:
            // a signalfd is readable when a signal in its watch mask (stored in lfd->offset) is pending on
            // the polling thread. This is what wakes a glib or libevent loop on its signalfd. sig_post
            // stores sig_pending from any cpu, and this scan can run without kls, so the load is atomic.
            if (__atomic_load_n(&p->sig_pending, __ATOMIC_ACQUIRE) & lfd->offset) ready |= L_EPOLLIN;
            break;
        case LFD_CONSOLE:
            // stdin readable when injection buffer has data; stdout/stderr
            // are always writable. caller passes interest to disambiguate.
            if (LinuxSyscall::StdinReadable()) ready |= L_EPOLLIN;
            ready |= L_EPOLLOUT;
            if (Kpty::Active() && Kpty::Hungup()) ready |= L_EPOLLHUP;
            break;
        case LFD_PTY_SLAVE: {
            int pt = lfd->backend_fd;
            if (Kpty::SlaveReadable(pt)) ready |= L_EPOLLIN;
            if (Kpty::SlaveWritable(pt)) ready |= L_EPOLLOUT;
            if (Kpty::Hungup(pt)) ready |= L_EPOLLHUP;
            break;
        }
        case LFD_PTY_MASTER: {
            int pt = lfd->backend_fd;
            if (Kpty::MasterReadable(pt)) ready |= L_EPOLLIN;
            if (Kpty::MasterRoom(pt) > 0) ready |= L_EPOLLOUT;
            if (Kpty::Hungup(pt) || Kpty::MasterSlaveGone(pt)) ready |= L_EPOLLHUP;
            break;
        }
        case LFD_KVFS:
        case LFD_EXT4:
        case LFD_PROC:
        case LFD_DEVURANDOM:
        // kshell output is captured synchronously by the write(), so it is
        // ready the instant a caller could poll for it, and a read past the end
        // returns 0 like a regular file rather than blocking.
        case LFD_DEVKSHELL:
        case LFD_BLOCKDEV:
            // regular files + /dev/urandom are ALWAYS ready for read and write.
            // urandom especially MUST report readable: nss softoken opens it
            // O_NONBLOCK and poll()s for readability before seeding its rng - the
            // default case below (writable-only) made that poll hang forever right
            // at nss init (~27s), which looked like a boot stall.
            ready |= L_EPOLLIN | L_EPOLLOUT;
            break;
        case LFD_V4L:
            ready |= VideoDev::Readiness(lfd);
            break;
        case LFD_KCAST:
            ready |= KCast::Readiness(lfd);
            break;
        case LFD_DRM:
            ready |= DriDev::Readiness(lfd);
            break;
        case LFD_DMABUF:
        case LFD_SYNCFILE:      // the fence behind it
            ready |= DriDev::Readiness(lfd);
            break;
        case LFD_DEVNULL:
            // as on linux, a read answers end of file at once. busybox's `read` polls first, and without
            // this, `read x < /dev/null` waits forever.
            if (lfd->seals != 0x4B4D5347u) ready |= L_EPOLLIN;   // not /dev/kmsg
            ready |= L_EPOLLOUT;
            break;
        case LFD_DEVKEXEC: {
            // readable (end of file) once the bridged built-in has finished. it was
            // never readable, and the terminal's command stubs wait with `read`: every
            // command that runs through one hung the terminal.
            int bp = p->sid ? Kpty::FindBySession((int)p->sid) : -1;
            if (bp < 0 || !KernelProcesses::BridgeBusy(bp)) ready |= L_EPOLLIN;
            ready |= L_EPOLLOUT;
            break;
        }
        default:
            // stubs: writable, never readable
            ready |= L_EPOLLOUT;
            break;
    }
    // Debug probe. For firefox pids it samples the fds they want readable but that are not ready,
    // tagged with the fd type (4=pipe 7=socket 13=eventfd 14=timerfd). It shows whether an io
    // thread is stuck on an eventfd or pipe that should have been signaled, which is a kernel
    // readiness bug, or on a content socket that has no data yet, which is normal.
    {
        static uint64_t _rdy = 0;
        if (false && p->pid >= 100 && p->pid < 140 && (interest & L_EPOLLIN) &&
            (ready & L_EPOLLIN) == 0 && ((++_rdy & 2047) == 0)) {  // gated off
            SerialLogger::Log("[rdy] pid="); SerialLogger::LogDec(p->pid);
            SerialLogger::Log(" fd="); SerialLogger::LogDec(lfd->backend_fd);
            SerialLogger::Log(" type="); SerialLogger::LogDec((int)lfd->type);
            SerialLogger::Log(" sd="); SerialLogger::LogDec(lfd->backend_fd);
            SerialLogger::Log(" NOTREADY\r\n");
        }
    }
    // EPOLLHUP/EPOLLERR are always reported regardless of interest; otherwise
    // mask to what the caller asked for
    return ready & (interest | L_EPOLLERR | L_EPOLLHUP);
}

// one watch after the other, copied out under the lock: a list of all of them on the stack at
// every level of nested epolls was too much for a kernel stack
static bool ep_watch_at(int slot, int* w, EpollWatch* out) {
    if (slot < 0 || slot >= EPOLL_MAX || !__atomic_load_n(&g_epoll[slot].watch, __ATOMIC_ACQUIRE)) return false;
    SpinLockGuard eg(g_epoll[slot].lk);
    if (!g_epoll[slot].used || !g_epoll[slot].watch) return false;
    for (; *w < EPOLL_MAX_WATCH; ++*w) {
        const EpollWatch& W = g_epoll[slot].watch[*w];
        if (W.used && !W.disarmed) { *out = W; ++*w; return true; }
    }
    return false;
}
// would `from` watched by `to` be a circle, or nested so deep or wide that a scan takes for ever?
// linux says ELOOP
static bool ep_loops(int from, int to, int depth, int* left) {
    if (from == to || depth > 3) return true;
    EpollWatch W;
    for (int w = 0; ep_watch_at(from, &w, &W);) {
        if (--*left <= 0) return true;
        if (W.t.ty == LFD_EPOLL && ep_loops(W.t.backend_fd, to, depth + 1, left)) return true;
    }
    return false;
}
static int epoll_ready_scan(int slot, LinuxProcess* p, int depth, int* stack, int sp) {
    EpollWatch W;
    for (int w = 0; ep_watch_at(slot, &w, &W);) {
        const LinuxFd tmp = lsx::ep_target_fd(W.t);
        uint32_t r = fd_readiness_lfd(p, &tmp, W.events | L_EPOLLERR | L_EPOLLHUP, depth, stack, sp);
        if (!r) continue;
        if ((W.events & L_EPOLLET) && !(r & ~W.et_ready) &&
            fd_event_seq_of(W.t.ty, W.t.backend_fd, depth) == W.et_seq) continue;
        return 1;
    }
    return 0;
}

static uint32_t fd_readiness(LinuxProcess* p, int fd, uint32_t interest) {
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS || !p->fds[fd].open) {
        // closed/invalid fd: report error so the loop drops it
        return L_EPOLLERR | (interest & (L_EPOLLERR | L_EPOLLHUP));
    }
    int stack[16];
    return fd_readiness_lfd(p, &p->fds[fd], interest, 0, stack, 0);
}

static uint32_t fd_readiness_target(LinuxProcess* p, const EpTarget& t, uint32_t interest) {
    const LinuxFd tmp = lsx::ep_target_fd(t);
    int stack[16];
    return fd_readiness_lfd(p, &tmp, interest, 0, stack, 0);
}

// fwd decl: defined further down. poll's cooperative block uses it to hand the
// cpu to a sibling user thread.
}  // split: exported below
namespace lsx {
bool switch_to_ready_user(InterruptFrame* frame);
}  // namespace lsx
namespace {
static int g_switch_mode = -1;   // -1 = strict under sched=2 only; see switch_to_ready_user
// user-visible pids/tids are linuxprocess pids (what fork, kill and wait use),
// not scheduler pids.
}  // split: exported below
namespace lsx {
uint32_t lpid_of_task(Process* t) {
    LinuxProcess* lp = LinuxSyscall::GetProcess(t ? find_process_index_by_task(t) : -1);
    return lp ? lp->pid : (t ? t->pid : 0);
}
}  // namespace lsx
namespace {
static uint32_t task_pid_of_lpid(uint32_t lpid) {
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* lp = LinuxSyscall::GetProcess(i);
        if (lp && lp->pid == lpid && lp->task) return lp->task->pid;
    }
    return lpid;
}

}  // split: exported below
namespace lsx {
void futex_sweep_timeouts();   // release timed-out futex waiters
}  // namespace lsx
namespace {
}  // split: exported below
namespace lsx {
bool wake_blocked_to_ready(Process* t);   // atomic Blocked->Ready
}  // namespace lsx
namespace {
static uint64_t g_poll_parked  = 0;   // poll-family parks on an ap, printed in ffcount
// parked-poll syscall RE-ENTRIES (the do_poll_wait restart frame re-running the
// whole syscall on a timer wake). a restart never returns to user space, so
// this is the only place the cost is visible. measurement only, no behaviour.
uint64_t g_poll_restarts = 0;
uint64_t g_poll_restart_tsc = 0;   // tsc ticks spent in parked-poll syscall re-entries
}
namespace lsx {
uint64_t g_sleep_parked = 0;   // nanosleep parks on an ap, printed in ffcount
}
namespace {
static bool     g_yprot_trap   = false;  // write-protect trap on the yield page (dormant, debugging only)
// the uart costs about 23.6 microseconds per byte, so firefox debug probes cost
// seconds per boot. gate them behind kurono.fftrace=1; the phase markers stay on.

// proactive readiness wakes for parked pollers. a producer calls poll_wake_key to
// mark a waiter ready at once instead of waiting for the periodic repoll, using a key
// of type and backend id.
static uint32_t fd_event_seq_of(int ty, int bfd, int depth) {
    switch ((LinuxFdType)ty) {
        case LFD_EVENTFD: {
            int s = bfd;
            return (s >= 0 && s < EVENTFD_MAX) ? g_eventfd[s].seq : 0;
        }
        case LFD_SOCKET:
        case LFD_PIPE:    return UnixSocket::EventSeq(bfd);
        case LFD_INOTIFY: return lsx::ino_seq(bfd);
        case LFD_INET:    return LinuxNetBridge::EventSeq(bfd);
        case LFD_EPOLL: {   // its own changes and what happens on the files it watches
            if (bfd < 0 || bfd >= EPOLL_MAX) return 0;
            uint32_t q = __atomic_load_n(&g_epoll[bfd].seq, __ATOMIC_ACQUIRE);
            EpollWatch W;
            if (depth < 4) for (int w = 0; ep_watch_at(bfd, &w, &W);) q += fd_event_seq_of(W.t.ty, W.t.backend_fd, depth + 1);
            return q;
        }
        default:          return 0;
    }
}
static Spinlock g_pollreg_lock;
struct PollReg {
    Process* task;
    uint16_t nkeys;
    bool     wildcard;        // fd-set too big to enumerate: wake on ANY readiness
    bool     pending;         // producer fired in the pre-park window; parker must re-scan
    bool     covered;         // sched=2: every fd in the set has a producer wake (see poll_fd_covered)
    uint32_t keys[16];
};
static constexpr int POLL_REG_MAX = 768;
static PollReg  g_pollreg[POLL_REG_MAX];
static int      g_pollreg_hi = 0;   // highest slot ever used + 1
static uint64_t g_poll_wakes = 0;   // forensics: proactive poll wakeups delivered

// poll measurement (kurono.klspoll=1): count, per fd type, the fds of each observed set
// that a narrow gate would have sent back under kls. the probe is behind one cached
// bool and only the gate scans, so the elided body pays nothing.
static uint32_t g_poll_keep_type[24];   // indexed by LinuxFdType (0..23)
static uint32_t g_poll_keep_sets = 0;   // polls that would have kept kls
static bool poll_probe_on() {
    static int on = -1;
    if (on < 0) on = ls_boot_flag("kurono.klspoll=1") ? 1 : 0;
    return on != 0;
}
// the fd types the OLD gate accepted. also the exact revert behaviour
// (kurono.kls.poll=global) and the probe's baseline.
static bool poll_fd_type_old_gate(int ty) {
    switch (ty) {
        case LFD_SOCKET: case LFD_PIPE: case LFD_EVENTFD: case LFD_INET: case LFD_NETLINK:
        case LFD_KVFS: case LFD_EXT4: case LFD_PROC: case LFD_DEVNULL:
        case LFD_DEVURANDOM: case LFD_DEVKSHELL: case LFD_BLOCKDEV:
        case -1:                        // closed: the scan reports POLLERR
            return true;
        default:
            return false;
    }
}

}
namespace lsx {
uint32_t poll_obj_key(uint8_t type, int id) {
    return ((uint32_t)type << 24) | ((uint32_t)id & 0x00FFFFFFu);
}
}
namespace {
// map a firefox fd to the backend object a producer would signal, or 0.
static uint32_t poll_type_key(int ty, int bfd) {
    switch (ty) {
        case LFD_EVENTFD: return poll_obj_key(1, bfd);
        case LFD_INOTIFY: return poll_obj_key(INO_POLL_TYPE, bfd);
        case LFD_SOCKET:
        case LFD_PIPE:    return poll_obj_key(2, bfd);
        case LFD_TIMERFD: return poll_obj_key(3, bfd);
        // inet sockets need a case here. Without it, a poller waiting on tcp rx only learns about
        // incoming data from the 2 to 16 tick timer backstop, which adds about 10 ms or more to
        // every round trip once bytes flow. The nic rx path wakes this key, see poll_wake_inet.
        case LFD_INET: {
            // a loopback stream is woken by the unix layer under its own sd
            int un = LinuxNetBridge::UnixBacking(bfd);
            return un >= 0 ? poll_obj_key(2, un) : poll_obj_key(4, bfd);
        }
        case LFD_PTY_SLAVE:  return poll_obj_key(5, bfd);   // kpty: slave readable
        case LFD_PTY_MASTER: return poll_obj_key(6, bfd);   // kpty: master readable
        case LFD_V4L:     return poll_obj_key(11, 0x100 + bfd);
        case LFD_KCAST:   return poll_obj_key(12, bfd);
        case LFD_SYNCFILE: return poll_obj_key(10, (int)KldDri::FdPollKey(true, (uint32_t)bfd));
        case LFD_DMABUF:  return poll_obj_key(10, (int)KldDri::FdPollKey(false, (uint32_t)bfd));
        case LFD_DRM:     return poll_obj_key(10, bfd);   // drm events: the container's EVENT op wakes it
        default:          return 0;   // regular files / stubs stay on the timer
    }
}
static uint32_t poll_fd_key(LinuxProcess* p, int fd) {
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS || !p->fds[fd].open) return 0;
    return poll_type_key(p->fds[fd].type, p->fds[fd].backend_fd);
}
// the wait-storm fix. if every fd of a parked poller announces readiness through a
// producer wake, its timer backstop can be long, because the short repoll re-ran
// thousands of syscalls. timerfds are now covered too; kurono.polltd=0 reverts.
static bool g_timerfd_pollwake = true;
// an inet POLLOUT now has producer wakes for all three ways it becomes ready:
// connect completion (conn_done), a failed handshake (conn_err) and tx
// scoreboard space after an ACK (tx_space) - all in WakeRxPollers. so an inet
// set is covered even when it waits for POLLOUT, and parks on the long
// backstop. kurono.pollinet=0 restores the old uncovered behaviour.
static bool g_inet_pollout_cover = true;
// a pty counts as a covered type for poll. The last uncovered case, a slave waiting for room
// in its output ring, is woken by the drain. kurono.pollpty=0 leaves ptys out of poll coverage.
static bool g_pty_pollcover = true;
static bool poll_type_covered(int ty, uint32_t events) {
    switch (ty) {
        case LFD_EVENTFD:
        case LFD_INOTIFY:
        case LFD_SOCKET:
        case LFD_PIPE:    return true;
        case LFD_TIMERFD: return g_timerfd_pollwake;   // expiry wakes the poller (TimerfdTick)
        case LFD_INET:    return g_inet_pollout_cover ||
                                 (events != 0 && !(events & 0x4u));   // POLLOUT/EPOLLOUT
        case LFD_PTY_SLAVE:
        case LFD_PTY_MASTER: return g_pty_pollcover ||
                                 (events != 0 && !(events & 0x4u));   // the drain wakes POLLOUT too
        case LFD_KCAST:   return true;
        default:          return false;
    }
}
// what a wait has to be woken for
struct PollKeys { uint32_t k[16]; int n = 0; bool wild = false, covered = true; };
static void poll_keys_put(PollKeys& s, uint32_t key) {
    if (!key || s.wild) return;
    for (int j = 0; j < s.n; j++) if (s.k[j] == key) return;
    if (s.n >= 16) { s.wild = true; return; }
    s.k[s.n++] = key;
}
// an epoll is ready when one of the files it watches is: their keys, and its own for a watch that is
// added or changed while somebody waits
static void poll_keys_add(PollKeys& s, int ty, int bfd, uint32_t events, int depth = 0) {
    if (ty != LFD_EPOLL) {
        if (!poll_type_covered(ty, events)) s.covered = false;
        poll_keys_put(s, poll_type_key(ty, bfd));
        return;
    }
    if (bfd < 0 || bfd >= EPOLL_MAX || depth > 4) { s.covered = false; return; }
    poll_keys_put(s, poll_obj_key(13, bfd));
    __atomic_store_n(&g_epoll[bfd].parked, (uint8_t)1, __ATOMIC_SEQ_CST);
    EpollWatch W;
    for (int w = 0; ep_watch_at(bfd, &w, &W);) poll_keys_add(s, W.t.ty, W.t.backend_fd, W.events, depth + 1);
}
static bool g_poll_longwait = true;   // kurono.schedpoll=0 keeps the short backstop
// the task whose poll registration this cpu made for the wait it is parking now. A
// registration left over from an earlier wait must not lengthen a later, unrelated one.
static Process* g_reg_fresh[SMP_MAX_CPUS];

// register the current poll waiter's fd-set so a producer can wake it. only the
// wakeable backend types are recorded; if none are, no registration (that poll
// legitimately relies on the timer).
}  // split: exported below
namespace lsx {
void poll_unregister(Process* task) {
    if (!task) return;
    SpinLockGuard g(g_pollreg_lock);
    for (int i = 0; i < g_pollreg_hi; i++)
        if (g_pollreg[i].task == task) { g_pollreg[i].task = nullptr; return; }
}
}  // namespace lsx
namespace {
static void poll_reg_commit(Process* task, const PollKeys& ks);
static void poll_register(Process* task, LinuxProcess* p, const void* fdsp, uint64_t nfds) {
    if (!task || !p || !fdsp) return;
    struct LinuxPollfd { int fd; int16_t events; int16_t revents; } __attribute__((packed));
    const LinuxPollfd* fds = (const LinuxPollfd*)fdsp;
    // compute the key set before taking the lock: fds is user memory and a lazy page there
    // would #PF inside a cli spinlock section, even though the readiness scan just touched it.
    PollKeys ks;
    for (uint64_t i = 0; i < nfds; i++) {
        const int fd = fds[i].fd;
        if (fd < 0) continue;
        if (fd >= LINUX_MAX_FDS || !p->fds[fd].open) { ks.covered = false; continue; }
        poll_keys_add(ks, p->fds[fd].type, p->fds[fd].backend_fd, (uint32_t)(uint16_t)fds[i].events);
    }
    poll_reg_commit(task, ks);
}
static void poll_reg_commit(Process* task, const PollKeys& ks) {
    // nothing wakeable and not wildcard -> plain timer poll; drop any prior reg.
    if (ks.n == 0 && !ks.wild) { poll_unregister(task); return; }
    SpinLockGuard g(g_pollreg_lock);
    // find our existing slot or a free one (one reg per task).
    int slot = -1, free_slot = -1;
    const int pcap = (int)Limits::Cap(Limits::POLLREG);
    for (int i = 0; i < pcap && (i < g_pollreg_hi || free_slot < 0); i++) {
        if (g_pollreg[i].task == task) { slot = i; break; }
        if (!g_pollreg[i].task && free_slot < 0) free_slot = i;
    }
    if (slot < 0) slot = free_slot;
    if (slot < 0) { Limits::Full(Limits::POLLREG); return; }   // fall back to the timer
    if (slot >= g_pollreg_hi) g_pollreg_hi = slot + 1;
    Limits::Used(Limits::POLLREG, (uint32_t)slot + 1);
    PollReg* r = &g_pollreg[slot];
    r->task = task; r->wildcard = ks.wild; r->pending = false;
    r->covered = ks.covered;
    { uint32_t c = SMP::CpuIndex(); if (c < SMP_MAX_CPUS) g_reg_fresh[c] = task; }
    r->nkeys = (uint16_t)ks.n;
    for (int j = 0; j < ks.n; j++) r->keys[j] = ks.k[j];
}
// a registration with no fd keys: only poll_wake_task (by task) wakes it. a
// parked rt_sigtimedwait uses it; poll_register_fdlist drops a set with no keys.
}  // namespace
namespace lsx {
void poll_register_task_only(Process* task) {
    if (!task) return;
    SpinLockGuard g(g_pollreg_lock);
    int slot = -1, free_slot = -1;
    const int pcap = (int)Limits::Cap(Limits::POLLREG);
    for (int i = 0; i < pcap && (i < g_pollreg_hi || free_slot < 0); i++) {
        if (g_pollreg[i].task == task) { slot = i; break; }
        if (!g_pollreg[i].task && free_slot < 0) free_slot = i;
    }
    if (slot < 0) slot = free_slot;
    if (slot < 0) { Limits::Full(Limits::POLLREG); return; }   // the sleep_ticks backstop
    if (slot >= g_pollreg_hi) g_pollreg_hi = slot + 1;
    Limits::Used(Limits::POLLREG, (uint32_t)slot + 1);
    PollReg* r = &g_pollreg[slot];
    r->task = task; r->nkeys = 0; r->wildcard = false; r->pending = false;
    r->covered = true;   // the waker covers it: the long backstop
    { uint32_t c = SMP::CpuIndex(); if (c < SMP_MAX_CPUS) g_reg_fresh[c] = task; }
}
}  // namespace lsx
namespace {
// consumes a producer wake that fired between poll_register and the Blocked commit. That
// wake's CAS found the task still Running and could not deliver, so it was left as a
// pending mark. Returns true when one was pending. The parker must then undo the park and
// re-scan readiness right away instead of sleeping out the timer.
static bool poll_consume_pending(Process* task) {
    if (!task) return false;
    SpinLockGuard g(g_pollreg_lock);
    for (int i = 0; i < g_pollreg_hi; i++) {
        if (g_pollreg[i].task == task) {
            if (g_pollreg[i].pending) { g_pollreg[i].task = nullptr; return true; }
            return false;
        }
    }
    return false;
}
static bool poll_reg_covered(Process* task) {
    if (!task) return false;
    SpinLockGuard g(g_pollreg_lock);
    for (int i = 0; i < g_pollreg_hi; i++)
        if (g_pollreg[i].task == task) return g_pollreg[i].covered && !g_pollreg[i].pending;
    return false;
}
// sched=2: a signal posted to a parked poller wakes it, so it takes the signal
// (EINTR or the handler) now instead of at the backstop.
}
namespace lsx {
void poll_wake_task(Process* task) {
    if (!task) return;
    SpinLockGuard g(g_pollreg_lock);
    for (int i = 0; i < g_pollreg_hi; i++) {
        PollReg* r = &g_pollreg[i];
        if (r->task != task) continue;
        {
            uint64_t sf; Scheduler::StateLock(&sf);
            if (wake_blocked_claim(task)) {
                task->sleep_ticks = 0;
                wake_publish_ready(task);
                g_poll_wakes++;
                r->task = nullptr;
            } else r->pending = true;
            Scheduler::StateUnlock(sf);
        }
        return;
    }
}
}
namespace {

// epoll variant: register from a raw fd list (the epoll instance's watch set),
// so an epoll_pwait waiter (firefox's IPC I/O threads) is also woken the instant
// a watched fd goes readable. same table + semantics as poll_register.
}
namespace lsx {
void poll_register_fdlist(Process* task, LinuxProcess* p, const int* fds, int nfds,
                                 const uint32_t* events) {
    if (!task || !p || !fds) return;
    PollKeys ks;
    for (int i = 0; i < nfds; i++) {
        const int fd = fds[i];
        if (fd < 0) continue;
        if (fd >= LINUX_MAX_FDS || !p->fds[fd].open) { ks.covered = false; continue; }
        poll_keys_add(ks, p->fds[fd].type, p->fds[fd].backend_fd, events ? events[i] : 0x1u);
    }
    poll_reg_commit(task, ks);
}
static void poll_register_epoll(Process* task, int slot) {
    PollKeys ks;
    poll_keys_add(ks, LFD_EPOLL, slot, 1u);
    poll_reg_commit(task, ks);
}
// a watch was added or changed: who waits on this epoll looks again
static void epoll_changed(int slot) {
    __atomic_add_fetch(&g_epoll[slot].seq, 1u, __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&g_epoll[slot].parked, (uint8_t)0, __ATOMIC_SEQ_CST)) poll_wake_key(poll_obj_key(13, slot));
}
}
namespace {
// a producer made object `key` readable: wake every poll waiter covering it.
// same atomic Blocked->Ready + sleep_ticks=0 as PromoteDeferredWakes.
}
namespace lsx {
uint32_t poll_key_of(LinuxProcess* p, int fd) { return poll_fd_key(p, fd); }   // for ls_async.cpp
void poll_wake_key(uint32_t key) {
    if (!key) return;
    async_event(key);   // O_ASYNC owners get their signal
    SpinLockGuard g(g_pollreg_lock);
    for (int i = 0; i < g_pollreg_hi; i++) {
        PollReg* r = &g_pollreg[i];
        if (!r->task) continue;
        bool hit = r->wildcard;
        if (!hit) for (int j = 0; j < r->nkeys; j++) if (r->keys[j] == key) { hit = true; break; }
        if (!hit) continue;
        {
            Process* wt = r->task;
            uint64_t sf; Scheduler::StateLock(&sf);
            if (wake_blocked_claim(wt)) {
                wt->sleep_ticks = 0;   // re-pick on the next slot, not the timer
                wake_publish_ready(wt);
                g_poll_wakes++;
                r->task = nullptr;          // delivered; the poll re-registers if it re-parks
            } else {
                // the waiter is registered but has not committed Blocked yet. Do not retire the
                // registration here, mark it pending instead. poll_consume_pending, run after the Blocked
                // commit, undoes the park, so the event is not left to the timer backstop.
                r->pending = true;
            }
            Scheduler::StateUnlock(sf);
        }
    }
}
}
namespace {
// producer entry points (fd-type-specific keys). called from the write paths.
static inline void poll_wake_eventfd(int slot)  { poll_wake_key(poll_obj_key(1, slot)); }
static inline void poll_wake_unixsd(int reader_sd) { poll_wake_key(poll_obj_key(2, reader_sd)); }
static inline void poll_wake_timerfd(int slot)  { poll_wake_key(poll_obj_key(3, slot)); }
static inline void poll_wake_inet(int sd)       { poll_wake_key(poll_obj_key(4, sd)); }

}
namespace lsx {
// decides whether this cpu needs a local tlb flush by matching address space, not
// process. a worker thread has a different process but shares the page table, and
// missing it left a stale jit entry. kurono.asflush=0 restores the old test.
bool as_live_here(Process* task) {
    if (!g_as_flush) return Scheduler::GetCurrentProcess() == task;
    return task && task->address_space &&
           (KernelVMM::GetCurrentAddressSpace() & ~0xFFFull) == (task->address_space & ~0xFFFull);
}

// remap ring: record remap events in memory and dump once on wedge detection, because
// serial logging slowed the early munmap/madvise path enough to hide the wedge.
RemapEv  g_remap_ring[512];
volatile uint32_t g_remap_head = 0;
void remap_note(uint8_t kind, uint64_t as, uint64_t addr, uint64_t len) {
    uint32_t h = __atomic_fetch_add(&g_remap_head, 1u, __ATOMIC_RELAXED) & 511u;
    g_remap_ring[h].t_ms = (uint32_t)Timer::GetRealMs64();
    g_remap_ring[h].kind = kind;   // 1=munmap 2=madv_dontneed 0x30|prot=mprotect 4=mmap 5=mapfixed 6=brk
    g_remap_ring[h].as   = as;
    g_remap_ring[h].addr = addr;
    g_remap_ring[h].len  = len;
}
}
namespace {

// the bsp ui pump, throttled to about 30 hz. compositing and blitting the screen
// costs tens of milliseconds, and doing it on every wait-loop iteration while holding
// kls stalled every core.
}  // split: exported below
namespace lsx {
void pump_ui_throttled() {
    if (SMP::CpuIndex() != 0) return;   // ui is bsp-only
    // a modal normally owns the screen, but the syscall pump is the fallback
    // compositor when the gui process is starved: PumpUI routes input to the
    // prompt and draws it over the desktop in that case.
    if (KSA::SecureDesktopActive() && !KSA::ModalActive()) return;
    static uint64_t s_last_pump_ms = 0;
    uint64_t nw = Timer::GetRealMs64();
    if (nw - s_last_pump_ms >= 33) {
        s_last_pump_ms = nw;
        KuronoShell::PumpUI();
    }
}
}  // namespace lsx
namespace {

// when a user thread is about to block in poll or ppoll, rewind its frame to re-run
// the syscall on wake, mark it blocked with a short sleep, and switch to a sibling
// thread. if there is no sibling it blocks in place.
static int g_read_restart[SMP_MAX_CPUS] = {};
}
namespace lsx {
int rd_restart(int nr) {
    if (nr != 0) return nr;
    uint32_t c = SMP::CpuIndex(); if (c >= SMP_MAX_CPUS) c = 0;
    return g_read_restart[c];
}
}
namespace {

}  // split: exported below
namespace lsx {
// which task last gave this cpu away in poll_try_deschedule: a masked wait must know
// whether its call ended or will be run again.
static Process* g_desched_task[SMP_MAX_CPUS];
static void mark_descheduled(Process* t) {
    uint32_t c = SMP::CpuIndex(); if (c < SMP_MAX_CPUS) g_desched_task[c] = t;
}

// ppoll, pselect6 and epoll_pwait take a signal mask that holds only while they wait. it was
// ignored: a program that blocks SIGCHLD and unblocks it just for the wait slept through
// it. the stash is sigsuspend's, so delivery and slot reuse already know it. Begin returns
// false when the call must fail (*err)
static bool g_mw_inner[LINUX_MAX_PROCS];
bool MaskedWaitInner(LinuxProcess* p) {
    int i = proc_slot_of(p);
    if (i < 0 || i >= LINUX_MAX_PROCS || !g_mw_inner[i]) return false;
    g_mw_inner[i] = false;
    return true;
}
bool MaskedWaitResumes(LinuxProcess* p) {
    int i = proc_slot_of(p);
    return i >= 0 && i < LINUX_MAX_PROCS && g_ss_parked[i];
}
bool MaskedWaitBegin(LinuxProcess* p, uint64_t umask, uint64_t* old) {
    int i = proc_slot_of(p);
    if (i < 0 || i >= LINUX_MAX_PROCS) return false;
    if (g_ss_parked[i]) *old = g_ss_park_old[i];
    else {
        uint64_t m = 0;
        if (UAccess::CopyFromUser(&m, umask, sizeof(m)) != 0) return false;
        *old = p->sig_blocked;
        g_ss_park_old[i] = *old;
        p->sig_blocked = sigset_from_user(m) & ~((1ull << 9) | (1ull << 19));
        g_ss_parked[i] = true;   // before the wait: another cpu may resume us the moment we park
    }
    uint32_t c = SMP::CpuIndex(); if (c < SMP_MAX_CPUS) g_desched_task[c] = nullptr;
    g_mw_inner[i] = true;
    return true;
}
void MaskedWaitEnd(LinuxProcess* p, uint64_t old, int64_t r) {
    uint32_t c = SMP::CpuIndex();
    if (c < SMP_MAX_CPUS && g_desched_task[c] == p->task) return;   // it runs again later
    int i = proc_slot_of(p);
    g_mw_inner[i] = false;
    g_ss_parked[i] = false;
    if (r == -4 && (p->sig_pending & ~p->sig_blocked)) { g_ss_old[i] = old; g_ss_valid[i] = true; }   // delivery puts it back
    else p->sig_blocked = old;
}

bool poll_try_deschedule(LinuxProcess* p, int restart_nr) {
    Process* task = p ? p->task : nullptr;
    if (!task || !current_syscall_frame) return false;
    task->user_frame.rip -= 2;                          // SYSCALL/int0x80 are both 2 bytes
    task->user_frame.rax  = (uint64_t)(uint32_t)rd_restart(restart_nr);
    // the poll repoll cadence. an infinite poll waits longer between repolls, while a
    // timed poll wakes for its deadline. a hard short cadence caused a storm of syscalls.
    uint32_t rt = 2;
    // sched=2: a waiter whose whole set is producer-woken keeps the timer only
    // as a safety net: 250 ticks, or its own deadline.
    uint32_t cap = 16, inf = 8;
    {
        uint32_t c = SMP::CpuIndex(); if (c >= SMP_MAX_CPUS) c = 0;
        bool fresh = (g_reg_fresh[c] == task);
        g_reg_fresh[c] = nullptr;
        if (Scheduler::SchedV2() && g_poll_longwait && fresh && poll_reg_covered(task)) { cap = 250; inf = 250; }
    }
    if (restart_nr == 34 && Scheduler::SchedV2()) rt = 250;   // pause: only a signal matters
    if (restart_nr == 61) rt = 10;   // a parked wait4 re-checks every few ticks, not every other one
    if (p->poll_blocking) {
        uint64_t dl  = p->poll_deadline_ms;
        uint64_t nw  = Time::GetTicks();
        if (dl == 0xFFFFFFFFFFFFFFFFULL) rt = inf;
        else if (dl > nw) { uint64_t r = dl - nw; rt = r > cap ? cap : (r < 2 ? 2 : (uint32_t)r); }
    } else if (cap > 16 && (restart_nr == 0 || restart_nr == 45 || restart_nr == 47)) {
        rt = inf;   // a blocking read/recv on a covered fd (unix_recv_wait)
    }
    // single-owner: state + sleep_ticks under g_sched_lock.
    { uint64_t sf; Scheduler::StateLock(&sf); Scheduler::SetLiveState(task, Process_Blocked); task->sleep_ticks = rt; Scheduler::StateUnlock(sf); }
    // a producer may have fired between poll_register and the Blocked commit above. Its CAS
    // could not deliver while we were still Running, so it left a pending mark. Consume it: undo
    // the park and let do_poll_wait re-scan readiness right away, not on the timer.
    if (poll_consume_pending(task)) {
        uint64_t sf; Scheduler::StateLock(&sf);
        task->sleep_ticks = 0;
        Scheduler::SetLiveState(task, Process_Running);
        Scheduler::StateUnlock(sf);
        task->user_frame.rip += 2;
        return false;   // caller loops and re-scans; the event is ready
    }
    if (!switch_to_ready_user(current_syscall_frame)) {
        // when an application processor's blocking poll has no sibling to switch to, park it
        // like a futex wait instead of busy-holding the core. the restart frame and a timer
        // promotion wake it for a re-scan.
        if (SMP::CpuIndex() != 0 && Scheduler::ApResumable(task)) {
            bool park_ok = false;
            {
                uint64_t sf; Scheduler::StateLock(&sf);
                if (__atomic_load_n((int*)&task->state, __ATOMIC_RELAXED) ==
                    (int)Process_Blocked) {
                    task->last_run_cpu = (uint8_t)SMP::CpuIndex();
                    task->released_ms  = Scheduler::NowMs();
                    // a park must always leave a positive timer backstop. a wake that lost the race can
                    // zero the sleep count, and a wait4 restart has no other waker, so the task would
                    // stay parked forever. re-arm it here.
                    if (task->sleep_ticks == 0) task->sleep_ticks = rt > 0 ? rt : 2;
                    park_ok = true;
                }
                Scheduler::StateUnlock(sf);
            }
            if (park_ok) {
                Scheduler::ReleaseOnCpu(task);   // sched=2 defers until off this stack
                SMP::ApIdleFrame(current_syscall_frame);
                current_frame_rewritten = true;
                g_poll_parked++;   // forensics
                mark_descheduled(task);
                return true;   // parked; the restart frame resumes the poll
            }
        }
        uint64_t sf; Scheduler::StateLock(&sf);
        task->sleep_ticks     = 0;                      // no sibling: undo + block in-place
        Scheduler::SetLiveState(task, Process_Running);
        Scheduler::StateUnlock(sf);
        task->user_frame.rip += 2;
        return false;
    }
    mark_descheduled(task);
    return true;
}
}  // namespace lsx
namespace {

// per-process poll accounting: entries, returns, ready, timeouts and interrupts.
static int do_poll_wait_inner(LinuxProcess* p, void* fdsp, uint64_t nfds, int64_t timeout_ms, int restart_nr, bool kbuf);

// read a user struct timespec timeout (ppoll, epoll_pwait2) into ms. copied
// through uaccess so a bad pointer is -EFAULT, not a ring-0 fault; a bad
// tv_nsec or negative tv_sec is -EINVAL like linux. a part ms rounds up, so a
// sub-ms timeout still waits instead of spinning.
static int user_timespec_ms(uint64_t uptr, int64_t* out_ms) {
    int64_t ts[2];
    if (UAccess::CopyFromUser(ts, uptr, sizeof(ts)) != 0) return -14;   // -EFAULT
    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000LL) return -22;    // -EINVAL
    const int64_t max_s = 0x7FFFFFFFLL / 1000;
    int64_t ms = ts[0] > max_s ? 0x7FFFFFFFLL : ts[0] * 1000 + (ts[1] + 999999) / 1000000;
    if (ms > 0x7FFFFFFFLL) ms = 0x7FFFFFFFLL;
    *out_ms = ms;
    return 0;
}
static const int POLLSTAT_PIDS = 512;
static uint32_t g_ps_ent[POLLSTAT_PIDS], g_ps_ret[POLLSTAT_PIDS], g_ps_rdy[POLLSTAT_PIDS],
                g_ps_inf0[POLLSTAT_PIDS], g_ps_intr[POLLSTAT_PIDS];
static int do_poll_wait(LinuxProcess* p, void* fdsp, uint64_t nfds,
                        int64_t timeout_ms, int restart_nr, bool kbuf = false) {
    // time a parked re-entry (already blocked at entry) so the probe can report
    // the ring-0 cost of a restart, not only its count.
    bool was_parked = p && p->poll_blocking;
    uint64_t t0 = was_parked ? kp_tsc() : 0;
    int r = do_poll_wait_inner(p, fdsp, nfds, timeout_ms, restart_nr, kbuf);
    if (t0) __atomic_fetch_add(&g_poll_restart_tsc, kp_tsc() - t0, __ATOMIC_RELAXED);
    if (p && p->pid >= 0 && p->pid < POLLSTAT_PIDS) {
        int i = p->pid;
        __atomic_fetch_add(&g_ps_ent[i], 1, __ATOMIC_RELAXED);
        if (!p->poll_blocking) {   // not parked: this call went back to user space
            __atomic_fetch_add(&g_ps_ret[i], 1, __ATOMIC_RELAXED);
            if (r > 0) __atomic_fetch_add(&g_ps_rdy[i], 1, __ATOMIC_RELAXED);
            else if (r == -4) __atomic_fetch_add(&g_ps_intr[i], 1, __ATOMIC_RELAXED);
            else if (r == 0 && timeout_ms < 0) __atomic_fetch_add(&g_ps_inf0[i], 1, __ATOMIC_RELAXED);
        }
    }
    return r;
}

// a signal that acts while a read or write waits: 0 none, 1 the call ends with EINTR,
// 2 its handler has SA_RESTART (or it only stops the program): the call goes on after
// it. read, write, recv and send never looked, so a program that uses a signal to get
// out of a blocking read stayed in it.
static int fd_wait_signal(LinuxProcess* p) {
    uint64_t d = __atomic_load_n(&p->sig_pending, __ATOMIC_ACQUIRE) & ~__atomic_load_n(&p->sig_blocked, __ATOMIC_ACQUIRE);
    for (; d; d &= d - 1) {
        const int sig = __builtin_ctzll(d);
        if (sig <= 0 || sig >= 64 || !sig_wakes_waiter(p, sig)) continue;
        LinuxSigaction a;
        Process* leader = p->task ? region_owner(p->task) : nullptr;
        const bool have = sig != 9 && sig != 19 && leader && sig_action_get(leader, sig, &a) && a.handler > 1;
        if (have) return (a.flags & 0x10000000ull) ? 2 : 1;   // SA_RESTART
        return sig >= 19 && sig <= 22 ? 2 : 1;
    }
    return 0;
}

// blocking write into a full pipe / unix stream: park until it is writable and
// re-issue the write (restart_nr 1 = x86_64 write), like unix_recv_wait
static int32_t unix_send_wait(LinuxProcess* p, int fd, int restart_nr) {
    uint32_t c = SMP::CpuIndex(); if (c >= SMP_MAX_CPUS) c = 0;
    if (!g_x64_entry[c] || !current_syscall_frame) return -11;   // an int 0x80 entry cannot restart as x64
    if (p->fds[fd].type == LFD_INET) LinuxNetBridge::PumpTick();   // acks free the window
    poll_register_fdlist(p->task, p, &fd, 1);
    if (fd_readiness(p, fd, L_EPOLLOUT | L_EPOLLHUP | L_EPOLLERR)) {
        poll_unregister(p->task);
        current_syscall_frame->rip -= 2;
        sig_leave_to_restart(p->task, current_syscall_frame->rip);
        return rd_restart(restart_nr);
    }
    if (const int sg = fd_wait_signal(p)) {
        poll_unregister(p->task);
        const uint64_t sent = p->snd_done;   // what went out before stays out: the caller learns how much
        p->snd_done = 0;
        if (sent) return (int32_t)sent;
        if (sg == 1) return -4;
        current_syscall_frame->rip -= 2;
        return rd_restart(restart_nr);
    }
    race_delay();   // kurono.racedelay: a signal that comes now
    if (poll_try_deschedule(p, restart_nr)) return 0;   // switched; frame rewritten
    poll_unregister(p->task);
    if (c == 0) pump_ui_throttled();
    kls_relax_sleep_ms(1);
    current_syscall_frame->rip -= 2;
    sig_leave_to_restart(p->task, current_syscall_frame->rip);
    return restart_nr;
}

// blocking recv on an empty unix socket: park and re-issue, like read(). the
// writer/close wakes us through the poll registry; the timer alone never fired
// with every thread pinned to the bsp (firefox's main thread hung on glxtest).
static int32_t unix_recv_wait(LinuxProcess* p, int fd, int restart_nr) {
    // SO_RCVTIMEO (ms, kept in the fd's seals): it was accepted and ignored, so a program
    // that trusted it to get unstuck hung for good.
    const LinuxFdType wty = p->fds[fd].type;
    const uint32_t tmo = (wty == LFD_SOCKET || wty == LFD_INET) ? p->fds[fd].seals : 0;
    if (tmo) {
        const uint64_t now = Time::GetTicks();
        if (!p->poll_blocking) { p->poll_blocking = true; p->poll_deadline_ms = now + tmo; }
        else if (now >= p->poll_deadline_ms) { p->poll_blocking = false; poll_unregister(p->task); return -11; }
    }
    if (wty == LFD_INET) LinuxNetBridge::PumpTick();
    poll_register_fdlist(p->task, p, &fd, 1);
    // data (or a hangup) that landed before the registration woke nobody: look once more, and
    // if there is something, run the read again at once instead of parking on it.
    if (current_syscall_frame && fd_readiness(p, fd, L_EPOLLIN | L_EPOLLHUP)) {
        poll_unregister(p->task);
        current_syscall_frame->rip -= 2;
        sig_leave_to_restart(p->task, current_syscall_frame->rip);
        return rd_restart(restart_nr);
    }
    if (const int sg = fd_wait_signal(p)) {
        poll_unregister(p->task);
        p->poll_blocking = false;
        if (sg == 1 || tmo || !current_syscall_frame) return -4;   // with a receive timeout never restarted, as linux
        current_syscall_frame->rip -= 2;
        return rd_restart(restart_nr);
    }
    race_delay();   // kurono.racedelay: a signal that comes now
    if (poll_try_deschedule(p, restart_nr)) return 0;   // switched; frame rewritten
    poll_unregister(p->task);   // not parked
    if (SMP::CpuIndex() == 0) pump_ui_throttled();
    kls_relax_sleep_ms(1);
    // no sibling to run: re-issue in place so a blocking caller never sees eagain.
    if (!current_syscall_frame) return -11;
    current_syscall_frame->rip -= 2;
    sig_leave_to_restart(p->task, current_syscall_frame->rip);
    return rd_restart(restart_nr);   // lands in rax
}

// set around a plain read(): nested sys_read callers (readv, sendfile, splice)
// must not rewind the frame, it would restart read with their args.
}
namespace lsx {
bool g_read_direct[SMP_MAX_CPUS] = {};
}
namespace lsx {
bool g_write_direct[SMP_MAX_CPUS] = {};   // a plain write() (not writev etc.) can restart
// a signal that came after the wait's own check, delivered at the syscall exit on the
// rewound frame, ran its handler and the call started again and waited on: the signal
// was lost. such a frame now keeps it, and the restarted call answers EINTR.
static const void* g_left_task[SMP_MAX_CPUS];
static uint64_t g_left_rip[SMP_MAX_CPUS];
void sig_leave_to_restart(const void* task, uint64_t rip) {
    uint32_t c = SMP::CpuIndex(); if (c >= SMP_MAX_CPUS) c = 0;
    g_left_task[c] = task;
    g_left_rip[c] = rip;
}
bool sig_left_to_restart(LinuxProcess* p, uint64_t rip) {
    uint32_t c = SMP::CpuIndex(); if (c >= SMP_MAX_CPUS) c = 0;
    if (!p || g_left_task[c] != p->task || g_left_rip[c] != rip) return false;
    g_left_task[c] = nullptr;
    return fd_wait_signal(p) == 1;
}
uint8_t g_pty_vec[SMP_MAX_CPUS] = {};
}
namespace {
static bool g_writev_direct[SMP_MAX_CPUS] = {};   // the same for writev
static bool g_readv_direct[SMP_MAX_CPUS] = {};   // a plain amd64 readv (LSYS_READV_X64) can park

// is a signal this thread can take pending? mirrors the deliverable mask the
// syscall boundary uses (pending & ~blocked). an in-place wait must leave on it:
// End Task's SIGKILL is a pending bit, not a wake, so without this the bsp
// poller sat in its own loop until the timeout and the kill looked stuck.
}
namespace lsx {
bool poll_signal_deliverable(const LinuxProcess* p) {
    if (!p) return false;
    // only a signal that will ACT ends an fd wait, exactly like sig_post and
    // sleep_actionable_pending: a pending SIGCHLD/SIGWINCH (default ignore) or a
    // blocked signal must not turn a poll/ppoll into a spurious EINTR.
    uint64_t d = __atomic_load_n(&p->sig_pending, __ATOMIC_ACQUIRE) &
                 ~__atomic_load_n(&p->sig_blocked, __ATOMIC_ACQUIRE);
    while (d) {
        int sig = __builtin_ctzll(d);
        d &= d - 1;
        if (sig > 0 && sig < 64 && sig_wakes_waiter((LinuxProcess*)p, sig)) return true;
    }
    return false;
}
}
namespace {

// the shared poll and ppoll wait. it scans readiness, and if nothing is ready it hands
// the cpu to a sibling and re-runs on wake until an fd is ready or the timeout expires.
static int do_poll_wait_inner(LinuxProcess* p, void* fdsp, uint64_t nfds,
                              int64_t timeout_ms, int restart_nr, bool kbuf) {
    struct LinuxPollfd { int fd; int16_t events; int16_t revents; } __attribute__((packed));
    LinuxPollfd* fds = (LinuxPollfd*)fdsp;
    if (!p) return 0;
    if (nfds > 1024 || (!fds && nfds)) { p->poll_blocking = false; return nfds > 1024 ? -22 : -14; }
    // no fds at all is a sleep: it returned 0 at once, so a program that waits with
    // poll(0, 0, ms) span through it.
    // a re-entry while already parked = a timer/event restart of the syscall.
    if (p->poll_blocking) __atomic_fetch_add(&g_poll_restarts, 1, __ATOMIC_RELAXED);
    // (kurono.klspoll=1) census: which fd types would have sent this poll back under kls with
    // the old narrow gate. counted in the gate; one line per 10 s. measurement only.
    if (poll_probe_on()) {
        static uint64_t s_last = 0;
        uint64_t nw = Timer::GetRealMs64();
        if (nw - s_last >= 10000) {
            s_last = nw;
            SerialLogger::Log("[klspoll] keep_sets=");
            SerialLogger::LogDec((int)__atomic_load_n(&g_poll_keep_sets, __ATOMIC_RELAXED));
            SerialLogger::Log(" types:");
            bool any = false;
            for (int i = 0; i < 24; i++) {
                uint32_t c = __atomic_load_n(&g_poll_keep_type[i], __ATOMIC_RELAXED);
                if (!c) continue;
                any = true;
                SerialLogger::Log(" "); SerialLogger::LogDec(i);
                SerialLogger::Log(":"); SerialLogger::LogDec((int)c);
            }
            if (!any) SerialLogger::Log(" none");
            SerialLogger::Log("\r\n");
        }
    }
    // the pollfd array is copied in short scopes, and readiness is computed on a kernel
    // snapshot without the mm lock. a concurrent unmap becomes EFAULT instead of a raw fault.
    uint64_t as = p->task ? p->task->address_space : 0ull;
    LinuxPollfd* kf = (LinuxPollfd*)KernelHeap::Alloc(sizeof(LinuxPollfd) * (nfds ? nfds : 1));
    if (!kf) { p->poll_blocking = false; return -12; }
    struct KfFree { LinuxPollfd* q; ~KfFree() { if (q) KernelHeap::Free(q); } } _kf{kf};
    auto poll_page_ok = [&](uint64_t va) -> bool {
        if (kbuf) return true;   // select builds the array in the kernel
        return KernelVMM::QueryMappingInAddressSpace(as, va & ~0xFFFULL) != 0 ||
               find_region(p->task, va) != nullptr;
    };
    auto poll_snap_in = [&]() -> bool {
        if (kbuf) { for (uint64_t i = 0; i < nfds; i++) kf[i] = fds[i]; return true; }
        // an entry may lie over the end of the last page, and a page may be there and not readable:
        // a raw read of it stopped the kernel
        return UAccess::CopyFromUser(kf, (uint64_t)(uintptr_t)fds, nfds * sizeof(LinuxPollfd)) == 0;
    };
    auto poll_snap_out = [&]() -> bool {
        MmUserScope _um(as);
        for (uint64_t i = 0; i < nfds; i++) {
            uint64_t va = (uint64_t)(uintptr_t)&fds[i];
            if (!poll_page_ok(va)) return false;
            // the array may be memory the program can only read: a checked copy, where something changed
            if (kbuf) fds[i].revents = kf[i].revents;
            else if (fds[i].revents != kf[i].revents &&
                     UAccess::CopyToUser((uint64_t)(uintptr_t)&fds[i].revents, &kf[i].revents, sizeof(kf[i].revents)) != 0) return false;
        }
        return true;
    };
    if (!poll_snap_in()) { p->poll_blocking = false; return -14; }
    // [p8] one-shot: log the FIRST firefox poll that includes the launch wakeup
    // eventfd (fd 8), with the pid + full set size. finds the fd-8 pump even if it
    // polls a big set (which the size-limited [pw] probe skips).
    if (p->pid >= 100 && p->pid < 140) {
        static bool _p8seen[140] = {false};
        for (uint64_t i = 0; i < nfds; i++) {
            if (kf[i].fd == 8 && !_p8seen[p->pid]) {
                _p8seen[p->pid] = true;
                SerialLogger::Log("[p8] pid="); SerialLogger::LogDec(p->pid);
                SerialLogger::Log(" polls fd8 nfds="); SerialLogger::LogDec((int)nfds);
                SerialLogger::Log(" ev="); SerialLogger::LogHex((uint32_t)(uint16_t)kf[i].events);
                SerialLogger::Log("\r\n");
                break;
            }
        }
    }
    for (;;) {
        if (!poll_snap_in()) { p->poll_blocking = false; poll_unregister(p->task); return -14; }
        int ready_total = 0;
        for (uint64_t i = 0; i < nfds; i++) {
            kf[i].revents = 0;
            if (kf[i].fd < 0) continue;   // negative fd ignored
            uint32_t interest = (uint32_t)(uint16_t)kf[i].events | L_EPOLLERR | L_EPOLLHUP;
            uint32_t r = fd_readiness(p, kf[i].fd, interest);   // NO mm held here
            if (r) { kf[i].revents = (int16_t)(uint16_t)r; ready_total++; }
        }
        // [pr] (kurono.fftrace=1): sample the READY fds of a poll that returns at once - names the
        // fd a busy poll loop keeps finding ready (pid, fd, type, events, revents). capped.
        if (ready_total > 0 && g_fftrace && p->pid >= 20 && nfds <= 32) {
            static uint64_t _pr = 0; static int _prn = 0;
            if (((++_pr) & 2047) == 0 && _prn < 150) {
                _prn++;
                // once per pid: what the poll set's fd numbers actually are.
                if (p->pid >= 20 && p->pid < 140) {
                    static bool _prfd[140] = {false};
                    if (!_prfd[p->pid]) {
                        _prfd[p->pid] = true;
                        SerialLogger::Log("[prfd] pid="); SerialLogger::LogDec(p->pid);
                        for (int q = 0; q < LINUX_MAX_FDS; q++) {
                            if (!p->fds[q].open) continue;
                            SerialLogger::Log(" "); SerialLogger::LogDec(q);
                            SerialLogger::Log(":"); SerialLogger::LogDec((int)p->fds[q].type);
                            SerialLogger::Log(":"); SerialLogger::LogDec(p->fds[q].backend_fd);
                        }
                        SerialLogger::Log("\r\n");
                    }
                }
                SerialLogger::Log("[pr] pid="); SerialLogger::LogDec(p->pid);
                if (p->task) { SerialLogger::Log(" tn="); SerialLogger::Log(p->task->name); }
                SerialLogger::Log(" n="); SerialLogger::LogDec((int)nfds);
                SerialLogger::Log(" to="); SerialLogger::LogDec((int)timeout_ms);
                for (uint64_t i = 0; i < nfds; i++) {
                    if (!kf[i].revents) continue;
                    int wfd = kf[i].fd;
                    int wt = (wfd >= 0 && wfd < LINUX_MAX_FDS && p->fds[wfd].open) ? (int)p->fds[wfd].type : -1;
                    SerialLogger::Log(" f="); SerialLogger::LogDec(wfd);
                    SerialLogger::Log("t"); SerialLogger::LogDec(wt);
                    SerialLogger::Log("e"); SerialLogger::LogHex((uint32_t)(uint16_t)kf[i].events);
                    SerialLogger::Log("r"); SerialLogger::LogHex((uint32_t)(uint16_t)kf[i].revents);
                    if (wt == 10 && p->fds[wfd].backend_fd >= 0) {   // LFD_SOCKET: unread bytes / peer
                        SerialLogger::Log("a"); SerialLogger::LogDec(UnixSocket::PendingBytes(p->fds[wfd].backend_fd));
                        SerialLogger::Log("p"); SerialLogger::LogDec(UnixSocket::PeerSd(p->fds[wfd].backend_fd));
                        uint8_t hb[8]; int hn = UnixSocket::PeekBytes(p->fds[wfd].backend_fd, hb, 8);
                        if (hn >= 8) {
                            uint32_t oid = (uint32_t)hb[0] | ((uint32_t)hb[1] << 8) | ((uint32_t)hb[2] << 16) | ((uint32_t)hb[3] << 24);
                            uint32_t hw  = (uint32_t)hb[4] | ((uint32_t)hb[5] << 8) | ((uint32_t)hb[6] << 16) | ((uint32_t)hb[7] << 24);
                            SerialLogger::Log(" wl="); SerialLogger::LogDec((int)oid);
                            SerialLogger::Log(":"); SerialLogger::LogDec((int)(hw & 0xFFFF));
                            SerialLogger::Log("/"); SerialLogger::LogDec((int)(hw >> 16));
                        }
                    }
                }
                SerialLogger::Log("\r\n");
            }
        }
        if (ready_total > 0) {
            if (!poll_snap_out()) { p->poll_blocking = false; poll_unregister(p->task); return -14; }
            p->poll_blocking = false; poll_unregister(p->task); return ready_total;
        }
        // [pw] probe: a firefox poll/ppoll found NOTHING ready -> dump its pollfd set
        // (fd/type/interest/readiness) so we can see the launcher/MessageLoop thread's
        // wakeup fd (a pipe/eventfd that should read ready after a cross-thread post).
        // sampled, small sets only.
        {
            static uint64_t _pw = 0;
            // wedge probe: names the fd set a parked ppoll waits on and each fd's live readiness,
            // for all user pids including the glib wedge range from 29 to 40.
            if (g_fftrace && p->pid >= 20 && nfds <= 12 && ((++_pw & 4095) == 0)) {
                SerialLogger::Log("[pw] pid="); SerialLogger::LogDec(p->pid);
                for (uint64_t i = 0; i < nfds; i++) {
                    int wfd = kf[i].fd;
                    if (wfd < 0) continue;
                    int wt = (wfd < LINUX_MAX_FDS && p->fds[wfd].open) ? (int)p->fds[wfd].type : -1;
                    SerialLogger::Log(" f="); SerialLogger::LogDec(wfd);
                    SerialLogger::Log("t"); SerialLogger::LogDec(wt);
                    SerialLogger::Log("e"); SerialLogger::LogHex((uint32_t)(uint16_t)kf[i].events);
                    SerialLogger::Log("r"); SerialLogger::LogHex(fd_readiness(p, wfd, 0xFFFFFFFFu));
                }
                SerialLogger::Log("\r\n");
            }
        }
        if (timeout_ms == 0) {   // non-blocking pass
            if (!poll_snap_out()) { p->poll_blocking = false; poll_unregister(p->task); return -14; }
            p->poll_blocking = false; poll_unregister(p->task); return 0;
        }
        uint64_t now = Time::GetTicks();
        if (!p->poll_blocking) {                                       // first block: arm deadline
            p->poll_blocking    = true;
            p->poll_deadline_ms = (timeout_ms < 0) ? 0xFFFFFFFFFFFFFFFFULL
                                                   : now + (uint64_t)timeout_ms;
        }
        if (now >= p->poll_deadline_ms) {   // timed out
            if (!poll_snap_out()) { p->poll_blocking = false; poll_unregister(p->task); return -14; }
            p->poll_blocking = false; poll_unregister(p->task); return 0;
        }
        // drain the nic before handing the cpu away. with firefox's many threads
        // there is always a sibling to switch to, so the in-place drain below
        // almost never ran, and the NetworkProcess is starved too: dns replies
        // sat unprocessed until musl's resolver had timed out and closed its
        // socket ("[dns] reply DROPPED"), so no lookup ever succeeded.
        LinuxNetBridge::PumpTick();
        // register this waiter's fd set, so a producer that makes any of its fds readable wakes it
        // at once instead of at the sleep_ticks timer. It must be set before the deschedule, so a
        // wake between here and the park is not lost. The deschedule commits Blocked under the state
        // lock, and a producer's Blocked to Ready CAS then either lands or does nothing.
        if (nfds) poll_register(p->task, p, kf, nfds);
        else poll_register_task_only(p->task);
        // re-scan once now that the registration is visible: a producer on another cpu runs
        // WITHOUT kls (pipe/socket writes), so one that fired between the scan above and the
        // registration found no waiter to wake and would otherwise be picked up only by the
        // timer backstop. linux does the same (prepare_to_wait, then re-check the condition).
        {
            bool again = false;
            for (uint64_t i = 0; i < nfds && !again; i++) {
                if (kf[i].fd < 0) continue;
                uint32_t interest = (uint32_t)(uint16_t)kf[i].events | L_EPOLLERR | L_EPOLLHUP;
                if (fd_readiness(p, kf[i].fd, interest)) again = true;
            }
            if (again) { poll_unregister(p->task); continue; }
        }
        // an acting pending signal must end the wait BEFORE parking: the parked
        // path rewrites the frame, so the boundary never delivers it, and a
        // thread that re-parks without checking here is unkillable.
        // kurono.pollsig=0 restores the old placement (after the park attempt).
        if (g_poll_sig_pre && poll_signal_deliverable(p)) {
            const bool out = poll_snap_out();
            p->poll_blocking = false;
            poll_unregister(p->task);
            if (!out) return -14;
            return -4;   // -EINTR
        }
        // hand the cpu to a sibling user thread; this poll re-runs when we wake
        if (poll_try_deschedule(p, restart_nr)) return 0;   // switched; return value ignored
        // a signal this thread can take ends the wait at once (EINTR). the parked
        // ap path above is already woken by sig_post under sched=2; the in-place
        // fallback is not, so check here before sleeping again.
        if (poll_signal_deliverable(p)) {
            const bool out = poll_snap_out();
            p->poll_blocking = false;
            poll_unregister(p->task);
            if (!out) return -14;
            return -4;   // -EINTR; the syscall boundary delivers the signal
        }
        // no sibling to switch to: cooperative in-place wait, then re-scan. on the
        // bsp that means pumping the ui + yielding to kernel procs; on an ap there
        // are no kernel procs and no ui - release the kls lock so the other cores'
        // syscalls keep flowing, breathe, retake it.
        if (SMP::CpuIndex() == 0) {
            // drain the nic between scans so a poll on an inet socket sees dns
            // replies / handshake completions faster than the NetworkProcess's
            // 10 ms cadence (no-op with no live inet socket).
            LinuxNetBridge::PumpTick();
            pump_ui_throttled();
            // sleep instead of spinning. kls_relax_sleep_ms releases the kls (an elided poll holds
            // none) and halts or donates the slice, so an idle single-threaded leader does not keep the
            // bsp busy in ring 0. Keep the registration live through the sleep. If a producer's wake set
            // pending, drop the registration and re-scan now instead of waiting out the timer.
            kls_relax_sleep_ms(1);
            poll_consume_pending(p->task);
            continue;
        }
        poll_unregister(p->task);   // ap in-place fallback: not parked, drop the reg
        // sleep with the kls RELEASED: readiness may depend on a sibling's
        // syscall on another core (pipe/eventfd writer), which needs this
        // lock. holding it across the breath forced the 3s hard-steal.
        kls_relax_sleep_ms(1);
    }
}

// a dup'd descriptor aliases the same backend, so closing one copy must not sever the
// other. extra aliases are counted, and the real close runs only when the last one goes.
static uint16_t g_kvfs_extra[KVFS_MAX_FDS];
static void kvfs_retain(int b) {
    if (b >= 0 && b < KVFS_MAX_FDS) __atomic_add_fetch(&g_kvfs_extra[b], 1, __ATOMIC_SEQ_CST);
}
}  // split: exported below
namespace lsx {
// one more owner of a kvfs handle, like a dup alias: the kls-free file mmap pins the
// handle it reads through (taken under the fd lock while the fd names it).
void kvfs_pin(int b) { kvfs_retain(b); }
void kvfs_release(int b) {
    if (b < 0) return;
    if (b < KVFS_MAX_FDS) {
        uint16_t cur = __atomic_load_n(&g_kvfs_extra[b], __ATOMIC_SEQ_CST);
        while (cur > 0) {
            if (__atomic_compare_exchange_n(&g_kvfs_extra[b], &cur, (uint16_t)(cur - 1), false,
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return;
        }
    }
    KVFS::Close(b);
}
}  // namespace lsx
namespace {

// ext4 file handles are shared across fork/dup for the same reason (one open
// file description = one offset).
static uint16_t g_ext4_extra[EXT4_MAX_OPEN_FILES];
static void ext4_retain(int b) {
    if (b >= 0 && b < EXT4_MAX_OPEN_FILES) __atomic_add_fetch(&g_ext4_extra[b], 1, __ATOMIC_SEQ_CST);
}
}  // split: exported below
namespace lsx {
void ext4_release(int b) {
    if (b < 0) return;
    if (b < EXT4_MAX_OPEN_FILES) {
        uint16_t cur = __atomic_load_n(&g_ext4_extra[b], __ATOMIC_SEQ_CST);
        while (cur > 0) {
            if (__atomic_compare_exchange_n(&g_ext4_extra[b], &cur, (uint16_t)(cur - 1), false,
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return;
        }
    }
    Ext4::Close(b);
}
// works like ext4_release, but the last alias passes the slot's open gen to the gen-checked
// close. A sibling that closes and reopens this same slot then cannot make this call end the
// new description. The fd table snapshot already read backend_fd and bgen under the fd lock.
// The alias count is shared, so a non-last alias only decrements it.
void ext4_release_gen(int b, uint32_t gen) {
    if (b < 0) return;
    if (b < EXT4_MAX_OPEN_FILES) {
        uint16_t cur = __atomic_load_n(&g_ext4_extra[b], __ATOMIC_SEQ_CST);
        while (cur > 0) {
            if (__atomic_compare_exchange_n(&g_ext4_extra[b], &cur, (uint16_t)(cur - 1), false,
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return;
        }
    }
    Ext4::CloseGen(b, gen);
}
}  // namespace lsx
namespace {

// pty fds count their open ends in the pair: the slave refs decide when a master read sees
// the hangup, the master refs when the slave is hung up.
}  // split: exported below
namespace lsx {
bool lfd_is_pty(const LinuxFd* f) { return f->type == LFD_PTY_MASTER || f->type == LFD_PTY_SLAVE; }
}  // namespace lsx
namespace {
// fds with no zero-copy path: sendfile/splice/copy_file_range answer EINVAL and the caller reads
static inline bool lfd_no_zcopy(const LinuxFd* f) { return f->type == LFD_PTY_MASTER || f->type == LFD_PTY_SLAVE || f->type == LFD_DEVKEXEC; }
static void pty_fd_retain(const LinuxFd* f) {
    if (f->backend_fd < 0) return;
    if (f->type == LFD_PTY_MASTER) Kpty::MasterRef(f->backend_fd, 1); else Kpty::SlaveRef(f->backend_fd, 1);
}
}  // split: exported below
namespace lsx {
void pty_fd_release(const LinuxFd* f) {
    if (f->backend_fd < 0) return;
    if (f->type == LFD_PTY_MASTER) Kpty::MasterRef(f->backend_fd, -1); else Kpty::SlaveRef(f->backend_fd, -1);
}
}  // namespace lsx
namespace lsx {
// takes one more reference on a backend handle. callers do this under the fd table
// lock that copied the slot, so a close cannot slip between copy and reference.
static void event_fd_retain(const LinuxFd* f) {
    const int s = f->backend_fd;
    if (f->type == LFD_EPOLL && s >= 0 && s < EPOLL_MAX) __atomic_add_fetch(&g_epoll[s].fd_refs, 1, __ATOMIC_SEQ_CST);
    else if (f->type == LFD_EVENTFD && s >= 0 && s < EVENTFD_MAX) __atomic_add_fetch(&g_eventfd[s].fd_refs, 1, __ATOMIC_SEQ_CST);
    else if (f->type == LFD_TIMERFD && s >= 0 && s < TIMERFD_MAX) __atomic_add_fetch(&g_timerfd[s].fd_refs, 1, __ATOMIC_SEQ_CST);
    else if (f->type == LFD_BLOCKDEV && s >= 0 && s < BLKFD_MAX) __atomic_add_fetch(&g_blkfd[s].refs, 1u, __ATOMIC_SEQ_CST);
}
// the other half, for close, a dropped socket message and the end of a process.
bool event_fd_release(const LinuxFd* f) {
    const int s = f->backend_fd;
    if (f->type == LFD_EPOLL) {
        if (s >= 0 && s < EPOLL_MAX) { SpinLockGuard eg(g_epoll[s].lk); if (!g_epoll[s].fd_refs || __atomic_sub_fetch(&g_epoll[s].fd_refs, 1, __ATOMIC_SEQ_CST) == 0) g_epoll[s].used = false; }
        return true;
    }
    if (f->type == LFD_EVENTFD) {
        // SYNCOBJ_EVENTFD: a container ctx (ctx_refs) keeps the slot alive after the
        // last fd is gone - its fence may still signal it - exactly as upstream's kref
        // does. the slot is freed when the LAST of the two kinds of reference goes.
        if (s >= 0 && s < EVENTFD_MAX) {
            if (g_eventfd[s].fd_refs) __atomic_sub_fetch(&g_eventfd[s].fd_refs, 1, __ATOMIC_SEQ_CST);
            if (!g_eventfd[s].fd_refs && !g_eventfd[s].ctx_refs) g_eventfd[s].used = false;
        }
        return true;
    }
    if (f->type == LFD_TIMERFD) {
        if (s >= 0 && s < TIMERFD_MAX && (!g_timerfd[s].fd_refs || __atomic_sub_fetch(&g_timerfd[s].fd_refs, 1, __ATOMIC_SEQ_CST) == 0)) g_timerfd[s].used = false;
        return true;
    }
    if (f->type == LFD_BLOCKDEV) { blkfd_free(s); return true; }
    return false;
}
void event_fd_counts(int* ep, int* ev, int* tm, int* blk) {
    *ep = *ev = *tm = *blk = 0;
    for (int i = 0; i < EPOLL_MAX; i++) if (g_epoll[i].used) (*ep)++;
    for (int i = 0; i < EVENTFD_MAX; i++) if (g_eventfd[i].used) (*ev)++;
    for (int i = 0; i < TIMERFD_MAX; i++) if (g_timerfd[i].used) (*tm)++;
    for (int i = 0; i < BLKFD_MAX; i++) if (g_blkfd[i].used) (*blk)++;
}
bool retain_dup_backend(const LinuxFd* f) {
    if (!f || f->backend_fd < 0) return true;
    if (lfd_is_pty(f)) { pty_fd_retain(f); return true; }
    if (f->type == LFD_KVFS) { kvfs_retain(f->backend_fd); return true; }
    if (f->type == LFD_EXT4) { ext4_retain(f->backend_fd); return true; }
    if (f->type == LFD_SOCKET || f->type == LFD_PIPE) UnixSocket::Retain(f->backend_fd);
    else if (f->type == LFD_INET) LinuxNetBridge::Retain(f->backend_fd);
    else if (f->type == LFD_NETLINK) lsnet::Retain(f->backend_fd);
    else if (f->type == LFD_DRM || f->type == LFD_DMABUF || f->type == LFD_SYNCFILE) return DriDev::Retain(f);
    else if (f->type == LFD_V4L) VideoDev::Retain(f);
    else if (f->type == LFD_KCAST) KCast::Retain(f);
    else event_fd_retain(f);
    return true;
}
}  // namespace lsx
struct FdLongPath {
    uint64_t dead_ms;      // enqueue time while on the dead list
    FdLongPath* next;      // intrusive dead-list link
    uint32_t refs;
    char s[1];
};
namespace {
static FdLongPath* g_lp_dead_head = nullptr;
static FdLongPath* g_lp_dead_tail = nullptr;
static uint32_t g_lp_dead_count = 0;
static uint32_t g_lp_live_count = 0;
static uint64_t g_lp_alloc_count = 0;
static Spinlock g_lp_grave_lock;
// pop up to max_free paths older than 2 s, in enqueue order, while locked
static FdLongPath* lp_take_expired_locked(uint64_t now, int max_free) {
    FdLongPath* out = nullptr;
    FdLongPath** tail = &out;
    int n = 0;
    while (g_lp_dead_head && n < max_free && now - g_lp_dead_head->dead_ms >= 2000) {
        FdLongPath* p = g_lp_dead_head;
        g_lp_dead_head = p->next;
        if (!g_lp_dead_head) g_lp_dead_tail = nullptr;
        p->next = nullptr;
        *tail = p; tail = &p->next;
        if (g_lp_dead_count) g_lp_dead_count--;
        n++;
    }
    return out;
}
static void lp_free_chain(FdLongPath* p) {
    while (p) {
        FdLongPath* n = p->next;
        KernelHeap::Free(p);
        __atomic_sub_fetch(&g_lp_live_count, 1u, __ATOMIC_RELAXED);
        p = n;
    }
}
static void lp_free_later(FdLongPath* p) {
    if (!p) return;
    FdLongPath* out = nullptr;
    {
        SpinLockGuard g(g_lp_grave_lock);
        uint64_t now = Timer::GetRealMs64();
        p->dead_ms = now;
        p->next = nullptr;
        if (g_lp_dead_tail) g_lp_dead_tail->next = p; else g_lp_dead_head = p;
        g_lp_dead_tail = p;
        g_lp_dead_count++;
        out = lp_take_expired_locked(now, 4);   // a few oldest per close, O(1)
    }
    lp_free_chain(out);
}
}  // namespace
void fd_path_stats(FdPathStats* out) {
    if (!out) return;
    out->live = __atomic_load_n(&g_lp_live_count, __ATOMIC_RELAXED);
    out->allocs = __atomic_load_n(&g_lp_alloc_count, __ATOMIC_RELAXED);
    SpinLockGuard g(g_lp_grave_lock);
    out->pending = g_lp_dead_count;
}
void fd_path_reap(int max_free) {
    if (max_free <= 0) return;
    FdLongPath* out = nullptr;
    {
        SpinLockGuard g(g_lp_grave_lock);
        uint64_t now = Timer::GetRealMs64();
        out = lp_take_expired_locked(now, max_free);
    }
    lp_free_chain(out);
}
static void lp_drop_ref(FdLongPath* old) {
    if (old && __atomic_sub_fetch(&old->refs, 1u, __ATOMIC_SEQ_CST) == 0) lp_free_later(old);
}
FdPathRef::~FdPathRef() { reset(); }
void FdPathRef::reset() {
    if (!p) return;
    FdLongPath* old = p; p = nullptr;
    lp_drop_ref(old);
}
void FdPathRef::adopt(FdLongPath* q) {
    reset();
    p = q;
}
void FdPathRef::retain_from(const LinuxFd* f) {
    reset();
    if (f && f->lpath) {
        __atomic_add_fetch(&f->lpath->refs, 1u, __ATOMIC_SEQ_CST);
        p = f->lpath;
    }
}
FdLongPath* FdPathRef::release() {
    FdLongPath* q = p;
    p = nullptr;
    return q;
}
const char* fd_path(const LinuxFd* f) {
    if (!f) return "";
    return f->lpath ? f->lpath->s : f->path;
}
bool fd_set_path(LinuxFd* f, const char* s) {
    if (!f) return false;
    if (f->lpath) {
        FdLongPath* old = f->lpath; f->lpath = nullptr;
        lp_drop_ref(old);
    }
    f->path[0] = 0;
    if (!s) return true;
    int n = 0; while (s[n]) n++;
    if (n < (int)sizeof(f->path)) {
        for (int i = 0; i <= n; i++) f->path[i] = s[i];
        return true;
    }
    FdLongPath* lp = (FdLongPath*)KernelHeap::Alloc(sizeof(FdLongPath) + (size_t)n);
    if (!lp) return false;
    lp->refs = 1;
    __atomic_add_fetch(&g_lp_live_count, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_lp_alloc_count, 1ull, __ATOMIC_RELAXED);
    for (int i = 0; i <= n; i++) lp->s[i] = s[i];
    f->lpath = lp;
    return true;
}
void fd_path_retain(LinuxFd* f) {
    if (f && f->lpath) __atomic_add_fetch(&f->lpath->refs, 1u, __ATOMIC_SEQ_CST);
}
void fd_release_path(LinuxFd* f) {
    if (!f || !f->lpath) return;
    FdLongPath* old = f->lpath; f->lpath = nullptr;
    f->path[0] = 0;
    lp_drop_ref(old);
}
void fd_clear(LinuxFd* f) {
    if (!f) return;
    fd_release_path(f);
    memset(f, 0, sizeof(LinuxFd));
}
namespace lsx {
LinuxFd g_dead_fds[LINUX_MAX_FDS];   // all closed: a destroyed slot points here
}
namespace {

// per-table fd lock. each table has a small header with a spinlock and a reservation
// bitmap for slots being filled. it covers slot claim and clear, fcntl updates and
// fork copies, and its free table waits before reuse.
}  // split: exported below
namespace lsx {
FdTabHdr g_dead_hdr;
FdTabHdr* fdt_hdr(LinuxFd* f) {
    return f == g_dead_fds ? &g_dead_hdr : (FdTabHdr*)((uint8_t*)f - sizeof(FdTabHdr));
}
LinuxFd* fdt_alloc() {
    size_t sz = sizeof(FdTabHdr) + sizeof(LinuxFd) * LINUX_MAX_FDS;
    uint8_t* m = (uint8_t*)KernelHeap::Alloc(sz);
    if (!m) return nullptr;
    memset(m, 0, sz);
    return (LinuxFd*)(m + sizeof(FdTabHdr));
}
}  // namespace lsx
namespace {
// graveyard: the memory of a destroyed table stays valid, and shows every fd closed (the exit
// path clears them), until it is 2 s old.
struct FdGrave { LinuxFd* tab; uint64_t ms; };
static constexpr int FD_GRAVE_N = 32;
static FdGrave g_fd_grave[FD_GRAVE_N];
static Spinlock g_fd_grave_lock;
}  // split: exported below
namespace lsx {
void fdt_free(LinuxFd* f) {
    if (!f || f == g_dead_fds) return;
    lsx::async_closed(f, -1);
    uint64_t now = Timer::GetRealMs64();
    LinuxFd* out[FD_GRAVE_N + 1]; int nout = 0;
    {
        SpinLockGuard g(g_fd_grave_lock);
        int freeslot = -1, oldest = 0;
        for (int i = 0; i < FD_GRAVE_N; i++) {
            if (g_fd_grave[i].tab && now - g_fd_grave[i].ms >= 2000) { out[nout++] = g_fd_grave[i].tab; g_fd_grave[i].tab = nullptr; }
            if (!g_fd_grave[i].tab) { if (freeslot < 0) freeslot = i; }
            else if (g_fd_grave[i].ms < g_fd_grave[oldest].ms || !g_fd_grave[oldest].tab) oldest = i;
        }
        if (freeslot < 0) { out[nout++] = g_fd_grave[oldest].tab; freeslot = oldest; }   // full: the oldest goes now
        g_fd_grave[freeslot].tab = f; g_fd_grave[freeslot].ms = now;
    }
    for (int i = 0; i < nout; i++) KernelHeap::Free((uint8_t*)out[i] - sizeof(FdTabHdr));
}
void fdt_reap() {
    uint64_t now = Timer::GetRealMs64();
    LinuxFd* out[FD_GRAVE_N]; int nout = 0;
    {
        SpinLockGuard g(g_fd_grave_lock);
        for (int i = 0; i < FD_GRAVE_N; i++) {
            if (g_fd_grave[i].tab && now - g_fd_grave[i].ms >= 2000) {
                out[nout++] = g_fd_grave[i].tab;
                g_fd_grave[i].tab = nullptr;
            }
        }
    }
    for (int i = 0; i < nout; i++) KernelHeap::Free((uint8_t*)out[i] - sizeof(FdTabHdr));
}
}  // namespace lsx
namespace {
// reservations, by owner: a linux record index (a syscall's own thread) or, for kernel code
// with no record, LINUX_MAX_PROCS + cpu.
struct FdRsv { LinuxFd* tab; int16_t idx; };
static constexpr int FD_RSV_MAX = 8;
static constexpr int FD_RSV_OWNERS = LINUX_MAX_PROCS + SMP_MAX_CPUS;
static FdRsv    g_fd_rsv[FD_RSV_OWNERS][FD_RSV_MAX];
static volatile uint8_t g_fd_rsv_n[FD_RSV_OWNERS];
static Spinlock g_fd_rsv_lock;
}  // split: exported below
namespace lsx {
int fd_owner() {
    int o = LinuxSyscall::GetCurrentIndex();
    if (o >= 0 && o < LINUX_MAX_PROCS) return o;
    uint32_t c = SMP::CpuIndex();
    return LINUX_MAX_PROCS + (int)(c < SMP_MAX_CPUS ? c : 0);
}
}  // namespace lsx
namespace {
// drop an owner's reservations. a slot that was filled stays open; one that was not
// becomes free again.
}  // split: exported below
namespace lsx {
void fd_rsv_release(int owner) {
    if (owner < 0 || owner >= FD_RSV_OWNERS || !g_fd_rsv_n[owner]) return;
    FdRsv mine[FD_RSV_MAX]; int n;
    {
        SpinLockGuard g(g_fd_rsv_lock);
        n = g_fd_rsv_n[owner];
        for (int i = 0; i < n; i++) mine[i] = g_fd_rsv[owner][i];
        g_fd_rsv_n[owner] = 0;
    }
    for (int i = 0; i < n; i++) {
        FdTabHdr* h = fdt_hdr(mine[i].tab);
        SpinLockGuard g(h->lock);
        h->rsv[mine[i].idx >> 5] &= ~(1u << (mine[i].idx & 31));
    }
}
}  // namespace lsx
namespace {
// first free, unreserved slot >= minfd, reserved for the caller. h->lock must be held.
}
namespace lsx {
int fd_alloc_locked(LinuxFd* t, FdTabHdr* h, int minfd) {
    if (minfd < 0) minfd = 0;
    int owner = fd_owner();
    const int lim = h->nofile_plus1 ? h->nofile_plus1 - 1 : LINUX_MAX_FDS;
    for (int i = minfd; i < lim; i++) {
        if (t[i].open || (h->rsv[i >> 5] & (1u << (i & 31)))) continue;
        SpinLockGuard g(g_fd_rsv_lock);
        if (g_fd_rsv_n[owner] >= FD_RSV_MAX) {
            // never happens (a syscall allocates at most 2, recvmsg up to 32 but fills each at
            // once): forget the oldest mark, its slot is filled by now.
            FdRsv& o = g_fd_rsv[owner][0];
            if (o.tab == t) h->rsv[o.idx >> 5] &= ~(1u << (o.idx & 31));
            for (int k = 1; k < FD_RSV_MAX; k++) g_fd_rsv[owner][k - 1] = g_fd_rsv[owner][k];
            g_fd_rsv_n[owner]--;
        }
        h->rsv[i >> 5] |= 1u << (i & 31);
        g_fd_rsv[owner][g_fd_rsv_n[owner]] = { t, (int16_t)i };
        g_fd_rsv_n[owner]++;
        if (t[i].lpath) fd_release_path(&t[i]);
        t[i].path[0] = 0;
        return i;
    }
    return -1;
}
}
namespace {

// dup, F_DUPFD and F_DUPFD_CLOEXEC: find the slot, copy the source and take the backend
// reference in one fd-lock section, so a close of the source on another cpu cannot slip
// between the copy and the reference (the fget/fput rule of linux).
static int32_t fd_dup_locked(LinuxProcess* p, int oldfd, int minfd, bool cloexec) {
    LinuxFd* t = p->fds;
    FdTabHdr* h = fdt_hdr(t);
    lsx::ofile_reserve(1);
    SpinLockGuard g(h->lock);
    if (oldfd < 0 || oldfd >= LINUX_MAX_FDS || !t[oldfd].open) return -9;
    int n = fd_alloc_locked(t, h, minfd);
    if (n < 0) return -24;
    lsx::ofile_share(&t[oldfd]);
    memcpy(&t[n], &t[oldfd], sizeof(LinuxFd));
    fd_path_retain(&t[n]);
    if (cloexec) t[n].flags |= 0x80000u; else t[n].flags &= ~0x80000u;   // O_CLOEXEC; a dup never inherits it
    // aliased backends are refcounted so either fd's close is safe
    if (!lsx::retain_dup_backend(&t[n])) { lsx::ofile_release(t[n].ofile); fd_clear(&t[n]); h->rsv[n >> 5] &= ~(1u << (n & 31)); return -24; }
    return n;
}

// unix sockets and pipes without the big lock. a pipe is a socket pair, and transfer
// calls pin the socket under the fd lock while the copy uses a kernel bounce buffer.
struct SockRef { int sd; uint32_t flags; };
}  // split: exported below
namespace lsx { void scm_close(LinuxFd* f); }
namespace {
// open files on their way through a unix socket (SCM_RIGHTS). each is a copy of the
// sender's slot with references of its own, so the sender may close its fd at once and
// the receiver gets the same open file. only memfds, sockets and dma-bufs arrived before,
// everything else came out as /dev/null.
struct ScmFile { LinuxFd f; uint8_t state; };          // 0 free, 1 in a message, 2 to be closed
static const int SCM_FILES = 1024;
static ScmFile* g_scm[SCM_FILES];
static Spinlock g_scm_lock;                            // leaf
static bool scm_passable(int t) {
    // not here: the devices of a driver program, they are its own, and types whose table
    // slots carry no count
    return t == LFD_KVFS || t == LFD_EXT4 || t == LFD_INET || t == LFD_PTY_MASTER || t == LFD_PTY_SLAVE ||
           t == LFD_EPOLL || t == LFD_EVENTFD || t == LFD_TIMERFD || t == LFD_DEVNULL || t == LFD_DEVURANDOM ||
           t == LFD_PROC || t == LFD_CONSOLE || t == LFD_SOCKET || t == LFD_PIPE || t == LFD_KCAST;
}
static int64_t scm_file_put(ScmFile* s) {
    {
        SpinLockGuard g(g_scm_lock);
        for (int i = 0; i < SCM_FILES; i++)
            if (!g_scm[i]) { s->state = 1; g_scm[i] = s; return i + 1; }
    }
    lsx::scm_close(&s->f);
    KernelHeap::Free(s);
    return -1;
}
// a handle for fd, 0 when it is of no passable type, -1 when too many are under way
static int64_t scm_take(LinuxProcess* p, int fd) {
    if (fd < 0 || fd >= LINUX_MAX_FDS || !p->fds[fd].open || !scm_passable((int)p->fds[fd].type)) return 0;
    ScmFile* s = (ScmFile*)KernelHeap::Alloc(sizeof(ScmFile));
    if (!s) return -1;
    memset(s, 0, sizeof(*s));
    lsx::ofile_reserve(1);
    {
        SpinLockGuard fg(fdt_hdr(p->fds)->lock);
        LinuxFd* f = &p->fds[fd];
        if (!f->open || !scm_passable((int)f->type)) { KernelHeap::Free(s); return 0; }
        lsx::ofile_share(f);
        s->f = *f;
        s->f.flags &= ~L_FD_CLOEXEC;                   // the fd's own, not the file's
        fd_path_retain(&s->f);
        // a socket's reference travels in passed_sd
        if (f->type == LFD_SOCKET || f->type == LFD_PIPE) s->f.backend_fd = -1;
        else lsx::retain_dup_backend(&s->f);
    }
    return scm_file_put(s);
}
// the receiver's side: *out owns the references now
static bool scm_adopt(uint32_t h, LinuxFd* out) {
    ScmFile* s = nullptr;
    if (h && h <= (uint32_t)SCM_FILES) {
        SpinLockGuard g(g_scm_lock);
        s = g_scm[h - 1];
        if (s && s->state == 1) g_scm[h - 1] = nullptr; else s = nullptr;
    }
    if (!s) return false;
    *out = s->f;
    KernelHeap::Free(s);
    return true;
}
static uint32_t g_scm_dead = 0;
// a second handle for the file of a message the caller holds
static int64_t scm_clone(uint32_t h) {
    ScmFile* s = (ScmFile*)KernelHeap::Alloc(sizeof(ScmFile));
    if (!s) return -1;
    {
        SpinLockGuard g(g_scm_lock);
        ScmFile* o = h && h <= (uint32_t)SCM_FILES ? g_scm[h - 1] : nullptr;
        if (!o || o->state != 1) { KernelHeap::Free(s); return -1; }
        *s = *o;
    }
    fd_path_retain(&s->f);
    if (s->f.ofile) lsx::ofile_share(&s->f);
    if (s->f.backend_fd >= 0) lsx::retain_dup_backend(&s->f);
    return scm_file_put(s);
}
}  // split: exported below
// MSG_PEEK hands out the fds of a message and leaves it queued: every one in *cmp gets a reference
// of its own. false: not all could be had, then none is taken
bool LinuxSyscall::ScmDup(void* cmp) {
    UnixSocket::ControlMsg& cm = *(UnixSocket::ControlMsg*)cmp;
    const int n = cm.passed_fd_count;
    bool ok = true;
    int k = 0;
    for (; k < n && k < UnixSocket::UNIX_MAX_PASSED_FD && ok; k++) {
        const uint32_t file = cm.passed_file[k], dmabuf = cm.passed_dmabuf[k];
        const bool sock = cm.passed_is_socket[k];
        cm.passed_file[k] = 0; cm.passed_dmabuf[k] = 0; cm.passed_is_socket[k] = false;
        if (cm.passed_shm_base[k]) {
            cm.passed_shm_pin[k] = 0;
            SpinLockGuard g(g_shm_lock);
            LinuxShmObj* so = shm_slot((int)cm.passed_shm_slot[k]);
            if (!so || (g_shm_poolfree && so->pin_n >= 64)) ok = false;
            else if (!g_shm_poolfree) __atomic_add_fetch(&so->pins, 1u, __ATOMIC_RELAXED);
            else {
                so->pins++;
                uint32_t pn = g_shm_pin_seq++;
                if (pn == 0) pn = g_shm_pin_seq++;
                so->pin_ids[so->pin_n++] = pn;
                cm.passed_shm_pin[k] = pn;
            }
        }
        if (ok && dmabuf) { if (DriDev::DmabufRef(dmabuf)) cm.passed_dmabuf[k] = dmabuf; else ok = false; }
        if (ok && file) {
            const int64_t h = scm_clone(file);
            if (h > 0) cm.passed_file[k] = (uint32_t)h; else ok = false;
        }
        if (ok && sock) { UnixSocket::Retain(cm.passed_sd[k]); cm.passed_is_socket[k] = true; }
    }
    if (ok) return true;
    for (int i = 0; i < k; i++) {
        if (cm.passed_is_socket[i]) UnixSocket::Close(cm.passed_sd[i]);
        if (cm.passed_dmabuf[i]) DriDev::DmabufUnref(cm.passed_dmabuf[i]);
        if (cm.passed_file[i]) ScmDrop(cm.passed_file[i]);
        if (cm.passed_shm_pin[i]) ShmUnpinPin(cm.passed_shm_slot[i], cm.passed_shm_pin[i]);
    }
    cm.passed_fd_count = 0;
    return false;
}
// sd: a socket whose reference rode along, closed with it
void LinuxSyscall::ScmDrop(uint32_t h, int sd) {
    if (!h || h > (uint32_t)SCM_FILES) return;
    SpinLockGuard g(g_scm_lock);
    ScmFile* s = g_scm[h - 1];
    if (s && s->state == 1) { s->state = 2; if (sd >= 0) { s->f.type = LFD_SOCKET; s->f.backend_fd = sd; } __atomic_add_fetch(&g_scm_dead, 1u, __ATOMIC_RELEASE); }
}
namespace lsx {
void scm_close(LinuxFd* f) {
    const int b = f->backend_fd;
    if (f->ofile) { lsx::ofile_release(f->ofile); f->ofile = 0; }
    if (b >= 0) switch (f->type) {
        case LFD_KVFS: kvfs_release(b); break;
        case LFD_EXT4: ext4_release(b); break;
        case LFD_INET: LinuxNetBridge::Close(b); break;
        case LFD_SOCKET: UnixSocket::Close(b); break;
        case LFD_KCAST: KCast::Close(f); break;
        case LFD_PTY_MASTER: case LFD_PTY_SLAVE: pty_fd_release(f); break;
        case LFD_EPOLL: case LFD_EVENTFD: case LFD_TIMERFD: case LFD_BLOCKDEV: event_fd_release(f); break;
        default: break;
    }
    fd_release_path(f);
}
void scm_reap() {
    while (__atomic_load_n(&g_scm_dead, __ATOMIC_ACQUIRE)) {
        ScmFile* s = nullptr;
        {
            SpinLockGuard g(g_scm_lock);
            for (int i = 0; i < SCM_FILES && !s; i++)
                if (g_scm[i] && g_scm[i]->state == 2) { s = g_scm[i]; g_scm[i] = nullptr; __atomic_sub_fetch(&g_scm_dead, 1u, __ATOMIC_RELEASE); }
        }
        if (!s) return;
        scm_close(&s->f);
        KernelHeap::Free(s);
    }
}
}  // namespace lsx
namespace {
static bool fd_get_sock(LinuxProcess* p, int fd, SockRef* out) {
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS) return false;
    SpinLockGuard g(fdt_hdr(p->fds)->lock);
    LinuxFd* f = &p->fds[fd];
    if (!f->open || (f->type != LFD_SOCKET && f->type != LFD_PIPE) || f->backend_fd < 0) return false;
    UnixSocket::Retain(f->backend_fd);
    out->sd = f->backend_fd;
    out->flags = f->flags;
    return true;
}
static inline void fd_put_sock(int sd) { UnixSocket::Close(sd); }
// the same pin for the kls-held socket calls (bind/listen/accept/connect/shutdown/
// get*name): close of a socket fd runs without kls, so a sibling's close could otherwise
// free the sd, and a new pipe/socket take it, between the type check and the call.
struct SockPin {
    int sd = -1;
    bool get(LinuxProcess* p, int fd) { SockRef r; if (!fd_get_sock(p, fd, &r)) return false; sd = r.sd; return true; }
    ~SockPin() { if (sd >= 0) fd_put_sock(sd); }
};
// the same pin for af_inet fds. dropping the LAST reference tears the bridge slot down, which
// the bridge table only tolerates under kls, so that rare case (the fd was closed while the
// call was running) takes it.
struct InetRef { int sd; uint32_t flags; };
static bool fd_get_inet(LinuxProcess* p, int fd, InetRef* out) {
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS) return false;
    SpinLockGuard g(fdt_hdr(p->fds)->lock);
    LinuxFd* f = &p->fds[fd];
    if (!f->open || f->type != LFD_INET || f->backend_fd < 0) return false;
    LinuxNetBridge::Retain(f->backend_fd);
    out->sd = f->backend_fd;
    out->flags = f->flags;
    return true;
}
struct InetGuard { int sd; ~InetGuard() { inet_put(sd); } };
// write(2) and send(2) of a user buffer on an inet socket. The data goes through a kernel
// buffer in 4 KB pieces, for as long as the stack takes whole pieces. Callers such as writev
// only handle a short count when the socket really is short, so the loop must not return
// early. A datagram of up to 1472 bytes is one piece.
static int inet_send_user(int sd, const uint8_t* src, uint64_t count, const LinuxSockaddrIn* pd, int flags) {
    uint8_t kb[4096];
    uint64_t done = 0;
    do {
        uint64_t n = count - done; if (n > sizeof(kb)) n = sizeof(kb);
        if (UAccess::CopyFromUser(kb, (uint64_t)(uintptr_t)src + done, n) != 0) return done ? (int)done : -14;
        int r = pd ? LinuxNetBridge::Sendto(sd, kb, (int)n, flags, pd) : LinuxNetBridge::Send(sd, kb, (int)n, 0);
        if (r < 0) return done ? (int)done : r;
        done += (uint64_t)r;
        if ((uint64_t)r < n) break;
    } while (done < count);
    return (int)done;
}
// bytes a blocking send had queued before it parked: the restarted syscall goes
// on from there. each task holds its own, keyed so that a dead one matches nothing.
static uint64_t sendprog_take(LinuxProcess* p, uint32_t inst, uint64_t ubase, uint64_t total) {
    if (!p->snd_done || p->snd_inst != inst || p->snd_base != ubase || p->snd_total != total) return 0;
    uint64_t d = p->snd_done;
    p->snd_done = 0;
    return d;
}
static void sendprog_put(LinuxProcess* p, uint32_t inst, uint64_t ubase, uint64_t total, uint64_t done) {
    p->snd_inst = inst; p->snd_base = ubase; p->snd_total = total; p->snd_done = done;
}
// gather [off, off+n) of an iovec list into a kernel buffer
static bool iov_gather(const LinuxIovec* iv, uint64_t cnt, uint64_t off, uint8_t* out, uint64_t n) {
    for (uint64_t i = 0; i < cnt && n; i++) {
        uint64_t len = iv[i].iov_len;
        if (off >= len) { off -= len; continue; }
        uint64_t take = len - off < n ? len - off : n;
        if (UAccess::CopyFromUser(out, (uint64_t)iv[i].iov_base + off, take) != 0) return false;
        out += take; n -= take; off = 0;
    }
    return n == 0;
}
static int64_t iov_total(const LinuxIovec* iv, uint64_t cnt) {
    uint64_t t = 0;
    for (uint64_t i = 0; i < cnt; i++) {
        if (iv[i].iov_len > 0x7FFFF000ull) return -22;
        if (iv[i].iov_len && !UAccess::AccessOk((uintptr_t)iv[i].iov_base, iv[i].iov_len)) return -14;
        t += iv[i].iov_len;
        if (t > 0x7FFFF000ull) return -22;
    }
    return (int64_t)t;
}
static int32_t unix_send_wait(LinuxProcess* p, int fd, int restart_nr);
// send on a loopback or accepted tcp socket: a blocking one moves everything, parking
// while the other side is full. restart_nr 0 = this call cannot be re-issued.
static int inet_send_served(LinuxProcess* p, int fd, const InetRef& ir, const LinuxIovec* iv,
                            uint64_t cnt, int flags, int restart_nr) {
    int64_t total = iov_total(iv, cnt);
    if (total < 0) return (int)total;
    const uint32_t inst = LinuxNetBridge::SocketInstance(ir.sd);
    const uint64_t ubase = cnt ? (uint64_t)iv[0].iov_base : 0;
    uint64_t done = sendprog_take(p, inst, ubase, (uint64_t)total);
    const bool block = !(ir.flags & L_O_NONBLOCK) && !(flags & LMSG_DONTWAIT);
    uint32_t c = SMP::CpuIndex(); if (c >= SMP_MAX_CPUS) c = 0;
    if (!g_x64_entry[c] || !current_syscall_frame) restart_nr = 0;
    uint8_t kb[4096];
    do {
        uint64_t n = (uint64_t)total - done; if (n > sizeof(kb)) n = sizeof(kb);
        if (n && !iov_gather(iv, cnt, done, kb, n)) return done ? (int)done : -14;
        int r = LinuxNetBridge::Send(ir.sd, kb, (int)n, 0);
        if (r > 0) { done += (uint64_t)r; continue; }
        if (r == 0 && !n) break;
        if (r == 0 || r == -11) {
            if (!block) return done ? (int)done : -11;
            if (poll_signal_deliverable(p)) return done ? (int)done : -4;
            if (restart_nr) {
                sendprog_put(p, inst, ubase, (uint64_t)total, done);
                return unix_send_wait(p, fd, restart_nr);
            }
            if (SMP::CpuIndex() == 0) { LinuxNetBridge::PumpTick(); pump_ui_throttled(); }
            kls_relax_sleep_ms(1);
            continue;
        }
        if (done) return (int)done;
        if (r == -32 && !(flags & LMSG_NOSIGNAL)) sig_post(p, 13);
        return r;
    } while (done < (uint64_t)total);
    return (int)done;
}
// one datagram, whatever its size and however many pieces it came in
static int inet_send_dgram(int sd, const LinuxIovec* iv, uint64_t cnt,
                           const LinuxSockaddrIn* pd, int flags) {
    int64_t total = iov_total(iv, cnt);
    if (total < 0) return (int)total;
    if (total > 65507) return -90;                      // -EMSGSIZE
    uint8_t small[2048];
    uint8_t* b = total > (int64_t)sizeof(small) ? (uint8_t*)KernelHeap::Alloc((size_t)total) : small;
    if (!b) return -105;
    int r = -14;
    if (iov_gather(iv, cnt, 0, b, (uint64_t)total))
        r = LinuxNetBridge::Sendto(sd, b, (int)total, flags, pd);
    if (b != small) KernelHeap::Free(b);
    return r;
}
static int32_t unix_recv_wait(LinuxProcess* p, int fd, int restart_nr);
// MSG_WAITALL on a blocking tcp socket: wait until the whole request is filled, or
// eof, an error or a signal. bytes already delivered survive the parks.
static int inet_recv_all(LinuxProcess* p, int fd, const InetRef& ir, const LinuxIovec* iv,
                         uint64_t cnt, int restart_nr) {
    int64_t total = iov_total(iv, cnt);
    if (total < 0) return (int)total;
    const uint32_t inst = LinuxNetBridge::SocketInstance(ir.sd);
    const uint64_t ubase = cnt ? (uint64_t)iv[0].iov_base : 0;
    uint64_t done = sendprog_take(p, inst, ubase, (uint64_t)total);
    uint8_t kb[4096];
    while (done < (uint64_t)total) {
        uint64_t n = (uint64_t)total - done; if (n > sizeof(kb)) n = sizeof(kb);
        int r = LinuxNetBridge::Recv(ir.sd, kb, (int)n, 0);
        if (r == -11) {
            if (poll_signal_deliverable(p)) { if (done) break; p->poll_blocking = false; return -4; }
            sendprog_put(p, inst, ubase, (uint64_t)total, done);
            const int w = unix_recv_wait(p, fd, restart_nr);
            if (w != -11) return w;                      // parked or restarting
            done = sendprog_take(p, inst, ubase, (uint64_t)total);
            break;                                       // timed out
        }
        if (r <= 0) { p->poll_blocking = false; return done ? (int)done : r; }
        uint64_t off = done, left = (uint64_t)r;
        const uint8_t* src = kb;
        for (uint64_t i = 0; i < cnt && left; i++) {
            const uint64_t len = iv[i].iov_len;
            if (off >= len) { off -= len; continue; }
            const uint64_t take = len - off < left ? len - off : left;
            if (UAccess::CopyToUser((uint64_t)iv[i].iov_base + off, src, take) != 0)
                return done ? (int)done : -14;
            src += take; left -= take; off = 0;
        }
        done += (uint64_t)r;
    }
    p->poll_blocking = false;
    return done || !total ? (int)done : -11;
}
// accept on an af_inet listener; the new fd is an ordinary inet socket
static int32_t inet_accept(int (*alloc_fd)(LinuxProcess*), LinuxProcess* lp, int fd,
                           uint64_t uaddr, uint64_t ulen, int flags, int restart_nr) {
    if (flags & ~(0x800 | 0x80000)) return -22;         // SOCK_NONBLOCK, SOCK_CLOEXEC
    // checked before a client is taken off the queue
    uint32_t alen = 0;
    if (uaddr) {
        if (!ulen || UAccess::CopyFromUser(&alen, ulen, sizeof(alen)) != 0) return -14;
        if ((int)alen < 0) return -22;
        if (alen > 28) alen = 28;
        if (!user_dst_writable(lp->task, lp, ulen, 4) ||
            (alen && !user_dst_writable(lp->task, lp, uaddr, alen))) return -14;
    }
    LinuxSockaddrIn peer;
    int bfd;
    uint32_t fdflags;
    {
        InetRef ir;
        if (!fd_get_inet(lp, fd, &ir)) return -9;
        InetGuard ig{ir.sd};
        fdflags = ir.flags;
        LinuxNetBridge::PumpTick();
        bfd = LinuxNetBridge::Accept(ir.sd, &peer, lp->pid);
    }
    if (bfd == -11 && !(fdflags & L_O_NONBLOCK)) return unix_recv_wait(lp, fd, restart_nr);
    lp->poll_blocking = false;
    if (bfd < 0) return bfd;
    int nfd = alloc_fd(lp);
    if (nfd < 0) { LinuxNetBridge::Close(bfd); return -24; }
    fd_clear(&lp->fds[nfd]);
    lp->fds[nfd].type = LFD_INET;
    lp->fds[nfd].backend_fd = bfd;
    lp->fds[nfd].open = true;
    if (flags & 0x800) lp->fds[nfd].flags |= L_O_NONBLOCK;
    if (uaddr) {
        uint8_t sab[28];
        uint32_t full = 16;
        if (LinuxNetBridge::IsV6(bfd)) full = inet_sa_out(bfd, LinuxNetBridge::Ntohl(peer.sin_addr), LinuxNetBridge::Ntohs(peer.sin_port), sab);
        else memcpy(sab, &peer, 16);
        if ((alen && UAccess::CopyToUser(uaddr, sab, alen < full ? alen : full) != 0) ||
            UAccess::CopyToUser(ulen, &full, sizeof(full)) != 0) return -14;
    }
    return nfd;
}
// type of an fd without pinning anything: the elision gate only needs a hint, the body re-checks.
static int fd_peek_type(LinuxProcess* p, int fd, int* backend) {
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS) return -1;
    SpinLockGuard g(fdt_hdr(p->fds)->lock);
    if (!p->fds[fd].open) return -1;
    if (backend) *backend = p->fds[fd].backend_fd;
    return (int)p->fds[fd].type;
}
// one send of kernel memory; a send into an in-kernel server (wayland, pulse, dbus) runs that
// server's handler and needs kls, so it is retried holding it.
static int unix_send_k(int sd, const void* kb, int n, const UnixSocket::ControlMsg* cm) {
    int r = cm ? UnixSocket::SendMsg(sd, kb, n, 0, cm) : UnixSocket::Send(sd, kb, n, 0);
    if (r == UnixSocket::UNIX_NEED_KLS) {
        kls_lock();
        r = cm ? UnixSocket::SendMsg(sd, kb, n, 0, cm) : UnixSocket::Send(sd, kb, n, 0);
        kls_unlock();
    }
    return r;
}
// AF_UNIX getsockname/getpeername: write sockaddr_un (family, path, NUL) up to the
// caller's room, set *addrlen to the full length and return 0 like linux. a socket
// without a peer is ENOTCONN.
static int32_t unix_name_out(LinuxProcess* lp, int sd, bool peer, uint8_t* sa, uintptr_t alenp) {
    char path[110];
    path[0] = 0;
    int plen = peer ? UnixSocket::GetPeerName(sd, path, (int)sizeof(path))
                    : UnixSocket::GetSockName(sd, path, (int)sizeof(path));
    if (plen < 0) return peer ? -107 : -9;
    if (plen > 107) plen = 107;
    uint32_t room = 110;
    if (alenp) {
        if (!user_dst_writable(lp->task, lp, alenp, 4)) return -14;
        if (UAccess::CopyFromUser(&room, alenp, 4) != 0) return -14;
    }
    uint8_t out[110];
    for (int i = 0; i < 110; i++) out[i] = 0;
    out[0] = 1; out[1] = 0;   // AF_UNIX, little endian
    for (int i = 0; i < plen; i++) out[2 + i] = (uint8_t)path[i];
    uint32_t full = (uint32_t)(2 + (plen > 0 ? plen + 1 : 0));
    uint32_t wr = room < full ? room : full;
    if (wr > 110) wr = 110;
    if (wr) {
        if (!user_dst_writable(lp->task, lp, (uint64_t)(uintptr_t)sa, wr)) return -14;
        if (UAccess::CopyToUser((uint64_t)(uintptr_t)sa, out, wr) != 0) return -14;
    }
    if (alenp && UAccess::CopyToUser(alenp, &full, 4) != 0) return -14;
    return 0;
}
// write(2) / send(2) of a user buffer. a stream goes out in 4 KB pieces (a short write is legal;
// a write of PIPE_BUF or less stays one piece); a datagram is one message.
static int unix_send_user(int sd, const uint8_t* src, uint64_t count) {
    if (UnixSocket::IsStream(sd)) {
        uint8_t kb[4096];
        uint64_t done = 0;
        while (done < count) {
            uint64_t n = count - done; if (n > sizeof(kb)) n = sizeof(kb);
            if (UAccess::CopyFromUser(kb, (uint64_t)(uintptr_t)src + done, n) != 0) return done ? (int)done : -14;
            int r = unix_send_k(sd, kb, (int)n, nullptr);
            if (r < 0) return done ? (int)done : r;
            done += (uint64_t)r;
            if ((uint64_t)r < n) break;
        }
        return (int)done;
    }
    if (count <= 8192) {
        uint8_t kb[8192];
        if (UAccess::CopyFromUser(kb, (uint64_t)(uintptr_t)src, count) != 0) return -14;
        return unix_send_k(sd, kb, (int)count, nullptr);
    }
    if (count > UnixSocket::UNIX_RING_BYTES) return -90;   // EMSGSIZE
    uint8_t* big = (uint8_t*)KernelHeap::Alloc(count);
    if (!big) return -12;
    if (UAccess::CopyFromUser(big, (uint64_t)(uintptr_t)src, count) != 0) { KernelHeap::Free(big); return -14; }
    int r = unix_send_k(sd, big, (int)count, nullptr);
    KernelHeap::Free(big);
    return r;
}
// read(2) / recv(2) into a user buffer: kernel bounce, then the copy-out with no lock held. a stream
// keeps pulling 4 KB pieces while the ring has more (bounded), a datagram is one message.
static int unix_recv_user(int sd, uint8_t* dst, uint64_t count, int flags = 0) {
    uint8_t kb[4096];
    bool stream = UnixSocket::IsStream(sd);
    bool once = !stream || (flags & 2);   // a peek reads once
    if (once && count > sizeof(kb)) {
        // a datagram is read whole or truncated by the receiver's buffer, never by our bounce size.
        uint64_t cap = count < (uint64_t)UnixSocket::UNIX_RING_BYTES ? count : (uint64_t)UnixSocket::UNIX_RING_BYTES;
        uint8_t* big = (uint8_t*)KernelHeap::Alloc(cap);
        if (!big) return -12;
        int r = UnixSocket::Recv(sd, big, (int)cap, flags);
        if (r > 0) { MmUserScope _um(KernelVMM::GetCurrentAddressSpace());   // the scope is not held across Recv.
                     if (!user_put(dst, big, (uint64_t)r)) r = -14; }
        KernelHeap::Free(big);
        return r;
    }
    uint64_t done = 0;
    for (int iter = 0; iter < 64 && (iter == 0 || (!once && done < count)); iter++) {
        uint64_t want = count - done; if (want > sizeof(kb)) want = sizeof(kb);
        int r = UnixSocket::Recv(sd, kb, (int)want, flags);
        if (r <= 0) return done ? (int)done : r;
        { MmUserScope _um(KernelVMM::GetCurrentAddressSpace());   // the scope is not held across Recv.
          if (!user_put(dst + done, kb, (uint64_t)r)) return done ? (int)done : -14; }
        done += (uint64_t)r;
        if (once || (uint64_t)r < want) break;
    }
    return (int)done;
}

// write to a pipe or unix stream. a blocking one moves everything, parking while the ring is
// full, like linux: a short count or EAGAIN made musl's stdio (writev) and every program that
// does not loop drop the rest. restart_nr 0 = this call cannot be re-issued, it keeps the short
// count. UNIX_PARK: the caller drops its socket reference and waits.
static const int UNIX_PARK = -0x7FFFFF00;
static int unix_send_served(LinuxProcess* p, const SockRef& sr, const LinuxIovec* iv, uint64_t cnt,
                            int flags, int restart_nr) {
    int64_t total = iov_total(iv, cnt);
    if (total < 0) return (int)total;
    const uint32_t inst = 0x80000000u | ((uint32_t)UnixSocket::Gen(sr.sd) << 12) | ((uint32_t)sr.sd & 0xFFFu);
    const uint64_t ubase = cnt ? (uint64_t)iv[0].iov_base : 0;
    uint64_t done = sendprog_take(p, inst, ubase, (uint64_t)total);
    uint32_t c = SMP::CpuIndex(); if (c >= SMP_MAX_CPUS) c = 0;
    const bool wait = restart_nr && g_x64_entry[c] && current_syscall_frame &&
                      !(sr.flags & L_O_NONBLOCK) && !(flags & LMSG_DONTWAIT);
    uint8_t kb[4096];
    while (done < (uint64_t)total) {
        uint64_t n = (uint64_t)total - done; if (n > sizeof(kb)) n = sizeof(kb);
        if (!iov_gather(iv, cnt, done, kb, n)) return done ? (int)done : -14;
        int r = unix_send_k(sr.sd, kb, (int)n, nullptr);
        if (r > 0) { done += (uint64_t)r; if ((uint64_t)r == n) continue; r = -11; }
        if (r == 0 || r == -11) {
            if (!wait) return done ? (int)done : -11;
            if (done && poll_signal_deliverable(p)) return (int)done;
            sendprog_put(p, inst, ubase, (uint64_t)total, done);
            return UNIX_PARK;
        }
        // no reader left: EPIPE and SIGPIPE, as on linux (`yes | head -1` ends on the signal)
        if (r == -32 && g_pipe_block && !(flags & LMSG_NOSIGNAL)) sig_post(p, 13);
        return done ? (int)done : r;
    }
    return (int)done;
}

// the big-lock split. syscalls whose state is covered by their own object lock run
// without the global serializer, decided per call. every family must still be safe
// against calls that hold it. kurono.kls=global forces the old single lock.
static int32_t ext4_read_user(LinuxProcess* p, LinuxFd* lfd, uintptr_t buf, uint64_t count,
                              bool positional, uint64_t pos);
// the ext4 write shared by write() and pwrite64. It runs without the kls and is defined after
// ext4_read_user.
static int32_t ext4_write_user(LinuxProcess* p, LinuxFd* lfd, uintptr_t buf, uint64_t count,
                               bool positional, uint64_t pos);
static bool g_kls_global = false;
// the socket lifecycle runs without the big lock. network protos use the net lock,
// unix sockets use their own, and blocking connect parks on the poll registry.
// kurono.kls.net=global reverts.
static bool ls_net_elide_on() {
    static int v = -1;
    if (v < 0) v = (!ls_kls_global() && !ls_boot_flag("kurono.kls.net=global")) ? 1 : 0;
    return v == 1;
}
// write(1) to a sink that keeps no state: /dev/null, the /dev/kmsg sink (its body only logs
// through SerialLogger), /dev/(u)random and a signalfd. Such a write returns the count and
// touches no process, mm or shared state, so it needs no kls. Set kurono.kls.wstub=global or
// kurono.kls=global to serialize it again.
static bool ls_wstub_on() {
    static int v = -1;
    if (v < 0) v = (!ls_kls_global() && !ls_boot_flag("kurono.kls.wstub=global")) ? 1 : 0;
    return v == 1;
}
// is this fd a socket the net family owns? only a hint for the entry gate and the
// body's re-decision: both take the fd table lock through fd_peek_type.
static inline bool ls_net_fd(LinuxProcess* p, int fd) {
    int t = fd_peek_type(p, fd, nullptr);
    return t == LFD_INET || t == LFD_SOCKET;
}
// the body's half of the net elision: elided, but the slot stopped being a socket
// between the entry gate and here (a sibling CLONE_FILES close/dup), so run the old
// body under kls.
struct NetKlsGuard {
    bool taken = false;
    void need() { if (!taken && !kls_held_here()) { kls_lock(); taken = true; } }
    ~NetKlsGuard() { if (taken) kls_unlock(); }
};
static inline bool kls_elide(const InterruptFrame* frame) {
    if (g_kls_global) return false;
    switch (frame->rax) {
        case 32:   // dup: slot claim + backend reference under the fd table lock
        case 22: case 293: case 53:   // pipe, pipe2, socketpair: fd slots reserved, socket layer locks itself
            return true;
        // read/write family on pipes and unix sockets: the socket layer locks itself, the fd is
        // pinned like fget, the copy goes through a kernel bounce. a send into an in-kernel
        // server (wayland, pulse, dbus) still takes kls, it runs the server's handler.
        case 0: case 19: case 45: case 47:       // read, readv, recvfrom, recvmsg
        case 1: case 20: case 44: case 46: {     // write, writev, sendto, sendmsg
            LinuxProcess* p = LinuxSyscall::Current();
            int bk = -1;
            int ty = fd_peek_type(p, (int)frame->rdi, &bk);
            if (ty == LFD_INET) return true;   // bridge calls lock the stack themselves
            if (ty == LFD_EXT4 && frame->rax == 0) return ls_ext4rd_on();   // ext4 read, without the kls when ls_ext4rd_on() is set.
            if (ty == LFD_EXT4 && frame->rax == 1) return ls_ext4wr_on();   // ext4 write, without the kls when ls_ext4wr_on() is set.
            // kvfs file read and write, not the send and recv spellings. KVFS::Read and KVFS::Write
            // bounce the user buffer and take g_vfs_lock once per 32 KB piece, with the copies under
            // MmUserScope outside the lock. A device node (dev_read, dev_write) and a closed handle still
            // take the kls.
            if (ty == LFD_KVFS && (frame->rax == 0 || frame->rax == 1 || frame->rax == 19 || frame->rax == 20))
                return ls_kvfsio_on() && !KVFS::FdIsDevice(bk);
            // read and write of a pty slave. The master side keeps the kls. A master write's line
            // discipline raises SIGINT/QUIT/TSTP through the SignalGroup walk, which runs under the
            // kls, and dropping the last master reference hangs the session up through
            // TtyHangupSession. The readv and writev spellings are not covered.
            if (ls_ptyio_on() && ty == LFD_PTY_SLAVE && (frame->rax == 0 || frame->rax == 1))
                return true;
            // write(1) to a stateless sink, see ls_wstub_on. The /dev/kmsg branch reads the user line
            // under the caller's address space stripe.
            if (ls_wstub_on() && frame->rax == 1 &&
                (ty == LFD_DEVNULL || ty == LFD_DEVURANDOM || ty == LFD_SIGNALFD))
                return true;
            if (ty != LFD_SOCKET && ty != LFD_PIPE) return false;
            uint64_t n = frame->rax;
            if (n == 1 || n == 20 || n == 44 || n == 46) return !UnixSocket::NeedsKlsToSend(bk);
            return true;
        }
        // poll and ppoll run off the big lock for every fd type. each readiness check uses
        // its own object lock or an atomic word, and a timerfd takes the big lock only for
        // its tick. kurono.kls.poll=global reverts.
        case 7: case 271: {
            static int poll_global = -1;   // kurono.kls.poll=global: restore the narrow gate
            if (poll_global < 0) poll_global = ls_boot_flag("kurono.kls.poll=global") ? 1 : 0;
            uint64_t nfds = frame->rsi;
            if (poll_global) {
                if (nfds == 0 || nfds > 64) return false;
                if (!UAccess::AccessOk(frame->rdi, nfds * 8)) return false;
                LinuxProcess* p = LinuxSyscall::Current();
                const int32_t* ufd = (const int32_t*)frame->rdi;
                for (uint64_t i = 0; i < nfds; i++) {
                    int32_t fd = ufd[i * 2];            // struct pollfd { int fd; short events, revents; }
                    if (fd < 0) continue;
                    if (!poll_fd_type_old_gate(fd_peek_type(p, fd, nullptr))) return false;
                }
                return true;
            }
            if (nfds == 0 || nfds > 1024) return false;  // do_poll_wait returns 0 for these
            if (!UAccess::AccessOk(frame->rdi, nfds * 8)) return false;
            if (poll_probe_on()) {                      // measurement only (kurono.klspoll=1)
                LinuxProcess* p = LinuxSyscall::Current();
                const int32_t* ufd = (const int32_t*)frame->rdi;
                bool keep = false;
                for (uint64_t i = 0; i < nfds; i++) {
                    int32_t fd = ufd[i * 2];
                    if (fd < 0) continue;
                    int ty = fd_peek_type(p, fd, nullptr);
                    if (poll_fd_type_old_gate(ty)) continue;
                    keep = true;
                    if (ty >= 0 && ty < 24) __atomic_add_fetch(&g_poll_keep_type[ty], 1u, __ATOMIC_RELAXED);
                }
                if (keep) __atomic_add_fetch(&g_poll_keep_sets, 1u, __ATOMIC_RELAXED);
            }
            return true;
        }
        // epoll_wait (232), epoll_ctl (233), epoll_pwait (281): the watch table has a lock of its own, the
        // scan copies it out and computes readiness with no lock held (readiness of a watched timerfd takes
        // kls itself).
        case 232: case 233: case 281: {
            LinuxProcess* p = LinuxSyscall::Current();
            return fd_peek_type(p, (int)frame->rdi, nullptr) == LFD_EPOLL;
        }
        // sched_yield (sched=2): the yield is a frame save and switch_to_ready_user,
        // the same scheduler-locked path the kls-exempt futex wait takes. under kls
        // it held the lock ~53 ms and spun ~380 ms per 10 s of a firefox start at
        // -smp 8: threads yielding to let a sibling run waited for the lock first.
        // the old mode keeps it serialized (the glib-pool wedge history).
        case 24:
            return Scheduler::SchedV2();
        // memfd operations run without the big lock. the shared memory table has its own
        // lock, and sizing allocates outside it before committing. kurono.kls.memfd=global reverts.
        case 319:
            return ls_memfd_elide_on();
        case 77: case 285:
            return ls_memfd_elide_on() && fd_peek_type(LinuxSyscall::Current(), (int)frame->rdi, nullptr) == LFD_MEMFD;
        // closing a pipe, unix socket or memfd runs without the big lock. the slot leaves the
        // table under the fd lock, and the backend close is refcounted. kurono.kls.close=global reverts.
        case 3: {
            static int8_t close_global = -1;
            if (close_global < 0) close_global = ls_boot_flag("kurono.kls.close=global") ? 1 : 0;
            if (close_global) return false;
            int ty = fd_peek_type(LinuxSyscall::Current(), (int)frame->rdi, nullptr);
            // a kvfs or stateless fd (console, devnull, urandom, proc and stub types) releases nothing
            // that needs the kls.
            return ty == LFD_SOCKET || ty == LFD_PIPE ||
                   (ty == LFD_MEMFD && ls_memfd_elide_on()) ||
                   (ls_close2_on() && ls_close2_type(ty));
        }
        case 72:   // fcntl: only the fd-flag and dup commands; locks (F_SETLK..) keep kls
            { uint64_t c = frame->rsi; return c <= 4 || c == 1030; }
        // the rlimit family runs without the big lock. it answers from fixed constants and
        // writes only the caller's buffer through a checked user copy. kurono.kls.rlim=global reverts.
        case 97: case 160: case 302: {
            static int8_t rlim_global = -1;   // kurono.kls.rlim=global
            if (rlim_global < 0) rlim_global = ls_boot_flag("kurono.kls.rlim=global") ? 1 : 0;
            return rlim_global == 0;
        }
        // prctl runs without the big lock. setting the name writes only the caller's own
        // record, getting it copies it out through a checked user copy, and other operations
        // do nothing. kurono.kls.prctl=global reverts.
        case 157: {
            static int8_t prctl_global = -1;   // kurono.kls.prctl=global
            if (prctl_global < 0) prctl_global = ls_boot_flag("kurono.kls.prctl=global") ? 1 : 0;
            return prctl_global == 0;
        }
        // trivial getters and setters for the caller's own record run without the big lock.
        // the monotonic floor is an atomic maximum and the caller's buffer is copied under
        // its mm lock. kurono.kls.trivial=global, kurono.kls.clock=global and kurono.kls=global revert.
        case 228: {
            static int8_t clock_off = -1;
            if (clock_off < 0) clock_off = (ls_boot_flag("kurono.kls.clock=global") || !mm_locks_on()) ? 1 : 0;
            return clock_off == 0;
        }
        case 158:
        case 273: case 334: case 187:
        case 229: case 96: case 201: case 186: case 218:
        case 110: case 102: case 107: case 104: case 108: {
            static int8_t trivial_off = -1;   // -1 unread, 1 = kurono.kls.trivial=global
            if (trivial_off < 0) trivial_off = ls_boot_flag("kurono.kls.trivial=global") ? 1 : 0;
            return trivial_off == 0;
        }
        // the socket lifecycle entry check. socket has no fd yet, so it is judged by domain
        // and refuses unsupported families. the rest are judged by the fd type and
        // re-decided in the body.
        case 41:
            if (!ls_net_elide_on()) return false;
            return frame->rdi == 1 /* AF_UNIX */ || frame->rdi == 2 /* AF_INET */ || frame->rdi == 10 /* AF_INET6 */;
        case 42: case 43: case 48: case 49: case 50:      // connect, accept, shutdown, bind, listen
        case 51: case 52: case 54: case 55: case 288: {   // getsockname, getpeername, setsockopt, getsockopt, accept4
            if (!ls_net_elide_on()) return false;
            LinuxProcess* p = LinuxSyscall::Current();
            return p && ls_net_fd(p, (int)frame->rdi);
        }
        default:   // each area answers for its own syscalls, see ls_<area>.cpp.
            return ls_mm_kls_elide(frame) || ls_proc_kls_elide(frame) ||
                   ls_fs_kls_elide(frame) || ls_sig_kls_elide(frame);
    }
}

}  // split: exported below
namespace lsx {
void clone_file_descriptors(const LinuxProcess* parent, LinuxProcess* child) {
    // under the parent's fd lock, snapshot the table and take the shared backend references. An
    // elided dup, close or fcntl on a sibling thread (CLONE_FILES) cannot tear a slot during the
    // copy, or close a socket between the copy and its reference.
    lsx::ofile_reserve(LINUX_MAX_FDS);
    {
        SpinLockGuard fg(fdt_hdr(parent->fds)->lock);
        for (int fd = 0; fd < LINUX_MAX_FDS; fd++) {
            LinuxFd* dst = &child->fds[fd];
            LinuxFd* src = &parent->fds[fd];
            dst->open = false;
            if (!src->open) continue;
            lsx::ofile_share(src);
            memcpy(dst, src, sizeof(LinuxFd));
            fd_path_retain(dst);
            // parent + child now both reference the SAME global unix-socket sd
            // (backend_fd copied verbatim). count the inherited reference so the
            // parent's standard post-fork close of the child's socketpair end
            // doesn't sever its own still-live ipc end -- the root of the firefox
            // e10s busy-spin (child replies had nowhere to land).
            if (src->type == LFD_SOCKET || src->type == LFD_PIPE) UnixSocket::Retain(dst->backend_fd);
            // same aliasing story for af_inet: bump the bridge refcount so
            // either side's close doesn't tear down the shared stack socket.
            //
            else if (src->type == LFD_INET) LinuxNetBridge::Retain(dst->backend_fd);
            else if (src->type == LFD_NETLINK) lsnet::Retain(dst->backend_fd);
            else if (lfd_is_pty(src)) pty_fd_retain(dst);
            else if (src->type == LFD_DRM || src->type == LFD_DMABUF || src->type == LFD_SYNCFILE) { if (!DriDev::Retain(dst)) dst->open = false; }   // no reference, no fd in the child
            else if (src->type == LFD_V4L) VideoDev::Retain(dst);
            else if (src->type == LFD_KCAST) KCast::Retain(dst);
            else event_fd_retain(dst);
            if (!dst->open) { lsx::ofile_release(dst->ofile); dst->ofile = 0; }
        }
    }
    // the child's private copy. No lock is needed here.
    for (int fd = 0; fd < LINUX_MAX_FDS; fd++) {
        LinuxFd* dst = &child->fds[fd];
        if (!dst->open) continue;
        const LinuxFd* src = dst;

        // epoll, eventfd, timerfd and signalfd live in global kernel slots. a plain fork copy
        // made the child's close free the parent's slot, so inherited descriptors stub the
        // close, and the slots are now refcounted.
        if (src->type == LFD_EPOLL || src->type == LFD_EVENTFD ||
            src->type == LFD_TIMERFD || src->type == LFD_SIGNALFD) continue;

        if (src->type == LFD_KVFS) {
            // fork shares the open file description, so parent and child share one file offset.
            // Reopening the file and seeking to a copy would make every child write from byte zero, so the
            // handle is shared and refcounted.
            if (src->backend_fd < 0) continue;
            kvfs_retain(src->backend_fd);
            dst->backend_fd = src->backend_fd;
            continue;
        }

        if (src->type == LFD_EXT4) {
            // same shared open-description rule as kvfs above. a directory whose
            // handle cannot be shared stays path-only.
            if (src->backend_fd < 0) continue;
            ext4_retain(src->backend_fd);
            dst->backend_fd = src->backend_fd;
        }
    }
}
}  // namespace lsx
namespace {

// probe a kernel-side write destination against every parked thread's fingerprinted
// yield-return page. a hit that is not the current thread writing its own stack shows
// the corruption channel; cap the logs at 12.
static inline void idwrite_probe(uint64_t phys, uint64_t user_addr, int site) {
    // a walk over all tasks for every word the kernel writes: only for the hunt it was made for
    static int s_on = -1;
    if (s_on < 0) s_on = ls_boot_flag("kurono.idwrite=1") ? 1 : 0;
    if (!s_on) return;
    Process* hit = Scheduler::PhysIsParkedYieldStack(phys);
    if (!hit || hit == Scheduler::GetCurrentProcess() || hit->on_cpu) return;
    static uint32_t s_idw_logs = 0;
    if (s_idw_logs >= 12) return;
    s_idw_logs++;
    SerialLogger::Log("[IDWRITE] site=");
    SerialLogger::LogDec(site);
    SerialLogger::Log(" victim=");
    SerialLogger::LogDec((int)hit->pid);
    SerialLogger::Log(" va=");
    SerialLogger::LogHex64(user_addr);
    SerialLogger::Log(" phys=");
    SerialLogger::LogHex64(phys);
    SerialLogger::Log("\r\n");
}

// a fork-style clone()'s CHILD_SETTID / CHILD_CLEARTID request, handed to
// sys_fork on the same cpu within one syscall (side table, not Process). bit 0 =
// settid, bit 1 = cleartid.
}  // split: exported below
namespace lsx {
uint64_t g_fork_ctid[SMP_MAX_CPUS] = {};
}  // namespace lsx
namespace {
}  // split: exported below
namespace lsx {
uint8_t  g_fork_ctid_mode[SMP_MAX_CPUS] = {};
}  // namespace lsx
namespace {


}  // split: exported below
namespace lsx {
bool write_user_u32(Process* proc, uint64_t user_addr, uint32_t value) {
    if (!proc || !proc->is_user() || !user_addr) return false;
    if ((user_addr & 0xFFFULL) > PAGE_SIZE - sizeof(uint32_t)) return false;
    // the target may belong to another task whose address space an off-kls
    // reaper is destroying. the reaper clears address_space (release) BEFORE it
    // takes the mm stripe and frees the tables, so: load, take the stripe,
    // revalidate. a mismatch means the space went away under us -> refuse
    // instead of walking freed page tables. (sig-map B1 class)
    uint64_t as = __atomic_load_n(&proc->address_space.v, __ATOMIC_ACQUIRE);
    if (!as) return false;
    // the pte check, the COW privatise and the phys store must be one mm section, or an
    // elided munmap wedges between them and writes stray.
    MmUserScope _um(as);
    if (__atomic_load_n(&proc->address_space.v, __ATOMIC_ACQUIRE) != as) return false;
    // A killed sibling thread keeps the shared root until its own reap, while the leader's reap, or an
    // exec by another thread, has already freed the tables. The kill stores Terminated before any
    // destroy takes this stripe, so a dead target is refused here, with a wait status for a thread the
    // group kill already ended.
    if (__atomic_load_n(&proc->reaped, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&proc->state.v, __ATOMIC_ACQUIRE) == Process_Terminated) return false;

    // the store below goes through the physical alias, which CR0.WP cannot
    // stop: respect the pte. a cow page (still shared after fork) is privatised
    // first, like sig_write_user does, or the value lands in the frame the other
    // process shares (wait status, ctid/tid words, FIONREAD). a read-only page
    // is refused, like linux's -EFAULT.
    {
        uint64_t fl = KernelVMM::QueryPageFlagsInAddressSpace(as, user_addr & ~0xFFFULL);
        if (!(fl & PTE_PRESENT) || !(fl & PTE_USER)) return false;
        if (fl & PTE_COW) {
            if (!proc_ensure_user_page(proc, nullptr, user_addr)) return false;
        } else if (!(fl & PTE_WRITABLE)) {
            return false;
        }
    }

    uint64_t phys = KernelVMM::QueryMappingInAddressSpace(as, user_addr);
    if (!phys) return false;

    idwrite_probe(phys, user_addr, 1);
    *(uint32_t*)PMM::PhysToVirt(phys) = value;
    return true;
}
}  // namespace lsx
namespace {

// read a 32-bit word from a user address via the task's own address space so
// the value is valid even if a different cr3 is active. used by futex to test
// *uaddr == val without trusting the currently-loaded address space.
static bool read_user_u32(Process* proc, uint64_t user_addr, uint32_t* out) {
    if (!proc || !proc->is_user() || !user_addr || !out) return false;
    if ((user_addr & 0xFFFULL) > PAGE_SIZE - sizeof(uint32_t)) return false;

    if (!(KernelVMM::QueryPageFlagsInAddressSpace(proc->address_space, user_addr & ~0xFFFULL) & PTE_USER)) return false;
    uint64_t phys = KernelVMM::QueryMappingInAddressSpace(proc->address_space, user_addr);
    if (!phys) return false;

    *out = *(const uint32_t*)PMM::PhysToVirt(phys);
    return true;
}

// atomic read-modify-write of a user futex word, through the frame behind it. op: same pte rules as write_user_u32.
static bool futex_rmw_user(Process* proc, uint64_t addr, uint32_t op, uint32_t arg, uint32_t* old) {
    if (!proc || !proc->is_user() || !addr || (addr & 3)) return false;
    uint64_t as = __atomic_load_n(&proc->address_space.v, __ATOMIC_ACQUIRE);
    if (!as) return false;
    MmUserScope _um(as);
    if (__atomic_load_n(&proc->address_space.v, __ATOMIC_ACQUIRE) != as) return false;
    uint64_t fl = KernelVMM::QueryPageFlagsInAddressSpace(as, addr & ~0xFFFULL);
    if (!(fl & PTE_PRESENT) || !(fl & PTE_USER)) return false;
    if (fl & PTE_COW) { if (!proc_ensure_user_page(proc, nullptr, addr)) return false; }
    else if (!(fl & PTE_WRITABLE)) return false;
    uint64_t phys = KernelVMM::QueryMappingInAddressSpace(as, addr);
    if (!phys) return false;
    uint32_t* w = (uint32_t*)PMM::PhysToVirt(phys);
    uint32_t cur = __atomic_load_n(w, __ATOMIC_SEQ_CST), next;
    do {
        switch (op) {
            case 0: next = arg; break;
            case 1: next = cur + arg; break;
            case 2: next = cur | arg; break;
            case 3: next = cur & ~arg; break;
            case 4: next = cur ^ arg; break;
            default: next = (cur & 0x3FFFFFFFu) == arg ? (cur & 0x80000000u) | 0x40000000u : cur; break;
        }
    } while (!__atomic_compare_exchange_n(w, &cur, next, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    if (old) *old = cur;
    return true;
}

// read a 64-bit user word as two page-checked u32 halves.
static bool read_user_u64(Process* proc, uint64_t addr, uint64_t* out) {
    uint32_t lo, hi;
    if (!read_user_u32(proc, addr, &lo)) return false;
    if (!read_user_u32(proc, addr + 4, &hi)) return false;
    *out = ((uint64_t)hi << 32) | lo;
    return true;
}

// copy a NUL-terminated user string into kbuf (bounded). returns length, or -1
// if a page in the string isn't mapped. walks page-by-page via the process
// page tables (low phys is identity-mapped, so phys == kernel ptr).
static int read_user_str(Process* proc, uint64_t addr, char* kbuf, int max) {
    if (!proc || !addr || !kbuf || max <= 0) return -1;
    uint64_t cur_page = ~0ULL, cur_phys = 0;
    int i = 0;
    for (; i < max - 1; i++) {
        uint64_t a  = addr + (uint64_t)i;
        uint64_t pg = a & ~0xFFFULL;
        if (pg != cur_page) {
            cur_phys = KernelVMM::QueryMappingInAddressSpace(proc->address_space, pg);
            if (!cur_phys) return -1;
            cur_page = pg;
        }
        char c = *(const char*)PMM::PhysToVirt((cur_phys & ~0xFFFULL) + (a & 0xFFFULL));   // direct map
        kbuf[i] = c;
        if (!c) return i;
    }
    kbuf[i] = 0;
    return i;
}

}  // split: exported below
namespace lsx {
// execve's argument and environment vectors, with linux's limits: 128 kb for one string,
// a quarter of the 8 mb stack for all of them. a vector that does not fit is refused,
// never cut: a cut one made rm and git add skip files with no error.
namespace {
constexpr uint64_t EXEC_STRLEN_MAX = 131072;
constexpr uint64_t EXEC_ARGS_MAX   = 2u << 20;

// length of a user string, -14 unreadable, -7 too long for one argument
int64_t exec_strlen(uint64_t s) {
    char chunk[256];
    uint64_t len = 0;
    for (;;) {
        int64_t n = UAccess::StrNCopyFromUser(chunk, s + len, sizeof(chunk));
        if (n < 0) return -14;
        len += (uint64_t)n;
        if (len >= EXEC_STRLEN_MAX) return -7;
        if (n < (int64_t)sizeof(chunk) - 1) return (int64_t)len;
    }
}
int exec_ptr(uint64_t arr, int i, int psize, uint64_t* out) {
    *out = 0;
    return UAccess::CopyFromUser(out, arr + (uint64_t)i * (uint64_t)psize, (uint64_t)psize) != 0 ? -14 : 0;
}
}  // namespace

void exec_args_free(ExecArgs* a) {
    if (a->strs) KernelHeap::Free(a->strs);
    if (a->av) KernelHeap::Free((void*)a->av);
    if (a->ev) KernelHeap::Free((void*)a->ev);
    a->strs = nullptr; a->av = a->ev = nullptr;
}

// pre/npre replace argv[0] (a #! script). psize: 8, or 4 for an i386 caller.
// ev has EXEC_ENV_SPARE free slots behind envc for the launchers that add to it.
// 0, -14, -7 (E2BIG) or -12. reads the caller's own, active address space.
int exec_args_collect(uint64_t argv_u, uint64_t envp_u, int psize,
                      const char* const* pre, int npre, ExecArgs* a) {
    a->strs = nullptr; a->av = a->ev = nullptr; a->argc = a->envc = 0;
    const uint64_t vec[2] = { argv_u, envp_u };
    int count[2] = { 0, 0 };
    uint64_t bytes = 0, total = 0;
    for (int k = 0; k < npre; k++) {
        uint64_t n = 0; while (pre[k][n]) n++;
        bytes += n + 1; total += n + 1 + 8;
    }
    for (int v = 0; v < 2; v++) {
        for (int i = 0; vec[v]; i++) {
            uint64_t p;
            if (exec_ptr(vec[v], i, psize, &p)) return -14;
            if (!p) break;
            int64_t len = exec_strlen(p);
            if (len < 0) return (int)len;
            total += (uint64_t)len + 1 + 8;
            if (total > EXEC_ARGS_MAX) return -7;
            if (!(v == 0 && i == 0 && npre)) bytes += (uint64_t)len + 1;
            count[v] = i + 1;
        }
    }
    a->strs = (char*)KernelHeap::Alloc((uint32_t)(bytes + 1));
    a->av = (const char**)KernelHeap::Alloc((uint32_t)((count[0] + npre + 1) * sizeof(char*)));
    a->ev = (const char**)KernelHeap::Alloc((uint32_t)((count[1] + EXEC_ENV_SPARE + 1) * sizeof(char*)));
    if (!a->strs || !a->av || !a->ev) { exec_args_free(a); return -12; }
    char* out = a->strs;
    uint64_t left = bytes + 1;
    for (int k = 0; k < npre; k++) {
        a->av[a->argc++] = out;
        for (const char* s = pre[k]; ; s++) { *out++ = *s; left--; if (!*s) break; }
    }
    for (int v = 0; v < 2; v++) {
        for (int i = (v == 0 && npre) ? 1 : 0; i < count[v]; i++) {
            uint64_t p;
            int64_t n = -1;
            if (left > 1 && !exec_ptr(vec[v], i, psize, &p) && p) n = UAccess::StrNCopyFromUser(out, p, left);
            // a sibling thread changed a string after it was measured.
            if (n < 0 || (uint64_t)n >= left - 1) { exec_args_free(a); return n < 0 ? -14 : -7; }
            if (v == 0) a->av[a->argc++] = out; else a->ev[a->envc++] = out;
            out += n + 1; left -= (uint64_t)n + 1;
        }
    }
    a->av[a->argc] = nullptr;
    a->ev[a->envc] = nullptr;
    return 0;
}
}  // namespace lsx
namespace {

}
namespace lsx {
// threads share one address space, but each process has its own region table. the
// regions live on the thread-group leader, so resolve to that leader before looking
// them up.
Process* region_owner(Process* p) {
    // only walk up while the parent shares this task's address space: the
    // regions describe an address space, so a posix_spawn child (a CLONE_VM
    // "thread") that has exec'd into its own space owns its own table. without
    // that stop its image landed in the parent's table and musl's RELRO
    // mprotect found nothing (glxtest: "RELRO protection failed").
    int guard = 0;
    while (p && p->is_thread() && p->parent &&
           p->parent->address_space == p->address_space && guard++ < 64)
        p = p->parent;
    return p;
}
}
namespace {

static void ff_dump_ff_waiters(uint64_t as);     // defined after the futex globals
// a cheap periodic sampler of what a frozen firefox waits on. without kurono.ffsnap it
// prints a thread state line every 10 seconds and full snapshots at 30 and 90 seconds,
// then every 180.
static void ff_auto_state_tick() {
    static int s_hv = -1;
    if (s_hv < 0) s_hv = CPUDetect::IsHypervisor() ? 1 : 0;
    if (s_hv) return;
    static uint64_t s_next = 0;
    uint64_t now = Timer::GetRealMs64();
    if (now < s_next) return;
    s_next = now + 10000;
    uint64_t as = 0; uint32_t best = 0; Process* lead = nullptr; int guard = 0;
    for (Process* q = Scheduler::ready_queue; q && guard < 2048; q = q->next, guard++) {
        if (!q->is_user() || q->is_thread() || q->reaped) continue;
        const char* n = q->name;
        if (n[0]=='f'&&n[1]=='i'&&n[2]=='r'&&n[3]=='e'&&n[4]=='f'&&n[5]=='o'&&n[6]=='x'&&n[7]==0 &&
            q->pid >= best) { best = q->pid; as = q->address_space; lead = q; }
    }
    if (!as || !lead) return;
    static uint64_t s_as = 0, s_born = 0; static int s_dumps = 0; static uint64_t s_dump_at = 0;
    if (as != s_as) { s_as = as; s_born = now; s_dumps = 0; s_dump_at = now + 30000; }
    int st[5] = {0, 0, 0, 0, 0}, nthr = 0; guard = 0;
    for (Process* q = Scheduler::ready_queue; q && guard < 2048; q = q->next, guard++) {
        if (!q->is_user() || q->address_space != as) continue;
        nthr++;
        int k = (int)q->state; if (k < 0 || k > 4) k = 4;
        st[k]++;
    }
    SerialLogger::Log("[ffstate] pid="); SerialLogger::LogDec((int)lead->pid);
    SerialLogger::Log(" age_s="); SerialLogger::LogDec((int)((now - s_born) / 1000));
    SerialLogger::Log(" thr="); SerialLogger::LogDec(nthr);
    SerialLogger::Log(" ready="); SerialLogger::LogDec(st[0]);
    SerialLogger::Log(" run="); SerialLogger::LogDec(st[1]);
    SerialLogger::Log(" blk="); SerialLogger::LogDec(st[2]);
    SerialLogger::Log(" slp="); SerialLogger::LogDec(st[3]);
    SerialLogger::Log(" main st="); SerialLogger::LogDec((int)lead->state);
    SerialLogger::Log(" nr="); SerialLogger::LogDec((int)lead->user_frame.rax);
    SerialLogger::Log(" rip="); LinuxSyscall::LogSymAddr(as, lead->user_frame.rip);
    SerialLogger::Log("\r\n");
    if (s_dumps < 4 && now >= s_dump_at) {
        s_dumps++;
        s_dump_at = now + (s_dumps == 1 ? 60000 : 180000);
        LinuxSyscall::DumpThreadsSymbolized(as, "auto");
    }
}

static void ff_snap_tick() {
    // kurono.wltrace=1: one periodic wayland protocol dump at 20 s. it must not
    // sit behind the ffsnap gate below: a qemu boot has no ffsnap (the auto
    // snapshot returns at once on a hypervisor), so it never ran there.
    if (g_wltrace && Timer::GetRealMs64() > 20000) {
        static bool s_wlt_once = false;
        if (!s_wlt_once) { s_wlt_once = true; WaylandServer::DumpProtocolTrace(); }
    }
    // kurono.ffsnap=N: every N s, a symbolized snapshot of every thread of the
    // newest live firefox group (a relaunch has a new address space).
    if (!g_ffsnap_secs) { ff_auto_state_tick(); return; }
    static uint64_t s_next = 0;
    uint64_t now = Timer::GetRealMs64();
    if (now < s_next) return;
    s_next = now + (uint64_t)g_ffsnap_secs * 1000;
    uint64_t as = 0; uint32_t best = 0; int guard = 0;
    for (Process* q = Scheduler::ready_queue; q && guard < 2048; q = q->next, guard++) {
        if (!q->is_user() || q->is_thread() || q->reaped) continue;
        const char* n = q->name;
        if (n[0]=='f'&&n[1]=='i'&&n[2]=='r'&&n[3]=='e'&&n[4]=='f'&&n[5]=='o'&&n[6]=='x'&&n[7]==0 &&
            q->pid >= best) { best = q->pid; as = q->address_space; }
    }
    if (as) LinuxSyscall::DumpThreadsSymbolized(as, "periodic");
}

}  // split: exported below
namespace lsx {
void ff_meas_sample() {
    ff_snap_tick();
    if (!__atomic_load_n(&g_ff_meas_as, __ATOMIC_RELAXED)) return;
    static uint64_t s_last_ms = 0;
    uint64_t now = Timer::GetRealMs64();
    if (now - s_last_ms < (g_fftrace ? 1000u : 10000u)) return;
    s_last_ms = now;
    SerialLogger::Log("[ffcount] t="); SerialLogger::LogDec((int)now);
    {   // census: task / slot pressure (no task-list walk from this irq path):
        // capctr = the scheduler's live-task cap counter (256 max), slots = active
        // linux process slots (256 max), retire_q = exited threads waiting to
        // give their cap slot back.
        int slots = 0;
        for (int i = 0; i < LINUX_MAX_PROCS; i++) if (LinuxSyscall::GetProcess(i)) slots++;
        SerialLogger::Log(" slots="); SerialLogger::LogDec(slots);
        SerialLogger::Log(" capctr="); SerialLogger::LogDec((int)Scheduler::LiveTaskCount());
        { SerialLogger::Log(" retire_q="); SerialLogger::LogDec((int)g_retire_pending_dbg); }
    }
    SerialLogger::Log(" mmapx=");   SerialLogger::LogDec((int)g_ff_mmap_exec_calls);
    SerialLogger::Log(" memfdx=");  SerialLogger::LogDec((int)g_ff_memfd_exec_maps);
    SerialLogger::Log(" dual=");    SerialLogger::LogDec((int)g_ff_memfd_dualmaps);
    SerialLogger::Log(" mprotrx="); SerialLogger::LogDec((int)g_ff_mprot_rx_calls);
    SerialLogger::Log(" rx_pg=");   SerialLogger::LogDec((int)g_ff_mprot_rx_pages);
    SerialLogger::Log(" rx_ms=");   SerialLogger::LogDec((int)g_ff_mprot_rx_ms);
    SerialLogger::Log(" flush_ms=");SerialLogger::LogDec((int)g_ff_mprot_flush_ms);
    SerialLogger::Log(" clk=");     SerialLogger::LogDec((int)g_ff_clock_syscalls);
    // kls global serializer contention. acq counts fresh acquires, cont counts those that had
    // to spin, and spin_ms is the total wall time spent spinning.
    SerialLogger::Log(" klsacq=");  SerialLogger::LogDec((int)g_kls_acq);
    SerialLogger::Log(" klscont="); SerialLogger::LogDec((int)g_kls_contended);
    SerialLogger::Log(" klsspin_ms="); SerialLogger::LogDec((int)g_kls_spin_ms);
    // futex WAIT outcomes. Comparing blocked with spurious shows a spin that cannot block.
    SerialLogger::Log(" fw=");      SerialLogger::LogDec((int)g_ftx_wait_calls);
    SerialLogger::Log(" fblk=");    SerialLogger::LogDec((int)g_ftx_wait_blocked);
    SerialLogger::Log(" fspur=");   SerialLogger::LogDec((int)g_ftx_wait_spur);
    SerialLogger::Log(" fpark=");   SerialLogger::LogDec((int)g_ftx_wait_parked);
    SerialLogger::Log(" ppark=");   SerialLogger::LogDec((int)g_poll_parked);
    SerialLogger::Log(" spark=");   SerialLogger::LogDec((int)g_sleep_parked);
    SerialLogger::Log(" pwake=");   SerialLogger::LogDec((int)g_poll_wakes);   // poll wakeups counted so far.
    SerialLogger::Log(" feag=");    SerialLogger::LogDec((int)g_ftx_wait_eagain);
    SerialLogger::Log(" fwake=");   SerialLogger::LogDec((int)g_ftx_wake_calls);
    SerialLogger::Log(" fwoke=");   SerialLogger::LogDec((int)g_ftx_woken_total);
    // top-4 syscall nrs THIS window (rate view), then clear. names a spin-storm.
    SerialLogger::Log(" top=");
    for (int k = 0; k < 4; k++) {
        int best = -1; uint32_t bc = 0;
        for (int i = 0; i < 352; i++)
            if (g_ff_nr_hist[i] > bc) { bc = g_ff_nr_hist[i]; best = i; }
        if (best < 0 || bc == 0) break;
        if (k) SerialLogger::Log(",");
        SerialLogger::LogDec(best); SerialLogger::Log(":"); SerialLogger::LogDec((int)bc);
        g_ff_nr_hist[best] = 0;
    }
    for (int i = 0; i < 352; i++) g_ff_nr_hist[i] = 0;   // fresh window
    // poll accounting per pid this window: the 3 busiest pids as pid:entries/returns/ready/inf0/eintr.
    SerialLogger::Log(" pollstat=");
    for (int k = 0; k < 3; k++) {
        int best = -1; uint32_t bc = 0;
        for (int i = 0; i < POLLSTAT_PIDS; i++)
            if (g_ps_ent[i] > bc) { bc = g_ps_ent[i]; best = i; }
        if (best < 0) break;
        if (k) SerialLogger::Log(",");
        SerialLogger::LogDec(best); SerialLogger::Log(":");
        SerialLogger::LogDec((int)g_ps_ent[best]);  SerialLogger::Log("/");
        SerialLogger::LogDec((int)g_ps_ret[best]);  SerialLogger::Log("/");
        SerialLogger::LogDec((int)g_ps_rdy[best]);  SerialLogger::Log("/");
        SerialLogger::LogDec((int)g_ps_inf0[best]); SerialLogger::Log("/");
        SerialLogger::LogDec((int)g_ps_intr[best]);
        g_ps_ent[best] = 0;
    }
    {   // sums over everything left + clear the window
        uint32_t re = 0, rr = 0, ri = 0;
        for (int i = 0; i < POLLSTAT_PIDS; i++) { re += g_ps_ent[i]; rr += g_ps_ret[i]; ri += g_ps_inf0[i];
            g_ps_ent[i] = g_ps_ret[i] = g_ps_rdy[i] = g_ps_inf0[i] = g_ps_intr[i] = 0; }
        SerialLogger::Log(" rest="); SerialLogger::LogDec((int)re); SerialLogger::Log("/");
        SerialLogger::LogDec((int)rr); SerialLogger::Log("/"); SerialLogger::LogDec((int)ri);
    }
    // this logs spurious-wait causes and the last spinner's identity.
    SerialLogger::Log(" r=");
    SerialLogger::LogDec((int)g_ftx_spur_nouphys);  SerialLogger::Log("/");
    SerialLogger::LogDec((int)g_ftx_spur_valchg);   SerialLogger::Log("/");
    SerialLogger::LogDec((int)g_ftx_spur_qfull);    SerialLogger::Log("/");
    SerialLogger::LogDec((int)g_ftx_spur_noswitch);
    SerialLogger::Log(" tlbto="); SerialLogger::LogDec((int)SMP::TlbFlushTimeouts());
    SerialLogger::Log(" spin=");  SerialLogger::LogDec((int)g_ftx_spin_pid);
    SerialLogger::Log("@");       SerialLogger::LogHex64(g_ftx_spin_uaddr);
    // resolve the spinner's wait word to its physical address and read the live RAM value at each
    // sample. A value that never changes while the spinner retests means the unlock or signal store
    // never landed anywhere the page table can see, the lost-write wedge. A physical address that
    // changes between samples means the page is being remapped under the waiter.
    {
        uint64_t sas = __atomic_load_n(&g_ff_meas_as, __ATOMIC_RELAXED);
        uint64_t su  = g_ftx_spin_uaddr;
        if (sas && su) {
            uint64_t sp = KernelVMM::QueryMappingInAddressSpace(sas, su);
            SerialLogger::Log("p"); SerialLogger::LogHex64(sp);
            if (sp) {
                uint32_t sv = *(const volatile uint32_t*)PMM::PhysToVirt(sp);
                SerialLogger::Log("v"); SerialLogger::LogHex(sv);
            }
        }
    }
    SerialLogger::Log("\r\n");
    // wedge detector: the same spin uaddr across 15 consecutive samples once per second
    // means a lost-write wedge. dump the remap ring once so the ranges freed around that
    // window can be matched against the wedged pages, with no serial cost until it is certain.
    {
        static uint64_t s_prev_spin  = 0;
        static int      s_spin_stable = 0;
        static bool     s_ring_dumped = false;
        uint64_t su = g_ftx_spin_uaddr;
        if (su && su == s_prev_spin) s_spin_stable++;
        else { s_prev_spin = su; s_spin_stable = 0; }
        if (g_fftrace && !s_ring_dumped && s_spin_stable >= 15) {
            s_ring_dumped = true;
            SerialLogger::Log("[wedgeremap] spin@");
            SerialLogger::LogHex64(su);
            SerialLogger::Log(" ring:\r\n");
            uint32_t h = __atomic_load_n(&g_remap_head, __ATOMIC_RELAXED);
            uint32_t n = h > 512 ? 512 : h;
            for (uint32_t k = 0; k < n; k++) {
                RemapEv* e = &g_remap_ring[(h - n + k) & 511u];
                SerialLogger::Log("[rr] t=");  SerialLogger::LogDec((int)e->t_ms);
                SerialLogger::Log(" k=");      SerialLogger::LogDec((int)e->kind);
                SerialLogger::Log(" ");        SerialLogger::LogHex64(e->addr);
                SerialLogger::Log("+");        SerialLogger::LogHex64(e->len);
                SerialLogger::Log("\r\n");
            }
            ff_dump_stacks();   // full user-stack picture
        }
    }
    // late-stall stack dumps at t=60 s and t=120 s: a healthy boot paints in ~17 to 25 s,
    // so these only capture stall states of any shape, including a wait where nothing
    // spins and the spin-stable detector above never fires.
    {
        static bool s_ls60 = false, s_ls120 = false;
        if (g_fftrace && !s_ls60 && now >= 60000) {
            s_ls60 = true;
            SerialLogger::Log("[latestall] t=60s\r\n");
            ff_dump_stacks();
        }
        if (g_fftrace && !s_ls120 && now >= 120000) {
            s_ls120 = true;
            SerialLogger::Log("[latestall] t=120s\r\n");
            ff_dump_stacks();
        }
    }
    // every 5 seconds, dump each task of the firefox thread group with its pid, state,
    // sleep_ticks and on_cpu, so a stranded producer shows up by name.
    static uint64_t s_last_dump_ms = 0;
    if (g_fftrace && now - s_last_dump_ms >= 5000) {
        s_last_dump_ms = now;
        uint64_t as = __atomic_load_n(&g_ff_meas_as, __ATOMIC_RELAXED);
        SerialLogger::Log("[fftasks]");
        int shown = 0;
        for (Process* p = Scheduler::ready_queue; p && shown < 24; p = p->next) {
            if (!p->is_user() || p->address_space != as) continue;
            shown++;
            SerialLogger::Log(" ");   SerialLogger::LogDec((int)p->pid);
            SerialLogger::Log("=");   SerialLogger::Log(p->name);
            SerialLogger::Log(":s");  SerialLogger::LogDec((int)p->state);
            SerialLogger::Log("t");   SerialLogger::LogDec((int)p->sleep_ticks);
            SerialLogger::Log("c");   SerialLogger::LogDec((int)p->on_cpu);
            SerialLogger::Log(p->is_thread() ? "T" : "P");   // thread vs process
            SerialLogger::Log("u");   SerialLogger::LogDec((int)p->last_run_cpu);
            // last-SAVED user rip + save site: a rip frozen across dumps names
            // the stuck loop (symbolize vs libxul/glib); for a Running task it
            // is the last preempt-save, still a strong location signal.
            SerialLogger::Log("@");   SerialLogger::LogHex64(p->user_frame.rip);
            SerialLogger::Log("#");   SerialLogger::LogDec((int)p->last_save_site);
            // site-1 (syscall entry) frames carry the in-flight syscall NR in
            // rax - names the syscall a ring-0-stuck ap thread is inside.
            SerialLogger::Log("n");   SerialLogger::LogDec((int)p->user_frame.rax);
            // class/nice/affinity: names a SCHED_IDLE or affinity strand.
            SerialLogger::Log("y");   SerialLogger::LogDec((int)p->sched_class);
            SerialLogger::Log("i");   SerialLogger::LogDec((int)p->nice);
            SerialLogger::Log("a");   SerialLogger::LogHex((uint32_t)p->cpu_affinity);
        }
        SerialLogger::Log("\r\n");
        // active futex waiters of this AS: who is parked on WHAT (defined after
        // the futex globals; forward-declared above).
        ff_dump_ff_waiters(as);
    }
}
}  // namespace lsx
namespace {


}  // split: exported below
namespace lsx {
bool switch_to_ready_user(InterruptFrame* frame) {
    if (!frame) return false;
    futex_sweep_timeouts();  // re-ready any timed-out futex waiters before picking next
    if (!Scheduler::ScheduleNextUser(frame)) return false;

    // after the scheduler has already switched tasks, report that a switch happened.
    // returning false made a parker return into idle or resume with the other task's
    // frame. an unresolvable linux record simply runs until the next syscall.
    Process* nt = Scheduler::GetCurrentProcess();
    int next_idx = find_process_index_by_task(nt);
    if (next_idx < 0) {
        static uint32_t s_noidx = 0;
        if (s_noidx++ < 8) {
            SerialLogger::Log("[switch] picked pid=");
            SerialLogger::LogDec(nt ? (int)nt->pid : -1);
            SerialLogger::Log(" has no linux record\r\n");
        }
        // strict by default under sched=2; kurono.schedswitch=1 turns it on in
        // the old mode too, =0 turns it off under sched=2 (a/b).
        bool strict = g_switch_mode == 1 || (g_switch_mode < 0 && Scheduler::SchedV2());
        if (!strict) return false;
        // never leave this cpu's linux current on the task we switched AWAY
        // from: a null Current() is safe, the old task's record is not. the
        // entry gates re-resolve it after taking kls.
        LinuxSyscall::SetCurrent(-1);
    } else {
        LinuxSyscall::SetCurrent(next_idx);
    }
    current_frame_rewritten = true;
    return true;
}
}  // namespace lsx
namespace {

// timer-driven preemption on the PIT tick. if it interrupts ring-3 user code and another task is
// ready, save full state and load the next task. ring-0 frames and single-threaded programs are
// left alone.
static uint32_t g_preempt_ticks = 0;
static void kls_timer_preempt(InterruptFrame* frame) {
    if (!frame) return;
    // alarm()/setitimer: fire due SIGALRMs from the tick, BEFORE the ring-3
    // gate, so a thread parked or busy-waiting in ring-0 still gets its timer.
    //
    alarm_sweep();
    // BSP wedge watchdog, before the ring-3 gate so it sees ring-0 wedges. if the bsp has held
    // kls in a kernel syscall for more than 2.5 s, dump the kernel rip and thread once so the stuck
    // syscall has a name.
    if ((frame->cs & 3) == 0) {
        uint32_t c = SMP::CpuIndex();
        if (c == 0 && __atomic_load_n(&g_kls_word, __ATOMIC_RELAXED) == 1u) {
            uint64_t hs = g_kls_hold_start_ms[0];
            static bool s_bspwedge_logged = false;
            if (hs && !s_bspwedge_logged &&
                Timer::GetRealMs64() - hs > 2500) {
                s_bspwedge_logged = true;
                Process* wp = Scheduler::GetCurrentProcess();
                SerialLogger::Log("[bspwedge] kls held in ring-0 >2.5s rip=");
                SerialLogger::LogHex64(frame->rip);
                SerialLogger::Log(" pid=");
                SerialLogger::LogDec(wp ? (int)wp->pid : -1);
                SerialLogger::Log(" ");
                if (wp) SerialLogger::Log(wp->name);
                SerialLogger::Log("\r\n");
            }
        }
    }
    if ((frame->cs & 3) != 3) return;      // ring-3 user only
    if (!Userspace::IsActive()) return;
    Process* cur = Scheduler::GetCurrentProcess();
    if (!cur || !cur->is_user()) return;

    // BSP starve detector: ring-3 still runs but Schedule() has not run for over 3 s, meaning a
    // user thread is monopolizing the bsp without blocking. log the spin rip once, capped at 3.
    if (SMP::CpuIndex() == 0) {
        static int s_starve_logs = 0;
        static uint64_t s_starve_last_log = 0;
        uint64_t ls = Scheduler::LastScheduleMs();
        uint64_t nowms = Timer::GetRealMs64();
        if (ls && s_starve_logs < 3 && nowms - ls > 3000 &&
            nowms - s_starve_last_log > 5000) {
            s_starve_logs++;
            s_starve_last_log = nowms;
            SerialLogger::Log("[bspstarve] ring-3 monopolist pid=");
            SerialLogger::LogDec(cur ? (int)cur->pid : -1);
            SerialLogger::Log(" rip=");
            SerialLogger::LogHex64(frame->rip);
            SerialLogger::Log(" rsp=");
            SerialLogger::LogHex64(frame->rsp);
            SerialLogger::Log(" sched_idle_ms=");
            SerialLogger::LogDec((int)(nowms - ls));
            SerialLogger::Log("\r\n");
        }
        // emits the [ffcount] sample at about 1 Hz while firefox is alive. It throttles itself and
        // does nothing until firefox launches.
        ff_meas_sample();
    }

    // ~1 ms timeslice (every tick): firefox's startup has MANY tight ring-3
    // spin-then-park thread-handshakes that each race; maximum preemption interleaves
    // the spawned threads as often as possible so a handshake's sibling always gets cpu
    // before the window closes (the marker-delay heisenbug = exactly this). fxsave is
    // cheap vs the alternative (a wedged browser).
    ++g_preempt_ticks;

    Scheduler::SaveUserFrame(cur, frame, 3);         // capture live regs+fs+fpu; site 3 = bsp preempt
    // re-ready expired futex waiters before picking the next task. otherwise a thread spinning in
    // ring-3 never triggers a sweep and its blocked siblings stay off the run queue. this is safe
    // because the handler only runs when the PIT interrupted ring-3.
    futex_sweep_timeouts();
    if (!Scheduler::ScheduleNextUser(frame)) {
        // staying on the same thread: reload cr3 so a stale translation from a
        // sibling's munmap on another core (a missed shootdown-ipi window) is
        // bounded to one tick - mirrors ApTimerPreempt.
        uint64_t c3;
        __asm__ __volatile__("mov %%cr3, %0" : "=r"(c3));
        __asm__ __volatile__("mov %0, %%cr3" : : "r"(c3) : "memory");
        return; // nothing else ready
    }
    // irq0 (isr_common, no swapgs): fix up the resumed thread's gs base.
    Scheduler::FixupGsAfterIsrSwitch();

    int next_idx = find_process_index_by_task(Scheduler::GetCurrentProcess());
    if (next_idx >= 0) LinuxSyscall::SetCurrent(next_idx);
}

// release a dead thread's LinuxProcess slot when its group leader is reaped, and detach each from
// the shared fd table first. otherwise killed threads fill the 256-slot table. FUTEX_REPOLL_MS
// is 8: an infinite wait is re-polled every 8 ms so a lost wake self-heals; that is short enough
// for the browser's futex handshakes.
constexpr uint64_t FUTEX_REPOLL_MS = 8;   // re-check period for a lost futex wake. 40 ms stalled more boots.
// when the next parked waiter is due, at most one look late. under g_futex_lock, read without.
static volatile uint64_t g_ftx_due = 0;
static inline void ftx_due_by(uint64_t ms) { if (ms < g_ftx_due) __atomic_store_n(&g_ftx_due, ms, __ATOMIC_RELEASE); }
// all quiet waiters are looked at together, every 8 ms, and not each at its own time
static inline uint64_t ftx_next_look(uint64_t now) { return g_ftx_by_due ? ((now + 3) | 7) + 1 : now + FUTEX_REPOLL_MS; }

// posix byte-range locks, keyed by file path, range and owner. the old stub granted F_SETLK,
// so two sqlite connections could both hold exclusive wal locks and fail with SQLITE_PROTOCOL.
// the lock owner is the thread-group leader, so threads share locks and processes conflict.
}  // split: exported below
namespace lsx {
KFileLock g_file_locks[KFILE_LOCK_SLOTS];
}  // namespace lsx
namespace {
}  // split: exported below
namespace lsx {
Spinlock  g_flock_lock;
}  // namespace lsx
namespace {

}  // split: exported below
namespace lsx {
uint64_t flock_path_hash(const char* s) {
    uint64_t h = 1469598103934665603ull;              // fnv-1a
    if (s) while (*s) { h ^= (uint8_t)*s++; h *= 1099511628211ull; }
    return h;
}
}  // namespace lsx
namespace {

// drop every lock an owner holds on a path on close, as posix requires. if a process dies without
// close(), treat it as released once no live task holds its fd table. killed threads keep slots,
// a slot alone is not proof of life.
static bool flock_owner_alive(const KFileLock* L) {
    if (!L->owner_fds) return true;
    for (int q = 0; q < LINUX_MAX_PROCS; q++) {
        const LinuxProcess* lp = LinuxSyscall::GetProcess(q);
        if (!lp || lp->exited || lp->fds != L->owner_fds) continue;
        Process* t = lp->task;
        if (!t) return true;   // a task-less slot is mid setup or exit: be conservative
        if (t->state != Process_Terminated && !t->reaped) return true;
    }
    return false;
}

// item 6: the fd table `fds` is being freed: drop every lock keyed by it.
}  // split: exported below
namespace lsx {
void flock_release_table(const LinuxFd* fds) {
    SpinLockGuard g(g_flock_lock);
    for (int i = 0; i < KFILE_LOCK_SLOTS; i++) {
        KFileLock* L = &g_file_locks[i];
        if (L->active && L->owner_fds == fds) L->active = false;
    }
}
}  // namespace lsx
namespace {

}  // split: exported below
namespace lsx {
void flock_drop(Process* owner, uint64_t path_hash) {
    SpinLockGuard g(g_flock_lock);
    for (int i = 0; i < KFILE_LOCK_SLOTS; i++) {
        KFileLock* L = &g_file_locks[i];
        if (L->active && L->owner == owner && L->path_hash == path_hash)
            L->active = false;
    }
}
// caller holds g_flock_lock. add a piece of an owner's lock range.
static void flock_add_locked(int16_t type, uint64_t ph, uint64_t st, uint64_t en,
                             Process* owner, const LinuxFd* fds) {
    for (int i = 0; i < KFILE_LOCK_SLOTS; i++) {
        KFileLock* L = &g_file_locks[i];
        if (L->active) continue;
        L->active = true; L->type = type;
        L->path_hash = ph; L->start = st; L->end = en;
        L->owner = owner; L->owner_fds = fds;
        return;
    }
}
// caller holds g_flock_lock. are there slots for what is left of owner's locks around [st,en) and `more`?
// asked before anything is changed: without room the call fails and the locks stay as they are
static bool flock_room_locked(Process* owner, uint64_t ph, uint64_t st, uint64_t en, int more) {
    int have = 0, need = more;
    for (int i = 0; i < KFILE_LOCK_SLOTS; i++) {
        const KFileLock* L = &g_file_locks[i];
        if (!L->active) { have++; continue; }
        if (L->owner != owner || L->path_hash != ph || L->start >= en || L->end <= st) continue;
        have++;
        need += (L->start < st) + (L->end > en);
    }
    return need <= have;
}
// caller holds g_flock_lock. remove [st,en) from owner's locks on this path,
// keeping the parts before st and after en as separate locks (posix).
static void flock_clear_range_locked(Process* owner, uint64_t ph, uint64_t st, uint64_t en) {
    for (int i = 0; i < KFILE_LOCK_SLOTS; i++) {
        KFileLock* L = &g_file_locks[i];
        if (!L->active || L->owner != owner || L->path_hash != ph) continue;
        if (L->start >= en || L->end <= st) continue;
        const int16_t ty = L->type;
        const uint64_t os = L->start, oe = L->end;
        const LinuxFd* fds = L->owner_fds;
        L->active = false;   // its slot takes the first piece, flock_room_locked has seen to the other
        if (os < st) flock_add_locked(ty, ph, os, st, owner, fds);
        if (oe > en) flock_add_locked(ty, ph, en, oe, owner, fds);
    }
}
}  // namespace lsx
namespace {
// NON-static + the table NON-static below so gdb can resolve the type +
// the array by name (file-statics get no DWARF entry in this -g build) to dump the
// full live futex wait-graph while chasing the firefox startup deadlock.
constexpr uint64_t FUTEX_FALLBACK_MS = 500;   // safety-net spurious wake for NON-parker value-unchanged waiters only (parkers are spared - see the sweep); 500ms heals a lost notify fast without touching crossbeam
}  // split: exported below
namespace lsx {
int g_ftx_hi = 0;
FutexWaiter g_futex_waiters[FUTEX_MAX_WAITERS];  // non-static: gdb-visible for wait-graph dump
}  // namespace lsx
namespace {

// futex telemetry - this failure surface was completely invisible before: a
// full queue silently returned spurious 0 (a hot ring-3 spin = the crossbeam
// uaf cadence), dead tasks' slots re-parked forever, and a wedged waiter had no
// serial signature at all. counters only; the sweep emits the one-shot lines
// OUTSIDE the queue lock.
static uint32_t g_ftx_hw = 0;            // high-water of concurrently active waiters
static uint32_t g_ftx_overflow = 0;      // enqueues refused: queue full
static uint32_t g_ftx_dead_retired = 0;  // slots retired: task died while parked
static uint32_t g_ftx_wedge_lines = 0;   // [ftxwedge] dumps emitted (capped)

// atomically move a task from Blocked to Ready. the wake path and scheduler use different locks,
// wake that just read Blocked could consume a task the scheduler already picked. the CAS only
// succeeds while the task is still Blocked, and returns whether it worked.
}  // split: exported below
namespace lsx {
bool wake_blocked_to_ready(Process* t) {
    if (!t) return false;
    int expect = (int)Process_Blocked;
    bool ok = __atomic_compare_exchange_n((int*)&t->state, &expect,
                                          (int)Process_Ready, false,
                                          __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    if (ok) { Scheduler::RunMark(t); Scheduler::NormalizeWakeVruntime(t); Scheduler::NoteWakeNext(t); }   // mark the wake, then clamp its vruntime and note the hand-off.
    return ok;
}
}  // namespace lsx
namespace {

// claim a blocked waiter as Running, a state the picker skips. write the futex return
// value into its saved frame, then publish Ready. otherwise another core could see Ready
// and resume it before rax was written, so the thread would return a stale value.
}
namespace lsx {
bool g_wake_race = false;
static inline uint64_t rdtsc_now64() { uint32_t a, d; __asm__ volatile("rdtsc" : "=a"(a), "=d"(d)); return ((uint64_t)d << 32) | a; }
static void wake_race_hold(uint64_t tsc) { const uint64_t e = rdtsc_now64() + tsc; while (rdtsc_now64() < e) __asm__ volatile("pause"); }
bool wake_blocked_claim(Process* t) {
    if (!t) return false;
    int expect = (int)Process_Blocked;
    if (!__atomic_compare_exchange_n((int*)&t->state, &expect,
                                     (int)Process_Running, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return false;
    Scheduler::RunMark(t);
    return true;
}
}
namespace lsx {
void wake_publish_ready(Process* t) {
    if (!t) return;
    Scheduler::NormalizeWakeVruntime(t);   // clamp the wake vruntime before the thread becomes pickable.
    // kurono.wakerace=1, test only: hold the window open so that an exit falls into it
    if (__builtin_expect(g_wake_race, 0)) wake_race_hold(Timer::TscPerMs() / 4);
    // a group kill can land between the claim and here, and the plain store took its mark away
    // again: the dead thread was handed to a cpu 10 ms later, when its address space was gone,
    // and loading that cr3 reset the machine. claimed is Running, so only that may turn Ready.
    int claimed = (int)Process_Running;
    if (!g_keep_dead) __atomic_store_n((int*)&t->state, (int)Process_Ready, __ATOMIC_RELEASE);
    else if (!__atomic_compare_exchange_n((int*)&t->state, &claimed, (int)Process_Ready, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) &&
             claimed == (int)Process_Terminated) return;
    Scheduler::RunMark(t);
    // not Running and not dead: the task was still on its way into the park and its own cpu made it
    // Ready. it needs the kick below all the same, or it sits there until the next 10 ms tick.
    Scheduler::NoteWakeNext(t);             // a directed hand-off to the woken thread.
}
}
namespace {

// diagnostic that lists this address space's active futex waiters, with pid, uaddr and the
// expected value. The read is racy and unlocked, and the values only feed a serial line.
}  // split: exported below
namespace lsx {
void ff_dump_waiters_impl(uint64_t as, int maxn);
}  // namespace lsx
namespace {
static void ff_dump_ff_waiters(uint64_t as) {
    if (!g_fftrace) return;   // uart output is slow, so trace only when fftrace is on.
    ff_dump_waiters_impl(as, 10);
}
// kurono.usnap uses this for every address space, without fftrace
}  // split: exported below
namespace lsx {
void ff_dump_waiters_impl(uint64_t as, int maxn) {
    SerialLogger::Log("[ffwait]");
    for (int i = 0, wn = 0; i < lsx::g_ftx_hi && wn < maxn; i++) {
        FutexWaiter* w = &g_futex_waiters[i];
        if (!w->active || !w->task) continue;
        if (w->addr_space != as) continue;
        wn++;
        SerialLogger::Log(" ");  SerialLogger::LogDec((int)w->task->pid);
        SerialLogger::Log("@");  SerialLogger::LogHex64((uint64_t)w->uaddr);
        SerialLogger::Log("e");  SerialLogger::LogHex(w->expected_val);
        // fresh-walked phys and live value, so a never-changing ram word or a phys that
        // shifts between dumps is directly visible.
        uint64_t wp = KernelVMM::QueryMappingInAddressSpace(w->addr_space, w->uaddr);
        SerialLogger::Log("p");  SerialLogger::LogHex64(wp);
        if (wp) {
            SerialLogger::Log("v"); SerialLogger::LogHex(*(const volatile uint32_t*)(uintptr_t)wp);
        }
    }
    SerialLogger::Log("\r\n");
}
}  // namespace lsx
namespace {

// translate a user futex VA to a stable cross-process key: the physical
// page|offset backing it. two processes that MAP_SHARED the same object see the
// same word at the same physical address, so keying on phys lets a shared futex
// wake across address spaces. returns 0 if the page isn't mapped (the caller
// then falls back to matching on the address_space+uaddr key).
}  // split: exported below
namespace lsx {
uint64_t futex_phys_key(Process* task, uintptr_t uaddr) {
    if (!task) return 0;
    // the walk is under the target address space's mm lock so an elided unmap cannot remove the page
    // table or recycle the frame. the caller's later load of phys is safe; cleared frames are
    // quarantined until a flush completes.
    bool mmh = lsx::mm_lock_as(task->address_space);
    uint64_t key = KernelVMM::QueryMappingInAddressSpace(task->address_space, uaddr);
    if (mmh) lsx::mm_unlock_as(task->address_space);
    return key;
}
}  // namespace lsx
namespace {

// block the current task on (address_space, uaddr) and yield to another ready
// user task by rewriting the int 0x80 trap frame (same mechanism as waitpid).
// returns true if the task was enqueued AND successfully descheduled.
// futex code. if firefox freezes after u touched this, its ur fault not firefox's
static bool futex_enqueue_and_block(Process* task, uintptr_t uaddr,
                                    uint32_t expected_val, uint32_t bitset,
                                    uint64_t deadline_ms) {
    if (!task || !current_syscall_frame) return false;
    if (__builtin_expect(g_wake_race, 0)) wake_race_hold(Timer::TscPerMs() * 3);   // kurono.wakerace=1: a kill lands before the park
    // a poll-style wait that ended without dropping its registration would wake this
    // futex wait early and strand its slot.
    poll_unregister(task);

    // never block a futex truly forever: convert an infinite wait (deadline 0) into a
    // periodic re-poll so a lost/missed FUTEX_WAKE self-heals (see FUTEX_REPOLL_MS).
    // on its sweep a repoll waiter is released with a spurious wake (rax=0), so the
    // caller just re-tests *uaddr in ring-3 and re-waits.
    bool repoll = false;
    if (deadline_ms == 0) {
        deadline_ms = Timer::GetRealMs64() + FUTEX_REPOLL_MS;
        repoll = true;
    }
    // resolve the futex word's physical key and address before the queue lock, so the page walk
    // never runs under a spinlock a waker holds. the pre-resolved address lets the atomic section
    // read the word with one load.
    bool fx_mmh = lsx::mm_lock_as(task->address_space);
    uint64_t pkey  = futex_phys_key(task, uaddr);
    uint64_t uphys = KernelVMM::QueryMappingInAddressSpace(task->address_space, uaddr);
    if (fx_mmh) lsx::mm_unlock_as(task->address_space);

    int slot = -1;   // enqueue happens atomically with the value-check below

    // value check, enqueue and block commit happen under g_futex_lock. a waker changes *uaddr then
    // takes the same lock, so either we see the new value and do not block, or the waker sees us
    // enqueued and blocked. there is no window where a waiter is enqueued but still Running.
    if (!uphys) {
        g_ftx_spur_nouphys++;                      // spurious wake, the word had no physical address.
        g_ftx_spin_pid = task->pid; g_ftx_spin_uaddr = (uint64_t)uaddr;
        return false;   // uaddr not mapped -> spurious, re-test in ring-3
    }
    {
        SpinLockGuard fg(g_futex_lock);
        // single load via the pre-resolved phys - NO page-table walk under the
        // lock (see the resolve above).
        uint32_t curval = *(const volatile uint32_t*)PMM::PhysToVirt(uphys);
        if (curval != expected_val) {
            g_ftx_spur_valchg++;                   // spurious wake, the word's value had changed.
            return false;   // *uaddr changed (a wake raced in)
        }
        // a signal posted since the caller looked: its release found no waiter yet, and
        // one parked now would sleep on with it. the poster sets the bit before it takes
        // this lock, so one of the two sees the other.
        {
            LinuxProcess* lp = LinuxSyscall::Current();
            if (g_futex_sig && lp && lp->task == task &&
                (__atomic_load_n(&lp->sig_pending, __ATOMIC_ACQUIRE) &
                 ~__atomic_load_n(&lp->sig_blocked, __ATOMIC_ACQUIRE))) return false;
        }
        int act = 0;
        const int fcap = (int)Limits::Cap(Limits::FUTEX);
        for (int i = 0; i < fcap && (i < lsx::g_ftx_hi || slot < 0); i++) {
            if (g_futex_waiters[i].active && g_futex_waiters[i].task == task) {   // one wait per thread
                g_futex_waiters[i].active = false;
                g_futex_waiters[i].task   = nullptr;
            }
            if (!g_futex_waiters[i].active) { if (slot < 0) slot = i; }
            else act++;
        }
        if (slot < 0) {
            // queue full - the caller gets a spurious 0 and hot-spins re-testing
            // in ring-3 (the crossbeam-race cadence). count it; the sweep logs a
            // one-shot [ftxfull] outside this lock.
            g_ftx_overflow++;
            Limits::Full(Limits::FUTEX);
            g_ftx_spur_qfull++;                    // spurious wake, the wait queue was full.
            return false;
        }
        if ((uint32_t)(act + 1) > g_ftx_hw) g_ftx_hw = (uint32_t)(act + 1);
        if (slot >= lsx::g_ftx_hi) lsx::g_ftx_hi = slot + 1;
        Limits::Used(Limits::FUTEX, (uint32_t)slot + 1);
        g_futex_waiters[slot].task       = task;
        g_futex_waiters[slot].addr_space = task->address_space;
        g_futex_waiters[slot].uaddr      = uaddr;
        g_futex_waiters[slot].phys_key   = pkey;
        g_futex_waiters[slot].bitset     = bitset ? bitset : 0xFFFFFFFFu;
        g_futex_waiters[slot].deadline_ms= deadline_ms;
        if (deadline_ms) ftx_due_by(deadline_ms);
        g_futex_waiters[slot].repoll     = repoll;
        g_futex_waiters[slot].uphys      = uphys;          // for the silent re-poll
        g_futex_waiters[slot].expected_val = expected_val; // re-check value
        g_futex_waiters[slot].fallback_ms = (repoll ? Timer::GetRealMs64() + FUTEX_FALLBACK_MS : 0);
        g_futex_waiters[slot].park_ms    = Timer::GetRealMs64();  // wedge telemetry
        g_futex_waiters[slot].wedged     = false;
        g_futex_waiters[slot].rip        = task->user_frame.rip;
        g_futex_waiters[slot].rsp        = task->user_frame.rsp;
        g_futex_waiters[slot].active     = true;
        // commit the blocked state WHILE STILL HOLDING THE LOCK, so the instant a
        // waker can see us in the queue we are already Blocked (never Running).
        // single-owner: the state write ALSO nests g_sched_lock so the scheduler
        // never reads a half-written state from the futex domain.
        uint64_t sf; Scheduler::StateLock(&sf);
        Scheduler::SetLiveState(task, Process_Blocked);
        Scheduler::StateUnlock(sf);
        task->user_frame.rax = 0;
    }

    // parked-stack canary (stray-writer hunt): snapshot the parker's stack
    // right above its saved rsp; LoadUserFrame verifies it on resume. PARKERS
    // ONLY - a musl condvar waiter's on-stack node is legitimately written by
    // siblings (the relay), which would false-positive.
    if (expected_val == 0xFFFFFFFFu) Scheduler::CaptureStackCanary(task);

    if (!switch_to_ready_user(current_syscall_frame)) {
        // with kls-exempt futex, all cores can sit in WAIT so nobody blocks and every WAIT is spurious.
        // threads livelock. on an AP running a sibling thread, park it and return to the AP dispatch
        // loop; the BSP and group leaders keep the old fallback.
        if (SMP::CpuIndex() != 0 && Scheduler::ApResumable(task)) {
            // commit the park only if still enqueued and Blocked. a sweep or remote wake may already
            // have released it, and parking then would strand it off every queue.
            bool park_ok = false;
            {
                SpinLockGuard fg(g_futex_lock);
                if (g_futex_waiters[slot].active && g_futex_waiters[slot].task == task) {
                    uint64_t sf; Scheduler::StateLock(&sf);
                    if (__atomic_load_n((int*)&task->state, __ATOMIC_RELAXED) ==
                        (int)Process_Blocked) {
                        task->last_run_cpu = (uint8_t)SMP::CpuIndex();
                        task->released_ms  = Scheduler::NowMs();
                        park_ok = true;
                    }
                    Scheduler::StateUnlock(sf);
                }
            }
            if (park_ok) {
                Scheduler::ReleaseOnCpu(task);   // sched=2 defers until off this stack
                SMP::ApIdleFrame(current_syscall_frame);
                current_frame_rewritten = true;
                g_ftx_wait_parked++;   // forensics: idle-park vs switch-block
                return true;   // genuinely blocked; this cpu idles until a wake
            }
            // raced: a wake/sweep already released us. fall through to the undo,
            // which self-resumes and returns the spurious wake.
        }
        // nothing else runnable - undo the block so we don't wedge the only
        // user task off the run queue with no one left to wake it.
        {
            SpinLockGuard fg(g_futex_lock);
            // same ownership check as the recheck-abort above: a cross-cpu wake
            // may have consumed this slot and another waiter reused it while we
            // were inside switch_to_ready_user - clearing it blindly would make
            // the new owner unwakeable.
            if (g_futex_waiters[slot].active && g_futex_waiters[slot].task == task)
                g_futex_waiters[slot].active = false;
        }
        // single-owner: undo the block (state + sleep_ticks) under g_sched_lock.
        // a raced wake may have set the deferred-promotion tick while we were
        // blocked; we are resuming ourselves, so drop it - a stale sleep_ticks
        // would spuriously re-ready this task out of its NEXT unrelated block.
        {
            uint64_t sf; Scheduler::StateLock(&sf);
            Scheduler::SetLiveState(task, Process_Running);
            task->sleep_ticks = 0;
            Scheduler::StateUnlock(sf);
        }
        // self-resume without a LoadUserFrame: drop the canary - the thread
        // runs on and its stack legitimately changes.
        task->stk_canary_valid = 0;
        g_ftx_spur_noswitch++;                     // spurious wake, no switch happened.
        g_ftx_spin_pid = task->pid; g_ftx_spin_uaddr = (uint64_t)uaddr;
        // the BSP in-kernel futex wait. the BSP anchors the cooperative kernel and cannot idle its last
        // thread, so instead it re-reads *uaddr about every 1 ms while running the cooperative scheduler,
        // and returns as soon as the word changes. a bounded window still lets a lost wake self-heal.
        if (SMP::CpuIndex() == 0 && uphys) {
            const volatile uint32_t* w = (const volatile uint32_t*)PMM::PhysToVirt(uphys);
            // ~48ms cap (48 x 1ms): far longer than a converging handshake step,
            // short enough that a truly lost wake heals promptly.
            for (int it = 0; it < 48; it++) {
                if (*w != expected_val) break;        // the word moved - go re-test
                KuronoShell::PumpUI();                // keep the desktop + cursor alive
                Scheduler::SleepMs(1);                // yield to kernel procs + AP wakers
            }
        }
        if (task->sched_class == 0) task->vruntime += 1;   // spin pricing
        return false;
    }
    return true;
}

// is the task still inside the futex call that owns this slot? a slot can outlive its wait
// when something else readied the task. writing the futex result then lands in whatever call
// the task is parked in now: a restart frame loses its call number and runs as read().
// call with g_futex_lock and the state lock held.
static uint32_t g_ftx_stale = 0;
static bool futex_slot_live(const FutexWaiter* w) {
    if (w->task->user_frame.rip == w->rip && w->task->user_frame.rsp == w->rsp) return true;
    g_ftx_stale++;
    return false;
}
static void futex_stale_note() {
    static uint32_t s_said = 0;
    uint32_t n = __atomic_load_n(&g_ftx_stale, __ATOMIC_RELAXED);
    if (n == s_said || s_said >= 8) return;
    s_said = n;
    SerialLogger::Log("[futex] dropped a stale waiter, total ");
    SerialLogger::LogDec((int)n);
    SerialLogger::Log("\r\n");
}

// wake up to `max` waiters matching (address_space, uaddr) whose bitset
// intersects `bitset`. each woken task is made ready and its futex syscall made
// to return 0. returns the number woken.
}  // split: exported below
namespace lsx {
int futex_do_wake(uint64_t addr_space, uintptr_t uaddr, uint64_t phys_key,
                         int max, uint32_t bitset) {
    if (max <= 0) return 0;
    uint32_t want = bitset ? bitset : 0xFFFFFFFFu;
    int woken = 0;
    SpinLockGuard fg(g_futex_lock);   // atomic vs cross-cpu enqueue + sweep
    for (int i = 0; i < lsx::g_ftx_hi && woken < max; i++) {
        FutexWaiter* w = &g_futex_waiters[i];
        if (!w->active) continue;
        // match by EITHER the (address_space,uaddr) key (same-process threads,
        // the common case) OR the same physical page|offset, so a SHARED-memory
        // futex can wake a waiter in a different process (e10s ipc).
        bool same_va   = (w->addr_space == addr_space && w->uaddr == uaddr);
        bool same_phys = (phys_key && w->phys_key && w->phys_key == phys_key);
        if (!same_va && !same_phys) continue;
        if ((w->bitset & want) == 0) continue;

        if (w->task) {
            // CAS Blocked to Ready. if it fails the task was already picked or woken, so leave the wake for a
            // real blocked waiter. claim, set the return value and publish happen under the scheduler state
            // lock, in the same order as enqueue.
            uint64_t sf; Scheduler::StateLock(&sf);
            if (futex_slot_live(w) && wake_blocked_claim(w->task)) {
                w->task->user_frame.rax = 0;   // futex() returns 0 to the waiter
                w->task->sleep_ticks = 0;      // cancel any stale deferred tick
                wake_publish_ready(w->task);   // publish AFTER rax is written
                Scheduler::StateUnlock(sf);
                w->active = false;
                w->task   = nullptr;
                woken++;
            }
            // CAS failed: task not Blocked. it is on its way to running anyway
            // (a raced wake already took it), so retire the slot without
            // counting - it is effectively already awake.
            else {
                Scheduler::StateUnlock(sf);
                w->active = false;
                w->task   = nullptr;
            }
        } else {
            w->active = false;
        }
    }
    return woken;
}
}  // namespace lsx
namespace {

// a signal for a thread parked in futex_wait ends that wait with -EINTR, as on
// linux (futex_wait is interruptible; musl and rust retry on EINTR). before this
// only sched=2 woke a signalled thread at all, and only out of poll, so in the
// default mode a SIGTERM at shutdown sat pending behind firefox's parked
// threads until the 5 s grace ran out (power report).
}
namespace lsx {
void futex_release_for_signal(Process* task) {
    if (!task) return;
    SpinLockGuard fg(g_futex_lock);
    for (int i = 0; i < lsx::g_ftx_hi; i++) {
        FutexWaiter* w = &g_futex_waiters[i];
        if (!w->active || w->task != task) continue;
        uint64_t sf; Scheduler::StateLock(&sf);
        if (futex_slot_live(w) && wake_blocked_claim(task)) {
            task->user_frame.rax = (uint64_t)(int64_t)-4;   // -EINTR
            task->sleep_ticks = 0;
            wake_publish_ready(task);
        }
        Scheduler::StateUnlock(sf);
        w->active = false;
        w->task   = nullptr;
        return;
    }
}
}
namespace {

// release every timed futex waiter whose deadline passed and return -ETIMEDOUT. this is what lets
// pthread_cond_timedwait and gecko's timed condvars wake and re-poll instead of hanging.
}  // split: exported below
namespace lsx {
void futex_sweep_timeouts() {
    uint64_t now = Timer::GetRealMs64();
    // several cpus ask every ms, and each walk read the state of every parked thread. the time of
    // the next one that is due is known, dead ones are found within 8 ms.
    if (g_ftx_by_due && now < __atomic_load_n(&g_ftx_due, __ATOMIC_ACQUIRE)) return;
    // telemetry gathered under the lock, emitted after it (a serial line is an
    // ~8.7ms uart busy-wait - never inside a spinlock other cores contend).
    struct { uint32_t pid; uint64_t uaddr; uint32_t exp, cur; } wedges[2];
    int n_wedges = 0;
    uint32_t log_full = 0, log_hw = 0;
    // one-shot whole-queue snapshot, taken when the FIRST wedge of the boot
    // fires: the single wedged waiter alone cannot distinguish "idle worker
    // parked with no work" from "the startup-stall culprit" - the full park
    // picture (who else is parked, for how long, on what) can.
    struct { uint32_t pid; char name[14]; uint64_t uaddr; uint32_t exp, cur; uint32_t age_s; uint32_t mstate; } graph[24];
    int n_graph = -1;   // -1 = not taking a snapshot this sweep
    {
    SpinLockGuard fg(g_futex_lock);   // atomic vs cross-cpu enqueue + wake
    __atomic_store_n(&g_ftx_due, now + FUTEX_REPOLL_MS, __ATOMIC_RELEASE);
    for (int i = 0; i < lsx::g_ftx_hi; i++) {
        FutexWaiter* w = &g_futex_waiters[i];
        if (!w->active) continue;
        // retire the slot of a task that died while parked. a dead parker re-parked forever and filled
        // the 256-slot table, pushing live threads into spurious spinning. the structs stay leaked.
        if (w->task) {
            // retire on a REAL terminated task AND on a recycled struct whose
            // state reads garbage (waitpid heap-frees non-group singles; a
            // stale slot then points at reused memory - walking its stored
            // addr_space fed the hardened vmm walk garbage roots).
            unsigned st = (unsigned)w->task->state;
            if (st >= (unsigned)Process_Terminated) {
                w->active = false;
                w->task   = nullptr;
                g_ftx_dead_retired++;
                continue;
            }
        }
        if (w->deadline_ms == 0) continue;                 // infinite
        if (now < w->deadline_ms) { ftx_due_by(w->deadline_ms); continue; }   // not due yet
        // silent repoll for infinite waits. If *uaddr still equals the parked value, no wake was
        // lost, so the waiter stays parked. Firing a spurious wake on every repoll drove crossbeam's
        // channel into a use-after-free.
        if (w->repoll) {
            // re-resolve the word's physical frame on every sweep. MADV_DONTNEED frees and refaults pages,
            // so a cached phys can point at a recycled frame. the fresh physical key also keeps shared-memory
            // wake matching current.
            uint64_t fresh = KernelVMM::QueryMappingInAddressSpace(w->addr_space, w->uaddr);
            if (!fresh) {
                // word page currently unmapped (madvised away, not refaulted):
                // nothing trustworthy to compare - re-park silently; the waker's
                // own write will fault the page back in and the next sweep sees
                // it.
                w->deadline_ms = ftx_next_look(now);
                ftx_due_by(w->deadline_ms);
                continue;
            }
            w->uphys    = fresh;
            w->phys_key = fresh;
            uint32_t cur = *(const volatile uint32_t*)PMM::PhysToVirt(w->uphys);   // like the other futex sites
            if (cur == w->expected_val) {
                // wedge telemetry: a repoll waiter silently re-parked for >30s is
                // the startup-stall signature. collect a one-shot dump (emitted
                // outside the lock) naming the exact futex it is stuck on.
                if (!w->wedged && w->park_ms && now - w->park_ms > 30000 &&
                    g_ftx_wedge_lines < 6 && n_wedges < 2) {
                    w->wedged = true;
                    g_ftx_wedge_lines++;
                    wedges[n_wedges].pid   = w->task ? w->task->pid : 0;
                    wedges[n_wedges].uaddr = (uint64_t)w->uaddr;
                    wedges[n_wedges].exp   = w->expected_val;
                    wedges[n_wedges].cur   = cur;
                    n_wedges++;
                    // arm the whole-queue and all-task snapshot on every wedge, one per sweep and at most 6 in total.
                    // the first wedge is early, but later ones bracket the boot and catch the late render wedge.
                    if (n_graph < 0) n_graph = 0;
                }
                // a rust parker changes its word from PARKED to NOTIFIED on a real wake, so a value-change check
                // catches lost parker wakes. never send a parker a fallback spurious wake; only other unchanged
                // waiters get that rare safety net.
                bool is_parker = (w->expected_val == 0xFFFFFFFFu);
                if (is_parker || w->fallback_ms == 0 || now < w->fallback_ms) {
                    w->deadline_ms = ftx_next_look(now);   // re-park silently
                    ftx_due_by(w->deadline_ms);
                    continue;
                }
                w->fallback_ms = now + FUTEX_FALLBACK_MS;     // armed again for next window
                // fall through to the spurious wake below
            }
        }
        if (w->task) {
            // repoll waiter whose value CHANGED -> a lost wake: release spuriously (0)
            // so the caller re-tests + proceeds. a real timed wait -> -ETIMEDOUT.
            Process* wt = w->task;
            uint64_t sf; Scheduler::StateLock(&sf);
            // written whether or not the claim lands: a waiter still on its way
            // to parking resumes with this value
            bool live = futex_slot_live(w);
            if (live) wt->user_frame.rax = w->repoll ? 0 : (uint64_t)(int64_t)(-110);
            if (live && wake_blocked_claim(wt)) {
                wt->sleep_ticks = 0;
                // charge one vruntime unit on a repoll or timeout self-wake. otherwise an idle cycler keeps a
                // frozen-low vruntime and out-picks a compute thread forever. real wakes from futex_do_wake stay
                // free.
                if (wt->sched_class == 0) wt->vruntime += 1;
                wake_publish_ready(wt);
            }
            Scheduler::StateUnlock(sf);
        }
        w->active = false;
        w->task   = nullptr;
    }
    futex_stale_note();
    // the armed whole-queue snapshot: every active waiter's identity + a fresh
    // value read, so the stall picture is complete in one dump.
    if (n_graph == 0) {
        for (int i = 0; i < lsx::g_ftx_hi && n_graph < 24; i++) {
            FutexWaiter* w = &g_futex_waiters[i];
            if (!w->active || !w->task) continue;
            graph[n_graph].pid = w->task->pid;
            int k = 0;
            const char* nm = w->task->name;
            while (nm && nm[k] && k < 13) { graph[n_graph].name[k] = nm[k]; k++; }
            graph[n_graph].name[k] = 0;
            graph[n_graph].uaddr = (uint64_t)w->uaddr;
            graph[n_graph].exp   = w->expected_val;
            uint64_t ph = KernelVMM::QueryMappingInAddressSpace(w->addr_space, w->uaddr);
            graph[n_graph].cur   = ph ? *(const volatile uint32_t*)PMM::PhysToVirt(ph) : 0xDEADDEAD;
            graph[n_graph].age_s = w->park_ms ? (uint32_t)((now - w->park_ms) / 1000) : 0;
            // musl condvar diagnostic: for a waiter parked on a barrier word (expected 2), node.state sits
            // 4 bytes below the barrier. SIGNALED means a predecessor is stuck relocking the mutex, WAITING
            // means nobody signaled. only read it for expected 2.
            graph[n_graph].mstate = 0xFFFFFFFFu;   // sentinel = not read
            if (w->expected_val == 2 && w->uaddr >= 4) {
                uint64_t sph = KernelVMM::QueryMappingInAddressSpace(w->addr_space, w->uaddr - 4);
                if (sph) graph[n_graph].mstate = *(const volatile uint32_t*)PMM::PhysToVirt(sph);
            }
            n_graph++;
        }
    }
    // snapshot the counters for the one-shot lines below (outside the lock).
    static bool s_full_logged = false;
    static uint32_t s_hw_logged = 0;
    if (g_ftx_overflow && !s_full_logged) { s_full_logged = true; log_full = g_ftx_overflow; }
    if (g_ftx_hw >= 128 && g_ftx_hw >= s_hw_logged + 64) { s_hw_logged = g_ftx_hw; log_hw = g_ftx_hw; }
    }  // g_futex_lock released
    if (log_full) {
        SerialLogger::Log("[ftxfull] waiter queue overflowed n=");
        SerialLogger::LogDec((int)log_full); SerialLogger::Log("\r\n");
    }
    if (log_hw) {
        SerialLogger::Log("[ftxhw] "); SerialLogger::LogDec((int)log_hw);
        SerialLogger::Log("\r\n");
    }
    for (int i = 0; g_fftrace && i < n_wedges; i++) {
        SerialLogger::Log("[ftxwedge] pid="); SerialLogger::LogDec((int)wedges[i].pid);
        SerialLogger::Log(" uaddr="); SerialLogger::LogHex64(wedges[i].uaddr);
        SerialLogger::Log(" exp="); SerialLogger::LogHex(wedges[i].exp);
        SerialLogger::Log(" cur="); SerialLogger::LogHex(wedges[i].cur);
        SerialLogger::Log("\r\n");
    }
    for (int i = 0; g_fftrace && i < n_graph; i++) {
        SerialLogger::Log("[ftxgraph] pid="); SerialLogger::LogDec((int)graph[i].pid);
        SerialLogger::Log(" "); SerialLogger::Log(graph[i].name);
        SerialLogger::Log(" uaddr="); SerialLogger::LogHex64(graph[i].uaddr);
        SerialLogger::Log(" exp="); SerialLogger::LogHex(graph[i].exp);
        SerialLogger::Log(" cur="); SerialLogger::LogHex(graph[i].cur);
        SerialLogger::Log(" age="); SerialLogger::LogDec((int)graph[i].age_s);
        if (graph[i].mstate != 0xFFFFFFFFu) {
            SerialLogger::Log("s mstate="); SerialLogger::LogHex(graph[i].mstate);
            SerialLogger::Log("\r\n");
        } else {
            SerialLogger::Log("s\r\n");
        }
    }
    if (g_fftrace && n_graph > 0) {
        // a one-shot snapshot of all user task states beside the futex graph; a stalled main thread
        // may be parked in poll and invisible to the graph. Blocked means poll-descheduled, Ready means
        // starved, Running means spinning.
        static SchedulerProcessSnapshot s_snaps[96];
        int ns = Scheduler::GetProcessSnapshot(s_snaps, 96);
        for (int i = 0; i < ns; i++) {
            if (s_snaps[i].is_kernel_proc) continue;
            SerialLogger::Log("[ftxtasks] pid="); SerialLogger::LogDec((int)s_snaps[i].pid);
            SerialLogger::Log(" "); SerialLogger::Log(s_snaps[i].name);
            SerialLogger::Log(" st="); SerialLogger::LogDec((int)s_snaps[i].state);
            SerialLogger::Log(" ms="); SerialLogger::LogDec((int)s_snaps[i].cpu_ms_total);
            SerialLogger::Log("\r\n");
        }
    }
}
}  // namespace lsx
namespace {
}  // anonymous namespace

// vfork support: firefox launches its content process with posix_spawn, which is clone with
// CLONE_VM and CLONE_VFORK. the child shares our address space, runs setup on its own stack, then
// execs into a fresh one. the parent must stay suspended until the child execs or exits.
VforkLink g_vfork_links[16];

bool g_vfdbg = false;   // kurono.vfdbg=1: log vfork register/exec/wake (the shell-launched claude #PF hunt)

// kurono.strace=NAME: one [st] line for every system call of programs with that name,
// 6000 at most. "park" = the call waits or starts again.
static void strace_line(Process* t, uint64_t nr, const uint64_t* a, int64_t r, bool parked) {
    static uint32_t n = 0;
    if (!t || n >= 6000) return;
    for (int i = 0; i < 16; i++) {
        if (t->name[i] != g_strace_name[i]) return;
        if (!g_strace_name[i]) break;
    }
    n++;
    char b[160]; int k = 0;
    auto s = [&](const char* x) { while (*x && k < 150) b[k++] = *x++; };
    auto h = [&](uint64_t v) { char d[17]; int c = 0; do { d[c++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v); while (c && k < 150) b[k++] = d[--c]; };
    auto u = [&](uint64_t v) { char d[21]; int c = 0; do { d[c++] = (char)('0' + v % 10); v /= 10; } while (v); while (c && k < 150) b[k++] = d[--c]; };
    s("[st] "); u(t->pid); s(" "); u(nr); s("(");
    for (int i = 0; i < 4; i++) { if (i) s(","); h(a[i]); }
    s(") ");
    if (parked) s(r ? "park" : "park or trap"); else if (r < 0 && r > -4096) { s("-"); u((uint64_t)-r); } else h((uint64_t)r);
    s("\r\n"); b[k] = 0;
    SerialLogger::Log(b);
}

static void LinuxInt80Entry(InterruptFrame* frame) {
    if (!frame) return;
    { uint32_t xc = SMP::CpuIndex(); if (xc < SMP_MAX_CPUS) g_x64_entry[xc] = false; }
    // this gate always takes kls, so nothing below may believe a stale "elided"
    // left by the last x64 syscall on this cpu (the per-cpu hint the elided
    // bodies read).
    { uint32_t ec = SMP::CpuIndex(); if (ec < SMP_MAX_CPUS) g_kls_elided[ec] = false; }
    Scheduler::FinishSwitch();   // sched=2: publish on_cpu for the task this cpu left

    current_syscall_frame = frame;
    current_frame_rewritten = false;
    resume_userspace_session = false;
    resume_userspace_exit_code = 0;

    Process* running = Scheduler::GetCurrentProcess();
    // int 0x80 of a thread with a filter: linux shows it to the filter as another
    // architecture, which every x86-64 filter refuses. here it ends the program; before,
    // the gate went around every filter.
    if (__atomic_load_n(&lsx::g_seccomp_live, __ATOMIC_RELAXED) && running && running->is_user()) {
        LinuxProcess* sp = LinuxSyscall::GetProcess(find_process_index_by_task(running));
        if (sp && sp->task == running && lsx::seccomp_mode(sp)) {
            lsx::seccomp_kill(running, sp);
            frame->rax = 20;   // getpid: the exit of this call ends it
        }
    }
    if (Userspace::IsActive() && running && running->is_user()) {
        Scheduler::SaveUserFrame(running, frame, 1);   // site 1 = syscall entry
        // derive this cpu's linux current from the SCHEDULER current at every
        // entry: the ap timer preempt switches threads without touching the
        // linux index, so trusting the cached per-cpu index would resolve the
        // WRONG LinuxProcess after such a switch.
        int ridx = find_process_index_by_task(running);
        if (ridx >= 0) LinuxSyscall::SetCurrent(ridx);
    }

    // int 0x80 enters through an interrupt gate, so IF is cleared on entry.
    // Re-enable interrupts once the kernel stack/frame are in place so timer
    // ticks continue to advance during longer syscall handlers.
    HAL::EnableInterrupts();
    // serialize the syscall body across cores; ring-3 stays parallel.
    kls_lock();
    // the ui pump drives the bsp's shell/desktop - never from an ap.
    if (SMP::CpuIndex() == 0) {
        pump_ui_throttled();
        // starvation relief: if the kernel-proc scheduler has not run for over 50 ms, donate one 1 ms
        // slice to it. a bsp user thread spinning through nonblocking syscalls would otherwise keep the
        // cooperative kernel from ever producing what it waits for.
        uint64_t ls = Scheduler::LastKernelSwitchMs();
        if (ls && Timer::GetRealMs64() - ls > 50) kls_relax_sleep_ms(1);
    }

    // the syscall number is small, but the arg registers carry full
    // 64-bit user pointers/addresses - pass them through untruncated so a
    // pie binary mapped above 4gb reaches the handlers with intact
    // pointers, and keep the result 64-bit so a >4gb mmap return is not
    // truncated before it lands in rax
    uint64_t syscall_number = frame->rax;
    // the path code takes a pointer above user space for a copy made by the x64 entry. nothing from ring 3
    // may look like one: such a value keeps its low 32 bits, all that linux takes here. -1 stays -1
    auto arg = [](uint64_t v) { return v > USER_SPACE_TOP ? (uint64_t)(uint32_t)v : v; };
    int64_t result = LinuxSyscall::Dispatch(
        syscall_number,
        arg(frame->rbx),
        arg(frame->rcx),
        arg(frame->rdx),
        arg(frame->rsi),
        arg(frame->rdi)
    );

    if (!current_frame_rewritten) {
        frame->rax = (uint64_t)(int64_t)result;

        Process* current = Scheduler::GetCurrentProcess();
        if (Userspace::IsActive() && current && current->is_user()) {
            Scheduler::SaveUserFrame(current, frame, 2);   // site 2 = syscall exit
            // signal delivery at a syscall boundary: if a handled, unblocked signal is pending,
            // rewrite the frame to enter its handler, only when no task switch happened. it may
            // set resume_userspace_session for a fatal default.
            LinuxSyscall::DeliverPendingSignals(frame);
        }
    }

    // int 0x80 enters and leaves without swapgs. a task switch inside parked the resumed task's gs
    // where the syscall stub's swapgs expected it; the next syscall swapped in zero gs and faulted
    // loading kernel rsp. use the no-swapgs return here.
    if (current_frame_rewritten && Scheduler::GetCurrentProcess() != running)
        Scheduler::FixupGsAfterIsrSwitch();

    current_syscall_frame = nullptr;

    kls_unlock();

    // kmemx idle scan, after the kls is released: firefox's bsp syscalls are the
    // one kernel execution point that keeps running while the cooperative
    // workers are starved, and here no kls is held. the function self-throttles
    // to ~4hz and does nothing when the engine is off.
    if (SMP::CpuIndex() == 0) KMemX::BackgroundTick();

    // kurono.kplat=1: the old mode's heartbeat proc can starve for the whole firefox
    // run, so the bsp's syscall exit also emits the due report (a flag test when off).
    if (SMP::CpuIndex() == 0) Scheduler::KprocLatReport();

    if (resume_userspace_session) {
        Userspace::HandleProcessExit(resume_userspace_exit_code);
    }

    { uint32_t xc = SMP::CpuIndex(); if (xc < SMP_MAX_CPUS) g_x64_entry[xc] = false; }
    HAL::DisableInterrupts();
}

// the x86_64 syscall core lives in linux_syscall_x64.cpp (translates the amd64
// nr and dispatches). we call it from the frame handler below - defined here in
// the same TU as current_syscall_frame and the switch helpers so the SYSCALL
// fast path can block/switch/exit threads exactly like int 0x80.
extern "C" int64_t SyscallEntryX64Handler(uint64_t nr, uint64_t a0, uint64_t a1,
                                          uint64_t a2, uint64_t a3, uint64_t a4,
                                          uint64_t a5);

// the x86_64 SYSCALL handler: the asm stub builds an InterruptFrame, this saves the caller frame
// and dispatches, then writes the result or leaves a rewritten frame for the stub to return
// into. kurono.madvlazy zeros pages in place and spreads threads to home aps; default off.
bool g_madv_lazy = false;
// global shim so the net bridge (linux_netbridge.cpp) can wake a poller parked on an inet
// socket right after the nic drain, instead of letting it wait out the 2 to 16 tick timer
// backstop. It is defined here, outside the anonymous namespace, and forwards to the wake
// helper inside it.
void LinuxSyscallPollWakeInet(int backend_sd) { poll_wake_inet(backend_sd); }
void LinuxSyscall::SetKlsGlobal(bool on) { g_kls_global = on; }
bool LinuxSyscall::KlsProfOn() { return g_klsprof; }
void LinuxSyscall::SetKlsProf(bool on) {   // kurono.klsprof=1
    uint64_t f = CPUDetect::GetInfo().frequency.tsc_frequency;
    g_kp_tpu = f >= 1000000ull ? f / 1000000ull : 1;
    g_klsprof = on;
}
void LinuxSyscall::SetPollLongWait(bool on) { g_poll_longwait = on; }   // kurono.schedpoll=0
void LinuxSyscall::SetTimerfdPollWake(bool on) { g_timerfd_pollwake = on; }   // kurono.polltd=0
void LinuxSyscall::SetInetPollOut(bool on) { g_inet_pollout_cover = on; }     // kurono.pollinet=0
void LinuxSyscall::SetPtyPollOut(bool on) { g_pty_pollcover = on; }           // kurono.pollpty=0
uint64_t LinuxSyscall::PollRestartCount() { return __atomic_load_n(&g_poll_restarts, __ATOMIC_RELAXED); }
uint64_t LinuxSyscall::PollRestartUs() {
    uint64_t tsc = __atomic_load_n(&g_poll_restart_tsc, __ATOMIC_RELAXED);
    uint64_t f = CPUDetect::GetInfo().frequency.tsc_frequency;
    uint64_t tpu = f >= 1000000ull ? f / 1000000ull : 0;
    return tpu ? tsc / tpu : 0;
}
// timerfd expiry wakes parked pollers. A timerfd has no writer, so without this a poll on it
// would only be re-run by the timer backstop. Advance the due timerfds from the heartbeat and
// wake their waiters.
void LinuxSyscall::TimerfdTick() {
    if (!g_timerfd_pollwake) return;   // kurono.polltd=0: old uncovered behaviour
    uint64_t now = (uint64_t)Timer::GetRealMs();
    bool due = false;
    for (int i = 0; i < TIMERFD_MAX; i++) {
        TimerfdState* t = &g_timerfd[i];
        if (t->used && t->armed && now >= t->expiry_ms) { due = true; break; }
    }
    if (!due) return;
    int fired[TIMERFD_MAX]; int nf = 0;
    {
        KlsRescue kr; kr.take();   // serialize the timerfd RMW against read()/settime()
        for (int i = 0; i < TIMERFD_MAX; i++) {
            TimerfdState* t = &g_timerfd[i];
            if (!t->used || !t->armed || now < t->expiry_ms) continue;
            timerfd_tick(i);      // advances expiry_ms, adds expirations, disarms one-shot
            fired[nf++] = i;
        }
    }
    for (int j = 0; j < nf; j++) poll_wake_timerfd(fired[j]);   // wake with no kls held
}
void LinuxSyscall::SetSwitchStrict(bool on) { g_switch_mode = on ? 1 : 0; }   // kurono.schedswitch=0/1
// kld broker: wake futex waiters parked on a PHYSICAL word (a broker-owned
// doorbell page mapped into a driver container). matches by phys key only, so
// it needs no address space. takes only irq-save spinlocks (g_futex_lock ->
// g_sched_lock), so the msi isr may call it.
int LinuxSyscallFutexWakePhys(uint64_t phys_key, int max) {
    if (!phys_key) return 0;
    int n = futex_do_wake(0, 0, phys_key, max, 0xFFFFFFFFu);
    Scheduler::WakeLatNotePhysIrq(n > 0);   // kurono.wakelat: isr wake attribution
    return n;
}

extern "C" void SyscallEntryX64FrameHandler(InterruptFrame* frame) {
    if (!frame) return;
    // SMAP: the SYSCALL stub does not clac, so a user that set RFLAGS.AC with
    // popfq would otherwise run its whole syscall with SMAP bypassed. the saved
    // frame still carries the user's bit, so the iret puts it back.
    UAccess::Clac();
    { uint32_t xc = SMP::CpuIndex(); if (xc < SMP_MAX_CPUS) g_x64_entry[xc] = true; }
    lsx::mm_from_ring3(0);
    // sched=2: we entered from ring 3 on the running task's stack, so the task
    // this cpu switched away from last is provably off-stack now.
    Scheduler::FinishSwitch();

    current_syscall_frame      = frame;
    current_frame_rewritten    = false;
    resume_userspace_session   = false;
    resume_userspace_exit_code = 0;

    Process* running = Scheduler::GetCurrentProcess();
    bool x64_resync = false;   // sched=2: record not resolvable at entry, retry under kls

    // seccomp comes before every shortcut below. a killing answer turns the call into
    // getpid with SIGSYS pending: the exit of this call ends the program.
    if (__atomic_load_n(&lsx::g_seccomp_live, __ATOMIC_RELAXED) && running && running->is_user() && Userspace::IsActive()) {
        LinuxProcess* sp = LinuxSyscall::Current();
        if (!sp || sp->task != running) sp = LinuxSyscall::GetProcess(find_process_index_by_task(running));
        bool kill = false;
        const uint64_t tnr = frame->rax, ta[4] = { frame->rdi, frame->rsi, frame->rdx, frame->r10 };
        if (sp && sp->task == running && lsx::seccomp_entry(sp, frame, &kill)) {
            if (g_strace_name[0]) strace_line(running, tnr, ta, 0, true);   // caught by the filter
            if (!kill) {
                current_syscall_frame = nullptr;
                { uint32_t xc = SMP::CpuIndex(); if (xc < SMP_MAX_CPUS) g_x64_entry[xc] = false; }
                return;
            }
            lsx::seccomp_kill(running, sp);
            frame->rax = 39;
        }
    }

    // stack-probe fast path for mremap. musl walks the main stack one page at a time with mremap,
    // thousands of times per boot; the non-MAYMOVE case is pure arithmetic on user_stack_top. answer
    // it before the frame save and kls acquire. ENOMEM inside keeps walking, EFAULT past base stops.
    if (frame->rax == 25 && !(frame->r10 & 1u) && running && running->is_user()) {
        uint64_t old_addr = frame->rdi, old_sz = frame->rsi, new_sz = frame->rdx;
        if (new_sz > old_sz) {   // a shrink has pages to give back: the full path
            uint64_t stk_top = running->user_stack_top;
            uint64_t base = stk_top
                ? (((stk_top + PAGE_SIZE) & ~(uint64_t)(PAGE_SIZE - 1)) - (8ULL * 1024 * 1024))
                : (0x40200000ULL - (8ULL * 1024 * 1024));
            frame->rax = (uint64_t)(int64_t)((old_addr < base) ? -14 : -12);
            if (ff_is_firefox(running)) g_ff_nr_hist[25]++;   // count the syscall for the [ffcount] top= list.
            return;
        }
    }

    // getter fast path for getpid, getuid/getgid/geteuid/getegid, getppid and gettid. they only read
    // the caller's linux record, so answer them before the frame save and kls acquire. use the record
    // only when it belongs to this task; getpid on a thread is excluded. kurono.x64fast=0 reverts.
    if (running && running->is_user() && Userspace::IsActive()) {
        uint64_t gnr = frame->rax;
        bool is_getter = (gnr == 186 || gnr == 102 || gnr == 104 || gnr == 107 ||
                          gnr == 108 || gnr == 110 || (gnr == 39 && !running->is_thread()));
        if (is_getter) {
            static int8_t fast_on = -1;
            if (fast_on < 0) fast_on = ls_boot_flag("kurono.x64fast=0") ? 0 : 1;
            LinuxProcess* lp = fast_on ? LinuxSyscall::Current() : nullptr;
            // a pending, unblocked signal is the one thing the normal boundary does
            // that this shortcut must not swallow (a getter loop is a legitimate
            // delivery point): fall through and let DeliverPendingSignals run it.
            // the cheap mask test keeps the common no-signal path fast.
            if (lp && lp->task == running &&
                !(lp->sig_pending & ~lp->sig_blocked)) {
                int64_t v = -1;
                switch (gnr) {
                    case 186: case 39: v = (int32_t)lp->pid;  break;   // gettid / getpid
                    case 110:          v = (int32_t)lp->ppid; break;   // getppid
                    case 102:          v = (int32_t)lp->uid;  break;   // getuid
                    case 104:          v = (int32_t)lp->gid;  break;   // getgid
                    case 107:          v = (int32_t)lp->euid; break;   // geteuid
                    case 108:          v = (int32_t)lp->egid; break;   // getegid
                    default: break;
                }
                frame->rax = (uint64_t)v;
                // leave the per-cpu entry state exactly as the normal exit does
                // (IF is still off here: EnableInterrupts has not run yet).
                current_syscall_frame = nullptr;
                { uint32_t xc = SMP::CpuIndex(); if (xc < SMP_MAX_CPUS) g_x64_entry[xc] = false; }
                return;
            }
        }
    }

    if (Userspace::IsActive() && running && running->is_user()) {
        Scheduler::SaveUserFrame(running, frame, 1);   // site 1 = syscall entry
        // sync the linux current from the scheduler current - see the int 0x80
        // entry: an ap timer preempt switches threads without updating the
        // per-cpu linux index.
        int ridx = find_process_index_by_task(running);
        if (ridx >= 0) LinuxSyscall::SetCurrent(ridx);
        else if (Scheduler::SchedV2()) { LinuxSyscall::SetCurrent(-1); x64_resync = true; }
    }

    // interrupts are enabled on every cpu in the syscall path. Running syscalls with IF clear
    // on the bsp held up TLB shootdowns until they timed out. Every kernel lock uses IrqSave,
    // and the PIT handler ignores ring-0 ticks.
    HAL::EnableInterrupts();

    // count every firefox syscall number in this sample window, so a spin storm shows up by
    // name in the [ffcount] top= list. The cost is a cached address space compare and an add.
    if (ff_is_firefox(running)) {
        uint64_t nx = frame->rax < 351 ? frame->rax : 351;
        g_ff_nr_hist[nx]++;
    }

    // hot self-locked syscalls (futex, sched_yield, nanosleep) and no-shared-state ones
    // (the clock and getpid family) run without the global serializer, so firefox threads
    // execute them in parallel instead of single-file.
    bool kls_exempt = syscall_x64_kls_exempt(frame->rax);
    bool kls_elided = false;
    if (!kls_exempt && LinuxSyscall::Current() && kls_elide(frame)) { kls_exempt = true; kls_elided = true; }
    { uint32_t ec = SMP::CpuIndex(); g_kls_elided[ec < SMP_MAX_CPUS ? ec : 0] = kls_elided; }
    if (g_klsprof) {
        kls_set_ctx(frame->rax < (uint64_t)KP_NR ? frame->rax : (uint64_t)KP_OTHER);
        uint32_t lc = SMP::CpuIndex(); if (lc >= SMP_MAX_CPUS) lc = 0;
        g_klslong_nr[lc] = frame->rax; g_klslong_a0[lc] = frame->rdi; g_klslong_a1[lc] = frame->rsi;   // [klslong]
    }
    if (!kls_exempt) {
        // serialize the syscall body across cores; ring-3 stays parallel.
        kls_lock();
    }
    // sched=2: a record that did not exist at entry (a clone still building it
    // when this thread was picked) is looked up again now that kls - which
    // clone holds while building it - is ours.
    if (x64_resync && !kls_exempt) {
        int ridx2 = find_process_index_by_task(running);
        if (ridx2 >= 0) LinuxSyscall::SetCurrent(ridx2);
    }
    // a user task whose linux record was torn down under it must not reach a handler that
    // dereferences Current(). Such a call returns -ESRCH instead of faulting. kurono.termcheck=0
    // turns this check off.
    const bool no_lp = Scheduler::TermCheck() && running && running->is_user() &&
                       !LinuxSyscall::Current();
    // write / pwrite64 / writev / pwritev / pwritev2 into a lazy kvfs file: read it
    // in with kls dropped before the body materializes it under kls.
    if (!kls_exempt && !kls_elided && !no_lp) {
        uint64_t wn = frame->rax;
        if (wn == 1 || wn == 18 || wn == 20 || wn == 296 || wn == 328) {
            LinuxProcess* pf = LinuxSyscall::Current();
            if (pf) write_prefetch_lazy(pf, (int)frame->rdi);
        }
    }

    // the starvation valve must run for every bsp syscall, not only ones that hold kls. otherwise an
    // exempt futex, yield or nanosleep loop never triggers it and the kernel starves. donate
    // one 1 ms slice when Schedule() has waited more than 50 ms.
    if (SMP::CpuIndex() == 0) {
        // composite one frame from the x64 syscall gate too, like int-0x80. firefox uses x64, so without
        // this the bsp can be busy while nothing paints. this is safe because it is already throttled and
        // does not yield. it reduces starvation but does not fix the paint rate by itself.
        pump_ui_throttled();
        // watch the kernel proc heartbeat, not LastScheduleMs(). That one belongs to the user thread
        // picker, and IRQ0 refreshes it every tick, so this condition could never become true. On a
        // boot that stalled, donate stayed at 0 while the kernel procs were starved 250 times.
        uint64_t ls = Scheduler::LastKernelSwitchMs();
        if (ls && Timer::GetRealMs64() - ls > 50) {
            // the donation on the exempt path must be real. kls_relax_sleep_ms only pause-spins when the
            // lock is not held, and SleepMs does nothing for a user task, so both left the kernel starved.
            // donate directly when kls is not held, and do not add a sleep back: the old 1 ms HLT on every
            // starved syscall was much worse.
            if (kls_exempt) {
                // a queued power action or the 1 s power/autosave poll gets a
                // targeted slice even when the general donation valve is off.
                if (!PowerManager::PumpKick() &&
                    !Scheduler::DonateToKernelProcs(1) &&
                    Scheduler::DonateEnabled()) {
                    Scheduler::SleepMs(1);
                }
            } else if (Scheduler::DonateEnabled()) {
                kls_relax_sleep_ms(1);
            }
        }
    }

    // amd64 syscall abi: nr in rax, args in rdi, rsi, rdx, r10, r8 and r9. The frame keeps r9
    // untouched, which the child function of musl's clone needs, so clone does not need the
    // g_user_syscall_*_save shim.
    uint64_t _nr_dbg = frame->rax;
    int kp_fdtype = -1;
    if (g_klsprof && (_nr_dbg == 0 || _nr_dbg == 9 || _nr_dbg == 77 || _nr_dbg == 3)) {
        LinuxProcess* rp = LinuxSyscall::Current();
        int rfd = (int)(_nr_dbg == 9 ? frame->r8 : frame->rdi);
        if (rp && rfd >= 0 && rfd < LINUX_MAX_FDS && rp->fds[rfd].open) kp_fdtype = (int)rp->fds[rfd].type;
    }
    uint64_t kp_body0 = (g_klsprof && !kls_exempt) ? kp_tsc() : 0;
    const uint64_t st_nr = frame->rax, st_a[4] = { frame->rdi, frame->rsi, frame->rdx, frame->r10 };
    int64_t result = no_lp ? -3 : SyscallEntryX64Handler(
        frame->rax,
        frame->rdi, frame->rsi, frame->rdx,
        frame->r10, frame->r8,  frame->r9);
    if (g_strace_name[0]) strace_line(running, st_nr, st_a, result, current_frame_rewritten);
    if (kp_body0 && kp_fdtype >= 0 && kp_fdtype < 24) {
        // [klsfd] (kurono.klsprof=1): kls-held body time of mmap/ftruncate/close by fd type
        int r = _nr_dbg == 9 ? 0 : _nr_dbg == 77 ? 1 : _nr_dbg == 3 ? 2 : -1;
        if (r >= 0) {
            uint64_t d = kp_tsc() - kp_body0;
            __atomic_add_fetch(&g_kp_fdt_n[r][kp_fdtype], 1u, __ATOMIC_RELAXED);
            __atomic_add_fetch(&g_kp_fdt_t[r][kp_fdtype], d, __ATOMIC_RELAXED);
            uint64_t m = g_kp_fdt_m[r][kp_fdtype]; if (d > m) g_kp_fdt_m[r][kp_fdtype] = d;
        }
    }
    if (g_klsprof) {
        int h = kp_hot(_nr_dbg);
        if (h >= 0) {
            int k = current_frame_rewritten ? 4 : result > 0 ? 0 : result == 0 ? 1 : result == -11 ? 2 : 3;
            __atomic_add_fetch(&g_kp_res[h][k], 1u, __ATOMIC_RELAXED);
            if (h == 0 && kp_fdtype >= 0 && kp_fdtype < 24) __atomic_add_fetch(&g_kp_rdtype[kp_fdtype][k], 1u, __ATOMIC_RELAXED);
        }
    }

    if (false) {
        LinuxProcess* ep = LinuxSyscall::Current();
        bool interesting = (_nr_dbg == 56 || result == -11 || result == -12);
        // also trace mmap(9)/mprotect(10)/munmap(11) around the SwComposite spawn
        // to see the stack setup sequence + returned addresses.
        bool mm = (_nr_dbg == 9 || _nr_dbg == 10 || _nr_dbg == 11) &&
                  ep && ep->pid == 103;
        if (interesting || mm) {
            static int neag = 0;
            if (neag++ < 900) {
                SerialLogger::Log("[eag] pid="); SerialLogger::LogDec(ep ? ep->pid : -1);
                SerialLogger::Log(" nr="); SerialLogger::LogDec((int)_nr_dbg);
                SerialLogger::Log(" a0="); SerialLogger::LogHex((uint32_t)frame->rdi);
                SerialLogger::Log(" a1="); SerialLogger::LogHex((uint32_t)frame->rsi);
                SerialLogger::Log(" a2="); SerialLogger::LogHex((uint32_t)frame->rdx);
                SerialLogger::Log(" a3="); SerialLogger::LogHex((uint32_t)frame->r10);
                SerialLogger::Log(" ret="); SerialLogger::LogHex((uint32_t)(uint64_t)result);
                SerialLogger::Log("\r\n");
            }
        }
    }

    if (!current_frame_rewritten) {
        frame->rax = (uint64_t)(int64_t)result;
        Process* current = Scheduler::GetCurrentProcess();
        if (Userspace::IsActive() && current && current->is_user() &&
            __atomic_load_n(&current->state.v, __ATOMIC_ACQUIRE) == Process_Terminated) {
            // ended while it was in this call, by a kill or a sibling's exec: it must not go on in its
            // program until the next tick. its exit_group found no record and returned
            if (!switch_to_ready_user(frame) && SMP::CpuIndex() != 0) {
                if (Scheduler::SchedV2()) Scheduler::ReleaseOnCpu(current);
                SMP::ApIdleFrame(frame);
                current_frame_rewritten = true;
            }
        } else if (Userspace::IsActive() && current && current->is_user()) {
            Scheduler::SaveUserFrame(current, frame, 2);   // site 2 = syscall exit
            // the blanket charge every 10 syscalls regressed startup, so the charge lives on the spurious
            // path instead. signal delivery at the syscall boundary needs the shared handler table, so on the
            // exempt path take the lock only when a signal is actually pending.
            if (kls_exempt) {
                LinuxProcess* lp = LinuxSyscall::Current();
                if (lp && (lp->sig_pending & ~lp->sig_blocked)) {
                    kls_lock();
                    LinuxSyscall::DeliverPendingSignals(frame);
                    kls_unlock();
                }
            } else {
                LinuxSyscall::DeliverPendingSignals(frame);
            }
            // timer preempt only fires in ring 3, so a thread living in syscalls
            // (firefox's poll loop) starved its pinned siblings. preempt at exit.
            if (!current_frame_rewritten && Scheduler::SliceExpired()) {
                Scheduler::SaveUserFrame(current, frame, 2);   // keep any signal rewrite
                switch_to_ready_user(frame);
            }
        }
    }

    current_syscall_frame = nullptr;

    // release BEFORE a session unwind: HandleProcessExit longjmps away and
    // would leave the kls lock held forever. exempt syscalls never took it.
    if (!kls_exempt) kls_unlock();

    // kmemx idle scan (see the x64 exit above): bsp syscall exit is the
    // reliable horn while a user workload starves the kernel workers.
    if (SMP::CpuIndex() == 0) KMemX::BackgroundTick();
    if (Scheduler::SchedV2()) {   // leak detector: a syscall must leave this cpu not owning kls.
        uint32_t lc = SMP::CpuIndex(); if (lc >= SMP_MAX_CPUS) lc = 0;
        if (__atomic_load_n(&g_kls_word, __ATOMIC_RELAXED) == lc + 1u) {
            static uint32_t s_leak = 0;
            if (s_leak++ < 6) {
                SerialLogger::Log("[kls] LEAK after nr="); SerialLogger::LogDec((int)_nr_dbg);
                SerialLogger::Log(" depth="); SerialLogger::LogDec(g_kls_depth[lc]);
                SerialLogger::Log(" exempt="); SerialLogger::LogDec((int)kls_exempt);
                SerialLogger::Log(" cpu="); SerialLogger::LogDec((int)lc);
                SerialLogger::Log("\r\n");
            }
        }
    }

    if (SMP::CpuIndex() == 0) Scheduler::KprocLatReport();   // kplat, see the int 0x80 path

    if (resume_userspace_session) {
        Userspace::HandleProcessExit(resume_userspace_exit_code);
    }

    { uint32_t xc = SMP::CpuIndex(); if (xc < SMP_MAX_CPUS) g_x64_entry[xc] = false; }
    HAL::DisableInterrupts();
}

// rate-limited enosys trace shared by the i386 default and x64 translation miss. a small ring of
// recent numbers log a repeated miss once instead of thousands of times; a new number logs.
// logs.
int AppSandboxSlotProfile(int slot) {
    return (slot >= 0 && slot < LINUX_MAX_PROCS) ? g_proc_appprof[slot] : 0;
}
int AppSandboxCurrentProfile() {
    LinuxProcess* p = LinuxSyscall::Current();
    return p ? AppSandboxSlotProfile(LinuxSyscall::SlotOf(p)) : 0;
}
int AppSandboxProfileOfTask(Process* task) {
    int li = task ? find_process_index_by_task(task) : -1;
    return AppSandboxSlotProfile(li);
}
int AppSandboxProfileOfLpid(uint32_t lpid) {
    LinuxProcess* p = lpid ? proc_lp_by_pid(lpid) : nullptr;
    return p ? AppSandboxSlotProfile(LinuxSyscall::SlotOf(p)) : 0;
}

void LinuxSyscall::LogEnosys(uint64_t nr, const char* name) {
    { int ap = AppSandboxCurrentProfile(); if (ap) AppSandbox::NoteEnosys(ap, (int)nr); }
    static uint32_t seen[32] = {};
    static int      seen_head = 0;
    uint32_t key = (uint32_t)nr;
    for (int i = 0; i < 32; i++) {
        if (seen[i] == key + 1) return;  // already logged this nr
    }
    seen[seen_head] = key + 1;           // +1 so a zeroed slot never matches nr 0
    seen_head = (seen_head + 1) & 31;
    SerialLogger::Log("[kls] ENOSYS nr=");
    SerialLogger::LogDec((int)nr);
    if (name && name[0]) {
        SerialLogger::Log(" ");
        SerialLogger::Log(name);
    }
    SerialLogger::Log("\r\n");
}

// headless syscall-abi self-test (gated by kurono.klstest). exercises a
// representative syscall from each tier through Dispatch and logs PASS/FAIL per
// check. runs in kernel context where identity-mapped low memory is directly
// dereferenceable, so user-pointer args can point at kernel stack buffers.
int LinuxSyscall::SelfTest() {
    int fails = 0;
    auto check = [&](const char* name, bool ok) {
        SerialLogger::Log(ok ? "[klstest] PASS " : "[klstest] FAIL ");
        SerialLogger::Log(name);
        SerialLogger::Log("\r\n");
        if (!ok) fails++;
    };

    // stand up a throwaway linux process so Current() resolves and fd allocation
    // works; remember + restore the caller's current index.
    int saved = GetCurrentIndex();
    int idx = CreateProcess("klstest", 4242, 4243);
    if (idx < 0) { check("create_test_process", false); return 1; }
    SetCurrent(idx);

    // Tier 9: identity. setuid/setgid then read back via the LinuxProcess.
    Dispatch(LSYS_SETUID_, 1234, 0, 0, 0, 0);
    Dispatch(LSYS_SETGID_, 5678, 0, 0, 0, 0);
    check("setuid_getuid", sys_getuid() == 1234);
    check("setgid_getgid", sys_getgid() == 5678);
    {
        uint32_t r = 0, e = 0, s = 0;
        Dispatch(LSYS_GETRESUID, (uint64_t)(uintptr_t)&r, (uint64_t)(uintptr_t)&e,
                 (uint64_t)(uintptr_t)&s, 0, 0);
        check("getresuid", r == 1234 && e == 1234);
        check("setfsuid_returns_prev", Dispatch(LSYS_SETFSUID, 99, 0, 0, 0, 0) == 1234);
        check("getgroups_zero", Dispatch(LSYS_GETGROUPS, 0, 0, 0, 0, 0) == 0);
    }

    // Tier 3: scheduler/priority. nice biasing is read/written on the backing
    //    kernel Process; this throwaway LinuxProcess has task==nullptr, so the
    //    handler correctly leaves nice at the default and getpriority reports
    // 20-0=20. (the nice round-trip itself is exercised by a real process.)
    {
        Dispatch(LSYS_SETPRIORITY, 0, 0, (uint64_t)(int64_t)5, 0, 0);  // no-op (no task)
        int64_t gp = Dispatch(LSYS_GETPRIORITY, 0, 0, 0, 0, 0);
        check("getpriority_default_no_task", gp == 20);
        check("sched_prio_max_fifo", Dispatch(LSYS_SCHED_GET_PRIORITY_MAX, 1, 0, 0, 0, 0) == 99);
        check("sched_prio_min_normal", Dispatch(LSYS_SCHED_GET_PRIORITY_MIN, 0, 0, 0, 0, 0) == 0);
        check("sched_getscheduler_normal", Dispatch(LSYS_SCHED_GETSCHEDULER, 0, 0, 0, 0, 0) == 0);
        check("capget_null_efault", Dispatch(LSYS_CAPGET, 0, 0, 0, 0, 0) == -14);
    }

    // Tier 10: statfs fills a sane struct (f_type + f_namelen).
    {
        uint8_t sb[128];
        for (int i = 0; i < 128; i++) sb[i] = 0xAB;
        int64_t r = Dispatch(LSYS_STATFS_, 0, (uint64_t)(uintptr_t)sb, 0, 0, 0);
        uint64_t* w = (uint64_t*)sb;
        check("statfs_ok", r == 0 && w[1] == 4096 && *(uint64_t*)(sb + 56) == 255);
        check("sysfs_count", Dispatch(LSYS_SYSFS, 3, 0, 0, 0, 0) == 1);
    }

    // Tier 6: mincore marks pages resident; mlock/mlockall accept.
    {
        uint8_t vec[4] = {0, 0, 0, 0};
        int64_t r = Dispatch(LSYS_MINCORE, 0x20000000ULL, 4096 * 3,
                             (uint64_t)(uintptr_t)vec, 0, 0);
        check("mincore_resident", r == 0 && vec[0] == 1 && vec[2] == 1);
        check("mlockall_ok", Dispatch(LSYS_MLOCKALL, 0, 0, 0, 0, 0) == 0);
        check("get_mempolicy_default", Dispatch(LSYS_GET_MEMPOLICY, 0, 0, 0, 0, 0) == 0);
    }

    // Tier 4: xattr reports the right "absent/unsupported" errnos.
    check("getxattr_enodata", Dispatch(LSYS_GETXATTR, 0, 0, 0, 0, 0) == -61);
    check("setxattr_eopnotsupp", Dispatch(LSYS_SETXATTR, 0, 0, 0, 0, 0) == -95);
    check("listxattr_zero", Dispatch(LSYS_LISTXATTR, 0, 0, 0, 0, 0) == 0);

    // Tier 7: rt_sigpending reports the (empty) pending mask; kill self posts.
    {
        uint64_t set = 0xDEAD;
        Dispatch(LSYS_RT_SIGPENDING, (uint64_t)(uintptr_t)&set, 8, 0, 0, 0);
        check("rt_sigpending_empty", set == 0);
        check("pause_eintr", Dispatch(LSYS_PAUSE, 0, 0, 0, 0, 0) == -4);
    }

    // Tier 8: times returns a tick count; alarm reports no prior alarm.
    {
        uint64_t tms[4] = {1, 1, 1, 1};
        int64_t r = Dispatch(LSYS_TIMES, (uint64_t)(uintptr_t)tms, 0, 0, 0, 0);
        check("times_ok", r >= 0 && tms[2] == 0 && tms[3] == 0);
        check("alarm_zero", Dispatch(LSYS_ALARM, 5, 0, 0, 0, 0) == 0);
        check("getitimer_ok", Dispatch(LSYS_GETITIMER, 0, 0, 0, 0, 0) == 0);
    }

    // Tier 2/1: dup3 rejects oldfd==newfd; vmsplice consumes 0; fadvise ok.
    check("dup3_einval_same", Dispatch(LSYS_DUP3, 1, 1, 0, 0, 0) == -22);
    check("vmsplice_zero", Dispatch(LSYS_VMSPLICE, 0, 0, 0, 0, 0) == 0);
    check("posix_fadvise_ok", Dispatch(LSYS_POSIX_FADVISE, 0, 0, 0, 0, 0) == 0);
    check("seccomp_enosys", Dispatch(LSYS_SECCOMP, 0, 0, 0, 0, 0) == -38);

    // Tier 11: ptrace(TRACEME) accepted; an unsupported request is ENOSYS.
    check("ptrace_traceme_eperm", Dispatch(LSYS_PTRACE, 0, 0, 0, 0, 0) == -1);
    check("ptrace_attach_enosys", Dispatch(LSYS_PTRACE, 16 /*ATTACH*/, 0, 0, 0, 0) == -38);

    // Tier 6: mremap grow-with-move actually returns a new usable region.
    {
        int64_t base = sys_mmap(0, 4096, 0x3, 0x22, -1, 0);  // anon rw
        if (base > 0) {
            *(volatile uint32_t*)(uintptr_t)base = 0xCAFEF00D;
            int64_t grown = Dispatch(LSYS_MREMAP, (uint64_t)base, 4096, 8192,
                                     1 /*MAYMOVE*/, 0);
            bool ok = grown > 0 &&
                      *(volatile uint32_t*)(uintptr_t)grown == 0xCAFEF00D;
            check("mremap_grow_copies", ok);
            if (grown > 0) sys_munmap((uintptr_t)grown, 8192);
        } else {
            check("mremap_grow_copies(skipped-no-mmap)", true);
        }
    }

    // tear down the throwaway process + restore the caller's current index.
    DestroyProcess(idx);
    SetCurrent(saved);

    SerialLogger::Log("[klstest] ");
    SerialLogger::LogDec(fails);
    SerialLogger::Log(" FAILED\r\n");
    return fails;
}

//  init

void LinuxSyscall::Init() {
    Kpty::Init();   // pair 0 = the legacy single session
    KernelVMM::SetAddressSpaceDestroyHook(rext_release_as);   // item 10
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        procs[i].active = false;
        procs[i].pid = 0;
    }
    for (uint32_t c = 0; c < SMP_MAX_CPUS; c++) current_proc_cpu[c] = -1;  // none, every cpu
    console_head = 0;
    console_tail = 0;
    stdin_head = 0;
    stdin_tail = 0;
    HAL::RegisterSystemCallHandler(LinuxInt80Entry);
    // wires unix socket data delivery to the poll wakeup. A poll or ppoll waiter parked on a
    // socket wakes as soon as data lands in its rx ring, for example in the wayland and dbus
    // handshakes, instead of waiting for the timer of about 8 ms.
    UnixSocket::SetDataReadyHook(poll_wake_unixsd);
    UnixSocket::SetKlsHeldHook(kls_held_here);   // sends into in-kernel servers need kls
    SerialLogger::SetDeferHook(kls_held_here);   // uart bytes of lines logged under kls wait for the release
    SerialLogger::Log("[LinuxSyscall] Initialized\r\n");
}


//  process management

char g_next_cwd[LINUX_PATH_MAX];
void sched_trace_dump() {
    static uint64_t s_last = 0;
    uint64_t now = Timer::GetRealMs64();
    if (now - s_last < 3000) return;
    s_last = now;
    // snapshot under the scheduler lock, print afterwards: the walk must not
    // race a reap, and the serial output must not run with the lock held.
    struct Row { uint32_t pid; uint8_t st, c, u, a, h, x; int8_t r, q; uint32_t t, f, n, v, ls; uint64_t rip; };
    static Row rows[48];
    static int cur[SMP_MAX_CPUS];
    int nr = 0;
    {
        uint64_t sf; Scheduler::StateLock(&sf);
        for (Process* p = Scheduler::ready_queue; p && nr < 48; p = p->next) {
            if (!p->is_user()) continue;
            Row& w = rows[nr++];
            int oncpu = -1;
            for (uint32_t c = 0; c < SMP::CpuCount(); c++) { PerCpu* pc = SMP::ByIndex(c); if (pc && pc->current == p) oncpu = (int)c; }
            w.pid = p->pid; w.st = (uint8_t)p->state; w.t = p->sleep_ticks; w.c = p->on_cpu; w.r = (int8_t)oncpu;
            w.u = p->last_run_cpu; w.q = (int8_t)Scheduler::DebugReleasePendingCpu(p); w.a = p->cpu_affinity;
            w.f = p->flags; w.n = (uint32_t)p->user_frame.rax; w.h = p->has_user_frame; w.x = (uint8_t)p->last_save_site;
            w.v = p->save_seq; w.ls = p->last_load_seq; w.rip = p->user_frame.rip;
        }
        for (uint32_t c = 0; c < SMP::CpuCount() && c < SMP_MAX_CPUS; c++) {
            PerCpu* pc = SMP::ByIndex(c);
            cur[c] = pc && pc->current ? (int)pc->current->pid : -1;
        }
        Scheduler::StateUnlock(sf);
    }
    SerialLogger::Log("[stasks] t="); SerialLogger::LogDec((int)now);
    for (int i = 0; i < nr; i++) {
        Row& w = rows[i];
        SerialLogger::Log(" "); SerialLogger::LogDec((int)w.pid);
        SerialLogger::Log(":s"); SerialLogger::LogDec(w.st);
        SerialLogger::Log("t"); SerialLogger::LogDec((int)w.t);
        SerialLogger::Log("c"); SerialLogger::LogDec(w.c);
        SerialLogger::Log("r"); SerialLogger::LogDec(w.r);
        SerialLogger::Log("u"); SerialLogger::LogDec(w.u);
        SerialLogger::Log("q"); SerialLogger::LogDec(w.q);
        SerialLogger::Log("a"); SerialLogger::LogHex(w.a);
        SerialLogger::Log("f"); SerialLogger::LogHex(w.f);
        SerialLogger::Log("n"); SerialLogger::LogDec((int)w.n);
        SerialLogger::Log("h"); SerialLogger::LogDec(w.h);
        SerialLogger::Log("x"); SerialLogger::LogDec(w.x);
        SerialLogger::Log("v"); SerialLogger::LogDec((int)w.v);
        SerialLogger::Log("/"); SerialLogger::LogDec((int)w.ls);
        SerialLogger::Log("@"); SerialLogger::LogHex64(w.rip);
    }
    SerialLogger::Log("\r\n");
    SerialLogger::Log("[scpus]");
    for (uint32_t c = 0; c < SMP::CpuCount() && c < SMP_MAX_CPUS; c++) {
        SerialLogger::Log(" c"); SerialLogger::LogDec((int)c);
        SerialLogger::Log("="); SerialLogger::LogDec(cur[c]);
        SerialLogger::Log(SMP::DebugIdle(c) ? "h" : "");
    }
    SerialLogger::Log("\r\n");
    // waiter table: copy under the futex lock, print after.
    struct WRow { uint32_t pid, uaddr, e; bool rp; int32_t d; };
    static WRow wr[48];
    int wn = 0;
    {
        SpinLockGuard fg(g_futex_lock);
        for (int i = 0; i < lsx::g_ftx_hi && wn < 48; i++) {
            FutexWaiter* w = &g_futex_waiters[i];
            if (!w->active || !w->task) continue;
            wr[wn++] = { w->task->pid, (uint32_t)w->uaddr, w->expected_val, w->repoll,
                         (int32_t)(w->deadline_ms ? (int64_t)(w->deadline_ms - now) : -1) };
        }
    }
    SerialLogger::Log("[swait]");
    for (int i = 0; i < wn; i++) {
        SerialLogger::Log(" "); SerialLogger::LogDec((int)wr[i].pid);
        SerialLogger::Log("@"); SerialLogger::LogHex(wr[i].uaddr);
        SerialLogger::Log("e"); SerialLogger::LogHex(wr[i].e);
        SerialLogger::Log(wr[i].rp ? "R" : "");
        SerialLogger::Log("d"); SerialLogger::LogDec((int)wr[i].d);
    }
    SerialLogger::Log("\r\n");
}

// sched=2 asynchronous fatal signals from a ring-3 interrupt on an AP, for a program spinning
// without syscalls. only fatal defaults are taken here; handled signals stay at the syscall
// boundary because the sigframe lacks fpu and DF state. the group is killed through the scheduler
// and the record is finished by the heartbeat under kls.
bool g_irqkill_self = true;   // kurono.irqkillself=0 restores the old refused kill
void LinuxSyscall::SetIrqKillSelf(bool on) { g_irqkill_self = on; }
void LinuxSyscall::EnableTimerPreemption() {
    Scheduler::SetTaskFreeHook(linux_task_free_hook, linux_task_referenced);   // sched=2 reaping
    Scheduler::SetIrqSignalHook(linux_irq_sig_pending, linux_irq_signal);   // sched=2 async fatal signals
    HAL::RegisterIRQHandler(0, kls_timer_preempt);
    Scheduler::SetApFutexMaintHook(kls_ap_futex_maint);
}


int LinuxSyscall::AllocFd(LinuxProcess* p) {
    FdTabHdr* h = fdt_hdr(p->fds);
    SpinLockGuard g(h->lock);
    return fd_alloc_locked(p->fds, h, 0);
}

void LinuxSyscall::InitStdFds(LinuxProcess* p) {
    // stdin
    p->fds[0].type = LFD_CONSOLE;
    p->fds[0].backend_fd = 0;
    fd_set_path(&p->fds[0], "/dev/stdin");
    p->fds[0].flags = L_O_RDONLY;
    p->fds[0].offset = 0;
    p->fds[0].open = true;

    // stdout
    p->fds[1].type = LFD_CONSOLE;
    p->fds[1].backend_fd = 1;
    fd_set_path(&p->fds[1], "/dev/stdout");
    p->fds[1].flags = L_O_WRONLY;
    p->fds[1].offset = 0;
    p->fds[1].open = true;

    // stderr
    p->fds[2].type = LFD_CONSOLE;
    p->fds[2].backend_fd = 2;
    fd_set_path(&p->fds[2], "/dev/stderr");
    p->fds[2].flags = L_O_WRONLY;
    p->fds[2].offset = 0;
    p->fds[2].open = true;
}

// linux paths get translated to kurono paths transparently:
//   /proc/...     -> /system/proc/...
//   /dev/...      -> /system/dev/...
//   /etc/...      -> /system/etc/...
//   /tmp/...      -> /system/tmp/...
//   /run/...      -> /system/run/...
//   /var/log/...  -> /system/log/...
//   /var/...      -> /system/var/...
//   /usr/lib/...  -> /system/lib/...
//   /usr/lib64/.. -> /system/lib/...
//   /usr/bin/...  -> /system/bin/...
//   /usr/share/.. -> /system/share/...
//   /lib/...      -> /system/lib/...
//   /lib64/...    -> /system/lib/...
//   /sbin/...     -> /system/bin/...
//   /bin/...      -> /system/bin/...
//   /sys/...      -> /system/sys/...
//   /home/...     -> passthrough (/home/user is shared)
//   /apps/...     -> passthrough
//   /system/...   -> passthrough
//   /linux/...    -> passthrough (legacy debian rootfs)
// translation is invisible to the caller - they pass the linux path they
// expect, kurono serves from the kurono path.

// on-demand firmware: a miss under /system/lib/firmware may be materialized
// from the KURONO partition store for this container's family. the embedded
// set (if this kernel has one) is already in KVFS and wins.
namespace lsx {
void kld_fw_resolved(char* resolved, int max_len, LinuxProcess* p) {
    if (!p || !p->task || !ls_starts(resolved, "/system/lib/firmware/"))
        return;
    if (!KldFw::EnsureFile(resolved, p->task->address_space,
                           p->task->exe_path[0] ? p->task->exe_path : p->task->name))
        ls_scpy(resolved, "/system/lib/firmware/.kld-fw-refused", max_len);
}
}  // namespace lsx


bool g_nocloexec = false;   // kurono.nocloexec=1 makes execve keep every fd.
bool g_conn_park = true;    // kurono.connpark=0: the old ring-0 connect busy-wait (a/b)

static inline void fd_mark_cloexec(LinuxProcess* p, int fd) {
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS) return;
    SpinLockGuard g(fdt_hdr(p->fds)->lock);   // an elided F_SETFD may be rewriting the same flag word
    if (p->fds[fd].open) p->fds[fd].flags |= L_FD_CLOEXEC;
}

int64_t LinuxSyscall::CurrentSyscallNr() {
    InterruptFrame* f = current_syscall_frame;
    return f ? (int64_t)f->rax : -1;
}
uint64_t LinuxSyscall::CurrentSyscallUserRip() {
    InterruptFrame* f = current_syscall_frame;
    if (!f) return 0;
    uint64_t ra = 0;   // the return address sits at the top of the user stack
    if (UAccess::CopyFromUser(&ra, f->rsp, sizeof(ra)) == 0) return ra;
    return 0;
}

int64_t LinuxSyscall::Dispatch(uint64_t eax, uint64_t ebx, uint64_t ecx,
                               uint64_t edx, uint64_t esi, uint64_t edi) {
    int rsv_owner = fd_owner();   // taken now: a park switches the cpu to another thread before we return
    int64_t r = DispatchInner(eax, ebx, ecx, edx, esi, edi);
    fd_rsv_release(rsv_owner);   // slots this call reserved but never filled go back to the pool
    if (g_ptytrace && !(eax == LSYS_WAITPID && r == 0) && (eax == LSYS_SETPGID || eax == LSYS_SETSID || eax == LSYS_WAITPID || eax == LSYS_KILL_)) {
        LinuxProcess* tp = Current();
        static uint32_t tn = 0;
        if (tp && tp->pid >= 100 && tn++ < 400) {   // job control trace
            SerialLogger::Log("[jc] pid="); SerialLogger::LogDec((int)tp->pid);
            SerialLogger::Log(eax == LSYS_SETPGID ? " setpgid" : eax == LSYS_SETSID ? " setsid" : eax == LSYS_WAITPID ? " wait4" : " kill");
            SerialLogger::Log(" a="); SerialLogger::LogDec((int)ebx);
            SerialLogger::Log(" b="); SerialLogger::LogDec((int)ecx);
            SerialLogger::Log(" c="); SerialLogger::LogHex((uint32_t)edx);
            SerialLogger::Log(" r="); SerialLogger::LogDec((int)r);
            SerialLogger::Log("\r\n");
        }
    }
    if (r < 0) return r;
    switch (eax) {
    case LSYS_EPOLL_CREATE1: case LSYS_INOTIFY_INIT1:
        if (ebx & 0x80000) fd_mark_cloexec(Current(), (int)r);
        break;
    case LSYS_EVENTFD2: case LSYS_TIMERFD_CREATE: case LSYS_SOCKET:
        if (ecx & 0x80000) fd_mark_cloexec(Current(), (int)r);
        break;
    case LSYS_SIGNALFD4: case LSYS_ACCEPT4:
        if (esi & 0x80000) fd_mark_cloexec(Current(), (int)r);
        break;
    case LSYS_MEMFD_CREATE:
        if (ecx & LMFD_CLOEXEC) fd_mark_cloexec(Current(), (int)r);
        break;
    case LSYS_DUP3:
        if (edx & 0x80000) fd_mark_cloexec(Current(), (int)r);
        break;
    // LSYS_PIPE2 / LSYS_SOCKETPAIR apply O_CLOEXEC inside their handlers (from the fds they
    // allocated), not by re-reading the user array here.
    default: break;
    }
    return r;
}

// a normal user may only set its effective uid to its current uid; any change
// (notably setuid(0)) is an explicit sudo-style request and goes through the
// admin gate. this also closes the old hole where setuid(0) simply worked.
static bool admin_identity_change(LinuxProcess* lp, uint32_t new_euid) {
    if (!lp) return true;
    if (new_euid == (uint32_t)-1 || new_euid == lp->euid || lp->euid == 0) return true;
    return AdminGate::Authorize("change process identity", "setuid to a different account");
}

// SMAP: `struct msghdr` and the iov array it points at are user memory. sendmsg/
// recvmsg walked them through raw ring-0 loads; a recvmsg can park (unix_recv_wait),
// so an AC window cannot span the call - copy both structs into kernel memory once
// instead, and write the result fields back through UAccess.
namespace {
struct MsghdrKernelCopy {
    uint64_t name, namelen, iov, iovlen, ctl, ctllen;
    uint32_t flags;
    LinuxIovec small[16];
    LinuxIovec* vecs;
    MsghdrKernelCopy(uintptr_t m, bool* ok) : vecs(small) {
        *ok = false;
        if (!m) return;
        uint64_t k[7];   // x86_64 msghdr is 56 bytes: name,namelen,iov,iovlen,ctl,ctllen,flags
        if (UAccess::CopyFromUser(k, m, sizeof(k)) != 0) return;
        name = k[0]; namelen = k[1]; iov = k[2]; iovlen = k[3];
        ctl = k[4]; ctllen = k[5]; flags = (uint32_t)k[6];
        if (iov && iovlen) {
            if (iovlen > 1024) return;                    // UIO_MAXIOV
            if (iovlen > 16) {
                vecs = (LinuxIovec*)KernelHeap::Alloc(iovlen * sizeof(LinuxIovec));
                if (!vecs) return;
            }
            if (UAccess::CopyFromUser(vecs, iov, iovlen * sizeof(LinuxIovec)) != 0) return;
        } else {
            iovlen = 0;
        }
        *ok = true;
    }
    ~MsghdrKernelCopy() { if (vecs != small) KernelHeap::Free(vecs); }
    MsghdrKernelCopy(const MsghdrKernelCopy&) = delete;
    MsghdrKernelCopy& operator=(const MsghdrKernelCopy&) = delete;
};
}  // namespace

namespace {
struct SyncVolCtx {
    Ext4Vol* done[16];
    int n;
    int rc;
};
void sync_vol_cb(const char* path, Ext4Vol* v, uint8_t flags, void* arg) {
    (void)path; (void)flags;
    SyncVolCtx* c = (SyncVolCtx*)arg;
    if (!v) return;
    for (int i = 0; i < c->n; i++) if (c->done[i] == v) return;
    if (c->n < 16) c->done[c->n++] = v;
    int r = v->Sync();
    if (r == -2) c->rc = -5;   // device flush failed -> EIO
}
int ls_flush_mounted_volumes() {
    SyncVolCtx sc;
    memset(&sc, 0, sizeof(sc));
    if (MountTable::Any()) MountTable::ForEach(sync_vol_cb, &sc);
    int lr = Ext4Sync();   // legacy volume (-1 when unmounted)
    if (lr == -2) sc.rc = -5;
    return sc.rc;
}
}  // namespace

static int sys_path_set(char* d, int cap, const char* s) {
    if (!d || cap <= 0) return -22;
    int i = 0;
    if (s) { while (s[i] && i < cap - 1) { d[i] = s[i]; i++; } }
    d[i] = 0;
    return (!s || s[i] == 0) ? 0 : -36;
}

int64_t LinuxSyscall::DispatchInner(uint64_t eax, uint64_t ebx, uint64_t ecx,
                                uint64_t edx, uint64_t esi, uint64_t edi) {
    (void)esi; (void)edi;
    // resolve a path (or an fd's recorded path) through the mount table: 1 = mount
    // hit (mp/rp filled), 0 = KVFS/legacy path (rp resolved), <0 error.
    auto meta_path = [](const char* path, bool follow, KMountPath* mp,
                        char* rp, int rplen) -> int {
        int rr = LinuxSyscall::ResolvePath(path, rp, rplen, Current());
        if (rr < 0) return rr;
        if (!MountTable::Any()) return 0;
        int mr = MountTable::Resolve(rp, follow, mp);
        if (mr < 0) return mr;
        if (sys_path_set(rp, rplen, mp->full) < 0) return -36;
        return mp->hit ? 1 : 0;
    };
    (void)meta_path;
    // utime, utimes and futimesat: set the given seconds, or now
    auto set_times = [&meta_path](const char* path, int64_t at, int64_t mt) -> int64_t {
        PathBuf rp; KMountPath mp;
        if (!rp.ok()) return -12;
        int mr = meta_path(path, true, &mp, rp, KVFS_MAX_PATH);
        if (mr < 0) return mr;
        if (!AdminGate::AuthorizePathWrite(rp, "utimes")) return -1;
        InoAttribOnExit ino_attr(rp);
        if (mr > 0) return MountTable::VolSetMeta(mp.m, mp.rest, -1, -1, -1, at, mt);
        if (Ext4::IsMounted() && !KVFS::Exists(rp)) return Ext4::SetMeta(rp, -1, -1, -1, at, mt);
        KVFSNode* n = KVFS::Resolve(rp);
        if (!n) return -2;
        n->accessed = (uint32_t)at; n->modified = (uint32_t)mt;
        return 0;
    };
    // Teardown-race fix (A): never run a handler for a user task whose linux
    // record was torn down under it; handlers dereference Current().
    if (Scheduler::TermCheck()) {
        Process* rt = Scheduler::GetCurrentProcess();
        if (rt && rt->is_user() && !Current()) return -3;   // -ESRCH
    }

    if (SMP::CpuIndex() == 0) {
        pump_ui_throttled();   // ui pump is bsp-only
        // a SIGKILL the pump just posted to this very thread (task manager end
        // task) is taken at this boundary: return -EINTR before a blocking
        // syscall can park the thread and sit on the kill for its whole timeout.
        // the syscall exit delivers it through the fatal-signal path.
        LinuxProcess* kp = Current();
        if (kp && (kp->sig_pending & ~kp->sig_blocked & (1ull << 9)) && eax != LSYS_EXIT && eax != LSYS_EXIT_GROUP)
            return -4;
    }

    switch (eax) {
        case LSYS_EXIT: {
            int32_t er = 0;
            const int w = leader_exit_waits((uint32_t)ebx, &er);
            return w == 1 ? er : w == 2 ? sys_exit_group((uint32_t)er) : sys_exit(ebx);
        }
        case LSYS_SHMGET: case LSYS_SHMAT: case LSYS_SHMCTL:
        case LSYS_SEMGET: case LSYS_SEMOP: case LSYS_SEMTIMEDOP: case LSYS_SEMCTL:
        case LSYS_MSGGET: case LSYS_MSGSND: case LSYS_MSGRCV: case LSYS_MSGCTL:
            return sysv_dispatch((uint32_t)eax, ebx, ecx, edx, esi, edi);
        case LSYS_SHMDT: {
            uint64_t len = 0;
            const int r = sysv_shmdt_len(ebx, &len);
            return r ? r : sys_munmap(ebx, len);
        }
        case LSYS_MKNOD: {   // mknod(path, mode, dev)
            LinuxProcess* lp = Current();
            char first = 0;
            if (!lp) return -1;
            if (UAccess::CopyFromUser(&first, ebx, 1) != 0) return -14;
            if (!first) return -2;
            PathBuf rp;
            if (!rp.ok()) return -12;
            int rr = ResolvePath((const char*)(uintptr_t)ebx, rp, KVFS_MAX_PATH, lp);
            if (rr < 0) return rr;
            return do_mknod(lp, rp, (uint32_t)ecx);
        }
        case LSYS_FORK:        return sys_fork();
        case LSYS_READ: {
            int ci = SMP::CpuIndex();
            g_read_direct[ci] = true;
            int32_t r = sys_read((int)ebx, ecx, edx);
            g_read_direct[ci] = false;
            return r;
        }
        case LSYS_READV_X64: {   // see sys_readv: only a plain readv may park
            int ci = SMP::CpuIndex();
            g_readv_direct[ci] = true;
            int32_t r = sys_readv((int)ebx, ecx, edx);
            g_readv_direct[ci] = false;
            return r;
        }
        case LSYS_WRITE: {
            int ci = SMP::CpuIndex();
            g_write_direct[ci] = true;
            int32_t r = sys_write((int)ebx, ecx, edx);
            g_write_direct[ci] = false;
            return r;
        }
        case LSYS_OPEN:        return sys_open(ebx, ecx, edx);
        case LSYS_CLOSE:       return sys_close((int)ebx);
        case LSYS_WAITPID:     return sys_waitpid(ebx, ecx, edx);
        case LSYS_WAITID:      return sys_waitid((int)ebx, (int32_t)ecx, edx, (uint32_t)esi);
        case LSYS_EXECVE:      return sys_execve(ebx, ecx, edx);
        case LSYS_LSEEK: {
            // a block fd seeks with 64 bits (x86_64 entry only: an int 0x80 caller's
            // offset is a sign-extended 32-bit register)
            uint32_t lc = SMP::CpuIndex(); if (lc >= SMP_MAX_CPUS) lc = 0;
            int64_t r64;
            if (g_x64_entry[lc] && blkfd_lseek64(Current(), (int)ebx, (int64_t)ecx, (uint32_t)edx, &r64)) return r64;
            return sys_lseek((int)ebx, (int32_t)ecx, edx);
        }
        case 140: {  // _llseek(fd, offset_hi, offset_lo, result*, whence): i386 64-bit seek
            int fd = (int)ebx;
            int64_t off = (int64_t)(((uint64_t)(uint32_t)ecx << 32) | (uint32_t)edx);
            uintptr_t res = (uintptr_t)esi;
            uint32_t whence = (uint32_t)edi;
            int64_t np = linux_lseek64_impl(fd, off, whence);
            if (np < 0) return np;
            if (!res || !UAccess::OutOk(res, sizeof(int64_t))) return -14;
            if (UAccess::CopyToUser((uint64_t)res, &np, sizeof(np)) != 0) return -14;
            return 0;
        }
        case LSYS_BRK:         return sys_brk(ebx);
        case LSYS_GETPID:      return sys_getpid();
        case LSYS_GETUID:      return sys_getuid();
        case LSYS_GETGID:      return sys_getgid();
        case LSYS_GETEUID:     return sys_geteuid();
        case LSYS_GETEGID:     return sys_getegid();
        case LSYS_GETPPID:     return sys_getppid();
        case LSYS_STAT:        return sys_stat(ebx, ecx);
        case LSYS_FSTAT:       return sys_fstat((int)ebx, ecx);
        case LSYS_UNAME:       return sys_uname(ebx);
        case LSYS_GETCWD:      return sys_getcwd(ebx, ecx);
        case LSYS_CHDIR:       return sys_chdir(ebx);
        case LSYS_MKDIR:       return sys_mkdir(ebx, ecx);
        case LSYS_RMDIR:       return sys_rmdir(ebx);
        case LSYS_UNLINK:      return sys_unlink(ebx);
        case LSYS_ACCESS:      return sys_access(ebx, ecx, 0);
        case LSYS_DUP:         return sys_dup((int)ebx);
        case LSYS_DUP2:        return sys_dup2((int)ebx, (int)ecx);
        case LSYS_IOCTL:       return sys_ioctl((int)ebx, (uint32_t)ecx, edx);
        case LSYS_WRITEV: {    // only a plain writev may park
            g_writev_direct[SMP::CpuIndex()] = true;
            return sys_writev((int)ebx, ecx, edx);
        }
        case LSYS_MMAP:        return sys_mmap(ebx, ecx, edx, esi, (int)edi, 0);
        case LSYS_MUNMAP:      return sys_munmap(ebx, ecx);
        case LSYS_NANOSLEEP:   return sys_nanosleep(ebx, ecx);
        case LSYS_GETDENTS64:  return sys_getdents64((int)ebx, ecx, edx);
        case LSYS_CLOCK_GETTIME: return sys_clock_gettime(ebx, ecx);
        case LSYS_SET_THREAD_AREA: return sys_set_thread_area(ebx);
        case LSYS_EXIT_GROUP:  return sys_exit_group(ebx);

        // mprotect: real - flip page-table perms so w^x jits (rw->rx) work
        case LSYS_MPROTECT:    return sys_mprotect(ebx, ecx, (uint32_t)edx);

        // stubs that return success
        case LSYS_SIGNAL:
        case LSYS_SIGACTION:
            return 0;
        case LSYS_SYNC:   // sync/syncfs: commit + flush every mounted volume + legacy
        {
            int fr = ls_flush_mounted_volumes();
            // the user tree in KURONO.KFS is a snapshot the power worker writes: a
            // sync that returned without one told the caller a file was safe when a
            // power cut would lose it.
            if (!DataFs::Active()) {
                uint32_t ticket = PowerManager::RequestSave();
                bool ok = true;
                uint64_t t0 = Timer::GetRealMs64();
                while (ticket && !PowerManager::SaveDone(ticket, &ok)) {
                    if (Timer::GetRealMs64() - t0 > 60000u) { ok = false; break; }
                    kls_relax_sleep_ms(10);
                }
                if (!ok) fr = PersistStore::SaveShortBytes() ? -28 : -5;   // ENOSPC, else EIO
            }
            return fr;
        }

        // session / process group (real, backed by LinuxProcess fields)
        case LSYS_SETSID: {
            LinuxProcess* p = Current();
            if (!p) return -1;
            // setsid() fails if the caller already leads a process group (ksys_setsid: a process
            // whose pid names an existing group). kurono.pty=0 keeps the old lenient answer.
            if (!g_pty_legacy) {
                if (p->pgid == p->pid) return -1;       // EPERM
                for (int qi = 0; qi < LINUX_MAX_PROCS; qi++)
                    if (procs[qi].active && !procs[qi].exited && &procs[qi] != p && procs[qi].pgid == p->pid) return -1;
            }
            p->sid = p->pid;
            p->pgid = p->pid;
            p->is_session_leader = true;
            p->ctty_pgrp = -1;  // no controlling terminal after setsid
            return (int32_t)p->sid;
        }
        case LSYS_GETPGRP: {
            LinuxProcess* p = Current();
            return p ? (int32_t)p->pgid : -1;
        }
        case LSYS_GETPGID: {
            int target = (int)ebx;
            if (target == 0){
                LinuxProcess* p = Current();
                return p ? (int32_t)p->pgid : -1;
            }
            for (int i = 0; i < LINUX_MAX_PROCS; i++)
                if (procs[i].active && (int)procs[i].pid == target)
                    return (int32_t)procs[i].pgid;
            return -3;  // ESRCH
        }
        case LSYS_SETPGID: {
            int target_pid = (int)ebx;
            int new_pgid   = (int)ecx;
            LinuxProcess* me = Current();
            LinuxProcess* p = nullptr;
            if (target_pid == 0) p = me;
            else for (int i = 0; i < LINUX_MAX_PROCS; i++)
                if (procs[i].active && (int)procs[i].pid == target_pid){ p = &procs[i]; break; }
            if (!p) return -3;
            if (new_pgid == 0) new_pgid = (int)p->pid;
            if (new_pgid < 0) return -22;
            if (!g_pty_legacy && me) {
                // kernel/sys.c setpgid: the caller or one of its children, never a session leader,
                // same session, and the group must be the target's own pid or exist in the session.
                if (p != me && p->ppid != me->pid) return -3;          // ESRCH
                if (p->is_session_leader && p->sid == p->pid) return -1;   // EPERM
                if (p != me && p->sid != me->sid) return -1;
                if (new_pgid != (int)p->pid && !pgrp_in_session(new_pgid, (int)p->sid)) return -1;
            }
            for (int qi = 0; qi < LINUX_MAX_PROCS; qi++)
                if (procs[qi].active && procs[qi].fds == p->fds) procs[qi].pgid = (uint32_t)new_pgid;
            p->pgid = (uint32_t)new_pgid;
            return 0;
        }
        case LSYS_GETSID: {
            int target = (int)ebx;
            if (target == 0){
                LinuxProcess* p = Current();
                return p ? (int32_t)p->sid : -1;
            }
            for (int i = 0; i < LINUX_MAX_PROCS; i++)
                if (procs[i].active && (int)procs[i].pid == target)
                    return (int32_t)procs[i].sid;
            return -3;
        }

        // thread / process metadata. the per-thread id is the scheduler pid of
        // the currently running task (distinct for each clone-thread); only the
        // thread-group leader has tid == pid.
        case LSYS_GETTID: {
            Process* t = Scheduler::GetCurrentProcess();
            if (t && t->is_user()) return (int32_t)lpid_of_task(t);
            return sys_getpid();
        }
        // set_tid_address(tidptr): record the clear-on-exit tid pointer for the
        // current task and return its tid (glibc nptl uses this on the main
        // thread).
        case LSYS_SET_TID_ADDRESS: {
            Process* t = Scheduler::GetCurrentProcess();
            if (t && t->is_user()) {
                t->clear_child_tid = ebx;
                return (int32_t)lpid_of_task(t);
            }
            return sys_getpid();
        }
        case LSYS_TGKILL: {
            KlsRescue kill_rescue;
            if (elided_here()) {   // kill family off kls: phase A here, phase B under kls (kurono.kls.kill=global reverts)
                lsx::SigKillCtx kc;
                int32_t kr = lsx::sig_kill_a(2, (int)ecx, (int)edx, &kc);
                if (kr != lsx::SIG_KILL_NEED_KLS) {
                    if (kc.wake) { if (lsx::sig_kill_b_needs_kls(&kc)) kill_rescue.take(); lsx::sig_kill_b(&kc); }
                    return kr;
                }
                kill_rescue.take();   // the old body below runs fully under kls
            }
            // tgkill(tgid, tid, sig): post the signal onto the target THREAD; it is
            // delivered at that thread's next syscall boundary. sig 0 = existence
            // probe. musl's raise() is tgkill(getpid(), gettid(), sig).
            int tid = (int)ecx; int sig = (int)edx;
            for (int i = 0; i < LINUX_MAX_PROCS; i++)
                if (procs[i].active && (int)procs[i].pid == tid){
                    LinuxProcess* me = Current();
                    // the same question kill asks
                    if (me && &procs[i] != me && procs[i].uid != me->euid &&
                        !AdminGate::Authorize("kill process", "signal a process owned by another user")) return -1;
                    if (sig == 0) return 0;
                    if (sig < 1 || sig >= 64) return -22;
                    plim::siginfo_set(&procs[i], sig, -6, me ? me->pid : 0, me ? me->uid : 0);
                    sig_post(&procs[i], sig);
                    return 0;
                }
            return -3;
        }
        case LSYS_PRCTL: {
            // PR_SET_NAME and PR_GET_NAME go through UAccess and only publish a fully copied
            // name, so a user pointer is never read past its bound or written byte by byte.
            int op = (int)ebx;
            // this body runs elided (kls_elide case 157), so it must not trust the
            // per-cpu linux index: a clone can make the new task runnable before its
            // LinuxProcess record is published, and the entry's resync only runs on
            // the kls path. the caller's own TASK is authoritative; look its record
            // up by task (the same lookup the entry does, and set_tid_address too).
            Process* t = Scheduler::GetCurrentProcess();
            if (!t) return -1;
            int pidx = find_process_index_by_task(t);
            LinuxProcess* p = pidx >= 0 ? LinuxSyscall::GetProcess(pidx) : nullptr;
            if (op == 15 && ecx){
                // bounded copy into a kernel buffer first (always NUL-terminated)
                char nm[sizeof(p->name)];
                int64_t n = UAccess::StrNCopyFromUser(nm, ecx, sizeof(nm));
                if (n < 0) return -14;
                if (p) memcpy(p->name, nm, (size_t)n + 1);
                // stamp the SCHEDULER task too: everything diagnostic reads
                // task->name (the futex wait-graph dump, task manager, sched
                // event log), and without this every firefox thread showed as
                // "firefox" instead of its real gecko thread name.
                int j = 0;
                while (j < (int)sizeof(t->name)-1 && nm[j]) { t->name[j] = nm[j]; j++; }
                t->name[j] = 0;
                Scheduler::NameTask(t);
                return 0;
            }
            if (op == 16 && ecx){
                // 16 bytes is linux's TASK_COMM_LEN; copy strlen+1 so a short
                // buffer behaves exactly as the old byte loop did.
                const char* src = p ? p->name : t->name;
                char nm[16];
                int i = 0;
                while (i < 15 && src[i]) { nm[i] = src[i]; i++; }
                nm[i] = 0;
                if (UAccess::CopyToUser(ecx, nm, (uint64_t)i + 1) != 0) return -14;
                return 0;
            }
            // 0x4B534D (test-only): the uatest SMAP proof. the kernel reads the
            // caller's buffer through a RAW ring-0 load with AC clear and reports
            // the answer: 0 = the fault happened (SMAP blocked a stray access),
            // 1 = it succeeded (SMAP on but not blocking), 2 = SMAP not enabled.
            // never used by a program.
            if (op == 0x4B534D && ecx)
                return UAccess::SmapProbe((uint64_t)ecx);
            {   // pdeathsig, dumpable, keepcaps, subreaper, no_new_privs are stored
                bool handled = false;
                int64_t pr = plim::prctl(p, op, ecx, edx, esi, edi, &handled);
                if (handled) return pr;
            }
            switch (op) {   // what is true or harmless; everything else is EINVAL, as on an older linux
                case 14: case 29: case 41: return 0;     // timing, timerslack, thp
                case 21: return lsx::seccomp_mode(p);
                case 22: return ecx == 2 && lsx::seccomp_on(p) ? lsx::seccomp_call(p, 1, 0, edx) : -22;
                case 13: case 23: case 27: case 42: return 0;
                case 30: return 50000;                   // timer slack, ns
                default: return -22;
            }
        }
        case LSYS_SYSINFO: {
            // struct sysinfo: uptime, loads[3], totalram, freeram, sharedram,
            // bufferram, totalswap, freeswap, procs, pad, totalhigh, freehigh, mem_unit
            uint32_t si[15] = {};               // it was written through the program's pointer as it came
            si[0] = Time::GetTicks() / 1000;
            si[1] = si[2] = si[3] = 0;          // load averages
            {   // real ram from the pmm in 4 kb units (was a fixed 10 gb with half free); capped so the u32 field cannot wrap
                uint64_t tp = PMM::GetTotalMemory() / 4096, fp = PMM::GetFreeMemory() / 4096;
                if (tp > 0xFFFFFFFFull) tp = 0xFFFFFFFFull;
                if (fp > tp) fp = tp;
                si[4] = (uint32_t)tp;
                si[5] = (uint32_t)fp;
            }
            si[6] = si[7] = 0;
            si[8] = si[9] = 0;
            si[10] = (uint32_t)ActiveProcessCount();
            si[11] = si[12] = si[13] = 0;
            si[14] = 4096;                      // mem_unit
            return UAccess::CopyToUser(ebx, si, sizeof(si)) == 0 ? 0 : -14;
        }
        case LSYS_GETRLIMIT:
        case LSYS_SETRLIMIT:
        case LSYS_PRLIMIT64: {
            // per-process limits, inherited by fork and exec (ls_proclim.cpp). the
            // defaults keep what programs already depend on: an 8MB stack limit
            // (musl/firefox size the main stack from it and otherwise walk it page
            // by page) and LINUX_MAX_FDS files (busybox sizes arrays from it).
            // user memory only goes through UAccess.
            LinuxProcess* p = Current();
            if (eax == LSYS_GETRLIMIT) return plim::getrlimit(p, (uint32_t)ebx, ecx);
            if (eax == LSYS_SETRLIMIT) return plim::setrlimit(p, (uint32_t)ebx, ecx);
            return plim::prlimit64(p, (int)ebx, (uint32_t)ecx, edx, esi);
        }
        // personality / capget / capset are now handled in the Tier-3 build-out
        // block below (same LSYS_ ids, more spec-correct: capget zeroes the user
        // data struct, the stubs here returned 0 without touching it).
        case LSYS_FTRUNCATE: {
            // size a memfd's backing; non-memfd fds grow on write (kvfs).
            LinuxProcess* p = Current();
            LinuxShmObj* s = shm_for_fd(p, (int)ebx);
            if (plim::fsize_limited() && p && (uint64_t)ecx && (int)ebx >= 0 && (int)ebx < LINUX_MAX_FDS && p->fds[(int)ebx].open &&
                (p->fds[(int)ebx].type == LFD_KVFS || p->fds[(int)ebx].type == LFD_EXT4) &&
                plim::fsize_allow(p, (uint64_t)ecx - 1, 1) < 0) return -27;   // RLIMIT_FSIZE
            // ftruncate(fd, 0) is legal on linux and mesa uses it to create an
            // empty anonymous file before sizing it.
            if (s) return shm_set_size_fd(s, (uint64_t)ecx, p, (int)ebx);  // 0, -ENOSPC or -EBADF
            // elided for a memfd that is gone or retyped since the gate: the kvfs
            // truncate below needs kls.
            KlsRescue kr; kr.takeIf(elided_here());
            if (p && (int)ebx >= 0 && (int)ebx < LINUX_MAX_FDS && p->fds[(int)ebx].open &&
                (p->fds[(int)ebx].type == LFD_KVFS || p->fds[(int)ebx].type == LFD_EXT4)) {
                LinuxFd* tf = &p->fds[(int)ebx];
                // O_RDONLY: not open for writing. a file open for writing was asked about at its open
                if ((tf->flags & 3) == 0) return -22;
            }
            // an ext4 fd: Ext4Vol::FtruncateFd sizes the slot's volume in place.
            if (p && (int)ebx >= 0 && (int)ebx < LINUX_MAX_FDS && p->fds[(int)ebx].open &&
                p->fds[(int)ebx].type == LFD_EXT4) {
                return Ext4::FtruncateFd(p->fds[(int)ebx].backend_fd, (uint64_t)ecx);
            }
            // a kvfs file: really set its size (it was a silent no-op; sqlite
            // truncates its journal, tools rewrite files in place)
            if (g_kvfs_trunc && p && (int)ebx >= 0 && (int)ebx < LINUX_MAX_FDS && p->fds[(int)ebx].open &&
                p->fds[(int)ebx].type == LFD_KVFS && p->fds[(int)ebx].backend_fd >= 0) {
                if ((uint64_t)ecx > 0xFFFFFFFFull) return -27;   // -EFBIG
                // the name may belong to another file by now (renamed away, a link put there):
                // truncating by path emptied that one
                const void* node = nullptr;
                uint32_t nsz = 0;
                bool lazy = false;
                if (!KVFS::HandleInfo(p->fds[(int)ebx].backend_fd, &node, &nsz, &lazy) ||
                    node != KVFS::NodeId(fd_path(&p->fds[(int)ebx]))) return -116;   // ESTALE
                int tr = KVFS::Truncate(fd_path(&p->fds[(int)ebx]), (uint32_t)ecx);
                return tr == 0 ? 0 : tr == KVFS_ERR_NO_MEM ? -28 : -5;   // ENOSPC
            }
            if (!p || (int)ebx < 0 || (int)ebx >= LINUX_MAX_FDS || !p->fds[(int)ebx].open) return -9;   // EBADF, it said 0
            return -22;   // a pipe or socket has no size
        }
        case LSYS_MADVISE:    return sys_madvise(ebx, ecx, (uint32_t)edx);
        case LSYS_FSYNC:
        case LSYS_FDATASYNC:
            // a block fd flushes the device (a disk library's journal commit
            // depends on it); everything else is synchronous already.
        {
            // an ext4 fd: commit + flush THAT fd's volume only (Ext4Vol); with the
            // journal's group commit an open batch is not durable until it commits.
            LinuxProcess* ep = Current();
            const int ffd = (int)ebx;   // the check took 32 bits of it, the table all 64
            if (ep && ffd >= 0 && ffd < LINUX_MAX_FDS && ep->fds[ffd].open &&
                ep->fds[ffd].type == LFD_EXT4) {
                const int me = lsx::Ext4MapFileSync(ep->fds[ffd].backend_fd, ep->fds[ffd].bgen);   // MAP_SHARED pages first
                const int fr = Ext4::Fsync(ep->fds[ffd].backend_fd, ep->fds[ffd].bgen);
                return fr ? fr : me;
            }
            if (ep && ffd >= 0 && ffd < LINUX_MAX_FDS && ep->fds[ffd].open &&
                ep->fds[ffd].type == LFD_KVFS) {
                if (KVFS::FdIsMount(ep->fds[ffd].backend_fd)) {
                    int fr = KVFS::FdMountFlush(ep->fds[ffd].backend_fd);
                    if (fr >= 0) return fr;
                }
                // mount directory fd (backend_fd = -1) or a mount KVFS fd without a
                // driver handle: resolve the fd's path and flush that volume.
                if (fd_path(&ep->fds[ffd])[0] && MountTable::Any()) {
                    KMountPath fmp;
                    if (MountTable::Resolve(fd_path(&ep->fds[ffd]), false, &fmp) == 0 && fmp.hit) {
                        int sr = MountTable::VolSync(fmp.m);
                        return sr == 0 ? 0 : (sr == -2 ? -5 : sr);
                    }
                }
            }
            // a file in the KURONO.KFS tree is in ram until the next save: have one made
            // within seconds. waiting for it here would stall every sqlite commit.
            if (ep && ffd >= 0 && ffd < LINUX_MAX_FDS && ep->fds[ffd].open &&
                ep->fds[ffd].type == LFD_KVFS && !DataFs::Active()) PowerManager::RequestSaveSoon();
            // fsync is kls-elided ("no state"), but an AHCI / USB flush rides on
            // kls (command slot 0, the xhci state): take it for a block fd
            KlsRescue fs_kls;
            if (blkfd_of(Current(), ffd)) fs_kls.takeIf(elided_here());
            return blkfd_flush(Current(), ffd);
        }
        case LSYS_MSYNC: {
            const int me = lsx::Ext4MapMsync(ebx, ecx);   // write back ext4 MAP_SHARED pages
            lsx::fmap_flush_all();          // and the kvfs ones
            if (((uint32_t)edx & 4u) != 0) { // MS_SYNC: commit + flush after the writeback
                const int fr = ls_flush_mounted_volumes();
                if (fr) return fr;
            }
            return me;
        }
        // dup3 is handled in the Tier-2 build-out block below (adds the
        // oldfd==newfd -> EINVAL rule the bare dup2 forward here skipped).
        case LSYS_PIPE:
        case LSYS_PIPE2: {
            // back a pipe with a connected unix-socket pair: read/write already
            // route through LFD_SOCKET, and write(fd[1]) lands in the peer's rx
            // for read(fd[0]). O_CLOEXEC/O_NONBLOCK (ecx on pipe2) are accepted
            // but not yet enforced. needed for firefox/glibc ipc.
            LinuxProcess* p = Current();
            if (!p) return -1;
            if (!ebx) return -14;                         // EFAULT
            // the pair is copied out through UAccess below (SMAP).
            int sd0 = -1, sd1 = -1;
            UnixSocket::Pair(UnixSocket::UNIX_SOCK_STREAM, &sd0, &sd1);
            if (sd0 < 0 || sd1 < 0) return -24;           // EMFILE
            int rfd = AllocFd(p);
            if (rfd < 0) { UnixSocket::Close(sd0); UnixSocket::Close(sd1); return -24; }
            fd_clear(&p->fds[rfd]);
            p->fds[rfd].type = LFD_SOCKET;
            p->fds[rfd].backend_fd = sd0;
            p->fds[rfd].open = true;
            int wfd = AllocFd(p);
            if (wfd < 0) {
                p->fds[rfd].open = false;
                UnixSocket::Close(sd0); UnixSocket::Close(sd1);
                return -24;
            }
            fd_clear(&p->fds[wfd]);
            p->fds[wfd].type = LFD_SOCKET;
            p->fds[wfd].backend_fd = sd1;
            p->fds[wfd].open = true;
            p->fds[rfd].bgen = p->fds[wfd].bgen = 1;   // for fstat: a pipe, not a socket
            if (eax == LSYS_PIPE2 && (ecx & 0x800)) {   // O_NONBLOCK: reads drain to eagain
                p->fds[rfd].flags |= L_O_NONBLOCK;
                p->fds[wfd].flags |= L_O_NONBLOCK;
            }
            // O_CLOEXEC from the fds this handler just allocated - the Dispatch wrapper used to
            // re-read the user array afterwards, which another thread could have rewritten.
            if (eax == LSYS_PIPE2 && (ecx & 0x80000)) {
                fd_mark_cloexec(p, rfd);
                fd_mark_cloexec(p, wfd);
            }
            uint32_t fds2[2] = { (uint32_t)rfd, (uint32_t)wfd };
            if (UAccess::CopyToUser(ebx, fds2, sizeof(fds2)) != 0) {   // SMAP: declared copy-out
                p->fds[rfd].open = false;
                p->fds[wfd].open = false;
                UnixSocket::Close(sd0); UnixSocket::Close(sd1);
                return -14;
            }
            return 0;
        }
        case LSYS_PREAD64: {
            // pread64(fd, buf, count, offset) - emulate by lseek+read
            if (shm_for_fd(Current(), (int)ebx)) {   // a memfd
                KlsRescue mk; mk.takeIf(elided_here());
                const uint64_t at = (uint64_t)esi;
                return shm_io(Current(), (int)ebx, ecx, edx, &at, false);
            }
            int fd = (int)ebx;
            uintptr_t buf = (uintptr_t)ecx;  // 64-bit user buffer
            uint64_t cnt = edx;
            // an ext4 fd takes the positional lock-dropped read (no fd offset touched, no kls);
            // kurono.kls.ext4rd=global keeps the emulation below.
            if (ls_ext4rd_on()) {
                LinuxProcess* ep = Current();
                if (ep && fd >= 0 && fd < LINUX_MAX_FDS && ep->fds[fd].open && ep->fds[fd].type == LFD_EXT4) {
                    if ((int64_t)esi < 0) return -22;
                    return ext4_read_user(ep, &ep->fds[fd], buf, cnt, true, (uint64_t)esi);
                }
            }
            KlsRescue pr_kls;
            if (blkfd_of(Current(), fd)) {   // a block fd: 64-bit positional
                pr_kls.takeIf(elided_here());   // the gate may have seen another fd type
                if ((int64_t)esi < 0) return -22;
                return blkfd_pio(Current(), fd, buf, cnt, esi, false);
            }
            // an offset past the 32-bit seek range returns -EOVERFLOW. A wrapped offset would read the
            // wrong sectors, which can happen on a device above 2 GB such as /dev/sd* under the recovery
            // tools.
            if (esi > 0x7FFFFFFFull) return -75;   // -EOVERFLOW
            uint32_t off = (uint32_t)esi;
            uint32_t old = sys_lseek(fd, 0, 1);  // SEEK_CUR
            sys_lseek(fd, (int32_t)off, 0);      // SEEK_SET
            int32_t r = sys_read(fd, buf, cnt);
            sys_lseek(fd, (int32_t)old, 0);
            return r;
        }
        case LSYS_PWRITE64: {
            if (shm_for_fd(Current(), (int)ebx)) {   // a memfd
                KlsRescue mk; mk.takeIf(elided_here());
                const uint64_t at = (uint64_t)esi;
                return shm_io(Current(), (int)ebx, ecx, edx, &at, true);
            }
            int fd = (int)ebx;
            uintptr_t buf = (uintptr_t)ecx;  // 64-bit user buffer
            uint64_t cnt = edx;
            if (plim::fsize_limited() && fd >= 0 && fd < LINUX_MAX_FDS) {   // RLIMIT_FSIZE
                LinuxProcess* fp = Current();
                if (fp && fp->fds[fd].open && (fp->fds[fd].type == LFD_KVFS || fp->fds[fd].type == LFD_EXT4)) {
                    int64_t a = plim::fsize_allow(fp, (uint64_t)esi, cnt);
                    if (a < 0) return (int32_t)a;
                    cnt = (uint64_t)a;
                }
            }
            // an ext4 fd takes the positional write under the writer token. It touches no fd offset and
            // needs no kls. kurono.kls.ext4wr=global keeps the emulation below. The approval-gated paths
            // still take the older path, which prompts under the kls.
            KlsRescue pw_kls;   // held to the end of this case when it is taken
            if (ls_ext4wr_on()) {
                LinuxProcess* ep = Current();
                if (ep && fd >= 0 && fd < LINUX_MAX_FDS && ep->fds[fd].open && ep->fds[fd].type == LFD_EXT4) {
                    if ((int64_t)esi < 0) return -22;
                    if (!AdminGate::PathNeedsElevation(fd_path(&ep->fds[fd])))
                        return ext4_write_user(ep, &ep->fds[fd], buf, cnt, true, (uint64_t)esi);
                }
            }
            pw_kls.takeIf(elided_here());   // the old emulation below needs kls
            if (blkfd_of(Current(), fd)) {   // a block fd: 64-bit positional
                if ((int64_t)esi < 0) return -22;
                return blkfd_pio(Current(), fd, buf, cnt, esi, true);
            }
            if (esi > 0x7FFFFFFFull) return -27;   // -EFBIG: past the 32-bit seek
            uint32_t off = (uint32_t)esi;
            uint32_t old = sys_lseek(fd, 0, 1);
            sys_lseek(fd, (int32_t)off, 0);
            int32_t r = sys_write(fd, buf, cnt);
            sys_lseek(fd, (int32_t)old, 0);
            return r;
        }
        case LSYS_REBOOT: {
            // this is root only, and takes only linux's magic numbers, for a restart or shutdown that
            // saves first.
            LinuxProcess* p = Current();
            // the desktop user may shut the machine down, as on any desktop: the normal way,
            // which saves and asks first when the files cannot be saved
            if (p && p->euid != 0 && p->euid != 1000) return -1;   // EPERM
            uint32_t m2 = (uint32_t)ecx, cmd = (uint32_t)edx;
            if ((uint32_t)ebx != 0xFEE1DEADu ||
                (m2 != 672274793u && m2 != 85072278u && m2 != 369367448u && m2 != 537993216u)) return -22;
            switch (cmd) {
                case 0x00000000u: case 0x89ABCDEFu: return 0;   // ctrl-alt-del off / on
                case 0x01234567u: case 0xA1B2C3D4u:             // restart, restart with a string
                    return PowerManager::Request(PowerManager::ACTION_RESTART, "reboot(2)") ? 0 : -16;
                case 0xCDEF0123u: case 0x4321FEDCu:             // halt, power off
                    return PowerManager::Request(PowerManager::ACTION_SHUTDOWN, "reboot(2)") ? 0 : -16;
                case 0xD000FCE2u:                               // suspend
                    return PowerManager::Request(PowerManager::ACTION_SLEEP, "reboot(2)") ? 0 : -16;
                default: return -22;
            }
        }
        case LSYS_SYSLOG: {
            // klogctl(2) for busybox dmesg: the kernel keeps every flushed
            // serial line (with its [ms] stamp) in the boot-log capture, so
            // READ_ALL/READ return that live log, not an empty buffer.
            int type = (int)ebx;
            // with the session ring (disklog on), dmesg is the NEWEST part of the
            // log, like linux: the linear capture stops at 256 KB, which froze
            // dmesg a few minutes into a session.
            if (uint32_t rs = SerialLogger::StreamRingSize()) {
                uint64_t tot = SerialLogger::StreamTotal();
                uint64_t avail = tot < (uint64_t)rs - 65536 ? tot : (uint64_t)rs - 65536;
                if (type == 10) return (int64_t)(rs - 65536);
                if (type == 9) return (int64_t)avail;
                if (type == 3 || type == 2 || type == 4) {
                    uintptr_t dst = ecx;
                    uint64_t want = edx;
                    if (!dst || !want) return -14;
                    if (want > avail) want = avail;
                    if (!UAccess::AccessOk(dst, want)) return -14;
                    LinuxProcess* lp = Current();
                    Process* task = Scheduler::GetCurrentProcess();
                    uint64_t from = tot - want, done = 0;
                    char kb[512];
                    while (done < want) {
                        uint64_t va = dst + done;
                        if (!proc_ensure_user_page(task, lp, va)) return done ? (int64_t)done : -14;
                        uint64_t page_end = (va & ~(uint64_t)(PAGE_SIZE - 1)) + PAGE_SIZE;
                        uint64_t chunk = page_end - va;
                        if (chunk > want - done) chunk = want - done;
                        if (chunk > sizeof(kb)) chunk = sizeof(kb);
                        uint32_t got = SerialLogger::StreamRead(from + done, kb, (uint32_t)chunk);
                        if (!got) break;   // lapped mid-read: return what we have
                        MmUserScope _um(task ? task->address_space : 0ull);
                        if (!user_put((void*)(uintptr_t)va, kb, got)) return done ? (int64_t)done : -14;
                        done += got;
                    }
                    return (int64_t)done;
                }
            }
            const char* log = SerialLogger::CaptureData();
            uint32_t len = SerialLogger::CaptureLen();
            if (type == 10) return (int64_t)SerialLogger::CaptureCap();   // SIZE_BUFFER
            if (type == 9) return (int64_t)len;                           // SIZE_UNREAD
            if (type == 3 || type == 2 || type == 4) {                    // READ_ALL / READ / READ_CLEAR
                uintptr_t dst = ecx;
                uint64_t want = edx;
                if (!dst || !want) return -14;
                if (want > len) want = len;
                if (!UAccess::AccessOk(dst, want)) return -14;
                LinuxProcess* lp = Current();
                Process* task = Scheduler::GetCurrentProcess();
                uint64_t done = 0;
                while (done < want) {
                    uint64_t va = dst + done;
                    if (!proc_ensure_user_page(task, lp, va)) return done ? (int64_t)done : -14;
                    uint64_t page_end = (va & ~(uint64_t)(PAGE_SIZE - 1)) + PAGE_SIZE;
                    uint64_t chunk = page_end - va;
                    if (chunk > want - done) chunk = want - done;
                    MmUserScope _um(task ? task->address_space : 0ull);
                    if (!user_put((void*)(uintptr_t)va, log + done, chunk)) return done ? (int64_t)done : -14;
                    done += chunk;
                }
                return (int64_t)done;
            }
            if (type == 0 || type == 1) return 0;   // CLOSE / OPEN
            if (type == 5) return 0;                // CLEAR: keep the boot log
            return 0;                               // LEVEL / CONSOLE on/off: accept
        }
        case LSYS_CLOCK_GETRES: {
            // Return 1 ns resolution
            if (ecx){
                // two 64 bit numbers for a 64 bit program: as two halves it read 4294967296 seconds
                const uint32_t c = SMP::CpuIndex();
                const uint32_t ts32[2] = {0, 1};
                const uint64_t ts64[2] = {0, 1};
                const bool x64 = c < SMP_MAX_CPUS && g_x64_entry[c];
                if (__builtin_expect(g_wpcopy_test != 0, 0) && UAccess::AccessOk(ecx, 16)) {   // the raw store it had, for the test of KernelStoreToReadOnly
                    MmUserScope _um(KernelVMM::GetCurrentAddressSpace());
                    volatile uint64_t* raw = (volatile uint64_t*)(uintptr_t)ecx;
                    raw[0] = 0; raw[1] = 1;
                    return 0;
                }
                if ((x64 ? UAccess::CopyToUser(ecx, ts64, sizeof(ts64)) : UAccess::CopyToUser(ecx, ts32, sizeof(ts32))) != 0) return -14;   // it may be memory the program can only read
            }
            return 0;
        }

        // openat / mkdirat / unlinkat / fstatat / renameat
        // (special-fd handling: AT_FDCWD == -100 means relative to cwd; we
        //  always resolve through the existing path-based syscalls.)
        case LSYS_OPENAT: {
            // (dirfd, pathname, flags, mode)
            return sys_open(ecx, edx, esi);
        }
        case LSYS_MKDIRAT: {
            return sys_mkdir(ecx, edx);
        }
        case LSYS_UNLINKAT: {
            // honour at_removedir before the file unlink
            if (edx & 0x200) return sys_rmdir(ecx);
            return sys_unlink(ecx);
        }
        case LSYS_FSTATAT: {
            return sys_stat(ecx, edx);
        }

        // fcntl: minimal but real (F_GETFL, F_SETFL, F_GETFD, F_SETFD,
        //        F_DUPFD, F_DUPFD_CLOEXEC).
        case LSYS_FCNTL: {
            int fd = (int)ebx; int cmd = (int)ecx; uint64_t arg = edx;
            LinuxProcess* p = Current();
            // F_ADD_SEALS (1033) is the call that firefox's SharedMemory Freeze() makes. If it fails, the
            // SharedStringMap constructor asserts. This logs the fd, the open state and the return value
            // so the flaky freeze failure shows up.
            if (g_fftrace && p && p->pid >= 100 && p->pid < 140 && (cmd == 1033 || cmd == 1034)) {
                SerialLogger::Log("[seal] pid="); SerialLogger::LogDec((int)p->pid);
                SerialLogger::Log(" fd="); SerialLogger::LogDec(fd);
                SerialLogger::Log(" cmd="); SerialLogger::LogDec(cmd);
                SerialLogger::Log(" arg="); SerialLogger::LogHex((uint32_t)arg);
                bool okfd = (fd >= 0 && fd < LINUX_MAX_FDS && p->fds[fd].open);
                SerialLogger::Log(" open="); SerialLogger::LogDec(okfd ? 1 : 0);
                SerialLogger::Log(" type="); SerialLogger::LogDec(okfd ? (int)p->fds[fd].type : -1);
                SerialLogger::Log("\r\n");
            }
            if (!p || fd < 0 || fd >= LINUX_MAX_FDS || !p->fds[fd].open) return -9;
            LinuxFd* lfd = &p->fds[fd];
            switch (cmd) {
                case 0:  // F_DUPFD
                case 1030: { // F_DUPFD_CLOEXEC
                    if ((int)arg < 0 || (int)arg >= LINUX_MAX_FDS) return -22;
                    return fd_dup_locked(p, fd, (int)arg, cmd == 1030);
                }
                // the flag word is read-modify-written under the fd lock: these four run
                // without kls (see kls_elide).
                case 1: case 2: case 3: case 4: {
                    SpinLockGuard fg(fdt_hdr(p->fds)->lock);
                    if (!lfd->open) return -9;
                    if (cmd == 1) return (lfd->flags & L_FD_CLOEXEC) ? 1 : 0;   // F_GETFD
                    if (cmd == 2) {                                             // F_SETFD
                        if (arg & 1) lfd->flags |= L_FD_CLOEXEC; else lfd->flags &= ~L_FD_CLOEXEC;
                        return 0;
                    }
                    if (cmd == 3) {                                             // F_GETFL
                        // a socket is read-write. the word only carried O_NONBLOCK, so the access
                        // mode read back as O_RDONLY and glibc's fdopen(fd, "r+") refused it
                        // (EINVAL): busybox wget (and curl, which uses it) reported that as
                        // "out of memory" right after connect, for http and https.
                        int32_t gf = (int32_t)(lfd->flags & ~(L_FD_CLOEXEC | L_FD_MEM_RO));
                        if (lfd->type == LFD_MEMFD) gf = (gf & ~3) | ((lfd->flags & L_FD_MEM_RO) ? 0 : 2);
                        if (lfd->type == LFD_INET || lfd->type == LFD_SOCKET) gf = (gf & ~3) | 2;   // O_RDWR
                        return gf;
                    }
                    lfd->flags = (arg & ~(L_FD_CLOEXEC | L_FD_MEM_RO)) | (lfd->flags & (L_FD_CLOEXEC | L_FD_MEM_RO));   // F_SETFL
                    async_flags(p, fd, lfd->flags);   // O_ASYNC
                    return 0;
                }
                case 8: case 9: case 10: case 11: case 15: case 16: {   // who gets which signal
                    int64_t ar = 0;
                    async_fcntl(p, fd, cmd, arg, &ar);
                    return ar;
                }
                case 1031: case 1032: return 65536;   // F_SETPIPE_SZ / F_GETPIPE_SZ: the size a pipe has
                case 1033: case 1034: {   // F_ADD_SEALS / F_GET_SEALS on a memfd
                    if (p->fds[fd].type != LFD_MEMFD) return -22;
                    if (cmd == 1034) return (int32_t)p->fds[fd].seals;
                    p->fds[fd].seals |= (uint32_t)edx & 0x1Fu;
                    return 0;
                }
                case 5: case 6: case 7: {   // F_GETLK / F_SETLK / F_SETLKW - REAL locks
                    // struct flock (x86_64): i16 l_type; i16 l_whence; pad;
                    // i64 l_start; i64 l_len; i32 l_pid. sqlite always uses
                    // SEEK_SET, so whence is taken as SET. the struct lives in
                    // the caller's address space and we are in its cr3.
                    if (!arg) return -14;                             // -EFAULT
                    // SMAP: struct flock is user memory. bounce it in and out like
                    // every other declared user copy (a raw load/store here is a
                    // stray ring-0 access; sqlite locks the NSS profile dbs this way).
                    uint8_t flb[32];
                    if (UAccess::CopyFromUser(flb, (uint64_t)(uintptr_t)arg, sizeof(flb)) != 0) return -14;
                    int16_t  want;  memcpy(&want, flb + 0, 2);        // 0 rd / 1 wr / 2 unlck
                    uint64_t st;    memcpy(&st,   flb + 8, 8);
                    uint64_t ln;    memcpy(&ln,   flb + 16, 8);
                    uint64_t en   = ln ? (st + ln) : ~0ull;           // len 0 = to eof
                    uint64_t ph   = flock_path_hash(fd_path(lfd));
                    Process* owner = region_owner(p->task);
                    // traces sqlite's advisory locks on the profile databases (cert9 and key4). A refused lock
                    // aborts nss init.
                    if (g_fftrace && p->pid >= 100 && p->pid < 140 && probe_has(fd_path(lfd), ".mozilla")) {
                        SerialLogger::Log("[nsslk] pid="); SerialLogger::LogDec((int)p->pid);
                        SerialLogger::Log(" cmd="); SerialLogger::LogDec(cmd);
                        SerialLogger::Log(" ty="); SerialLogger::LogDec((int)want);
                        SerialLogger::Log(" st="); SerialLogger::LogDec((int)st);
                        SerialLogger::Log(" ln="); SerialLogger::LogDec((int)ln);
                        SerialLogger::Log(" "); SerialLogger::Log(fd_path(lfd));
                        SerialLogger::Log("\r\n");
                    }

                    if (g_lktrace && probe_has(fd_path(lfd), "opencode")) {
                        SerialLogger::Log("[lk] pid="); SerialLogger::LogDec((int)p->pid);
                        SerialLogger::Log(" cmd="); SerialLogger::LogDec(cmd);
                        SerialLogger::Log(" ty="); SerialLogger::LogDec((int)want);
                        SerialLogger::Log(" st="); SerialLogger::LogDec((int)st);
                        SerialLogger::Log(" ln="); SerialLogger::LogDec((int)ln);
                        SerialLogger::Log(" own="); SerialLogger::LogHex((uint32_t)(uintptr_t)owner);
                        SerialLogger::Log(" "); SerialLogger::Log(fd_path(lfd));
                        SerialLogger::Log("\r\n");
                    }
                    if (cmd == 5) {                                   // F_GETLK
                        SpinLockGuard g(g_flock_lock);
                        for (int i = 0; i < KFILE_LOCK_SLOTS; i++) {
                            KFileLock* L = &g_file_locks[i];
                            if (!L->active || L->path_hash != ph || L->owner == owner) continue;
                            if (L->start >= en || L->end <= st) continue;   // no overlap
                            if (!flock_owner_alive(L)) { L->active = false; continue; }   // dead owner
                            if (want == 1 || L->type == 1) {          // would conflict
                                // SMAP: build the reply in flb, then copy it out.
                                memset(flb, 0, sizeof(flb));
                                int16_t  rt = L->type;                // F_RDLCK/F_WRLCK
                                int64_t  rs = (int64_t)L->start;
                                int64_t  rl = (L->end == ~0ull) ? 0 : (int64_t)(L->end - L->start);
                                int32_t  rp = 1;                      // some other "process"
                                memcpy(flb + 0, &rt, 2); memcpy(flb + 8, &rs, 8);
                                memcpy(flb + 16, &rl, 8); memcpy(flb + 24, &rp, 4);
                                return UAccess::CopyToUser((uint64_t)(uintptr_t)arg, flb, sizeof(flb)) != 0 ? -14 : 0;
                            }
                        }
                        int16_t unl = 2;                              // F_UNLCK - no conflict
                        memset(flb, 0, sizeof(flb));
                        memcpy(flb + 0, &unl, 2);
                        return UAccess::CopyToUser((uint64_t)(uintptr_t)arg, flb, sizeof(flb)) != 0 ? -14 : 0;
                    }

                    if (want == 2) {                                  // unlock
                        SpinLockGuard g(g_flock_lock);
                        if (!flock_room_locked(owner, ph, st, en, 0)) { Limits::Full(Limits::FILELOCK); return -37; }   // ENOLCK
                        flock_clear_range_locked(owner, ph, st, en);
                        return 0;
                    }
                    if (want != 0 && want != 1) return -22;           // -EINVAL

                    // acquire: F_SETLK fails fast on conflict; F_SETLKW yields
                    // (bounded ~10s - a longer wait is a deadlock) and retries. the
                    // deadline is armed on the FIRST entry and survives the park
                    // restart (wait_clock side table).
                    uint32_t lc = SMP::CpuIndex(); if (lc >= SMP_MAX_CPUS) lc = 0;
                    bool lpark = g_lock_park && lc != 0 && g_x64_entry[lc];
                    int wslot = lp_slot_of(p);
                    uint64_t fl_deadline = lpark
                        ? wait_clock_arm(wslot, p->task, WC_FCNTL, 10000)
                        : (uint64_t)Time::GetTicks() + 10000;
                    for (;;) {
                        {
                            SpinLockGuard g(g_flock_lock);
                            bool conflict = false;
                            for (int i = 0; i < KFILE_LOCK_SLOTS; i++) {
                                KFileLock* L = &g_file_locks[i];
                                if (!L->active || L->path_hash != ph || L->owner == owner) continue;
                                if (L->start >= en || L->end <= st) continue;
                                if (!flock_owner_alive(L)) { L->active = false; continue; }   // dead owner
                                if (want == 1 || L->type == 1) { conflict = true; break; }
                            }
                            if (!conflict) {
                                // replace this owner's overlapping ranges (posix
                                // re-lock = upgrade/downgrade in place), keeping
                                // the parts outside this range.
                                if (!flock_room_locked(owner, ph, st, en, 1)) {
                                    if (lpark) wait_clock_clear(wslot);
                                    Limits::Full(Limits::FILELOCK);
                                    return -37;                       // -ENOLCK
                                }
                                flock_clear_range_locked(owner, ph, st, en);
                                for (int i = 0; i < KFILE_LOCK_SLOTS; i++) {
                                    KFileLock* L = &g_file_locks[i];
                                    if (L->active) continue;
                                    L->active = true; L->type = want;
                                    L->path_hash = ph; L->start = st; L->end = en;
                                    L->owner = owner; L->owner_fds = p->fds;
                                    if (lpark) wait_clock_clear(wslot);
                                    return 0;
                                }
                                if (lpark) wait_clock_clear(wslot);
                                Limits::Full(Limits::FILELOCK);
                                return -37;                           // -ENOLCK table full
                            }
                        }
                        if (cmd == 6) {
                            if (g_lktrace && probe_has(fd_path(lfd), "opencode")) {
                                SerialLogger::Log("[lk] EAGAIN pid="); SerialLogger::LogDec((int)p->pid);
                                SerialLogger::Log(" st="); SerialLogger::LogDec((int)st);
                                SerialLogger::Log("\r\n");
                            }
                            if (lpark) wait_clock_clear(wslot); return -11;   // -EAGAIN
                        }
                        bool lexp = lpark ? (Scheduler::NowMs() >= fl_deadline)
                                          : (Time::GetTicks() > fl_deadline);
                        if (lexp) { if (lpark) wait_clock_clear(wslot); return -35; }  // -EDEADLK
                        if (lpark) {
                            if (conn_signal_acts(p)) { wait_clock_clear(wslot); return -4; }   // -EINTR
                            // hand the cpu away and retry the whole syscall when the timer
                            // repoll wakes us, instead of holding it in ring 0.
                            if (poll_try_deschedule(p, 72)) {
                                Scheduler::WakeLatNoteWaitPark(1);
                                return 0;
                            }
                        }
                        // pump one ui frame under the lock, then sleep with the kls
                        // RELEASED: this wait legally lasts seconds, and the holder
                        // we wait on needs the kls for its OWN unlock syscall.
                        if (SMP::CpuIndex() == 0) pump_ui_throttled();
                        kls_relax_sleep_ms(1);
                    }
                }
                default: return -22;   // open file description locks, leases, dnotify: 0 meant "you hold it"
            }
        }

        // a real futex: WAIT blocks when the word still equals val, and WAKE wakes
        // matching waiters. the private and realtime flags are stripped, and the timeout is infinite.
        case LSYS_FUTEX: {
            const uint32_t FUTEX_PRIVATE   = 0x80;
            const uint32_t FUTEX_CLOCK_RT  = 0x100;
            uint32_t op       = ecx & ~(FUTEX_PRIVATE | FUTEX_CLOCK_RT);
            bool     clock_rt = (ecx & FUTEX_CLOCK_RT) != 0;
            uint64_t uaddr = ebx;
            uint32_t val   = (uint32_t)edx;

            Process* task = Scheduler::GetCurrentProcess();
            if (!task || !task->is_user()) return -22;  // -EINVAL

            switch (op) {
                case 0:   /* FUTEX_WAIT (relative timeout) */
                case 9: { /* FUTEX_WAIT_BITSET (absolute timeout, match-any) */
                    g_ftx_wait_calls++;   // futex WAIT calls counted.
                    uint32_t cur = 0;
                    if (!read_user_u32(task, uaddr, &cur)) return -14;  // -EFAULT
                    if (cur != val) { g_ftx_wait_eagain++; return -11; }  // -EAGAIN - value already changed

                    // this honours the fourth argument as a timeout: op 0 is relative and op 9 is
                    // absolute. a timed wait gets -ETIMEDOUT so the caller re-polls instead of deadlocking.
                    uint64_t deadline_ms = 0;  // 0 == infinite
                    if (esi != 0) {
                        uint64_t sec = 0, nsec = 0;
                        if (read_user_u64(task, esi, &sec) &&
                            read_user_u64(task, esi + 8, &nsec)) {
                            uint64_t now     = Timer::GetRealMs64();
                            uint64_t want_ms = sec * 1000ull + nsec / 1000000ull;
                            if (op == 9) {
                                if (clock_rt) {
                                    // the realtime now must come from the same clock the vdso serves userspace. the
                                    // old pit-tick NowUTC inflated every CLOCK_REALTIME timeout.
                                    uint64_t real_now =
                                        TimeManager::RealtimeBaseSeconds() * 1000ull + now;
                                    deadline_ms = now + (want_ms > real_now ? want_ms - real_now : 0);
                                } else {
                                    deadline_ms = want_ms;  // monotonic == GetRealMs64
                                }
                            } else {
                                deadline_ms = now + want_ms;  // relative
                            }
                            if (deadline_ms <= now) return -110;  // -ETIMEDOUT (already due)
                        }
                    }

                    // the preferred path enqueues and deschedules by rewriting the trap frame. a
                    // caught pending signal returns -EINTR so its handler runs at the syscall boundary.
                    if (g_futex_sig && poll_signal_deliverable(Current())) return -4;
                    race_delay();   // kurono.racedelay: a signal that comes now
                    if (futex_enqueue_and_block(task, (uintptr_t)uaddr, val, 0xFFFFFFFFu, deadline_ms)) {
                        g_ftx_wait_blocked++;   // futex WAIT calls that blocked.
                        return 0;
                    }

                    // if no other user task is runnable, descheduling the last one would wedge
                    // userspace. this returns a spurious wake so the caller re-tests in ring 3.
                    g_ftx_wait_spur++;   // futex WAIT spurious wake, a marker for a spin that cannot block.
                    // not parked with a signal to take: that is EINTR, not a wake
                    if (g_futex_sig && poll_signal_deliverable(Current())) return -4;
                    return 0;
                }
                case 1:    /* FUTEX_WAKE */
                case 10: { /* FUTEX_WAKE_BITSET (match-any) */
                    int max = (int)val;
                    if (max < 0) max = 0x7FFFFFFF;
                    g_ftx_wake_calls++;   // futex WAKE calls counted.
                    int nw = futex_do_wake(task->address_space, (uintptr_t)uaddr,
                                           futex_phys_key(task, (uintptr_t)uaddr),
                                           max, 0xFFFFFFFFu);
                    g_ftx_woken_total += (nw > 0 ? (uint64_t)nw : 0);
                    return nw;
                }
                case 3:    /* FUTEX_REQUEUE */
                case 4: {  /* FUTEX_CMP_REQUEUE */
                    // there is no true requeue, so WAKE wakes all waiters on uaddr. musl tolerates
                    // wake-all because each barrier word has one waiter.
                    return futex_do_wake(task->address_space, (uintptr_t)uaddr,
                                         futex_phys_key(task, (uintptr_t)uaddr),
                                         0x7FFFFFFF, 0xFFFFFFFFu);
                }
                case 6:    /* FUTEX_LOCK_PI */
                case 7:    /* FUTEX_UNLOCK_PI */
                case 8: {  /* FUTEX_TRYLOCK_PI */
                    // there is no priority inheritance, and ENOTSUP makes libpulse use a normal mutex.
                    return -95;   // -ENOTSUP
                }
                case 11:   /* FUTEX_WAIT_REQUEUE_PI */
                case 12:   /* FUTEX_CMP_REQUEUE_PI */
                case 13: { /* FUTEX_LOCK_PI2 */
                    // same no-priority-inheritance contract as lock_pi above: a
                    // fake success would hand out a PI lock nobody owns.
                    return -95;   // -ENOTSUP
                }
                case 5: {  /* FUTEX_WAKE_OP */
                    // rmw *uaddr2, wake val on uaddr, and if the old value passes the
                    // compare also wake val2 on uaddr2. val3 is the 6th argument.
                    if (!current_syscall_frame) return -38;
                    const uint32_t enc = (uint32_t)current_syscall_frame->r9;
                    const uint64_t uaddr2 = edi;
                    const uint32_t wop = (enc >> 28) & 7, cmp = (enc >> 24) & 0xF;
                    int32_t oparg = (int32_t)(enc << 8) >> 20;
                    const int32_t cmparg = (int32_t)(enc << 20) >> 20;
                    if (enc & 0x80000000u) oparg = (int32_t)(1u << (oparg & 31));
                    if (wop > 4 || cmp > 5) return -38;
                    if ((uaddr2 & 3) || (uaddr & 3)) return -22;
                    uint32_t old = 0;
                    if (!futex_rmw_user(task, uaddr2, wop, (uint32_t)oparg, &old)) return -14;
                    int n = futex_do_wake(task->address_space, (uintptr_t)uaddr,
                                          futex_phys_key(task, (uintptr_t)uaddr),
                                          (int)val, 0xFFFFFFFFu);
                    const int32_t o = (int32_t)old;
                    const bool pass = cmp == 0 ? o == cmparg : cmp == 1 ? o != cmparg : cmp == 2 ? o < cmparg
                                    : cmp == 3 ? o <= cmparg : cmp == 4 ? o > cmparg : o >= cmparg;
                    if (pass)
                        n += futex_do_wake(task->address_space, (uintptr_t)uaddr2,
                                           futex_phys_key(task, (uintptr_t)uaddr2),
                                           (int)esi, 0xFFFFFFFFu);
                    return n;
                }
                default: {
                    // the remaining ops are not implemented: log each once, answer as
                    // linux does for an op it does not know.
                    static bool s_ftx_op_logged[16] = {};
                    uint32_t oi = op & 0xF;
                    if (!s_ftx_op_logged[oi]) {
                        s_ftx_op_logged[oi] = true;
                        SerialLogger::Log("[ftxop] unimplemented futex op=");
                        SerialLogger::LogDec((int)op);
                        SerialLogger::Log("\r\n");
                    }
                    return -38;   // ENOSYS
                }
            }
        }

        // clone(). CLONE_THREAD (as glibc/musl pthread_create issues it) creates
        // a REAL kernel thread sharing the caller's address space; everything
        // else stays fork-like. x86_64 arg order: flags,stack,ptid,ctid,tls.
        case LSYS_CLONE: {
            uint32_t  flags       = (uint32_t)ebx;
            uint64_t  child_stack = ecx;
            uint64_t  ptid        = edx;   // CLONE_PARENT_SETTID target
            uint64_t  ctid        = esi;   // CLONE_CHILD_*TID target (x86_64)
            uint64_t  tls         = edi;   // CLONE_SETTLS new fs base (x86_64)

            const uint32_t F_VM            = 0x00000100;
            const uint32_t F_VFORK         = 0x00004000;
            const uint32_t F_THREAD        = 0x00010000;
            const uint32_t F_SETTLS        = 0x00080000;
            const uint32_t F_PARENT_SETTID = 0x00100000;
            const uint32_t F_CHILD_CLEARTID= 0x00200000;
            const uint32_t F_CHILD_SETTID  = 0x01000000;

            // it goes into the fs base when the thread is switched in, and a value that is no address
            // faults there, in the scheduler
            if ((flags & F_SETTLS) && tls > USER_SPACE_TOP) return -1;   // EPERM, as linux

            {   // RLIMIT_NPROC
                LinuxProcess* np = Current();
                if (np && !plim::nproc_allows(np)) return -11;
            }

            // [spawn] (fftrace): subprocess launches (fork/vfork).
            {
                LinuxProcess* lcs = Current();
                if (g_fftrace && lcs && lcs->pid >= 100 && lcs->pid < 140 &&
                    ((flags & F_VFORK) || !(flags & (F_THREAD | F_VM)))) {
                    SerialLogger::Log("[spawn] pid="); SerialLogger::LogDec(lcs->pid);
                    SerialLogger::Log(" flags="); SerialLogger::LogHex(flags);
                    SerialLogger::Log("\r\n");
                }
            }

            // CLONE_VFORK creates the child through the thread path with its own fd table,
            // then suspends the parent until the child execs or exits.
            /* no early return - vfork proceeds through the thread path below. */

            // a plain fork-style clone routes to the cow fork that works, since busybox ash
            // forks for every pipeline. the other path cannot exec, so it fails with EAGAIN.
            if (!(flags & (F_THREAD | F_VM)) && !child_stack) {
                // glibc's _Fork is clone(CHILD_SETTID | CHILD_CLEARTID | SIGCHLD, 0,
                // 0, &THREAD_SELF->tid): hand the ctid request to sys_fork, which
                // applies it to the child before the child can run. dropping it
                // left a glibc child with its parent's tid in its own tcb.
                {
                    uint32_t fc = SMP::CpuIndex();
                    if (fc >= SMP_MAX_CPUS) fc = 0;
                    g_fork_ctid[fc] = ctid;
                    g_fork_ctid_mode[fc] = (uint8_t)(((flags & F_CHILD_SETTID) ? 1 : 0) |
                                                     ((flags & F_CHILD_CLEARTID) ? 2 : 0));
                }
                // sys_fork can be killed and reaped while it runs, when the wait4 is elided. So remember
                // which record and mapping the ptid write goes to.
                LinuxProcess* fpp = Current();
                Process* fpt = Scheduler::GetCurrentProcess();
                int fpidx = fpp ? LinuxSyscall::SlotOf(fpp) : -1;
                uint32_t fplpid = fpp ? fpp->pid : 0;
                uint32_t fpgen = lsx::proc_gen_of(fpidx);
                int32_t fr = sys_fork();
                if (fr > 0 && (flags & F_PARENT_SETTID) && ptid && fpp && fpt) {
                    // the parent's memory only (linux): privatise a cow page first,
                    // or the direct-map store lands in the frame the child shares.
                    bool okp = lsx::proc_record_alive(fpp, fpidx, fplpid, fpgen, fpt);
                    if (okp) {
                        uint64_t fas = fpt->address_space;
                        bool fmmh = lsx::mm_lock_as(fas);
                        proc_ensure_user_page(fpt, nullptr, ptid);
                        write_user_u32(fpt, ptid, (uint32_t)fr);
                        if (fmmh) lsx::mm_unlock_as(fas);
                    }
                }
                return fr;
            }
            if (!(flags & (F_THREAD | F_VM)) || !child_stack) {
                return -11;  // -EAGAIN
            }

            LinuxProcess* parent       = Current();
            Process*      parent_task  = Scheduler::GetCurrentProcess();
            if (!parent || !parent_task || !parent_task->is_user()) return -22;
            // snapshot the parent record under g_proc_lock. The parent can be killed, reaped and have its
            // slot republished while this clone fills in the child, even though parent_task, this cpu's
            // task, stays alive.
            const int      cp_pidx = LinuxSyscall::SlotOf(parent);
            const uint32_t cp_lpid = parent->pid;
            const uint32_t cp_gen  = lsx::proc_gen_of(cp_pidx);
            lsx::ProcParentSnap cpsnap;
            if (!lsx::proc_snapshot_parent(cp_pidx, parent, cp_lpid, cp_gen, parent_task, &cpsnap))
                return -4;   // killed/reaped mid-clone

            // a CLONE_VFORK child stack inside the parent's stack shares it and can grow over
            // the parent's live frames. this moves it to a fresh isolated stack.
            uint64_t eff_child_stack = child_stack;
            uint64_t vf_orig_sp = 0, vf_copy_sp = 0, vf_copy_len = 0, vf_base = 0;
            bool vf_fault = false;
            if ((flags & F_VFORK) &&
                child_stack >= 0x3FA00000ULL && child_stack < 0x40200000ULL) {
                const uint64_t VF_BYTES = 4ULL * 1024 * 1024;
                const uint64_t VF_WIN   = 64ULL * 1024;   // copied parent-frame window
                // choose, map and register the stack under the parent space's mm lock, the same way sys_mmap
                // does, and advance the group pointer past the stack. g_mmap_lock is only used in revert mode,
                // so it is never nested under mm.
                bool vf_mmh = lsx::mm_lock_as(parent_task->address_space);
                if (!vf_mmh) g_mmap_lock.Lock();
                {
                    uint64_t vbase = choose_mmap_base(parent_task, 0, VF_BYTES, false, nullptr);
                    bool okmap = (vbase != 0);
                    for (uint64_t o = 0; okmap && o < VF_BYTES; o += PAGE_SIZE) {
                        void* pg = PMM::AllocBytes(PAGE_SIZE);
                        if (!pg) { okmap = false; break; }
                        memset(pg, 0, PAGE_SIZE);
                        if (!KernelVMM::MapPageInAddressSpace(parent_task->address_space,
                                vbase + o, (uint64_t)(uintptr_t)pg, PTE_USER | PTE_WRITABLE)) {
                            PMM::FreeBytes(pg, PAGE_SIZE); okmap = false; break;
                        }
                    }
                    if (okmap) {
                        add_region(parent_task, vbase, vbase + VF_BYTES,
                                   PTE_USER | PTE_WRITABLE, USER_REGION_MMAP);
                        if (g_mm_groupbump) mm_commit(parent_task, vbase + VF_BYTES);
                        uint64_t fresh_sp = (vbase + VF_BYTES - VF_WIN) & ~0xFULL;
                        vf_base = vbase;
                        // the window stops at the main stack's top: past 0x40200000
                        // the parent's va is the kernel identity map, which the old
                        // full 64 kb copy read here and the copy-back then wrote
                        // back over live physical memory.
                        uint64_t win = VF_WIN;
                        if (g_vfork_copyfix && child_stack + win > 0x40200000ULL) win = 0x40200000ULL - child_stack;
                        // both VAs live in the active (parent) address space; the
                        // kernel may touch these user pages directly. SMAP: that is
                        // a declared user copy, so open the AC window for it.
                        // a program may name any address in there, one it has unmapped too
                        uint8_t* kb = (uint8_t*)KernelHeap::Alloc((size_t)win);
                        // as much of the window as is there: linux does not look at it at all
                        uint64_t have = 0;
                        while (kb && have < win) {
                            uint64_t n = PAGE_SIZE - ((child_stack + have) & (PAGE_SIZE - 1));
                            if (n > win - have) n = win - have;
                            if (UAccess::CopyFromUser(kb + have, child_stack + have, n) != 0) break;
                            have += n;
                        }
                        win = have;
                        const bool copied = have && UAccess::CopyToUser(fresh_sp, kb, have) == 0;
                        if (kb) KernelHeap::Free(kb);
                        if (!copied) vf_fault = true;
                        else {
                            eff_child_stack = fresh_sp;
                            vf_orig_sp = child_stack; vf_copy_sp = fresh_sp; vf_copy_len = win;
                        }
                    }
                }
                if (vf_mmh) lsx::mm_unlock_as(parent_task->address_space);
                else g_mmap_lock.Unlock();
                if (vf_fault) { sys_munmap((uintptr_t)vf_base, VF_BYTES); return -14; }   // EFAULT
            }

            // musl reuses a retired thread's stack slot while an old schedulable sibling on
            // that exact slot was never reaped. if the stack top matches, musl cleared its ctid, so reap it.
            {
                Process* stale = Scheduler::LiveSiblingWithStackTop(
                    parent_task->address_space, eff_child_stack);
                // only for a new thread: the short stack of a vfork child may lie right above
                // a live thread's, and that thread was ended here (user mode linux lost its
                // interrupt thread that way).
                if (stale && stale != parent_task && (flags & 0x00010000u)) {
                    static uint32_t s_cc_logs = 0;
                    if (s_cc_logs < 16) {
                        s_cc_logs++;
                        SerialLogger::Log("[CLONECLASH] reap slot=");
                        SerialLogger::LogHex64(eff_child_stack);
                        SerialLogger::Log(" stale=");
                        SerialLogger::LogDec((int)stale->pid);
                        SerialLogger::Log(" st=");
                        SerialLogger::LogDec((int)stale->state);
                        SerialLogger::Log(" oncpu=");
                        SerialLogger::LogDec((int)stale->on_cpu);
                        SerialLogger::Log("\r\n");
                    }
                    Scheduler::MarkProcessExited(stale, 0);   // Terminate + dequeue
                }
            }

            // spawn the schedulable thread task that shares parent_task's cr3.
            retire_sweep();   // give exited threads' cap slots back first
            Process* thread_task = Scheduler::CreateUserThread(
                parent_task, eff_child_stack, tls, (flags & F_SETTLS) != 0);
            if (!thread_task) return -11;  // -EAGAIN (out of task slots)

            // the child is enqueued Ready before its LinuxProcess, fd table and settid setup
            // finish. pin it to the bsp until then so an ap cannot run a half-built thread.
            thread_task->cpu_affinity = 1;   // bit 0 = bsp only
            // CLONE_VFORK registers the link before anything can make the child runnable
            // elsewhere. registered later, a child that ran to exec found no link and the parent parked.
            if (flags & F_VFORK) {
                if (g_vfork_fix) poll_unregister(parent_task);
                vfork_register(thread_task, parent_task);
                vfork_set_stack_copy(thread_task, vf_orig_sp, vf_copy_sp, vf_copy_len);
            }
            // with the creator on an ap in the old mode, the bsp runs ring 3 there, so the pin is
            // the creating ap, which is busy in this syscall.
            if (!Scheduler::SchedV2() && SMP::CpuIndex() != 0 && SMP::CpuIndex() < 8)
                thread_task->cpu_affinity = (uint8_t)(1u << SMP::CpuIndex());

            // both the int 0x80 and x86_64 SYSCALL paths now build a full
            // InterruptFrame and set current_syscall_frame before dispatch, so the
            // parent's user_frame was freshly saved and CreateUserThread copied a
            // correct post-clone rip/rflags with musl's child start fn live in r9.
            // no frame fixup needed.

            // every schedulable user task needs a LinuxProcess whose ->task
            // points back at it. give the thread its own context copying the
            // parent's fds/cwd/brk.
            lsx::proc_set_defer_publish(true);   // fill task/fds before the record is visible
            lsx::proc_set_thread_new((flags & F_THREAD) != 0);
            int tidx = CreateProcess(cpsnap.name, cpsnap.uid, cpsnap.gid);
            lsx::proc_set_thread_new(false);
            lsx::proc_set_defer_publish(false);
            if (tidx < 0) {
                Scheduler::DestroyProcess(thread_task);
                return -11;
            }
            LinuxProcess* tproc = &procs[tidx];
            tproc->ppid        = cpsnap.pid;
            tproc->euid        = cpsnap.euid;
            tproc->egid        = cpsnap.egid;
            tproc->brk_base    = cpsnap.brk_base;
            tproc->brk_current = cpsnap.brk_cur;
            tproc->brk_max     = cpsnap.brk_max;
            tproc->exit_code   = -1;
            tproc->exited      = false;
            tproc->task        = thread_task;
            tproc->signal_mask = cpsnap.sigmask;
            // a new thread inherits the group's blocked mask and shares the
            // group's handler table (keyed by the leader, which region_owner walks
            // to); its own pending set starts empty.
            tproc->sig_blocked = cpsnap.sigblocked;
            tproc->sig_pending = 0;
            g_proc_umask[tidx] = cpsnap.umask;
            g_proc_appprof[tidx] = (cp_pidx >= 0 && cp_pidx < LINUX_MAX_PROCS) ? g_proc_appprof[cp_pidx] : 0;
            ls_scpy(tproc->cwd,  cpsnap.cwd,  sizeof(tproc->cwd));
            ls_scpy(tproc->name, cpsnap.name, sizeof(tproc->name));
            // a thread shows its group's argv; copy it only while the parent record
            // is still the live one (it may have been reaped+republished).
            lsx::proc_copy_cmdline_if_alive(tproc, parent, cp_pidx, cp_lpid, cp_gen, parent_task);
            // CLONE_FILES makes the thread share the leader's fd table, so fds opened by one
            // thread are visible to siblings. the inherit runs under g_proc_lock.
            if (!lsx::proc_fork_inherit_fds(cp_pidx, parent, cp_lpid, cp_gen, parent_task,
                                            tproc, (flags & 0x400u) != 0)) {
                lsx::proc_slot_release(tidx, tproc);
                Scheduler::DestroyProcess(thread_task);
                return -4;   // parent was killed/reaped during the clone
            }

            int32_t tid = (int32_t)tproc->pid;

            // [tnew] trace thread creation (parent -> new tid + flags) so we can map
            // the launcher/IO thread + correlate with [texit].
            {
                LinuxProcess* _pp = Current();
                // name every clone for all user pids, so a missing participant names itself. A wedged
                // snapshot showed 4 threads where good boots have 7.
                if (g_fftrace && _pp && _pp->pid >= 20) {
                    SerialLogger::Log("[tnew] par="); SerialLogger::LogDec(_pp->pid);
                    SerialLogger::Log(" tid="); SerialLogger::LogDec(tid);
                    SerialLogger::Log(" flags="); SerialLogger::LogHex(flags);
                    // ptid(edx/rdx) vs ctid(esi/r10): musl sets both = &new->tid.
                    // if they DIFFER here, kurono mis-captures r10 (the clear_child_tid
                    // deadlock: exit wakes the wrong addr, pthread_join never wakes).
                    SerialLogger::Log(" ptid="); SerialLogger::LogHex((uint32_t)ptid);
                    SerialLogger::Log(" ctid="); SerialLogger::LogHex((uint32_t)ctid);
                    SerialLogger::Log("\r\n");
                }
            }

            // CLONE_PARENT_SETTID and CLONE_CHILD_SETTID publish the tid through the shared address
            // space, visible to parent and child. The tid page can be a not-present demand-zero page, and
            // a sibling can munmap it. A bare kernel store to ptid would fault, so both stores ensure the
            // page and run in one mm span.
            if ((flags & (F_PARENT_SETTID | F_CHILD_SETTID)) && (ptid || ctid)) {
                uint64_t sas = parent_task->address_space;
                bool smmh = lsx::mm_lock_as(sas);
                if ((flags & F_PARENT_SETTID) && ptid) {
                    proc_ensure_user_page(parent_task, nullptr, ptid);
                    write_user_u32(parent_task, ptid, (uint32_t)tid);
                }
                if ((flags & F_CHILD_SETTID) && ctid) {
                    proc_ensure_user_page(parent_task, nullptr, ctid);
                    write_user_u32(parent_task, ctid, (uint32_t)tid);
                }
                if (smmh) lsx::mm_unlock_as(sas);
            }

            // CLONE_CHILD_CLEARTID: remember ctid so thread exit zeroes it and
            // futex-wakes any joiner (pthread_join waits on exactly this).
            if (flags & F_CHILD_CLEARTID) thread_task->clear_child_tid = ctid;

            // publish last, and refuse a child that a group kill already terminated. It shares our
            // address space, so CollectAddressSpaceGroup can see it. An unpublished record that points at a
            // dead task cannot be reached by wait4, and its slot would later be reused under an unrelated
            // process.
            if (!lsx::proc_publish_deferred(tidx, tproc)) {
                Scheduler::DestroyProcess(thread_task);
                return tid;
            }

            // setup is complete, so release the bsp pin. By default (bsp-pile) a fresh thread's zero
            // last_run_cpu keeps it on the bsp, the wedge-free floor. With kurono.madvlazy (g_madv_lazy)
            // it is spread to a round-robin home AP. The paired lazy madvise removes the remap that made
            // cross-cpu stores go stale, so the spread should be wedge-safe.
            if (g_madv_lazy) {
                static uint32_t s_home_rr = 0;
                uint32_t online = SMP::OnlineCount();
                if (online > 1) {
                    uint32_t home = 1u + (__atomic_fetch_add(&s_home_rr, 1u, __ATOMIC_RELAXED)
                                          % (online - 1));   // 1..online-1, skip bsp
                    if (home >= SMP_MAX_CPUS) home = 1;
                    thread_task->cpu_affinity = (uint8_t)(1u << home);
                    thread_task->last_run_cpu = (uint8_t)home;   // first run = home
                } else {
                    thread_task->cpu_affinity = 0;
                }
            } else if (!Scheduler::SchedV2() && parent_task->cpu_affinity &&
                       (parent_task->cpu_affinity & 1u) == 0) {
                // a creator kept off the bsp, such as a Userspace::SpawnDetached daemon pinned to its ap,
                // passes the pin on, as linux threads inherit affinity. Without it the daemon's worker threads
                // pile onto the bsp and get in the way of the kernel procs.
                thread_task->cpu_affinity = parent_task->cpu_affinity;
                thread_task->last_run_cpu = parent_task->last_run_cpu;
            } else {
                thread_task->cpu_affinity = 0;
            }
            // sched=2: the new thread just became claimable; wake a halted ap for
            // it now instead of leaving it to the next 10ms lapic tick.
            if (Scheduler::SchedV2()) Scheduler::KickIdleCpu();

            // CLONE_VFORK suspends this parent until the child execs or exits. it sets the
            // return value, marks blocked, registers the link and yields to the child.
            if (flags & F_VFORK) {
                parent_task->user_frame.rax = (uint64_t)(uint32_t)tid;
                // the child may already have exec'd or exited (it can run on an ap since the pin was
                // released): the link is gone then, so do not park.
                if (!vfork_park(thread_task, parent_task, true)) return tid;
                if (!switch_to_ready_user(current_syscall_frame)) {
                    // nothing else to run here: leave the cpu idle and sleep all the same. going on beside
                    // the child was the rule on a quiet machine, and glibc's posix_spawn has what the
                    // child reads on the parent's stack: popen failed with 127
                    if (SMP::CpuIndex() != 0 && Scheduler::ApResumable(parent_task)) {
                        bool park = false;
                        uint64_t sf; Scheduler::StateLock(&sf);
                        if (__atomic_load_n((int*)&parent_task->state, __ATOMIC_RELAXED) == (int)Process_Blocked) {
                            parent_task->last_run_cpu = (uint8_t)SMP::CpuIndex();
                            parent_task->released_ms  = Scheduler::NowMs();
                            park = true;
                        } else Scheduler::SetLiveState(parent_task, Process_Running);   // woken already
                        Scheduler::StateUnlock(sf);
                        if (park) {
                            Scheduler::ReleaseOnCpu(parent_task);
                            SMP::ApIdleFrame(current_syscall_frame);
                            current_frame_rewritten = true;
                        }
                        return tid;
                    }
                    // the parent never slept here, so do not consume the link. Leave it for the child's exec or
                    // exit. vfork_wake_parent already accepts a parent that is not parked, and execve then promotes
                    // the child.
                    vfork_park(thread_task, parent_task, false);
                    uint64_t sf; Scheduler::StateLock(&sf); Scheduler::SetLiveState(parent_task, Process_Running); Scheduler::StateUnlock(sf);
                }
            }

            return tid;  // parent sees the child tid; the child returns 0 (frame)
        }

        // rt_sigaction(sig, act, oldact, sigsetsize): store/return the per-group
        // handler table entry. handlers are SHARED across the thread group (keyed
        // by the region_owner leader), matching linux. the x86_64 kernel struct
        // sigaction is { handler(8), flags(8), restorer(8), mask(8) }.
        case LSYS_RT_SIGACTION: {
            int sig = (int)ebx;
            if (sig <= 0 || sig >= 64) return -22;             // -EINVAL
            if (sig == 9 || sig == 19) return -22;             // SIGKILL/SIGSTOP uncatchable
            Process* task = Scheduler::GetCurrentProcess();
            if (!task || !task->is_user()) return -22;
            Process* leader = region_owner(task);
            // kurono.kls.sigact=global runs the serial body (the elide hook also refuses 13), so it
            // reverts to the locked path.
            static int8_t s_sigact_rev = -1;
            if (s_sigact_rev < 0) s_sigact_rev = ls_boot_flag("kurono.kls.sigact=global") ? 1 : 0;
            if (s_sigact_rev) {
                const LinuxSigaction* uact = (const LinuxSigaction*)(uintptr_t)ecx;
                LinuxSigaction* uold = (LinuxSigaction*)(uintptr_t)edx;
                if (g_vfsig_own && leader != task && vfork_is_child(task)) {
                    LinuxSigGroup* own = sig_group_for(task, false);
                    if (!own && uact) {
                        LinuxSigGroup* pg = sig_group_for(leader, false);
                        own = sig_group_for(task, true);
                        if (own && pg) {
                            SpinLockGuard _g(g_sig_lock);
                            for (int sn = 0; sn < 64; sn++) own->act[sn] = pg->act[sn];
                        }
                    }
                    if (own) leader = task;
                }
                LinuxSigGroup* grp = sig_group_for(leader, uact != nullptr);
                if (uold) {
                    if (grp) *uold = grp->act[sig];
                    else { uold->handler = 0; uold->flags = 0; uold->restorer = 0; uold->mask = 0; }
                    uold->mask = sigset_to_user(uold->mask);   // kernel bit -> user bit
                }
                if (uact) {
                    if (!grp) return -12;                          // -ENOMEM (table full)
                    grp->act[sig] = *uact;
                    grp->act[sig].mask = sigset_from_user(uact->mask);   // user bit -> kernel bit
                }
                return 0;
            }
            uint64_t uact_p = ecx, uold_p = edx;
            // user structs through UAccess (the old body dereferenced them raw).
            // EFAULT on the new action leaves the handler unchanged; the oldset is
            // copied after the install and may still EFAULT, like linux.
            LinuxSigaction in; memset(&in, 0, sizeof(in));
            bool have_new = uact_p != 0;
            if (have_new && (!UAccess::AccessOk(uact_p, sizeof(LinuxSigaction)) ||
                             UAccess::CopyFromUser(&in, uact_p, sizeof(in)) != 0)) return -14;
            // a pending vfork child (posix_spawn: CLONE_VM|CLONE_VFORK, no CLONE_SIGHAND)
            // has its OWN handler table on linux. the child gets a copy of the
            // parent's on its first write, all in one g_sig_lock hold.
            if (g_vfsig_own && leader != task && vfork_is_child(task)) {
                LinuxSigaction probe;
                if (sig_action_get(task, sig, &probe)) leader = task;
                else if (have_new && sig_group_copy_for_child(leader, task)) leader = task;
            }
            LinuxSigaction old; memset(&old, 0, sizeof(old));
            bool have_old = false;
            if (have_new) {
                if (!leader || !sig_action_set(leader, sig, &in, uold_p ? &old : nullptr)) return -12;
                have_old = uold_p != 0;
            } else if (uold_p && leader && sig_action_get(leader, sig, &old)) {
                have_old = true;
            }
            if (uold_p) {
                if (!have_old) memset(&old, 0, sizeof(old));
                old.mask = sigset_to_user(old.mask);   // kernel bit -> user bit
                if (!UAccess::AccessOk(uold_p, sizeof(old)) ||
                    UAccess::CopyToUser(uold_p, &old, sizeof(old)) != 0) return -14;
            }
            return 0;
        }
        // rt_sigprocmask(how, set, oldset, sigsetsize): honour SIG_BLOCK(0) /
        // SIG_UNBLOCK(1) / SIG_SETMASK(2) on the per-thread blocked mask, return
        // the old mask. SIGKILL/SIGSTOP can never be blocked.
        case LSYS_RT_SIGPROCMASK: {
            int how = (int)ebx;
            LinuxProcess* p = Current();
            if (!p) return -22;
            // N6: EFAULT-clean user copies. the set is read in first (a fault
            // leaves sig_blocked unchanged), the old mask is copied out after the
            // apply (linux keeps the new mask even if that copy faults).
            uint64_t v = 0;
            bool have_set = ecx != 0;
            if (have_set) {
                if (UAccess::CopyFromUser(&v, (uint64_t)ecx, 8) != 0) return -14;
                v = sigset_from_user(v) & ~((1ull << 9) | (1ull << 19));   // never KILL/STOP
            }
            uint64_t old = sigset_to_user(p->sig_blocked);   // kernel bit -> user bit
            if (have_set) {
                if      (how == 0) p->sig_blocked |= v;               // SIG_BLOCK
                else if (how == 1) p->sig_blocked &= ~v;              // SIG_UNBLOCK
                else if (how == 2) p->sig_blocked = v;                // SIG_SETMASK
                else return -22;
            }
            if (edx && UAccess::CopyToUser((uint64_t)edx, &old, 8) != 0) return -14;
            return 0;
        }
        // sigaltstack(ss, old_ss): stack_t { void* ss_sp; int ss_flags; size_t
        // ss_size } (24 bytes). the setting lives in the g_sigalt side table and
        // sig_build_frame uses it for SA_ONSTACK handlers.
        case LSYS_SIGALTSTACK: {
            Process* task = Scheduler::GetCurrentProcess();
            if (!task || !task->is_user() || !current_syscall_frame) return -22;
            uint64_t cur_sp = 0, cur_size = 0; uint32_t cur_flags = 0;
            bool have = sigalt_get(task, &cur_sp, &cur_size, &cur_flags) && cur_size;
            bool on = have && sigalt_on(current_syscall_frame->rsp, cur_sp, cur_size);
            if (ecx) {
                uint8_t st[24]; memset(st, 0, sizeof(st));
                if (have) {
                    *(uint64_t*)st = cur_sp;
                    *(uint32_t*)(st + 8) = (cur_flags & L_SS_AUTODISARM) | (on ? L_SS_ONSTACK : 0);
                    *(uint64_t*)(st + 16) = cur_size;
                } else {
                    *(uint32_t*)(st + 8) = L_SS_DISABLE;
                }
                if (UAccess::CopyToUser(ecx, st, sizeof(st)) != 0) return -14;
            }
            if (ebx) {
                uint8_t st[24];
                if (UAccess::CopyFromUser(st, ebx, sizeof(st)) != 0) return -14;
                if (on) return -1;                          // -EPERM: running on it
                uint64_t nsp = *(uint64_t*)st;
                uint32_t nfl = *(uint32_t*)(st + 8);
                uint64_t nsz = *(uint64_t*)(st + 16);
                uint32_t mode = nfl & ~L_SS_AUTODISARM;
                if (mode != 0 && mode != L_SS_DISABLE && mode != L_SS_ONSTACK) return -22;
                if (mode == L_SS_DISABLE) { sigalt_set(task, 0, 0, 0); return 0; }
                if (nsz < L_MINSIGSTKSZ) return -12;        // -ENOMEM
                if (nsp >= 0x0000800000000000ull || nsz > 0x0000800000000000ull - nsp) return -14;
                if (!sigalt_set(task, nsp, nsz, nfl & L_SS_AUTODISARM)) return -12;
            }
            return 0;
        }
        // rt_sigreturn(): restore the interrupted context from the rt sigframe the
        // delivery path wrote. the restorer entered us with RSP pointing at the
        // ucontext (its `ret` popped the pretcode), so mcontext is at rsp+40. this
        // completes the handler round trip.
        case LSYS_RT_SIGRETURN: {
            Process* task = Scheduler::GetCurrentProcess();
            if (!task || !task->is_user() || !current_syscall_frame) return 0;
            // this body runs elided, so the per-cpu linux index is not trustworthy. resolve
            // the caller's record from its task instead.
            int sret_pidx = find_process_index_by_task(task);
            LinuxProcess* sret_p = sret_pidx >= 0 ? LinuxSyscall::GetProcess(sret_pidx) : nullptr;
            uint64_t uc = current_syscall_frame->rsp;
            uint8_t mc[256];
            if (!sig_read_user(task, uc + UC_MCONTEXT_OFF, mc, sizeof(mc))) {
                sig_force_segv(task, sret_p);
                return -14;
            }
            // this validates rip and rsp as canonical user addresses before the trap frame.
            {
                uint64_t nrip = *(uint64_t*)(mc + MC_RIP);
                uint64_t nrsp = *(uint64_t*)(mc + MC_RSP);
                if (nrip >= 0x00007FFFFFFFF000ull || nrsp >= 0x0000800000000000ull) {
                    SerialLogger::Log("[sig] rt_sigreturn: bad user context, SIGSEGV\r\n");
                    sig_force_segv(task, sret_p);
                    return -14;
                }
            }
            // the fpu/sse state saved in the frame (ls_sig.cpp sig_build_frame)
            // goes back into fpu_state; the exit path loads it. a null fpstate
            // means the init state, as on linux. mxcsr is masked with the cpu's
            // mxcsr_mask, or fxrstor would #gp in ring 0 on a bad value.
            if (g_sched_fx_eager) {
                uint64_t fpa = *(uint64_t*)(mc + 184);
                uint32_t mmask = *(uint32_t*)(task->fpu_state + 28);
                if (!mmask) mmask = 0xFFBF;
                bool fp_ok = true;
                if (fpa) {
                    fp_ok = !(fpa & 0xF) && fpa < 0x00007FFFFFFFF000ull &&
                            sig_read_user(task, fpa, task->fpu_state, 464);
                } else {
                    memset(task->fpu_state, 0, sizeof(task->fpu_state));
                    *(uint16_t*)(task->fpu_state + 0)  = 0x037F;
                    *(uint32_t*)(task->fpu_state + 24) = 0x1F80;
                }
                *(uint32_t*)(task->fpu_state + 24) &= mmask;
                *(uint32_t*)(task->fpu_state + 28) = mmask;
                if (!fp_ok) {
                    SerialLogger::Log("[sig] rt_sigreturn: bad fpstate, SIGSEGV\r\n");
                    sig_force_segv(task, sret_p);
                    return -14;
                }
            }
            InterruptFrame* f = current_syscall_frame;
            f->r8  = *(uint64_t*)(mc + MC_R8);  f->r9  = *(uint64_t*)(mc + MC_R9);
            f->r10 = *(uint64_t*)(mc + MC_R10); f->r11 = *(uint64_t*)(mc + MC_R11);
            f->r12 = *(uint64_t*)(mc + MC_R12); f->r13 = *(uint64_t*)(mc + MC_R13);
            f->r14 = *(uint64_t*)(mc + MC_R14); f->r15 = *(uint64_t*)(mc + MC_R15);
            f->rdi = *(uint64_t*)(mc + MC_RDI); f->rsi = *(uint64_t*)(mc + MC_RSI);
            f->rbp = *(uint64_t*)(mc + MC_RBP); f->rbx = *(uint64_t*)(mc + MC_RBX);
            f->rdx = *(uint64_t*)(mc + MC_RDX); f->rax = *(uint64_t*)(mc + MC_RAX);
            f->rcx = *(uint64_t*)(mc + MC_RCX); f->rsp = *(uint64_t*)(mc + MC_RSP);
            f->rip = *(uint64_t*)(mc + MC_RIP);
            // sanitize the restored rflags: keep the arithmetic/direction/overflow
            // status bits, force IF + the reserved bit, drop TF/IOPL/NT.
            uint64_t efl = *(uint64_t*)(mc + MC_EFL);
            f->rflags = (efl & 0x0000000000000DD5ull) | 0x202ull;   // trap flag too: a program may step itself
            // restore the blocked mask the handler ran under.
            uint64_t oldmask = 0;
            if (sig_read_user(task, uc + UC_SIGMASK_OFF, &oldmask, 8)) {
                if (sret_p) sret_p->sig_blocked = sigset_from_user(oldmask);   // user bit -> kernel bit
            }
            // restore the alternate stack setting saved in uc_stack (SS_AUTODISARM
            // disarmed it for the handler).
            {
                uint8_t st[24];
                if (sig_read_user(task, uc + 16, st, sizeof(st))) {
                    uint64_t ssp = *(uint64_t*)st;
                    uint32_t sfl = *(uint32_t*)(st + 8);
                    uint64_t ssz = *(uint64_t*)(st + 16);
                    if (sfl & L_SS_DISABLE) sigalt_set(task, 0, 0, 0);
                    else if (ssz >= L_MINSIGSTKSZ && ssp < 0x0000800000000000ull &&
                             !sigalt_on(f->rsp, ssp, ssz))
                        sigalt_set(task, ssp, ssz, sfl & L_SS_AUTODISARM);
                }
            }
            Scheduler::SaveUserFrame(task, f, 9);   // site 9 = rt_sigreturn
            current_frame_rewritten = true;   // we rewrote the frame; keep our rax
            return 0;
        }
        // rt_sigsuspend and the i386 numbering: there is no real suspend yet, so report EINTR.
        // i386 174, 175 and 173 are only reached by a 32-bit binary. the x86_64 path uses the
        // LSYS_RT_SIG* synonyms above.
        case 174:  // i386 rt_sigaction (32-bit binaries only)
        case 175:  // i386 rt_sigprocmask
        case 173:  // i386 rt_sigreturn
        case LSYS_RT_SIGSUSPEND: {
            // this swaps in a temporary signal mask, and a signal it unblocks returns EINTR.
            // with nothing pending it waits a short bounded slice with kls released.
            LinuxProcess* lp = Current();
            if (!lp) return -4;
            int ssi = (int)(lp - procs);
            if (ssi < 0 || ssi >= LINUX_MAX_PROCS) return -4;
            uint64_t m = 0;
            if (ebx && UAccess::CopyFromUser(&m, ebx, sizeof(m)) != 0) return -14;
            m = sigset_from_user(m) & ~((1ull << 9) | (1ull << 19));   // user bit -> kernel bit
            uint64_t old = lp->sig_blocked;
            // a restart after a park: the real mask was stashed at the park, the
            // live one is still the temporary mask
            if (g_ss_parked[ssi]) { old = g_ss_park_old[ssi]; g_ss_parked[ssi] = false; }
            lp->sig_blocked = m;
            if (!(lp->sig_pending & ~m)) {
                uint32_t sc = SMP::CpuIndex(); if (sc >= SMP_MAX_CPUS) sc = 0;
                // this parks on every cpu including the bsp, because the old in-place wait kept a
                // sibling on the same cpu from running. kurono.sigsusyield=0 keeps the old wait.
                bool sp = (g_sigsus_park || g_sigsus_yield) && (sc != 0 || g_sigsus_yield) && g_x64_entry[sc];
                if (sp) {
                    g_ss_parked[ssi] = true; g_ss_park_old[ssi] = old;
                    if (poll_try_deschedule(lp, 130)) {   // x64 rt_sigsuspend restarts
                        Scheduler::WakeLatNoteWaitPark(4);
                        return 0;
                    }
                    g_ss_parked[ssi] = false;
                }
                if (sc == 0) pump_ui_throttled();
                if (!sp) kls_relax_sleep_ms(20);
            }
            if (lp->sig_pending & ~m) {
                g_ss_old[ssi] = old;
                g_ss_valid[ssi] = true;       // the mask is restored when the signal is delivered
                return -4;
            }
            lp->sig_blocked = old;
            return -4;
        }
        // LSYS_RT_SIGPENDING moved to the Tier-7 build-out block below, where it
        // writes the process's real pending-signal mask into the user set.

        // poll, select, ppoll and pselect6 walk the user array and compute revents from
        // the readiness logic epoll uses. blocking and timeout live in do_poll_wait.
        case LSYS_POLL: {
            // poll(fds, nfds, timeout_ms): edx == timeout in ms, <0 == infinite
            int32_t ms = (int32_t)edx;
            if (ecx && (ecx > 0x10000u || !UAccess::AccessOk(ebx, (uint64_t)ecx * 8u))) return -14;   // revents is stored
            return do_poll_wait(Current(), (void*)(uintptr_t)ebx, ecx,
                                ms < 0 ? (int64_t)-1 : (int64_t)ms, 7);  // x86_64 poll nr
        }
        case LSYS_PPOLL: {
            // ppoll(fds, nfds, const timespec*, sigmask, sigsetsize): edx == a
            // timespec* (null == infinite). parse it to ms and honour it so
            // glib's main loop blocks instead of busy-spinning on ppoll.
            if (ecx && (ecx > 0x10000u || !UAccess::AccessOk(ebx, (uint64_t)ecx * 8u))) return -14;
            int64_t to = -1;
            if (edx) {
                int e = user_timespec_ms(edx, &to);
                if (e) return e;
            }
            return do_poll_wait(Current(), (void*)(uintptr_t)ebx, ecx, to, 271);  // x86_64 ppoll nr
        }
        // select and pselect6 translate the fd_sets into a pollfd array and use poll's
        // wait. read and write sets are honoured, and exceptfds is untouched.
        case LSYS_SELECT:
        case LSYS_PSELECT6: {
            LinuxProcess* p = Current();
            if (!p) return -3;
            int maxfd = (int)ebx;
            if (maxfd < 0) return -22;
            if (maxfd > LINUX_MAX_FDS) maxfd = LINUX_MAX_FDS;
            const uint64_t setp[3] = { ecx, edx, esi };   // read, write, except
            const uint64_t bytes = (uint64_t)((maxfd + 63) / 64) * 8;
            uint64_t in[3][LINUX_MAX_FDS / 64] = {}, out[3][LINUX_MAX_FDS / 64] = {};
            int64_t to = -1;
            if (edi) {
                int64_t t[2];
                if (UAccess::CopyFromUser(t, edi, sizeof(t)) != 0) return -14;
                const int64_t per_ms = eax == LSYS_SELECT ? 1000 : 1000000;   // timeval or timespec
                if (t[0] < 0 || t[1] < 0 || (eax != LSYS_SELECT && t[1] >= 1000000000LL)) return -22;
                if (t[0] > 0x7FFFFFFF / 1000) to = 0x7FFFFFFF;
                else to = t[0] * 1000 + (t[1] + per_ms - 1) / per_ms;
            }
            for (int k = 0; k < 3; k++)
                if (setp[k] && bytes && UAccess::CopyFromUser(in[k], setp[k], bytes) != 0) return -14;
            struct PFd { int fd; int16_t events; int16_t revents; };
            PFd* pf = (PFd*)KernelHeap::Alloc(sizeof(PFd) * (maxfd ? maxfd : 1));
            if (!pf) return -12;
            struct PfFree { PFd* q; ~PfFree() { KernelHeap::Free(q); } } _pf{pf};
            int n = 0;
            for (int fd = 0; fd < maxfd; fd++) {
                const uint64_t bit = 1ull << (fd & 63); const int w = fd >> 6;
                if (!((in[0][w] | in[1][w] | in[2][w]) & bit)) continue;
                if (!p->fds[fd].open) { p->poll_blocking = false; return -9; }
                pf[n].fd = fd; pf[n].revents = 0;
                pf[n].events = (int16_t)(((in[0][w] & bit) ? L_EPOLLIN : 0) | ((in[1][w] & bit) ? L_EPOLLOUT : 0));
                n++;
            }
            int r = do_poll_wait(p, pf, (uint64_t)n, to, eax == LSYS_SELECT ? 23 : 270, true);
            if (r < 0 || p->poll_blocking) return r;   // failed, or parked: it runs again
            int total = 0;
            for (int i = 0; i < n; i++) {
                const uint64_t bit = 1ull << (pf[i].fd & 63); const int w = pf[i].fd >> 6;
                const uint32_t re = (uint16_t)pf[i].revents;
                if ((in[0][w] & bit) && (re & (L_EPOLLIN | L_EPOLLHUP | L_EPOLLERR))) { out[0][w] |= bit; total++; }
                if ((in[1][w] & bit) && (re & (L_EPOLLOUT | L_EPOLLERR))) { out[1][w] |= bit; total++; }
            }
            for (int k = 0; k < 3; k++)
                if (setp[k] && bytes && UAccess::CopyToUser(setp[k], out[k], bytes) != 0) return -14;
            return total;
        }

        // epoll_create1: allocate a real epoll instance with its own watch
        // table so epoll_ctl/epoll_wait can track interest and compute
        // readiness. backend_fd = epoll table slot.
        case LSYS_EPOLL_CREATE1: {
            LinuxProcess* p = Current();
            if (!p) return -1;
            int slot = epoll_alloc();
            if (slot < 0) return -24;
            int fd = AllocFd(p);
            if (fd < 0) { SpinLockGuard eg(g_epoll[slot].lk); g_epoll[slot].used = false; return -24; }
            fd_clear(&p->fds[fd]);
            p->fds[fd].type = LFD_EPOLL;
            p->fds[fd].backend_fd = slot;
            p->fds[fd].open = true;
            return fd;
        }
        // eventfd2: a 64-bit counter. ebx is the initial value, ecx the flags (EFD_SEMAPHORE=1).
        // write() adds, read() drains (or -1 in semaphore mode); readable when counter > 0.
        case LSYS_EVENTFD2: {
            LinuxProcess* p = Current();
            if (!p) return -1;
            int slot = eventfd_alloc();
            if (slot < 0) return -24;
            int fd = AllocFd(p);
            if (fd < 0) { g_eventfd[slot].used = false; return -24; }
            const uint32_t EFD_SEMAPHORE = 1;
            g_eventfd[slot].counter = (uint64_t)ebx;
            g_eventfd[slot].semaphore = (ecx & EFD_SEMAPHORE) != 0;
            fd_clear(&p->fds[fd]);
            p->fds[fd].type = LFD_EVENTFD;
            p->fds[fd].backend_fd = slot;
            p->fds[fd].flags = ecx;
            p->fds[fd].open = true;
            // debug probe gated off: trace which thread owns each eventfd, to map the launch
            // wakeup fd (written via ScheduleWork) to the pump thread that should poll it and find
            // why that thread never enters its epoll.
            if (false && p->pid >= 100 && p->pid < 140) {   // [evc]/[evcbt] gated off
                SerialLogger::Log("[evc] pid="); SerialLogger::LogDec(p->pid);
                SerialLogger::Log(" fd="); SerialLogger::LogDec(fd);
                SerialLogger::Log("\r\n");
                // [evcbt] dump the creator's user caller chain (0x1800-region = libxul
                // + deps) so we can symbolize WHICH pump owns this eventfd -> which
                // thread must run it.
                if (p->task) {
                    uint64_t sp = p->task->user_frame.rsp;
                    for (int i = 0; i < 48; i++) {
                        uint64_t v = 0;
                        if (read_user_u64(p->task, sp + (uint64_t)i*8, &v) &&
                            (v >> 32) == 0x1800ULL &&
                            (uint32_t)v > 0x100000u && (uint32_t)v < 0x19000000u) {
                            SerialLogger::Log("[evcbt] fd="); SerialLogger::LogDec(fd);
                            SerialLogger::Log(" +"); SerialLogger::LogDec(i*8);
                            SerialLogger::Log("=0x"); SerialLogger::LogHex((uint32_t)v);
                            SerialLogger::Log("\r\n");
                        }
                    }
                }
            }
            return fd;
        }
        // timerfd_create: ebx = clockid (ignored - single monotonic base),
        // ecx = flags. armed later by timerfd_settime; readable once expired.
        // backend_fd = timerfd table slot.
        case LSYS_TIMERFD_CREATE: {
            LinuxProcess* p = Current();
            if (!p) return -1;
            int slot = timerfd_alloc();
            if (slot < 0) return -24;
            int fd = AllocFd(p);
            if (fd < 0) { g_timerfd[slot].used = false; return -24; }
            fd_clear(&p->fds[fd]);
            p->fds[fd].type = LFD_TIMERFD;
            p->fds[fd].backend_fd = slot;
            p->fds[fd].flags = ecx;
            p->fds[fd].seals = (ebx == 0 || ebx == 8) ? 1u : 0u;   // CLOCK_REALTIME(_ALARM): absolute times are wall clock
            p->fds[fd].open = true;
            return fd;
        }
        // signalfd4 stores the watch mask in lfd->offset. read drains matching pending
        // signals as siginfo records and poll reports EPOLLIN; fd -1 creates a new one.
        case LSYS_SIGNALFD4: {
            LinuxProcess* p = Current();
            if (!p) return -1;
            int reqfd = (int)ebx;
            uint64_t mask = 0;
            const uint64_t* umask = (const uint64_t*)(uintptr_t)ecx;
            if (umask) {
                if (UAccess::CopyFromUser(&mask, ecx, sizeof(mask)) != 0) return -14;
                mask = sigset_from_user(mask);   // user bit -> kernel bit
            }
            if (reqfd >= 0) {
                // re-arm an existing signalfd.
                if (reqfd >= LINUX_MAX_FDS || !p->fds[reqfd].open ||
                    p->fds[reqfd].type != LFD_SIGNALFD) return -22;
                p->fds[reqfd].offset = mask;
                lsx::ofile_set_offset(p->fds[reqfd].ofile, mask);
                return reqfd;
            }
            int fd = AllocFd(p);
            if (fd < 0) return -24;
            fd_clear(&p->fds[fd]);
            p->fds[fd].type = LFD_SIGNALFD;
            p->fds[fd].offset = mask;   // signals this fd drains
            p->fds[fd].flags = (uint32_t)(esi & 0x800u);   // SFD_NONBLOCK
            p->fds[fd].open = true;
            return fd;
        }
        // inotify_init1 (and inotify_init, x86_64 253, which takes no flags). a
        // blocking read sleeps until a watch reports something.
        case LSYS_INOTIFY_INIT1: {
            LinuxProcess* p = Current();
            if (!p) return -1;
            uint32_t iflags = (current_syscall_frame && current_syscall_frame->rax == 253) ? 0 : (uint32_t)ebx;
            if (iflags & ~0x80800u) return -22;   // IN_NONBLOCK | IN_CLOEXEC
            int slot = lsx::ino_alloc();
            if (slot < 0) return slot;
            int fd = AllocFd(p);
            if (fd < 0) { lsx::ino_free(slot); return -24; }
            fd_clear(&p->fds[fd]);
            p->fds[fd].type = LFD_INOTIFY;
            p->fds[fd].backend_fd = slot;
            p->fds[fd].flags = iflags;
            p->fds[fd].open = true;
            lsx::ino_publish(slot);
            return fd;
        }
        // memfd_create: a real, sizeable shared-memory object (wl_shm pools,
        // posix shm). backed by contiguous physical pages once ftruncate sets
        // the size; mmap(MAP_SHARED) then maps those pages in.
        case LSYS_MEMFD_CREATE: {
            LinuxProcess* p = Current();
            if (!p) return -1;
            int slot = shm_alloc_slot();
            if (slot < 0) return -24;
            int fd = AllocFd(p);
            if (fd < 0) { SpinLockGuard _sg(g_shm_lock); g_linux_shm[slot].used = false; return -24; }
            if (g_fftrace) {   // diagnostics only: nothing runs with the trace off
                if (!__atomic_load_n(&g_linux_shm_meta, __ATOMIC_ACQUIRE))
                {
                    // memfd_create runs without kls: two first callers may race, one table wins
                    LinuxShmMeta* nm = (LinuxShmMeta*)KernelHeap::Alloc(sizeof(LinuxShmMeta) * LINUX_SHM_SLOTS);
                    if (nm) {
                        memset(nm, 0, sizeof(LinuxShmMeta) * LINUX_SHM_SLOTS);
                        LinuxShmMeta* exp = nullptr;
                        if (!__atomic_compare_exchange_n(&g_linux_shm_meta, &exp, nm, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                            KernelHeap::Free(nm);
                    }
                }
                if (g_linux_shm_meta) {
                    LinuxShmMeta& mt = g_linux_shm_meta[slot];
                    mt.pid = p->pid;
                    int ci = 0;
                    for (; ci < 15 && p->name[ci]; ci++) mt.comm[ci] = p->name[ci];
                    mt.comm[ci] = 0;
                    mt.name[0] = 0;
                    if (ebx) UAccess::StrNCopyFromUser(mt.name, ebx, sizeof(mt.name));
                }
            }
            fd_clear(&p->fds[fd]);
            p->fds[fd].type = LFD_MEMFD;
            p->fds[fd].backend_fd = slot;
            // MFD_CLOEXEC before the publish: a sibling's fork or exec sweep may see the fd
            // the moment it is open (the dispatcher's fd_mark_cloexec later is a no-op).
            if (ecx & LMFD_CLOEXEC) p->fds[fd].flags |= L_FD_CLOEXEC;
            __atomic_store_n(&p->fds[fd].open, true, __ATOMIC_RELEASE);   // published last: readers run without kls
            return fd;
        }
        // epoll_ctl(epfd, op, fd, event): op 1=ADD 2=DEL 3=MOD. Records the
        // {fd, interest, user-data} tuple in the epoll instance's watch table
        // so epoll_wait can scan it.
        case LSYS_EPOLL_CTL: {
            LinuxProcess* p = Current();
            int epfd = (int)ebx; int op = (int)ecx; int tfd = (int)edx;
            LinuxEpollEvent* ev = (LinuxEpollEvent*)(uintptr_t)esi;
            if (!p || epfd < 0 || epfd >= LINUX_MAX_FDS || !p->fds[epfd].open) return -9;
            if (p->fds[epfd].type != LFD_EPOLL) return -22;  // einval
            int slot = p->fds[epfd].backend_fd;
            if (slot < 0 || slot >= EPOLL_MAX || !g_epoll[slot].used) return -22;
            EpollState* es = &g_epoll[slot];
            // [epc] trace epoll registrations so we can find which thread owns the
            // epoll that watches the launch wakeup eventfd (fd 8).
            if (g_fftrace && p->pid >= 100 && p->pid < 140) {
                SerialLogger::Log("[epc] pid="); SerialLogger::LogDec(p->pid);
                SerialLogger::Log(" op="); SerialLogger::LogDec(op);
                SerialLogger::Log(" tfd="); SerialLogger::LogDec(tfd);
                SerialLogger::Log(" epfd="); SerialLogger::LogDec(epfd);
                SerialLogger::Log("\r\n");
            }
            const int EPOLL_CTL_ADD = 1, EPOLL_CTL_DEL = 2, EPOLL_CTL_MOD = 3;
            if (tfd < 0 || tfd >= LINUX_MAX_FDS) return -9;
            if (op != EPOLL_CTL_ADD && op != EPOLL_CTL_DEL && op != EPOLL_CTL_MOD) return -22;
            if (!p->fds[tfd].open) return -9;
            if (p->fds[tfd].type == LFD_EPOLL && p->fds[tfd].backend_fd == slot) return -22;   // itself
            // the user event is copied before the lock: a page fault under it would need kls.
            // SMAP: it is a user struct, so copy it through UAccess (also page-checks it).
            LinuxEpollEvent lev = {}; const bool have_ev = ev != nullptr;
            if (have_ev) {
                if (UAccess::CopyFromUser(&lev, (uint64_t)(uintptr_t)ev, sizeof(lev)) != 0) return -14;
            }
            // null, zero and full can not be waited for: EPERM, as on linux. taken in, null was
            // always "readable", user mode linux read its end and closed its console. only the
            // real devices: other things carry this type as a stand-in.
            if (op == EPOLL_CTL_ADD && tfd >= 0 && tfd < LINUX_MAX_FDS && p->fds[tfd].open && p->fds[tfd].type == LFD_DEVNULL) {
                const char* dp = fd_path(&p->fds[tfd]);
                if (dp && ls_starts(dp, "/system/dev/")) dp += 7;
                if (dp && (ls_seq(dp, "/dev/null") || ls_seq(dp, "/dev/zero") || ls_seq(dp, "/dev/full"))) return -1;
            }
            if (op == EPOLL_CTL_ADD && !have_ev) return -14;
            // a reference to the open file until the watch is in the table: a close at the same time is
            // then not the last one, and the watch goes with this reference
            struct OfPin { uint32_t id = 0; ~OfPin() { lsx::ofile_release(id); } } pin;
            EpTarget target;
            uint32_t t_ofile = 0;
            if (op == EPOLL_CTL_ADD) lsx::ofile_reserve(1);
            {
                SpinLockGuard fg(fdt_hdr(p->fds)->lock);
                if (!p->fds[tfd].open) return -9;
                if (op == EPOLL_CTL_ADD) {
                    pin.id = lsx::ofile_share(&p->fds[tfd]);
                    if (!pin.id) return -12;
                }
                target = lsx::ep_target_of(p->fds[tfd]);
                t_ofile = p->fds[tfd].ofile;
            }
            if (op == EPOLL_CTL_ADD && target.ty == LFD_EPOLL) { int left = 2000; if (ep_loops(target.backend_fd, slot, 0, &left)) return -40; }
            if (op == EPOLL_CTL_ADD) lsx::ofile_note_epoll(t_ofile, slot);
            struct EpNote { int slot = -1; ~EpNote() { if (slot >= 0) epoll_changed(slot); } } note;   // after the lock
            // may look into another epoll, so not under this one's lock
            const uint32_t t_seq = op == EPOLL_CTL_DEL ? 0 : fd_event_seq_of(target.ty, target.backend_fd);
            SpinLockGuard epg(es->lk);
            if (!es->used) return -22;
            // find an existing watch for this fd
            int found = -1;
            for (int w = 0; w < EPOLL_MAX_WATCH; w++)
                if (es->watch[w].used && es->watch[w].fd == tfd && es->watch[w].ofile == t_ofile) { found = w; break; }
            if (op == EPOLL_CTL_DEL) {
                if (found < 0) return -2;   // enoent
                es->watch[found].used = false;
                es->watch[found].gen++;
                __atomic_add_fetch(&es->seq, 1u, __ATOMIC_RELEASE);
                return 0;
            }
            if (op == EPOLL_CTL_MOD) {
                if (found < 0) return -2;
                if (!have_ev) return -14;   // efault
                es->watch[found].events = lev.events;
                es->watch[found].data   = lev.data;
                es->watch[found].t      = target;
                es->watch[found].gen++;
                es->watch[found].et_ready = 0;   // re-armed: report current readiness
                es->watch[found].disarmed = false;
                es->watch[found].et_seq = t_seq;
                note.slot = slot;
                return 0;
            }
            if (op == EPOLL_CTL_ADD) {
                if (found >= 0) return -17; // eexist
                if (!have_ev) return -14;
                for (int w = 0; w < (int)Limits::Cap(Limits::EPWATCH); w++) {
                    if (!es->watch[w].used) {
                        Limits::Used(Limits::EPWATCH, (uint32_t)w + 1);
                        es->watch[w].used   = true;
                        es->watch[w].fd     = tfd;
                        es->watch[w].ofile  = t_ofile;
                        es->watch[w].t      = target;
                        es->watch[w].events = lev.events;
                        es->watch[w].data   = lev.data;
                        es->watch[w].gen++;
                        es->watch[w].et_ready = 0;
                        es->watch[w].disarmed = false;
                        es->watch[w].et_seq   = t_seq;
                        note.slot = slot;
                        return 0;
                    }
                }
                Limits::Full(Limits::EPWATCH);
                return -28;   // enospc - watch table full
            }
            return -22;
        }
        // epoll_wait scans the watch table and fills the user array. with nothing ready
        // it spins cooperatively for a few passes instead of blocking.
        case LSYS_EPOLL_WAIT: {
            LinuxProcess* p = Current();
            int epfd = (int)ebx;
            LinuxEpollEvent* out = (LinuxEpollEvent*)(uintptr_t)ecx;
            int maxevents = (int)edx;
            int timeout = (int)esi;   // ms; -1 = infinite, 0 = nonblocking
            if (!p || epfd < 0 || epfd >= LINUX_MAX_FDS || !p->fds[epfd].open) return -9;
            if (p->fds[epfd].type != LFD_EPOLL || !out || maxevents <= 0) return -22;
            int slot = p->fds[epfd].backend_fd;
            if (slot < 0 || slot >= EPOLL_MAX || !g_epoll[slot].used) { p->poll_blocking = false; return -22; }
            EpollState* es = &g_epoll[slot];
            // with nothing ready this hands the cpu to a sibling and re-runs on wake, keeping
            // the timeout in LinuxProcess. SleepMs only switched kernel processes, so firefox starved itself.
            uint32_t sgen0;
            { SpinLockGuard epg(es->lk); sgen0 = es->sgen; }
            for (;;) {
                int n = 0;
                // one pass copies the table under the lock, computes readiness unlocked, then
                // claims edge and oneshot state under the lock. a loser drops the event.
                EpSnap sn[EPOLL_MAX_WATCH]; int ns = 0;
                {
                    SpinLockGuard epg(es->lk);
                    if (!es->used || es->sgen != sgen0) { p->poll_blocking = false; poll_unregister(p->task); return -22; }
                    for (int w = 0; w < EPOLL_MAX_WATCH; w++)
                        if (es->watch[w].used)
                            sn[ns++] = { w, es->watch[w].fd, es->watch[w].ofile, es->watch[w].t, es->watch[w].events, es->watch[w].data,
                                         es->watch[w].et_ready, es->watch[w].et_seq, es->watch[w].disarmed,
                                         es->watch[w].gen };
                }
                struct EpCand { int k; uint32_t r, sq; };
                EpCand cand[EPOLL_MAX_WATCH]; int nc = 0;
                int reportable = 0;
                for (int k = 0; k < ns && reportable < maxevents; k++) {
                    const EpSnap& s = sn[k];
                    if (s.disarmed) continue;   // epolloneshot already fired
                    uint32_t interest = s.events | L_EPOLLERR | L_EPOLLHUP;
                    uint32_t r = fd_readiness_target(p, s.t, interest);
                    // epollet: report only a fresh edge, else mio's undrained
                    // waker eventfd spun epoll_pwait ~30k/s.
                    uint32_t sq = 0;
                    uint32_t report = r;
                    if (s.events & L_EPOLLET) {
                        sq = fd_event_seq_of(s.t.ty, s.t.backend_fd);
                        bool edge = (r & ~s.et_ready) || sq != s.et_seq;
                        if (!edge) report = 0;
                    }
                    cand[nc++] = { k, r, sq };
                    if (report) reportable++;
                }
                LinuxEpollEvent loc[EPOLL_MAX_WATCH];
                {
                    SpinLockGuard epg(es->lk);
                    for (int c = 0; c < nc; c++) {
                        const EpSnap& s = sn[cand[c].k];
                        EpollWatch& W = es->watch[s.idx];
                        if (!W.used || W.fd != s.fd || W.ofile != s.ofile || W.events != s.events || W.gen != s.gen) continue;   // deleted/changed meanwhile
                        bool report = cand[c].r != 0;
                        if (s.events & L_EPOLLET) {
                            if (W.et_ready != s.et_ready || W.et_seq != s.et_seq) continue;   // another waiter took this edge
                            bool edge = (cand[c].r & ~s.et_ready) || cand[c].sq != s.et_seq;
                            W.et_ready = cand[c].r;
                            W.et_seq   = cand[c].sq;
                            if (!edge) report = false;
                        }
                        if (!report) continue;
                        if (s.events & L_EPOLLONESHOT) {
                            if (W.disarmed) continue;                                          // already fired
                            W.disarmed = true;
                        }
                        if (n < maxevents) { loc[n].events = cand[c].r; loc[n].data = s.data; n++; }
                    }
                }
                if (n > 0) {
                    // through CopyToUser: MmUserScope only sets AC when it gets the mm lock, and a
                    // group being killed (the Store ending a trial) failed that lock, so the plain
                    // stores below hit SMAP and panicked the OS
                    bool okc = UAccess::CopyToUser((uint64_t)(uintptr_t)out, loc, (uint64_t)n * sizeof(LinuxEpollEvent)) == 0;
                    __atomic_add_fetch(&es->seq, 1u, __ATOMIC_RELEASE);
                    p->poll_blocking = false; poll_unregister(p->task); return okc ? n : -14;
                }
                // [epw] probe: firefox epoll found NOTHING ready -> dump the watch set
                // with each fd's type + interest + current readiness, so we can see
                // the wedged IO/launcher thread's wakeup fd (a pipe/eventfd that
                // should read as ready after a cross-thread post). sampled.
                {
                    static uint64_t _epw = 0;
                    if (false && p->pid >= 100 && p->pid < 140 && ((++_epw & 1023) == 0)) {
                        SerialLogger::Log("[epw] pid="); SerialLogger::LogDec(p->pid);
                        for (int w = 0; w < EPOLL_MAX_WATCH; w++) {
                            if (!es->watch[w].used) continue;
                            int wfd = es->watch[w].fd;
                            int wt = (wfd >= 0 && wfd < LINUX_MAX_FDS && p->fds[wfd].open)
                                         ? (int)p->fds[wfd].type : -1;
                            SerialLogger::Log(" f="); SerialLogger::LogDec(wfd);
                            SerialLogger::Log("t"); SerialLogger::LogDec(wt);
                            SerialLogger::Log("i"); SerialLogger::LogHex(es->watch[w].events);
                            SerialLogger::Log("r"); SerialLogger::LogHex(fd_readiness(p, wfd, 0xFFFFFFFFu));
                        }
                        SerialLogger::Log("\r\n");
                    }
                }
                if (timeout == 0) { p->poll_blocking = false; poll_unregister(p->task); return 0; }   // non-blocking
                uint64_t now = Time::GetTicks();
                if (!p->poll_blocking) {                                    // first block: arm deadline
                    p->poll_blocking    = true;
                    p->poll_deadline_ms = (timeout < 0) ? 0xFFFFFFFFFFFFFFFFULL
                                                        : now + (uint64_t)timeout;
                }
                if (now >= p->poll_deadline_ms) { p->poll_blocking = false; poll_unregister(p->task); return 0; }  // timed out
                // the epoll watch set still has to be registered here, so a producer can wake this
                // waiter (the IPC I/O thread) when a watched fd becomes readable.
                {
                    // the watch's real events: an EPOLLOUT inet watch has no
                    // producer wake and must keep the short backstop.
                    // by the open files, as the readiness above: the fd numbers may be closed or taken again
                    poll_register_epoll(p->task, slot);
                }
                // same re-check as do_poll_wait: a pipe/socket producer runs without kls, so an
                // event between the scan above and this registration must not wait for the
                // backstop. edge-triggered watches count only a fresh edge, as in the scan.
                {
                    bool again = false;
                    EpSnap rs[EPOLL_MAX_WATCH]; int nrs = 0;
                    {
                        SpinLockGuard epg(es->lk);
                        for (int w = 0; w < EPOLL_MAX_WATCH; w++)
                            if (es->watch[w].used && !es->watch[w].disarmed)
                                rs[nrs++] = { w, es->watch[w].fd, es->watch[w].ofile, es->watch[w].t, es->watch[w].events, 0,
                                              es->watch[w].et_ready, es->watch[w].et_seq, false, es->watch[w].gen };
                    }
                    for (int k = 0; k < nrs && !again; k++) {
                        uint32_t rr = fd_readiness_target(p, rs[k].t, rs[k].events | L_EPOLLERR | L_EPOLLHUP);
                        if (!rr) continue;
                        if (rs[k].events & L_EPOLLET)
                            again = (rr & ~rs[k].et_ready) || fd_event_seq_of(rs[k].t.ty, rs[k].t.backend_fd) != rs[k].et_seq;
                        else again = true;
                    }
                    if (again) { poll_unregister(p->task); continue; }
                }
                // hand the cpu to a sibling user thread; re-issue epoll_wait (232) on
                // wake (epoll_pwait shares the first four args, so 232 restarts both).
                if (g_poll_sig_pre && poll_signal_deliverable(p)) {
                    p->poll_blocking = false;
                    poll_unregister(p->task);
                    return -4;   // -EINTR before parking
                }
                if (poll_try_deschedule(p, 232)) return 0;   // switched; return ignored
                // same signal exit as do_poll_wait: a deliverable signal must not
                // wait out the epoll timeout (End Task on a single-threaded app).
                if (poll_signal_deliverable(p)) {
                    p->poll_blocking = false;
                    poll_unregister(p->task);
                    return -4;   // -EINTR
                }
                poll_unregister(p->task);   // bsp in-place: not parked, drop the reg
                // no sibling: cooperative in-place wait -- bsp pumps ui + yields to
                // kernel procs; an ap releases the kls lock and breathes.
                if (SMP::CpuIndex() == 0) {
                    LinuxNetBridge::PumpTick();   // nic drain for inet fds in the set
                    pump_ui_throttled();
                }
                // breathe with the kls released (see do_poll_wait).
                kls_relax_sleep_ms(1);
            }
        }
        // timerfd_settime(fd, flags, new_value, old_value): arm/disarm. The
        // itimerspec is two timespecs { it_interval, it_value }, each
        // { time_t tv_sec; long tv_nsec } = 16 bytes on x86_64, so new_value is
        // 32 bytes. flags bit0 = TFD_TIMER_ABSTIME. it_value == 0 disarms.
        //
        case LSYS_TIMERFD_SETTIME: {
            LinuxProcess* p = Current();
            int fd = (int)ebx; int flags = (int)ecx;
            const uint64_t* nv = (const uint64_t*)(uintptr_t)edx;  // itimerspec
            uint64_t* ov = (uint64_t*)(uintptr_t)esi;
            if (!p || fd < 0 || fd >= LINUX_MAX_FDS || !p->fds[fd].open) return -9;
            if (p->fds[fd].type != LFD_TIMERFD) return -22;
            int slot = p->fds[fd].backend_fd;
            if (slot < 0 || slot >= TIMERFD_MAX || !g_timerfd[slot].used) return -22;
            TimerfdState* t = &g_timerfd[slot];
            // report the old setting if the caller asked (best-effort)
            if (ov) {
                uint64_t now = (uint64_t)Timer::GetRealMs();
                uint64_t remain = (t->armed && t->expiry_ms > now) ? (t->expiry_ms - now) : 0;
                uint64_t oks[4];
                oks[0] = t->interval_ms / 1000;            // it_interval.tv_sec
                oks[1] = (t->interval_ms % 1000) * 1000000ULL;
                oks[2] = remain / 1000;                    // it_value.tv_sec
                oks[3] = (remain % 1000) * 1000000ULL;
                if (UAccess::CopyToUser((uint64_t)(uintptr_t)ov, oks, sizeof(oks)) != 0) return -14;   // SMAP
            }
            if (!nv) return -14;
            uint64_t nks[4];
            if (UAccess::CopyFromUser(nks, (uint64_t)(uintptr_t)nv, sizeof(nks)) != 0) return -14;   // SMAP
            uint64_t interval_ms = nks[0] * 1000ULL + nks[1] / 1000000ULL;  // it_interval
            uint64_t value_ms    = nks[2] * 1000ULL + nks[3] / 1000000ULL;  // it_value
            const int TFD_TIMER_ABSTIME = 1;
            uint64_t now = (uint64_t)Timer::GetRealMs();
            t->interval_ms = interval_ms;
            t->expirations = 0;
            if (nks[2] == 0 && nks[3] == 0) {
                t->armed = false;          // it_value == 0 disarms
            } else {
                t->armed = true;
                if ((flags & TFD_TIMER_ABSTIME) && p->fds[fd].seals == 1u) {
                    // wall clock to our own: without it the timer was due 56 years from now
                    uint64_t real = TimeManager::RealtimeBaseSeconds() * 1000ull + Timer::GetRealMs64();
                    value_ms = now + (value_ms > real ? value_ms - real : 0);
                }
                t->expiry_ms = (flags & TFD_TIMER_ABSTIME) ? value_ms : (now + value_ms);
            }
            // a waiter parked on the old setting must re-scan for the new deadline.
            if (t->armed && g_timerfd_pollwake) poll_wake_timerfd(slot);
            return 0;
        }
        // timerfd_gettime(fd, curr_value): report remaining time + interval.
        //
        case LSYS_TIMERFD_GETTIME: {
            LinuxProcess* p = Current();
            int fd = (int)ebx;
            uint64_t* cv = (uint64_t*)(uintptr_t)ecx;
            if (!p || fd < 0 || fd >= LINUX_MAX_FDS || !p->fds[fd].open) return -9;
            if (p->fds[fd].type != LFD_TIMERFD || !cv) return -22;
            int slot = p->fds[fd].backend_fd;
            if (slot < 0 || slot >= TIMERFD_MAX || !g_timerfd[slot].used) return -22;
            TimerfdState* t = &g_timerfd[slot];
            uint64_t now = (uint64_t)Timer::GetRealMs();
            uint64_t remain = (t->armed && t->expiry_ms > now) ? (t->expiry_ms - now) : 0;
            uint64_t cks[4];
            cks[0] = t->interval_ms / 1000;
            cks[1] = (t->interval_ms % 1000) * 1000000ULL;
            cks[2] = remain / 1000;
            cks[3] = (remain % 1000) * 1000000ULL;
            if (UAccess::CopyToUser((uint64_t)(uintptr_t)cv, cks, sizeof(cks)) != 0) return -14;   // SMAP
            return 0;
        }
        case LSYS_INOTIFY_ADD_WATCH:
        case LSYS_INOTIFY_RM_WATCH: {
            LinuxProcess* p = Current();
            int fd = (int)ebx;
            if (!p || fd < 0 || fd >= LINUX_MAX_FDS || !p->fds[fd].open) return -9;
            if (p->fds[fd].type != LFD_INOTIFY) return -22;
            if (eax == LSYS_INOTIFY_RM_WATCH) return lsx::ino_remove(p->fds[fd].backend_fd, (int)ecx);
            PathBuf raw(4097), res;
            if (!raw.ok() || !res.ok()) return -12;
            int64_t n = UAccess::StrNCopyFromUser(raw, (uint64_t)ecx, raw.cap);
            if (n < 0) return -14;
            if (n >= KVFS_MAX_PATH) return -36;
            if (!raw[0]) return -2;
            int rr = ResolvePath(raw, res, KVFS_MAX_PATH, p);
            if (rr < 0) return rr;
            return lsx::ino_add_path(p->fds[fd].backend_fd, res, (uint32_t)edx);
        }

        // sendfile/splice/tee - fall back to bounded read/write loop.
        case LSYS_SENDFILE: {
            int out_fd = (int)ebx; int in_fd = (int)ecx;
            uintptr_t off = (uintptr_t)edx; uint64_t cnt = esi;  // off is a 64-bit user ptr
            {
                // a tty is not a seekable or mmap-able source: linux answers sendfile from it with
                // EINVAL and the caller falls back to read(). returning 0 here would read as EOF and
                // end `busybox cat` on the terminal at once.
                LinuxProcess* sp = Current();
                if (sp && in_fd >= 0 && in_fd < LINUX_MAX_FDS && sp->fds[in_fd].open &&
                    (sp->fds[in_fd].type == LFD_CONSOLE || lfd_no_zcopy(&sp->fds[in_fd]))) return -22;
            }
            // there is no kernel-side copy path, so sendfile hit the user-pointer gate and
            // looked like EOF. return EINVAL when it cannot zero-copy, as linux does.
            if (g_zcopy_einval) return cnt ? -22 : 0;
            if (off) {
                uint32_t* off_p = (uint32_t*)off;
                sys_lseek(in_fd, (int32_t)*off_p, 0);
            }
            char buf[512];
            uint64_t total = 0;
            while (total < cnt) {
                if (SMP::CpuIndex() == 0) pump_ui_throttled();   // bsp-only
                uint64_t chunk = cnt - total > 512 ? 512 : cnt - total;
                // buf is a kernel stack address (64-bit under mcmodel=large)
                int r = sys_read(in_fd, (uintptr_t)buf, chunk);
                if (r <= 0) break;
                int w = sys_write(out_fd, (uintptr_t)buf, (uint64_t)r);
                if (w <= 0) break;
                total += (uint32_t)w;
            }
            return (int32_t)total;
        }
        // splice / tee: EINVAL is what linux says for a pair it cannot splice, and every
        // caller then uses read and write. 0 meant end of file: the copy was empty.
        case LSYS_SPLICE:
        case LSYS_TEE:
            return -22;

        case LSYS_FALLOCATE: {
            // this grows a memfd for posix_fallocate-sized shm pools; wayland sizes its wl_shm
            // pool that way, so a no-op would leave mmap failing and GDK aborting.
            LinuxProcess* p = Current();
            LinuxShmObj* s = shm_for_fd(p, (int)ebx);
            if (s) {
                uint64_t end = (uint64_t)edx + (uint64_t)esi;   // offset + len
                return shm_set_size_fd(s, end, p, (int)ebx, true);    // 0, -ENOSPC or -EBADF
            }
            // a file: grow it to offset + len like linux; the modes that punch or keep
            // the size are not there and say so.
            int ffd = (int)ebx;
            if (!p || ffd < 0 || ffd >= LINUX_MAX_FDS || !p->fds[ffd].open) return -9;
            if (ecx) return -95;
            if ((int64_t)edx < 0 || (int64_t)esi <= 0) return -22;
            int64_t have = p->fds[ffd].type == LFD_KVFS ? (int64_t)KVFS::GetFileSize(fd_path(&p->fds[ffd])) : -1;
            if (have < 0) return -95;
            uint64_t end = (uint64_t)edx + (uint64_t)esi;
            return end > (uint64_t)have ? Dispatch(LSYS_FTRUNCATE, ebx, end, 0, 0, 0) : 0;
        }
        case LSYS_RENAMEAT2: {
            // the flags (arg 5): NOREPLACE is honoured, while EXCHANGE and WHITEOUT are refused.
            if (edi & ~1ull) return -22;
            if ((edi & 1) && Dispatch(LSYS_FACCESSAT, (uint64_t)(int64_t)-100, esi, 0, 0, 0) == 0) return -17;
            // rename, renameat and renameat2 all normalise here. firefox writes durable files
            // as tmp plus rename-over-final, so this does a real kvfs move.
            return sys_rename(ecx, esi);   // the body is in ls_fs.cpp.
        }

        case LSYS_PIDFD_OPEN:
        case LSYS_PIDFD_SEND_SIGNAL:
            return 0;

        case LSYS_EXECVEAT:
            return sys_execveat((int)ebx, ecx, edx, esi, (uint32_t)edi);

        // getrandom uses the kernel generator, not the clock counter. bytes go through a
        // kernel bounce and CopyToUser because an elided call holds no kls.
        case LSYS_GETRANDOM: {
            uint8_t buf[256];
            uint32_t len = (uint32_t)ecx, done = 0;
            if (len > 0x1FFFFFFu) len = 0x1FFFFFFu;
            while (done < len) {
                uint32_t n = len - done < sizeof(buf) ? len - done : (uint32_t)sizeof(buf);
                LinuxSyscall::GetRandomBytes(buf, n);
                if (UAccess::CopyToUser((uint64_t)ebx + done, buf, n) != 0) return done ? (int32_t)done : -14;   // -EFAULT
                done += n;
            }
            return (int32_t)len;
        }

        // there are no namespaces, so unshare only bumps the ns_* counters for
        // /proc/self/ns/*. returning 0 made sandboxes think they were isolated.
        case LSYS_UNSHARE:
            return (ebx & ~(uint64_t)(0x200u | 0x400u | 0x40000u)) ? -1 : 0;   // CLONE_FS | FILES | SYSVSEM
        case LSYS_SETNS:        return -22;
        case LSYS_PIVOT_ROOT:   return -1;
        case LSYS_CHROOT: {
            // only the root that is already there is resolved. the cwd is never changed here,
            // so "rm -rf /" inside a chroot cannot reach the real /.
            PathBuf want(4097), rp;
            if (!want.ok() || !rp.ok()) return -12;
            int64_t wl = UAccess::StrNCopyFromUser(want, ebx, want.cap);
            if (wl < 0) return -14;
            if (wl >= KVFS_MAX_PATH) return -36;
            int rr = ResolvePath(want, rp, KVFS_MAX_PATH, Current());
            if (rr < 0) return rr;
            return (rp[0] == '/' && rp[1] == 0) ? 0 : -1;
        }
        case LSYS_SETHOSTNAME: {
            if (!AdminGate::AuthorizePathWrite("/etc/hostname", "set hostname")) return -1;
            const char* p = (const char*)(uintptr_t)ebx;
            uint32_t n = ecx;
            char hn[64]; if (n >= sizeof(hn)) n = sizeof(hn) - 1;
            if (!p || !UAccess::AccessOk((uint64_t)(uintptr_t)p, n)) return -14;   // -EFAULT
            if (UAccess::CopyFromUser(hn, ebx, n) != 0) return -14;   // SMAP
            hn[n] = 0;
            KVFS::WriteString("/etc/hostname", hn);
            KVFS::WriteString("/proc/sys/kernel/hostname", hn);
            return 0;
        }
        case LSYS_SETDOMAINNAME: return -1;   // there is no nis domain to set

        case LSYS_INIT_MODULE:
        case LSYS_FINIT_MODULE:
        case LSYS_DELETE_MODULE:
        case LSYS_KEXEC_LOAD:
            return 0;

        // bpf(): accept BPF_MAP_CREATE / MAP_LOOKUP / MAP_UPDATE / MAP_DELETE
        // and PROG_LOAD as a no-op returning a fresh fd.
        // bpf and perf events do not exist here. a made-up descriptor only moved
        // the failure somewhere harder to see
        case LSYS_BPF:
        case LSYS_PERF_EVENT_OPEN:
            return -38;

        // Misc that programs poke
        // (LSYS_USERFAULTFD moved to the Tier-6 build-out block: it now returns a
        //  real fd instead of 0, which aliased stdin. name_to_handle_at /
        //  open_by_handle_at keep their accept-0 here and are now reachable from
        //  the x64 path via kNrMap.)
        case LSYS_KEYCTL:
        case LSYS_FANOTIFY_INIT:
        case LSYS_FANOTIFY_MARK:
            return -38;
        case LSYS_KCMP:
        case LSYS_NAME_TO_HANDLE_AT:
        case LSYS_OPEN_BY_HANDLE_AT:
            return 0;

        // Firefox-required modern syscalls

        // statx(dirfd, pathname, flags, mask, statxbuf): ls_fs.cpp sys_statx resolves kvfs or
        // ext4 like the stat64 family and fills the linux statx layout, with the user block
        // gated.
        case LSYS_STATX:
            return sys_statx((int)ebx, (uintptr_t)ecx, edx, (uintptr_t)edi);

        // copy_file_range(fd_in, off_in, fd_out, off_out, len, flags)
        case LSYS_COPY_FILE_RANGE: {
            int    fd_in   = (int)ebx;
            uint64_t* offi = (uint64_t*)(uintptr_t)ecx;
            int    fd_out  = (int)edx;
            uint64_t* offo = (uint64_t*)(uintptr_t)esi;
            uint32_t len   = edi;
            LinuxProcess* lp = Current();
            if (!lp) return -9;
            if (fd_in < 0 || fd_in >= LINUX_MAX_FDS) return -9;
            if (fd_out < 0 || fd_out >= LINUX_MAX_FDS) return -9;
            if ((lp->fds[fd_in].open && lfd_no_zcopy(&lp->fds[fd_in])) || (lp->fds[fd_out].open && lfd_no_zcopy(&lp->fds[fd_out]))) return -22;
            if (g_zcopy_einval) return len ? -22 : 0;   // same as sendfile above
            uint8_t buf[2048];
            uint32_t copied = 0;
            while (copied < len) {
                if (SMP::CpuIndex() == 0) pump_ui_throttled();   // bsp-only
                uint32_t chunk = len - copied;
                if (chunk > sizeof(buf)) chunk = sizeof(buf);
                // buf is a kernel stack address (64-bit under mcmodel=large)
                int r = sys_read(fd_in, (uintptr_t)buf, chunk);
                if (r <= 0) break;
                int w = sys_write(fd_out, (uintptr_t)buf, (uint64_t)r);
                if (w <= 0) break;
                copied += (uint32_t)w;
                if (offi) *offi += w;
                if (offo) *offo += w;
                if (w < r) break;
            }
            return (int32_t)copied;
        }

        // close_range(first, last, flags) - close every fd in [first,last].
        case LSYS_CLOSE_RANGE: {
            uint32_t first = ebx, last = ecx;
            LinuxProcess* lp = Current();
            if (!lp) return -9;
            if (first > last) return -22;
            if (last >= LINUX_MAX_FDS) last = LINUX_MAX_FDS - 1;
            // CLOSE_RANGE_CLOEXEC (4): mark, do not close (bun and libuv children rely on it to
            // drop everything but their stdio at exec). UNSHARE (2) needs nothing: fork copies
            // the table.
            const bool mark_only = (edx & 4u) != 0;
            for (uint32_t i = first; i <= last; i++) {
                if (!lp->fds[i].open) continue;
                if (mark_only) lp->fds[i].flags |= L_FD_CLOEXEC;
                else sys_close((int)i);
            }
            return 0;
        }

        // clone3(args, size) - Firefox uses to spawn content processes.
        // We implement enough to behave like fork() for the common case
        // (CLONE_VM not requested).  Returns child pid in parent, 0 in
        // child like classic fork.
        case LSYS_CLONE3: {
            // libc falls back to clone, which is real. a plain fork here gave a thread
            // request a new process and lost the stack, tls and flags.
            return -38;
        }

        // pidfd_getfd(pidfd, target_fd, flags) duplicates target_fd from the pidfd's process
        // into ours. this build is not safe across processes, so it acts as dup() on the local fd.
        case LSYS_PIDFD_GETFD:   // the target's fd, not the caller's
            return plim::pidfd_getfd(Current(), (int)ebx, (int)ecx, (uint32_t)edx);

        // landlock_create_ruleset / add_rule / restrict_self - sandbox
        // primitives.  We accept the call shape and return real fds so
        // libsandbox is satisfied; rules are recorded but not enforced.
        // landlock, io_uring and seccomp do not exist here. a sandbox that was told "ok"
        // ran unprotected and a ring that never completed anything hung its user.
        case LSYS_LANDLOCK_CREATE:
        case LSYS_LANDLOCK_ADD:
        case LSYS_LANDLOCK_RESTRICT:
        case LSYS_IO_URING_SETUP:
        case LSYS_IO_URING_ENTER:
        case LSYS_IO_URING_REGISTER:
            return -38;
        case LSYS_SECCOMP:   // real filters, behind kurono.seccomp=1
            return lsx::seccomp_call(Current(), (uint32_t)ebx, (uint32_t)ecx, edx);

        // process_vm_readv / writev: not implemented. this copied through whatever
        // addresses the caller gave, kernel ones included, and always inside the caller's
        // own address space. debuggers fall back to /proc/pid/mem or ptrace.
        case LSYS_PROCESS_VM_READV:
        case LSYS_PROCESS_VM_WRITEV:
            return -38;

        // membarrier forces every other cpu through a serializing ipi for EXPEDITED or
        // GLOBAL. QUERY reports the supported commands, and the rest are no-ops.
        case LSYS_MEMBARRIER: {
            int cmd = (int)ebx;
            if (cmd == 0) return 1 | 2 | 4 | 8 | 16;   // QUERY: GLOBAL|GLOBAL_EXPEDITED|reg|PRIVATE_EXPEDITED|reg
            if (cmd == 4 || cmd == 16) return 0;        // REGISTER_* : nothing to track
            if (SMP::CpuCount() > 1) SMP::BroadcastTlbFlush();
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            return 0;
        }
        case LSYS_RSEQ:
            return 0;  // restartable sequences unsupported; benign no-op (see kStubOk note)

        // flock is a real whole-file advisory lock over g_file_locks, the same backend as
        // fcntl locks. LOCK_NB returns -EAGAIN, and the lock belongs to the thread-group leader.
        case LSYS_FLOCK: {
            int fd = (int)ebx; int op = (int)ecx;
            LinuxProcess* p = Current();
            if (!p || fd < 0 || fd >= LINUX_MAX_FDS || !p->fds[fd].open) return -9;
            LinuxFd* lfd = &p->fds[fd];
            bool nb = (op & 4) != 0;
            int base = op & ~4;
            // the lock belongs to the open file description: two open()s conflict,
            // dup and fork share it, and it goes with the last copy (ls_proclim.cpp)
            if (base == 8) { plim::flock_unlock(lfd); return 0; }   // LOCK_UN
            if (base != 1 && base != 2) return -22;               // -EINVAL
            const bool want_ex = base == 2;
            uint32_t lc = SMP::CpuIndex(); if (lc >= SMP_MAX_CPUS) lc = 0;
            bool lpark = g_lock_park && lc != 0 && g_x64_entry[lc];
            const uint64_t unparked_end = (uint64_t)Time::GetTicks() + 10000;
            for (;;) {
                const int fr = plim::flock_try(lfd, want_ex);
                if (fr != -11) return fr;
                if (nb) return -11;   // -EAGAIN
                // waits as long as it takes, like linux; a signal ends it
                if (lpark) {
                    if (conn_signal_acts(p)) return -4;   // -EINTR
                    if (poll_try_deschedule(p, 73)) {
                        Scheduler::WakeLatNoteWaitPark(1);
                        return 0;
                    }
                } else if (conn_signal_acts(p)) return -4;
                // a waiter that cannot park holds its cpu, so that one stays bounded
                else if ((uint64_t)Time::GetTicks() > unparked_end) return -35;
                if (SMP::CpuIndex() == 0) pump_ui_throttled();
                kls_relax_sleep_ms(1);
            }
        }

        // AF_UNIX socket family

        case LSYS_SOCKET: {
            int domain = (int)ebx;
            int type   = (int)ecx;
            (void)edx;
            // af_inet: real tcp/udp over the kurono stack via LinuxNetBridge.
            // af_inet6 is the same bridge with handles for the addresses
            // SOCK_NONBLOCK (0x800) maps onto the fd's O_NONBLOCK.
            if (domain == 2 /* AF_INET */ || domain == 10 /* AF_INET6 */) {
                int t = type & 0xFF;
                if (t != 1 && t != 2) return -94;        // -ESOCKTNOSUPPORT
                int bfd = LinuxNetBridge::Socket(domain, t, (int)edx,
                                                 Current() ? Current()->pid : 0);
                if (bfd < 0) return bfd;                 // -EMFILE etc
                LinuxProcess* lp = Current();
                if (!lp && Scheduler::TermCheck()) { LinuxNetBridge::Close(bfd); return -3; }   // -ESRCH
                int fd = AllocFd(lp);
                if (fd < 0) { LinuxNetBridge::Close(bfd); return -24; }
                fd_clear(&lp->fds[fd]);
                lp->fds[fd].type = LFD_INET;
                lp->fds[fd].backend_fd = bfd;
                lp->fds[fd].open = true;
                if (type & 0x800 /* SOCK_NONBLOCK */) lp->fds[fd].flags |= L_O_NONBLOCK;
                // [inet] socket-creation trace, gated off. flip to true to
                // watch the af_inet bridge hand out fds.
                if (false) {
                    SerialLogger::Log("[inet] socket t="); SerialLogger::LogDec(t);
                    SerialLogger::Log(" fd="); SerialLogger::LogDec(fd);
                    SerialLogger::Log(" bfd="); SerialLogger::LogDec(bfd);
                    SerialLogger::Log("\r\n");
                }
                return fd;
            }
            if (domain == 16 /* AF_NETLINK */) {
                int t = type & 0xFF;
                if (t != 2 && t != 3) return -94;        // dgram/raw only
                LinuxProcess* lp = Current();
                if (!lp) return -3;
                int slot = lsnet::Alloc();
                if (slot < 0) return -24;
                int fd = AllocFd(lp);
                if (fd < 0) { lsnet::Release(slot); return -24; }
                memset(&lp->fds[fd], 0, sizeof(LinuxFd));
                lp->fds[fd].type = LFD_NETLINK;
                lp->fds[fd].backend_fd = slot;
                lp->fds[fd].open = true;
                if (type & 0x800 /* SOCK_NONBLOCK */) lp->fds[fd].flags |= L_O_NONBLOCK;
                return fd;
            }
            if (domain != 1 /* AF_UNIX */) {               // EAFNOSUPPORT
                SerialLogger::Log("[inet] socket REFUSED domain="); SerialLogger::LogDec(domain);
                SerialLogger::Log(" type="); SerialLogger::LogHex((uint32_t)type);
                SerialLogger::Log("\r\n");
                return -97;
            }
            UnixSocket::SockType st = UnixSocket::UNIX_SOCK_STREAM;
            int t = type & 0xFF;
            if (t == 2) st = UnixSocket::UNIX_SOCK_DGRAM;
            else if (t == 5) st = UnixSocket::UNIX_SOCK_SEQPACKET;
            int sd = UnixSocket::Create(st);
            if (sd < 0) return -24;
            LinuxProcess* lp = Current();
            if (!lp && Scheduler::TermCheck()) { UnixSocket::Close(sd); return -3; }   // -ESRCH
            int fd = AllocFd(lp);
            if (fd < 0) { UnixSocket::Close(sd); return -24; }
            fd_clear(&lp->fds[fd]);
            lp->fds[fd].type = LFD_SOCKET;
            lp->fds[fd].backend_fd = sd;
            lp->fds[fd].open = true;
            if (type & 0x800 /* SOCK_NONBLOCK */) lp->fds[fd].flags |= L_O_NONBLOCK;
            return fd;
        }
        case LSYS_BIND: {
            int fd = (int)ebx;
            // sockaddr_un layout: u16 family, char path[108]
            const uint8_t* sa = (const uint8_t*)(uintptr_t)ecx;
            LinuxProcess* lp = Current();
            if (!sa || !lp || fd < 0 || fd >= LINUX_MAX_FDS) return -9;
            NetKlsGuard ng;   // the kernel lock is skipped only while the slot is still a socket.
            if (elided_here() && !ls_net_fd(lp, fd)) ng.need();
            const bool nkel = elided_here() && !ng.taken;
            // af_inet: 0.0.0.0:0 (musl's resolver) defers the ephemeral port
            // to the first sendto.
            if (lp->fds[fd].type == LFD_INET) {
                LinuxSockaddrIn bsin;
                InetRef ir6;
                if (!fd_get_inet(lp, fd, &ir6)) return -9;
                InetGuard ig6{ir6.sd};
                if (LinuxNetBridge::IsV6(ir6.sd)) {
                    int e = inet6_in(ir6.sd, sa, edx, false, &bsin);
                    if (e) return e;
                } else {
                    if (!user_span_valid(lp->task, (uint64_t)(uintptr_t)sa, sizeof(LinuxSockaddrIn))) return -14;
                    { MmUserScope _um(lp->task ? lp->task->address_space : 0ull);
                      if (!user_get(&bsin, sa, sizeof(bsin))) return -14; }
                    if (bsin.sin_family != 2) return -22;    // -EINVAL
                }
                // pin the bridge slot for the call. close(2) of an inet fd still takes kls, but this
                // body runs without it, so the two can run at once. without the pin, close could free the
                // slot (and a new socket() could reuse it) between the type read above and the bridge call.
                InetRef ir;
                if (!fd_get_inet(lp, fd, &ir)) return -9;
                InetGuard ig{ir.sd};
                return LinuxNetBridge::Bind(ir.sd, &bsin);
            }
            if (lp->fds[fd].type == LFD_NETLINK) {
                if (edx < 12) return -22;
                uint16_t fam = 0;
                if (UAccess::CopyFromUser(&fam, (uint64_t)ecx, 2) != 0) return -14;
                return fam == 16 ? 0 : -97;
            }
            if (lp->fds[fd].type != LFD_SOCKET) return -9;
            // copy sun_path in, bounded by addrlen and zero filled: Bind reads up
            // to the next 0 after the leading one of an abstract name, which must
            // not run past the caller's sockaddr.
            char path[110] = {0};
            uint64_t alen = edx;
            if (alen > 2) {
                uint64_t n = alen - 2; if (n > 108) n = 108;
                if (UAccess::CopyFromUser(path, ecx + 2, n) != 0) return -14;   // -EFAULT
            }
            SockPin sp; if (!sp.get(lp, fd)) return -9;
            return UnixSocket::Bind(sp.sd, path);
        }
        case LSYS_LISTEN: {
            int fd = (int)ebx;
            LinuxProcess* lp = Current();
            if (Scheduler::TermCheck() && !lp) return -3;   // -ESRCH
            if (fd < 0 || fd >= LINUX_MAX_FDS ||
                (lp->fds[fd].type != LFD_SOCKET && lp->fds[fd].type != LFD_INET)) return -9;
            NetKlsGuard ng;
            if (elided_here() && !ls_net_fd(lp, fd)) ng.need();
            if (lp->fds[fd].type == LFD_INET) {
                InetRef ir;
                if (!fd_get_inet(lp, fd, &ir)) return -9;
                InetGuard ig{ir.sd};
                return LinuxNetBridge::Listen(ir.sd, (int)ecx);
            }
            SockPin sp; if (!sp.get(lp, fd)) return -9;
            return UnixSocket::Listen(sp.sd, (int)ecx);
        }
        case LSYS_ACCEPT:
        case LSYS_ACCEPT4: {
            int fd = (int)ebx;
            LinuxProcess* lp = Current();
            if (Scheduler::TermCheck() && !lp) return -3;   // -ESRCH
            if (fd < 0 || fd >= LINUX_MAX_FDS ||
                (lp->fds[fd].type != LFD_SOCKET && lp->fds[fd].type != LFD_INET)) return -9;
            NetKlsGuard ng;
            if (elided_here() && !ls_net_fd(lp, fd)) ng.need();
            if (lp->fds[fd].type == LFD_INET)
                return inet_accept(&AllocFd, lp, fd, ecx, edx, eax == LSYS_ACCEPT4 ? (int)esi : 0,
                                   eax == LSYS_ACCEPT4 ? 288 : 43);
            char peer[128];
            int sd2;
            { SockPin sp; if (!sp.get(lp, fd)) return -9; sd2 = UnixSocket::Accept(sp.sd, peer, sizeof(peer)); }
            // a blocking accept waits for a client; it answered EAGAIN.
            if (sd2 == -11 && !(lp->fds[fd].flags & L_O_NONBLOCK))
                return unix_recv_wait(lp, fd, eax == LSYS_ACCEPT4 ? 288 : 43);
            lp->poll_blocking = false;
            if (sd2 < 0) return sd2;
            int newfd = AllocFd(lp);
            if (newfd < 0) { UnixSocket::Close(sd2); return -24; }
            fd_clear(&lp->fds[newfd]);
            lp->fds[newfd].type = LFD_SOCKET;
            lp->fds[newfd].backend_fd = sd2;
            lp->fds[newfd].open = true;
            if (eax == LSYS_ACCEPT4 && (esi & 0x800)) lp->fds[newfd].flags |= L_O_NONBLOCK;   // SOCK_NONBLOCK
            return newfd;
        }
        case LSYS_CONNECT: {
            int fd = (int)ebx;
            const uint8_t* sa = (const uint8_t*)(uintptr_t)ecx;
            LinuxProcess* lp = Current();
            if (Scheduler::TermCheck() && !lp) return -3;   // -ESRCH
            if (!sa || fd < 0 || fd >= LINUX_MAX_FDS) return -9;
            NetKlsGuard ng;   // the wait below parks, like the poll wait, which runs without kls.
            if (elided_here() && !ls_net_fd(lp, fd)) ng.need();
            const bool nkel = elided_here() && !ng.taken;
            // an in-flight record must prove it still names THIS socket: fd, bridge
            // slot and instance. another thread may have closed or dup2'd the fd
            // while we were parked. any mismatch clears the record and this call is
            // a brand-new connect (never a stale EBADF and never a poll of a fresh
            // socket that never sent a SYN).
            int cslot = lp_slot_of(lp);
            int cur_fd = -1, cur_back = -1;
            uint32_t cur_inst = 0;
            uint64_t dl = 0;
            bool inflight = conn_wait_get(cslot, lp->task, &cur_fd, &cur_back, &cur_inst, &dl);
            if (inflight) {
                bool same = (cur_fd == fd && lp->fds[fd].open &&
                             lp->fds[fd].type == LFD_INET &&
                             lp->fds[fd].backend_fd == cur_back && cur_inst != 0 &&
                             LinuxNetBridge::SocketInstance(cur_back) == cur_inst);
                if (!same) { conn_wait_clear(cslot); inflight = false; }
            }
            // af_inet: parse sockaddr_in, non-blocking connect through the
            // bridge. a BLOCKING socket emulates the wait here with the same
            // yield discipline as do_poll_wait (bsp pumps, ap relaxes).
            if (lp->fds[fd].type == LFD_INET) {
                if (inflight) return conn_wait_loop(lp, fd, cslot, dl);
                uint16_t fam = 0;
                if (UAccess::CopyFromUser(&fam, (uint64_t)(uintptr_t)sa, 2) != 0) return -14;   // SMAP
                LinuxSockaddrIn sin;
                {
                    InetRef ir6;
                    if (!fd_get_inet(lp, fd, &ir6)) return -9;
                    InetGuard ig6{ir6.sd};
                    if (LinuxNetBridge::IsV6(ir6.sd) && fam != 0) {
                        int e = inet6_in(ir6.sd, sa, edx, true, &sin);
                        if (e) return e;
                    } else {
                        if (fam == 10) return -97;
                        if (!user_span_valid(lp->task, (uint64_t)(uintptr_t)sa, sizeof(LinuxSockaddrIn))) return -14;
                        { MmUserScope _um(lp->task ? lp->task->address_space : 0ull);
                          if (!user_get(&sin, sa, sizeof(sin))) return -14; }
                        if (sin.sin_family != 2) return -97;
                    }
                }
                // pin the bridge slot for the call. close(2) of an inet fd takes kls, but this body runs
                // without it, so the two are concurrent. the blocking wait below re-reads the fd on every
                // entry, so the pin only has to cover this entry's bridge call and the arm in flight.
                InetRef ir;
                if (!fd_get_inet(lp, fd, &ir)) return -9;
                InetGuard ig{ir.sd};
                int r = LinuxNetBridge::Connect(ir.sd, &sin);
                // [inet] connect trace: one line per connect with the
                // destination and verdict (low volume; on while firefox's network
                // requests are failing).
                if (true) {
                    SerialLogger::Log("[inet] connect fd="); SerialLogger::LogDec(fd);
                    SerialLogger::Log(" dst="); SerialLogger::LogHex(sin.sin_addr);
                    SerialLogger::Log(":"); SerialLogger::LogDec((int)(((sin.sin_port & 0xFF) << 8) | (sin.sin_port >> 8)));
                    SerialLogger::Log(" r="); SerialLogger::LogDec(r);
                    SerialLogger::Log("\r\n");
                }
                if (r == -115 && !(ir.flags & L_O_NONBLOCK)) {
                    // blocking connect: arm the deadline once (Scheduler::NowMs is
                    // the cross-cpu clock; the thread may resume on another cpu),
                    // then wait (parks on a program cpu).
                    uint64_t deadline = Scheduler::NowMs() + 10000;
                    conn_wait_set(cslot, lp->task, fd, ir.sd, LinuxNetBridge::SocketInstance(ir.sd),
                                  deadline);
                    return conn_wait_loop(lp, fd, cslot, deadline);
                }
                return r;
            }
            if (lp->fds[fd].type != LFD_SOCKET) return -9;
            // this copies the bounded sun_path in for both paths, because Connect reads to the
            // NUL in ring 0 and a raw user pointer would be a SMAP fault. kurono.kls=global panicked at boot.
            char kpath[110] = {0};
            const char* path = kpath;
            {
                uint64_t alen = edx;
                uint64_t n = alen > 2 ? alen - 2 : 0; if (n > 108) n = 108;
                if (n && UAccess::CopyFromUser(kpath, (uint64_t)ecx + 2, n) != 0) return -14;
            }
            int cr;
            { SockPin sp; if (!sp.get(lp, fd)) return -9; cr = UnixSocket::Connect(sp.sd, path);
              if (cr == UnixSocket::UNIX_NEED_KLS) { ng.need(); cr = UnixSocket::Connect(sp.sd, path); } }
            // unix connects are rare, and the wedged boots never show the wayland server accepting,
            // so every attempt is named here.
            if (g_fftrace) {
                SerialLogger::Log("[uxconn] pid="); SerialLogger::LogDec(lp->pid);
                SerialLogger::Log(" fd=");  SerialLogger::LogDec(fd);
                SerialLogger::Log(" ");     SerialLogger::Log(path);
                SerialLogger::Log(" r=");   SerialLogger::LogDec(cr);
                SerialLogger::Log("\r\n");
            }
            return cr;
        }
        case LSYS_SENDTO: {
            int fd = (int)ebx;
            const void* buf = (const void*)(uintptr_t)ecx;
            int len = (int)edx;
            LinuxProcess* lp = Current();
            if (Scheduler::TermCheck() && !lp) return -3;   // -ESRCH
            if (fd < 0 || fd >= LINUX_MAX_FDS) return -9;
            if (lp->fds[fd].type == LFD_NETLINK) {
                uint8_t kb[256];
                int nn = len > (int)sizeof(kb) ? (int)sizeof(kb) : len;
                if (nn < 16) return -22;
                if (UAccess::CopyFromUser(kb, (uint64_t)(uintptr_t)buf, (uint32_t)nn) != 0) return -14;
                return lsnet::Send(&lp->fds[fd], kb, nn);
            }
            // af_inet: dest sockaddr rides in arg5 (edi); null dest = send on
            // the connected remote. esi carries the flags (MSG_DONTWAIT ok - 
            // the bridge never blocks anyway).
            if (lp->fds[fd].type == LFD_INET) {
                // pinned, and the payload goes through a kernel buffer: the bridge copies under the net
                // lock (a leaf lock) and a user page fault there would need kls. a tcp write may be
                // short, a datagram over 1472 bytes is refused whatever the clamp.
                InetRef ir;
                if (len < 0 || !fd_get_inet(lp, fd, &ir)) return -9;
                InetGuard in_guard{ir.sd};
                if (!UAccess::AccessOk((uintptr_t)buf, (uint64_t)len)) return -14;
                const uint8_t* dsa = (const uint8_t*)(uintptr_t)edi;
                LinuxSockaddrIn dsin;
                LinuxSockaddrIn* pd = nullptr;
                if (dsa) {
                    if (LinuxNetBridge::IsV6(ir.sd)) { int e = inet6_in(ir.sd, dsa, 28, true, &dsin); if (e) return e; }
                    else if (UAccess::CopyFromUser(&dsin, (uint64_t)(uintptr_t)dsa, sizeof(dsin)) != 0) return -14;   // SMAP
                    pd = &dsin;
                }
                LinuxIovec one;
                one.iov_base = (decltype(one.iov_base))(uintptr_t)buf;
                one.iov_len = (uint64_t)len;
                if (LinuxNetBridge::IsDgram(ir.sd)) return inet_send_dgram(ir.sd, &one, 1, pd, (int)esi);
                if (LinuxNetBridge::WaitsOnFull(ir.sd))
                    return inet_send_served(lp, fd, ir, &one, 1, (int)esi, 44);
                int sr = inet_send_user(ir.sd, (const uint8_t*)buf, (uint64_t)len, pd, (int)esi);
                if (false) {   // [inet] sendto trace, flip to watch
                    SerialLogger::Log("[inet] sendto fd="); SerialLogger::LogDec(fd);
                    SerialLogger::Log(" len="); SerialLogger::LogDec(len);
                    SerialLogger::Log(" r="); SerialLogger::LogDec(sr);
                    SerialLogger::Log("\r\n");
                }
                return sr;
            }
            {
                SockRef sr;
                if (len < 0 || !fd_get_sock(lp, fd, &sr)) return -9;
                if (!UAccess::AccessOk((uintptr_t)buf, (uint64_t)len)) { fd_put_sock(sr.sd); return -14; }
                if (g_pipe_block && len && UnixSocket::IsStream(sr.sd)) {
                    LinuxIovec one; one.iov_base = (decltype(one.iov_base))(uintptr_t)buf; one.iov_len = (uint64_t)len;
                    int w = unix_send_served(lp, sr, &one, 1, (int)esi, 44);
                    fd_put_sock(sr.sd);
                    return w == UNIX_PARK ? unix_send_wait(lp, fd, 44) : w;
                }
                int r = unix_send_user(sr.sd, (const uint8_t*)buf, (uint64_t)len);
                fd_put_sock(sr.sd);
                // a datagram that does not fit yet: a blocking socket waits for its room
                if (r == -11 && g_pipe_block && !(sr.flags & L_O_NONBLOCK) && !(esi & LMSG_DONTWAIT)) return unix_send_wait(lp, fd, 44);
                return r;
            }
        }
        case LSYS_SENDMSG: {
            // sendmsg(fd, const struct msghdr*, flags): gather the iov payload
            // and parse SCM_RIGHTS, so a passed memfd (e.g. a wl_shm pool fd)
            // reaches the in-kernel server resolved to its shm backing.
            int fd = (int)ebx;
            const uint8_t* m = (const uint8_t*)(uintptr_t)ecx;   // struct msghdr*
            LinuxProcess* lp = Current();
            if (Scheduler::TermCheck() && !lp) return -3;   // -ESRCH
            if (fd < 0 || fd >= LINUX_MAX_FDS) return -9;
            if (!m) return -14;
            // SMAP: copy the user msghdr + its iov array into kernel memory once.
            bool mok = false; MsghdrKernelCopy mk((uintptr_t)m, &mok);
            if (!mok) return -14;
            const uint8_t* nm  = (const uint8_t*)(uintptr_t)mk.name;   // msg_name
            const LinuxIovec* iv = mk.vecs;  uint64_t ivl = mk.iovlen;  // msg_iov
            const uint8_t* ctl = (const uint8_t*)(uintptr_t)mk.ctl;     // msg_control
            uint64_t ctllen    = mk.ctllen;
            if (lp->fds[fd].type == LFD_NETLINK) {
                uint8_t kb[256]; int tot = 0;
                for (uint64_t i = 0; iv && i < ivl && tot < (int)sizeof(kb); i++) {
                    const uint8_t* ib = (const uint8_t*)(uintptr_t)iv[i].iov_base;
                    uint64_t il = iv[i].iov_len;
                    if (!ib || !il) continue;
                    uint64_t n = il; if (n > (uint64_t)((int)sizeof(kb) - tot)) n = (uint64_t)((int)sizeof(kb) - tot);
                    if (UAccess::CopyFromUser(kb + tot, (uint64_t)(uintptr_t)ib, n) != 0) return -14;
                    tot += (int)n;
                }
                return lsnet::Send(&lp->fds[fd], kb, tot);
            }
            // af_inet: gather the iov and send through the bridge - no cmsg
            // (SCM_RIGHTS is a unix-domain concept). msg_name, when set on a
            // udp socket, is the datagram destination.
            if (lp->fds[fd].type == LFD_INET) {
                InetRef ir;
                if (!fd_get_inet(lp, fd, &ir)) return -9;
                InetGuard in_guard{ir.sd};
                if (LinuxNetBridge::WaitsOnFull(ir.sd))
                    return inet_send_served(lp, fd, ir, iv, iv ? ivl : 0, (int)edx, 46);
                if (LinuxNetBridge::IsDgram(ir.sd)) {
                    LinuxSockaddrIn dst;
                    if (nm && LinuxNetBridge::IsV6(ir.sd)) { int e = inet6_in(ir.sd, nm, 28, true, &dst); if (e) return e; }
                    else if (nm && UAccess::CopyFromUser(&dst, (uint64_t)(uintptr_t)nm, sizeof(dst)) != 0) return -14;
                    return inet_send_dgram(ir.sd, iv, iv ? ivl : 0, nm ? &dst : nullptr, (int)edx);
                }
                uint8_t s_inet_tx[8192];
                int tot = 0;
                for (uint64_t i = 0; iv && i < ivl && tot < (int)sizeof(s_inet_tx); i++) {
                    const uint8_t* ib = (const uint8_t*)(uintptr_t)iv[i].iov_base;
                    uint64_t il       = iv[i].iov_len;
                    if (ib && il) {   // was a raw user read: SMAP panic (p0)
                        uint64_t room = sizeof(s_inet_tx) - (uint64_t)tot; uint64_t n = il < room ? il : room;
                        if (UAccess::CopyFromUser(s_inet_tx + tot, (uint64_t)(uintptr_t)ib, n) != 0) return -14;
                        tot += (int)n;
                    }
                }
                LinuxSockaddrIn dsin;
                LinuxSockaddrIn* pd = nullptr;
                if (nm) {
                    if (LinuxNetBridge::IsV6(ir.sd)) { int e = inet6_in(ir.sd, nm, 28, true, &dsin); if (e) return e; }
                    else if (UAccess::CopyFromUser(&dsin, (uint64_t)(uintptr_t)nm, sizeof(dsin)) != 0) return -14;
                    pd = &dsin;
                }
                return LinuxNetBridge::Sendto(ir.sd,
                                              s_inet_tx, tot, (int)edx, pd);
            }
            SockRef sr;
            if (!fd_get_sock(lp, fd, &sr)) return -9;
            struct SrGuard { int sd; ~SrGuard() { fd_put_sock(sd); } } sr_guard{sr.sd};   // dropped on every return

            // gather iov into a stack scratch (libwayland flushes are <= one 4 KB connection
            // buffer). a shared static buffer would be overwritten by a second cpu.
            uint8_t s_sendmsg_buf[8192];
            uint8_t* sbuf = s_sendmsg_buf;
            uint8_t* sbig = nullptr;
            struct SBufFree { uint8_t* p; ~SBufFree() { if (p) KernelHeap::Free(p); } } sbfree{nullptr};
            int total = 0;
            if (iv && ivl) {
                // a raw loop here read kernel memory for a program that named it
                int64_t t = iov_total(iv, ivl);
                if (t < 0) return (int)t;
                if (t > UnixSocket::UNIX_RING_BYTES) {   // no more than the ring holds goes in at once
                    if (!UnixSocket::IsStream(sr.sd)) return -90;   // EMSGSIZE
                    t = UnixSocket::UNIX_RING_BYTES;
                }
                if (t > (int64_t)sizeof(s_sendmsg_buf)) {
                    sbig = (uint8_t*)KernelHeap::Alloc((uint64_t)t);
                    if (!sbig) return -12;
                    sbfree.p = sbig;
                    sbuf = sbig;
                }
                if (!iov_gather(iv, ivl, 0, sbuf, (uint64_t)t)) return -14;
                total = (int)t;
            }

            // parse the control buffer for SCM_RIGHTS fd arrays.
            UnixSocket::ControlMsg cm = {};
            // passing fds touches the memfd table (pinned flag, shm lookups): kls. every passed
            // unix socket is pinned for the call, so a close on another cpu cannot free it before the
            // send takes its own in-flight reference.
            KlsRescue scm_rescue; scm_rescue.takeIf(elided_here() && ctl && ctllen >= 16);
            int scm_pins[UnixSocket::UNIX_MAX_PASSED_FD]; int scm_npins = 0;
            struct PinDrop { int* p; int* n; ~PinDrop() { for (int i = 0; i < *n; i++) fd_put_sock(p[i]); } } pin_drop{scm_pins, &scm_npins};
            bool shm_over = false;
            bool scm_over = false;
            // SMAP: the control buffer is user memory; copy it parenthesised by the
            // parsed length (bounded like the iov) so the walk never touches user pages.
            uint8_t s_ctl[512];
            if (ctl && ctllen >= 16) {
                uint64_t ccl = ctllen > sizeof(s_ctl) ? sizeof(s_ctl) : ctllen;
                if (UAccess::CopyFromUser(s_ctl, (uint64_t)(uintptr_t)ctl, ccl) != 0) return -14;
                ctl = s_ctl; ctllen = ccl;
                uint64_t off = 0;
                while (off + 16 <= ctllen) {
                    uint64_t clen = *(const uint64_t*)(ctl + off);   // cmsg_len
                    int level     = *(const int*)(ctl + off + 8);    // cmsg_level
                    int ctype     = *(const int*)(ctl + off + 12);   // cmsg_type
                    if (clen < 16 || off + clen > ctllen) break;
                    if (level == 1 /*SOL_SOCKET*/ && ctype == 1 /*SCM_RIGHTS*/) {
                        const int* cfds = (const int*)(ctl + off + 16);
                        uint64_t ndata = (clen - 16) / 4;
                        for (uint64_t k = 0; k < ndata && !shm_over &&
                             cm.passed_fd_count < UnixSocket::UNIX_MAX_PASSED_FD; k++) {
                            int pfd = cfds[k];
                            int idx = cm.passed_fd_count++;
                            cm.passed_fds[idx] = pfd;
                            LinuxShmObj* s = shm_for_fd(lp, pfd);
                            if (pfd >= 0 && pfd < LINUX_MAX_FDS && lp->fds[pfd].open && lp->fds[pfd].type == LFD_DMABUF) {
                                // a dma-buf rides as its registry id; the in-flight reference is taken here and
                                // adopted by the receiver or dropped with the message
                                uint32_t did = (uint32_t)lp->fds[pfd].backend_fd;
                                if (DriDev::DmabufRef(did)) cm.passed_dmabuf[idx] = did;
                            } else if (s && s->base) {
                                // one pin per pass; the receiver drops this exact id.
                                // taken under g_shm_lock, like every drop. more than
                                // 16 outstanding passes of one memfd stay untracked:
                                // that backing is never freed (safe, a leak).
                                uint32_t pn = 0;
                                if (!g_shm_poolfree) {
                                    __atomic_add_fetch(&s->pins, 1u, __ATOMIC_RELAXED);   // main's forever pin
                                } else {
                                    SpinLockGuard _pg(g_shm_lock);
                                    if (s->pin_n >= 64) {
                                        // more live passes of one memfd than the table holds: refuse
                                        // the send instead of pinning forever.
                                        shm_over = true;
                                    } else {
                                        s->pins++;
                                        pn = g_shm_pin_seq++;
                                        if (pn == 0) pn = g_shm_pin_seq++;
                                        s->pin_ids[s->pin_n++] = pn;
                                    }
                                }
                                if (!shm_over) {
                                    cm.passed_shm_base[idx] = (uint64_t)(uintptr_t)s->base;
                                    cm.passed_shm_size[idx] = s->size;
                                    cm.passed_shm_slot[idx] = (uint32_t)(s - g_linux_shm);
                                    cm.passed_shm_pin[idx]  = pn;
                                    cm.passed_shm_ro[idx]   = (lp->fds[pfd].flags & L_FD_MEM_RO) != 0;
                                }
                            } else if (pfd >= 0 && pfd < LINUX_MAX_FDS &&
                                       lp->fds[pfd].open &&
                                       (lp->fds[pfd].type == LFD_SOCKET || lp->fds[pfd].type == LFD_PIPE)) {
                                // a passed unix-socket fd, the firefox e10s ipc channel to the fork server. the global sd
                                // is recorded so the receiver shares the same socket, refcounted, and does not get a
                                // /dev/null stand-in.
                                SockRef pr;
                                if (fd_get_sock(lp, pfd, &pr)) {
                                    cm.passed_sd[idx] = pr.sd;
                                    cm.passed_is_socket[idx] = true;
                                    scm_pins[scm_npins++] = pr.sd;
                                    const int64_t h = scm_take(lp, pfd);   // its type, flags and name
                                    if (h > 0) cm.passed_file[idx] = (uint32_t)h;
                                }
                                if (false) {   // [scmTX] gated off
                                    SerialLogger::Log("[scmTX] pass sock sd="); SerialLogger::LogDec(lp->fds[pfd].backend_fd);
                                    SerialLogger::Log(" by pid="); SerialLogger::LogDec(lp ? (int)lp->pid : -1); SerialLogger::Log("\r\n");
                                }
                            } else {
                                const int64_t h = scm_take(lp, pfd);
                                if (h < 0) scm_over = true;
                                else cm.passed_file[idx] = (uint32_t)h;
                            }
                        }
                    }
                    off += (clen + 7) & ~7ULL;   // CMSG_ALIGN
                }
            }
             if (scm_over) {   // too many files under way: ETOOMANYREFS, as on linux
                for (int k = 0; k < cm.passed_fd_count; k++) {
                    if (cm.passed_shm_pin[k]) LinuxSyscall::ShmUnpinPin(cm.passed_shm_slot[k], cm.passed_shm_pin[k]);
                    if (cm.passed_dmabuf[k]) DriDev::DmabufUnref(cm.passed_dmabuf[k]);
                    if (cm.passed_file[k]) ScmDrop(cm.passed_file[k]);
                }
                return -109;
            }
             if (shm_over) {
                for (int k = 0; k < cm.passed_fd_count; k++) if (cm.passed_file[k]) ScmDrop(cm.passed_file[k]);
                for (int pi = 0; pi < cm.passed_fd_count; pi++)
                    if (cm.passed_shm_pin[pi]) LinuxSyscall::ShmUnpinPin(cm.passed_shm_slot[pi], cm.passed_shm_pin[pi]);
                for (int k = 0; k < cm.passed_fd_count; k++)
                    if (cm.passed_dmabuf[k]) DriDev::DmabufUnref(cm.passed_dmabuf[k]);
                return -24;   // EMFILE: too many live SCM_RIGHTS passes of one memfd
            }
            int64_t sent_k = unix_send_k(sr.sd, sbuf, total, &cm);
            // a send that failed queued nothing: no receiver will ever drop the
            // passes taken above.
            if (sent_k < 0) {
                for (int pi = 0; pi < cm.passed_fd_count; pi++)
                    if (cm.passed_shm_pin[pi])
                        LinuxSyscall::ShmUnpinPin(cm.passed_shm_slot[pi], cm.passed_shm_pin[pi]);
            }
            if (sent_k <= 0)
                for (int k = 0; k < cm.passed_fd_count; k++) if (cm.passed_file[k]) ScmDrop(cm.passed_file[k]);
            if (sent_k <= 0)      // nothing was queued: the in-flight dma-buf references go back
                for (int k = 0; k < cm.passed_fd_count; k++) if (cm.passed_dmabuf[k]) DriDev::DmabufUnref(cm.passed_dmabuf[k]);
            // full: a blocking sendmsg waits and is issued again
            if (sent_k == -11 && g_pipe_block && !(sr.flags & L_O_NONBLOCK) && !(edx & LMSG_DONTWAIT)) return unix_send_wait(lp, fd, 46);
            return sent_k;
        }
        case LSYS_RECVFROM: {
            // raw recv: ecx is a plain buffer, no msghdr/cmsg parsing.
            int fd = (int)ebx;
            void* buf = (void*)(uintptr_t)ecx;
            int len = (int)edx;
            LinuxProcess* lp = Current();
            if (Scheduler::TermCheck() && !lp) return -3;   // -ESRCH
            if (fd < 0 || fd >= LINUX_MAX_FDS) return -9;
            if (lp->fds[fd].type == LFD_NETLINK) {
                if (len < 0) return -22;
                if (len > 0 && (uintptr_t)buf < 0x10000u) return -14;   // bad user pointer before the reply is consumed
                uint8_t kb[1024];
                int cap = len > (int)sizeof(kb) ? (int)sizeof(kb) : len;
                bool trunc = false;
                int full = 0;
                int r = lsnet::RecvEx(&lp->fds[fd], kb, cap, &trunc, &full, (uint32_t)esi);
                if (r < 0) return r;
                if (r > 0 && UAccess::CopyToUser((uint64_t)(uintptr_t)buf, kb, (size_t)r) != 0) return -14;
                if (edi) {
                    uint32_t alen = 12;
                    uint32_t cp = SMP::CpuIndex(); if (cp >= SMP_MAX_CPUS) cp = 0;
                    bool have_ap = g_x64_entry[cp] && current_syscall_frame && current_syscall_frame->r9;
                    if (have_ap) {
                        if (UAccess::CopyFromUser(&alen, current_syscall_frame->r9, 4) != 0) return -14;
                    }
                    uint32_t outl = 12;
                    uint32_t wr = alen < 12 ? alen : 12;
                    if (wr && !UAccess::OutOk(edi, wr)) return -14;
                    if (wr) {
                        uint8_t sn[12]; for (int i = 0; i < 12; i++) sn[i] = 0; sn[0] = 16;
                        if (UAccess::CopyToUser(edi, sn, wr) != 0) return -14;
                    }
                    if (have_ap && UAccess::CopyToUser(current_syscall_frame->r9, &outl, 4) != 0) return -14;
                }
                return ((int)esi & 0x20) ? full : r;
            }
            // af_inet: src sockaddr out-param rides in arg5 (edi). the addrlen
            // ptr (6th arg) is beyond Dispatch's reach - musl's resolver uses
            // its own length for the reply-source memcmp, so it's tolerable.
            // -EAGAIN when empty; blocking emulation stays in sys_read-style
            // callers (the resolver polls first).
            if (lp->fds[fd].type == LFD_INET) {
                InetRef ir;
                if (len < 0 || !fd_get_inet(lp, fd, &ir)) return -9;
                InetGuard in_guard{ir.sd};
                const bool dgram = LinuxNetBridge::IsDgram(ir.sd);
                const int cap = 65536;   // a stream hands out all that is there, not 4 KB a call
                int n = len > cap ? cap : len;
                if (!dgram && n > 4096) {   // no 64 KB bounce buffer for a few bytes
                    const int there = LinuxNetBridge::RxAvail(ir.sd);
                    if (n > there) n = there > 4096 ? there : 4096;
                }
                if (!UAccess::OutOk((uintptr_t)buf, (uint64_t)n)) return -14;
                if (!user_dst_writable(lp->task, lp, (uintptr_t)buf, (uint64_t)n)) return -14;
                // MSG_WAITALL, not with MSG_PEEK or MSG_DONTWAIT
                if (!dgram && (esi & 0x100) && !(esi & 0x42) && !(ir.flags & L_O_NONBLOCK)) {
                    if (!user_dst_writable(lp->task, lp, (uintptr_t)buf, (uint64_t)len)) return -14;
                    LinuxIovec one;
                    one.iov_base = (decltype(one.iov_base))(uintptr_t)buf;
                    one.iov_len = (uint64_t)len;
                    return inet_recv_all(lp, fd, ir, &one, 1, 45);
                }
                uint8_t small[4096];
                struct Big { uint8_t* p = nullptr; ~Big() { if (p) KernelHeap::Free(p); } } big;
                if (n > (int)sizeof(small) && !(big.p = (uint8_t*)KernelHeap::Alloc((size_t)n))) return -105;
                uint8_t* kb = big.p ? big.p : small;
                LinuxSockaddrIn ssin;
                memset(&ssin, 0, sizeof(ssin));   // a tcp recvfrom never fills it
                int r = LinuxNetBridge::Recvfrom(ir.sd, kb, n,
                                                 (int)esi, &ssin);
                if (r == -11 && n && !(ir.flags & L_O_NONBLOCK) && !(esi & 0x40))   // MSG_DONTWAIT
                    return unix_recv_wait(lp, fd, 45);
                lp->poll_blocking = false;
                // MSG_TRUNC answers the datagram's length, which may be past the buffer
                if (r > 0 && UAccess::CopyToUser((uint64_t)(uintptr_t)buf, kb, (size_t)(r < n ? r : n)) != 0) return -14;   // SMAP
                if (r >= 0 && edi) {
                    // addrlen is the sixth argument
                    uint32_t cp = SMP::CpuIndex(); if (cp >= SMP_MAX_CPUS) cp = 0;
                    if (g_x64_entry[cp] && current_syscall_frame && current_syscall_frame->r9) {
                        uint32_t al = LinuxNetBridge::IsV6(ir.sd) ? 28 : 16;
                        if (UAccess::CopyToUser(current_syscall_frame->r9, &al, sizeof(al)) != 0) return -14;
                    }
                    uint8_t sinbuf[28];
                    uint32_t sl = inet_sa_out(ir.sd,
                              LinuxNetBridge::Ntohl(ssin.sin_addr),
                              LinuxNetBridge::Ntohs(ssin.sin_port), sinbuf);
                    if (UAccess::CopyToUser(edi, sinbuf, sl) != 0) return -14;   // SMAP
                }
                if (false && r != -11) {   // [inet] recvfrom trace (skip empty polls; flip to trace)
                    SerialLogger::Log("[inet] recvfrom fd="); SerialLogger::LogDec(fd);
                    SerialLogger::Log(" r="); SerialLogger::LogDec(r);
                    SerialLogger::Log(" addr="); SerialLogger::LogDec(edi ? 1 : 0);
                    SerialLogger::Log("\r\n");
                }
                return r;
            }
            SockRef sr;
            if (len < 0 || !fd_get_sock(lp, fd, &sr)) return -9;
            if (!UAccess::OutOk((uintptr_t)buf, (uint64_t)len) ||
                !user_dst_writable(lp->task, lp, (uintptr_t)buf, (uint64_t)len)) { fd_put_sock(sr.sd); return -14; }
            // a zero-length recv/recvfrom answers 0: the wayland proxy treats a
            // 0 as a dead peer, so name the caller if it ever asks.
            if (len == 0) {
                static int s_rf0 = 0;
                if (s_rf0 < 16) {
                    s_rf0++;
                    SerialLogger::Log("[recv0] fd="); SerialLogger::LogDec(fd);
                    SerialLogger::Log(" pid="); SerialLogger::LogDec(lp ? (int)lp->pid : -1);
                    SerialLogger::Log(" len=0");
                    if (current_syscall_frame) { SerialLogger::Log(" rip="); SerialLogger::LogHex64(current_syscall_frame->rip); }
                    SerialLogger::Log("\r\n");
                }
            }
            int r = unix_recv_user(sr.sd, (uint8_t*)buf, (uint64_t)len, (int)esi);
            fd_put_sock(sr.sd);
            if (r == -11 && !(sr.flags & L_O_NONBLOCK) && !(esi & 0x40))   // MSG_DONTWAIT
                return unix_recv_wait(lp, fd, 45);
            lp->poll_blocking = false;
            return r;
        }
        case LSYS_RECVMSG: {
            // recvmsg(fd, struct msghdr*, flags): the symmetric inverse of the
            // sendmsg path. parse the iov, recv into scratch with a ControlMsg
            // out-param, scatter the bytes back into the user iov, then for any
            // SCM_RIGHTS fds the sender passed install NEW fds in this process
            // and write a proper SCM_RIGHTS cmsg into msg_control.
            int fd = (int)ebx;
            uint8_t* m = (uint8_t*)(uintptr_t)ecx;              // struct msghdr*
            LinuxProcess* lp = Current();
            if (Scheduler::TermCheck() && !lp) return -3;   // -ESRCH
            if (fd < 0 || fd >= LINUX_MAX_FDS) return -9;
            if (!m) return -14;
            // SMAP: copy the user msghdr + its iov array into kernel memory once; a
            // recvmsg can park, so no AC window may span it. write-backs below use
            // CopyToUser.
            bool mok = false; MsghdrKernelCopy mk((uintptr_t)m, &mok);
            if (!mok) return -14;
            uint8_t* nm      = (uint8_t*)(uintptr_t)mk.name;    // msg_name
            LinuxIovec* iv   = mk.vecs;  uint64_t ivl = mk.iovlen;
            uint8_t* ctl     = (uint8_t*)(uintptr_t)mk.ctl;     // msg_control
            uint64_t ctllen  = mk.ctllen;
            if (lp->fds[fd].type == LFD_NETLINK) {
                uint8_t kb[1024];
                int64_t room = iov_total(iv, iv ? ivl : 0);
                for (uint64_t ii = 0; ii < ivl && iv; ii++)
                    if (iv[ii].iov_len && (uintptr_t)iv[ii].iov_base < 0x10000u) return -14;
                int cap = room < 0 ? 0 : (room > (int)sizeof(kb) ? (int)sizeof(kb) : (int)room);
                bool trunc = false;
                int full = 0;
                int r = lsnet::RecvEx(&lp->fds[fd], kb, cap, &trunc, &full, (uint32_t)edx);
                if (r < 0) return r;
                int done = 0;
                for (uint64_t i = 0; iv && i < ivl && done < r; i++) {
                    uint64_t n = iv[i].iov_len; if (n > (uint64_t)(r - done)) n = (uint64_t)(r - done);
                    if (n && (!UAccess::OutOk((uintptr_t)iv[i].iov_base, n) ||
                              UAccess::CopyToUser((uint64_t)(uintptr_t)iv[i].iov_base, kb + done, n) != 0)) return -14;
                    done += (int)n;
                }
                uint32_t namelen = 0;
                if (nm) {
                    uint32_t want = mk.namelen < 12 ? (uint32_t)mk.namelen : 12;
                    uint8_t sn[12]; for (int i = 0; i < 12; i++) sn[i] = 0; sn[0] = 16;
                    if (want && (!UAccess::OutOk((uintptr_t)nm, want) ||
                                 UAccess::CopyToUser((uint64_t)(uintptr_t)nm, sn, want) != 0)) return -14;
                    namelen = 12;
                }
                if (UAccess::CopyToUser((uint64_t)(uintptr_t)(m + 8), &namelen, 4) != 0) return -14;
                uint64_t zero = 0;
                if (UAccess::CopyToUser((uint64_t)(uintptr_t)(m + 40), &zero, sizeof(zero)) != 0) return -14;
                uint32_t mflags = trunc ? 0x20u : 0u;
                if (UAccess::CopyToUser((uint64_t)(uintptr_t)(m + 48), &mflags, 4) != 0) return -14;
                return ((int)edx & 0x20) ? full : done;
            }
            // af_inet: recv through the bridge and scatter into the iov; fill
            // msg_name with the datagram source when the caller wants it. no
            // cmsg for inet - zero msg_controllen so the caller doesn't parse
            // stale bytes.
            if (lp->fds[fd].type == LFD_INET) {
                InetRef ir;
                if (!fd_get_inet(lp, fd, &ir)) return -9;
                InetGuard in_guard{ir.sd};
                uint8_t s_small[8192];
                const bool dgram = LinuxNetBridge::IsDgram(ir.sd);
                int64_t room = iov_total(iv, iv ? ivl : 0);
                if (room < 0) return (int)room;
                if (!dgram && ((int)edx & 0x100) && !((int)edx & 0x42) && !(ir.flags & L_O_NONBLOCK)) {
                    // a tcp message has no name, control data or flags
                    uint64_t zero = 0;
                    if (nm && UAccess::CopyToUser((uint64_t)(uintptr_t)(m + 8), &zero, 4) != 0) return -14;
                    if (UAccess::CopyToUser((uint64_t)(uintptr_t)(m + 40), &zero, sizeof(zero)) != 0) return -14;
                    if (UAccess::CopyToUser((uint64_t)(uintptr_t)(m + 48), &zero, 4) != 0) return -14;
                    return inet_recv_all(lp, fd, ir, iv, iv ? ivl : 0, 47);
                }
                const int cap = 65536;
                int want = room > cap ? cap : (int)room;
                if (!dgram && want > (int)sizeof(s_small)) {   // as in recvfrom
                    const int there = LinuxNetBridge::RxAvail(ir.sd);
                    if (want > there) want = there > (int)sizeof(s_small) ? there : (int)sizeof(s_small);
                }
                struct Big { uint8_t* p = nullptr; ~Big() { if (p) KernelHeap::Free(p); } } big;
                if (want > (int)sizeof(s_small) && !(big.p = (uint8_t*)KernelHeap::Alloc((size_t)want))) return -105;
                uint8_t* s_inet_rx = big.p ? big.p : s_small;
                LinuxSockaddrIn ssin;
                memset(&ssin, 0, sizeof(ssin));
                int r = LinuxNetBridge::Recvfrom(ir.sd, s_inet_rx, want,
                                                 (int)edx | (dgram ? LMSG_TRUNC : 0), &ssin);
                if (r == -11 && want && !(ir.flags & L_O_NONBLOCK) && !(edx & 0x40))   // MSG_DONTWAIT
                    return unix_recv_wait(lp, fd, 47);
                lp->poll_blocking = false;
                if (false) {   // [inet] recvmsg trace, flip to watch
                    SerialLogger::Log("[inet] recvmsg fd="); SerialLogger::LogDec(fd);
                    SerialLogger::Log(" r="); SerialLogger::LogDec(r); SerialLogger::Log("\r\n");
                }
                if (r < 0) return r;
                const uint32_t mflags = r > want ? LMSG_TRUNC : 0;
                const int full = r;
                if (r > want) r = want;
                int off = 0;
                for (uint64_t i = 0; iv && i < ivl && off < r; i++) {
                    uint8_t* ib = (uint8_t*)(uintptr_t)iv[i].iov_base;
                    uint64_t il = iv[i].iov_len;
                    int take = (int)il < (r - off) ? (int)il : (r - off);
                    if (ib && take > 0 && UAccess::CopyToUser((uint64_t)(uintptr_t)ib, s_inet_rx + off, (size_t)take) != 0) return -14;   // SMAP
                    off += take;
                }
                if (nm) {
                    uint32_t nl = 0;
                    if (UAccess::CopyFromUser(&nl, (uint64_t)(uintptr_t)(m + 8), sizeof(nl)) != 0) return -14;
                    uint8_t sab[28];
                    uint32_t full6 = sizeof(ssin);
                    if (LinuxNetBridge::IsV6(ir.sd)) full6 = inet_sa_out(ir.sd, LinuxNetBridge::Ntohl(ssin.sin_addr), LinuxNetBridge::Ntohs(ssin.sin_port), sab);
                    else memcpy(sab, &ssin, sizeof(ssin));
                    if (nl > full6) nl = full6;
                    if (nl && UAccess::CopyToUser((uint64_t)(uintptr_t)nm, sab, nl) != 0) return -14;   // SMAP
                    uint32_t out_nl = dgram ? full6 : 0;
                    if (UAccess::CopyToUser((uint64_t)(uintptr_t)(m + 8), &out_nl, sizeof(out_nl)) != 0) return -14;
                }
                uint64_t zero = 0;
                if (UAccess::CopyToUser((uint64_t)(uintptr_t)(m + 40), &zero, sizeof(zero)) != 0) return -14;   // msg_controllen = 0
                if (UAccess::CopyToUser((uint64_t)(uintptr_t)(m + 48), &mflags, sizeof(mflags)) != 0) return -14;
                return ((int)edx & LMSG_TRUNC) ? full : r;
            }
            SockRef sr;
            if (!fd_get_sock(lp, fd, &sr)) return -9;
            struct SrGuard { int sd; ~SrGuard() { fd_put_sock(sd); } } sr_guard{sr.sd};   // dropped on every return

            // total room the caller offered across all iov segments - bound to
            // scratch so a cooperative single-cpu copy stays safe.
            uint8_t s_recvmsg_buf[8192];
            uint8_t* rbuf = s_recvmsg_buf;
            uint8_t* rbig = nullptr;
            struct RBufFree { uint8_t* p; ~RBufFree() { if (p) KernelHeap::Free(p); } } rbfree{nullptr};
            uint64_t want = 0;
            for (uint64_t i = 0; iv && i < ivl; i++)
                want = iv[i].iov_len >= UnixSocket::UNIX_RING_BYTES - want ? UnixSocket::UNIX_RING_BYTES : want + iv[i].iov_len;   // a ring holds no more
            if (want > sizeof(s_recvmsg_buf)) {
                rbig = (uint8_t*)KernelHeap::Alloc(want);
                if (!rbig) return -12;
                rbfree.p = rbig;
                rbuf = rbig;
            }
            // a zero-length recvmsg answers 0 (Linux), which the wayland proxy
            // treats as a dead compositor. name the caller if it ever asks.
            if (want == 0) {
                static int s_r0 = 0;
                if (s_r0 < 64) {
                    s_r0++;
                    SerialLogger::Log("[recv0] fd="); SerialLogger::LogDec(fd);
                    SerialLogger::Log(" pid="); SerialLogger::LogDec(lp ? (int)lp->pid : -1);
                    SerialLogger::Log(" iov="); SerialLogger::LogHex64(mk.iov);
                    SerialLogger::Log(" iovlen="); SerialLogger::LogDec((int)ivl);
                    // raw msghdr words: name namelen iov iovlen ctl ctllen flags.
                    // an all-zero set means the struct we read was zeroed, not a
                    // real 4096-byte iovec from the proxy.
                    { uint64_t k[7];
                      if (UAccess::CopyFromUser(k, (uint64_t)(uintptr_t)m, sizeof(k)) == 0) {
                          for (int q = 0; q < 7; q++) {
                              SerialLogger::Log(" h"); SerialLogger::LogDec(q);
                              SerialLogger::Log("="); SerialLogger::LogHex64(k[q]);
                          }
                      }
                      // the proxy builds `struct iovec iov` on its stack near the
                      // msghdr; dump 16 words before it to see whether the iovec
                      // is intact there while m->msg_iov itself reads 0.
                      uint64_t w[16];
                      if (UAccess::CopyFromUser(w, (uint64_t)(uintptr_t)m - 128, sizeof(w)) == 0) {
                          SerialLogger::Log(" pre=");
                          for (int q = 0; q < 16; q++) { SerialLogger::LogHex64(w[q]); SerialLogger::Log(","); }
                      }
                      SerialLogger::Log(" m="); SerialLogger::LogHex64((uint64_t)(uintptr_t)m);
                      uint64_t nb[2];
                      if (UAccess::CopyFromUser(nb, (uint64_t)(uintptr_t)m - 16, sizeof(nb)) == 0) {
                          SerialLogger::Log(" n-16="); SerialLogger::LogHex64(nb[0]);
                          SerialLogger::Log(","); SerialLogger::LogHex64(nb[1]);
                      }
                      SerialLogger::Log(" h2eqm16=");
                      SerialLogger::LogHex64((k[2] == (uint64_t)(uintptr_t)m - 16) ? 1 : 0); }
                    // user return-address chain: musl's recvmsg wrapper is a bare
                    // syscall, so [user_rsp] is the address of the code that called
                    // it. name the real caller (proxy Read vs libwayland vs IPC).
                    if (current_syscall_frame) {
                        uint64_t ra[6] = {0,0,0,0,0,0};
                        if (UAccess::CopyFromUser(ra, current_syscall_frame->rsp, sizeof(ra)) == 0) {
                            SerialLogger::Log(" ura=");
                            for (int q = 0; q < 6; q++) { SerialLogger::LogHex64(ra[q]); SerialLogger::Log(","); }
                        }
                    }
                    if (lp && lp->task) { SerialLogger::Log(" tn="); SerialLogger::Log(lp->task->name); }
                    if (current_syscall_frame) { SerialLogger::Log(" rip="); SerialLogger::LogHex64(current_syscall_frame->rip); }
                    SerialLogger::Log("\r\n");
                }
            }
            // every iov byte the scatter below may write must be writable, checked
            // before anything is consumed from the socket.
            {
                uint64_t left = want;
                for (uint64_t i = 0; iv && i < ivl && left; i++) {
                    uint64_t ib = iv[i].iov_base;
                    uint64_t il = iv[i].iov_len;
                    if (il > left) il = left;
                    if (il && (!ib || !user_dst_writable(lp->task, lp, ib, il))) return -14;
                    left -= il;
                }
            }

            UnixSocket::ControlMsg cm = {};
            KlsRescue peek_rescue; peek_rescue.takeIf(elided_here() && (edx & 2) && ctl);   // the memfd table, for fds that are looked at
            int got = UnixSocket::Recv(sr.sd, rbuf, (int)want, (int)edx, &cm);
            if (got == -11 && !(sr.flags & L_O_NONBLOCK) && !(edx & 0x40))   // MSG_DONTWAIT
                return unix_recv_wait(lp, fd, 47);
            lp->poll_blocking = false;
            if (got < 0) return got;

            // scatter received bytes back into the user iov segments.
            int copied = 0;
            for (uint64_t i = 0; iv && i < ivl && copied < got; i++) {
                uint8_t* ibase = (uint8_t*)(uintptr_t)iv[i].iov_base;
                uint64_t ilen  = iv[i].iov_len;
                int take = (int)ilen < (got - copied) ? (int)ilen : (got - copied);
                if (ibase && take > 0 &&
                    UAccess::CopyToUser((uint64_t)(uintptr_t)ibase, rbuf + copied, (size_t)take) != 0) return -14;   // SMAP
                copied += take;
            }

            // clear msg_flags (offset +48) before reporting any condition. SMAP: build
            // the reply in kernel locals, then write msg_flags/msg_controllen/cmsg back
            // through CopyToUser at the end.
            uint32_t mflags = 0;
            uint64_t out_controllen = 0;
            uint8_t cmsg_out[512];
            uint64_t cmsg_outlen = 0;

            // install received SCM_RIGHTS fds and write the cmsg back. for a passed memfd, the
            // sender resolved the shm backing into ControlMsg, so recreate a shm fd mapping the
            // same pages; other fds get a closeable stand-in.
            KlsRescue install_rescue; install_rescue.takeIf(elided_here() && cm.passed_fd_count > 0);   // memfd table
            if (cm.passed_fd_count > 0) {
                int n = cm.passed_fd_count;
                if (n > UnixSocket::UNIX_MAX_PASSED_FD)
                    n = UnixSocket::UNIX_MAX_PASSED_FD;
                uint64_t need = 16 + (uint64_t)4 * n;   // CMSG_LEN(sizeof(int)*n)
                if (!ctl || ctllen < need || need > sizeof(cmsg_out)) {
                    mflags |= 0x8;                       // MSG_CTRUNC
                    out_controllen = 0;                  // msg_controllen = 0
                    for (int k = 0; k < n; k++) {        // dropped: release in-flight refs
                        if (cm.passed_is_socket[k]) UnixSocket::Close(cm.passed_sd[k]);
                        if (cm.passed_dmabuf[k]) DriDev::DmabufUnref(cm.passed_dmabuf[k]);
                        if (cm.passed_file[k]) ScmDrop(cm.passed_file[k]);
                        if (cm.passed_shm_pin[k])   // a dropped memfd pass gives its pin back
                            LinuxSyscall::ShmUnpinPin(cm.passed_shm_slot[k], cm.passed_shm_pin[k]);
                    }
                } else {
                    int newfds[UnixSocket::UNIX_MAX_PASSED_FD];
                    int ninst = 0;
                    for (int k = 0; k < n; k++) {
                        int nf = AllocFd(lp);
                        if (nf < 0) {                    // fd table full; stop
                            for (int j = k; j < n; j++) {
                                if (cm.passed_is_socket[j]) UnixSocket::Close(cm.passed_sd[j]);
                                if (cm.passed_dmabuf[j]) DriDev::DmabufUnref(cm.passed_dmabuf[j]);
                                if (cm.passed_file[j]) ScmDrop(cm.passed_file[j]);
                                if (cm.passed_shm_pin[j])   // pass not installed: drop its pin
                                    LinuxSyscall::ShmUnpinPin(cm.passed_shm_slot[j], cm.passed_shm_pin[j]);
                            }
                            break;
                        }
                        fd_clear(&lp->fds[nf]);
                        if (cm.passed_dmabuf[k]) {
                            lp->fds[nf].type = LFD_DMABUF;          // adopts the in-flight reference
                            lp->fds[nf].backend_fd = cm.passed_dmabuf[k];
                            fd_set_path(&lp->fds[nf], "/dmabuf");
                        } else if (cm.passed_is_socket[k]) {
                            // alias the same refcounted global unix socket so a passed ipc channel carries data
                            // across processes. this is the firefox e10s channel handed to the fork server, where a
                            // /dev/null stand-in would leave the parent spinning on a reply.
                            lp->fds[nf].type = LFD_SOCKET;
                            LinuxFd as;                     // a pipe end stays one, with its direction
                            if (scm_adopt(cm.passed_file[k], &as)) lp->fds[nf] = as;
                            lp->fds[nf].open = false;
                            lp->fds[nf].backend_fd = cm.passed_sd[k];   // adopts the in-flight ref
                            if (false) {   // [scmRX] gated off
                                SerialLogger::Log("[scmRX] aliased sock sd="); SerialLogger::LogDec(cm.passed_sd[k]);
                                SerialLogger::Log(" -> fd="); SerialLogger::LogDec(nf);
                                SerialLogger::Log(" by pid="); SerialLogger::LogDec(lp ? (int)lp->pid : -1); SerialLogger::Log("\r\n");
                            }
                        } else if (cm.passed_shm_base[k]) {
                            // re-wrap the shared backing as a real memfd.
                            int slot = shm_alloc_slot();
                            if (slot >= 0) {
                                g_linux_shm[slot].base = (uint8_t*)(uintptr_t)cm.passed_shm_base[k];
                                g_linux_shm[slot].size = cm.passed_shm_size[k];
                                {   // the exact length lives in the sender's object, which our pin holds
                                    LinuxShmObj* so = shm_slot((int)cm.passed_shm_slot[k]);
                                    g_linux_shm[slot].len = so && so->base == g_linux_shm[slot].base ? so->len : cm.passed_shm_size[k];
                                }
                                g_linux_shm[slot].borrowed = true;   // the sender's object owns the backing
                                g_linux_shm[slot].src_slot = cm.passed_shm_slot[k];
                                g_linux_shm[slot].src_pin  = cm.passed_shm_pin[k];
                                lp->fds[nf].type = LFD_MEMFD;
                                lp->fds[nf].backend_fd = slot;
                                if (cm.passed_shm_ro[k]) lp->fds[nf].flags |= L_FD_MEM_RO;
                            } else {
                                lp->fds[nf].type = LFD_DEVNULL;
                                if (cm.passed_shm_pin[k])   // no slot to hold the wrapper: drop the pin
                                    LinuxSyscall::ShmUnpinPin(cm.passed_shm_slot[k], cm.passed_shm_pin[k]);
                            }
                        } else if (LinuxFd as; scm_adopt(cm.passed_file[k], &as)) {
                            as.open = false;                // published below
                            lp->fds[nf] = as;
                        } else {
                            // no backing was resolved here, so the slot is a null device that close can release.
                            lp->fds[nf].type = LFD_DEVNULL;
                        }
                        // MSG_CMSG_CLOEXEC (0x40000000): every fd installed from this message is close-on-exec.
                        // libwayland passes the flag in wl_os_recvmsg_cloexec so a received wl_shm pool fd
                        // cannot leak into a child across exec.
                        if (edx & 0x40000000u) lp->fds[nf].flags |= L_FD_CLOEXEC;
                        lp->fds[nf].open = true;
                        newfds[ninst++] = nf;
                    }
                    if (ninst == 0) {
                        mflags |= 0x8;                   // MSG_CTRUNC
                        out_controllen = 0;
                    } else {
                        uint64_t clen = 16 + (uint64_t)4 * ninst;
                        *(uint64_t*)(cmsg_out + 0)  = clen;   // cmsg_len
                        *(int*)(cmsg_out + 8)       = 1;      // cmsg_level SOL_SOCKET
                        *(int*)(cmsg_out + 12)      = 1;      // cmsg_type  SCM_RIGHTS
                        int* outfds = (int*)(cmsg_out + 16);
                        for (int k = 0; k < ninst; k++) outfds[k] = newfds[k];
                        cmsg_outlen = clen;
                        out_controllen = clen;           // msg_controllen written
                        if (ninst < cm.passed_fd_count) mflags |= 0x8;
                    }
                }
            } else {
                // nothing ancillary delivered: report zero control bytes.
                out_controllen = 0;
            }
            // SMAP: the scatter above wrote the payload; now publish the msghdr reply.
            if (UAccess::CopyToUser((uint64_t)(uintptr_t)(m + 48), &mflags, sizeof(mflags)) != 0) return -14;
            if (UAccess::CopyToUser((uint64_t)(uintptr_t)(m + 40), &out_controllen, sizeof(out_controllen)) != 0) return -14;
            if (cmsg_outlen && UAccess::CopyToUser((uint64_t)(uintptr_t)ctl, cmsg_out, cmsg_outlen) != 0) return -14;
            return got;
        }
        case LSYS_SHUTDOWN: {
            int fd = (int)ebx;
            LinuxProcess* lp = Current();
            if (Scheduler::TermCheck() && !lp) return -3;   // -ESRCH
            if (fd < 0 || fd >= LINUX_MAX_FDS) return -9;
            NetKlsGuard ng;
            if (elided_here() && !ls_net_fd(lp, fd)) ng.need();
            if (lp->fds[fd].type == LFD_NETLINK) return 0;
            if (lp->fds[fd].type == LFD_INET) {
                InetRef ir;   // keeps the bridge slot from being freed during the call.
                if (!fd_get_inet(lp, fd, &ir)) return -9;
                InetGuard ig{ir.sd};
                return LinuxNetBridge::Shutdown(ir.sd, (int)ecx);
            }
            if (lp->fds[fd].type != LFD_SOCKET) return -9;
            SockPin sp; if (!sp.get(lp, fd)) return -9;
            return UnixSocket::ShutdownStream(sp.sd, (int)ecx);
        }
        case LSYS_SETSOCKOPT: {
            // setsockopt(fd, level, optname, optval, optlen). we don't model
            // most options on the AF_UNIX backend, so accept the common ones
            // and return success rather than failing the caller. silently
            // ignoring an unknown option is also fine here - programs treat a
            // 0 return as "applied".
            int fd = (int)ebx;
            LinuxProcess* lp = Current();
            if (Scheduler::TermCheck() && !lp) return -3;   // -ESRCH
            if (fd < 0 || fd >= LINUX_MAX_FDS ||
                (lp->fds[fd].type != LFD_SOCKET &&
                 lp->fds[fd].type != LFD_INET &&
                 lp->fds[fd].type != LFD_NETLINK)) return -9;   // -EBADF
            if (lp->fds[fd].type == LFD_NETLINK) return 0;   // accept and ignore
            NetKlsGuard ng;
            if (elided_here() && !ls_net_fd(lp, fd)) ng.need();
            // reuseaddr, socket buffers, keepalive, reuseport and TCP_NODELAY are accepted and
            // ignored. the receive timeout is kept, while filters and multicast are not.
            const int level = (int)ecx, opt = (int)edx;
            if (level == 1 && opt == 2 && lp->fds[fd].type == LFD_INET) {   // SO_REUSEADDR
                int v = 0;
                if ((uint32_t)edi < sizeof(int)) return -22;
                if (UAccess::CopyFromUser(&v, esi, sizeof(v)) != 0) return -14;
                InetRef ir;
                if (!fd_get_inet(lp, fd, &ir)) return -9;
                InetGuard ig{ir.sd};
                return LinuxNetBridge::Setsockopt(ir.sd, 1, 2, &v, sizeof(v));
            }
            if (level == 1 && (opt == 20 || opt == 66)) {   // SO_RCVTIMEO (old and new layout are the same here)
                int64_t tv[2];
                if (UAccess::CopyFromUser(tv, esi, sizeof(tv)) != 0) return -14;
                if (tv[1] < 0 || tv[1] >= 1000000) return -33;   // -EDOM
                uint64_t ms = tv[0] < 0 ? 0 : tv[0] > 2000000 ? 2000000000ull : (uint64_t)tv[0] * 1000 + (uint64_t)(tv[1] + 999) / 1000;
                lp->fds[fd].seals = (uint32_t)ms;
                return 0;
            }
            if (level == 1 && (opt == 25)) return -1;                    // SO_BINDTODEVICE
            if (level == 1 && (opt == 26 || opt == 50)) return -92;      // SO_ATTACH_FILTER, SO_ATTACH_BPF
            if (level == 0 && (opt == 35 || opt == 36)) {   // IP_ADD / DROP_MEMBERSHIP
                uint32_t mreq[2];
                if ((uint32_t)edi < sizeof(mreq)) return -22;
                if (UAccess::CopyFromUser(mreq, esi, sizeof(mreq)) != 0) return -14;
                uint32_t g = __builtin_bswap32(mreq[0]);
                if ((g >> 28) != 0xE || lp->fds[fd].type != LFD_INET) return -22;
                if (opt == 35) return TCPStack::JoinGroup(g) ? 0 : -105;
                return TCPStack::LeaveGroup(g) ? 0 : -99;
            }
            if (level == 0 && opt == 34 && lp->fds[fd].type == LFD_INET && (uint32_t)edi >= 1) {   // IP_MULTICAST_LOOP
                uint8_t on = 1;
                if (UAccess::CopyFromUser(&on, esi, 1) != 0) return -14;
                LinuxNetBridge::SetMcastLoop(lp->fds[fd].backend_fd, on != 0);
                return 0;
            }
            if (level == 0 && opt == 39) return -19;      // source filtered multicast: not there
            if (level == 41 && opt == 26 && lp->fds[fd].type == LFD_INET) {   // IPV6_V6ONLY
                int on = 0;
                if ((uint32_t)edi < sizeof(on)) return -22;
                if (UAccess::CopyFromUser(&on, esi, sizeof(on)) != 0) return -14;
                InetRef ir;
                if (!fd_get_inet(lp, fd, &ir)) return -9;
                InetGuard ig{ir.sd};
                return LinuxNetBridge::SetV6Only(ir.sd, on != 0);
            }
            if (level == 41 && opt >= 20 && opt <= 21) return -92;   // no ipv6 multicast yet
            return 0;
        }
        case LSYS_GETSOCKOPT: {
            // getsockopt(fd, level, optname, optval*, optlen*). return sane
            // int values for the options programs probe after connect() so
            // non-blocking connect loops don't spin on a bogus SO_ERROR. write
            // the int into the user optval and 4 into the user optlen.
            int fd       = (int)ebx;
            int level    = (int)ecx;
            int optname  = (int)edx;
            int* optval  = (int*)(uintptr_t)esi;
            uint32_t* optlen = (uint32_t*)(uintptr_t)edi;
            LinuxProcess* lp = Current();
            if (Scheduler::TermCheck() && !lp) return -3;   // -ESRCH
            if (fd < 0 || fd >= LINUX_MAX_FDS ||
                (lp->fds[fd].type != LFD_SOCKET &&
                 lp->fds[fd].type != LFD_INET &&
                 lp->fds[fd].type != LFD_NETLINK)) return -9;   // -EBADF
            NetKlsGuard ng;   // SO_ERROR is what a non-blocking connect loop polls.
            if (elided_here() && !ls_net_fd(lp, fd)) ng.need();
            if (!optval || !optlen) return -14;              // -EFAULT
            // the optlen read is a declared user copy on BOTH the elided path and
            // the under-kls reverted path (kls.net=global / kls=global): a raw load
            // there runs with AC clear and is a SMAP fault.
            uint32_t olen = 0;
            if (UAccess::CopyFromUser(&olen, (uint64_t)(uintptr_t)optlen, sizeof(olen)) != 0) return -14;
            if (olen < sizeof(int)) return -22;           // -EINVAL
            bool is_inet = (lp->fds[fd].type == LFD_INET);
            int val = 0;
            // the bridge knows these for its own sockets
            if (is_inet && level == 1 && (optname == 2 || optname == 3 || optname == 30)) {
                InetRef ir;
                if (!fd_get_inet(lp, fd, &ir)) return -9;
                InetGuard ig{ir.sd};
                val = LinuxNetBridge::Option(ir.sd, optname);
                uint32_t ol = (uint32_t)sizeof(int);
                if (UAccess::CopyToUser((uint64_t)(uintptr_t)optval, &val, sizeof(val)) != 0) return -14;
                if (UAccess::CopyToUser((uint64_t)(uintptr_t)optlen, &ol, sizeof(ol)) != 0) return -14;
                return 0;
            }
            if (level == 41 && optname == 26 && is_inet) {   // IPV6_V6ONLY
                InetRef ir;
                if (!fd_get_inet(lp, fd, &ir)) return -9;
                InetGuard ig{ir.sd};
                val = LinuxNetBridge::IsV6Only(ir.sd);
            } else if (level == 1) {                 // SOL_SOCKET
                switch (optname) {
                    case 4: {                     // SO_ERROR: the non-blocking
                        // connect verdict: 0, ECONNREFUSED or ETIMEDOUT. the bridge slot is pinned while we
                        // probe it. close(2) of an inet fd takes kls, but this body runs without it, so the two
                        // can run at once and close could free the slot under us.
                        if (is_inet) {
                            InetRef ir;
                            if (!fd_get_inet(lp, fd, &ir)) return -9;
                            InetGuard ig{ir.sd};
                            val = LinuxNetBridge::SockError(ir.sd);
                        } else {
                            val = 0;
                        }
                        break;
                    }
                    case 3:  val = 1;     break;  // SO_TYPE   -> SOCK_STREAM
                    case 38: val = !is_inet ? 0 : 6; break;   // SO_PROTOCOL
                    case 39: val = is_inet ? 2 : 1; break;    // SO_DOMAIN
                    // peer label, groups and pidfd are not there: a 0 read as a pidfd
                    // made dbus libraries close their stdin
                    case 31: case 59: case 77: return -92;    // ENOPROTOOPT
                    case 7:                       // SO_SNDBUF
                    case 8:  val = 65536; break;  // SO_RCVBUF -> sane default
                    case 2:                       // SO_REUSEADDR
                    case 9:                       // SO_KEEPALIVE
                    case 15: val = 0;     break;  // SO_REUSEPORT (default off)
                    default: val = 0;     break;
                }
            } else if (level == 6) {          // IPPROTO_TCP
                // TCP_NODELAY(1) and friends: report default off.
                val = 0;
            } else {
                val = 0;
            }
            // write both back as declared user copies: with the mm locks reverted
            // (kls=global) an MmUserScope does not open AC, so a raw store would
            // fault; CopyToUser arms its own AC window on every path.
            uint32_t olen_out = (uint32_t)sizeof(int);
            if (UAccess::CopyToUser((uint64_t)(uintptr_t)optval, &val, sizeof(val)) != 0) return -14;
            if (UAccess::CopyToUser((uint64_t)(uintptr_t)optlen, &olen_out, sizeof(olen_out)) != 0) return -14;
            return 0;
        }
        case LSYS_GETSOCKNAME: {
            int fd = (int)ebx;
            uint8_t* sa = (uint8_t*)(uintptr_t)ecx;
            LinuxProcess* lp = Current();
            if (Scheduler::TermCheck() && !lp) return -3;   // -ESRCH
            if (!sa || fd < 0 || fd >= LINUX_MAX_FDS) return -9;
            NetKlsGuard ng;
            if (elided_here() && !ls_net_fd(lp, fd)) ng.need();
            const bool nkel = elided_here() && !ng.taken;
            if (lp->fds[fd].type == LFD_NETLINK) {
                uint8_t sn[12]; for (int i = 0; i < 12; i++) sn[i] = 0; sn[0] = 16;
                if (UAccess::CopyToUser((uint64_t)(uintptr_t)sa, sn, 12) != 0) return -14;
                if (edx) { uint32_t al = 12; if (UAccess::CopyToUser((uint64_t)(uintptr_t)edx, &al, 4) != 0) return -14; }
                return 0;
            }
            if (lp->fds[fd].type == LFD_INET) {
                LinuxSockaddrIn nsin = {};
                InetRef ir;   // the slot stays pinned until the call returns.
                if (!fd_get_inet(lp, fd, &ir)) return -9;
                InetGuard ig{ir.sd};
                if (LinuxNetBridge::Getsockname(ir.sd, &nsin) < 0) return -9;
                if (LinuxNetBridge::IsV6(ir.sd)) {
                    uint32_t lip = LinuxNetBridge::Ntohl(nsin.sin_addr);
                    LinuxSockaddrIn rsin = {};
                    if (LinuxNetBridge::Getpeername(ir.sd, &rsin) == 0 && IPv6Core::IsHandleRange(LinuxNetBridge::Ntohl(rsin.sin_addr))) {
                        // talking to an ipv6 host: our name is the address we send from
                        uint8_t b[28];
                        uint32_t full = inet_sa_out(ir.sd, lip, LinuxNetBridge::Ntohs(nsin.sin_port), b), room = 0;
                        IPv6::Addr src;
                        IPv6::SourceFor(LinuxNetBridge::Ntohl(rsin.sin_addr), &src);
                        memcpy(b + 8, src.b, 16);
                        if (!edx || UAccess::CopyFromUser(&room, (uint64_t)edx, sizeof(room)) != 0) return -14;
                        if (room > full) room = full;
                        if (UAccess::CopyToUser((uint64_t)(uintptr_t)sa, b, room) != 0 ||
                            UAccess::CopyToUser((uint64_t)edx, &full, sizeof(full)) != 0) return -14;
                        return 0;
                    }
                    return inet6_name_out(ir.sd, lip, LinuxNetBridge::Ntohs(nsin.sin_port), sa, (void*)(uintptr_t)edx);
                }
                uint32_t* alen = (uint32_t*)(uintptr_t)edx;
                if ((!user_dst_writable(lp->task, lp, (uint64_t)(uintptr_t)sa, 16) ||
                             (alen && !user_dst_writable(lp->task, lp, (uint64_t)(uintptr_t)alen, 4)))) return -14;
                { MmUserScope _um(lp->task ? lp->task->address_space : 0ull);
                  uint8_t ks[16]; const uint32_t kl = 16;
                  write_sin(ks, LinuxNetBridge::Ntohl(nsin.sin_addr),
                            LinuxNetBridge::Ntohs(nsin.sin_port));
                  if (!user_put(sa, ks, sizeof(ks)) || (alen && !user_put(alen, &kl, sizeof(kl)))) return -14; }
                return 0;
            }
            if (lp->fds[fd].type != LFD_SOCKET) return -9;
            SockPin sp; if (!sp.get(lp, fd)) return -9;
            return unix_name_out(lp, sp.sd, false, sa, (uintptr_t)edx);
        }
        case LSYS_GETPEERNAME: {
            int fd = (int)ebx;
            uint8_t* sa = (uint8_t*)(uintptr_t)ecx;
            LinuxProcess* lp = Current();
            if (Scheduler::TermCheck() && !lp) return -3;   // -ESRCH
            if (!sa || fd < 0 || fd >= LINUX_MAX_FDS) return -9;
            NetKlsGuard ng;
            if (elided_here() && !ls_net_fd(lp, fd)) ng.need();
            const bool nkel = elided_here() && !ng.taken;
            if (lp->fds[fd].type == LFD_INET) {
                LinuxSockaddrIn psin = {};
                InetRef ir;   // pinned for the length of this call.
                if (!fd_get_inet(lp, fd, &ir)) return -9;
                InetGuard ig{ir.sd};
                if (LinuxNetBridge::Getpeername(ir.sd, &psin) < 0)
                    return -107;                         // -ENOTCONN
                if (LinuxNetBridge::IsV6(ir.sd))
                    return inet6_name_out(ir.sd, LinuxNetBridge::Ntohl(psin.sin_addr), LinuxNetBridge::Ntohs(psin.sin_port), sa, (void*)(uintptr_t)edx);
                uint32_t* alen = (uint32_t*)(uintptr_t)edx;
                if ((!user_dst_writable(lp->task, lp, (uint64_t)(uintptr_t)sa, 16) ||
                             (alen && !user_dst_writable(lp->task, lp, (uint64_t)(uintptr_t)alen, 4)))) return -14;
                { MmUserScope _um(lp->task ? lp->task->address_space : 0ull);
                  uint8_t ks[16]; const uint32_t kl = 16;
                  write_sin(ks, LinuxNetBridge::Ntohl(psin.sin_addr),
                            LinuxNetBridge::Ntohs(psin.sin_port));
                  if (!user_put(sa, ks, sizeof(ks)) || (alen && !user_put(alen, &kl, sizeof(kl)))) return -14; }
                return 0;
            }
            if (lp->fds[fd].type != LFD_SOCKET) return -9;
            SockPin sp; if (!sp.get(lp, fd)) return -9;
            return unix_name_out(lp, sp.sd, true, sa, (uintptr_t)edx);
        }
        case LSYS_SOCKETPAIR: {
            (void)ebx; (void)edx;
            if (!esi) return -14;                  // sv: copied out through UAccess below (SMAP)
            int type = (int)ecx;
            UnixSocket::SockType st = UnixSocket::UNIX_SOCK_STREAM;
            if ((type & 0xFF) == 2) st = UnixSocket::UNIX_SOCK_DGRAM;
            else if ((type & 0xFF) == 5) st = UnixSocket::UNIX_SOCK_SEQPACKET;
            int sd0, sd1;
            if (UnixSocket::Pair(st, &sd0, &sd1) < 0)
                return -24;
            LinuxProcess* lp = Current();
            if (!lp && Scheduler::TermCheck()) { UnixSocket::Close(sd0); UnixSocket::Close(sd1); return -3; }   // -ESRCH
            // mark fd0 open before allocating fd1: AllocFd does not reserve, so both ends would get
            // the same fd and firefox's ipc server end would equal its child end.
            int fd0 = AllocFd(lp);
            if (fd0 < 0) { UnixSocket::Close(sd0); UnixSocket::Close(sd1); return -24; }
            fd_clear(&lp->fds[fd0]);
            lp->fds[fd0].type = LFD_SOCKET;
            lp->fds[fd0].backend_fd = sd0;
            lp->fds[fd0].open = true;
            int fd1 = AllocFd(lp);
            if (fd1 < 0) {
                lp->fds[fd0].open = false;
                UnixSocket::Close(sd0); UnixSocket::Close(sd1);
                return -24;
            }
            fd_clear(&lp->fds[fd1]);
            lp->fds[fd1].type = LFD_SOCKET;
            lp->fds[fd1].backend_fd = sd1;
            lp->fds[fd1].open = true;
            if (type & 0x800 /* SOCK_NONBLOCK */) {
                lp->fds[fd0].flags |= L_O_NONBLOCK;
                lp->fds[fd1].flags |= L_O_NONBLOCK;
            }
            if (type & 0x80000 /* SOCK_CLOEXEC */) {   // from our own fds, not a user re-read
                fd_mark_cloexec(lp, fd0);
                fd_mark_cloexec(lp, fd1);
            }
            int32_t sv2[2] = { fd0, fd1 };
            if (UAccess::CopyToUser(esi, sv2, sizeof(sv2)) != 0) {   // SMAP: declared copy-out
                lp->fds[fd0].open = false;
                lp->fds[fd1].open = false;
                UnixSocket::Close(sd0); UnixSocket::Close(sd1);
                return -14;
            }
            return 0;
        }

        //  x86_64 ABI completeness build-out
        //  these are routed here from the real amd64 numbers via the kNrMap
        //  in linux_syscall_x64.cpp. they return real values where the kernel
        //  has the state, a harmless 0 where a no-op is correct, and -ENOSYS
        //  (logged) only where the app genuinely cannot proceed.

        // Tier 1: io/transfer + sandbox plumbing
        // vmsplice(fd, iov, nr_segs, flags): we cannot share user pages into a
        // pipe, so report "consumed 0" which callers treat as a short splice and
        // fall back to write(). returning -ENOSYS would break gzip/coreutils that
        // probe vmsplice once then fall back.
        case LSYS_VMSPLICE:
            return 0;

        // openat2(dirfd, path, open_how*, size): open_how = { flags, mode,
        // resolve }. resolve flags (RESOLVE_NO_SYMLINKS etc.) are advisory here;
        // pull flags+mode out of the struct and route to open.
        case LSYS_OPENAT2: {
            // (dirfd, pathname, struct open_how*, size)
            uint64_t h[3];
            if (esi < sizeof(h)) return -22;
            if (!edx || UAccess::CopyFromUser(h, edx, sizeof(h)) != 0) return -14;
            if (h[2]) return -38;   // RESOLVE_BENEATH and friends are not enforced: callers check by hand
            return sys_open(ecx, (uint32_t)h[0], (uint32_t)h[1]);
        }

        // pidfd_open(pid, flags): hand back a real fd referring to the target.
        // we store the pid in offset so pidfd_send_signal/getfd can read it.
        case LSYS_PIDFD_OPEN_: {
            LinuxProcess* lp = Current();
            if (!lp) return -1;
            int fd = AllocFd(lp);
            if (fd < 0) return -24;
            fd_clear(&lp->fds[fd]);
            lp->fds[fd].type = LFD_DEVNULL;   // pid handle; tagged so epoll/waitid know it
            lp->fds[fd].offset = ebx;          // remember the target pid
            lp->fds[fd].seals = 0x50494446u;   // "PIDF"
            lp->fds[fd].flags = (uint32_t)(ecx & 0x800u);
            lp->fds[fd].open = true;
            return fd;
        }
        // pidfd_send_signal(pidfd, sig, info, flags): resolve the pidfd's stored
        // pid and post the signal to that linux process.
        case LSYS_PIDFD_SEND_SIG: {
            int pidfd = (int)ebx; int sig = (int)ecx;
            LinuxProcess* lp = Current();
            if (!lp || pidfd < 0 || pidfd >= LINUX_MAX_FDS || !lp->fds[pidfd].open)
                return -9;  // EBADF
            uint32_t pid = (uint32_t)lp->fds[pidfd].offset;
            for (int i = 0; i < LINUX_MAX_PROCS; i++)
                if (procs[i].active && procs[i].pid == pid) {
                    // the same question kill asks
                    if (&procs[i] != lp && procs[i].uid != lp->euid &&
                        !AdminGate::Authorize("kill process", "signal a process owned by another user")) return -1;
                    if (sig > 0 && sig < 64) sig_post(&procs[i], sig);
                    return 0;
                }
            return -3;  // ESRCH
        }

        // fanotify_init and fanotify_mark: accept the call shape and return an fd for init so
        // the group exists; marks are recorded but do nothing because there is no event
        // backend. callers that only watch keep working.
        case LSYS_FANOTIFY_INIT_:
        case LSYS_FANOTIFY_MARK_:
            return -38;

        // Tier 2: posix file/io
        // sync_file_range / posix_fadvise / readahead: advisory, the kernel has
        // no page cache to act on, so success-as-no-op is the correct contract.
        case LSYS_SYNC_FILE_RANGE:
        case LSYS_POSIX_FADVISE:
        case LSYS_READAHEAD:
            return 0;

        // dup3(oldfd, newfd, flags): like dup2 but with O_CLOEXEC in flags and an
        // error if oldfd==newfd. Dispatch applies the O_CLOEXEC bit afterwards.
        case LSYS_DUP3: {
            int oldfd = (int)ebx, newfd = (int)ecx;
            if (oldfd == newfd) return -22;  // EINVAL per dup3
            return sys_dup2(oldfd, newfd);
        }

        // epoll_pwait2(epfd, events, maxevents, timespec*, sigmask): same as
        // epoll_wait but the timeout is a timespec*. convert to ms and route.
        case LSYS_EPOLL_PWAIT2: {
            int timeout_ms = -1;
            if (esi) {   // timeout timespec* (null == block)
                int64_t ms = -1;
                int e = user_timespec_ms(esi, &ms);
                if (e) return e;
                timeout_ms = (int)ms;
            }
            return Dispatch(LSYS_EPOLL_WAIT, ebx, ecx, edx, (uint64_t)(int64_t)timeout_ms, 0);
        }

        // preadv, pwritev and the v2 forms seek to pos and run the scatter I/O, leaving
        // the fd offset alone. offsets past 2 GB fail cleanly instead of wrapping.
        case LSYS_PREADV:
        case LSYS_PREADV2: {
            int fd = (int)ebx; uintptr_t iov = (uintptr_t)ecx; uint64_t cnt = edx;
            int64_t pos = (int64_t)esi;
            if (pos < 0) return sys_readv(fd, iov, cnt);
            if (blkfd_of(Current(), fd)) return blkfd_piov(Current(), fd, iov, cnt, (uint64_t)pos, false);
            if (pos > 0x7FFFFFFFLL) return -75;   // -EOVERFLOW
            uint32_t old = sys_lseek(fd, 0, 1);
            sys_lseek(fd, (int32_t)pos, 0);
            int32_t r = sys_readv(fd, iov, cnt);
            sys_lseek(fd, (int32_t)old, 0);
            return r;
        }
        case LSYS_PWRITEV:
        case LSYS_PWRITEV2: {
            int fd = (int)ebx; uintptr_t iov = (uintptr_t)ecx; uint64_t cnt = edx;
            int64_t pos = (int64_t)esi;
            if (pos < 0) return sys_writev(fd, iov, cnt);
            if (blkfd_of(Current(), fd)) return blkfd_piov(Current(), fd, iov, cnt, (uint64_t)pos, true);
            if (pos > 0x7FFFFFFFLL) return -27;   // -EFBIG
            uint32_t old = sys_lseek(fd, 0, 1);
            sys_lseek(fd, (int32_t)pos, 0);
            int32_t r = sys_writev(fd, iov, cnt);
            sys_lseek(fd, (int32_t)old, 0);
            return r;
        }

        // Tier 3: scheduler / priority / capabilities
        // sched_setaffinity(pid, cpusetsize, mask): take the low byte of the user
        // mask and push it to the scheduler's per-task affinity bitmap.
        // getcpu(cpu, node, tcache): sched_getcpu() uses it; guests report the
        // executing cpu and node 0.
        case LSYS_GETCPU: {
            LinuxProcess* gp = Current();
            Process* gt = gp ? gp->task : nullptr;
            // NULL pointers are accepted as on linux; the others go through the
            // validated copy so a bad pointer is EFAULT, never a kernel write.
            uint32_t gv = (uint32_t)SMP::CpuIndex(), gn = 0;
            if (!gt) return -14;
            if (ebx && (!UAccess::AccessOk(ebx, 4) || UAccess::CopyToUser(ebx, &gv, 4) != 0)) return -14;
            if (ecx && (!UAccess::AccessOk(ecx, 4) || UAccess::CopyToUser(ecx, &gn, 4) != 0)) return -14;
            return 0;
        }
        case LSYS_SCHED_SETAFFINITY: {
            uint32_t pid = ebx;
            uint32_t size = ecx;
            if (!edx) return -14;   // EFAULT
            if (size == 0) return -22;   // EINVAL, as linux
            // copy the user mask in, clamped to the 8 cpus the field holds, instead of dereferencing
            // it: the sched=2 scan below reads no more than cpu 7, so 8 bytes are all used.
            uint8_t km[8];
            memset(km, 0, sizeof(km));
            if (UAccess::CopyFromUser(km, (uint64_t)edx, size < 8 ? size : 8) != 0) return -14;
            const uint8_t* mask = km;
            LinuxProcess* lp = Current();
            if (pid == 0 && lp && lp->task) pid = lp->task->pid;
            else if (pid) pid = task_pid_of_lpid(pid);
            uint8_t m = mask[0] ? mask[0] : 0x1;
            // sched=2: a mask covering every online cpu (the usual "undo a pin")
            // or one naming only cpus past 7 cannot fit the 8-bit field; store
            // 0xFF, which the sched=2 picker reads as "any cpu".
            if (Scheduler::ReportAllCpus()) {
                uint32_t n = SMP::CpuCount(), have = 0;
                // km holds 8 bytes: cap the scan with the copy, not the user size.
                for (uint32_t c = 0; c < n && c / 8 < size && c / 8 < sizeof(km); c++)
                    if ((mask[c / 8] >> (c % 8)) & 1u) have++;
                if (have == n || mask[0] == 0 || mask[0] == 0xFF) m = 0xFF;
                // cpu 0 is the kernel services cpu and runs no user task under sched=2, so a pin to it
                // alone would never run. the same holds for the service cpus (kurono.svccpu): only program
                // cpus count.
                uint8_t prog = 0;
                for (uint32_t c = 1; c < 8 && c < n; c++) if (!Scheduler::IsServiceCpu(c)) prog |= (uint8_t)(1u << c);
                if ((m & prog) == 0) m = 0xFF;
            }
            return Scheduler::SetAffinity(pid, m) == 0 ? 0 : -3;
        }
        // sched_getaffinity(pid, cpusetsize, mask): write the task's affinity
        // bitmap into the user mask; return the number of bytes written.
        case LSYS_SCHED_GETAFFINITY: {
            uint32_t pid = ebx; uint32_t size = ecx;
            if (!edx || size == 0) return -14;
            LinuxProcess* lp = Current();
            if (pid == 0 && lp && lp->task) pid = lp->task->pid;
            else if (pid) pid = task_pid_of_lpid(pid);
            uint8_t m = 0;
            if (Scheduler::GetAffinity(pid, &m) != 0) return -3;
            // N6: build the mask in a CLAMPED kernel buffer and copy that many
            // bytes out. the old loop ran `size` times with a user-controlled size
            // (up to TASK_SIZE) and wrote every byte. 128 bytes = CPU_SETSIZE
            // (1024 bits), what musl/glibc cpu_set_t callers pass.
            uint8_t km[128];
            memset(km, 0, sizeof(km));
            if (Scheduler::ReportAllCpus() && (m == 0 || m == 0xFF)) {
                // under sched=2 user tasks run on every online cpu, so this reports them. bit 0 is
                // left out because the bsp runs no user task.
                uint32_t n = SMP::CpuCount();
                for (uint32_t i = 0; i < (uint32_t)sizeof(km); i++) {
                    uint32_t lo = i * 8;
                    uint8_t b = 0;
                    for (uint32_t k = 0; k < 8; k++)
                        if (lo + k < n && lo + k != 0 && !Scheduler::IsServiceCpu(lo + k))
                            b |= (uint8_t)(1u << k);   // program cpus only (kurono.svccpu)
                    km[i] = b;
                }
            } else {
                if (m == 0) m = 0x1;
                km[0] = m;
            }
            uint32_t ncopy = size < (uint32_t)sizeof(km) ? size : (uint32_t)sizeof(km);
            if (UAccess::CopyToUser((uint64_t)edx, km, ncopy) != 0) return -14;
            return (int32_t)ncopy;   // bytes actually written = min(size, 128), as linux
        }
        // sched_getscheduler: report the task's class (0=NORMAL,1=FIFO,2=RR,
        // 5=IDLE). sched_setscheduler/setattr accept the policy onto the task.
        case LSYS_SCHED_GETSCHEDULER: {
            LinuxProcess* lp = Current();
            if (!lp || !lp->task) return 0;  // SCHED_NORMAL
            switch (lp->task->sched_class) {
                case 1: return 1;   // SCHED_FIFO
                case 2: return 2;   // SCHED_RR
                case 3: return 5;   // SCHED_IDLE
                default: return 0;  // SCHED_NORMAL
            }
        }
        case LSYS_SCHED_SETSCHEDULER: {
            int policy = (int)ecx;
            LinuxProcess* lp = Current();
            if (!lp || !lp->task) return 0;
            uint8_t cls = 0;
            if (policy == 1) cls = 1;        // SCHED_FIFO
            else if (policy == 2) cls = 2;   // SCHED_RR
            else if (policy == 5) cls = 3;   // SCHED_IDLE
            lp->task->sched_class = cls;
            return 0;
        }
        // sched_setattr/getattr: minimal - getattr fills sched_policy + sched_nice
        // from the task; setattr applies the policy. the struct is sched_attr.
        case LSYS_SCHED_SETATTR: {
            LinuxProcess* lp = Current();
            if (!lp || !lp->task || !ecx) return -14;
            uint32_t attr[2] = {0, 0};   // N6: copy size+sched_policy in, never deref user memory
            if (UAccess::CopyFromUser(attr, (uint64_t)ecx, sizeof(attr)) != 0) return -14;
            uint32_t policy = attr[1];  // size,sched_policy,...
            uint8_t cls = 0;
            if (policy == 1) cls = 1; else if (policy == 2) cls = 2; else if (policy == 5) cls = 3;
            lp->task->sched_class = cls;
            return 0;
        }
        case LSYS_SCHED_GETATTR: {
            LinuxProcess* lp = Current();
            uint32_t size = edx;
            if (!ecx || size < 48) return -22;
            // the user size is caller-controlled, so it is clamped first. the buffer is built in a
            // kernel copy and only that much is copied out, not a memset byte by byte up to TASK_SIZE.
            uint8_t ka[128];
            memset(ka, 0, sizeof(ka));
            uint32_t ncopy = size < (uint32_t)sizeof(ka) ? size : (uint32_t)sizeof(ka);
            uint32_t w0 = size, w1 = 0;   // sched_attr.size (the ORIGINAL size, as linux reports)
            int32_t nice = 0;
            if (lp && lp->task) {
                if (lp->task->sched_class == 1) w1 = 1;
                else if (lp->task->sched_class == 2) w1 = 2;
                else if (lp->task->sched_class == 3) w1 = 5;
                nice = lp->task->nice;                        // sched_nice (offset 20)
            }
            memcpy(ka + 0,  &w0, 4);   // sched_attr.size
            memcpy(ka + 4,  &w1, 4);   // sched_attr.sched_policy
            memcpy(ka + 20, &nice, 4); // sched_attr.sched_nice
            if (UAccess::CopyToUser((uint64_t)ecx, ka, ncopy) != 0) return -14;
            return 0;
        }
        // sched_setparam/getparam: only realtime classes carry a priority; we
        // store nothing extra, so getparam reports priority 0 and setparam ok.
        case LSYS_SCHED_SETPARAM:
            return 0;
        case LSYS_SCHED_GETPARAM: {
            // struct sched_param { int sched_priority; }: N6 copy-out.
            if (ecx) {
                int32_t prio = 0;
                if (UAccess::CopyToUser((uint64_t)ecx, &prio, 4) != 0) return -14;
            }
            return 0;
        }
        // sched_get_priority_max/min(policy): SCHED_FIFO/RR span 1..99, the other
        // classes are 0..0 - the values glibc/musl validate against.
        case LSYS_SCHED_GET_PRIORITY_MAX: {
            int policy = (int)ebx;
            return (policy == 1 || policy == 2) ? 99 : 0;
        }
        case LSYS_SCHED_GET_PRIORITY_MIN: {
            int policy = (int)ebx;
            return (policy == 1 || policy == 2) ? 1 : 0;
        }
        // sched_rr_get_interval(pid, timespec*): report the RR quantum (the PIT
        // timeslice, ~10ms) so RR apps size their loops sanely.
        case LSYS_SCHED_RR_GET_INTERVAL: {
            if (ecx) {   // N6: two int64s, copy-out. keeps the old -22 on a bad pointer
                int64_t ts[2] = { 0, 10 * 1000000 };   // 10ms
                if (UAccess::CopyToUser((uint64_t)ecx, ts, sizeof(ts)) != 0) return -22;
            }
            return 0;
        }
        // getpriority(which, who): nice is -20..19; getpriority returns it as the
        // already-biased value the kernel ABI uses (20 - nice). setpriority pushes
        // the requested nice onto the current task. PRIO_PROCESS only.
        case LSYS_GETPRIORITY: {
            LinuxProcess* lp = Current();
            int nice = (lp && lp->task) ? lp->task->nice : 0;
            return 20 - nice;  // kernel returns 20-nice so the value is non-negative
        }
        case LSYS_SETPRIORITY: {
            int prio = (int)edx;  // requested nice value
            LinuxProcess* lp = Current();
            if (lp && lp->task) {
                if (prio < -20) prio = -20; else if (prio > 19) prio = 19;
                lp->task->nice = prio;
            }
            return 0;
        }
        // ioprio_set/get(which, who[, ioprio]): no block-io scheduler classes, so
        // get reports the default best-effort class, set is accepted.
        case LSYS_IOPRIO_SET:
            return 0;
        case LSYS_IOPRIO_GET:
            return (2 << 13);  // IOPRIO_CLASS_BE << IOPRIO_CLASS_SHIFT, prio 0
        case LSYS_SCHED_YIELD: {
            // [yld] a firefox thread spinning on sched_yield never reaches its event
            // loop (invisible to [stk]/[pw]). dump its stack once after it clearly
            // spins, to catch the orphaned launch pump (fd 8).
            LinuxProcess* yp = Current();
            if (yp && yp->pid >= 100 && yp->pid < 140 && yp->task) {
                static int yc[140] = {0};
                static bool yd[140] = {false};
                if (++yc[yp->pid] >= 500 && !yd[yp->pid]) {
                    yd[yp->pid] = true;
                    Process* yt = yp->task;
                    SerialLogger::Log("[yld] === PID="); SerialLogger::LogDec(yp->pid);
                    SerialLogger::Log(" rip=");
                    SerialLogger::LogHex((uint32_t)(yt->user_frame.rip >> 32));
                    SerialLogger::Log(":"); SerialLogger::LogHex((uint32_t)(yt->user_frame.rip & 0xFFFFFFFFu));
                    SerialLogger::Log("\r\n");
                    for (int i = 0; i < 56; i++) {
                        uint64_t v = 0;
                        if (read_user_u64(yt, yt->user_frame.rsp + (uint64_t)i*8, &v) &&
                            v > 0x10000ULL && v < 0x800000000000ULL) {
                            SerialLogger::Log("[yld] +"); SerialLogger::LogDec(i*8);
                            SerialLogger::Log("=");
                            SerialLogger::LogHex((uint32_t)(v >> 32));
                            SerialLogger::Log(":"); SerialLogger::LogHex((uint32_t)(v & 0xFFFFFFFFu));
                            SerialLogger::Log("\r\n");
                        }
                    }
                }
            }
            // sched_yield must actually hand the cpu to a READY SIBLING user thread.
            // Schedule() reschedules only kernel procs: switch to a user sibling here
            Process* yt2 = Scheduler::GetCurrentProcess();
            if (yt2 && current_syscall_frame) {
                current_syscall_frame->rax = 0;                 // resume value of sched_yield
                // [YRET] save-side fingerprint: the qword at [user rsp+8] is the yield-return
                // address the caller's CALL just pushed. record value, backing phys and seq;
                // LoadUserFrame re-verifies at the paired resume. page-walk read only.
                {
                    uint64_t yva = current_syscall_frame->rsp + 8;
                    uint64_t yv  = 0;
                    if (read_user_u64(yt2, yva, &yv)) {
                        yt2->yret_va   = yva;
                        yt2->yret_val  = yv;
                        yt2->yret_phys = KernelVMM::QueryMappingInAddressSpace(
                            yt2->address_space, yva & ~0xFFFULL);
                        yt2->yret_seq  = yt2->save_seq + 1;   // the seq SaveUserFrame is about to stamp
                    } else {
                        yt2->yret_seq = 0;   // unreadable: disarm this cycle
                    }
                }
                Scheduler::SaveUserFrame(yt2, current_syscall_frame, 7);   // site 7 = sched_yield
                // debug trap. it write-protects the fingerprint page across the park, so a writer on
                // another thread is caught. g_yprot_trap=1 enables it.
                if (g_yprot_trap && yt2->yret_seq && Scheduler::YProtArm(yt2))
                    SMP::BroadcastTlbFlush();
                if (switch_to_ready_user(current_syscall_frame)) return 0;
                if (yt2->yprot_armed) {   // no sibling: we keep running - disarm
                    Scheduler::YProtDisarm(yt2);
                    SMP::BroadcastTlbFlush();
                }
            }
            // no sibling: just pump the ui, nothing that only moves the current pointer
            pump_ui_throttled();
            return 0;
        }
        // capget/capset: report an empty (no-capabilities) set for capget and
        // accept capset. the v3 header is { version, pid }; data is two
        // __user_cap_data{ effective, permitted, inheritable }.
        case LSYS_CAPGET: {
            // hdr is {version, pid}; an unknown version is answered with the one we speak
            uint32_t hdr[2];
            if (!ebx || UAccess::CopyFromUser(hdr, ebx, sizeof(hdr)) != 0) return -14;
            uint32_t bytes = hdr[0] == 0x19980330u ? 12u : (hdr[0] == 0x20071026u || hdr[0] == 0x20080522u) ? 24u : 0u;
            if (!bytes) {
                uint32_t v3 = 0x20080522u;
                if (UAccess::CopyToUser(ebx, &v3, 4) != 0) return -14;
                return ecx ? -22 : 0;
            }
            uint32_t none[6] = {0};
            if (ecx && UAccess::CopyToUser(ecx, none, bytes) != 0) return -14;
            return 0;
        }
        case LSYS_CAPSET: {
            // nobody holds capabilities here: dropping them is fine, asking for one is not
            uint32_t hdr[2], d[6] = {0};
            if (!ebx || !ecx || UAccess::CopyFromUser(hdr, ebx, sizeof(hdr)) != 0) return -14;
            uint32_t bytes = hdr[0] == 0x19980330u ? 12u : 24u;
            if (UAccess::CopyFromUser(d, ecx, bytes) != 0) return -14;
            for (int i = 0; i < 6; i++) if (d[i]) return -1;
            return 0;
        }
        case LSYS_PERSONALITY:
            return plim::personality(Current(), (uint32_t)ebx);

        // Tier 4: filesystem at-family + xattr
        // linkat(olddirfd, old, newdirfd, new, flags): a real second name on a mounted
        // volume. kvfs has no hardlinks, so there
        // copy the source to the destination path (AT_FDCWD only).
        case LSYS_LINKAT: {
            const char* oldp = (const char*)(uintptr_t)ecx;
            const char* newp = (const char*)(uintptr_t)esi;
            if (!oldp || !newp) return -14;
            LinuxProcess* lp = Current();
            PathBuf ro, rn;
            if (!ro.ok() || !rn.ok()) return -12;
            { int rr = ResolvePath(oldp, ro, KVFS_MAX_PATH, lp); if (rr < 0) return rr; }
            { int rr = ResolvePath(newp, rn, KVFS_MAX_PATH, lp); if (rr < 0) return rr; }
            KMountPath mpo, mpn;
            if (MountTable::Any()) {
                int a = MountTable::Resolve(ro, false, &mpo);
                if (a < 0) return a;
                if (sys_path_set(ro, KVFS_MAX_PATH, mpo.full) < 0) return -36;
                int b = MountTable::Resolve(rn, false, &mpn);
                if (b < 0) return b;
                if (sys_path_set(rn, KVFS_MAX_PATH, mpn.full) < 0) return -36;
            }
            // a second name must not open a protected file to a program that may not write it
            if (AdminGate::PathNeedsElevation(ro) &&
                !AdminGate::AuthorizePathWrite(ro, "link")) return -1;
            if (AdminGate::PathNeedsElevation(rn) &&
                !AdminGate::AuthorizePathWrite(rn, "link")) return -1;
            if (mpo.hit || mpn.hit) {
                if (!(mpo.hit && mpn.hit) || mpo.entry_id != mpn.entry_id) return -18;   // EXDEV
                return MountTable::VolLink(mpn.m, mpo.rest, mpn.rest);
            }
            // a real second name. link never replaces: lock-file schemes rely on
            // EEXIST to tell who won.
            if (Ext4::IsMounted() && !KVFS::Exists(ro) && Ext4::Exists(ro)) {
                int er = Ext4::Link(ro, rn);
                return er == 0 ? 0 : er;
            }
            const int lr = KVFS::Link(ro, rn, (edi & 0x400) != 0);   // AT_SYMLINK_FOLLOW
            if (lr == KVFS_OK) return 0;
            if (lr == KVFS_ERR_EXISTS) return -17;
            if (lr == KVFS_ERR_PERM) return -1;
            if (lr == KVFS_ERR_NOT_DIR) return -20;
            if (lr == KVFS_ERR_NO_MEM) return -12;
            if (lr == KVFS_ERR_FULL) return -28;
            return -2;
        }
        // symlinkat(target, newdirfd, linkpath): create a real kvfs symlink.
        case LSYS_SYMLINKAT: {
            const char* target = (const char*)(uintptr_t)ebx;
            const char* linkp  = (const char*)(uintptr_t)edx;
            if (!target || !linkp) return -14;
            LinuxProcess* lp = Current();
            PathBuf rl;
            if (!rl.ok()) return -12;
            { int rr = ResolvePath(linkp, rl, KVFS_MAX_PATH, lp); if (rr < 0) return rr; }
            KMountPath mplink;
            bool link_on_mount = false;
            if (MountTable::Any()) {
                int mr = MountTable::Resolve(rl, false, &mplink);
                if (mr < 0) return mr;
                if (sys_path_set(rl, KVFS_MAX_PATH, mplink.full) < 0) return -36;
                link_on_mount = mplink.hit;
            }
            if (AdminGate::PathNeedsElevation(rl) &&
                !AdminGate::AuthorizePathWrite(rl, "symlink")) return -1;
            // an absolute target names a LINUX path (/tmp/c is /system/tmp/c in
            // the kvfs): store the kvfs path so the link resolves, readlink maps
            // it back. relative targets stay as written
            // SMAP: target is user memory; everything below (the '/' test, the
            // relative-target store, KVFS::Symlink) must see a kernel copy.
            PathBuf ktarget(4097), kt;
            if (!ktarget.ok() || !kt.ok()) return -12;
            int64_t ktn = UAccess::StrNCopyFromUser(ktarget, (uint64_t)(uintptr_t)target, ktarget.cap);
            if (ktn < 0) return -14;
            if (ktn >= KVFS_MAX_PATH) return -36;
            const char* store = ktarget;
            if (ktarget[0] == '/' && !g_symlink_old) {
                int rr = ResolvePath(ktarget, kt, KVFS_MAX_PATH, lp);
                if (rr < 0) return rr;
                store = kt;
            }
            if (link_on_mount) {
                int sr = MountTable::VolSymlink(mplink.m, store, mplink.rest);
                if (sr == 0) return 0;
                return sr < -1 ? sr : -2;
            }
            if (KVFS::Symlink(rl, store) != 0) return -2;
            if (lp) KVFS::Chown(rl, (uint16_t)lp->euid, (uint16_t)lp->egid);   // creator owns the symlink
            return 0;
        }
        // chmod(path, mode) / fchmod(fd, mode): KVFS keeps the mode on the node;
            // a mounted file stores it through Ext4Vol::SetMeta.
        case LSYS_CHMOD: {
            const char* path = (const char*)(uintptr_t)ebx;
            if (!path) return -14;
            PathBuf rp; KMountPath mp;
            if (!rp.ok()) return -12;
            int mr = meta_path(path, true, &mp, rp, KVFS_MAX_PATH);
            if (mr < 0) return mr;
            if (!AdminGate::AuthorizePathWrite(rp, "chmod")) return -1;
            InoAttribOnExit ino_attr(rp);
            if (mr > 0)
                return MountTable::VolSetMeta(mp.m, mp.rest, (int32_t)(ecx & 07777),
                                              -1, -1, -1, -1);
            if (Ext4::IsMounted() && !KVFS::Exists(rp))
                return Ext4::SetMeta(rp, (int32_t)(ecx & 07777), -1, -1, -1, -1);
            return KVFS::Chmod(rp, (uint16_t)(ecx & 07777)) == 0 ? 0 : -2;
        }
        case LSYS_FCHMOD: {
            LinuxProcess* lp = Current();
            int fd = (int)ebx;
            if (!lp || fd < 0 || fd >= LINUX_MAX_FDS || !lp->fds[fd].open) return -9;
            LinuxFd* lf = &lp->fds[fd];
            if (!fd_path(lf)[0]) return 0;   // pipes, sockets, ttys: nothing to record
            PathBuf rp; KMountPath mp;
            if (!rp.ok()) return -12;
            int mr = meta_path(fd_path(lf), true, &mp, rp, KVFS_MAX_PATH);
            if (mr < 0) return mr;
            if (!AdminGate::AuthorizePathWrite(rp, "fchmod")) return -1;
            InoAttribOnExit ino_attr(rp);   // IN_ATTRIB once the change is made
            if (mr > 0)
                return MountTable::VolSetMeta(mp.m, mp.rest, (int32_t)(ecx & 07777),
                                              -1, -1, -1, -1);
            if (lf->type == LFD_EXT4)
                return Ext4::SetMeta(rp, (int32_t)(ecx & 07777), -1, -1, -1, -1);
            if (lf->type != LFD_KVFS) return 0;
            KVFS::Chmod(rp, (uint16_t)(ecx & 07777));
            return 0;
        }
        // chown/lchown(path, uid, gid): KVFS ownership is path-based; a mounted
        // file stores uid/gid through Ext4Vol::SetMeta.
        case LSYS_CHOWN_PATH: {
            const char* path = (const char*)(uintptr_t)ebx;
            if (!path) return -14;
            PathBuf rp; KMountPath mp;
            if (!rp.ok()) return -12;
            int mr = meta_path(path, true, &mp, rp, KVFS_MAX_PATH);
            if (mr < 0) return mr;
            if (!AdminGate::AuthorizePathWrite(rp, "chown")) return -1;
            InoAttribOnExit ino_attr(rp);   // IN_ATTRIB once the change is made
            int64_t uid = ((uint32_t)ecx == 0xFFFFFFFFu) ? -1 : (int64_t)(uint32_t)ecx;
            int64_t gid = ((uint32_t)edx == 0xFFFFFFFFu) ? -1 : (int64_t)(uint32_t)edx;
            if (mr > 0) return MountTable::VolSetMeta(mp.m, mp.rest, -1, uid, gid, -1, -1);
            if (Ext4::IsMounted() && !KVFS::Exists(rp))
                return Ext4::SetMeta(rp, -1, uid, gid, -1, -1);
            if (!KVFS::Exists(rp)) return -2;
            if (uid >= 0 && gid >= 0) KVFS::Chown(rp, (uint16_t)uid, (uint16_t)gid);
            return 0;
        }
        // fchown(fd, uid, gid): the same on the open file's path.
        case LSYS_FCHOWN: {
            LinuxProcess* lp = Current();
            int fd = (int)ebx;
            if (!lp || fd < 0 || fd >= LINUX_MAX_FDS || !lp->fds[fd].open) return -9;
            LinuxFd* lf = &lp->fds[fd];
            if (!fd_path(lf)[0]) return 0;
            PathBuf rp; KMountPath mp;
            if (!rp.ok()) return -12;
            int mr = meta_path(fd_path(lf), true, &mp, rp, KVFS_MAX_PATH);
            if (mr < 0) return mr;
            if (!AdminGate::AuthorizePathWrite(rp, "fchown")) return -1;
            InoAttribOnExit ino_attr(rp);   // IN_ATTRIB once the change is made
            int64_t uid = ((uint32_t)ecx == 0xFFFFFFFFu) ? -1 : (int64_t)(uint32_t)ecx;
            int64_t gid = ((uint32_t)edx == 0xFFFFFFFFu) ? -1 : (int64_t)(uint32_t)edx;
            if (mr > 0) return MountTable::VolSetMeta(mp.m, mp.rest, -1, uid, gid, -1, -1);
            if (lf->type == LFD_EXT4)
                return Ext4::SetMeta(rp, -1, uid, gid, -1, -1);
            if (lf->type == LFD_KVFS && uid >= 0 && gid >= 0)
                KVFS::Chown(rp, (uint16_t)uid, (uint16_t)gid);
            return 0;
        }
        // fchmodat(dirfd, path, mode, flags): resolve + chmod through kvfs or the mount.
        case LSYS_FCHMODAT: {
            const char* path = (const char*)(uintptr_t)ecx;
            uint32_t mode = edx;
            if (!path) return -14;
            PathBuf rp; KMountPath mp;
            if (!rp.ok()) return -12;
            int mr = meta_path(path, true, &mp, rp, KVFS_MAX_PATH);
            if (mr < 0) return mr;
            if (!AdminGate::AuthorizePathWrite(rp, "chmod")) return -1;   // chmod asks too
            InoAttribOnExit ino_attr(rp);   // IN_ATTRIB once the change is made
            if (mr > 0)
                return MountTable::VolSetMeta(mp.m, mp.rest, (int32_t)(mode & 07777),
                                              -1, -1, -1, -1);
            if (Ext4::IsMounted() && !KVFS::Exists(rp))
                return Ext4::SetMeta(rp, (int32_t)(mode & 07777), -1, -1, -1, -1);
            return KVFS::Chmod(rp, (uint16_t)(mode & 07777)) == 0 ? 0 : -2;
        }
        // faccessat / faccessat2(dirfd, path, mode[, flags]): existence + perm
        // check via the path-based access handler (dirfd AT_FDCWD assumed).
        case LSYS_FACCESSAT:
            return sys_access(ecx, edx, 0);                    // the 3-argument form has no flags
        case LSYS_FACCESSAT2:
            return sys_access(ecx, edx, (uint32_t)esi, (int)ebx);
        // utimensat(dirfd, path, times[2], flags) / futimesat(dirfd, path,
        // times[2]): touch the node's accessed/modified stamps. a null path with
        // utimensat means "the dirfd itself" which we cannot stat, so accept.
        case LSYS_UTIMENSAT: {
            // utimensat(dirfd, path, times[2], flags) and futimens (path NULL: the
            // fd itself). the given times are used now (tar/cp -p restore mtimes);
            // NULL times or UTIME_NOW are wall-clock now.  A mounted file stores
            // atime/mtime through Ext4Vol::SetMeta.
            const char* path = (const char*)(uintptr_t)ecx;
            LinuxProcess* lp = Current();
            PathBuf rp;
            PathBuf fdbuf;
            if (!rp.ok() || !fdbuf.ok()) return -12;
            const char* src = nullptr;
            if (!path) {
                int fd = (int)ebx;
                if (!lp || fd < 0 || fd >= LINUX_MAX_FDS) return 0;
                SpinLockGuard fg(fdt_hdr(lp->fds)->lock);
                LinuxFd* tf = &lp->fds[fd];
                if (!tf->open || !fd_path(tf)[0]) return 0;
                if (!path_copy(fdbuf, fdbuf.cap, fd_path(tf))) return -36;
                src = fdbuf;
            } else {
                src = path;
            }
            uint32_t now = (uint32_t)(TimeManager::RealtimeBaseSeconds() + Timer::GetRealMs64() / 1000);
            uint32_t at = now, mt = now;
            bool skip_a = false, skip_m = false;
            if (edx) {
                struct TS { int64_t sec; int64_t nsec; } ts[2];
                if (UAccess::CopyFromUser(ts, edx, sizeof(ts)) != 0) return -14;
                const int64_t U_NOW = (1 << 30) - 1, U_OMIT = (1 << 30) - 2;
                if (ts[0].nsec == U_OMIT) skip_a = true; else if (ts[0].nsec != U_NOW) at = (uint32_t)ts[0].sec;
                if (ts[1].nsec == U_OMIT) skip_m = true; else if (ts[1].nsec != U_NOW) mt = (uint32_t)ts[1].sec;
            }
            KMountPath mp;
            int mr = meta_path(src, true, &mp, rp, KVFS_MAX_PATH);
            if (mr < 0) return mr;
            if (!AdminGate::AuthorizePathWrite(rp, "utimensat")) return -1;
            InoAttribOnExit ino_attr(rp);   // IN_ATTRIB once the change is made
            if (mr > 0) {
                return MountTable::VolSetMeta(mp.m, mp.rest, -1, -1, -1,
                                              skip_a ? -1 : (int64_t)at,
                                              skip_m ? -1 : (int64_t)mt);
            }
            if (Ext4::IsMounted() && !KVFS::Exists(rp)) {
                return Ext4::SetMeta(rp, -1, -1, -1,
                                     skip_a ? -1 : (int64_t)at,
                                     skip_m ? -1 : (int64_t)mt);
            }
            KVFSNode* n = KVFS::Resolve(rp);
            if (!n) return path ? -2 : 0;
            if (!skip_a) n->accessed = at;
            if (!skip_m) n->modified = mt;
            return 0;
        }
        case LSYS_UTIME:       // utime(path, struct utimbuf*)
        case LSYS_UTIMES:      // utimes(path, struct timeval[2])
        case LSYS_FUTIMESAT: { // futimesat(dirfd, path, struct timeval[2])
            const bool at_form = eax == LSYS_FUTIMESAT;
            const uint64_t up = at_form ? ecx : ebx, ut = at_form ? edx : ecx;
            int64_t at = (int64_t)(TimeManager::RealtimeBaseSeconds() + Timer::GetRealMs64() / 1000), mt = at;
            if (ut) {
                int64_t v[4];
                const uint64_t n = eax == LSYS_UTIME ? 16 : 32;
                if (UAccess::CopyFromUser(v, ut, n) != 0) return -14;
                if (eax != LSYS_UTIME && (v[1] < 0 || v[1] >= 1000000 || v[3] < 0 || v[3] >= 1000000)) return -22;
                at = v[0]; mt = eax == LSYS_UTIME ? v[1] : v[2];
            }
            if (!up) return -14;
            return set_times((const char*)(uintptr_t)up, at, mt);
        }
        // mount/umount2/swapon/swapoff/quotactl: mount(2) of ext4 adds a mount-table
        // entry over the already-mounted legacy volume (test path); everything else
        // keeps the old no-op shape.
        case LSYS_MOUNT: {
            // only ext4 folders of the data volume mount through here. the rest used to
            // return 0 and mount nothing.
            if (esi & (4096u | 32u | 8192u)) return -1;          // MS_BIND, REMOUNT, MOVE
            if (!ecx || !edx) return -14;
            char fst[32];
            PathBuf tgt(4097), data(4097);
            if (!tgt.ok() || !data.ok()) return -12;
            if (UAccess::StrNCopyFromUser(fst, edx, (int)sizeof(fst)) < 0) return -14;
            int64_t tn = UAccess::StrNCopyFromUser(tgt, ecx, tgt.cap);
            if (tn < 0) return -14;
            if (tn >= KVFS_MAX_PATH) return -36;
            if (ls_seq(fst, "proc") || ls_seq(fst, "sysfs") || ls_seq(fst, "devtmpfs") || ls_seq(fst, "devpts"))
                return -16;   // already mounted
            if (!ls_starts(fst, "ext4")) return -19;
            if (!MountTable::Enabled() || !Ext4::IsMounted()) return -2;
            if (edi) {
                int64_t dn = UAccess::StrNCopyFromUser(data, edi, data.cap);
                if (dn < 0) return -14;
                if (dn >= KVFS_MAX_PATH) return -36;
            } else data[0] = 0;
            LinuxProcess* lp = Current();
            PathBuf kres;
            if (!kres.ok()) return -12;
            int rr = ResolvePath(tgt, kres, KVFS_MAX_PATH, lp);
            if (rr < 0) return rr;
            // a mount hides what is under it: over a system folder it is a write there
            if (AdminGate::PathNeedsElevation(kres) && !AdminGate::AuthorizePathWrite(kres, "mount")) return -1;
            uint8_t mflags = KM_KURONO;
            if (esi & 1) mflags |= KM_RO;       // MS_RDONLY
            if (esi & 8) mflags |= KM_NOEXEC;   // MS_NOEXEC
            int r = MountTable::Add(kres, nullptr, data[0] ? data : "/", mflags);
            return r == 0 ? 0 : r;
        }
        case LSYS_UMOUNT2: {
            if (!ebx) return -14;
            if (!MountTable::Enabled()) return -22;
            PathBuf tgt(4097);
            if (!tgt.ok()) return -12;
            int64_t tn = UAccess::StrNCopyFromUser(tgt, ebx, tgt.cap);
            if (tn < 0) return -14;
            if (tn >= KVFS_MAX_PATH) return -36;
            LinuxProcess* lp = Current();
            PathBuf kres;
            if (!kres.ok()) return -12;
            int rr = ResolvePath(tgt, kres, KVFS_MAX_PATH, lp);
            if (rr < 0) return rr;
            if (AdminGate::PathNeedsElevation(kres) && !AdminGate::AuthorizePathWrite(kres, "unmount")) return -1;
            int r = MountTable::Remove(kres);
            if (r == -2) return -22;   // not a mount
            return r == 0 ? 0 : r;
        }
        case LSYS_SWAPON:
        case LSYS_SWAPOFF:
            return -1;
        case LSYS_QUOTACTL:
            return -38;

        // xattr family - kvfs has no extended-attribute store. POSIX lets a fs
        // report "not supported" via ENOTSUP for set, and getxattr returns
        // -ENODATA when the named attr is absent (which is always here). these
        // are the values glibc/coreutils/ls expect and silently tolerate; they
        // are NOT fatal -ENOSYS.
        case LSYS_SETXATTR:
        case LSYS_LSETXATTR:
        case LSYS_FSETXATTR:
            return -95;   // -EOPNOTSUPP
        case LSYS_GETXATTR:
        case LSYS_LGETXATTR:
        case LSYS_FGETXATTR:
            return -61;   // -ENODATA
        case LSYS_LISTXATTR:
        case LSYS_LLISTXATTR:
        case LSYS_FLISTXATTR:
            return 0;     // zero-length attribute-name list
        case LSYS_REMOVEXATTR:
        case LSYS_LREMOVEXATTR:
        case LSYS_FREMOVEXATTR:
            return -61;   // -ENODATA

        // Tier 5: networking multi-message
        // sendmmsg/recvmmsg(fd, mmsghdr*, vlen, flags[, timeout]): loop the
        // single-message handler over the array and set each msg_len.
        case LSYS_SENDMMSG:
        case LSYS_RECVMMSG: {
            int fd = (int)ebx;
            uint8_t* mmsg = (uint8_t*)(uintptr_t)ecx;  // struct mmsghdr[]
            uint32_t vlen = edx; uint32_t flags = esi;
            if (!mmsg || vlen == 0) return -14;
            // struct mmsghdr = { struct msghdr msg_hdr; unsigned msg_len; }.
            // x86_64 msghdr is 56 bytes, so mmsghdr stride is 64 (4-byte msg_len
            // + 4 pad). we forward msg_hdr to the scalar sendmsg/recvmsg.
            const uint32_t MSGHDR_SZ = 56, MMSG_STRIDE = 64;
            uint32_t done = 0;
            for (uint32_t i = 0; i < vlen; i++) {
                uint8_t* slot = mmsg + (uint64_t)i * MMSG_STRIDE;
                uint64_t hdr = (uint64_t)(uintptr_t)slot;
                // never park inside the loop: the restart would re-issue recvmsg, not recvmmsg.
                int64_t r = (eax == LSYS_SENDMMSG)
                    ? Dispatch(LSYS_SENDMSG, (uint64_t)fd, hdr, flags, 0, 0)
                    : Dispatch(LSYS_RECVMSG, (uint64_t)fd, hdr, flags | 0x40u, 0, 0);
                if (r < 0) { if (done == 0) return (int32_t)r; break; }
                uint32_t msg_len = (uint32_t)r;
                if (UAccess::CopyToUser((uint64_t)(uintptr_t)(slot + MSGHDR_SZ), &msg_len, sizeof(msg_len)) != 0) return -14;   // SMAP: msg_len
                done++;
            }
            return (int32_t)done;
        }

        // Tier 6: memory
        // mremap(old, oldsz, newsz, flags, newaddr): only shrink-in-place and
        // grow-when-it-fits are honoured cheaply; otherwise we map a fresh region
        // and copy. MREMAP_MAYMOVE (bit1) gates the move. shrink/same is a no-op
        // that returns the same address.
        case LSYS_MREMAP: {
            uintptr_t old_addr = (uintptr_t)ebx;
            uint64_t  old_sz   = ecx;
            uint64_t  new_sz   = edx;
            uint32_t  flags    = (uint32_t)esi;
            // a broker mapping is not the container's to move or copy.
            {
                LinuxProcess* lp0 = Current();
                Process* tk0 = lp0 ? lp0->task : nullptr;
                if (tk0 && old_sz &&
                    broker_map_overlap(tk0->address_space, old_addr, old_sz))
                    return -13;   // eacces
            }
            VmOriginGuard _vmo(KernelVMM::VMO_MREMAP);
            // a disabled probe that logs the mremap address and flags, to follow the musl stack-probe walk.
            { static uint64_t s_mr=0; if(false && ((++s_mr)&0x3F)==0){ LinuxProcess* _l=Current(); Process* _t=_l?_l->task:nullptr; SerialLogger::Log("[mremap] n="); SerialLogger::LogHex(s_mr); SerialLogger::Log(" addr="); SerialLogger::LogHex((uint64_t)old_addr); SerialLogger::Log(" fl="); SerialLogger::LogHex(flags); SerialLogger::Log(" o="); SerialLogger::LogHex(old_sz); SerialLogger::Log(" stktop="); SerialLogger::LogHex(_t?_t->user_stack_top:0); SerialLogger::Log("\r\n"); } }  // gated off
            if (new_sz == 0 || (old_addr & (PAGE_SIZE - 1))) return -22;
            if (!UAccess::AccessOk(old_addr, old_sz)) return -14;   // the copy below read from it unchecked
            if (new_sz <= old_sz) {
                // the tail goes back, as on linux: a shrinking realloc kept it mapped for good
                const uint64_t oe = (old_sz + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
                const uint64_t ne = (new_sz + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
                if (ne < oe) sys_munmap(old_addr + ne, oe - ne);
                return (int64_t)old_addr;
            }
            if (!plim::as_allows(Current(), new_sz - old_sz)) return -12;   // RLIMIT_AS
            const uint32_t MREMAP_MAYMOVE = 1;
            if (!(flags & MREMAP_MAYMOVE)) {
                // musl's pthread_getattr_np probes the stack by mremap walking down one page at a
                // time. a mapped page must give ENOMEM, and an unmapped one past the bottom EFAULT.
                LinuxProcess* lp = Current();
                Process* tk = lp ? lp->task : nullptr;
                uint64_t stk_top = tk ? tk->user_stack_top : 0;
                if (stk_top) {
                    // the probe must end at the real stack bottom, not in kurono's low memory, which
                    // sized the stack to about 1 GB. ENOMEM inside the 8 MB stack and EFAULT past it do that.
                    uint64_t stk_base = ((stk_top + PAGE_SIZE) & ~(uint64_t)(PAGE_SIZE - 1)) - (8ULL * 1024 * 1024);
                    return (old_addr < stk_base) ? -14 : -12;
                }
                // without task info, returning ENOMEM makes musl's getattr_np walk spin forever.
                // fall back to the fixed main stack at 0x40200000.
                {
                    uint64_t stk_base_default = 0x40200000ULL - (8ULL * 1024 * 1024);
                    return (old_addr < stk_base_default) ? -14 : -12;
                }
            }
            // a shared mapping moves with its frames
            if (int64_t moved = lsx::mremap_shared(old_addr, old_sz, new_sz)) {
                if (moved > 0) sys_munmap(old_addr, old_sz);
                return moved;
            }
            // allocate a fresh anonymous region big enough, copy the old bytes in,
            // and release the old mapping. PROT_READ|WRITE, MAP_PRIVATE|ANON.
            int64_t neu = sys_mmap(0, new_sz, 0x3, 0x22, -1, 0);
            if (neu < 0) return neu;
            // the copy reads the original range through user vas; a sibling's elided munmap
            // must not clear it mid-copy. the mmap and munmap calls above and below take the
            // lock themselves.
            {
                LinuxProcess* mrlp = Current();
                Process* mrt = mrlp ? mrlp->task : nullptr;
                bool mmh = mrt ? lsx::mm_lock_as(mrt->address_space) : false;
                // every old page must be the program's: the range check alone let the kernel's
                // own view of ram be copied out, and an unmapped page took the machine down
                const bool ok = user_span_valid(mrt, old_addr, old_sz);
                if (ok) { UAccess::AcScope _ac; memcpy((void*)(uintptr_t)neu, (void*)old_addr, old_sz); }   // SMAP: declared user copy
                if (mmh) lsx::mm_unlock_as(mrt->address_space);
                if (!ok) { sys_munmap((uintptr_t)neu, new_sz); return -14; }
            }
            sys_munmap(old_addr, old_sz);
            return neu;
        }
        // mlock/munlock/mlockall/munlockall: nothing is ever paged out (no swap),
        // so pages are effectively always resident - accept as success.
        case LSYS_MLOCK:
        case LSYS_MUNLOCK:
        case LSYS_MLOCKALL:
        case LSYS_MUNLOCKALL:
            return 0;
        // mincore(addr, length, vec): linux semantics, see below.
        case LSYS_MINCORE: {
            // the residency check for a user range, in linux order: unaligned is invalid, empty
            // length is a no-op, unmapped is out of memory and a bad vector is a fault. a fresh
            // demand-zero page counts as not resident.
            uint64_t addr = ebx;
            uint64_t length = ecx;
            uint8_t* vec = (uint8_t*)(uintptr_t)edx;
            LinuxProcess* mp = Current();
            Process* mt = mp ? mp->task : nullptr;
            if (addr & 4095) return -22;                 // EINVAL
            if (length == 0) return 0;
            if (!vec) return -14;                        // EFAULT
            // wrap or past the user half: ENOMEM, never walked.
            if (length > TASK_SIZE || addr > TASK_SIZE - length) return -12;
            uint64_t pages = (length + 4095) / 4096;
            // bounded work: one region lookup + one pte walk per page, all under
            // the kls lock. no real client asks for more than this.
            if (pages > 65536) return -12;               // ENOMEM
            // the klstest self process has no task (no user address space): keep
            // the old all-resident answer for that kernel-only context. its vec is
            // a kernel stack buffer, not a user pointer.
            if (!mt) {
                for (uint64_t i = 0; i < pages; i++) vec[i] = 1;
                return 0;
            }
            if (!UAccess::AccessOk((uint64_t)(uintptr_t)vec, pages)) return -14;
            static uint8_t kres[65536];   // kls serializes mincore calls
            // the residency snapshot reads the ptes and the region table, so the space's mm lock is
            // held around the whole walk.
            bool mc_mmh = lsx::mm_lock_as(mt->address_space);
            int mc_ret = 0;
            for (uint64_t i = 0; i < pages; i++) {
                uint64_t va = addr + i * 4096;
                uint64_t fl = KernelVMM::QueryPageFlagsInAddressSpace(mt->address_space, va);
                bool present = (fl & PTE_PRESENT) && (fl & PTE_USER);
                // a valid mapping outside the region table (stack, ld-kurono
                // segments) is resident when its pte is; a supervisor pte (the
                // low identity map) is not a process mapping.
                if (!present && !find_region(mt, va)) {
                    mc_ret = -12;                        // ENOMEM: unmapped hole
                    break;
                }
                kres[i] = present ? 1 : 0;
            }
            if (mc_mmh) lsx::mm_unlock_as(mt->address_space);
            if (mc_ret) return mc_ret;
            // write the result through the checked copy path, faulting in
            // demand-zero vec pages first. a read-only or unmapped vec page is
            // EFAULT and no kernel memory is ever the target.
            for (uint64_t off = 0; off < pages; ) {
                uint64_t n = pages - off;
                if (n > 4096) n = 4096;
                uint64_t vp = (uint64_t)(uintptr_t)(vec + off);
                for (uint64_t q = 0; q < n; q += 4096) {
                    if (!proc_ensure_user_page(mt, mp, vp + q)) return -14;
                }
                if (UAccess::CopyToUser(vp, kres + off, n) != 0) return -14;
                off += n;
            }
            return 0;
        }
        // memfd_secret(flags): a secret memory fd. we back it with the same anon
        // file machinery as memfd_create (no hardware secrecy), so the fd is
        // mmap-able. route to the existing memfd handler.
        case LSYS_MEMFD_SECRET:
            return Dispatch(LSYS_MEMFD_CREATE, ebx, 0, 0, 0, 0);
        // userfaultfd(flags): hand back an fd so libc's uffd probe succeeds; we
        // never deliver fault events, which callers tolerate (they fall back to
        // SIGSEGV handling).
        case LSYS_USERFAULTFD:
            return -38;
        // NUMA policy calls: single memory node, so set/get are no-ops and
        // get_mempolicy reports node 0 / default policy. migrate/move report the
        // pages as already on the only node.
        case LSYS_MBIND:
        case LSYS_SET_MEMPOLICY:
            return 0;
        case LSYS_GET_MEMPOLICY: {
            if (ebx) { int z = 0; if (UAccess::CopyToUser((uint64_t)ebx, &z, 4) != 0) return -14; }   // MPOL_DEFAULT; was a raw store: SMAP panic (p0)
            return 0;
        }
        case LSYS_MIGRATE_PAGES:
            return 0;  // nothing to migrate (single node)
        case LSYS_MOVE_PAGES: {
            // move_pages(pid, count, pages, nodes, status, flags): if a status
            // array is given, report every page on node 0.
            uint64_t count = ecx;
            if (edi) for (uint64_t i = 0; i < count; i++) { int z = 0; if (UAccess::CopyToUser((uint64_t)edi + i * 4, &z, 4) != 0) return -14; }   // was raw stores: SMAP panic (p0)
            return 0;
        }

        // Tier 7: signals
        // rt_sigpending(set, sigsetsize): report this thread's pending mask.
        case LSYS_RT_SIGPENDING: {
            LinuxProcess* lp = Current();
            if (ebx) {   // N6: EFAULT-clean copy-out
                uint64_t set = sigset_to_user(lp ? lp->sig_pending : 0);   // kernel -> user bit
                if (UAccess::CopyToUser((uint64_t)ebx, &set, 8) != 0) return -14;
            }
            return 0;
        }
        // rt_sigtimedwait(set, info, timeout, sigsetsize) takes a pending signal of the set, or parks
        // until one arrives (ls_sig.cpp, sig_timedwait). a constant -EAGAIN here would leave musl's
        // timer thread spinning.
        case LSYS_RT_SIGTIMEDWAIT:
            return sig_timedwait(Current(), ebx, ecx, edx, esi);
        // posix timers (ls_sig.cpp): timer_create(clock, sevp, idp),
        // timer_settime(id, flags, new, old), timer_gettime(id, cur),
        // timer_getoverrun(id), timer_delete(id).
        case LSYS_TIMER_CREATE:     return ptimer_create(Current(), (int)ebx, ecx, edx);
        case LSYS_TIMER_SETTIME:    return ptimer_settime((int)ebx, (int)ecx, edx, esi);
        case LSYS_TIMER_GETTIME:    return ptimer_gettime((int)ebx, ecx);
        case LSYS_TIMER_GETOVERRUN: return ptimer_getoverrun((int)ebx);
        case LSYS_TIMER_DELETE:     return ptimer_delete((int)ebx);
        // rt_sigqueueinfo(tgid, sig, info) / rt_tgsigqueueinfo(tgid, tid, sig,
        // info): post the signal onto the target, delivered at its next syscall
        // boundary.
        case LSYS_RT_SIGQUEUEINFO: {
            KlsRescue kill_rescue;
            if (elided_here()) {   // kill family off kls: phase A here, phase B under kls (kurono.kls.kill=global reverts)
                lsx::SigKillCtx kc;
                int32_t kr = lsx::sig_kill_a(3, (int)ebx, (int)ecx, &kc);
                if (kr != lsx::SIG_KILL_NEED_KLS) {
                    if (kc.wake) { if (lsx::sig_kill_b_needs_kls(&kc)) kill_rescue.take(); lsx::sig_kill_b(&kc); }
                    return kr;
                }
                kill_rescue.take();   // the old body below runs fully under kls
            }
            uint32_t tgid = ebx; int sig = (int)ecx;
            LinuxProcess* lp = Current();
            for (int i = 0; i < LINUX_MAX_PROCS; i++)
                if (procs[i].active && procs[i].pid == tgid) {
                    if (lp && &procs[i] != lp && procs[i].uid != lp->euid &&
                        !AdminGate::Authorize("kill process", "queue a signal to another user's process"))
                        return -1;
                    if (sig > 0 && sig < 64) sig_post(&procs[i], sig);
                    return 0;
                }
            return -3;
        }
        case LSYS_RT_TGSIGQUEUEINFO: {
            KlsRescue kill_rescue;
            if (elided_here()) {   // kill family off kls: phase A here, phase B under kls (kurono.kls.kill=global reverts)
                lsx::SigKillCtx kc;
                int32_t kr = lsx::sig_kill_a(4, (int)ecx, (int)edx, &kc);
                if (kr != lsx::SIG_KILL_NEED_KLS) {
                    if (kc.wake) { if (lsx::sig_kill_b_needs_kls(&kc)) kill_rescue.take(); lsx::sig_kill_b(&kc); }
                    return kr;
                }
                kill_rescue.take();   // the old body below runs fully under kls
            }
            int tid = (int)ecx; int sig = (int)edx;
            LinuxProcess* lp = Current();
            for (int i = 0; i < LINUX_MAX_PROCS; i++)
                if (procs[i].active && (int)procs[i].pid == tid) {
                    if (lp && &procs[i] != lp && procs[i].uid != lp->euid &&
                        !AdminGate::Authorize("kill process", "queue a signal to another user's process"))
                        return -1;
                    if (sig > 0 && sig < 64) sig_post(&procs[i], sig);
                    return 0;
                }
            return -3;
        }
        // kill and tkill post a signal for delivery at the target's next syscall boundary.
        // group forms target the current thread, and signal 0 only checks existence. SIGKILL
        // to another process goes through the scheduler's group kill.
        case LSYS_KILL_:
        case LSYS_TKILL: {
            // busybox poweroff, halt and reboot signal init. there is none: kurono does it
            // itself, with the same question about unsaved files
            if (eax == LSYS_KILL_ && (int)ebx == 1 && !proc_lp_by_pid(1) && ((int)ecx == 10 || (int)ecx == 12 || (int)ecx == 15)) {
                LinuxProcess* me = Current();
                if (me && me->euid != 0 && me->euid != 1000) return -1;
                return PowerManager::Request((int)ecx == 15 ? PowerManager::ACTION_RESTART : PowerManager::ACTION_SHUTDOWN, "terminal") ? 0 : -16;
            }
            KlsRescue kill_rescue;
            if (elided_here()) {   // kill family off kls: phase A here, phase B under kls (kurono.kls.kill=global reverts)
                lsx::SigKillCtx kc;
                int32_t kr = lsx::sig_kill_a((eax == LSYS_KILL_ ? 0 : 1), (int)ebx, (int)ecx, &kc);
                if (kr != lsx::SIG_KILL_NEED_KLS) {
                    if (kc.wake) { if (lsx::sig_kill_b_needs_kls(&kc)) kill_rescue.take(); lsx::sig_kill_b(&kc); }
                    return kr;
                }
                kill_rescue.take();   // the old body below runs fully under kls
            }
            int pid = (int)ebx; int sig = (int)ecx;
            LinuxProcess* lp = Current();
            LinuxProcess* target = nullptr;
            // kill(2) group forms: 0 = the caller's process group, -1 = every process but the
            // caller, < -1 = group -pid. a job-control shell signals its jobs this way.
            if (eax == LSYS_KILL_ && pid <= 0 && lp && sig >= 0 && sig < 64) {
                int pg = pid == 0 ? (int)lp->pgid : (pid == -1 ? -1 : -pid);
                int hits = 0;
                // a normal user may only signal processes of its own uid; a
                // group signal that reaches a different uid needs approval.
                bool foreign = false;
                for (int qi = 0; qi < LINUX_MAX_PROCS; qi++) {
                    LinuxProcess* q = &procs[qi];
                    if (!q->active || q->exited) continue;
                    if (q->task && q->task->is_thread()) continue;
                    if (pg == -1 ? (q == lp) : ((int)q->pgid != pg)) continue;
                    if (q != lp && q->uid != lp->euid) foreign = true;
                }
                if (foreign && !AdminGate::Authorize("kill process", "signal a process owned by another user"))
                    return -1;
                for (int qi = 0; qi < LINUX_MAX_PROCS; qi++) {
                    LinuxProcess* q = &procs[qi];
                    if (!q->active || q->exited) continue;
                    if (q->task && q->task->is_thread()) continue;
                    if (pg == -1 ? (q == lp) : ((int)q->pgid != pg)) continue;
                    hits++;
                    if (sig == 0) continue;
                    if (sig == 9 && q != lp && q->task) {
                        Process* ql = region_owner(q->task);
                        plim::robust_group_exit(q->task);
                        plim::capture_death(qi);
                        if (ql) Scheduler::KillProcessGroupAsync(ql->pid, nullptr);
                        q->exited = true; q->exit_code = -9;
                        proc_killed_by_signal(q);
                    } else {
                        plim::siginfo_set(q, sig, 0, lp ? lp->pid : 0, lp ? lp->uid : 0);
                        sig_post(q, sig);
                    }
                }
                return hits ? 0 : -3;
            }
            if (pid <= 0) target = lp;   // self / process-group -> current
            else {
                for (int i = 0; i < LINUX_MAX_PROCS; i++)
                    if (procs[i].active && (int)procs[i].pid == pid && !lsx::proc_told(i)) { target = &procs[i]; break; }
            }
            if (!target) {
                // a kurono kernel service is listed by ps but has no linux
                // process record. linux reports kernel threads as existing but
                // unkillable (EPERM), not ESRCH; "No such process" for a pid ps
                // just showed made claude think the process table was lying.
                uint32_t spid = 0;
                SchedulerProcessSnapshot ks;
                if (proc_sched_pid_for((uint32_t)pid, &spid) &&
                    Scheduler::GetProcessSnapshotByPid(spid, &ks))
                    return sig == 0 ? 0 : -1;   // -EPERM
                return -3;   // ESRCH
            }
            // killing a process you do not own needs administrator approval.
            if (lp && target != lp && target->uid != lp->euid &&
                !AdminGate::Authorize("kill process", "signal a process owned by another user"))
                return -1;
            if (sig == 0) return 0;   // existence probe: target exists
            if (sig < 1 || sig >= 64) return -22;
            if (sig == 9 && target != lp && target->task) {
                // an uncatchable kill marks the whole address-space group terminated and defers the
                // reap. the old inline path slept while holding the big lock, which deadlocked
                // against a member spinning on that lock on another core.
                Process* leader = region_owner(target->task);
                int li = leader ? find_process_index_by_task(leader) : -1;
                LinuxProcess* dead = li >= 0 ? &procs[li] : target;
                plim::robust_group_exit(target->task);
                plim::capture_death(SlotOf(dead));
                if (leader) Scheduler::KillProcessGroupAsync(leader->pid, nullptr);
                target->exited = true; target->exit_code = -9;
                dead->exited = true; dead->exit_code = -9;
                proc_killed_by_signal(dead);
                return 0;
            }
            plim::siginfo_set(target, sig, eax == LSYS_KILL_ ? 0 : -6, lp ? lp->pid : 0, lp ? lp->uid : 0);
            sig_post(target, sig);
            return 0;
        }
        // pause(): block until a signal. with no async delivery we yield once and
        // return -EINTR so callers don't spin forever holding the cpu.
        case LSYS_PAUSE: {
            // sleeps until a signal acts. parked off the run queue with the call
            // restarted on wake, so nothing is held and nothing spins.
            LinuxProcess* p = Current();
            Process* t = Scheduler::GetCurrentProcess();
            uint32_t c = SMP::CpuIndex(); if (c >= SMP_MAX_CPUS) c = 0;
            const bool frame = t && t->is_user() && g_x64_entry[c] && current_syscall_frame;
            if (!p || !frame) return -4;
            if (conn_signal_acts(p)) {
                // only a stop is queued: take it at this boundary, then pause again
                const uint64_t d = __atomic_load_n(&p->sig_pending, __ATOMIC_ACQUIRE) & ~p->sig_blocked;
                if (d && !(d & ~((1ull << 19) | (1ull << 20) | (1ull << 21) | (1ull << 22)))) {
                    current_syscall_frame->rip -= 2;
                    return 34;
                }
                return -4;  // -EINTR
            }
            if (poll_try_deschedule(p, 34)) return 0;
            kls_relax_sleep_ms(1);
            current_syscall_frame->rip -= 2;
            return 34;
        }

        // Tier 8: time
        // clock_settime: accept (we don't let userspace move the monotonic/real
        // clock backwards, but report success so date/ntp scripts proceed).
        // clock_settime(clock, ts) and settimeofday(tv, tz): only root moves the
        // wall clock, in whole seconds
        case LSYS_CLOCK_SETTIME:
        case LSYS_SETTIMEOFDAY: {
            LinuxProcess* lp = Current();
            const bool cs = eax == LSYS_CLOCK_SETTIME;
            if (!lp) return -1;
            if (cs && (int)ebx != 0) return -22;              // CLOCK_REALTIME only
            const uint64_t up = cs ? ecx : ebx;
            int64_t tv[2] = { 0, 0 };
            if (cs && !up) return -14;
            if (up && UAccess::CopyFromUser(tv, up, sizeof(tv)) != 0) return -14;
            if (lp->euid != 0) return -1;
            if (!up) return 0;                                 // a timezone only
            if (tv[0] < 0 || tv[0] > 0xFFFFFFFFll || tv[1] < 0 || tv[1] >= (cs ? 1000000000 : 1000000)) return -22;
            const int64_t now = (int64_t)(TimeManager::RealtimeBaseSeconds() + Timer::GetRealMs64() / 1000);
            TimeManager::StepRealtimeSeconds((int32_t)(tv[0] - now));
            return 0;
        }
        // getitimer/setitimer/ALARM: ITIMER_REAL is backed by the alarm table and
        // fires SIGALRM from the tick (musl's alarm() is setitimer). the other
        // itimer clocks have no accounting backend and stay quiet. the struct is
        // the x86_64 itimerval (32 bytes) the fast path passes.
        case LSYS_GETITIMER: {
            int which = (int)ebx;
            LinuxProcess* lp = Current();
            if (which < 0 || which > 2) return -22;
            if (which != 0) return plim::getitimer_cpu(lp, which, ecx);   // virtual / prof
            return alarm_getitimer(lp, ecx);
        }
        case LSYS_SETITIMER: {
            int which = (int)ebx;
            LinuxProcess* lp = Current();
            if (which < 0 || which > 2) return -22;
            if (which != 0) return plim::setitimer_cpu(lp, which, ecx, edx);   // SIGVTALRM / SIGPROF
            return alarm_setitimer(lp, ecx, edx);
        }
        case LSYS_ALARM: {
            LinuxProcess* lp = Current();
            uint64_t ms = 0;
            if (ebx) {
                if ((uint64_t)ebx > (~0ull / 1000ull)) ms = ~0ull;
                else ms = (uint64_t)ebx * 1000ull;
            }
            uint64_t prev = alarm_set_ms(lp, ms);
            return (int32_t)((prev + 999ull) / 1000ull);   // remaining seconds, rounded up
        }
        // times(tms*): report cumulative cpu time of the calling task in the tms
        // struct and the clock tick count as the return value (CLK_TCK=100).
        case LSYS_TIMES: {
            LinuxProcess* lp = Current();
            if (ebx) {
                uint64_t tms[4];   // utime, stime, cutime, cstime
                plim::times(lp, tms);
                if (UAccess::CopyToUser(ebx, tms, sizeof(tms)) != 0) return -14;
            }
            return (int32_t)(Timer::GetRealMs() / 10);
        }
        // adjtimex/clock_adjtime: no kernel clock discipline; report TIME_OK and
        // accept the call so chrony/ntpd init does not abort.
        case LSYS_ADJTIMEX:
        case LSYS_CLOCK_ADJTIME:
            return 0;  // TIME_OK

        // Tier 9: user / group identity
        // the LinuxProcess carries uid/gid/euid/egid. setuid/setgid set all of the
        // real+effective (root can, and we run as root); the get-forms return them.
        // supplementary groups + fs-uid are not tracked, so those accept/report
        // sane constants.
        case LSYS_SETUID_: {
            LinuxProcess* lp = Current();
            if (lp) {
                if (!admin_identity_change(lp, (uint32_t)ebx)) return -1;
                lp->uid = ebx; lp->euid = ebx;
            }
            return 0;
        }
        case LSYS_SETGID_: {
            LinuxProcess* lp = Current();
            if (lp) { lp->gid = ebx; lp->egid = ebx; }
            return 0;
        }
        case LSYS_SETREUID_: {
            LinuxProcess* lp = Current();
            if (lp) {
                if ((int)ebx != -1 && (uint32_t)ebx != lp->uid && !admin_identity_change(lp, (uint32_t)ebx)) return -1;
                if ((int)ecx != -1 && !admin_identity_change(lp, (uint32_t)ecx)) return -1;
                if ((int)ebx != -1) lp->uid = ebx;
                if ((int)ecx != -1) lp->euid = ecx;
            }
            return 0;
        }
        case LSYS_SETREGID_: {
            LinuxProcess* lp = Current();
            if (lp) {
                if ((int)ebx != -1) lp->gid = ebx;
                if ((int)ecx != -1) lp->egid = ecx;
            }
            return 0;
        }
        case LSYS_SETRESUID: {
            LinuxProcess* lp = Current();
            if (lp) {
                if ((int)ebx != -1 && (uint32_t)ebx != lp->uid && !admin_identity_change(lp, (uint32_t)ebx)) return -1;
                if ((int)ecx != -1 && !admin_identity_change(lp, (uint32_t)ecx)) return -1;
                if ((int)ebx != -1) lp->uid  = ebx;
                if ((int)ecx != -1) lp->euid = ecx;
            }
            return 0;
        }
        case LSYS_SETRESGID: {
            LinuxProcess* lp = Current();
            if (lp) {
                if ((int)ebx != -1) lp->gid  = ebx;
                if ((int)ecx != -1) lp->egid = ecx;
            }
            return 0;
        }
        case LSYS_GETRESUID: {
            // SMAP: the three out-params are user pointers, copy them out like
            // getitimer does. a raw store here panicked the kernel on firefox's
            // first getresuid at startup under CR4.SMAP
            LinuxProcess* lp = Current();
            uint32_t r = lp ? lp->uid : 0, e = lp ? lp->euid : 0;
            if (ebx && UAccess::CopyToUser(ebx, &r, sizeof(r)) != 0) return -14;
            if (ecx && UAccess::CopyToUser(ecx, &e, sizeof(e)) != 0) return -14;
            if (edx && UAccess::CopyToUser(edx, &e, sizeof(e)) != 0) return -14;   // no saved-uid tracked; report effective
            return 0;
        }
        case LSYS_GETRESGID: {
            // SMAP: same as getresuid above
            LinuxProcess* lp = Current();
            uint32_t r = lp ? lp->gid : 0, e = lp ? lp->egid : 0;
            if (ebx && UAccess::CopyToUser(ebx, &r, sizeof(r)) != 0) return -14;
            if (ecx && UAccess::CopyToUser(ecx, &e, sizeof(e)) != 0) return -14;
            if (edx && UAccess::CopyToUser(edx, &e, sizeof(e)) != 0) return -14;   // no saved-gid tracked; report effective
            return 0;
        }
        // setfsuid/setfsgid return the PREVIOUS fsuid/fsgid (== euid/egid here).
        case LSYS_SETFSUID: {
            LinuxProcess* lp = Current();
            return lp ? (int32_t)lp->euid : 0;
        }
        case LSYS_SETFSGID: {
            LinuxProcess* lp = Current();
            return lp ? (int32_t)lp->egid : 0;
        }
        // getgroups(size, list): no supplementary groups -> return 0 (count). a
        // size of 0 is a "how many?" probe, also 0.
        case LSYS_GETGROUPS:
            return 0;
        // setgroups(size, list): accept (we don't track supplementary groups).
        case LSYS_SETGROUPS:
            return 0;

        // Tier 10: system info
        // (syslog is already implemented above at LSYS_SYSLOG; the x64 path
        //  routes amd64 nr 103 to it via kNrMap, so it is now reachable.)
        // acct(path): process accounting off; accept enabling/disabling.
        case LSYS_ACCT:
            return 0;
        // sysfs(option, ...): legacy fs-type enumeration. option 3 = count of
        // filesystem types; report 1 (our single kvfs). others accept.
        case LSYS_SYSFS: {
            int option = (int)ebx;
            if (option == 3) return 1;
            return 0;
        }
        // ustat(dev, ubuf): legacy fs stat. zero the buffer + succeed.
        case LSYS_USTAT: {
            const uint8_t none[20] = {};               // struct ustat (20 bytes)
            if (ecx && UAccess::CopyToUser(ecx, none, sizeof(none)) != 0) return -14;
            return 0;
        }
        // statfs(path, buf) / fstatfs(fd, buf): fill a struct statfs.  A path or fd
        // on a mounted volume reports that volume's numbers; every other path keeps
        // the in-RAM kvfs answer. x86_64 struct statfs is 120 bytes; fields we set:
        // f_type, f_bsize, f_blocks, f_bfree, f_bavail, f_namelen.
        case LSYS_STATFS_: {
            uint64_t sb[15];                           // copied out at the end
            if (!ecx || !UAccess::AccessOk(ecx, 120)) return -14;
            bool mounted = false;
            uint64_t mb = 0, mbf = 0, mfi = 0, mff = 0; uint32_t mbs = 4096;
            if (ebx && MountTable::Any()) {
                LinuxProcess* sp = Current();
                PathBuf kp;
                if (!kp.ok()) return -12;
                int rr = ResolvePath((const char*)(uintptr_t)ebx, kp, KVFS_MAX_PATH, sp);
                if (rr < 0) return rr;
                KMountPath mp;
                if (MountTable::Resolve(kp, true, &mp) == 0 && mp.hit) {
                    if (MountTable::VolStatFs(mp.m, &mb, &mbf, &mfi, &mff, &mbs) == 0)
                        mounted = true;
                }
            }
            for (int i = 0; i < 15; i++) sb[i] = 0;  // 120 bytes
            if (mounted) {
                sb[0] = EXT4_SUPER_MAGIC;
                sb[1] = mbs;
                sb[2] = mb;
                sb[3] = mbf;
                sb[4] = mbf;
                sb[5] = mfi;
                sb[6] = mff;
            } else {
                sb[0] = 0x858458f6ULL;     // f_type = RAMFS_MAGIC (low 32 bits)
                sb[1] = 4096;              // f_bsize
                sb[2] = PMM::GetTotalMemory() / 4096;   // the tree lives in ram, so ram is its size
                sb[3] = PMM::GetFreeMemory() / 4096;    // f_bfree
                sb[4] = sb[3];                          // f_bavail
                sb[5] = 65536;             // f_files
                sb[6] = 60000;             // f_ffree
            }
            // sb[7] = f_fsid (2x int32), sb[8] = f_namelen, ...
            *(uint64_t*)((uint8_t*)sb + 56) = 255;  // f_namelen at offset 56
            *(uint64_t*)((uint8_t*)sb + 64) = 255;  // f_namelen on the x86_64 statfs layout
            return UAccess::CopyToUser(ecx, sb, sizeof(sb)) == 0 ? 0 : -14;
        }
        case LSYS_FSTATFS_: {
            uint64_t sb[15];                           // copied out at the end
            if (!ecx || !UAccess::AccessOk(ecx, 120)) return -14;
            bool mounted = false;
            uint64_t mb = 0, mbf = 0, mfi = 0, mff = 0; uint32_t mbs = 4096;
            LinuxProcess* sp = Current();
            int fsfd = (int)ebx;
            if (sp && fsfd >= 0 && fsfd < LINUX_MAX_FDS && sp->fds[fsfd].open &&
                fd_path(&sp->fds[fsfd])[0] && MountTable::Any()) {
                KMountPath mp;
                if (MountTable::Resolve(fd_path(&sp->fds[fsfd]), true, &mp) == 0 && mp.hit) {
                    if (MountTable::VolStatFs(mp.m, &mb, &mbf, &mfi, &mff, &mbs) == 0)
                        mounted = true;
                }
            }
            for (int i = 0; i < 15; i++) sb[i] = 0;  // 120 bytes
            if (mounted) {
                sb[0] = EXT4_SUPER_MAGIC;
                sb[1] = mbs;
                sb[2] = mb;
                sb[3] = mbf;
                sb[4] = mbf;
                sb[5] = mfi;
                sb[6] = mff;
            } else {
                sb[0] = 0x858458f6ULL;
                sb[1] = 4096;
                sb[2] = PMM::GetTotalMemory() / 4096;   // as in statfs
                sb[3] = PMM::GetFreeMemory() / 4096;
                sb[4] = sb[3];
                sb[5] = 65536;
                sb[6] = 60000;
            }
            *(uint64_t*)((uint8_t*)sb + 56) = 255;
            *(uint64_t*)((uint8_t*)sb + 64) = 255;
            return UAccess::CopyToUser(ecx, sb, sizeof(sb)) == 0 ? 0 : -14;
        }

        // ptrace: this kernel has no trap or single-step delivery, so tracer requests cannot
        // be honoured. making a child traceable is accepted, and everything else returns
        // -ENOSYS and is logged.
        case LSYS_PTRACE: {
            int request = (int)ebx;
            if (request == 0) return -1;  // PTRACE_TRACEME: nothing can trace, EPERM
            LogEnosys(101, "ptrace");
            return -38;  // -ENOSYS: no debugger trap mechanism
        }
        // kexec_file_load: no in-place kernel replacement from a fd. accept the
        // staging call (the real reboot is handled elsewhere) as a no-op.
        case LSYS_KEXEC_FILE_LOAD:
            return 0;
        // lookup_dcookie: kernel-profiler dentry cookie -> path. no dcookie db, so
        // report -ENOENT (the value oprofile tools tolerate).
        case LSYS_LOOKUP_DCOOKIE:
            return -2;
        // add_key/request_key: kernel keyring. no keyring backend; report -ENOSYS
        // (logged) - callers fall back to userspace key storage.
        case LSYS_ADD_KEY:
        case LSYS_REQUEST_KEY:
            LogEnosys(eax == LSYS_ADD_KEY ? 248 : 249,
                      eax == LSYS_ADD_KEY ? "add_key" : "request_key");
            return -38;

        // Linux x86_64 number synonyms - Firefox's static glibc emits
        // these directly via syscall().  We only expose numbers that do
        // not collide with the i386-style LSYS_* constants used elsewhere.
        case 43:  return Dispatch(LSYS_ACCEPT, ebx, ecx, edx, esi, edi);
        case 44:  return Dispatch(LSYS_SENDTO, ebx, ecx, edx, esi, edi);
        case 51:  return Dispatch(LSYS_GETSOCKNAME, ebx, ecx, edx, esi, edi);
        case 52:  return Dispatch(LSYS_GETPEERNAME, ebx, ecx, edx, esi, edi);
        case 53:  return Dispatch(LSYS_SOCKETPAIR, ebx, ecx, edx, esi, edi);
        case 288: return Dispatch(LSYS_ACCEPT4, ebx, ecx, edx, esi, edi);
        case 436: return Dispatch(LSYS_CLOSE_RANGE, ebx, ecx, edx, esi, edi);
        case 435: return Dispatch(LSYS_CLONE3, ebx, ecx, edx, esi, edi);
        case 438: return Dispatch(LSYS_PIDFD_GETFD, ebx, ecx, edx, esi, edi);
        case 444: return Dispatch(LSYS_LANDLOCK_CREATE, ebx, ecx, edx, esi, edi);
        case 445: return Dispatch(LSYS_LANDLOCK_ADD, ebx, ecx, edx, esi, edi);
        case 446: return Dispatch(LSYS_LANDLOCK_RESTRICT, ebx, ecx, edx, esi, edi);
        case 425: return Dispatch(LSYS_IO_URING_SETUP, ebx, ecx, edx, esi, edi);
        case 426: return Dispatch(LSYS_IO_URING_ENTER, ebx, ecx, edx, esi, edi);
        case 427: return Dispatch(LSYS_IO_URING_REGISTER, ebx, ecx, edx, esi, edi);
        case 317: return Dispatch(LSYS_SECCOMP, ebx, ecx, edx, esi, edi);
        case 310: return Dispatch(LSYS_PROCESS_VM_READV, ebx, ecx, edx, esi, edi);
        case 311: return Dispatch(LSYS_PROCESS_VM_WRITEV, ebx, ecx, edx, esi, edi);
        case 324: return Dispatch(LSYS_MEMBARRIER, ebx, ecx, edx, esi, edi);
        case 334: return Dispatch(LSYS_RSEQ, ebx, ecx, edx, esi, edi);

        default:
            // permanent rate-limited enosys trace (eax here is the internal
            // dispatch id, which equals the i386 number on the int 0x80 path).
            LogEnosys(eax, nullptr);
            return -38;  // enosys
    }
}

//  individual syscall implementations



// /proc process namespace
// user-visible process/task ids are the LinuxProcess pids (100..32767, counting
// up); a kernel task is exposed under its scheduler pid while that is below
// 100, else KPID_BASE + scheduler pid, so the two id spaces never overlap
// (it was 1000 +, which monotonic linux pids would have run into)
namespace lsx {
uint32_t proc_display_pid(uint32_t spid) {
    return spid < 100u ? spid : KPID_BASE + spid;
}
bool proc_sched_pid_for(uint32_t dpid, uint32_t* spid) {
    if (dpid == 0) return false;
    if (dpid < 100u)  { *spid = dpid;         return true; }
    if (dpid >= KPID_BASE) { *spid = dpid - KPID_BASE; return true; }
    return false;   // 100..KPID_BASE-1 is the linux pid namespace
}

LinuxProcess* proc_lp_by_pid(uint32_t pid) {
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (q && q->active && !q->exited && q->pid == pid) return q;
    }
    return nullptr;
}

uint32_t proc_group_lpid(LinuxProcess* lp) {
    if (!lp) return 0;
    if (!lp->task) return lp->pid;
    Process* leader = region_owner(lp->task);
    return leader ? lpid_of_task(leader) : lp->pid;
}
}  // namespace lsx


// read and pread64 of an ext4 fd with no kls. the data comes back from the
// driver into a kernel stack buffer (Ext4::ReadFd and PReadFd hold no lock across
// the device read) and is copied out under mm. a positional read leaves the fd offset alone.
namespace {   // the same anonymous namespace as the forward declaration above
static int32_t ext4_read_user(LinuxProcess* p, LinuxFd* lfd, uintptr_t buf, uint64_t count,
                              bool positional, uint64_t pos) {
    if (positional) {   // sys_read did these for the plain form
        if (!UAccess::OutOk(buf, count)) return -14;
        if (!user_dst_writable(p->task, p, buf, count)) return -14;
    }
    uint8_t* dst = (uint8_t*)buf;
    // ext4 reads in 64 KiB device chunks (rd_bounced). a 16 KiB stack bounce therefore made
    // every read() issue 4x the device calls a 64 KiB bounce lets ext4 do, and the copy to
    // user space was a byte loop. for a large read move the bounce to a kernel heap buffer
    // (up to 256 KiB: one ReadFd then covers 4 device chunks and the per-call fd/ext4
    // bookkeeping is amortized 16x); small reads keep the stack buffer. the copy out is a
    // memcpy under the same MmUserScope.
    constexpr uint32_t EB = 16384;
    constexpr uint32_t EB_MAX = 256u * 1024u;
    uint8_t sbf[EB];
    uint8_t* ebf = sbf;
    uint32_t cap = EB;
    if (count > EB) {
        uint32_t want = count < EB_MAX ? (uint32_t)count : EB_MAX;
        uint8_t* h = (uint8_t*)KernelHeap::Alloc(want);
        if (h) { ebf = h; cap = want; }
    }
    uint64_t edone = 0;
    const int bfd = lfd->backend_fd;   // read once: a concurrent close/reopen of the slot must not retarget a later chunk
    // the slot generation is recorded at open. if another process closes and reopens the backend
    // slot, the call answers EBADF instead of reading the new file.
    const uint32_t bgen = lfd->bgen;
    while (edone < count) {
        uint32_t en = (uint32_t)((count - edone) < cap ? (count - edone) : cap);
        int r = positional ? Ext4::PReadFd(bfd, pos + edone, ebf, en, bgen)
                           : Ext4::ReadFd(bfd, ebf, en, bgen);
        if (r <= 0) {
            if (ebf != sbf) KernelHeap::Free(ebf);
            return edone ? (int32_t)edone : r;
        }
        bool put;
        { MmUserScope _um(p->task ? p->task->address_space : 0ull); put = user_put(dst + edone, ebf, (uint64_t)r); }
        if (!put) { if (ebf != sbf) KernelHeap::Free(ebf); return edone ? (int32_t)edone : -14; }
        edone += (uint64_t)r;
        if (!positional) __atomic_add_fetch(&lfd->offset, (uint64_t)r, __ATOMIC_RELAXED);
        if ((uint32_t)r < en) break;
    }
    if (ebf != sbf) KernelHeap::Free(ebf);
    return (int32_t)edone;
}

// write and pwrite64 on an ext4 fd run without kls. the user bytes are copied into a kernel
// bounce with no ext4 lock held, since a fault there may need kls or mm. then Ext4::WriteFd
// writes it. a plain write reserves its whole offset range first (Ext4::WrReserve), so
// threads sharing the fd write disjoint ranges.
static int32_t ext4_write_user(LinuxProcess* p, LinuxFd* lfd, uintptr_t buf, uint64_t count,
                               bool positional, uint64_t pos) {
    (void)p;   // the user copy is UAccess::CopyFromUser now; kept for the syscall signature
    if (count == 0) return 0;
    if (!UAccess::AccessOk(buf, count)) return -14;
    if (count > 0x7FFFF000ull) count = 0x7FFFF000ull;   // linux's MAX_RW_COUNT
    const int bfd = lfd->backend_fd;    // read once (see ext4_read_user)
    const uint32_t bgen = lfd->bgen;
    const bool append = (lfd->flags & L_O_APPEND) != 0;   // Linux pwrite on O_APPEND appends too
    constexpr uint32_t E4W_STACK = 16384;
    constexpr uint64_t E4W_PIECE = 1024u * 1024u;
    uint8_t sb[E4W_STACK];
    uint8_t* kb = sb;
    uint64_t cap = E4W_STACK;
    if (count > E4W_STACK) {
        uint64_t want = count < E4W_PIECE ? count : E4W_PIECE;
        // KernelHeap hands out a physically contiguous PMM block only for >= 128 KiB; allocate
        // that floor so wr_bounced's direct path (DmaSafe + e4_dma_linear) takes the bounce even
        // for a 32-128 KiB write. cap stays `want`: only that many bytes are written.
        uint64_t alloc = want < (128u * 1024u) ? (128u * 1024u) : want;
        uint8_t* h = (uint8_t*)KernelHeap::Alloc(alloc);
        if (h) { kb = h; cap = want; }
    }
    uint64_t off = pos;
    uint32_t gen = bgen;
    int32_t err = 0;
    if (!positional && !append) {
        uint32_t sg = 0;
        int rr = Ext4::WrReserve(bfd, bgen, count, &off, &sg);
        if (rr < 0) { if (kb != sb) KernelHeap::Free(kb); return rr; }
        gen = sg;
    }
    const uint8_t* src = (const uint8_t*)buf;
    uint64_t done = 0;
    while (done < count) {
        uint32_t n = (uint32_t)((count - done) < cap ? (count - done) : cap);
        // one copy of the whole piece. CopyFromUser checks each page and recovers from a fault, so a
        // munmap by a sibling thread that runs without kls stops the copy instead of taking a ring-0
        // fault.
        if (UAccess::CopyFromUser(kb, (uint64_t)(uintptr_t)(src + done), n) != 0) { err = -14; break; }
        int r = Ext4::WriteFd(bfd, gen, append, off + done, kb, n);
        if (r <= 0) { err = r ? r : -5; break; }
        done += (uint64_t)r;
        if (!positional) __atomic_add_fetch(&lfd->offset, (uint64_t)r, __ATOMIC_RELAXED);
        if ((uint32_t)r < n) break;
    }
    if (!positional && !append) Ext4::WrSettle(bfd, gen, off, count, done);
    if (kb != sb) KernelHeap::Free(kb);
    if (done) {
        if (g_ino_watches) lsx::ino_path_event(fd_path(lfd), IN_MODIFY);
    }
    return done ? (int32_t)done : err;
}
}  // namespace

int32_t LinuxSyscall::sys_read(int fd, uintptr_t buf, uint64_t count) {
    LinuxProcess* p = Current();
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS || !p->fds[fd].open) return -9; // ebadf

    LinuxFd* lfd = &p->fds[fd];
    // a cheap range check on the read path. without it a process could name a kernel
    // address and have the kernel fill it from a file. a per-page walk would cost too
    // much, so only the range is checked here.
    if (!UAccess::OutOk(buf, count)) return -14;   // -EFAULT
    // destination must be writable: a PROT_READ / PROT_NONE / unmapped buffer is
    // -EFAULT like linux, not a kernel panic on the first store.
    if (!user_dst_writable(p->task, p, buf, count)) return -14;
    uint8_t* dst = (uint8_t*)buf;

    // the type is read once: the elision gate saw a pipe or unix socket, but the fd may have
    // been closed and reused as a file since; anything else needs kls, taken here.
    const LinuxFdType rty = lfd->type;
    KlsRescue kls_rescue;
    kls_rescue.takeIf(elided_here() && rty != LFD_SOCKET && rty != LFD_PIPE && rty != LFD_INET &&
                      !(rty == LFD_EXT4 && ls_ext4rd_on()) &&
                      !(rty == LFD_KVFS && ls_kvfsio_on()) &&
                      !(rty == LFD_PTY_SLAVE && ls_ptyio_on()));   // the pty slave read runs without kls.

    switch (rty) {
        case LFD_MEMFD:
            return (int32_t)shm_io(p, fd, buf, count, nullptr, false);

        case LFD_DRM:        // the drm event stream
            return (int32_t)DriDev::Read(p, lfd, buf, count);

        case LFD_KCAST: {
            int32_t r = KCast::Read(p, lfd, buf, count);
            if (r == -11 && !(lfd->flags & L_O_NONBLOCK) && g_read_direct[SMP::CpuIndex()])
                return (int32_t)LinuxSyscall::DriPark((uint32_t)lfd->backend_fd, KCast::ReadReady, 12);
            return r;
        }

        case LFD_CONSOLE: {
            // a kpty session makes the console a real tty: line discipline, blocking
            // reads, eof on hangup. a blocking read with nothing queued parks and
            // re-issues exactly like an empty unix socket.
            if (Kpty::Active()) {
                Kpty::NoteSlaveUser((int)p->pgid);
                // pop into a kernel bounce buffer under the pty lock, then copy to the user
                // buffer after it is dropped: a fault on user memory with the irq-off lock
                // held would wedge the terminal. a bad buffer is rejected before anything
                // is consumed. a short read is fine for a tty.
                uint8_t kb[1024];
                int want = (int)(count > sizeof(kb) ? sizeof(kb) : count);
                if (want > 0 && !user_span_valid(p->task, buf, (uint64_t)want)) return -14;
                int r = Kpty::SlaveRead(kb, want);
                if (r > 0) for (int bi = 0; bi < r; bi++) dst[bi] = kb[bi];
                if (r == -11 && !(lfd->flags & L_O_NONBLOCK) && g_read_direct[SMP::CpuIndex()]) {
                    if (fd_wait_signal(p) == 1) return -4;
                    if (poll_try_deschedule(p, 0)) return 0;   // switched; frame rewritten
                    if (SMP::CpuIndex() == 0) pump_ui_throttled();
                    kls_relax_sleep_ms(1);
                    if (!current_syscall_frame) return -11;
                    current_syscall_frame->rip -= 2;
                    sig_leave_to_restart(p->task, current_syscall_frame->rip);
                    return rd_restart(0);   // re-issue read in place (rax = nr 0, or 19 in a readv)
                }
                return r;
            }
            // stdin - read from injection buffer (non-blocking)
            uint64_t read = 0;
            MmUserScope _um(p->task ? p->task->address_space : 0ull);
            while (read < count && stdin_head != stdin_tail) {
                if (!user_put(dst + read, &stdin_buf[stdin_tail], 1)) return read ? (int32_t)read : -14;
                read++;
                stdin_tail = (stdin_tail + 1) % STDIN_BUF_SIZE;
            }
            return (int32_t)read;
        }

        case LFD_PTY_SLAVE:
        case LFD_PTY_MASTER:
            if (elided_here() && ls_ptyio_on() && rty == LFD_PTY_SLAVE)   // the master side keeps kls.
                return pty_read_nokls(p, fd, buf, count);
            return pty_read(p, lfd, fd, buf, count, nullptr);

        case LFD_DEVKEXEC: {
            // wait for the bridged built-in to finish, then end of file
            int bpair = p->sid ? Kpty::FindBySession((int)p->sid) : -1;
            if (g_ptytrace) {
                static uint32_t kn = 0;
                if (kn++ < 40) {
                    SerialLogger::Log("[kexec] read pid="); SerialLogger::LogDec((int)p->pid);
                    SerialLogger::Log(" sid="); SerialLogger::LogDec((int)p->sid);
                    SerialLogger::Log(" pair="); SerialLogger::LogDec(bpair);
                    SerialLogger::Log(" busy="); SerialLogger::LogDec(bpair >= 0 && KernelProcesses::BridgeBusy(bpair) ? 1 : 0);
                    SerialLogger::Log("\r\n");
                }
            }
            if (bpair >= 0 && KernelProcesses::BridgeBusy(bpair)) {
                if (g_ptytrace) { SerialLogger::Log("[kexec] park flags="); SerialLogger::LogHex(lfd->flags); SerialLogger::Log(" direct="); SerialLogger::LogDec(g_read_direct[SMP::CpuIndex()] ? 1 : 0); SerialLogger::Log("\r\n"); }
                if (poll_signal_deliverable(p)) return -4;   // ctrl+c must reach the shell
                if (!(lfd->flags & L_O_NONBLOCK) && g_read_direct[SMP::CpuIndex()]) {
                    if (poll_try_deschedule(p, 0)) { if (g_ptytrace) SerialLogger::Log("[kexec] switched\r\n"); return 0; }
                    if (g_ptytrace) SerialLogger::Log("[kexec] inplace\r\n");
                    kls_relax_sleep_ms(2);
                    if (!current_syscall_frame) return -11;
                    current_syscall_frame->rip -= 2;
                    sig_leave_to_restart(p->task, current_syscall_frame->rip);
                    return rd_restart(0);
                }
                return -11;
            }
            return 0;
        }

        case LFD_KVFS: {
            // elided, no kls at all: the bytes land in a kernel bounce (one alloc, one
            // g_vfs_lock section per 4 MB) and are copied out under the caller's AS stripe;
            // KVFS's own cursor under g_vfs_lock orders concurrent reads.
            if (elided_here() && ls_kvfsio_on())
                return lsx::kvfs_read_user_nokls(p, lfd, dst, count);
            { int pr = read_lazy_unlocked(p, lfd, dst, count); if (pr != READ_LAZY_NOT_TAKEN) return pr; }
            // pread and what else still holds kls: the same way, KVFS::Read stored through the program's pointer
            return lsx::kvfs_read_user_nokls(p, lfd, dst, count);
        }

        case LFD_EXT4: {
            if (ls_ext4rd_on()) return ext4_read_user(p, lfd, buf, count, false, 0);   // no kls
            // ext4 reads go through the block layer (DMA), so it never gets a user address. the data is
            // bounced 16 KB at a time and copied out under mm, so a munmap that runs without kls cannot
            // remove the destination between pages.
            constexpr uint32_t EB = 16384;
            uint8_t ebf[EB];
            uint64_t edone = 0;
            while (edone < count) {
                uint32_t en = (uint32_t)((count - edone) < EB ? (count - edone) : EB);
                int r = Ext4::Read(lfd->backend_fd, ebf, en);
                if (r <= 0) return edone ? (int32_t)edone : r;
                {
                    MmUserScope _um(p->task ? p->task->address_space : 0ull);
                    if (!user_put(dst + edone, ebf, (uint64_t)r)) return edone ? (int32_t)edone : -14;
                }
                edone += (uint64_t)r;
                lfd->offset += (uint64_t)r;
                if ((uint32_t)r < en) break;
            }
            return (int32_t)edone;
        }

        case LFD_NETLINK: {
            if ((int64_t)count < 0) return -22;
            if (count > 0 && (uintptr_t)dst < 0x10000u) return -14;
            uint8_t kb[1024];
            int cap = count > sizeof(kb) ? (int)sizeof(kb) : (int)count;
            bool trunc = false;
            int r = lsnet::RecvEx(lfd, kb, cap, &trunc, nullptr);
            if (r < 0) return r;
            if (r > 0 && UAccess::CopyToUser((uint64_t)(uintptr_t)dst, kb, (uint32_t)r) != 0) return -14;
            return r;
        }

        // af_inet tcp/udp: recv through the bridge. nspr/necko reads sockets
        // via plain read() as often as recv(). a BLOCKING socket waits with the
        // eventfd discipline below (deschedule or breathe + retry).
        case LFD_INET: {
            InetRef ir;
            if (!fd_get_inet(p, fd, &ir)) return -9;
            // pinned, received into a kernel buffer, copied out with no net lock held. a read may
            // return less than asked, which tcp allows.
            uint8_t kb[4096];
            int want = count > sizeof(kb) ? (int)sizeof(kb) : (int)count;
            int r = LinuxNetBridge::Recv(ir.sd, kb, want, 0);
            if (r > 0) {
                const bool stream = !LinuxNetBridge::IsDgram(ir.sd);
                uint64_t got = 0;
                for (;;) {
                    { MmUserScope _um(p->task ? p->task->address_space : 0ull);
                      if (!user_put(dst + got, kb, (uint64_t)r)) { inet_put(ir.sd); return got ? (int32_t)got : -14; } }
                    got += (uint64_t)r;
                    // what else is already there goes with it
                    if (!stream || r != (int)sizeof(kb) || got >= count || got >= 65536) break;
                    r = LinuxNetBridge::Recv(ir.sd, kb, count - got > sizeof(kb) ? (int)sizeof(kb) : (int)(count - got), 0);
                    if (r <= 0) break;
                }
                r = (int)got;
            }
            const bool served = LinuxNetBridge::IsServed(ir.sd);
            inet_put(ir.sd);
            if (r == -11 && !(ir.flags & L_O_NONBLOCK) && served && g_read_direct[SMP::CpuIndex()])
                return unix_recv_wait(p, fd, 0);
            if (served && r != -11) p->poll_blocking = false;
            if (r == -11 && !(ir.flags & L_O_NONBLOCK) && g_read_direct[SMP::CpuIndex()]) {
                // a blocking socket must wait for data, not return EAGAIN: poll-driven programs
                // retry, but plain TLS clients do not, so a first read would fail.
                const uint32_t tmo = lfd->seals;   // SO_RCVTIMEO in ms
                if (tmo && !p->poll_blocking) { p->poll_blocking = true; p->poll_deadline_ms = Time::GetTicks() + tmo; }
                for (;;) {
                    if (poll_signal_deliverable(p)) { p->poll_blocking = false; return -4; }   // -EINTR
                    if (tmo && Time::GetTicks() >= p->poll_deadline_ms) { p->poll_blocking = false; return -11; }
                    if (poll_try_deschedule(p, 0)) return 0;     // switched; frame rewritten
                    if (SMP::CpuIndex() == 0) {
                        LinuxNetBridge::PumpTick();              // drain the nic while we wait
                        pump_ui_throttled();
                    }
                    kls_relax_sleep_ms(1);                       // breathe with the kls released
                    if (!fd_get_inet(p, fd, &ir)) return -9;
                    r = LinuxNetBridge::Recv(ir.sd, kb, want, 0);
                    if (r > 0) { MmUserScope _um(p->task ? p->task->address_space : 0ull); if (!user_put(dst, kb, (uint64_t)r)) r = -14; }
                    inet_put(ir.sd);
                    if (r != -11) { p->poll_blocking = false; return r; }
                }
            }
            return r;
        }

        // unix sockets + pipes: plain read() must work, not just recv() - the
        // missing case fell through to -EBADF (mirror of the sys_write gap that
        // broke nspr's PollableEvent). EAGAIN when empty: sockets are polled by
        // their owners (glib/nspr) before reading; a BLOCKING fd yields like the
        // inet path.
        case LFD_SOCKET:
        case LFD_PIPE: {
            SockRef sr;
            if (!fd_get_sock(p, fd, &sr)) return -9;
            int r = unix_recv_user(sr.sd, dst, count);
            fd_put_sock(sr.sd);
            if (r == -11 && !(sr.flags & L_O_NONBLOCK) && g_read_direct[SMP::CpuIndex()])
                return unix_recv_wait(p, fd, 0);
            p->poll_blocking = false;
            return r;
        }

        // eventfd read: returns the 8-byte counter and zeroes it (or returns 1
        // and decrements in semaphore mode). EAGAIN when the counter is 0 - the
        // event loop epoll_waits for EPOLLIN before reading.
        case LFD_EVENTFD: {
            int s = lfd->backend_fd;
            if (s < 0 || s >= EVENTFD_MAX || count < 8) return -22;  // einval
            uint64_t v = g_eventfd[s].counter;
            // a blocking eventfd read with a zero counter must wait until a write bumps it.
            // returning EAGAIN crashed webrender's compositor thread. an O_NONBLOCK fd still gets EAGAIN.
            if (v == 0 && !(lfd->flags & L_O_NONBLOCK)) {
                // restart nr 0 = x86_64 read (musl uses SYSCALL, so the frame
                // re-executes as an amd64 read).
                // no sibling to run: it handed EAGAIN to a blocking reader. the shared wait
                // re-issues the read instead.
                if (g_read_direct[SMP::CpuIndex()]) return unix_recv_wait(p, fd, 0);
                if (poll_try_deschedule(p, 0)) return 0;   // switched; frame rewritten
                if (SMP::CpuIndex() == 0) pump_ui_throttled();
                kls_relax_sleep_ms(1);
                return -11;
            }
            if (v == 0) return -11;   // O_NONBLOCK - genuine eagain
            uint64_t ret;
            if (g_eventfd[s].semaphore) { ret = 1; g_eventfd[s].counter = v - 1; }
            else                        { ret = v; g_eventfd[s].counter = 0; }
            if (UAccess::CopyToUser((uint64_t)(uintptr_t)dst, &ret, sizeof(ret)) != 0) return -14;   // SMAP
            // [evr] trace eventfd drains so we can see if the launcher's pump woke
            // and consumed its wakeup.
            if (g_fftrace && p->pid >= 100 && p->pid < 140) {
                SerialLogger::Log("[evr] pid="); SerialLogger::LogDec(p->pid);
                SerialLogger::Log(" fd="); SerialLogger::LogDec(fd);
                SerialLogger::Log(" was="); SerialLogger::LogDec((int)v);
                SerialLogger::Log("\r\n");
            }
            return 8;
        }

        // timerfd read: returns the 8-byte count of expirations since last read
        // (re-armed if periodic), then clears it. EAGAIN if not yet expired.
        //
        case LFD_TIMERFD: {
            int s = lfd->backend_fd;
            if (s < 0 || s >= TIMERFD_MAX || count < 8) return -22;
            timerfd_tick(s);
            uint64_t v = g_timerfd[s].expirations;
            // TFD_NONBLOCK or not: a plain read waits for the timer.
            if (v == 0 && !(lfd->flags & L_O_NONBLOCK) && g_read_direct[SMP::CpuIndex()]) return unix_recv_wait(p, fd, 0);
            if (v == 0) return -11;   // eagain
            g_timerfd[s].expirations = 0;
            if (UAccess::CopyToUser((uint64_t)(uintptr_t)dst, &v, sizeof(v)) != 0) return -14;   // SMAP
            return 8;
        }

        // inotify: whole events only; an empty queue parks a blocking reader
        // until a watch reports
        case LFD_INOTIFY: {
            if (!lsx::ino_pending(lfd->backend_fd)) {
                if (!(lfd->flags & L_O_NONBLOCK) && g_read_direct[SMP::CpuIndex()])
                    return unix_recv_wait(p, fd, 0);
                return -11;
            }
            const uint32_t cap = count < 4096 ? (uint32_t)count : 4096u;
            uint8_t* kb = (uint8_t*)KernelHeap::Alloc(4096);
            if (!kb) return -12;
            int got = lsx::ino_take(lfd->backend_fd, kb, cap);
            if (got > 0 && UAccess::CopyToUser((uint64_t)(uintptr_t)dst, kb, (uint32_t)got) != 0) got = -14;
            KernelHeap::Free(kb);
            return got ? got : -11;
        }

        case LFD_DEVNULL:
            // /dev/zero: an endless stream of zero bytes
            if (lfd->seals == 0x5A45524Fu || lfd->seals == 0x46554C4Cu) {   // zero, full
                if (count > 0x10000000ull) count = 0x10000000ull;
                // SMAP: dst is the caller's buffer. memset through it was a stray ring-0
                // store (linuxref: read of /dev/zero panicked with SMAP on). copy zeros from
                // a kernel chunk through CopyToUser; on a fault return what landed, the way
                // a read does.
                static const uint8_t zchunk[4096] = {0};   // rodata; 512 gave 512k CopyToUser calls for 256 MiB
                uint64_t done = 0;
                while (done < count) {
                    uint64_t n = count - done < sizeof(zchunk) ? count - done : (uint64_t)sizeof(zchunk);
                    if (UAccess::CopyToUser((uint64_t)(uintptr_t)dst + done, zchunk, n) != 0)
                        return done ? (int32_t)done : -14;
                    done += n;
                }
                return (int32_t)count;
            }
            return 0;

        // signalfd read: drain the pending signals matching this fd's watch mask
        // into signalfd_siginfo records (128 bytes each). EAGAIN when none pending.
        // draining consumes the pending bit so it is not also handler-delivered
        // (these are meant to be blocked signals).
        case LFD_SIGNALFD: {
            if (count < 128) return -22;   // -EINVAL: buffer too small
            uint64_t mask = lfd->offset;
            uint64_t avail = p->sig_pending & mask;
            if (avail == 0 && !(lfd->flags & L_O_NONBLOCK) && g_read_direct[SMP::CpuIndex()]) return unix_recv_wait(p, fd, 0);
            if (avail == 0) return -11;    // -EAGAIN
            uint64_t maxrec = count / 128;
            int64_t written = 0;
            uint8_t rec[128];
            for (int sig = 1; sig < 64 && (uint64_t)(written / 128) < maxrec; sig++) {
                if (!(avail & (1ull << sig))) continue;
                memset(rec, 0, sizeof(rec));
                *(uint32_t*)&rec[0] = (uint32_t)sig;   // ssi_signo
                plim::SigInfo si;
                if (plim::siginfo_take(SlotOf(p), sig, &si)) {
                    *(int32_t*)&rec[8]   = si.code;     // ssi_code
                    *(uint32_t*)&rec[12] = si.pid;      // ssi_pid
                    *(uint32_t*)&rec[16] = si.uid;      // ssi_uid
                    *(int32_t*)&rec[40]  = si.status;   // ssi_status
                    *(uint64_t*)&rec[56] = si.utime;    // ssi_utime
                    *(uint64_t*)&rec[64] = si.stime;    // ssi_stime
                }
                if (UAccess::CopyToUser((uint64_t)(uintptr_t)dst + (uint64_t)written, rec, 128) != 0) return -14;   // SMAP
                __atomic_and_fetch(&p->sig_pending, ~(1ull << sig), __ATOMIC_SEQ_CST);
                written += 128;
            }
            return (int32_t)written;
        }

        case LFD_DEVURANDOM: {
            // /dev/urandom + /dev/random: fill from the chacha20 crng (the same
            // source as getrandom(2)). always returns `count` bytes - urandom
            // never blocks, and even /dev/random is non-blocking on modern linux
            // once the pool is seeded. this is what lets NSS softoken seed its
            // rng and finish C_Initialize.
            if (count == 0) return 0;
            // SMAP: dst is the caller's buffer. fill a kernel bounce and copy it
            // out; crng_fill writing straight through dst was a stray ring-0
            // store (firefox/NSS seeds its RNG from /dev/urandom).
            {
                uint8_t rb[256];
                uint64_t done = 0;
                while (done < count) {
                    uint64_t n = count - done < sizeof(rb) ? count - done : (uint64_t)sizeof(rb);
                    int64_t r = LinuxSyscall::GetRandomBytes(rb, n);
                    if (r <= 0) return done ? (int32_t)done : -14;
                    if (UAccess::CopyToUser((uint64_t)(uintptr_t)dst + done, rb, (uint64_t)r) != 0)
                        return done ? (int32_t)done : -14;
                    done += (uint64_t)r;
                }
                return (int32_t)done;
            }
        }

        case LFD_BLOCKDEV: {
            int slot = lfd->backend_fd;
            if (slot < 0 || slot >= BLKFD_MAX || !g_blkfd[slot].used) return -9;
            BlkFd* b = &g_blkfd[slot];
            // through the bounce (blkfd_io_at): never dma into a user address
            (void)dst;
            int64_t r = blkfd_io_at(b, (uint64_t)buf, count > 0x7FFFF000ull ? 0x7FFFF000ull : count, lfd->offset, false);
            if (r > 0 && lfd->open && lfd->type == LFD_BLOCKDEV && lfd->backend_fd == slot) lfd->offset += (uint64_t)r;
            return (int32_t)r;
        }

        case LFD_DEVKSHELL: {
            // drain the captured output of the last command written. returns 0
            // at end of output, so a caller can read until eof exactly like a
            // pipe from popen.
            int slot = lfd->backend_fd;
            if (!g_kshell || slot < 0 || slot >= KSHELL_SESSIONS || !g_kshell[slot].used)
                return -9;
            KShellSession* s = &g_kshell[slot];
            int avail = s->out_len - s->out_pos;
            if (avail <= 0) return 0;
            int give = (int)count < avail ? (int)count : avail;
            if (give > 0 && UAccess::CopyToUser((uint64_t)(uintptr_t)dst, s->out + s->out_pos, (uint64_t)give) != 0)
                return -14;   // SMAP: declared copy-out
            s->out_pos += give;
            return (int32_t)give;
        }

        case LFD_PROC: {
            // /proc virtual files generated on demand from live process state. every
            // numeric directory is synthesized (linux pids for user tasks, scheduler
            // pids for kernel tasks); static /proc files still come from kvfs.
            char procdata[4096];
            int plen = 0;
            bool handled = false;
            LinuxProcess* curp = Current();

            // The path may be either /proc/... (legacy) or /system/proc/...
            // (post-translation).  Strip the /system prefix once if present so
            // the rest of this block can match against /proc/... uniformly.
            const char* pp = fd_path(lfd);
            if (ls_starts(pp, "/system/proc")) pp += 7;     // -> "/proc..."
            // [procrd] sampled proc-file reads when fftrace is on.
            { static uint64_t s_pr=0; if(g_fftrace && ((++s_pr)&0x3)==0){ SerialLogger::Log("[procrd] curp="); SerialLogger::LogHex((uint64_t)(uintptr_t)curp); SerialLogger::Log(" "); SerialLogger::Log(pp); SerialLogger::Log("\r\n"); } }

            if (ls_seq(pp, "/proc/stat")) {
                plen = proc_format_sys_stat(procdata, (int)sizeof(procdata));
                handled = true;
            } else if (ls_seq(pp, "/proc/diskstats")) {
                plen = proc_format_diskstats(procdata, (int)sizeof(procdata));
                handled = true;
            } else if (ls_seq(pp, "/proc/partitions")) {
                plen = proc_format_partitions(procdata, (int)sizeof(procdata));
                handled = true;
            } else if (ls_seq(pp, "/proc/loadavg")) {
                Scheduler::GetLoadAverageStr(procdata, (int)sizeof(procdata));
                while (procdata[plen]) plen++;
                handled = true;
            } else if (ls_seq(pp, "/proc/sys/kernel/random/uuid") || ls_seq(pp, "/proc/sys/kernel/random/boot_id")) {
                // uuid: a new one for every open file, boot_id: one per boot
                static char boot_id[40];
                bool boot = pp[24] == 'b';
                if (boot && !boot_id[0]) proc_format_uuid(boot_id);
                if (boot) { for (int i = 0; i < 38; i++) procdata[i] = boot_id[i]; }
                else if (lfd->offset) return 0;
                else proc_format_uuid(procdata);
                plen = 37;
                handled = true;
            } else if (ls_seq(pp, "/proc/net/dev")) {
                plen = proc_format_netdev(procdata, (int)sizeof(procdata));
                handled = true;
            } else if (ls_seq(pp, "/proc/uptime")) {
                plen = proc_format_uptime(procdata, (int)sizeof(procdata));
                handled = true;
            } else if (ls_seq(pp, "/proc/fdpath")) {
                FdPathStats fs;
                fd_path_stats(&fs);
                ProcBuf w{procdata, 0, (int)sizeof(procdata)};
                pb_s(&w, "live="); pb_u(&w, fs.live);
                pb_s(&w, " pending="); pb_u(&w, fs.pending);
                pb_s(&w, " allocs="); pb_u(&w, fs.allocs);
                pb_s(&w, "\n");
                plen = w.n;
                handled = true;
            } else if (ls_seq(pp, "/proc/meminfo")) {
                // read live from the pmm every time.
                plen = MemAcct::FormatMeminfo(procdata, (int)sizeof(procdata));
                // kurono extras: the task manager's memory split.
                MemAcct::SysMem m; MemAcct::QuerySystem(&m);
                ProcBuf w{procdata, plen, (int)sizeof(procdata)};
                pb_s(&w, "KuronoHeapArena:\t"); pb_u(&w, m.heap_arena_kb); pb_s(&w, " kB\n");
                pb_s(&w, "KuronoKmemx:\t");     pb_u(&w, m.kmemx_pool_kb); pb_s(&w, " kB\n");
                pb_s(&w, "KuronoInstalledRam:\t"); pb_u(&w, m.installed_kb); pb_s(&w, " kB\n");
                plen = w.n;
                handled = true;
            } else if (ls_seq(pp, "/proc/mounts") || ls_seq(pp, "/proc/self/mounts")) {
                // mount table: nothing on /dev/sd* or nvme is mounted by linux programs, so
                // fsck and ntfsfix may safely open them. reporting /dev/sda1 as root would make
                // every repair tool refuse the disk.
                ProcBuf w{procdata, 0, (int)sizeof(procdata)};
                pb_s(&w, "kvfs / kvfs rw,relatime 0 0\n"
                         "proc /proc proc rw,nosuid,nodev,noexec,relatime 0 0\n"
                         "sysfs /sys sysfs rw,nosuid,nodev,noexec,relatime 0 0\n"
                         "devtmpfs /dev devtmpfs rw,nosuid,mode=755 0 0\n"
                         "tmpfs /tmp tmpfs rw,nosuid,nodev 0 0\n");
                plen = w.n;
                handled = true;
            } else if (ls_seq(pp, "/proc/self/mountinfo")) {
                // glib, java and python read this file to find the mounts, so it has to list them.
                ProcBuf w{procdata, 0, (int)sizeof(procdata)};
                pb_s(&w, "1 0 0:1 / / rw,relatime - kvfs kvfs rw\n"
                         "2 1 0:2 / /proc rw,nosuid,nodev,noexec,relatime - proc proc rw\n"
                         "3 1 0:3 / /sys rw,nosuid,nodev,noexec,relatime - sysfs sysfs rw\n"
                         "4 1 0:4 / /dev rw,nosuid - devtmpfs devtmpfs rw,mode=755\n"
                         "5 1 0:5 / /tmp rw,nosuid,nodev - tmpfs tmpfs rw\n");
                plen = w.n;
                handled = true;
            } else if (ls_seq(pp, "/proc/self/cgroup")) {
                ProcBuf w{procdata, 0, (int)sizeof(procdata)};
                pb_s(&w, "0::/\n");
                plen = w.n;
                handled = true;
            } else if (ls_seq(pp, "/proc/filesystems")) {
                ProcBuf w{procdata, 0, (int)sizeof(procdata)};
                pb_s(&w, "nodev\tproc\n"
                         "nodev\tsysfs\n"
                         "nodev\tdevtmpfs\n"
                         "nodev\ttmpfs\n"
                         "\text4\n"
                         "\tfat32\n"
                         "\tkvfs\n");
                plen = w.n;
                handled = true;
            } else if (ls_seq(pp, "/proc/self/maps") && curp) {
                ProcBuf w{procdata, 0, (int)sizeof(procdata)};
                // print the user stack in /proc/self/maps, because musl finds its stack by looking
                // for the range containing the stack pointer. without it gecko's main thread hung early.
                uint64_t stk_top = curp->task ? curp->task->user_stack_top : 0;
                if (stk_top) {
                    uint64_t stk_top_pg = (stk_top + PAGE_SIZE) & ~(uint64_t)(PAGE_SIZE - 1);
                    uint64_t stk_base   = stk_top_pg - (8ULL * 1024 * 1024);
                    pb_hex(&w, stk_base); pb_s(&w, "-"); pb_hex(&w, stk_top_pg);
                    pb_s(&w, " rw-p 00000000 00:00 0                          [stack]\n");
                }
                // anonymous heap region
                pb_hex(&w, curp->brk_base); pb_s(&w, "-"); pb_hex(&w, curp->brk_current);
                pb_s(&w, " rw-p 00000000 00:00 0                          [heap]\n");
                plen = w.n;
                handled = true;
            } else {
                ProcRef ref;
                if (proc_resolve(pp, curp, &ref) && ref.leaf && ref.leaf[0]) {
                    const char* leaf = ref.leaf;
                    if (ls_seq(leaf, "status")) {
                        plen = proc_format_status(ref, procdata, (int)sizeof(procdata));
                        handled = true;
                    } else if (ls_seq(leaf, "stat")) {
                        plen = proc_format_stat(ref, procdata, (int)sizeof(procdata));
                        handled = true;
                    } else if (ls_seq(leaf, "statm")) {
                        plen = proc_format_statm(ref, procdata, (int)sizeof(procdata));
                        handled = true;
                    } else if (ls_seq(leaf, "cmdline")) {
                        // the NUL-joined argv the process was started with, exactly
                        // like linux. kthreads have an empty cmdline.
                        ProcBuf w{procdata, 0, (int)sizeof(procdata)};
                        if (!ref.kernel && ref.lp) {
                            int cs = proc_slot_of(ref.lp);
                            // under ProcGuard (off-kls writers swap pointer/len).
                            int got = cs >= 0 ? proc_cmdline_snapshot(cs, w.b + w.n, w.mx - 1 - w.n) : 0;
                            if (got > 0) {
                                w.n += got;
                            } else {
                                pb_s(&w, ref.lp->name);
                                if (w.n + 1 < w.mx) w.b[w.n++] = 0;
                            }
                            w.b[w.n] = 0;
                        }
                        plen = w.n; handled = true;
                    } else if (ls_seq(leaf, "comm")) {
                        ProcBuf w{procdata, 0, (int)sizeof(procdata)};
                        const char* nm = ref.kernel ? (ref.has_snap && ref.snap.name[0] ? ref.snap.name : "ktask")
                                                    : (ref.lp ? ref.lp->name : "process");
                        // linux comm is the executable's basename, at most 15 chars.
                        const char* base = nm;
                        for (const char* q = nm; *q; q++) if (*q == '/') base = q + 1;
                        char cb[16]; int cn = 0;
                        while (base[cn] && cn < 15) { cb[cn] = base[cn]; cn++; }
                        cb[cn] = 0;
                        pb_s(&w, cb);
                        pb_s(&w, "\n");
                        plen = w.n; handled = true;
                    } else if (ls_seq(leaf, "exe")) {
                        ProcBuf w{procdata, 0, (int)sizeof(procdata)};
                        if (!ref.kernel && ref.lp) {
                            if (ref.lp->task && ref.lp->task->exe_path[0]) pb_s(&w, ref.lp->task->exe_path);
                            else { pb_s(&w, "/system/bin/"); pb_s(&w, ref.lp->name); }
                        }
                        plen = w.n; handled = true;
                    } else if (ls_seq(leaf, "cwd")) {
                        ProcBuf w{procdata, 0, (int)sizeof(procdata)};
                        if (ref.kernel) pb_s(&w, "/");
                        else if (ref.lp) pb_s(&w, ref.lp->cwd);
                        plen = w.n; handled = true;
                    } else if (ls_seq(leaf, "uid_map") || ls_seq(leaf, "gid_map")) {
                        // the initial namespace: every id maps to itself
                        ProcBuf w{procdata, 0, (int)sizeof(procdata)};
                        pb_s(&w, "         0          0 4294967295\n");
                        plen = w.n; handled = true;
                    } else if (ls_seq(leaf, "setgroups")) {
                        ProcBuf w{procdata, 0, (int)sizeof(procdata)};
                        pb_s(&w, "allow\n");
                        plen = w.n; handled = true;
                    }
                }
            }

            if (!handled) {
                if (proc_numeric_pid_gone(fd_path(lfd))) return -3;   // ESRCH: it ended after open
                // Fall back to the KVFS-backed copy populated by ProcFS at boot
                // (e.g. /proc/cpuinfo, /proc/meminfo, /proc/version, /proc/uptime,
                //  /proc/loadavg, /proc/mounts, /proc/net/dev). Re-open lazily.
                int kfd = KVFS::Open(fd_path(lfd), 1);
                if (kfd >= 0) {
                    // honour the file offset on every read. the backing file starts at zero, so without the seek
                    // every read returns the first bytes and the file never reaches end of file.
                    KVFS::Seek(kfd, (int32_t)lfd->offset, 0);
                    int r = KVFS::Read(kfd, dst, (uint32_t)count);
                    KVFS::Close(kfd);
                    if (r > 0) { lfd->offset += (uint64_t)r; return r; }
                    return 0;
                }
                return 0;
            }
            // honour offset for repeated reads (so cat/strings see EOF)
            int avail = plen - (int)lfd->offset;
            if (avail <= 0) return 0;
            int n = (int)count < avail ? (int)count : avail;
            if (UAccess::CopyToUser((uint64_t)(uintptr_t)dst, procdata + (int)lfd->offset, (uint64_t)n) != 0) return -14;   // SMAP
            lfd->offset += n;
            return n;
        }

        default:
            return -9;
    }
}

// a temporary probe that copies firefox log-file writes to serial, only lines with the log
// prefix. remove it before committing.
static void mozlog_probe(LinuxProcess* p, LinuxFd* lfd, const uint8_t* src, uint64_t count) {
    return;  // DISABLED: serial-dumping firefox gecko-log writes (~8.7ms/line
             // ring-0 UART busy-wait at 115200 baud) throttles firefox to a near-halt.
             // flip the guard below to fish socket-transport (nsSocketTransport) lines
             // out of a .moz_log sink for a targeted trace only.
    {
        if (!p || p->pid < 100 || p->pid >= 140 || !lfd || !src || count < 8) return;
        static int nmzl = 0;
        if (nmzl >= 300) return;
        uint64_t scan = count < 400 ? count : 400;
        bool hit = false;
        for (uint64_t i = 0; i + 7 < scan && !hit; i++) {
            if ((src[i]=='o'&&src[i+1]=='c'&&src[i+2]=='k'&&src[i+3]=='e'&&src[i+4]=='t'&&src[i+5]=='T') ||
                (src[i]=='o'&&src[i+1]=='l'&&src[i+2]=='l'&&src[i+3]=='a'&&src[i+4]=='b'&&src[i+5]=='l') ||
                (src[i]=='S'&&src[i+1]=='T'&&src[i+2]=='S'&&src[i+3]==' '))
                hit = true;
        }
        if (!hit) return;
        nmzl++;
        SerialLogger::Log("[mzl] ");
        char b[2] = {0, 0};
        for (uint64_t i = 0; i < scan; i++) {
            char c = (char)src[i];
            if (c == '\n') break;
            b[0] = (c >= 32 && c < 127) ? c : '.';
            SerialLogger::Log(b);
        }
        SerialLogger::Log("\r\n");
        return;
    }
    if (!p || p->pid < 100 || p->pid >= 140 || !lfd || !src || count < 1) return;
    // dump (a) the FIRST write to each file (offset 0) so we see every file firefox
    // creates + its first bytes -> spot the MOZ_LOG file, and (b) any later write
    // carrying a gecko-log line ("] D/" / "] V/" etc.).
    bool dump = (lfd->offset == 0);
    if (!dump) {
        // gecko log lines are "...]: <level>/<module> msg" - match the "]: "
        // delimiter so EVERY log line (not just the first write) is dumped.
        uint64_t scan = count < 300 ? count : 300;
        for (uint64_t i = 0; i + 2 < scan; i++) {
            if (src[i] == ']' && src[i+1] == ':' && src[i+2] == ' ') { dump = true; break; }
        }
    }
    if (!dump) return;
    SerialLogger::Log("[mozw p="); SerialLogger::LogDec(p->pid);
    SerialLogger::Log("] ");
    uint64_t lim = count < 400 ? count : 400;
    for (uint64_t i = 0; i < lim; i++) {
        char c = (char)src[i];
        char s[2] = { (c == '\n' || (c >= 32 && c < 127)) ? c : '.', 0 };
        SerialLogger::Log(s);
    }
    SerialLogger::Log("\r\n");
}

int32_t LinuxSyscall::sys_write(int fd, uintptr_t buf, uint64_t count) {
    LinuxProcess* p = Current();
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS || !p->fds[fd].open) return -9;

    LinuxFd* lfd = &p->fds[fd];
    // UACCESS: same range gate in the read direction. Without it a process could
    // point write() at kernel memory and exfiltrate it to a file or socket - the
    // info-leak half of the same hole.
    if (!UAccess::AccessOk(buf, count)) return -14;   // -EFAULT
    if (count > 0x7FFFF000ull) count = 0x7FFFF000ull;   // linux's MAX_RW_COUNT: the count is an int32 below
    const uint8_t* src = (const uint8_t*)buf;
    const LinuxFdType wty = lfd->type;   // read once, see sys_read
    KlsRescue kls_rescue;
    kls_rescue.takeIf(elided_here() && wty != LFD_SOCKET && wty != LFD_PIPE && wty != LFD_INET &&
                      !(wty == LFD_EXT4 && ls_ext4wr_on()) &&
                      !(wty == LFD_KVFS && ls_kvfsio_on()) &&
                      !(wty == LFD_PTY_SLAVE && ls_ptyio_on()) &&      // the pty slave write runs without kls, the master keeps it.
                      !(ls_wstub_on() && (wty == LFD_DEVNULL || wty == LFD_DEVURANDOM ||
                                          wty == LFD_SIGNALFD)));       // a state-free sink, so no kls is needed.

    // firefox writes a huge debug log to a file even when it points at /dev/null, because
    // it appends a suffix. a path ending in .moz_log is a throwaway sink, so the write is
    // dropped and reported as success.
    if ((lfd->type == LFD_KVFS || lfd->type == LFD_EXT4) && fd_path(lfd)[0]) {
        int pl = ls_slen(fd_path(lfd));
        if (pl >= 8) {
            const char* suf = ".moz_log";
            bool m = true;
            for (int i = 0; i < 8; i++) if (fd_path(lfd)[pl - 8 + i] != suf[i]) { m = false; break; }
            if (m) { lfd->offset += count; return (int32_t)count; }
        }
    }

    if (plim::fsize_limited() && (wty == LFD_KVFS || wty == LFD_EXT4)) {   // RLIMIT_FSIZE
        const int32_t pos = sys_lseek(fd, 0, 1);   // the file position is the backend's
        uint64_t at = pos > 0 ? (uint64_t)pos : 0;
        if ((lfd->flags & 0x400) && wty == LFD_KVFS) {   // O_APPEND writes at the end
            int sz = KVFS::GetFileSize(fd_path(lfd));
            if (sz > 0) at = (uint64_t)sz;
        }
        int64_t a = plim::fsize_allow(p, at, count);
        if (a < 0) return (int32_t)a;
        count = (uint64_t)a;
    }

    switch (wty) {
        case LFD_MEMFD:
            return (int32_t)shm_io(p, fd, buf, count, nullptr, true);

        case LFD_CONSOLE: {
            // kpty session: bytes go to the terminal (master side), through the
            // output processing of the line discipline. a full ring blocks the writer
            // (the terminal drains it every frame); after 4 s with no reader the rest
            // is dropped so a closed terminal can never wedge a program.
            if (Kpty::Active()) {
                Kpty::NoteSlaveUser((int)p->pgid);
                // the user bytes are copied into a kernel bounce buffer BEFORE the pty lock is
                // taken (no faultable access under the irq-off lock); a bad span is EFAULT up
                // front, before any output.
                if (!user_span_valid(p->task, buf, count)) return -14;
                uint8_t kb[1024];
                uint64_t done = 0, t0 = Timer::GetRealMs64();
                while (done < count) {
                    uint64_t chunk = count - done; if (chunk > sizeof(kb)) chunk = sizeof(kb);
                    for (uint64_t bi = 0; bi < chunk; bi++) kb[bi] = src[done + bi];
                    int r = Kpty::SlaveWrite(kb, (int)chunk);
                    if (r > 0) { done += (uint64_t)r; t0 = Timer::GetRealMs64(); continue; }
                    if (lfd->flags & L_O_NONBLOCK) return done ? (int32_t)done : -11;
                    if (Timer::GetRealMs64() - t0 > 4000) break;
                    if (SMP::CpuIndex() == 0) pump_ui_throttled();
                    kls_relax_sleep_ms(2);
                }
                return (int32_t)count;
            }
            // stdout and stderr go to the console ring buffer and to serial. the ring is the
            // single-session path (kurono.pty=0). a program with a pty or a capture pair never gets here.
            char cb[256];
            for (uint64_t i = 0; i < count; i++) {
                if (i % sizeof(cb) == 0) {
                    const uint64_t n = count - i < sizeof(cb) ? count - i : sizeof(cb);
                    if (UAccess::CopyFromUser(cb, buf + i, n) != 0) return i ? (int32_t)i : -14;
                }
                char c = cb[i % sizeof(cb)];
                // write to capture buffer
                int next = (console_head + 1) % CONSOLE_BUF_SIZE;
                if (g_pty_legacy && next != console_tail) {
                    console_buf[console_head] = c;
                    console_head = next;
                }
                // also echo to serial for debugging
                char s[2] = { c, 0 };
                SerialLogger::Log(s);
            }
            return (int32_t)count;
        }

        case LFD_PTY_SLAVE:
        case LFD_PTY_MASTER:
            if (elided_here() && ls_ptyio_on() && wty == LFD_PTY_SLAVE)   // the master write keeps kls.
                return pty_write_nokls(p, fd, buf, count);
            return pty_write(p, lfd, fd, buf, count, nullptr);

        case LFD_DEVKEXEC: {
            char line[256];
            uint64_t n = count < sizeof(line) - 1 ? count : sizeof(line) - 1;
            if (!user_span_valid(p->task, buf, n)) return -14;
            // the lock covers the copy only. never hold it through the approval prompt below. a kls
            // holder whose address space shares the lock would wait on a person, and then this cpu could
            // wait for kls from that same cpu (3 to 16 s freezes).
            // kurono.kexec.mmhold=1 holds it through the prompt.
            const uint64_t kas = p->task ? p->task->address_space : 0ull;
            static int s_mmhold = -1;
            if (s_mmhold < 0) s_mmhold = ls_boot_flag("kurono.kexec.mmhold=1") ? 1 : 0;
            MmUserScope _old(s_mmhold ? kas : MmUserScope::NONE);
            { MmUserScope _um(kas);
              if (!user_get(line, src, n)) return -14; }
            while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) n--;
            line[n] = 0;
            if (n == 0) return (int32_t)count;
            if (line[0] == '!') {                          // "!cancel"
                int cp = p->sid ? Kpty::FindBySession((int)p->sid) : -1;
                if (cp >= 0) KernelProcesses::BridgeCancel(cp);
                return (int32_t)count;
            }
            // a ring-3 shell can ask the kernel to run a built-in. privileged ones (package
            // install, reboot, mounts, driver ops, system settings) need approval; sudo and
            // ken route through the gate themselves. [oc] logs opencode input and the gate answer.
            const bool oc_cmd = line[0] == 'o' && line[1] == 'p' && line[2] == 'e' && line[3] == 'n' &&
                                line[4] == 'c' && line[5] == 'o' && line[6] == 'd' && line[7] == 'e' &&
                                (line[8] == 0 || line[8] == ' ');
            if (oc_cmd) OpenCodeHost::NoteTyped();
            if (AdminGate::ShellLineAsks(line) &&
                !AdminGate::Authorize("terminal command", line)) {
                if (oc_cmd) OpenCodeHost::NoteApproval(false);
                return -1;   // -EPERM
            }
            if (oc_cmd) OpenCodeHost::NoteApproval(true);
            int pair = p->sid ? Kpty::FindBySession((int)p->sid) : -1;
            int slot = pair >= 0 ? KernelProcesses::RunShellCommandBridge(line, pair) : -1;
            if (slot < 0) return -16;                      // EBUSY: no tty or every launcher busy
            return (int32_t)count;
        }

        case LFD_KVFS: {
            // an approval-gated path takes kls again before the approval handshake, so the prompt runs
            // under the serializer. the ext4 write below follows the same rule. every other kvfs write runs
            // without kls: KVFS::Write bounces the user bytes under MmUserScope and takes g_vfs_lock only
            // for the node access.
            if (AdminGate::PathNeedsElevation(fd_path(lfd))) {
                if (elided_here()) kls_rescue.take();
                if (!AdminGate::AuthorizePathWrite(fd_path(lfd), "write")) return -1;
            }
            mozlog_probe(p, lfd, src, count);   // captures MOZ_LOG file writes.
            Process* wt = Scheduler::GetCurrentProcess();
            int r = KVFS::Write(lfd->backend_fd, src, (uint32_t)count, wt && wt->is_user());
            if (r > 0) __atomic_add_fetch(&lfd->offset, (uint64_t)r, __ATOMIC_RELAXED);
            // a kvfs code is not an errno: a full disk reached programs as E2BIG
            if (r == KVFS_ERR_NO_MEM || r == KVFS_ERR_FULL) return -28;   // ENOSPC
            if (r == KVFS_ERR_PERM) return -9;                            // not open for writing
            return r;
        }

        case LFD_EXT4: {
            if (AdminGate::PathNeedsElevation(fd_path(lfd))) {
                // the approval prompt keeps the serializer. the write itself also works with kls held.
                if (elided_here()) kls_rescue.take();
                if (!AdminGate::AuthorizePathWrite(fd_path(lfd), "write")) return -1;
            }
            mozlog_probe(p, lfd, src, count);   // records MOZ_LOG file writes.
            if (ls_ext4wr_on()) return ext4_write_user(p, lfd, buf, count, false, 0);   // writer token, no kls
            // driver safety: the user bytes are copied into a kernel bounce under mm, then only kernel
            // memory goes to the block layer.
            constexpr uint32_t EB = 16384;
            uint8_t ebf[EB];
            uint64_t edone = 0;
            while (edone < count) {
                uint32_t en = (uint32_t)((count - edone) < EB ? (count - edone) : EB);
                if (UAccess::CopyFromUser(ebf, buf + edone, en) != 0) return edone ? (int32_t)edone : -14;
                int r = Ext4::Write(lfd->backend_fd, ebf, en);
                if (r <= 0) return edone ? (int32_t)edone : r;
                edone += (uint64_t)r;
                lfd->offset += (uint64_t)r;
                if ((uint32_t)r < en) break;
            }
            return (int32_t)edone;
        }

        case LFD_NETLINK: {
            uint8_t kb[256];
            int nn = count > sizeof(kb) ? (int)sizeof(kb) : (int)count;
            if (nn < 16) return -22;
            if (UAccess::CopyFromUser(kb, (uint64_t)(uintptr_t)src, (uint32_t)nn) != 0) return -14;
            return lsnet::Send(lfd, kb, nn);
        }

        // af_inet tcp/udp: send through the bridge. -EAGAIN passes through - 
        // necko writes are poll-driven, the caller retries on POLLOUT.
        case LFD_INET: {
            InetRef ir;
            if (!fd_get_inet(p, fd, &ir)) return -9;
            InetGuard ig{ir.sd};
            LinuxIovec one;
            one.iov_base = (decltype(one.iov_base))(uintptr_t)src;
            one.iov_len = count;
            if (LinuxNetBridge::IsDgram(ir.sd)) return inet_send_dgram(ir.sd, &one, 1, nullptr, 0);
            if (LinuxNetBridge::WaitsOnFull(ir.sd))
                return inet_send_served(p, fd, ir, &one, 1, 0, g_write_direct[SMP::CpuIndex()] ? 1 : 0);
            return inet_send_user(ir.sd, src, count, nullptr, 0);
        }

        // plain write on a unix socket or pipe must work, not just send. without this case
        // every write returned bad descriptor, so firefox's socket thread lost its wake mechanism.
        case LFD_SOCKET:
        case LFD_PIPE: {
            SockRef sr;
            if (!fd_get_sock(p, fd, &sr)) return -9;
            if (g_pipe_block && count && UnixSocket::IsStream(sr.sd)) {
                LinuxIovec one; one.iov_base = (decltype(one.iov_base))(uintptr_t)src; one.iov_len = count;
                int w = unix_send_served(p, sr, &one, 1, 0, g_write_direct[SMP::CpuIndex()] ? 1 : 0);
                // full: give this pipe a bigger ring and go on before sleeping
                if (w == UNIX_PARK && UnixSocket::GrowPeerRing(sr.sd))
                    w = unix_send_served(p, sr, &one, 1, 0, g_write_direct[SMP::CpuIndex()] ? 1 : 0);
                fd_put_sock(sr.sd);
                return w == UNIX_PARK ? unix_send_wait(p, fd, 1) : w;
            }
            int r = unix_send_user(sr.sd, src, count);
            fd_put_sock(sr.sd);
            // a blocking write into a full pipe must wait for room. returning EAGAIN made a large
            // pipeline lose everything past the first buffer. nothing was written, so the write is
            // re-issued on wake.
            if (r == -11 && g_pipe_block && !(sr.flags & L_O_NONBLOCK) && g_write_direct[SMP::CpuIndex()])
                return unix_send_wait(p, fd, 1);
            // a write with no reader left: EPIPE and SIGPIPE, as on linux
            // (`yes | head -1` ends on the signal)
            if (r == -32 && g_pipe_block) sig_post(p, 13);
            return r;
        }

        // eventfd write: adds an 8-byte value to the counter, making the fd
        // readable (EPOLLIN). this is how glib's main loop wakes its epoll. an
        // add of 0 is a no-op; UINT64_MAX is rejected per the eventfd(2) abi.
        //
        case LFD_EVENTFD: {
            int s = lfd->backend_fd;
            if (s < 0 || s >= EVENTFD_MAX || count < 8) return -22;  // einval
            uint64_t add;
            if (UAccess::CopyFromUser(&add, (uint64_t)(uintptr_t)src, sizeof(add)) != 0) return -14;   // SMAP
            if (add == 0xFFFFFFFFFFFFFFFFULL) return -22;
            // saturate at UINT64_MAX-1 rather than overflow-wrap
            if (g_eventfd[s].counter + add < g_eventfd[s].counter)
                g_eventfd[s].counter = 0xFFFFFFFFFFFFFFFEULL;
            else
                g_eventfd[s].counter += add;
            g_eventfd[s].seq++;
            // the eventfd is readable: wake any poll, ppoll or epoll waiter parked on it at
            // once, like linux waking the fd wait queue from the writer. it is used by glib's
            // GMainContext, chromium's MessagePump and IPC channel wakeups.
            poll_wake_eventfd(s);
            // [evw] trace the MessagePump wakeup write so we can see whether the
            // launcher's wakeup eventfd is being signaled.
            if (false && p->pid >= 100 && p->pid < 140) {
                SerialLogger::Log("[evw] pid="); SerialLogger::LogDec(p->pid);
                SerialLogger::Log(" fd="); SerialLogger::LogDec(fd);
                SerialLogger::Log(" cnt="); SerialLogger::LogDec((int)g_eventfd[s].counter);
                SerialLogger::Log("\r\n");
            }
            return 8;
        }

        case LFD_BLOCKDEV: {
            // writes are clamped to the partition window, so a tool aimed at
            // /dev/sda1 cannot scribble into sda2.
            int slot = lfd->backend_fd;
            if (slot < 0 || slot >= BLKFD_MAX || !g_blkfd[slot].used) return -9;
            BlkFd* b = &g_blkfd[slot];
            // through the bounce (blkfd_io_at): never dma from a user address
            (void)src;
            int64_t r = blkfd_io_at(b, (uint64_t)buf, count > 0x7FFFF000ull ? 0x7FFFF000ull : count, lfd->offset, true);
            if (r > 0) lfd->offset += (uint64_t)r;
            return (int32_t)r;
        }

        case LFD_DEVKSHELL: {
            // one write == one command. the trailing newline a caller naturally
            // sends is stripped, and the command runs here rather than lazily on
            // read so the write itself reports a full buffer.
            int slot = lfd->backend_fd;
            if (!g_kshell || slot < 0 || slot >= KSHELL_SESSIONS || !g_kshell[slot].used)
                return -9;
            KShellSession* s = &g_kshell[slot];
            // a command of this session is still running (kls is released across
            // it): a second writer on a shared fd must not rewrite cmd under it.
            if (s->busy) return -16;                             // -EBUSY
            uint64_t off = 0;
            s->status_mode = false;
            // SMAP: copy the command in once (bounded) instead of walking the raw
            // user pointer; the 0x01 status byte is then examined in kernel memory.
            uint64_t cnt = count; if (cnt > KSHELL_CMD_MAX) cnt = KSHELL_CMD_MAX;
            if (cnt && UAccess::CopyFromUser(s->cmd, (uint64_t)(uintptr_t)src, cnt) != 0) return -14;
            // a leading 0x01 asks for the \x02<exit>\x02 trailer. ksh-run uses
            // it; a plain `echo cmd >&3` gets the historical text-only reply.
            if (cnt > 0 && s->cmd[0] == 0x01) { s->status_mode = true; off = 1; }
            uint64_t n = cnt - off;
            if (n > KSHELL_CMD_MAX - 1) n = KSHELL_CMD_MAX - 1;
            if (off) __builtin_memmove(s->cmd, s->cmd + 1, n);
            s->cmd[n] = 0;
            while (n > 0 && (s->cmd[n-1] == '\n' || s->cmd[n-1] == '\r' ||
                             s->cmd[n-1] == ' '  || s->cmd[n-1] == '\t'))
                s->cmd[--n] = 0;
            kshell_run(slot);
            return (int32_t)count;
        }

        case LFD_DEVNULL:
            // /dev/kmsg ("KMSG" in seals): a write is one kernel log line, as on
            // linux (scripts and headless tests log into dmesg / the serial
            // log). a leading "<N>" priority is dropped, control bytes become
            // spaces, at most 400 bytes per line.
            if (lfd->seals == 0x46554C4Cu && count > 0) return -28;   // /dev/full: ENOSPC
            if (lfd->seals == 0x4B4D5347u && count > 0) {
                char in[408]; const uint64_t whole = count;
                if (count > sizeof(in)) count = sizeof(in);
                if (UAccess::CopyFromUser(in, buf, count) != 0) return -14;
                const char* src = in;
                char ln[408]; int k = 0; uint64_t i = 0;
                if (src[0] == '<') { uint64_t j = 1; while (j < count && j < 5 && src[j] >= '0' && src[j] <= '9') j++; if (j < count && src[j] == '>') i = j + 1; }
                for (; i < count && k < 400; i++) {
                    char c = (char)src[i];
                    if (c == '\n' && i + 1 == count) break;
                    ln[k++] = ((uint8_t)c < 0x20 || c == 0x7F) ? ' ' : c;
                }
                ln[k] = 0;
                SerialLogger::Log("[kmsg] pid="); SerialLogger::LogDec((int)p->pid);
                SerialLogger::Log(": "); SerialLogger::Log(ln); SerialLogger::Log("\r\n");
                return (int32_t)whole;
            }
            return (int32_t)count;
        case LFD_SIGNALFD:   // writes to a signalfd are meaningless; swallow
        case LFD_DEVURANDOM: // writing entropy to /dev/(u)random succeeds on linux
            return (int32_t)count;

        default:
            return -9;
    }
}

// SMAP: a readv/writev iovec array is user memory. copy it into kernel memory
// once so walking the vectors never touches the caller's array (the data
// buffers still go through sys_read/sys_write, which copy via UAccess; an AC
// window cannot span them because a read may park). 16 vectors fit on the
// stack, the rare larger call takes a heap block.
namespace {
struct IovecKernelCopy {
    LinuxIovec  small[16];
    LinuxIovec* p;
    IovecKernelCopy(uintptr_t iov, uint64_t cnt, bool* ok) : p(small) {
        *ok = false;
        if (cnt > 16) {
            p = (LinuxIovec*)KernelHeap::Alloc(cnt * sizeof(LinuxIovec));
            if (!p) return;
        }
        if (UAccess::CopyFromUser(p, iov, cnt * sizeof(LinuxIovec)) != 0) return;
        *ok = true;
    }
    ~IovecKernelCopy() { if (p != small) KernelHeap::Free(p); }
    IovecKernelCopy(const IovecKernelCopy&) = delete;
    IovecKernelCopy& operator=(const IovecKernelCopy&) = delete;
};
}  // namespace

int32_t LinuxSyscall::sys_writev(int fd, uintptr_t iov, uint64_t iovcnt) {
    const int wci = SMP::CpuIndex();
    const bool direct = g_writev_direct[wci];
    g_writev_direct[wci] = false;   // pwritev and nested callers never park
    // validate the iovec array itself. each buffer address was checked, but reading the
    // array from a kernel pointer let the kernel parse its own memory as iovecs. the
    // count is capped like linux.
    if (iovcnt > 1024) return -22;                     // -EINVAL (UIO_MAXIOV)
    if (!UAccess::AccessOk(iov, iovcnt * sizeof(LinuxIovec))) return -14;  // -EFAULT
    bool vok = false; IovecKernelCopy iovk(iov, iovcnt, &vok);   // SMAP: kernel copy of the array
    if (!vok) return -14;
    LinuxIovec* vecs = iovk.p;
    // a socket takes the vector as one message, and can park half way through
    {
        LinuxProcess* ip = Current();
        InetRef ir;
        if (fd_get_inet(ip, fd, &ir)) {
            InetGuard ig{ir.sd};
            if (LinuxNetBridge::IsDgram(ir.sd)) return inet_send_dgram(ir.sd, vecs, iovcnt, nullptr, 0);
            if (LinuxNetBridge::WaitsOnFull(ir.sd))
                return inet_send_served(ip, fd, ir, vecs, iovcnt, 0, 20);
        }
        SockRef sr;
        if (g_pipe_block && fd_get_sock(ip, fd, &sr)) {   // a pipe or unix stream
            if (UnixSocket::IsStream(sr.sd)) {
                int w = unix_send_served(ip, sr, vecs, iovcnt, 0, direct ? 20 : 0);
                fd_put_sock(sr.sd);
                return w == UNIX_PARK ? unix_send_wait(ip, fd, 20) : w;
            }
            fd_put_sock(sr.sd);
        }
    }
    // debug [wvd]: captures the looping main thread's writev text (pid 100). the log
    // names the failing operation; capped at 40 lines.
    {
        LinuxProcess* wp = Current();
        static int wvd_n = 0;
        if (false && wp && wp->pid == 100 && iovcnt > 0 && vecs[0].iov_base && wvd_n < 40 &&
            Timer::GetRealMs64() > 70000) {  // gated off
            wvd_n++;
            const char* b = (const char*)(uintptr_t)vecs[0].iov_base;
            uint64_t L = vecs[0].iov_len; if (L > 160) L = 160;
            SerialLogger::Log("[wvd] fd="); SerialLogger::LogDec(fd); SerialLogger::Log(" :");
            for (uint64_t k = 0; k < L; k++) {
                char c = b[k];
                char s[2] = { (c == '\n' ? ' ' : (c >= 32 && c < 127) ? c : '.'), 0 };
                SerialLogger::Log(s);
            }
            SerialLogger::Log("\r\n");
        }
    }
    int32_t total = 0;
    bool pty = false;
    {
        LinuxProcess* pp = Current();
        pty = direct && g_pty_park && pp && fd >= 0 && fd < LINUX_MAX_FDS && pp->fds[fd].open &&
              (pp->fds[fd].type == LFD_PTY_SLAVE || pp->fds[fd].type == LFD_PTY_MASTER);
    }
    for (uint64_t i = 0; i < iovcnt; i++) {
        // iov_base is a 64-bit user pointer, iov_len a 64-bit length
        uint64_t rip0 = current_syscall_frame ? current_syscall_frame->rip : 0;
        bool rw0 = current_frame_rewritten;
        if (pty) g_pty_vec[wci] = total ? 2 : 1;
        int32_t r = sys_write(fd, (uintptr_t)vecs[i].iov_base, vecs[i].iov_len);
        if (pty) {
            g_pty_vec[wci] = 0;
            // parked: the value belongs to the restart, not to the count
            if (current_frame_rewritten != rw0 ||
                (current_syscall_frame && current_syscall_frame->rip != rip0)) return r;
        }
        // like linux: an error after some bytes went out returns the count, and
        // a short write stops here so later vectors never land out of order.
        if (r < 0) return total > 0 ? total : r;
        total += r;
        if ((uint64_t)r < vecs[i].iov_len) break;
    }
    return total;
}

// the read counterpart of writev: fill each iovec in order and stop on a short read.
int32_t LinuxSyscall::sys_readv(int fd, uintptr_t iov, uint64_t iovcnt) {
    // UACCESS: same array validation as sys_writev - see the note there.
    if (iovcnt > 1024) return -22;                     // -EINVAL (UIO_MAXIOV)
    if (!UAccess::AccessOk(iov, iovcnt * sizeof(LinuxIovec))) return -14;  // -EFAULT
    bool vok = false; IovecKernelCopy iovk(iov, iovcnt, &vok);   // SMAP: kernel copy of the array
    if (!vok) return -14;
    LinuxIovec* vecs = iovk.p;
    int32_t total = 0;
    int ci = SMP::CpuIndex();
    bool direct = g_readv_direct[ci];
    g_readv_direct[ci] = false;   // preadv and nested callers never park
    for (uint64_t i = 0; i < iovcnt; i++) {
        uint64_t want = vecs[i].iov_len;
        if (want == 0) continue;
        // the first read of a plain readv may block like read(): its waiter
        // re-issues the whole readv (nr 19, same args). nothing was copied yet,
        // so that is exact. a later iovec never waits: a short readv is fine.
        bool may_park = direct && total == 0;
        uint64_t rip0 = current_syscall_frame ? current_syscall_frame->rip : 0;
        bool rw0 = current_frame_rewritten;
        if (may_park) { g_read_direct[ci] = true; g_read_restart[ci] = 19; }
        int32_t r = sys_read(fd, (uintptr_t)vecs[i].iov_base, want);
        if (may_park) {
            g_read_direct[ci] = false; g_read_restart[ci] = 0;
            // parked or rewound for a re-issue: hand the waiter's value back as is
            if (current_frame_rewritten != rw0 ||
                (current_syscall_frame && current_syscall_frame->rip != rip0)) return r;
        }
        if (r < 0) return total > 0 ? total : r;
        total += r;
        if ((uint64_t)r < want) break;  // a short read means the source is drained.
    }
    return total;
}




int32_t LinuxSyscall::sys_dup(int oldfd) {
    LinuxProcess* p = Current();
    if (!p || oldfd < 0 || oldfd >= LINUX_MAX_FDS || !p->fds[oldfd].open)
        return -9;

    return fd_dup_locked(p, oldfd, 0, false);
}

int32_t LinuxSyscall::sys_dup2(int oldfd, int newfd) {
    LinuxProcess* p = Current();
    if (!p || oldfd < 0 || oldfd >= LINUX_MAX_FDS || !p->fds[oldfd].open)
        return -9;
    if (newfd < 0 || newfd >= LINUX_MAX_FDS) return -9;
    if (oldfd == newfd) return newfd;   // linux: no-op, never close it

    // close the target, then claim it and copy in one fd-lock section; if another cpu
    // took the slot in between (an exempt dup or open), close it again and retry.
    LinuxFd* t = p->fds;
    FdTabHdr* h = fdt_hdr(t);
    lsx::ofile_reserve(1);
    for (int attempt = 0; attempt < 8; attempt++) {
        if (t[newfd].open) sys_close(newfd);
        SpinLockGuard g(h->lock);
        if (!t[oldfd].open) return -9;
        if (t[newfd].open || (h->rsv[newfd >> 5] & (1u << (newfd & 31)))) continue;
        lsx::ofile_share(&t[oldfd]);
        memcpy(&t[newfd], &t[oldfd], sizeof(LinuxFd));
        fd_path_retain(&t[newfd]);
        t[newfd].flags &= ~L_FD_CLOEXEC;
        if (!lsx::retain_dup_backend(&t[newfd])) { lsx::ofile_release(t[newfd].ofile); fd_clear(&t[newfd]); return -24; }
        return newfd;
    }
    return -16;   // -EBUSY: lost the race for the slot eight times
}

namespace {
// an elided pty ioctl holds no big lock. the fd lock validates the slot and references
// the pty pair, so a sibling close cannot free it. the decision is re-checked on
// the current slot.
static bool pty_elision_enabled() {
    if (!Scheduler::SchedV2()) return false;
    static int8_t rev = -1;
    if (rev < 0)
        rev = (ls_kls_global() || ls_boot_flag("kurono.kls.pty=global") ||
               ls_boot_flag("kurono.kls.proctab=global")) ? 1 : 0;
    return rev == 0;
}
static bool pty_fd_locked(LinuxProcess* p, int fd) {
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS) return false;
    SpinLockGuard g(fdt_hdr(p->fds)->lock);
    return p->fds[fd].open && lfd_is_pty(&p->fds[fd]);
}
static int32_t pty_ioctl_nokls(LinuxProcess* p, int fd, uint32_t cmd, uint64_t arg) {
    int t = -1;
    bool master = false;
    {
        SpinLockGuard g(fdt_hdr(p->fds)->lock);
        LinuxFd* f = &p->fds[fd];
        if (!f->open || !lfd_is_pty(f) || f->backend_fd < 0) return -9;
        t = f->backend_fd;
        if (!Kpty::Valid(t)) return -9;   // pair lock under the fd lock: 5 -> 7
        master = (f->type == LFD_PTY_MASTER);
        if (master) Kpty::MasterRef(t, 1); else Kpty::SlaveRef(t, 1);
    }
    struct Unref {
        int t; bool master;
        ~Unref() {
            if (master) {
                // the last user-master drop hangs the slave side up, which posts
                // SIGHUP/SIGCONT through the kls-held walker. a normal drop cannot
                // be the last one (the fd holds a ref), so this is the rare case.
                bool need = !LinuxSyscall::KlsHeldHere();
                if (need) kls_lock();
                Kpty::MasterRef(t, -1);
                if (need) kls_unlock();
            } else {
                Kpty::SlaveRef(t, -1);   // only wakes a master reader when it was the last
            }
        }
    } unref{t, master};

    if (cmd == 0x5421u) {                      // FIONBIO: an fd flag, not tty state
        int32_t v = 0;
        if (!arg || UAccess::CopyFromUser(&v, arg, sizeof(v)) != 0) return -14;
        SpinLockGuard g(fdt_hdr(p->fds)->lock);
        LinuxFd* f = &p->fds[fd];
        if (f->open && f->backend_fd == t) {
            if (v) f->flags |= L_O_NONBLOCK; else f->flags &= ~(uint32_t)L_O_NONBLOCK;
        }
        return 0;
    }
    if (cmd == 0x5450u || cmd == 0x5451u) {    // FIONCLEX / FIOCLEX: fd flags too
        SpinLockGuard g(fdt_hdr(p->fds)->lock);
        LinuxFd* f = &p->fds[fd];
        if (f->open && f->backend_fd == t) {
            if (cmd == 0x5450u) f->flags &= ~L_FD_CLOEXEC; else f->flags |= L_FD_CLOEXEC;
        }
        return 0;
    }
    // the body's only use of the LinuxFd is the CLOEXEC flags handled above, so
    // hand it a snapshot: the live slot may already belong to another fd.
    LinuxFd snap;
    memset(&snap, 0, sizeof(snap));
    snap.open = true;
    snap.type = master ? LFD_PTY_MASTER : LFD_PTY_SLAVE;
    snap.backend_fd = t;
    int32_t pr = tty_ioctl(p, &snap, t, master, cmd, arg);
    if (pr < 0 && g_ptytrace) {   // kurono.ptytrace=1: failing tty ioctls
        static uint32_t pn = 0;
        if (pn++ < 80) {
            SerialLogger::Log("[pty] ioctl pid="); SerialLogger::LogDec((int)p->pid);
            SerialLogger::Log(" cmd="); SerialLogger::LogHex(cmd);
            SerialLogger::Log(" ret="); SerialLogger::LogDec(pr);
            SerialLogger::Log(" sid="); SerialLogger::LogDec((int)p->sid);
            SerialLogger::Log(" pgid="); SerialLogger::LogDec((int)p->pgid);
            SerialLogger::Log(" ttysid="); SerialLogger::LogDec(Kpty::SessionOf(t));
            SerialLogger::Log(" fg="); SerialLogger::LogDec(Kpty::ForegroundPgrp(t));
            SerialLogger::Log("\r\n");
        }
    }
    return pr;
}
}
// minimal SIOCGIF* answers for AF_INET and AF_UNIX sockets from live state
static int32_t ifreq_ioctl(uint32_t cmd, uint64_t arg) {
    const bool ours = (cmd == 0x8910u || cmd == 0x8913u || cmd == 0x8915u || cmd == 0x8919u ||
                       cmd == 0x891bu || cmd == 0x8921u || cmd == 0x8927u || cmd == 0x8933u);
    if (!ours) return -25;
    if (!arg) return -14;
    if (cmd == 0x8910u) {
        int32_t idx = 0;
        if (UAccess::CopyFromUser(&idx, arg + 16, 4) != 0) return -14;
        const char* nm = lsnet::IfNameByIndex(idx);
        if (!nm) return -19;
        char b[16]; for (int i = 0; i < 16; i++) b[i] = 0;
        for (int i = 0; nm[i]; i++) b[i] = nm[i];
        if (UAccess::CopyToUser(arg, b, 16) != 0) return -14;
        return 0;
    }
    char name[16];
    if (UAccess::CopyFromUser(name, arg, 16) != 0) return -14;
    name[15] = 0;
    if (!lsnet::IfPresent(name)) return -19;
    if (cmd == 0x8913u) {
        uint16_t fl = lsnet::IfIsUp(name) ? 0x1043u : 0x1002u;
        if (name[0] == 'l' && name[1] == 'o' && name[2] == 0) fl = 0x49u;
        if (UAccess::CopyToUser(arg + 16, &fl, 2) != 0) return -14;
        return 0;
    }
    if (cmd == 0x8915u || cmd == 0x891bu || cmd == 0x8919u) {
        if (!lsnet::IfHasIPv4(name)) return -99;
        uint32_t ip = cmd == 0x8915u ? lsnet::IfIPv4(name) :
                      cmd == 0x891bu ? lsnet::IfMask(name) : lsnet::IfBroadcast(name);
        uint8_t sa[16];
        for (int i = 0; i < 16; i++) sa[i] = 0;
        sa[0] = 2; sa[1] = 0;
        sa[4] = (uint8_t)(ip >> 24); sa[5] = (uint8_t)(ip >> 16);
        sa[6] = (uint8_t)(ip >> 8); sa[7] = (uint8_t)ip;
        if (UAccess::CopyToUser(arg + 16, sa, 16) != 0) return -14;
        return 0;
    }
    if (cmd == 0x8927u) {
        uint8_t sa[16]; for (int i = 0; i < 16; i++) sa[i] = 0;
        uint16_t fam = (name[0] == 'l' && name[1] == 'o' && name[2] == 0) ? 772u : 1u;
        sa[0] = (uint8_t)fam; sa[1] = (uint8_t)(fam >> 8);
        uint8_t mac[6]; lsnet::IfMAC(name, mac);
        for (int i = 0; i < 6; i++) sa[2 + i] = mac[i];
        if (UAccess::CopyToUser(arg + 16, sa, 16) != 0) return -14;
        return 0;
    }
    if (cmd == 0x8921u) {
        int32_t mtu = (name[0] == 'l' && name[1] == 'o' && name[2] == 0) ? 65536 : 1500;
        if (UAccess::CopyToUser(arg + 16, &mtu, 4) != 0) return -14;
        return 0;
    }
    if (cmd == 0x8933u) {
        int32_t idx = lsnet::IfIndex(name);
        if (!idx) return -19;
        if (UAccess::CopyToUser(arg + 16, &idx, 4) != 0) return -14;
        return 0;
    }
    return -25;
}

int32_t LinuxSyscall::sys_ioctl(int fd, uint32_t cmd, uint64_t arg) {
    LinuxProcess* p = Current();
    if (DriDev::Enabled()) DriDev::StaleCheck(p, fd);   // a parked drm request must not outlive its fd
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS) return -9;
    // the ioctl was dispatched assuming the fd was a pty. if a sibling swapped the
    // descriptor before the body runs, rescue the big lock for the legacy path; a pty uses
    // the pinned no-lock body.
    struct IoRescue { bool took; IoRescue() : took(false) {} ~IoRescue() { if (took) kls_unlock(); } } io_rescue;
    if (pty_elision_enabled() && !LinuxSyscall::KlsHeldHere()) {
        if (pty_fd_locked(p, fd)) return pty_ioctl_nokls(p, fd, cmd, arg);
        kls_lock();
        io_rescue.took = true;
    }
    if (!p->fds[fd].open) return -9;
    LinuxFd* lfd = &p->fds[fd];

    // FIONBIO / FIOCLEX / FIONCLEX are fd flags and work on every file. libuv (node) and
    // cpython set them this way: a success that did nothing left pipes blocking.
    if (cmd == 0x5421u) {
        int32_t v = 0;
        if (!arg || UAccess::CopyFromUser(&v, arg, sizeof(v)) != 0) return -14;
        if (v) lfd->flags |= L_O_NONBLOCK; else lfd->flags &= ~(uint32_t)L_O_NONBLOCK;
        return 0;
    }
    if (cmd == 0x5451u) { lfd->flags |= L_FD_CLOEXEC; return 0; }
    if (cmd == 0x5450u) { lfd->flags &= ~L_FD_CLOEXEC; return 0; }

    if (lfd->type == LFD_DRM || lfd->type == LFD_DMABUF || lfd->type == LFD_SYNCFILE) return DriDev::Ioctl(p, lfd, fd, cmd, arg);
    if (lfd->type == LFD_V4L) return VideoDev::Ioctl(p, lfd, cmd, arg);
    if (lfd->type == LFD_KCAST) return KCast::Ioctl(p, lfd, cmd, arg);
    if (lfd->type == LFD_INET || lfd->type == LFD_SOCKET) {
        int32_t ir = ifreq_ioctl(cmd, arg);
        if (ir != -25) return ir;
    }

    // block-device geometry. every partitioning / filesystem tool asks for the
    // device size before it will touch anything, and answering -ENOTTY makes
    // them conclude the device is unusable.
    if (lfd->type == LFD_BLOCKDEV) {
        int slot = lfd->backend_fd;
        if (slot < 0 || slot >= BLKFD_MAX || !g_blkfd[slot].used) return -9;
        BlkFd* b = &g_blkfd[slot];
        switch (cmd) {
        case 0x80081272u: {                       // BLKGETSIZE64 -> uint64 bytes
            uint64_t v = b->len;
            if (UAccess::CopyToUser(arg, &v, sizeof(v)) != 0) return -14;
            return 0;
        }
        case 0x00001260u: {                       // BLKGETSIZE -> ulong 512-sectors
            uint64_t v = b->len / 512u;
            if (UAccess::CopyToUser(arg, &v, sizeof(v)) != 0) return -14;
            return 0;
        }
        case 0x00001268u: {                       // BLKSSZGET -> int sector size
            int32_t v = (int32_t)b->ssz;
            if (UAccess::CopyToUser(arg, &v, sizeof(v)) != 0) return -14;
            return 0;
        }
        case 0x0000127Au: {                       // BLKBSZGET -> int block size
            int32_t v = (int32_t)b->ssz;
            if (UAccess::CopyToUser(arg, &v, sizeof(v)) != 0) return -14;
            return 0;
        }
        case 0x00001261u:                         // BLKFLSBUF
            BlockDev::Flush(b->dev_idx);
            return 0;
        default:
            return -25;                           // -ENOTTY, as linux does
        }
    }

    // the console fds are the slave side of the old single-session tty (kurono.pty=0) or, with no
    // session, a cooked 80x25 default (so isatty() and tcgetattr() work, writes are accepted).
    // a pty fd (master or slave) goes to the same tty ioctl code with its own pair.
    if (lfd->type == LFD_CONSOLE) {
        int32_t r = tty_ioctl(p, lfd, Kpty::Active() ? Kpty::LEGACY : -1, false, cmd, arg);
        if (r != -25) return r;
    } else if (lfd_is_pty(lfd)) {
        if (cmd == 0x5421u) {                      // FIONBIO
            uint32_t v = 0;
            if (arg && p->task) read_user_u32(p->task, arg, &v);
            if (v) lfd->flags |= L_O_NONBLOCK; else lfd->flags &= ~(uint32_t)L_O_NONBLOCK;
            return 0;
        }
        int32_t pr = tty_ioctl(p, lfd, lfd->backend_fd, lfd->type == LFD_PTY_MASTER, cmd, arg);
        if (pr < 0 && g_ptytrace) {   // kurono.ptytrace=1: failing tty ioctls
            static uint32_t pn = 0;
            if (pn++ < 80) {
                SerialLogger::Log("[pty] ioctl pid="); SerialLogger::LogDec((int)p->pid);
                SerialLogger::Log(" cmd="); SerialLogger::LogHex(cmd);
                SerialLogger::Log(" ret="); SerialLogger::LogDec(pr);
                SerialLogger::Log(" sid="); SerialLogger::LogDec((int)p->sid);
                SerialLogger::Log(" pgid="); SerialLogger::LogDec((int)p->pgid);
                SerialLogger::Log(" ttysid="); SerialLogger::LogDec(Kpty::SessionOf(lfd->backend_fd));
                SerialLogger::Log(" fg="); SerialLogger::LogDec(Kpty::ForegroundPgrp(lfd->backend_fd));
                SerialLogger::Log("\r\n");
            }
        }
        return pr;
    }

    // FIONREAD: bytes available to read without blocking. firefox's wayland
    // proxy issues this on its client socket to size each read; returning enotty
    // for it made ProxiedConnection::Process abort with "Failed to read data
    // from client" and tear the whole connection down.
    if (cmd == 0x541Bu /* FIONREAD */) {
        int navail = 0;
        if ((lfd->type == LFD_SOCKET || lfd->type == LFD_PIPE) && lfd->backend_fd >= 0)
            navail = UnixSocket::PendingBytes(lfd->backend_fd);
        else if (lfd->type == LFD_INET)
            navail = LinuxNetBridge::RxAvail(lfd->backend_fd);   // nspr PR_Available
        else if (lfd->type == LFD_INOTIFY)
            navail = (int)lsx::ino_pending(lfd->backend_fd);
        if (navail < 0) navail = 0;
        if (arg && p->task) write_user_u32(p->task, arg, (uint32_t)navail);
        return 0;
    }
    // terminal ioctls - return enotty for non-ttys
    if (lfd->type == LFD_CONSOLE) return 0;  // pretend success
    return -25;    // enotty
}



// one dirent for the synthesized /proc directories. returns its record length,
// or 0 when the caller's buffer is full.

void LinuxSyscall::SignalGroup(int pgid, int sig) {
    if (pgid <= 0 || sig <= 0 || sig >= 64) return;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = &procs[i];
        if (!q->active || q->exited || (int)q->pgid != pgid) continue;
        if (q->task && q->task->is_thread()) continue;
        sig_post(q, sig);
    }
}


//  stdin injection - push data from shell into linux process stdin

void LinuxSyscall::InjectStdin(const char* data, int len) {
    for (int i = 0; i < len; i++) {
        int next = (stdin_head + 1) % STDIN_BUF_SIZE;
        if (next == stdin_tail) break; // buffer full
        stdin_buf[stdin_head] = data[i];
        stdin_head = next;
    }
}

//  runprogram - execute a simulated linux program via syscalls
//  this creates a process context, runs the named builtin, captures
//  all console output, and returns it to the caller.

// built-in linux programs that exercise real syscalls
static void builtin_hello(LinuxSyscall* /*sys*/) {
    const char msg[] = "Hello from Linux syscall layer!\n";
    LinuxSyscall::Dispatch(LSYS_WRITE, 1, (uint32_t)(uintptr_t)msg,
                           sizeof(msg) - 1, 0, 0);
}

static void builtin_uname(LinuxSyscall* /*sys*/) {
    LinuxUtsname u;
    LinuxSyscall::Dispatch(LSYS_UNAME, (uint32_t)(uintptr_t)&u, 0, 0, 0, 0);
    char line[256];
    int p = 0;
    auto sa = [&](const char* s) { while (*s && p < 250) line[p++] = *s++; };
    sa(u.sysname); line[p++] = ' ';
    sa(u.nodename); line[p++] = ' ';
    sa(u.release); line[p++] = ' ';
    sa(u.version); line[p++] = ' ';
    sa(u.machine); line[p++] = '\n';
    line[p] = 0;
    LinuxSyscall::Dispatch(LSYS_WRITE, 1, (uint32_t)(uintptr_t)line, p, 0, 0);
}

static void builtin_getpid(LinuxSyscall* /*sys*/) {
    int32_t pid = LinuxSyscall::Dispatch(LSYS_GETPID, 0, 0, 0, 0, 0);
    char line[64];
    int p = 0;
    auto sa = [&](const char* s) { while (*s && p < 60) line[p++] = *s++; };
    sa("PID: ");
    // int to string
    if (pid <= 0) { line[p++] = '0'; } else {
        char tmp[12]; int ti = 0;
        int v = pid;
        while (v > 0) { tmp[ti++] = '0' + (v % 10); v /= 10; }
        while (ti > 0) line[p++] = tmp[--ti];
    }
    line[p++] = '\n'; line[p] = 0;
    LinuxSyscall::Dispatch(LSYS_WRITE, 1, (uint32_t)(uintptr_t)line, p, 0, 0);
}

static void builtin_pwd(LinuxSyscall* /*sys*/) {
    char cwd[256];
    LinuxSyscall::Dispatch(LSYS_GETCWD, (uint32_t)(uintptr_t)cwd, 256, 0, 0, 0);
    int len = 0; while (cwd[len]) len++;
    cwd[len++] = '\n'; cwd[len] = 0;
    LinuxSyscall::Dispatch(LSYS_WRITE, 1, (uint32_t)(uintptr_t)cwd, len, 0, 0);
}

static void builtin_ls(LinuxSyscall* /*sys*/) {
    // open current directory via syscall, read entries via getdents64
    const char* path = ".";
    int fd = LinuxSyscall::Dispatch(LSYS_OPEN, (uint32_t)(uintptr_t)path,
                                     L_O_RDONLY | L_O_DIRECTORY, 0, 0, 0);
    if (fd < 0) {
        const char* msg = "ls: cannot open directory\n";
        LinuxSyscall::Dispatch(LSYS_WRITE, 1, (uint32_t)(uintptr_t)msg, 26, 0, 0);
        return;
    }
    uint8_t buf[1024];
    int32_t n = LinuxSyscall::Dispatch(LSYS_GETDENTS64, (uint32_t)fd,
                                        (uint32_t)(uintptr_t)buf, 1024, 0, 0);
    if (n > 0) {
        uint32_t off = 0;
        while (off < (uint32_t)n) {
            LinuxDirent64* de = (LinuxDirent64*)(buf + off);
            int nl = 0; while (de->d_name[nl]) nl++;
            LinuxSyscall::Dispatch(LSYS_WRITE, 1,
                (uint32_t)(uintptr_t)de->d_name, nl, 0, 0);
            const char* nl_s = "  ";
            LinuxSyscall::Dispatch(LSYS_WRITE, 1,
                (uint32_t)(uintptr_t)nl_s, 2, 0, 0);
            off += de->d_reclen;
        }
        const char* nl_c = "\n";
        LinuxSyscall::Dispatch(LSYS_WRITE, 1,
            (uint32_t)(uintptr_t)nl_c, 1, 0, 0);
    }
    LinuxSyscall::Dispatch(LSYS_CLOSE, (uint32_t)fd, 0, 0, 0, 0);
}

static void builtin_cat(const char* path) {
    int fd = LinuxSyscall::Dispatch(LSYS_OPEN, (uint32_t)(uintptr_t)path,
                                     L_O_RDONLY, 0, 0, 0);
    if (fd < 0) {
        const char* msg = "cat: No such file\n";
        LinuxSyscall::Dispatch(LSYS_WRITE, 2, (uint32_t)(uintptr_t)msg, 18, 0, 0);
        return;
    }
    uint8_t buf[1024];
    int32_t n;
    while ((n = LinuxSyscall::Dispatch(LSYS_READ, (uint32_t)fd,
                (uint32_t)(uintptr_t)buf, 1024, 0, 0)) > 0) {
        LinuxSyscall::Dispatch(LSYS_WRITE, 1, (uint32_t)(uintptr_t)buf, n, 0, 0);
    }
    LinuxSyscall::Dispatch(LSYS_CLOSE, (uint32_t)fd, 0, 0, 0, 0);
}

static void builtin_mkdir(const char* path) {
    int32_t r = LinuxSyscall::Dispatch(LSYS_MKDIR, (uint32_t)(uintptr_t)path,
                                        0755, 0, 0, 0);
    if (r < 0) {
        const char* msg = "mkdir: failed\n";
        LinuxSyscall::Dispatch(LSYS_WRITE, 2, (uint32_t)(uintptr_t)msg, 14, 0, 0);
    }
}

static void builtin_write_file(const char* path, const char* content) {
    int fd = LinuxSyscall::Dispatch(LSYS_OPEN, (uint32_t)(uintptr_t)path,
                                     L_O_WRONLY | L_O_CREAT | L_O_TRUNC, 0644, 0, 0);
    if (fd < 0) {
        const char* msg = "write: cannot create file\n";
        LinuxSyscall::Dispatch(LSYS_WRITE, 2, (uint32_t)(uintptr_t)msg, 26, 0, 0);
        return;
    }
    int len = 0; while (content[len]) len++;
    LinuxSyscall::Dispatch(LSYS_WRITE, (uint32_t)fd,
                           (uint32_t)(uintptr_t)content, len, 0, 0);
    LinuxSyscall::Dispatch(LSYS_CLOSE, (uint32_t)fd, 0, 0, 0, 0);
    const char* ok = "Written OK\n";
    LinuxSyscall::Dispatch(LSYS_WRITE, 1, (uint32_t)(uintptr_t)ok, 11, 0, 0);
}

static void builtin_sleep(int seconds) {
    struct { uint32_t tv_sec; uint32_t tv_nsec; } ts;
    ts.tv_sec = (uint32_t)seconds;
    ts.tv_nsec = 0;
    const char* msg = "Sleeping...\n";
    LinuxSyscall::Dispatch(LSYS_WRITE, 1, (uint32_t)(uintptr_t)msg, 12, 0, 0);
    LinuxSyscall::Dispatch(LSYS_NANOSLEEP, (uint32_t)(uintptr_t)&ts, 0, 0, 0, 0);
    const char* done = "Done.\n";
    LinuxSyscall::Dispatch(LSYS_WRITE, 1, (uint32_t)(uintptr_t)done, 6, 0, 0);
}

static void builtin_stat_file(const char* path) {
    LinuxStat st;
    int32_t r = LinuxSyscall::Dispatch(LSYS_STAT, (uint32_t)(uintptr_t)path,
                                        (uint32_t)(uintptr_t)&st, 0, 0, 0);
    if (r < 0) {
        const char* msg = "stat: not found\n";
        LinuxSyscall::Dispatch(LSYS_WRITE, 2, (uint32_t)(uintptr_t)msg, 16, 0, 0);
        return;
    }
    char line[128];
    int p = 0;
    auto sa = [&](const char* s) { while (*s && p < 120) line[p++] = *s++; };
    auto si = [&](uint32_t v) {
        if (v == 0) { line[p++] = '0'; return; }
        char t[12]; int ti = 0;
        while (v > 0) { t[ti++] = '0' + (v % 10); v /= 10; }
        while (ti > 0) line[p++] = t[--ti];
    };
    sa("  Size: "); si(st.st_size);
    sa("  Mode: 0"); si((st.st_mode >> 6) & 7); si((st.st_mode >> 3) & 7); si(st.st_mode & 7);
    sa("  Blocks: "); si(st.st_blocks);
    line[p++] = '\n'; line[p] = 0;
    LinuxSyscall::Dispatch(LSYS_WRITE, 1, (uint32_t)(uintptr_t)line, p, 0, 0);
}

int LinuxSyscall::RunProgram(const char* name, int argc, const char** argv,
                              char* output, int max_output) {
    // clear console buffer
    ClearConsoleOutput();

    // create a process
    int idx = CreateProcess(name, 0, 0);
    if (idx < 0) {
        const char* err = "linux-exec: cannot create process\n";
        int len = 0; while (err[len]) len++;
        for (int i = 0; i < len && i < max_output - 1; i++) output[i] = err[i];
        output[len < max_output ? len : max_output - 1] = 0;
        return len;
    }

    int saved = current_proc;
    SetCurrent(idx);

    // dispatch to built-in programs
    if (ls_seq(name, "hello") || ls_seq(name, "/bin/hello")) {
        builtin_hello(nullptr);
    } else if (ls_seq(name, "uname") || ls_seq(name, "/bin/uname")) {
        builtin_uname(nullptr);
    } else if (ls_seq(name, "getpid") || ls_seq(name, "/bin/getpid")) {
        builtin_getpid(nullptr);
    } else if (ls_seq(name, "pwd") || ls_seq(name, "/bin/pwd")) {
        builtin_pwd(nullptr);
    } else if (ls_seq(name, "ls") || ls_seq(name, "/bin/ls")) {
        builtin_ls(nullptr);
    } else if (ls_seq(name, "cat") || ls_seq(name, "/bin/cat")) {
        if (argc > 1) builtin_cat(argv[1]);
        else {
            const char* msg = "cat: missing operand\n";
            Dispatch(LSYS_WRITE, 2, (uint32_t)(uintptr_t)msg, 21, 0, 0);
        }
    } else if (ls_seq(name, "mkdir") || ls_seq(name, "/bin/mkdir")) {
        if (argc > 1) builtin_mkdir(argv[1]);
        else {
            const char* msg = "mkdir: missing operand\n";
            Dispatch(LSYS_WRITE, 2, (uint32_t)(uintptr_t)msg, 23, 0, 0);
        }
    } else if (ls_seq(name, "stat") || ls_seq(name, "/bin/stat")) {
        if (argc > 1) builtin_stat_file(argv[1]);
        else {
            const char* msg = "stat: missing operand\n";
            Dispatch(LSYS_WRITE, 2, (uint32_t)(uintptr_t)msg, 22, 0, 0);
        }
    } else if (ls_seq(name, "sleep") || ls_seq(name, "/bin/sleep")) {
        int secs = 1;
        if (argc > 1) {
            secs = 0;
            const char* s = argv[1];
            while (*s >= '0' && *s <= '9') { secs = secs * 10 + (*s - '0'); s++; }
        }
        builtin_sleep(secs);
    } else if (ls_seq(name, "echo") || ls_seq(name, "/bin/echo")) {
        for (int i = 1; i < argc; i++) {
            int len = 0; while (argv[i][len]) len++;
            Dispatch(LSYS_WRITE, 1, (uint32_t)(uintptr_t)argv[i], len, 0, 0);
            if (i < argc - 1) {
                const char* sp = " ";
                Dispatch(LSYS_WRITE, 1, (uint32_t)(uintptr_t)sp, 1, 0, 0);
            }
        }
        const char* nl = "\n";
        Dispatch(LSYS_WRITE, 1, (uint32_t)(uintptr_t)nl, 1, 0, 0);
    } else if (ls_seq(name, "write") || ls_seq(name, "/bin/write")) {
        if (argc > 2) builtin_write_file(argv[1], argv[2]);
        else {
            const char* msg = "write: usage: write <file> <content>\n";
            Dispatch(LSYS_WRITE, 2, (uint32_t)(uintptr_t)msg, 37, 0, 0);
        }
    } else if (ls_seq(name, "id") || ls_seq(name, "/bin/id")) {
        char line[128];
        int p = 0;
        auto sa = [&](const char* s) { while (*s && p < 120) line[p++] = *s++; };
        auto si = [&](int32_t v) {
            if (v == 0) { line[p++] = '0'; return; }
            char t[12]; int ti = 0;
            while (v > 0) { t[ti++] = '0' + (v % 10); v /= 10; }
            while (ti > 0) line[p++] = t[--ti];
        };
        sa("uid="); si(Dispatch(LSYS_GETUID, 0, 0, 0, 0, 0));
        sa("(root) gid="); si(Dispatch(LSYS_GETGID, 0, 0, 0, 0, 0));
        sa("(root)\n");
        line[p] = 0;
        Dispatch(LSYS_WRITE, 1, (uint32_t)(uintptr_t)line, p, 0, 0);
    } else {
        // unknown program
        const char* pre = "linux-exec: unknown program: ";
        Dispatch(LSYS_WRITE, 2, (uint32_t)(uintptr_t)pre, 29, 0, 0);
        int nl = 0; while (name[nl]) nl++;
        Dispatch(LSYS_WRITE, 2, (uint32_t)(uintptr_t)name, nl, 0, 0);
        const char* suf = "\nAvailable: hello uname getpid pwd ls cat mkdir stat sleep echo write id\n";
        int sl = 0; while (suf[sl]) sl++;
        Dispatch(LSYS_WRITE, 2, (uint32_t)(uintptr_t)suf, sl, 0, 0);
    }

    // process exits
    Dispatch(LSYS_EXIT, 0, 0, 0, 0, 0);

    // read captured output
    int out_len = ReadConsoleOutput(output, max_output - 1);
    output[out_len] = 0;

    // cleanup
    DestroyProcess(idx);
    SetCurrent(saved);

    return out_len;
}

// kurono.kld.dri helpers for dri_dev.cpp
// producer wake for a parked drm request, from the broker ops.
void LinuxSyscallDriWake(uint32_t slot) { poll_wake_key(poll_obj_key(9, (int)slot)); }
void LinuxSyscallDriFileWake(uint32_t file) { poll_wake_key(poll_obj_key(10, (int)file)); }
void LinuxSyscallV4lWake(uint32_t key) { poll_wake_key(poll_obj_key(11, (int)key)); }   // camera requests, files and the privacy prompt
void LinuxSyscallKCastWake(uint32_t key) { poll_wake_key(poll_obj_key(12, (int)key)); }   // /dev/kcast events

// park the calling x64 syscall task and re-run its syscall after ms, so its cpu
// runs other work instead of halting in SleepMs. true = the frame was rewritten
// and the caller must unwind silently.
bool ks_park_syscall_restart(uint32_t ms)
{
    LinuxProcess* p = LinuxSyscall::Current();
    Process* task = p ? p->task : nullptr;
    uint32_t c = SMP::CpuIndex(); if (c >= SMP_MAX_CPUS) c = 0;
    if (!task || !task->is_user() || !current_syscall_frame || !lsx::g_x64_entry[c]) return false;
    const int nr = (int)current_syscall_frame->rax;
    if (nr <= 0) return false;
    const uint32_t rt = ms < 4 ? 4u : ms > 500 ? 500u : ms;
    task->user_frame.rip -= 2;
    task->user_frame.rax = (uint64_t)(uint32_t)nr;
    {
        uint64_t sf; Scheduler::StateLock(&sf);
        if (!Scheduler::SetLiveState(task, Process_Blocked)) { Scheduler::StateUnlock(sf); task->user_frame.rip += 2; return false; }
        task->sleep_ticks = rt;
        Scheduler::StateUnlock(sf);
    }
    if (lsx::switch_to_ready_user(current_syscall_frame)) return true;
    if (SMP::CpuIndex() != 0 && Scheduler::ApResumable(task)) {
        bool park_ok = false;
        {
            uint64_t sf; Scheduler::StateLock(&sf);
            if (__atomic_load_n((int*)&task->state, __ATOMIC_RELAXED) == (int)Process_Blocked) {
                task->last_run_cpu = (uint8_t)SMP::CpuIndex();
                task->released_ms = Scheduler::NowMs();
                if (task->sleep_ticks == 0) task->sleep_ticks = rt;
                park_ok = true;
            }
            Scheduler::StateUnlock(sf);
        }
        if (park_ok) {
            Scheduler::ReleaseOnCpu(task);
            SMP::ApIdleFrame(current_syscall_frame);
            current_frame_rewritten = true;
            return true;
        }
    }
    {
        uint64_t sf; Scheduler::StateLock(&sf);
        task->sleep_ticks = 0;
        Scheduler::SetLiveState(task, Process_Running);
        Scheduler::StateUnlock(sf);
    }
    task->user_frame.rip += 2;
    return false;
}

// a pending SIGKILL ends a drm wait; every other signal stays pending until the call returns.
bool LinuxSyscall::DriFatalPending(LinuxProcess* p) {
    return p && ((__atomic_load_n(&p->sig_pending, __ATOMIC_ACQUIRE) >> 9) & 1ull);
}

// park the calling thread until DriWake(slot) or ready(slot): register under key 9/slot,
// re-check, then deschedule restartably (the syscall re-runs on wake). returns the value
// the syscall must return (0 when the frame was rewritten for a switch, else the
// syscall number with rip rewound, like unix_recv_wait).
int64_t LinuxSyscall::DriPark(uint32_t slot, bool (*ready)(uint32_t), uint8_t key_kind) {
    LinuxProcess* p = Current();
    Process* task = p ? p->task : nullptr;
    if (!task || !current_syscall_frame) return -4;
    int nr = (int)current_syscall_frame->rax;
    {
        SpinLockGuard g(g_pollreg_lock);
        int idx = -1, free_slot = -1;
        for (int i = 0; i < g_pollreg_hi; i++) {
            if (g_pollreg[i].task == task) { idx = i; break; }
            if (!g_pollreg[i].task && free_slot < 0) free_slot = i;
        }
        if (idx < 0) idx = free_slot;
        if (idx >= 0) {
            PollReg* r = &g_pollreg[idx];
            r->task = task; r->wildcard = false; r->pending = false; r->covered = false;
            r->nkeys = 1; r->keys[0] = poll_obj_key(key_kind, (int)slot);
            uint32_t c = SMP::CpuIndex(); if (c < SMP_MAX_CPUS) g_reg_fresh[c] = task;
        }
    }
    if (ready(slot)) {
        poll_unregister(task);
        current_syscall_frame->rip -= 2;
        return nr;
    }
    if (poll_try_deschedule(p, nr)) return 0;
    poll_unregister(task);
    if (SMP::CpuIndex() == 0) pump_ui_throttled();
    kls_relax_sleep_ms(1);
    current_syscall_frame->rip -= 2;
    return nr;
}

// a guest cpu with nothing to do: its thread sleeps until VcpuWake(k). the wake always comes from the
// one who posted the event, so the timer is only the long safety net of a covered poll.
void LinuxSyscallVcpuWake(uint32_t k) { poll_wake_key(poll_obj_key(12, (int)k)); }
int64_t LinuxSyscall::VcpuPark(uint32_t k) {
    LinuxProcess* p = Current();
    Process* task = p ? p->task : nullptr;
    if (!task || !current_syscall_frame) return 0;
    const int nr = (int)current_syscall_frame->rax;
    {
        SpinLockGuard g(g_pollreg_lock);
        int idx = -1, free_slot = -1;
        for (int i = 0; i < POLL_REG_MAX; i++) {
            if (g_pollreg[i].task == task) { idx = i; break; }
            if (!g_pollreg[i].task && free_slot < 0) free_slot = i;
        }
        if (idx < 0) idx = free_slot;
        if (idx < 0) return 0;
        PollReg* r = &g_pollreg[idx];
        r->task = task; r->wildcard = false; r->pending = false; r->covered = true;
        r->nkeys = 1; r->keys[0] = poll_obj_key(12, (int)k);
        uint32_t c = SMP::CpuIndex(); if (c < SMP_MAX_CPUS) g_reg_fresh[c] = task;
    }
    if (Hypervisor::VcpuReady(k)) { poll_unregister(task); return 0; }   // the program just calls again
    const bool pb = p->poll_blocking; const uint64_t pd = p->poll_deadline_ms;
    p->poll_blocking = true; p->poll_deadline_ms = 0xFFFFFFFFFFFFFFFFull;   // no deadline of its own
    const bool parked = poll_try_deschedule(p, nr);
    p->poll_blocking = pb; p->poll_deadline_ms = pd;
    if (!parked) poll_unregister(task);
    return 0;
}

// a fresh fd of a dri kind (the dma-bufs the prime ioctls and SCM_RIGHTS hand out).
int LinuxSyscall::DriInstallFd(LinuxProcess* p, int lfd_type, int backend, uint32_t flags) {
    if (!p) return -9;
    int idx = AllocFd(p);
    if (idx < 0) return -24;
    LinuxFd* f = &p->fds[idx];
    fd_clear(f);
    fd_set_path(f, lfd_type == LFD_SYNCFILE ? "/syncfile" : "/dmabuf");
    f->flags = flags;
    f->type = (LinuxFdType)lfd_type;
    f->backend_fd = backend;
    f->open = true;
    return idx;
}

// the container holds an eventfd context across the ioctl. it names a slot instead of
// a file, and the kernel keeps one reference per container and slot so a fence can
// signal after the ioctl returns or the fd closes.
int LinuxSyscall::DriEventfdFdget(LinuxProcess* p, int fd) {
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS) return -9;
    int slot = -1;
    {
        SpinLockGuard fg(fdt_hdr(p->fds)->lock);
        LinuxFd* lfd = &p->fds[fd];
        if (!lfd->open) return -9;                                   // EBADF
        if (lfd->type != LFD_EVENTFD) return -22;                    // EINVAL: not an eventfd
        int s = lfd->backend_fd;
        if (s < 0 || s >= EVENTFD_MAX || !g_eventfd[s].used) return -9;
        if (g_eventfd[s].ctx_refs >= 0x7FFFFFFF) return -12;
        g_eventfd[s].ctx_refs++;
        slot = s;
    }
    return slot;
}

// eventfd_signal(): add one and wake pollers, the same thing a write of 1 does.
// a slot the container still references stays usable after the caller's close, so
// the signal is delivered even then (the fd is just gone).
void LinuxSyscall::DriEventfdSignal(int slot) {
    if (slot < 0 || slot >= EVENTFD_MAX) return;
    g_eventfd[slot].counter++;
    g_eventfd[slot].seq++;
    poll_wake_eventfd(slot);
}

// eventfd_ctx_put(): one container reference less. the slot itself is reclaimed by
// the last fd close or, if that came first, by this very put (upstream's kref).
void LinuxSyscall::DriEventfdPut(int slot) {
    if (slot < 0 || slot >= EVENTFD_MAX) return;
    if (g_eventfd[slot].ctx_refs) g_eventfd[slot].ctx_refs--;
    if (!g_eventfd[slot].ctx_refs && !g_eventfd[slot].fd_refs) g_eventfd[slot].used = false;
}


// map frames the caller already holds one reference each on into the caller, MAP_SHARED.
// owns those references in every outcome: on success the ptes carry them, on failure
// they are dropped here.
int64_t LinuxSyscall::MapForeignFrames(Process* task, uint64_t addr, uint64_t len, uint32_t prot,
                                       uint32_t flags, const uint64_t* frames, uint64_t n, uint64_t pte_attr) {
    (void)addr;
    auto drop_from = [&](uint64_t from) { for (uint64_t k = from; k < n; k++) PMM::FreeFrame(frames[k]); };
    // MAP_FIXED is refused and a hint is ignored: a device mapping is placed by the kernel only. no Mesa
    // or libdrm path maps a GEM object MAP_FIXED (they pass NULL and the kernel picks).
    if (!task || !task->is_user() || len == 0 || n * PAGE_SIZE != len || (flags & 0x10)) { drop_from(0); return -22; }
    // these ptes land in a container's live address space, so its mm lock is held. g_mmap_lock
    // is only the revert-mode lock, so it is never nested under mm.
    // the two are released in LIFO order.
    bool mf_mmh = lsx::mm_lock_as(task->address_space);
    int64_t mf_ret = -12;
    if (!mf_mmh) g_mmap_lock.Lock();
    {
        uint64_t vbase = choose_mmap_base(task, 0, len);
        if (vbase) {
            uint64_t pflags = page_flags_from_prot(prot) | PTE_SHARED | pte_attr;   // pte_attr: the object's pat caching bits
            uint64_t done = 0;
            for (; done < n; done++)
                if (!KernelVMM::MapPageInAddressSpace(task->address_space, vbase + done * PAGE_SIZE, frames[done], pflags)) break;
            if (done == n && add_region(task, vbase, vbase + len, pflags, USER_REGION_MMAP)) {
                if (as_live_here(task))
                    for (uint64_t o = 0; o < len; o += PAGE_SIZE) KernelVMM::InvalidatePage(vbase + o);
                if (vbase + len > mm_arena(task)->next_mmap_base) mm_commit(task, vbase + len);   // never backwards
                mf_ret = (int64_t)vbase;
            } else {
                // unwind: a mapped page gives its reference back through the vmm (which also uncharges the cgroup
                // ledger it charged when mapping); the rest were never mapped. nothing was visible yet.
                for (uint64_t k = 0; k < done; k++) KernelVMM::UnmapPageInAddressSpace(task->address_space, vbase + k * PAGE_SIZE, true);
                drop_from(done);
            }
        } else {
            drop_from(0);
        }
    }
    if (mf_mmh) lsx::mm_unlock_as(task->address_space);
    else g_mmap_lock.Unlock();
    return mf_ret;
}

// lockdep-lite (kurono.lockcheck): register kls + the linux locks with their order
// ranks. g_rext_lock is file-local to ls_mm.cpp and registers there.
void ls_lockcheck_register_mm();
void ls_lockcheck_register() {
    LockCheck::Register((const void*)&g_kls_word,   LockCheck::RANK_KLS,   "kls");
    LockCheck::Register((const void*)&g_mmap_lock,  LockCheck::RANK_MM,    "mm");
    LockCheck::Register((const void*)&g_shm_lock,   LockCheck::RANK_SHM,   "shm");
    LockCheck::Register((const void*)&g_futex_lock, LockCheck::RANK_FUTEX, "futex");
    LockCheck::Register((const void*)&g_sig_lock,   LockCheck::RANK_SIG,   "sig");
    // the bridge's TCPStack mutation lock, LOCK_ORDER level 4. measured with kurono.lockcheck=1,
    // it nests above vfs, alarm and sched, and below mm and proc.
    LockCheck::Register((const void*)&g_net_lock,   LockCheck::RANK_NET,   "net");
    ls_lockcheck_register_mm();
    ls_lockcheck_register_sig();   // lock ranks for the alarm, sigalt, sleep-wait and pty leaves.
}

// helpers for the kernel syscall lock.
bool ls_kls_global() { return g_kls_global; }
bool ls_boot_flag(const char* token) {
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

// what a dying thread still holds gets FUTEX_OWNER_DIED, and one waiter is woken. every pointer
// belongs to the program, so each word is read through the page tables, and a bad one ends the walk.
namespace plim {
static bool robust_read64(Process* t, uint64_t addr, uint64_t* out) {
    if (addr & 7) return false;
    uint64_t as = __atomic_load_n(&t->address_space.v, __ATOMIC_ACQUIRE);
    if (!as) return false;
    MmUserScope _um(as);
    uint64_t fl = KernelVMM::QueryPageFlagsInAddressSpace(as, addr & ~0xFFFULL);
    if (!(fl & PTE_PRESENT) || !(fl & PTE_USER)) return false;
    uint64_t phys = KernelVMM::QueryMappingInAddressSpace(as, addr);
    if (!phys) return false;
    *out = *(const uint64_t*)PMM::PhysToVirt(phys);
    return true;
}

static void robust_release(Process* t, uint64_t uaddr, uint32_t tid, bool pending_op) {
    uint32_t old = 0;
    if (!futex_rmw_user(t, uaddr, 8, tid, &old)) return;
    // a pending lock that was never taken still owes its waiters a wake
    if (((old & 0x3FFFFFFFu) == tid && (old & 0x80000000u)) || (pending_op && old == 0))
        lsx::futex_do_wake(t->address_space, (uintptr_t)uaddr, lsx::futex_phys_key(t, (uintptr_t)uaddr), 1, 0xFFFFFFFFu);
}

void robust_task_exit(LinuxProcess* p) {
    if (!p || !p->task) return;
    const uint64_t head = robust_take(LinuxSyscall::SlotOf(p));
    Process* t = p->task;
    if (!head || !t->is_user()) return;
    uint64_t next = 0, offset = 0, pending = 0;
    if (!robust_read64(t, head, &next) || !robust_read64(t, head + 8, &offset) ||
        !robust_read64(t, head + 16, &pending)) return;
    const uint32_t tid = p->pid;
    for (int n = 0; n < 2048 && (next & ~1ull) != head && (next & ~1ull); n++) {
        const uint64_t entry = next & ~1ull;
        const bool have = robust_read64(t, entry, &next);
        if (entry != (pending & ~1ull)) robust_release(t, entry + offset, tid, false);
        if (!have) break;
    }
    if (pending & ~1ull) robust_release(t, (pending & ~1ull) + offset, tid, true);
}
}  // namespace plim
