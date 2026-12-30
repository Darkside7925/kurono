#include "stress.h"
#include "scheduler.h"
#include "../system/limits.h"
#include "stallrec.h"
#include "spinlock.h"
#include "kernel_locks.h"
#include "lockcheck.h"      // lockdep-lite ranks + blocking hooks (kurono.lockcheck)
#include "smp.h"            // per-cpu current process for application processors
#include "cgroup.h"         // cpu.max bandwidth charge on the tick paths
#include "../kernel/heap.h"
#include "../kernel/vmm.h"
#include "../kernel/pmm.h"
#include "../linux/ld_kurono.h"   // LdKurono::ReleaseProcess
#include "../linux/linux_syscall.h"   // KlsHeldHere for CondResched
#include "../linux/ls_internal.h"     // mm_lock_as for AS destroy / yprot
#include "../kernel/hrtimer.h"
#include "../kernel/kvdso.h"    // userspace vdso time page tick
#include "../kernel/panic.h"
#include "../drivers/serial.h"
#include "../drivers/audio_server.h"
#include "../drivers/timer.h"   // TSC ms clock for sleep deadlines
#include "../drivers/cpu_detect.h"   // tsc frequency for the vrblock stint charge
#include "../hal/hal.h"
#include "../system/logging.h"
#include "../system/kos.h"         // Kos::Cmdline for the asguard-retry boot flag
#include "../kernel/userspace.h"   // sched=2 partition: session cpu of a leader

// Global kernel locks (declared in proc/kernel_locks.h)
Spinlock g_net_lock;
Spinlock g_input_lock;
Spinlock g_vfs_lock;
Spinlock g_fb_lock;
Spinlock g_audio_lock;
Spinlock g_log_lock;

// guards the ready queue and the step that picks a thread and marks it running.
// taken with interrupts off, so a timer tick on the same core can't deadlock on it.
static Spinlock g_sched_lock;

// another cpu's current task, loaded once. PerCpu::current is a plain pointer that the
// owning cpu nulls or retargets at any time, so a null check followed by a second read
// could dereference null or a different task.
static inline Process* cpu_current(PerCpu* pc) {
    return pc ? __atomic_load_n(&pc->current, __ATOMIC_ACQUIRE) : nullptr;
}

// switch_to.asm helpers
extern uint64_t hal_pid_busy_ms(uint32_t pid);   // per-pid busy ms side table, hal.cpp
extern void     hal_pid_cpu_forget(uint32_t pid);   // drop the pid's counters at reap
extern "C" void scheduler_switch_to(uint64_t* prev_saved_rsp,
                                    uint64_t  next_saved_rsp);
extern "C" [[noreturn]] void scheduler_jump_to(uint64_t saved_rsp);

bool g_run_bits = true;   // kurono.runbits=0, see rt_add
bool g_run_bits_lose = false;   // test only, kurono.runbits=lose
bool g_run_bits_slow = false;   // test only, kurono.runbits=slow: now and then 1 ms between a store and its mark

namespace {
// 8 mb user stack (matches the linux main-thread default) so large static
// binaries like ffmpeg have room; grows down from user_stack_top to base
// 0x3fa00000, still ~506 mb above the mmap arena at 0x20000000.
constexpr uint64_t USER_STACK_BYTES = 8 * 1024 * 1024;
// 128 KB is a lot, but a wayland client's sendmsg runs the compositor right on this stack,
// and firefox's crypto goes deep as well. 16 and 64 KB both overflowed.
constexpr uint64_t KERNEL_STACK_BYTES = 128 * 1024;
constexpr uint64_t USER_STACK_TOP = USERSPACE_BASE + 0x00200000ULL;
// where a program's mmap area starts. has to be above all physical ram: the kernel reaches
// frames at their own address, and a user mapping there would cover one of them.
constexpr uint64_t USER_MMAP_BASE = 0x0000100000000000ULL;

// Lightweight IRQ-disable RAII guard for short scheduler critical sections.
// Cheaper than the global spinlocks and safe to nest (each guard snapshots
// its own caller-IF state, restores it on destruction).
struct IrqGuard {
    uint64_t flags;
    inline IrqGuard() {
        __asm__ __volatile__("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    }
    inline ~IrqGuard() {
        if (flags & 0x200ULL) __asm__ __volatile__("sti" ::: "memory");
    }
    IrqGuard(const IrqGuard&) = delete;
    IrqGuard& operator=(const IrqGuard&) = delete;
};

static inline uint8_t prio_tier_for_safe(Process* p) {
    if (!p) return (uint8_t)PRIO_NORMAL;
    return (p->prio_tier < PRIO_TIER_COUNT) ? p->prio_tier : (uint8_t)PRIO_NORMAL;
}

// charges cpu time to a cgroup with a limit. a task uses up its own slice first, then takes
// another from the group's pool. an empty pool parks it until the next period.
// tasks without a cgroup leave at the first compare.
static const uint64_t CG_CPU_SLICE_US = 5000;   // cfs-bandwidth style local slice
static void cgroup_charge_cpu(Process* p, uint64_t used_us) {
    if (!p || p->cgroup_id == 0 || used_us == 0) return;
    if (!Cgroup::CpuHasQuota(p->cgroup_id)) return;
    if (p->cgroup_quota_left_us >= used_us) {
        p->cgroup_quota_left_us -= used_us;
        return;
    }
    uint64_t need = used_us - p->cgroup_quota_left_us;
    p->cgroup_quota_left_us = 0;
    uint64_t want = need > CG_CPU_SLICE_US ? need : CG_CPU_SLICE_US;
    uint64_t until = 0;
    uint64_t got = Cgroup::CpuAcquireSlice(p->cgroup_id, want,
                                           Timer::GetRealMs64(), &until);
    if (got >= need) {
        p->cgroup_quota_left_us = got - need;
        p->cgroup_throttle_until_ms = 0;
    } else {
        // the period pool is dry (or could not cover the debt): park until
        // the earliest instant every exhausted ancestor refills.
        p->cgroup_quota_left_us = 0;
        p->cgroup_throttle_until_ms = until;
    }
}

static void init_user_frame(Process* proc, uint64_t rip, uint64_t rsp) {
    memset(&proc->user_frame, 0, sizeof(proc->user_frame));
    proc->user_frame.rip = rip;
    proc->user_frame.rsp = rsp;
    proc->user_frame.cs = (uint64_t)(GDT_USER_CODE_SELECTOR | 3);
    proc->user_frame.ss = (uint64_t)(GDT_USER_DATA_SELECTOR | 3);
    proc->user_frame.rflags = 0x202ULL;
    proc->has_user_frame = true;
}

static bool alloc_kernel_stack(Process* proc) {
    void* kernel_stack = PMM::AllocBytes(KERNEL_STACK_BYTES);
    if (!kernel_stack) return false;

    proc->kernel_stack_top = (uint64_t)(uintptr_t)kernel_stack + KERNEL_STACK_BYTES;
    return true;
}

// processes alive right now. the limit counts these and not the pids handed out, because
// those only ever go up.
static uint32_t g_live_proc_count = 0;
// creators run on aps (clone), the bsp and the heartbeat at once, so the cap check
// and the increment are one CAS reservation. every alloc-failure return undoes it,
// and the decrement is atomic too. an unlocked check-then-increment let the count
// drift, and a create that failed after init_process_common never gave its slot back.
static bool live_reserve(uint32_t cap);
static void live_release();
// ceiling on simultaneously-live tasks. kept at/below the linux process table
// size (LINUX_MAX_PROCS=64) since every schedulable user task pairs with a
// LinuxProcess slot.
// 256 was 171 full in a 40 minute session with firefox alone
static constexpr uint32_t MAX_LIVE_PROCS = 1024;

// cfs pack minimum vruntime - refreshed by every pick scan; read by the wake
// clamps and the task-28 clone debt cap.
static volatile uint64_t g_pack_min_vr = 0;

static bool live_reserve(uint32_t cap) {
    if (cap > Limits::Cap(Limits::TASKS)) cap = Limits::Cap(Limits::TASKS);
    uint32_t cur = __atomic_load_n(&g_live_proc_count, __ATOMIC_RELAXED);
    for (;;) {
        if (cur >= cap) { Limits::Full(Limits::TASKS); return false; }
        if (__atomic_compare_exchange_n(&g_live_proc_count, &cur, cur + 1, true,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) { Limits::Used(Limits::TASKS, cur + 1); return true; }
    }
}

static void live_release() {
    uint32_t cur = __atomic_load_n(&g_live_proc_count, __ATOMIC_RELAXED);
    while (cur > 0 && !__atomic_compare_exchange_n(&g_live_proc_count, &cur, cur - 1, true,
                                                   __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {}
}

static void init_process_common(Process* proc, const char* name, uint32_t priority) {
    memset(proc, 0, sizeof(Process));
    proc->pid = __atomic_fetch_add(&Scheduler::next_pid, 1u, __ATOMIC_RELAXED);
    proc->parent_pid = 0;
    // the live-task slot was reserved by the caller (live_reserve).

    int i = 0;
    while (name[i] && i < 31) {
        proc->name[i] = name[i];
        i++;
    }
    proc->name[i] = 0;

    proc->state = Process_Ready;
    proc->priority = priority;
    proc->sleep_ticks = 0;
    proc->exit_code = -1;
    proc->has_user_frame = false;
    proc->next_mmap_base = USER_MMAP_BASE;

    // Preemptive defaults; SpawnKernelProcess overrides these.
    proc->prio_tier         = (uint8_t)PRIO_NORMAL;
    proc->timeslice_ms_left = PROCESS_TIMESLICE_MS[PRIO_NORMAL];
    proc->sleep_until_ms    = 0;
    proc->cpu_ms_total      = 0;
    proc->saved_rsp         = 0;
    proc->is_kernel_proc    = false;
    proc->kstack            = {};
    proc->interactive_score = 8;        // start mid-range, decays under CPU
    proc->reaped            = 0;
    proc->last_wake_ms      = 0;
    proc->sleep_start_ms    = 0;
    proc->cgroup_quota_left_us      = 0;
    proc->cgroup_throttle_until_ms  = 0;

    // seed a valid fxsave image so the first fxrstor on switch-in doesn't #GP:
    // the memset zeroed the regs; set the default x87 control word (0x037f) and
    // mxcsr (0x1f80). user code resets these as it likes.
    *(uint16_t*)(proc->fpu_state + 0)  = 0x037F;   // fcw
    *(uint32_t*)(proc->fpu_state + 24) = 0x1F80;   // mxcsr
}

static uint32_t estimate_process_memory_kb(const Process* proc) {
    if (!proc) return 0;

    uint64_t bytes = 0;
    if (proc->kernel_stack_top) bytes += KERNEL_STACK_BYTES;
    if (proc->is_user()) bytes += USER_STACK_BYTES;

    for (int i = 0; i < PROCESS_MAX_USER_REGIONS; i++) {
        const UserMemoryRegion& region = proc->regions[i];
        if (!region.active || region.end <= region.start) continue;
        bytes += region.end - region.start;
    }

    return (uint32_t)((bytes + 1023ULL) / 1024ULL);
}

// the ready queue. the _nolock versions expect g_sched_lock to be held already. each task has two bits
// in a table, 'can run' and 'sleeps', so a wake or a tick does not have to walk every task. a bit that
// is set wrongly costs one extra look, a missing one would be a hang, so only a walk that checked
// twice clears it. kurono.runbits=0 walks them all.
static constexpr int RT_MAX = 2048;
static Process* g_rt_tab[RT_MAX];
static volatile uint64_t g_rt_run[RT_MAX / 64], g_rt_sleep[RT_MAX / 64];
static uint64_t g_rt_as[RT_MAX];  // their page tables; may name old ones, the task itself decides
static int g_rt_hi = 0;          // words in use
static inline void rt_set(volatile uint64_t* bits, Process* p) {
    if (__builtin_expect(g_run_bits_lose, 0)) {   // test only: one mark in 512 gets lost
        static volatile uint32_t s_n = 0;
        if ((__atomic_add_fetch(&s_n, 1u, __ATOMIC_RELAXED) & 511u) == 0) return;
    }
    if (__builtin_expect(g_run_bits_slow, 0)) {
        static volatile uint32_t s_m = 0;
        if ((__atomic_add_fetch(&s_m, 1u, __ATOMIC_RELAXED) & 63u) == 0) {
            const uint64_t e = __builtin_ia32_rdtsc() + Timer::TscPerMs();
            while (__builtin_ia32_rdtsc() < e) __asm__ volatile("pause");
        }
    }
    const uint32_t ix = __atomic_load_n(&p->run_ix, __ATOMIC_ACQUIRE);
    if (ix && ix <= (uint32_t)RT_MAX) __atomic_or_fetch(&bits[(ix - 1) >> 6], 1ull << ((ix - 1) & 63), __ATOMIC_SEQ_CST);
}
static void rt_add(Process* p) {
    if (p->run_ix) return;
    for (int i = 0; i < RT_MAX; i++) {
        if (g_rt_tab[i]) continue;
        g_rt_tab[i] = p;
        __atomic_store_n(&p->run_ix, (uint16_t)(i + 1), __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_rt_as[i], __atomic_load_n(&p->address_space.v, __ATOMIC_SEQ_CST), __ATOMIC_SEQ_CST);
        if (i / 64 + 1 > g_rt_hi) g_rt_hi = i / 64 + 1;
        rt_set(g_rt_run, p); rt_set(g_rt_sleep, p);   // the first walk finds out
        return;
    }
    if (g_run_bits) SerialLogger::Log("[sched] the table of tasks is full, walking all of them\r\n");
    g_run_bits = false;          // more than 2048 tasks: cannot happen with the live limit
}
static void rt_del(Process* p) {
    const uint32_t ix = p->run_ix;
    if (!ix) return;
    __atomic_store_n(&p->run_ix, (uint16_t)0, __ATOMIC_SEQ_CST);
    g_rt_tab[ix - 1] = nullptr;
    __atomic_store_n(&g_rt_as[ix - 1], (uint64_t)0, __ATOMIC_SEQ_CST);
    __atomic_and_fetch(&g_rt_run[(ix - 1) >> 6], ~(1ull << ((ix - 1) & 63)), __ATOMIC_SEQ_CST);
    __atomic_and_fetch(&g_rt_sleep[(ix - 1) >> 6], ~(1ull << ((ix - 1) & 63)), __ATOMIC_SEQ_CST);
}
static inline bool rt_true(const Process* p, bool sleep) {
    if (sleep) return __atomic_load_n(&p->sleep_ticks.v, __ATOMIC_SEQ_CST) != 0;
    const ProcessState st = __atomic_load_n(&p->state.v, __ATOMIC_SEQ_CST);
    return st == Process_Ready || st == Process_Running;
}
// the tasks a walk has to look at, one after the other; all of them with the flag off. next()
// skips nothing that is true at the time it looks.
struct TaskWalk {
    bool sleep, all; int w = -1, b = 0; uint64_t m = 0; Process* at = nullptr;
    explicit TaskWalk(bool sl) : sleep(sl), all(!g_run_bits) { if (all) at = Scheduler::ready_queue; }
    Process* next() {
        if (all) { Process* p = at; if (p) at = p->next; return p; }
        volatile uint64_t* bits = sleep ? g_rt_sleep : g_rt_run;
        for (;;) {
            while (!m) { if (++w >= g_rt_hi) return nullptr; m = __atomic_load_n(&bits[w], __ATOMIC_SEQ_CST); }
            b = __builtin_ctzll(m); m &= m - 1;
            Process* p = g_rt_tab[w * 64 + b];
            if (!p) continue;
            if (rt_true(p, sleep)) return p;
            __atomic_and_fetch(&bits[w], ~(1ull << b), __ATOMIC_SEQ_CST);
            if (rt_true(p, sleep)) { __atomic_or_fetch(&bits[w], 1ull << b, __ATOMIC_SEQ_CST); return p; }
        }
    }
};
// the tasks of one address space, under g_sched_lock
struct SpaceWalk {
    uint64_t as; int i = 0; bool all; Process* at = nullptr;
    explicit SpaceWalk(uint64_t a, int from = 0) : as(a), i(from), all(!g_run_bits) { if (all) at = Scheduler::ready_queue; }
    Process* next() {
        if (all) { while (at) { Process* p = at; at = p->next; if (p->address_space == as) return p; } return nullptr; }
        for (const int n = g_rt_hi * 64; i < n; ) {
            const int k = i++;
            if (__atomic_load_n(&g_rt_as[k], __ATOMIC_RELAXED) != as) continue;
            Process* p = g_rt_tab[k];
            if (p && p->address_space == as) return p;
        }
        return nullptr;
    }
};
// the list has the newest task first and the first of equals won: same here
static inline bool newer(const Process* a, const Process* b) { return g_run_bits && a->pid > b->pid; }

static void enqueue_process_nolock(Process* proc) {
    if (!proc) return;
    // Reject duplicate enqueue - caused leaked queue cycles on resume races.
    if (g_run_bits && proc->run_ix) return;
    for (Process* cur = Scheduler::ready_queue; cur; cur = cur->next) {
        if (cur == proc) return;
    }
    rt_add(proc);
    proc->next = Scheduler::ready_queue;
    Scheduler::ready_queue = proc;
}

static void remove_from_ready_queue_nolock(Process* proc) {
    if (!proc) return;
    rt_del(proc);
    if (Scheduler::ready_queue == proc) {
        Scheduler::ready_queue = proc->next;
        proc->next = nullptr;
        return;
    }
    Process* cursor = Scheduler::ready_queue;
    while (cursor && cursor->next != proc) cursor = cursor->next;
    if (cursor) {
        cursor->next = proc->next;
    }
    proc->next = nullptr;
}

static void enqueue_process(Process* proc) {
    if (!proc) return;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    enqueue_process_nolock(proc);
    g_sched_lock.UnlockIrqRestore(f);
}


static void remove_from_ready_queue(Process* proc) {
    if (!proc) return;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    remove_from_ready_queue_nolock(proc);
    g_sched_lock.UnlockIrqRestore(f);
}

// family lists (parent, first_child, next_sibling) are changed by the cloning cpu and by any reaper
// (heartbeat, another thread's waitpid, a group kill) at the same time under sched=2, so they get
// their own lock. it is a leaf lock: no other lock is taken while it is held, so it nests inside
// g_sched_lock. The _nolock forms assume it is held.
static Spinlock g_tree_lock;

static void link_child_nolock(Process* parent, Process* child) {
    if (!parent || !child) return;
    child->parent = parent;
    child->parent_pid = parent->pid;
    child->next_sibling = parent->first_child;
    parent->first_child = child;
}

static void link_child(Process* parent, Process* child) {
    if (!parent || !child) return;
    uint64_t f; g_tree_lock.LockIrqSave(&f);
    link_child_nolock(parent, child);
    g_tree_lock.UnlockIrqRestore(f);
}

static void unlink_child_nolock(Process* parent, Process* child) {
    if (!parent || !child) return;

    if (parent->first_child == child) {
        parent->first_child = child->next_sibling;
        child->next_sibling = nullptr;
        return;
    }

    Process* cursor = parent->first_child;
    while (cursor && cursor->next_sibling != child) cursor = cursor->next_sibling;
    if (cursor) {
        cursor->next_sibling = child->next_sibling;
    }
    child->next_sibling = nullptr;
}

// take a dying task off the family lists in one tree-lock hold: unlink it from its
// parent; its child threads that share its address space move to that parent (see
// DestroyProcess, sched_17), every other child is orphaned.
static void detach_from_family(Process* proc) {
    if (!proc) return;
    uint64_t f; g_tree_lock.LockIrqSave(&f);
    Process* adopt = (proc->is_thread() && proc->parent &&
                      proc->parent->address_space == proc->address_space) ? proc->parent : nullptr;
    if (proc->parent) {
        unlink_child_nolock(proc->parent, proc);
        proc->parent = nullptr;
        proc->parent_pid = 0;
    }
    Process* child = proc->first_child;
    while (child) {
        Process* next_child = child->next_sibling;
        child->next_sibling = nullptr;
        if (adopt && child->address_space == proc->address_space && child->is_thread()) {
            link_child_nolock(adopt, child);
        } else {
            child->parent = nullptr;
            child->parent_pid = 0;
        }
        child = next_child;
    }
    proc->first_child = nullptr;
    g_tree_lock.UnlockIrqRestore(f);
}

static void sched_int_to_str(int value, char* out, int out_len) {
    if (!out || out_len < 2) return;
    if (value < 0) {
        out[0] = '-';
        sched_int_to_str(-value, out + 1, out_len - 1);
        return;
    }

    char tmp[16];
    int len = 0;
    do {
        tmp[len++] = (char)('0' + (value % 10));
        value /= 10;
    } while (value && len < (int)sizeof(tmp));

    int i = 0;
    while (len > 0 && i < out_len - 1) {
        out[i++] = tmp[--len];
    }
    out[i] = 0;
}

static void sched_log_process_event(Process* proc, const char* event, const char* detail) {
    if (!proc) return;
    RuntimeLog::LogProcessEvent(proc->name, (int)proc->pid, event, detail);
}

static void sched_log_exit(Process* proc, int exit_code) {
    if (!proc) return;

    char detail[64];
    char exit_text[16];
    sched_int_to_str(exit_code, exit_text, sizeof(exit_text));

    detail[0] = 0;
    int i = 0;
    const char* prefix = "exit_code=";
    while (prefix[i] && i < (int)sizeof(detail) - 1) {
        detail[i] = prefix[i];
        i++;
    }
    detail[i] = 0;
    int j = 0;
    while (exit_text[j] && i < (int)sizeof(detail) - 1) {
        detail[i++] = exit_text[j++];
    }
    detail[i] = 0;

    sched_log_process_event(proc, "exited", detail);
}
}

// Forward declaration - definition is in the preemptive-internals block
// further down.  Plain file-scope linkage so both halves of this TU see it.
extern bool g_preemptive_active;

Process* Scheduler::current_process = nullptr;
Process* Scheduler::ready_queue = nullptr;
uint32_t Scheduler::next_pid = 1;

void Scheduler::Init() {
    // lockdep-lite (kurono.lockcheck): rank the named locks in side tables; no
    // field is added to Spinlock or Process. registration is unconditional (a
    // few stores); the checker itself only runs when the boot flag turns it on.
    LockCheck::Register(&g_sched_lock, LockCheck::RANK_SCHED, "sched");
    LockCheck::Register(&g_tree_lock,  LockCheck::RANK_TREE,  "tree");
    LockCheck::RegisterAll();
    // create the idle process (pid 0). the current execution flow becomes the first
    // process.
}

Process* Scheduler::CreateProcess(const char* name, void (*entry_point)(), uint32_t priority) {
    (void)entry_point;
    if (!live_reserve(MAX_LIVE_PROCS)) return nullptr; // live-task cap
    Process* proc = (Process*)KernelHeap::Alloc(sizeof(Process));
    if (!proc) { live_release(); return nullptr; }

    init_process_common(proc, name, priority);
    // the creating task of this cpu (a launcher on the desktop cpu under
    // kurono.svccpu; the global names cpu 0's proc).
    if (Process* cp = GetCurrentProcess()) {
        link_child(cp, proc);
    }
    
    
    // add to queue
    enqueue_process(proc);
    sched_log_process_event(proc, "created", "native kernel task");
    
    return proc;
}

Process* Scheduler::CreateUserProcess(const char* name, uint64_t entry_point, uint32_t priority) {
    if (!live_reserve(MAX_LIVE_PROCS)) return nullptr;  // live-task cap

    Process* proc = (Process*)KernelHeap::Alloc(sizeof(Process));
    if (!proc) { live_release(); return nullptr; }
    init_process_common(proc, name, priority);
    proc->flags = PROCESS_FLAG_USER;
    proc->rip = (uintptr_t)entry_point;

    proc->address_space = KernelVMM::CreateAddressSpace();
    if (!proc->address_space) {
        KernelHeap::Free(proc);
        live_release();
        return nullptr;
    }

    if (!alloc_kernel_stack(proc)) {
        KernelVMM::DestroyAddressSpace(proc->address_space);
        KernelHeap::Free(proc);
        live_release();
        return nullptr;
    }

    void* user_stack_phys = PMM::AllocBytes(USER_STACK_BYTES);
    if (!user_stack_phys) {
        PMM::FreeBytes((void*)(uintptr_t)(proc->kernel_stack_top - KERNEL_STACK_BYTES), KERNEL_STACK_BYTES);
        KernelVMM::DestroyAddressSpace(proc->address_space);
        KernelHeap::Free(proc);
        live_release();
        return nullptr;
    }

    uint64_t user_stack_base = USER_STACK_TOP - USER_STACK_BYTES;
    for (uint64_t offset = 0; offset < USER_STACK_BYTES; offset += PAGE_SIZE) {
        bool mapped = KernelVMM::MapPageInAddressSpace(
            proc->address_space,
            user_stack_base + offset,
            (uint64_t)(uintptr_t)user_stack_phys + offset,
            PTE_USER | PTE_WRITABLE
        );
        if (!mapped) {
            for (uint64_t rollback = 0; rollback < offset; rollback += PAGE_SIZE) {
                KernelVMM::UnmapPageInAddressSpace(proc->address_space, user_stack_base + rollback, false);
            }
            PMM::FreeBytes(user_stack_phys, USER_STACK_BYTES);
            PMM::FreeBytes((void*)(uintptr_t)(proc->kernel_stack_top - KERNEL_STACK_BYTES), KERNEL_STACK_BYTES);
            KernelVMM::DestroyAddressSpace(proc->address_space);
            KernelHeap::Free(proc);
            live_release();
            return nullptr;
        }
    }

    proc->user_stack_top = USER_STACK_TOP - 16;
    proc->rsp = (uintptr_t)proc->user_stack_top;
    init_user_frame(proc, entry_point, proc->user_stack_top);
    // the creating task of this cpu (a launcher on the desktop cpu under
    // kurono.svccpu; the global names cpu 0's proc).
    if (Process* cp = GetCurrentProcess()) {
        link_child(cp, proc);
    }
    enqueue_process(proc);
    sched_log_process_event(proc, "created", "native user task");
    return proc;
}

// [klsphase] (kurono.klsprof=1, printed by linux_syscall.cpp): tsc per phase of
// CloneUserProcess: alloc, log, init, as (CloneAddressSpace), kstack, copy.
static uint64_t g_kph_clone[8];
uint64_t* KphCloneAcc() { return g_kph_clone; }
static inline uint64_t kph_tsc() { uint32_t lo, hi; __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }
#define KPH_MARK(i) do { if (kph_t) { uint64_t _n = kph_tsc(); g_kph_clone[i] += _n - kph_t; kph_t = _n; } } while (0)

Process* Scheduler::CloneUserProcess(Process* parent) {
    if (!parent || !parent->is_user() || !parent->has_user_frame ||
        !live_reserve(MAX_LIVE_PROCS)) {
        return nullptr;
    }
    uint64_t kph_t = LinuxSyscall::KlsProfOn() ? kph_tsc() : 0;

    Process* proc = (Process*)KernelHeap::Alloc(sizeof(Process));
    if (!proc) { live_release(); return nullptr; }
    KPH_MARK(0);

    init_process_common(proc, parent->name, parent->priority);   // before the log line below, which has its name and pid
    KPH_MARK(1);
    {
        char detail[64];
        char pid_text[16];
        sched_int_to_str((int)parent->pid, pid_text, sizeof(pid_text));
        detail[0] = 0;
        int i = 0;
        const char* prefix = "cloned_from=";
        while (prefix[i] && i < (int)sizeof(detail) - 1) {
            detail[i] = prefix[i];
            i++;
        }
        detail[i] = 0;
        int j = 0;
        while (pid_text[j] && i < (int)sizeof(detail) - 1) {
            detail[i++] = pid_text[j++];
        }
        detail[i] = 0;
        sched_log_process_event(proc, "created", detail);
    }
    KPH_MARK(2);
    memcpy(proc->exe_path, parent->exe_path, sizeof(proc->exe_path));
    proc->flags = parent->flags;
    // sched=2: a fork child owns a copied address space and is not claimable until sys_fork
    // finishes building it (slot, fds, rax=0) and marks it AP_OK itself. inheriting the
    // parent's AP_OK, or THREAD, lets an idle ap resume it half-built; old mode keeps them.
    if (Scheduler::SchedV2()) proc->flags &= ~(PROCESS_FLAG_AP_OK | PROCESS_FLAG_THREAD);
    // old mode: never inherit AP_OK either - a fork child of a SpawnDetached leader would
    // be claimable by an ap before sys_fork has built it. it runs like any old-mode fork
    // child.
    else proc->flags &= ~PROCESS_FLAG_AP_OK;
    proc->rip = parent->rip;
    proc->rbp = parent->rbp;
    proc->rsp = parent->rsp;
    proc->user_stack_top = parent->user_stack_top;
    // a fork stays in its parent's cgroup (v2 semantics); nice carries the
    // cpu.weight mapping with it.
    proc->cgroup_id = parent->cgroup_id;
    proc->nice = parent->nice;

    // the page tables and the region list are copied under one lock. with two, another thread
    // could mmap in between and the child would get half of it. the caller flushes the tlb.
    uint64_t clone_as = parent->address_space;
    bool clone_mmh = lsx::mm_lock_as(clone_as);
    // snapshot the parent's region table + arena FIRST, under the same span as
    // the pte clone below, so the two cannot disagree. snapshotting before the
    // clone (not after) keeps the demotion -> shootdown gap at just the clone
    // walk: a sibling that still has a stale WRITABLE tlb entry must not run
    // long after its pte went COW (it would write the shared frame).
    proc->next_mmap_base = parent->next_mmap_base;
    memcpy(proc->regions, parent->regions, sizeof(proc->regions));
    proc->address_space = KernelVMM::CloneAddressSpace(parent->address_space);
    if (!proc->address_space) {
        if (clone_mmh) lsx::mm_unlock_as(clone_as);
        SMP::BroadcastTlbFlush();   // a partial clone may have demoted
        KernelHeap::Free(proc);
        live_release();
        return nullptr;
    }
    if (clone_mmh) lsx::mm_unlock_as(clone_as);
    KPH_MARK(3);

    if (!alloc_kernel_stack(proc)) {
        KernelVMM::DestroyAddressSpace(proc->address_space);   // the child's own, not locked
        KernelHeap::Free(proc);
        live_release();
        return nullptr;
    }
    KPH_MARK(4);

    proc->user_frame = parent->user_frame;
    proc->has_user_frame = parent->has_user_frame;
    // the forked child IS a copy of the calling thread, so it must inherit that
    // thread's tls pointer (fs base) and fpu/sse state. without this the child
    // runs with fs base == 0 and musl's first tls access (%fs:0) reads NULL and
    // #PFs in set_tid_address/thread setup.
    proc->fs_base = parent->fs_base;
    for (int b = 0; b < 512; b++) proc->fpu_state[b] = parent->fpu_state[b];
    link_child(parent, proc);
    enqueue_process(proc);
    KPH_MARK(5);
    return proc;
}

// create a real thread: a schedulable task that SHARES the parent's address
// space (same cr3 - page tables are not cloned) but owns a fresh kernel stack
// and runs on the caller-provided user stack. mirrors CloneUserProcess except
// for the shared address_space + the PROCESS_FLAG_THREAD marker that keeps
// DestroyProcess from tearing the address space down on thread exit.
Process* Scheduler::CreateUserThread(Process* parent, uint64_t child_stack,
                                     uint64_t tls_base, bool set_tls) {
    if (!parent || !parent->is_user() || !parent->has_user_frame || !child_stack ||
        !live_reserve(MAX_LIVE_PROCS)) {
        return nullptr;
    }

    Process* proc = (Process*)KernelHeap::Alloc(sizeof(Process));
    if (!proc) { live_release(); return nullptr; }

    init_process_common(proc, parent->name, parent->priority);
    memcpy(proc->exe_path, parent->exe_path, sizeof(proc->exe_path));
    // user + thread: shares the address space, must not free it on exit
    proc->flags = PROCESS_FLAG_USER | PROCESS_FLAG_THREAD;
    // threads live in their creator's cgroup; inherit the weight-derived nice
    // too so the whole group runs at one cfs rate.
    proc->cgroup_id = parent->cgroup_id;
    proc->nice = parent->nice;

    // share the parent's address space verbatim - same pml4 phys / cr3
    proc->address_space = parent->address_space;

    if (!alloc_kernel_stack(proc)) {
        KernelHeap::Free(proc);
        live_release();
        return nullptr;
    }

    // start from the parent's saved user frame so cs/ss/rflags and the clone()
    // call-site rip are correct, then point the thread at its own stack and make
    // the syscall "return" 0 in the child like a real clone().
    proc->user_frame = parent->user_frame;
    proc->user_frame.rsp = child_stack;
    proc->user_frame.rbp = 0;
    proc->user_frame.rax = 0;
    proc->has_user_frame = true;

    proc->user_stack_top = child_stack;
    proc->rip = (uintptr_t)proc->user_frame.rip;
    proc->rsp = (uintptr_t)child_stack;
    proc->rbp = 0;
    proc->next_mmap_base = parent->next_mmap_base;
    // the child starts at the parent's vruntime. from 0 it would hog the cpu until it caught up.
    // the debt is capped at one slice, or children of a slow parent crawl.
    {
        uint64_t pv = parent->vruntime;
        uint64_t cap = __atomic_load_n(&g_pack_min_vr, __ATOMIC_RELAXED) + 24;
        proc->vruntime = (pv > cap) ? cap : pv;
    }

    // clone_settls: store the thread's tls as its saved fs base so LoadUserFrame
    // installs it when this thread is switched in. do NOT wrmsr here - the
    // parent is still running, and writing fs base now would clobber the
    // parent's tls. inherit the parent's fs base otherwise.
    proc->fs_base = set_tls ? tls_base : parent->fs_base;
    // start from a copy of the parent's vector state (valid fxsave image).
    for (int b = 0; b < 512; b++) proc->fpu_state[b] = parent->fpu_state[b];

    link_child(parent, proc);
    // nobody may pick this thread before clone has finished setting it up, so it is pinned to
    // the first cpu until then.
    if (Scheduler::SchedV2()) proc->cpu_affinity = 1;
    // in the old mode, when the creator is an ap (a SpawnDetached daemon), the bsp also
    // runs ring 3, so the half-built thread is pinned to the creating ap. That cpu is busy
    // in this clone syscall and cannot pick the thread either.
    else if (SMP::CpuIndex() != 0 && SMP::CpuIndex() < 8) {
        proc->cpu_affinity = (uint8_t)(1u << SMP::CpuIndex());
        proc->last_run_cpu = (uint8_t)SMP::CpuIndex();
    }
    enqueue_process(proc);
    sched_log_process_event(proc, "created", "native user thread");
    return proc;
}

void Scheduler::MarkProcessExited(Process* proc, int exit_code) {
    // reaped==1 = fully reaped (struct may be freed): never touch. reaped==2 =
    // DEFERRED (queued, still valid): the drain re-asserts Terminated on these
    // if a member re-blocked from its own kernel path, so allow the re-mark -
    // guarding on the truthy `reaped` blocked it and could leak the group.
    if (!proc || proc->reaped == 1 || proc->reaped == 3) return;   // 3 = being destroyed

    proc->exit_code = exit_code;
    // in one g_sched_lock hold together with the dequeue below. the pickers' locked
    // check-then-store sequences (ScheduleNextUser, from Running to Ready and from Ready
    // to Running) could otherwise overwrite an unlocked Terminated store.
    {
        uint64_t lf; g_sched_lock.LockIrqSave(&lf);
        __atomic_store_n((int*)&proc->state, (int)Process_Terminated, __ATOMIC_RELEASE);
        remove_from_ready_queue_nolock(proc);
        g_sched_lock.UnlockIrqRestore(lf);
    }
    // publish the Terminated store before the kick reads other cpus' current:
    // KickTaskCpu has no fence of its own, so without this a kick can be missed
    // for one tick.
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    // sched=2: a member running in ring 3 on another cpu stops now, not at its
    // next tick.
    if (Scheduler::SchedV2() && proc->is_user()) KickTaskCpu(proc);
    proc->sleep_ticks = 0;
    remove_from_ready_queue(proc);
    sched_log_exit(proc, exit_code);

    if (current_process == proc) {
        current_process = nullptr;
    }
}

int Scheduler::CollectByAddressSpace(uint64_t as, Process* self, Process** out, int max) {
    int n = 0;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    for (Process* p = ready_queue; as && p && n < max; p = p->next) {
        if (p == self || !p->is_user() || p->reaped || p->address_space != as) continue;
        // a thread that ended by itself belongs to the retire path. the leader is taken dead or alive
        if (p->is_thread() && p->state == Process_Terminated) continue;
        out[n++] = p;
    }
    g_sched_lock.UnlockIrqRestore(f);
    return n;
}

void Scheduler::EndTasks(Process** m, int n) {
    for (int i = 0; i < n; i++) MarkProcessExited(m[i], -9);
    QueueDeferredReap(m, n);
}

bool Scheduler::TasksBusy(Process** m, int n) {
    for (int i = 0; i < n; i++) {
        // one that was about to sleep in the kernel may have written its state after the mark
        if (__atomic_load_n(&m[i]->state.v, __ATOMIC_ACQUIRE) != Process_Terminated) MarkProcessExited(m[i], -9);
        if (TaskMayUseRecord(m[i])) return true;
    }
    return false;
}

void Scheduler::TakeLeaderPlace(Process* self, Process* leader) {
    uint64_t tf; g_tree_lock.LockIrqSave(&tf);
    if (self->parent) unlink_child_nolock(self->parent, self);
    self->parent = nullptr; self->parent_pid = 0; self->next_sibling = nullptr;
    if (leader && leader != self && leader->parent) link_child_nolock(leader->parent, self);
    self->flags &= ~PROCESS_FLAG_THREAD;
    g_tree_lock.UnlockIrqRestore(tf);
}

Process* Scheduler::WaitForChild(Process* parent, uint32_t child_pid, int* exit_code) {
    if (!parent) return nullptr;

    SpinLockGuard lg(g_tree_lock);
    Process* child = parent->first_child;
    while (child) {
        bool pid_match = child_pid == 0 || child->pid == child_pid;
        if (pid_match && child->state == Process_Terminated) {
            if (exit_code) *exit_code = child->exit_code;
            return child;
        }
        child = child->next_sibling;
    }

    return nullptr;
}

bool Scheduler::WaitForProcess(Process* proc, int* exit_code) {
    if (!proc || proc->state != Process_Terminated) return false;
    if (exit_code) *exit_code = proc->exit_code;
    return true;
}

// the current task, for the syscall stub. it compares this before and after the call: if the
// task changed, the new one's fpu state is loaded already and must not be restored again.
extern "C" void* sched_current_task_raw() {
    return (void*)Scheduler::GetCurrentProcess();
}

// the user's fpu and sse registers are saved on every way into the kernel and restored as the last
// step on every way out. In between they belong to the kernel. Restoring them at the task switch is
// too early: kernel sse code that runs afterwards zeroes xmm0 and xmm1 in the middle of a program's
// math. kurono.fxeager=0 restores at the switch instead, kurono.fpustress=1 is the test.
bool g_sched_fx_eager = true;

extern "C" void sched_user_fx_enter() {
    if (!g_sched_fx_eager) return;
    Process* p = Scheduler::GetCurrentProcess();
    if (p && p->is_user()) __asm__ __volatile__("fxsave %0" : "=m"(p->fpu_state));
}

extern "C" void sched_user_fx_exit() {
    if (!g_sched_fx_eager) return;
    Process* p = Scheduler::GetCurrentProcess();
    if (p && p->is_user()) __asm__ __volatile__("fxrstor %0" : : "m"(p->fpu_state));
}

// is proc's fpu_state already the authoritative copy (eager scheme)?
static inline bool fx_in_memory(const Process* proc) {
    return g_sched_fx_eager && proc && proc->is_user();
}

void UbNoteSave(const Process* p, const InterruptFrame* f, uint8_t site);   // hal.cpp [ubchk]
void UbNoteLoad(const Process* p, const InterruptFrame* f);
void Scheduler::SaveUserFrame(Process* proc, const InterruptFrame* frame,
                              uint8_t save_site) {
    if (!proc || !frame || !proc->is_user()) return;

    proc->user_frame = *frame;
    proc->has_user_frame = true;
    UbNoteSave(proc, frame, save_site);   // [ubchk]
    proc->last_save_site = save_site;   // torn-frame forensics
    proc->save_seq++;
    proc->rip = (uintptr_t)frame->rip;
    proc->rsp = (uintptr_t)frame->rsp;
    proc->rbp = (uintptr_t)frame->rbp;

    // checksum over the registers that have to survive a save and a load. a mismatch means that
    // something in the kernel wrote into the frame. rip, rsp and rax are left out, they may change.
    proc->frame_csum = frame->rbx ^ (frame->rbp * 0x9E3779B97F4A7C15ull)
                     ^ (frame->r12 << 1) ^ (frame->r13 >> 1)
                     ^ (frame->r14 * 3) ^ (frame->r15 + 0xD1B54A32D192ED03ull);
    proc->frame_csum_valid = 1;

    // the thread stops here and won't touch its stack until it runs again. remember a piece of it
    // and compare when it is loaded.
    if (save_site == 3 || save_site == 4 || save_site == 5 || save_site == 7) {
        CaptureStackCanary(proc);
    } else {
        // sites 1/2 (syscall entry/exit - the body may write its own stack)
        // and 6 (signal delivery writes a frame onto the stack) invalidate any
        // stale canary so they can't false-positive at the next resume. a
        // parker re-captures explicitly right after its site-1 save.
        proc->stk_canary_valid = 0;
    }

    // capture this task's live tls (fs base) + x87/sse state so a switch to a
    // sibling thread doesn't clobber them. fxsave/rdmsr are explicit asm (safe
    // under -mno-sse; sse is enabled in cr0/cr4 at boot).
    constexpr uint32_t MSR_FS_BASE = 0xC0000100;
    uint32_t lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(MSR_FS_BASE));
    proc->fs_base = ((uint64_t)hi << 32) | lo;
    // under the eager scheme the entry stub already put the user's state in
    // fpu_state; the registers now hold kernel scratch.
    if (!fx_in_memory(proc)) __asm__ __volatile__("fxsave %0" : "=m"(proc->fpu_state));
}

// lets the futex code take the scheduler lock inside its own, always in that order. a wake and the
// picker must not look at a thread's state at the same time, or a parked one is run again. the check
// behind the bits walks all tasks four times a second. a task that can run but has no bit gets one
// back, and a line goes to the log.
static uint32_t rt_wrong(Process* p) {
    const uint32_t ix = p->run_ix;
    if (!ix) return 8;
    const uint64_t b = 1ull << ((ix - 1) & 63);
    uint32_t w = 0;
    if (rt_true(p, false) && !(__atomic_load_n(&g_rt_run[(ix - 1) >> 6], __ATOMIC_SEQ_CST) & b)) w |= 1;
    if (rt_true(p, true) && !(__atomic_load_n(&g_rt_sleep[(ix - 1) >> 6], __ATOMIC_SEQ_CST) & b)) w |= 2;
    if (p->address_space && g_rt_as[ix - 1] != p->address_space) w |= 4;   // a teardown clears only the task's own
    return w;
}
void Scheduler::CheckRunBits() {
    if (!g_run_bits) return;
    static uint64_t s_at = 0;
    static uint32_t s_logs = 0;
    const uint64_t t0 = NowMs();
    static Process* s_was[8]; static uint32_t s_pid[8]; static int s_n = 0;
    if (t0 - s_at < (s_n ? 20u : 250u)) return;
    s_at = t0;
    Process* bad[8]; uint32_t pid[8]; int n = 0;
    {
        SpinLockGuard g(g_sched_lock);
        for (Process* p = ready_queue; p && n < 8; p = p->next) if (rt_wrong(p)) { bad[n] = p; pid[n++] = p->pid; }
    }
    // only who was wrong the last time as well is repaired; the others are looked at again soon
    int late = s_n, keep = 0;
    Process* now_p[8]; uint32_t now_pid[8]; const int now_n = n;
    for (int i = 0; i < n; i++) { now_p[i] = bad[i]; now_pid[i] = pid[i]; }
    for (int i = 0; i < now_n; i++)
        for (int k = 0; k < s_n; k++)
            if (now_p[i] == s_was[k] && now_pid[i] == s_pid[k]) { bad[keep] = now_p[i]; pid[keep++] = now_pid[i]; late--; break; }
    static uint32_t s_late = 0;
    if (late > 0 && s_late++ < 4) {
        SerialLogger::Log("[runbits] a mark came late: pid="); SerialLogger::LogDec((int)s_pid[0]); SerialLogger::Log(", nothing was lost\r\n");
    }
    s_n = now_n;
    for (int i = 0; i < now_n; i++) { s_was[i] = now_p[i]; s_pid[i] = now_pid[i]; }
    n = keep;
    if (!n) return;
    s_n = 0;
    auto tsc = []() { uint32_t a, d; __asm__ volatile("rdtsc" : "=a"(a), "=d"(d)); return ((uint64_t)d << 32) | a; };
    for (const uint64_t e = tsc() + Timer::TscPerMs() / 20; tsc() < e;) __asm__ volatile("pause");
    uint32_t what[8] = {}, st[8] = {};
    {
        SpinLockGuard g(g_sched_lock);
        for (Process* p = ready_queue; p; p = p->next)
            for (int i = 0; i < n; i++) {
                if (p != bad[i] || p->pid != pid[i]) continue;
                what[i] = rt_wrong(p); st[i] = (uint32_t)p->state;
                if (what[i] & 8) rt_add(p);
                const uint32_t ix = p->run_ix;
                if (!ix || !what[i]) continue;
                __atomic_or_fetch(&g_rt_run[(ix - 1) >> 6], 1ull << ((ix - 1) & 63), __ATOMIC_SEQ_CST);
                __atomic_or_fetch(&g_rt_sleep[(ix - 1) >> 6], 1ull << ((ix - 1) & 63), __ATOMIC_SEQ_CST);
                __atomic_store_n(&g_rt_as[ix - 1], (uint64_t)p->address_space, __ATOMIC_SEQ_CST);
            }
    }
    for (int i = 0; i < n; i++) {
        if (!what[i]) continue;
        SMP::KickOneIdle();
        if (s_logs++ >= 50) continue;
        SerialLogger::Log("[runbits] REPAIRED pid="); SerialLogger::LogDec((int)pid[i]);
        SerialLogger::Log(" missing="); SerialLogger::LogDec((int)what[i]);
        SerialLogger::Log(" (1 run, 2 sleep, 4 space, 8 place) state="); SerialLogger::LogDec((int)st[i]);
        SerialLogger::Log("\r\n");
    }
}
void Scheduler::SpaceMark(Process* p) {
    const uint32_t ix = __atomic_load_n(&p->run_ix, __ATOMIC_ACQUIRE);
    if (ix && ix <= (uint32_t)RT_MAX) __atomic_store_n(&g_rt_as[ix - 1], (uint64_t)p->address_space, __ATOMIC_SEQ_CST);
}
void Scheduler::RunMark(Process* p)   { rt_set(g_rt_run, p); }
void Scheduler::SleepMark(Process* p) { rt_set(g_rt_sleep, p); }
bool g_dead_guard = true;  // kurono.keepdead=net: only the net in LoadUserFrame and the panic for a dead cr3, to test them
bool g_keep_dead = true;   // kurono.keepdead=0: a park may overwrite the terminated mark (old)
bool Scheduler::SetLiveState(Process* t, ProcessState s) {
    // one step, so that callers without the state lock (a lent slice) are safe as well
    int st = __atomic_load_n((int*)&t->state, __ATOMIC_ACQUIRE);
    do {
        if (g_keep_dead && st == (int)Process_Terminated) return false;
    } while (!__atomic_compare_exchange_n((int*)&t->state, &st, (int)s, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    if (s == Process_Ready || s == Process_Running) RunMark(t);
    return true;
}
void Scheduler::StateLock(uint64_t* out_flags)  { g_sched_lock.LockIrqSave(out_flags); }
void Scheduler::StateUnlock(uint64_t flags)     { g_sched_lock.UnlockIrqRestore(flags); }

// read up to n bytes of user memory via the page-table walk (identity-mapped
// phys) - never a user-va deref, so this can run from the isr resume path.
// stops at the first unmapped page; returns bytes copied.
static int canary_read_user(Process* p, uint64_t va, uint8_t* dst, int n) {
    int got = 0;
    while (got < n) {
        uint64_t a  = va + (uint64_t)got;
        uint64_t ph = KernelVMM::QueryMappingInAddressSpace(p->address_space, a & ~0xFFFULL);
        if (!ph) break;
        int chunk = (int)(0x1000 - (a & 0xFFFULL));
        if (chunk > n - got) chunk = n - got;
        const uint8_t* src = (const uint8_t*)PMM::PhysToVirt((ph & ~0xFFFULL) | (a & 0xFFFULL));
        for (int i = 0; i < chunk; i++) dst[got + i] = src[i];
        got += chunk;
    }
    return got;
}

// debug: is this physical page part of a parked thread's stack? copy code asks before it
// writes. arming takes the write bit away, so that a stray write faults.
static volatile uint32_t g_yprot_count = 0;
// this runs in the page fault handler and in the timer path with interrupts off. try the lock,
// otherwise wait with interrupts on. if that would deadlock, go on without it: debug code only.
static bool yprot_mm_enter(uint64_t as) {
    if (!as) return false;
    if (lsx::mm_trylock_as(as)) return true;
    uint64_t fl;
    __asm__ __volatile__("pushfq; popq %0; sti" : "=r"(fl) :: "cc", "memory");
    bool h = lsx::mm_lock_as(as);
    __asm__ __volatile__("pushq %0; popfq" :: "r"(fl) : "cc", "memory");
    return h;
}
bool Scheduler::YProtArm(Process* p) {
    if (!p || !p->yret_va || !p->address_space) return false;
    uint64_t page = p->yret_va & ~0xFFFULL;
    // a leaf protection write into a live (possibly parked) address space takes its mm
    // lock like the mm syscalls, and is reentrant when the fault path already holds it.
    bool mmh = yprot_mm_enter(p->address_space);
    bool ok = KernelVMM::ProtectPageInAddressSpace(p->address_space, page,
            PTE_PRESENT | PTE_USER | PTE_NX);
    if (mmh) lsx::mm_unlock_as(p->address_space);
    if (!ok) return false;
    p->yprot_armed = 1;
    __atomic_add_fetch(&g_yprot_count, 1, __ATOMIC_RELAXED);
    return true;
}
static void yprot_disarm(Process* p, bool may_wait = true) {
    if (!p || !p->yprot_armed) return;
    bool mmh;
    if (may_wait) {
        mmh = yprot_mm_enter(p->address_space);
    } else {
        // the switch path may run under g_sched: never spin for mm there. if the
        // stripe is unavailable leave the trap ARMED - the task's next store to
        // the page faults and the #PF path disarms it.
        mmh = lsx::mm_trylock_as(p->address_space);
        if (!mmh) return;
    }
    p->yprot_armed = 0;
    __atomic_sub_fetch(&g_yprot_count, 1, __ATOMIC_RELAXED);
    KernelVMM::ProtectPageInAddressSpace(p->address_space,
        p->yret_va & ~0xFFFULL, PTE_PRESENT | PTE_USER | PTE_WRITABLE | PTE_NX);
    if (mmh) lsx::mm_unlock_as(p->address_space);
    if (p->address_space == KernelVMM::GetCurrentAddressSpace())
        KernelVMM::InvalidatePage(p->yret_va & ~0xFFFULL);
}
void Scheduler::YProtDisarm(Process* p) { yprot_disarm(p); }
bool Scheduler::YProtCheckFault(uint64_t as, uint64_t fault_va, uint64_t rip) {
    if (__atomic_load_n(&g_yprot_count, __ATOMIC_RELAXED) == 0) return false;
    uint64_t page = fault_va & ~0xFFFULL;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    Process* hit = nullptr;
    for (Process* p = ready_queue; p; p = p->next) {
        if (!p->yprot_armed || p->address_space != as) continue;
        if ((p->yret_va & ~0xFFFULL) == page) { hit = p; break; }
    }
    g_sched_lock.UnlockIrqRestore(f);
    if (!hit) return false;
    static uint32_t s_yw_logs = 0;
    if (s_yw_logs < 12) {
        s_yw_logs++;
        Process* w = GetCurrentProcess();
        SerialLogger::Log("[YWRITE] writer=");
        SerialLogger::LogDec(w ? (int)w->pid : -1);
        SerialLogger::Log(" rip=");
        SerialLogger::LogHex64(rip);
        SerialLogger::Log(" victim=");
        SerialLogger::LogDec((int)hit->pid);
        SerialLogger::Log(" va=");
        SerialLogger::LogHex64(fault_va);
        SerialLogger::Log("\r\n");
    }
    yprot_disarm(hit);   // restore RW; the faulting store retries + lands
    return true;
}

Process* Scheduler::PhysIsParkedYieldStack(uint64_t phys) {
    phys &= ~0xFFFULL;
    if (!phys) return nullptr;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    Process* hit = nullptr;
    for (Process* p = ready_queue; p; p = p->next) {
        if (p->reaped || !p->is_user() || !p->has_user_frame) continue;
        if (p->state == Process_Terminated && !p->on_cpu) continue;
        if (p->yret_phys && (p->yret_phys & ~0xFFFULL) == phys) { hit = p; break; }
    }
    g_sched_lock.UnlockIrqRestore(f);
    return hit;
}

// a live sibling that occupies the same musl stack slot, meaning user_stack_top is
// within a page of `top`. This tells a reused slot apart exactly. It does not depend
// on the parked depth or on the 156 KB neighbour spacing that fooled the rsp-range
// probe.
Process* Scheduler::LiveSiblingWithStackTop(uint64_t as, uint64_t top) {
    if (!as || !top) return nullptr;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    Process* hit = nullptr;
    // musl reuses a stack slot a few KB off from where it was. slots are about 156 KB apart, so
    // 16 KB finds the same slot again and never its neighbour.
    const uint64_t REUSE_WIN = 16ull << 10;
    for (Process* p = ready_queue; p; p = p->next) {
        if (p->reaped || !p->is_user() || !p->has_user_frame) continue;
        if (p->address_space != as || !p->user_stack_top) continue;
        if (p->state == Process_Terminated && !p->on_cpu) continue;
        uint64_t d = (p->user_stack_top > top) ? (p->user_stack_top - top)
                                               : (top - p->user_stack_top);
        if (d < REUSE_WIN) { hit = p; break; }
    }
    g_sched_lock.UnlockIrqRestore(f);
    return hit;
}

Process* Scheduler::FindStackOwnerInRange(uint64_t as, Process* exclude,
                                          uint64_t start, uint64_t end) {
    if (!as) return nullptr;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    Process* hit = nullptr;
    SpaceWalk walk(as);
    for (Process* p = walk.next(); p; p = walk.next()) {
        if (p == exclude || p->reaped || !p->is_user()) continue;
        if (p->address_space != as || !p->has_user_frame) continue;
        // a dead thread's stack may be freed, unless a cpu is still leaving on it.
        if (p->state == Process_Terminated && !p->on_cpu) continue;
        uint64_t rsp = p->user_frame.rsp;
        if (rsp >= start && rsp < end) { hit = p; break; }
    }
    g_sched_lock.UnlockIrqRestore(f);
    return hit;
}

int Scheduler::TidWords(uint64_t as, uint64_t* out, int max) {
    if (!as) return 0;
    int n = 0;
    SpinLockGuard g(g_sched_lock);
    SpaceWalk walk(as);
    for (Process* p = walk.next(); p; p = walk.next()) {
        const uint64_t c = p->clear_child_tid;
        if (!c) continue;
        if (n < max) out[n] = c;
        n++;
    }
    return n;
}

bool Scheduler::PageIsLiveStack(uint64_t as, Process* exclude, uint64_t pg,
                                uint64_t window) {
    if (!as) return false;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    bool hit = false;
    SpaceWalk walk(as);
    for (Process* p = walk.next(); p && !hit; p = walk.next()) {
        if (p == exclude || p->reaped || !p->is_user() || !p->has_user_frame) continue;
        if (p->address_space != as) continue;
        if (p->state == Process_Terminated && !p->on_cpu) continue;
        uint64_t rsp = p->user_frame.rsp & ~0xFFFULL;
        // the thread runs on another core, so its saved stack pointer is old and the real one can be
        // far below. keep everything under it.
        if (p->on_cpu) {
            uint64_t lo = (rsp > window) ? rsp - window : 0;
            if (pg >= lo && pg < rsp + window) { hit = true; break; }
            continue;
        }
        // PARKED victim (Ready/Blocked, not on_cpu): the saved rsp IS the live
        // rsp (it is not executing), so the in-use stack is exactly [rsp,
        // rsp+window). below rsp is unused and firefox reuses it - protecting a
        // below-rsp margin regressed paint 6/10 -> 1/5 by starving that reuse.
        // protect at/above rsp plus a small grow-race band.
        uint64_t lo = (rsp > (16ull << 10)) ? rsp - (16ull << 10) : 0;
        if (pg >= lo && pg < rsp + window) hit = true;
    }
    g_sched_lock.UnlockIrqRestore(f);
    return hit;
}

void Scheduler::CaptureStackCanary(Process* proc) {
    if (!proc || !proc->is_user() || !proc->has_user_frame) return;
    uint64_t rsp = proc->user_frame.rsp & ~7ULL;
    proc->stk_canary_rsp   = rsp;
    proc->stk_canary_len   = (uint16_t)canary_read_user(proc, rsp, proc->stk_canary,
                                                        (int)sizeof(proc->stk_canary));
    proc->stk_canary_valid = proc->stk_canary_len ? 1 : 0;
}

// sched=2 globals (the functions live beside cross_run_grace_ok).
static bool g_sched_v2 = false;
static bool g_sched_defer_rel = true;   // kurono.schedrel=0 turns the hand-off off (a/b)
static volatile uint64_t g_hazard_hits = 0;
static Process* g_release_pending[SMP_MAX_CPUS][2];
static void hazard_check(Process* proc);

// charge a task for what it really ran. Without this, a task is charged 1 ms, and
// only when a running task is switched away, so a thread that always ends by waiting
// ran for free. Off by default because it changes who runs next. kurono.vrblock=1
// turns it on.
static bool g_vr_block = false;
void Scheduler::SetVrBlock(bool on) { g_vr_block = on; }
// kurono.claimage=1: the claim picker's 64 ms ready_since override. DEFAULT OFF
// (main's pick order unchanged); the eager ready_since stamps it feeds are gated
// by the same flag.
static bool g_claim_age = false;
void Scheduler::SetClaimAge(bool on) { g_claim_age = on; }

static inline uint64_t vr_rdtsc() {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static inline uint32_t vr_weight(const Process* p) {
    static const uint32_t kNiceW[40] = {
        88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916,
         9548,  7620,  6100,  4904,  3906,  3121,  2501,  1991,  1586,  1277,
         1024,   820,   655,   526,   423,   335,   272,   215,   172,   137,
          110,    87,    70,    56,    45,    36,    29,    23,    18,    15 };
    int nn = p ? p->nice : 0;
    if (nn < -20) nn = -20;
    if (nn > 19) nn = 19;
    return kNiceW[nn + 20];
}

// one 1 ms stint at this task's weight, on today's vruntime scale.
static inline uint64_t vr_slice(const Process* p) {
    uint32_t w = vr_weight(p);
    return (1024ull * 1024ull) / (w ? w : 1);
}

static uint64_t g_vr_tsc_per_ms = 0;
static uint64_t g_vr_start[SMP_MAX_CPUS];
static Process* g_vr_owner[SMP_MAX_CPUS];

static void vr_stint_start(Process* p, uint32_t cpu) {
    if (!g_vr_block || !p || cpu >= SMP_MAX_CPUS) return;
    g_vr_owner[cpu] = p;
    g_vr_start[cpu] = vr_rdtsc();
}

static void vr_stint_charge(Process* p, uint32_t cpu) {
    if (!g_vr_block || !p) return;
    if (cpu >= SMP_MAX_CPUS || g_vr_owner[cpu] != p) {
        // no stint recorded here: the old launcher's first entry has none. a
        // Running task costs one slice, as before; a Blocked one was not
        // running on this cpu.
        if (p->state == Process_Running) p->vruntime += vr_slice(p);
        return;
    }
    uint64_t st = g_vr_start[cpu];
    g_vr_owner[cpu] = nullptr;
    if (!st) return;
    uint64_t now = vr_rdtsc();
    if (now <= st) return;
    uint64_t per_ms = g_vr_tsc_per_ms;
    if (!per_ms) {
        uint64_t f = CPUDetect::GetInfo().frequency.tsc_frequency;
        if (f >= 1000000ull) per_ms = f / 1000ull;
        g_vr_tsc_per_ms = per_ms;   // racy by design: every cpu writes the same value
    }
    uint64_t slice = vr_slice(p);
    uint64_t charge;
    if (per_ms) {
        uint64_t d = now - st;
        charge = (d / per_ms) * slice + ((d % per_ms) * slice) / per_ms;
    } else {
        charge = slice;   // no steady tsc: keep the old one-slice charge
    }
    if (!charge) charge = 1;   // every deschedule costs something
    p->vruntime += charge;
}

// measures the time from a wake until the task runs. all stamps come from one clock, because
// the cpus' own counters can be apart. kurono.wakelat turns it on.
static bool g_wakelat = false;
static uint32_t g_wl_wake_note = 0;
static uint32_t g_wl_wake_not_ready = 0;      // state was not Ready at the note
static uint32_t g_wl_wake_still_blocked = 0;  // ... and it was Blocked (late or lost)
static uint32_t g_wl_wake_already_run = 0;    // ... and it was Running (benign)
static constexpr int WL_SLOTS = 1024;   // open addressing; 256 live tasks max
static constexpr int WL_PROBE = 8;
static constexpr int WL_BUCKETS = 64;   // 0..31 exact ms, 32+ doubling

struct WakeLatTask {
    uint32_t pid;
    uint8_t  used;
    uint8_t  pending;      // a wake is stamped and no dispatch has taken it yet
    uint8_t  wait_cpu;     // p->last_run_cpu when the wake was stamped
    uint8_t  waker_cpu;    // the cpu that issued the wake
    uint8_t  seen;         // reclaim pass: task still live in this window
    char     name[32];
    uint64_t wake_ms;
    uint64_t last_ms;      // last dispatch seen
    uint32_t wakes;        // wake stamps in this window
    uint32_t runs;         // dispatches that consumed a wake stamp
    uint32_t hist[WL_BUCKETS];
    uint32_t max_ms;
    uint8_t  max_wait_cpu;
    uint8_t  max_run_cpu;
    uint32_t wake_pick_seq;       // total picks on the expected cpu at the wake
    uint32_t max_picks;           // picks on that cpu during the worst wait
    uint64_t wake_vr;             // the task's vruntime at the wake
    uint64_t max_vr;
    char     cur_wait_name[32];   // what the waited-for cpu ran at the last wake
    char     max_wait_name[32];   // ... at the worst wake-to-run so far
};

static WakeLatTask g_wl_tasks[WL_SLOTS];
static uint32_t   g_wl_used = 0;
static Spinlock   g_wl_lock;   // serializes slot lookup/create (several cpus wake at once)

struct WakeLatCpu {
    uint32_t ticks;        // timer entries on this cpu
    uint32_t preempts;     // timer entries that saw ring-3 user code
    uint32_t picks;        // ScheduleNextUser calls in this window
    uint32_t picks_total;  // ... since boot, never reset
    uint32_t switches;     // ... that changed the running task
    uint32_t runs;         // dispatches that consumed a wake stamp
    uint32_t hist[WL_BUCKETS];
    uint32_t max_ms;
    uint64_t last_rip;     // last timer-frame rip on this cpu
    uint64_t last_cs;
    uint64_t ring0_caller; // caller of the last kls_relax_sleep_ms on this cpu
    // ring-0 hold detector: the longest stretch this cpu stayed in ring 0
    // without reaching a scheduling point. sampled by the timer (10 ms grain, so a
    // hold under one tick is invisible) and closed at every pick/dispatch/park and
    // the first ring-3 tick. target: 5 ms.
    uint64_t ring0_since_ms;
    uint32_t hold_win_max;
    uint32_t hold_boot_max;
    uint64_t hold_rip;
    uint32_t hold_pid;
};
static WakeLatCpu g_wl_cpu[SMP_MAX_CPUS];

// close the current ring-0 hold of this cpu, if any, and fold it into the maxes.
static void wl_hold_close(uint32_t cpu, uint64_t now) {
    if (cpu >= SMP_MAX_CPUS) return;
    WakeLatCpu* c = &g_wl_cpu[cpu];
    if (!c->ring0_since_ms) return;
    uint64_t d = now > c->ring0_since_ms ? now - c->ring0_since_ms : 0;
    c->ring0_since_ms = 0;
    if (d > 0xFFFFFFFFull) d = 0xFFFFFFFFull;
    if ((uint32_t)d > c->hold_win_max) c->hold_win_max = (uint32_t)d;
    if ((uint32_t)d > c->hold_boot_max) {
        c->hold_boot_max = (uint32_t)d;
        c->hold_rip = c->last_rip;
        Process* cur = cpu_current(SMP::ByIndex(cpu));
        c->hold_pid = cur ? cur->pid : 0;
    }
}

static void wl_note_pick(uint32_t cpu, bool switched) {
    if (!g_wakelat || cpu >= SMP_MAX_CPUS) return;
    wl_hold_close(cpu, Scheduler::NowMs());
    g_wl_cpu[cpu].picks++;
    g_wl_cpu[cpu].picks_total++;
    if (switched) g_wl_cpu[cpu].switches++;
}

static void wl_note_tick(uint32_t cpu, bool ring3) {
    if (!g_wakelat || cpu >= SMP_MAX_CPUS) return;
    WakeLatCpu* c = &g_wl_cpu[cpu];
    if (cpu == 0) {   // cpu0 is the kernel-services cpu; ring0 holds are its job
        if (ring3) c->preempts++; else c->ticks++;
        return;
    }
    uint64_t now = Scheduler::NowMs();
    if (ring3) {
        c->preempts++;
        wl_hold_close(cpu, now);
        return;
    }
    c->ticks++;
    // the ap timer only calls this from ApTimerPreempt with the frame; cpu0's
    // irq0 path does not sample cs, so ring0_since stays 0 there.
    if (c->last_cs & 3) { wl_hold_close(cpu, now); return; }
    if (!c->ring0_since_ms) c->ring0_since_ms = now;
}

// attribution counters for this window
static uint32_t g_wl_phys_calls = 0;          // isr phys futex wake calls
static uint32_t g_wl_phys_empty = 0;          // ... that found no waiter
// a Ready task older than 200 ms that the picker saw but did not choose: the
// direct "who was ahead of it" record.
static uint32_t g_wl_pick_skip = 0;
static uint32_t g_wl_claim_starved = 0;   // claim picker took the ready_since override
static uint32_t g_wl_conn_parks = 0;      // blocking connects parked instead of ring0 spinning
static uint32_t g_wl_wait_parks[5];       // 1 lock, 2 pty, 3 job, 4 sigsuspend
// why the claim picker did not see an old pending Ready task
static uint32_t g_wl_claim_calls = 0;
static uint32_t g_wl_cl_elig = 0, g_wl_cl_resum = 0, g_wl_cl_frame = 0;
static uint32_t g_wl_cl_aff = 0, g_wl_cl_grace = 0, g_wl_cl_class = 0;
static uint64_t g_wl_skip_winvr = 0, g_wl_skip_vicvr = 0;
static uint32_t g_wl_skip_vicage = 0;
static char g_wl_skip_win[32], g_wl_skip_vic[32];
// why an old pending Ready task was not scanned as eligible on this cpu
static uint32_t g_wl_old_aff = 0, g_wl_old_sched2 = 0, g_wl_old_grace = 0;
static uint32_t g_wl_old_elig = 0, g_wl_old_chosen = 0;
static uint32_t g_wl_runs = 0;
static uint32_t g_wl_late16 = 0;
static uint64_t g_wl_next_report = 0;

static int wl_bucket(uint32_t ms) {
    if (ms < 32u) return (int)ms;
    int b = 32;
    uint32_t v = 32;
    while (v < ms && b < WL_BUCKETS - 1) { v <<= 1; b++; }
    return b;
}

static uint32_t wl_bucket_ms(int b) {
    return (b < 32) ? (uint32_t)b : (32u << (b - 32));
}

static uint32_t wl_pct(const uint32_t* hist, uint32_t total, uint32_t pct) {
    uint32_t want = (uint32_t)(((uint64_t)total * pct) / 100ull);
    if (!want) want = 1;
    uint32_t acc = 0;
    for (int i = 0; i < WL_BUCKETS; i++) {
        acc += hist[i];
        if (acc >= want) return wl_bucket_ms(i);
    }
    return 0;
}

static WakeLatTask* wl_task_nolock(Process* p, bool create) {
    if (!p) return nullptr;
    uint32_t pid = p->pid;
    uint32_t base = pid % (uint32_t)WL_SLOTS;
    for (int i = 0; i < WL_PROBE; i++) {
        WakeLatTask* e = &g_wl_tasks[(base + (uint32_t)i) % (uint32_t)WL_SLOTS];
        if (e->used && e->pid == pid) return e;
    }
    if (!create) return nullptr;
    for (int i = 0; i < WL_PROBE; i++) {
        WakeLatTask* e = &g_wl_tasks[(base + (uint32_t)i) % (uint32_t)WL_SLOTS];
        if (!e->used) {
            memset(e, 0, sizeof(*e));
            e->used = 1;
            e->pid = pid;
            int k = 0;
            for (; k < 31 && p->name[k]; k++) e->name[k] = p->name[k];
            e->name[k] = 0;
            __atomic_add_fetch(&g_wl_used, 1u, __ATOMIC_RELAXED);
            return e;
        }
    }
    return nullptr;   // table full: this task is not accounted
}
static WakeLatTask* wl_task(Process* p, bool create) {
    SpinLockGuard g(g_wl_lock);
    return wl_task_nolock(p, create);
}

// a task became Ready (user wake, kernel-proc sleep expiry). record when and
// what the cpu we expect to run it was doing at that moment.
static void wl_stamp_wake(Process* p) {
    if (!g_wakelat || !p) return;
    SpinLockGuard g(g_wl_lock);
    WakeLatTask* e = wl_task_nolock(p, true);
    if (!e) return;
    uint64_t now = Scheduler::NowMs();
    __atomic_add_fetch(&g_wl_wake_note, 1u, __ATOMIC_RELAXED);
    e->wakes++;
    // keep the EARLIEST unserved wake: a second wake before the dispatch must not
    // hide how long the task has been ready.
    if (e->pending) return;
    e->pending = 1;
    e->wake_ms = now;
    e->wait_cpu = p->last_run_cpu;
    e->waker_cpu = (uint8_t)SMP::CpuIndex();
    e->wake_vr = p->vruntime;
    e->wake_pick_seq = (e->wait_cpu < SMP_MAX_CPUS) ? g_wl_cpu[e->wait_cpu].picks_total : 0;
    PerCpu* wc = SMP::ByIndex(e->wait_cpu);
    Process* cur = wc ? cpu_current(wc) : nullptr;
    int k = 0;
    if (cur && cur != p) {
        for (; k < 24 && cur->name[k]; k++) e->cur_wait_name[k] = cur->name[k];
        e->cur_wait_name[k++] = '/';
        uint32_t cp = cur->pid, d[10], nd = 0;
        do { d[nd++] = cp % 10; cp /= 10; } while (cp && nd < 10);
        while (nd && k < 31) e->cur_wait_name[k++] = (char)('0' + d[--nd]);
    }
    e->cur_wait_name[k] = 0;
}

// a task was dispatched (LoadUserFrame on an ap/bsp pick, perform_switch for a
// kernel proc). consume its wake stamp and charge the latency.
static void wl_note_run(Process* p, uint32_t cpu) {
    if (!g_wakelat || !p) return;
    wl_hold_close(cpu, Scheduler::NowMs());
    SpinLockGuard g(g_wl_lock);
    WakeLatTask* e = wl_task_nolock(p, true);
    if (!e) return;
    uint64_t now = Scheduler::NowMs();
    e->last_ms = now;
    if (!e->pending) return;
    e->pending = 0;
    if (now < e->wake_ms) return;   // clock went backwards: not a latency
    uint32_t lat = (uint32_t)(now - e->wake_ms);
    int b = wl_bucket(lat);
    e->hist[b]++;
    e->runs++;
    WakeLatCpu* c = (cpu < SMP_MAX_CPUS) ? &g_wl_cpu[cpu] : nullptr;
    if (c) {
        c->runs++;
        c->hist[b]++;
        if (lat > c->max_ms) c->max_ms = lat;
    }
    __atomic_add_fetch(&g_wl_runs, 1u, __ATOMIC_RELAXED);
    if (lat > 16) __atomic_add_fetch(&g_wl_late16, 1u, __ATOMIC_RELAXED);
    if (lat > e->max_ms) {
        e->max_ms = lat;
        e->max_wait_cpu = e->wait_cpu;
        e->max_run_cpu = (uint8_t)cpu;
        e->max_vr = e->wake_vr;
        uint32_t now_picks = (cpu < SMP_MAX_CPUS) ? g_wl_cpu[cpu].picks_total : 0;
        e->max_picks = (e->max_run_cpu == e->max_wait_cpu && now_picks >= e->wake_pick_seq)
                       ? now_picks - e->wake_pick_seq : 0;
        memcpy(e->max_wait_name, e->cur_wait_name, sizeof(e->max_wait_name));
    }
}

void Scheduler::SetWakeLat(bool on) {
    g_wakelat = on;
    if (!on) return;
    for (int i = 0; i < WL_SLOTS; i++) memset(&g_wl_tasks[i], 0, sizeof(g_wl_tasks[i]));
    for (int i = 0; i < SMP_MAX_CPUS; i++) memset(&g_wl_cpu[i], 0, sizeof(g_wl_cpu[i]));
    g_wl_used = 0;
    g_wl_wake_note = g_wl_wake_not_ready = g_wl_wake_still_blocked = g_wl_wake_already_run = 0;
    g_wl_phys_calls = g_wl_phys_empty = 0;
    g_wl_runs = g_wl_late16 = 0;
    g_wl_pick_skip = 0;
    g_wl_next_report = Scheduler::NowMs() + 10000;
    SerialLogger::Log("[wakelat] on: wake-to-run side tables, clock Scheduler::NowMs (cpu0 pit)\r\n");
}

void Scheduler::WakeLatNoteConnPark() {
    if (!g_wakelat) return;
    __atomic_add_fetch(&g_wl_conn_parks, 1u, __ATOMIC_RELAXED);
}

void Scheduler::WakeLatNoteWaitPark(uint32_t kind) {
    if (!g_wakelat || kind == 0 || kind >= 5) return;
    __atomic_add_fetch(&g_wl_wait_parks[kind], 1u, __ATOMIC_RELAXED);
}

void Scheduler::WakeLatNoteRing0(uint64_t caller) {
    if (!g_wakelat) return;
    uint32_t c = SMP::CpuIndex();
    if (c < SMP_MAX_CPUS) g_wl_cpu[c].ring0_caller = caller;
}

void Scheduler::WakeLatNotePhysIrq(bool woke) {
    if (!g_wakelat) return;
    __atomic_add_fetch(&g_wl_phys_calls, 1u, __ATOMIC_RELAXED);
    if (!woke) __atomic_add_fetch(&g_wl_phys_empty, 1u, __ATOMIC_RELAXED);
}

static void wl_put(char* out, int max, int& pos, const char* t) {
    while (*t && pos < max - 1) out[pos++] = *t++;
}
static void wl_put_num(char* out, int max, int& pos, uint64_t v) {
    char b[24]; int k = 0;
    do { b[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 23);
    while (k && pos < max - 1) out[pos++] = b[--k];
}

// one [wakelat] block every 10 s from the heartbeat, then reset the window. the
// reads race live updates by design (stats only).
void Scheduler::WakeLatReport() {
    if (!g_wakelat) return;
    uint64_t now = Scheduler::NowMs();
    if (now < g_wl_next_report) return;
    g_wl_next_report = now + 10000;

    // Ready-but-unpicked snapshot: live tasks in the ready queue whose wake
    // stamp is older than 20 ms. this is the direct Ready-vs-Blocked answer; the
    // oldest one carries the state the picker is filtering on.
    uint32_t ready20 = 0, ready_max = 0;
    uint32_t old_pid = 0, old_age = 0, old_oncpu = 0, old_last = 0, old_aff = 0, old_cls = 0;
    uint64_t old_vr = 0, old_minvr = ~0ull;
    char old_name[32]; old_name[0] = 0;
    {
        uint64_t f; g_sched_lock.LockIrqSave(&f);
        for (Process* p = ready_queue; p; p = p->next) {
            WakeLatTask* se = wl_task(p, false);
            if (se) se->seen = 1;   // live this window (kernel procs too); reclaim keeps it
            if (!p->is_user()) continue;
            if (p->state != Process_Ready) continue;
            if (p->sched_class == 0 && p->vruntime < old_minvr) old_minvr = p->vruntime;
            WakeLatTask* e = se;
            if (!e || !e->pending || now < e->wake_ms) continue;
            uint32_t age = (uint32_t)(now - e->wake_ms);
            if (age > 20) {
                ready20++;
                if (age > ready_max) ready_max = age;
                if (age > old_age) {
                    old_age = age;
                    old_pid = p->pid;
                    old_oncpu = p->on_cpu;
                    old_last = p->last_run_cpu;
                    old_aff = p->cpu_affinity;
                    old_cls = p->sched_class;
                    old_vr = p->vruntime;
                    int k = 0;
                    for (; k < 31 && p->name[k]; k++) old_name[k] = p->name[k];
                    old_name[k] = 0;
                }
            }
        }
        // reclaim: slots of pids that have left the live task list are free again, so a long
        // run reuses them instead of running out of the table.
        {
            SpinLockGuard g(g_wl_lock);
            for (int i = 0; i < WL_SLOTS; i++) {
                WakeLatTask* e = &g_wl_tasks[i];
                if (!e->used) continue;
                if (e->seen) { e->seen = 0; continue; }
                e->used = 0;
                e->pid = 0;
                e->pending = 0;
            }
        }
        g_sched_lock.UnlockIrqRestore(f);
    }

    char line[512];
    int pos = 0;
    wl_put(line, (int)sizeof(line), pos, "[wakelat] wakes=");
    wl_put_num(line, (int)sizeof(line), pos, g_wl_wake_note);
    wl_put(line, (int)sizeof(line), pos, " runs=");
    wl_put_num(line, (int)sizeof(line), pos, g_wl_runs);
    wl_put(line, (int)sizeof(line), pos, " late16=");
    wl_put_num(line, (int)sizeof(line), pos, g_wl_late16);
    wl_put(line, (int)sizeof(line), pos, " not_ready=");
    wl_put_num(line, (int)sizeof(line), pos, g_wl_wake_not_ready);
    wl_put(line, (int)sizeof(line), pos, " still_blocked=");
    wl_put_num(line, (int)sizeof(line), pos, g_wl_wake_still_blocked);
    wl_put(line, (int)sizeof(line), pos, " already_run=");
    wl_put_num(line, (int)sizeof(line), pos, g_wl_wake_already_run);
    wl_put(line, (int)sizeof(line), pos, " phys_irq=");
    wl_put_num(line, (int)sizeof(line), pos, g_wl_phys_calls);
    wl_put(line, (int)sizeof(line), pos, "/");
    wl_put_num(line, (int)sizeof(line), pos, g_wl_phys_empty);
    wl_put(line, (int)sizeof(line), pos, " ready20=");
    wl_put_num(line, (int)sizeof(line), pos, ready20);
    wl_put(line, (int)sizeof(line), pos, " ready_max=");
    wl_put_num(line, (int)sizeof(line), pos, ready_max);
    if (old_age) {
        wl_put(line, (int)sizeof(line), pos, " oldest=");
        wl_put_num(line, (int)sizeof(line), pos, old_pid);
        wl_put(line, (int)sizeof(line), pos, ":");
        wl_put(line, (int)sizeof(line), pos, old_name);
        wl_put(line, (int)sizeof(line), pos, " age=");
        wl_put_num(line, (int)sizeof(line), pos, old_age);
        wl_put(line, (int)sizeof(line), pos, " oncpu=");
        wl_put_num(line, (int)sizeof(line), pos, old_oncpu);
        wl_put(line, (int)sizeof(line), pos, " last=");
        wl_put_num(line, (int)sizeof(line), pos, old_last);
        wl_put(line, (int)sizeof(line), pos, " aff=");
        wl_put_num(line, (int)sizeof(line), pos, old_aff);
        wl_put(line, (int)sizeof(line), pos, " cls=");
        wl_put_num(line, (int)sizeof(line), pos, old_cls);
        wl_put(line, (int)sizeof(line), pos, " vr=");
        wl_put_num(line, (int)sizeof(line), pos, old_vr);
        wl_put(line, (int)sizeof(line), pos, " minvr=");
        wl_put_num(line, (int)sizeof(line), pos, old_minvr == ~0ull ? 0 : old_minvr);
    }
    line[pos] = 0;
    SerialLogger::Log(line);
    SerialLogger::Log("\r\n");
    // the picker's own view: an old Ready task it saw but did not choose.
    {
        pos = 0;
        wl_put(line, (int)sizeof(line), pos, "[wakelat] pick_skip=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_pick_skip);
        wl_put(line, (int)sizeof(line), pos, " win=");
        wl_put(line, (int)sizeof(line), pos, g_wl_skip_win);
        wl_put(line, (int)sizeof(line), pos, " vr=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_skip_winvr);
        wl_put(line, (int)sizeof(line), pos, " victim=");
        wl_put(line, (int)sizeof(line), pos, g_wl_skip_vic);
        wl_put(line, (int)sizeof(line), pos, " vr=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_skip_vicvr);
        wl_put(line, (int)sizeof(line), pos, " age=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_skip_vicage);
        wl_put(line, (int)sizeof(line), pos, " old_elig=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_old_elig);
        wl_put(line, (int)sizeof(line), pos, " chosen=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_old_chosen);
        wl_put(line, (int)sizeof(line), pos, " aff=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_old_aff);
        wl_put(line, (int)sizeof(line), pos, " sched2=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_old_sched2);
        wl_put(line, (int)sizeof(line), pos, " grace=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_old_grace);
        wl_put(line, (int)sizeof(line), pos, " claim_age=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_claim_starved);
        wl_put(line, (int)sizeof(line), pos, " conn_parks=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_conn_parks);
        wl_put(line, (int)sizeof(line), pos, " wait_parks=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_wait_parks[1]);
        wl_put(line, (int)sizeof(line), pos, "/");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_wait_parks[2]);
        wl_put(line, (int)sizeof(line), pos, "/");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_wait_parks[3]);
        wl_put(line, (int)sizeof(line), pos, "/");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_wait_parks[4]);
        wl_put(line, (int)sizeof(line), pos, " claim_calls=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_claim_calls);
        wl_put(line, (int)sizeof(line), pos, " cl_elig=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_cl_elig);
        wl_put(line, (int)sizeof(line), pos, " cl_resum=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_cl_resum);
        wl_put(line, (int)sizeof(line), pos, " cl_frame=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_cl_frame);
        wl_put(line, (int)sizeof(line), pos, " cl_aff=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_cl_aff);
        wl_put(line, (int)sizeof(line), pos, " cl_grace=");
        wl_put_num(line, (int)sizeof(line), pos, g_wl_cl_grace);
        line[pos] = 0;
        SerialLogger::Log(line);
        SerialLogger::Log("\r\n");
    }

    uint32_t ncpu = SMP::CpuCount();
    if (ncpu > SMP_MAX_CPUS) ncpu = SMP_MAX_CPUS;
    for (uint32_t c = 0; c < ncpu; c++) {
        WakeLatCpu* cc = &g_wl_cpu[c];
        if (!cc->ticks && !cc->runs && !cc->picks) continue;
        pos = 0;
        wl_put(line, (int)sizeof(line), pos, "[wakelat] cpu");
        wl_put_num(line, (int)sizeof(line), pos, c);
        wl_put(line, (int)sizeof(line), pos, " ticks=");
        wl_put_num(line, (int)sizeof(line), pos, cc->ticks);
        wl_put(line, (int)sizeof(line), pos, " preempts=");
        wl_put_num(line, (int)sizeof(line), pos, cc->preempts);
        wl_put(line, (int)sizeof(line), pos, " picks=");
        wl_put_num(line, (int)sizeof(line), pos, cc->picks);
        wl_put(line, (int)sizeof(line), pos, " sw=");
        wl_put_num(line, (int)sizeof(line), pos, cc->switches);
        wl_put(line, (int)sizeof(line), pos, " run=");
        wl_put_num(line, (int)sizeof(line), pos, cc->runs);
        wl_put(line, (int)sizeof(line), pos, " p50=");
        wl_put_num(line, (int)sizeof(line), pos, wl_pct(cc->hist, cc->runs, 50));
        wl_put(line, (int)sizeof(line), pos, " p99=");
        wl_put_num(line, (int)sizeof(line), pos, wl_pct(cc->hist, cc->runs, 99));
        wl_put(line, (int)sizeof(line), pos, " max=");
        wl_put_num(line, (int)sizeof(line), pos, cc->max_ms);
        wl_put(line, (int)sizeof(line), pos, " rip=");
        wl_put_num(line, (int)sizeof(line), pos, cc->last_rip);
        wl_put(line, (int)sizeof(line), pos, " cs=");
        wl_put_num(line, (int)sizeof(line), pos, cc->last_cs);
        wl_put(line, (int)sizeof(line), pos, " r0ret=");
        wl_put_num(line, (int)sizeof(line), pos, cc->ring0_caller);
        wl_put(line, (int)sizeof(line), pos, " ring0_win=");
        wl_put_num(line, (int)sizeof(line), pos, cc->hold_win_max);
        wl_put(line, (int)sizeof(line), pos, " ring0_boot=");
        wl_put_num(line, (int)sizeof(line), pos, cc->hold_boot_max);
        wl_put(line, (int)sizeof(line), pos, " hold_rip=");
        wl_put_num(line, (int)sizeof(line), pos, cc->hold_rip);
        wl_put(line, (int)sizeof(line), pos, " hold_pid=");
        wl_put_num(line, (int)sizeof(line), pos, cc->hold_pid);
        line[pos] = 0;
        SerialLogger::Log(line);
        SerialLogger::Log("\r\n");
    }

    // top 5 tasks by max wake-to-run latency in this window.
    for (int rank = 0; rank < 5; rank++) {
        WakeLatTask* best = nullptr;
        for (int i = 0; i < WL_SLOTS; i++) {
            WakeLatTask* e = &g_wl_tasks[i];
            if (!e->used || !e->runs || e->max_ms == 0 || e->max_ms == ~0u) continue;
            if (best && e->max_ms <= best->max_ms) continue;
            best = e;
        }
        if (!best) break;
        pos = 0;
        wl_put(line, (int)sizeof(line), pos, "[wakelat] top pid=");
        wl_put_num(line, (int)sizeof(line), pos, best->pid);
        wl_put(line, (int)sizeof(line), pos, " ");
        wl_put(line, (int)sizeof(line), pos, best->name);
        wl_put(line, (int)sizeof(line), pos, " max=");
        wl_put_num(line, (int)sizeof(line), pos, best->max_ms);
        wl_put(line, (int)sizeof(line), pos, " wait_cpu=");
        wl_put_num(line, (int)sizeof(line), pos, best->max_wait_cpu);
        wl_put(line, (int)sizeof(line), pos, "(");
        wl_put(line, (int)sizeof(line), pos, best->max_wait_name);
        wl_put(line, (int)sizeof(line), pos, ") run_cpu=");
        wl_put_num(line, (int)sizeof(line), pos, best->max_run_cpu);
        wl_put(line, (int)sizeof(line), pos, " vr=");
        wl_put_num(line, (int)sizeof(line), pos, best->max_vr);
        wl_put(line, (int)sizeof(line), pos, " picks_in_between=");
        wl_put_num(line, (int)sizeof(line), pos, best->max_picks);
        line[pos] = 0;
        SerialLogger::Log(line);
        SerialLogger::Log("\r\n");
        best->max_ms = ~0u;   // mark listed for this report
    }
    for (int i = 0; i < WL_SLOTS; i++) {
        WakeLatTask* e = &g_wl_tasks[i];
        e->max_ms = 0;
        e->wakes = 0;
        e->runs = 0;
        memset(e->hist, 0, sizeof(e->hist));
    }
    for (uint32_t c = 0; c < SMP_MAX_CPUS; c++) {
        WakeLatCpu* cc = &g_wl_cpu[c];
        cc->ticks = cc->preempts = cc->picks = cc->switches = cc->runs = 0;
        cc->max_ms = 0;
        cc->hold_win_max = 0;
        memset(cc->hist, 0, sizeof(cc->hist));
    }
    g_wl_wake_note = g_wl_wake_not_ready = g_wl_wake_still_blocked = g_wl_wake_already_run = 0;
    g_wl_phys_calls = g_wl_phys_empty = 0;
    g_wl_runs = g_wl_late16 = 0;
    g_wl_pick_skip = 0;
    g_wl_old_aff = g_wl_old_sched2 = g_wl_old_grace = 0;
    g_wl_old_elig = g_wl_old_chosen = 0;
    g_wl_claim_starved = 0;
    g_wl_conn_parks = 0;
    for (int i = 0; i < 5; i++) g_wl_wait_parks[i] = 0;
    g_wl_claim_calls = 0;
    g_wl_cl_elig = g_wl_cl_resum = g_wl_cl_frame = g_wl_cl_aff = g_wl_cl_grace = 0;
}



// the desktop, sound with network, and the vm host each get a cpu of their own when there are
// enough. those cpus run no user programs. decided once, after all cpus are up.
static bool g_svc_enabled = true;                 // kurono.svccpu=0 keeps the old layout
static volatile uint8_t g_svc_cpu[SMP_MAX_CPUS];  // 1 = this ap hosts kernel procs only
static uint32_t g_svc_ui = 0, g_svc_io = 0, g_svc_vm = 0;   // 0 = the proc stays on cpu 0
static uint32_t g_svc_vcpu[8] = {};          // service cpu of vcpu k (1..7), 0 = none
static int g_vcpu_cpus_req = 0;
static int g_svc_ui_req = -1, g_svc_io_req = -1, g_svc_vm_req = -1;   // kurono.svc.ui/io/vm=N
static inline bool svc_cpu(uint32_t cpu) { return cpu < SMP_MAX_CPUS && g_svc_cpu[cpu]; }

// real-time tasks: sound. on the call test 15 to 25 threads of firefox stood ready for two
// cpus every 5 s, and the thread that mixes the voices waited behind them for 60 to 110 ms,
// longer than the 50 ms a call keeps queued.
static bool g_rt_on = true;
void Scheduler::SetRealtime(bool on) { g_rt_on = on; }
static volatile uint8_t g_rt_want[SMP_MAX_CPUS];     // this cpu shall give way to one at its next chance
static constexpr uint32_t RT_SHARE_MS = 80, RT_WIN_MS = 100;   // a runaway one stops the others for 80 ms at most
struct RtUse { uint32_t used_ms; uint64_t win_ms; };
static RtUse g_rt_use[32];                            // by pid; two that share a place share the limit
static uint64_t g_rt_tick_ms[SMP_MAX_CPUS];
static inline bool rt_class(const Process* p) { return p->sched_class == 1 || p->sched_class == 2; }
static bool rt_ok(const Process* p) {
    if (!rt_class(p)) return false;
    const RtUse& u = g_rt_use[p->pid % 32u];
    return !g_rt_on || u.used_ms < RT_SHARE_MS || Scheduler::NowMs() - u.win_ms >= RT_WIN_MS;
}
// seen running on this cpu: at a tick in ring 3 or at the end of a slice in the kernel
static void rt_charge(const Process* p, uint32_t cpu) {
    if (!rt_class(p) || cpu >= SMP_MAX_CPUS) return;
    const uint64_t now = Scheduler::NowMs();
    uint64_t d = now - g_rt_tick_ms[cpu];
    g_rt_tick_ms[cpu] = now;
    if (d > 10) d = 10;                               // more than a tick: it was not running all that time
    RtUse& u = g_rt_use[p->pid % 32u];
    if (now - u.win_ms >= RT_WIN_MS) { u.win_ms = now; u.used_ms = 0; }
    u.used_ms += (uint32_t)d;
}
// no idle cpu may run it: ask one that runs an ordinary task
static void rt_kick(Process* t) {
    const uint32_t me = SMP::CpuIndex(), n = SMP::CpuCount();
    for (uint32_t k = 0; k < n; k++) {
        const uint32_t c = (t->last_run_cpu + k) % n;     // where its data still is comes first
        if (c >= SMP_MAX_CPUS || !Scheduler::CpuMayRun(t, c)) continue;
        Process* cur = cpu_current(SMP::ByIndex(c));
        if (!cur || !cur->is_user() || rt_class(cur) || g_rt_want[c]) continue;
        g_rt_want[c] = 1;
        if (c != me) SMP::KickCpu(c);
        return;
    }
}
void Scheduler::NameTask(Process* p) {
    // firefox asks for this class through the rtkit service, which nobody runs here; these
    // are the threads it asks for, and the one every program with libpulse sends sound from
    static const char* const sound[] = { "NativeA", "GraphRunner", "AudioIP", "threaded-ml", "MediaTrackGrph" };
    if (!g_rt_on || !p || p->sched_class != 0) return;
    for (const char* s : sound) {
        int i = 0;
        while (s[i] && p->name[i] == s[i]) i++;
        if (!s[i]) { p->sched_class = 1; return; }
    }
}

// per-cpu start of the running user thread's slice; set on every load.
static uint64_t g_slice_start_ms[SMP_MAX_CPUS];
static constexpr uint64_t USER_SLICE_MS = 10;

bool Scheduler::SliceExpired() {
    uint32_t cpu = SMP::CpuIndex() % SMP_MAX_CPUS;
    uint64_t now = NowMs();
    if (now - g_slice_start_ms[cpu] < USER_SLICE_MS && !g_rt_want[cpu]) return false;
    if (Process* cur = GetCurrentProcess()) rt_charge(cur, cpu);
    g_slice_start_ms[cpu] = now;
    return true;
}

bool Scheduler::LoadUserFrame(Process* proc, InterruptFrame* frame) {
    if (!proc || !frame || !proc->is_user() || !proc->has_user_frame) return false;

    // move a live task to Running atomically before current and on_cpu are published. A
    // task killed in the pick to load window stays Terminated and returns false here with
    // nothing changed, so a killed task cannot iret into ring 3. kurono.termcheck=0
    // publishes them first.
    const bool termcheck = TermCheck();
    if (termcheck) {
        int st = __atomic_load_n((int*)&proc->state, __ATOMIC_ACQUIRE);
        for (;;) {
            if (st == (int)Process_Terminated) return false;
            if (st == (int)Process_Running) break;
            if (__atomic_compare_exchange_n((int*)&proc->state, &st, (int)Process_Running, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { RunMark(proc); break; }
        }
    }

    // debug: compare the return address with the one from the save, and its physical page too.
    // that tells a swapped page from a write into the stack.
    proc->last_load_seq = proc->save_seq;
    if (proc->yprot_armed) yprot_disarm(proc, false);   // try-only: switch path, may be under g_sched
    if (proc->last_save_site == 7 && proc->yret_seq != 0 &&
        proc->yret_seq == proc->save_seq && proc->yret_va) {
        uint64_t nv = 0;
        int got = canary_read_user(proc, proc->yret_va, (uint8_t*)&nv, 8);
        uint64_t nphys = KernelVMM::QueryMappingInAddressSpace(
            proc->address_space, proc->yret_va & ~0xFFFULL);
        if (got == 8 && (nv != proc->yret_val || nphys != proc->yret_phys)) {
            static uint32_t s_yret_dumps = 0;
            if (s_yret_dumps < 12) {
                s_yret_dumps++;
                SerialLogger::Log("[YRET] pid=");
                SerialLogger::LogDec((int)proc->pid);
                SerialLogger::Log(" seq=");
                SerialLogger::LogDec((int)proc->save_seq);
                SerialLogger::Log(" val ");
                SerialLogger::LogHex64(proc->yret_val);
                SerialLogger::Log(" -> ");
                SerialLogger::LogHex64(nv);
                SerialLogger::Log(" phys ");
                SerialLogger::LogHex64(proc->yret_phys);
                SerialLogger::Log(" -> ");
                SerialLogger::LogHex64(nphys);
                SerialLogger::Log("\r\n");
                // frame-alias probe: is the same physical frame also mapped at another live thread's
                // stack va (a pmm or quarantine double-hand, not a va double-hand)? reverse-scan every
                // live sibling's stack window for a va resolving to nphys to name the alias partner.
                uint64_t f2; g_sched_lock.LockIrqSave(&f2);
                for (Process* q = ready_queue; q; q = q->next) {
                    if (q == proc || q->reaped || !q->is_user() || !q->has_user_frame) continue;
                    // cross-AS too: a frame freed from one process while still
                    // mapped, recycled into a forked child's stack, aliases
                    // across address spaces.
                    uint64_t qr = q->user_frame.rsp & ~0xFFFULL;
                    for (int64_t off = -(64ll << 10); off <= (8ll << 10); off += 0x1000) {
                        uint64_t qva = qr + (uint64_t)off;
                        uint64_t qp = KernelVMM::QueryMappingInAddressSpace(
                            q->address_space, qva);
                        if (qp && (qp & ~0xFFFULL) == (nphys & ~0xFFFULL)) {
                            SerialLogger::Log("[ALIAS] pid=");
                            SerialLogger::LogDec((int)q->pid);
                            SerialLogger::Log(" va=");
                            SerialLogger::LogHex64(qva);
                            SerialLogger::Log(" maps same frame\r\n");
                        }
                    }
                }
                g_sched_lock.UnlockIrqRestore(f2);
            }
        }
        proc->yret_seq = 0;   // one-shot per save
    }

    // saved-frame integrity verify: recompute the callee-saved hash from the
    // (possibly stomped) stored user_frame. a mismatch = a stray kernel write
    // corrupted this heap-resident frame between save and resume - the writer's
    // fingerprint is the changed reg. cap 6 dumps/boot.
    if (proc->frame_csum_valid) {
        proc->frame_csum_valid = 0;
        uint64_t now = proc->user_frame.rbx ^ (proc->user_frame.rbp * 0x9E3779B97F4A7C15ull)
                     ^ (proc->user_frame.r12 << 1) ^ (proc->user_frame.r13 >> 1)
                     ^ (proc->user_frame.r14 * 3) ^ (proc->user_frame.r15 + 0xD1B54A32D192ED03ull);
        if (now != proc->frame_csum) {
            static uint32_t s_fs_dumps = 0;
            if (s_fs_dumps < 6) {
                s_fs_dumps++;
                SerialLogger::Log("[FRAMESTOMP] pid=");
                SerialLogger::LogDec((int)proc->pid);
                SerialLogger::Log(" savesite=");
                SerialLogger::LogDec((int)proc->last_save_site);
                SerialLogger::Log(" rbx=");    SerialLogger::LogHex64(proc->user_frame.rbx);
                SerialLogger::Log(" rbp=");    SerialLogger::LogHex64(proc->user_frame.rbp);
                SerialLogger::Log(" r12=");    SerialLogger::LogHex64(proc->user_frame.r12);
                SerialLogger::Log(" r13=");    SerialLogger::LogHex64(proc->user_frame.r13);
                SerialLogger::Log(" r14=");    SerialLogger::LogHex64(proc->user_frame.r14);
                SerialLogger::Log(" r15=");    SerialLogger::LogHex64(proc->user_frame.r15);
                SerialLogger::Log(" rip=");    SerialLogger::LogHex64(proc->user_frame.rip);
                SerialLogger::Log("\r\n");
            }
        }
    }

    // parked-stack canary verify (the residual stray-writer hunt): a parker's
    // stack must be byte-identical across its park. any diff = the corruptor
    // caught in the act - dump the changed qwords (old -> new) as the writer's
    // fingerprint. one check per park (cleared below), cap 4 dumps/boot.
    if (proc->stk_canary_valid) {
        proc->stk_canary_valid = 0;
        static uint32_t s_canary_dumps = 0;
        uint8_t now[sizeof(proc->stk_canary)];
        int n = canary_read_user(proc, proc->stk_canary_rsp, now, (int)proc->stk_canary_len);
        if (n == (int)proc->stk_canary_len && s_canary_dumps < 12) {
            bool diff = false;
            for (int i = 0; i < n; i++) {
                if (now[i] != proc->stk_canary[i]) { diff = true; break; }
            }
            (void)diff;
            // other threads may write into this stack, with a pointer or a small state value. damage looks
            // different: a pointer turned into a small number, or only its upper half changed.
            bool corrupt = false;
            for (int q = 0; q + 8 <= n; q += 8) {
                uint64_t ov = 0, nv = 0;
                for (int b = 0; b < 8; b++) {
                    ov |= (uint64_t)proc->stk_canary[q + b] << (b * 8);
                    nv |= (uint64_t)now[q + b] << (b * 8);
                }
                if (ov == nv) continue;
                // anything from 4 GB up can be a pointer here. smaller values are counters and states.
                bool ov_ptr    = ov >= 0x100000000ull;
                bool nv_small  = nv < 0x1000ull;
                bool halfstomp = (ov & 0xFFFFFFFFull) == (nv & 0xFFFFFFFFull) &&
                                 (ov >> 32) != (nv >> 32);
                // two writes that only look like damage: a pair of 32-bit values with a zero in the lower half
                // (musl's condvar nodes), and bytes that go from 0 to 1 (rust's ready flags).
                if ((ov & 0xFFFFFFFFull) == 0) ov_ptr = false;
                bool flagstore = true;
                for (int b = 0; b < 8; b++) {
                    uint8_t ob = (uint8_t)(ov >> (b * 8)), nb = (uint8_t)(nv >> (b * 8));
                    if (ob != nb && !(ob == 0 && nb == 1)) { flagstore = false; break; }
                }
                if (flagstore) halfstomp = false;
                if (!((ov_ptr && nv_small) || halfstomp)) continue; // filter legit writes
                if (!corrupt) {
                    corrupt = true; s_canary_dumps++;
                    SerialLogger::Log("[STKCORRUPT] pid=");
                    SerialLogger::LogDec((int)proc->pid);
                    SerialLogger::Log(" rsp=");
                    SerialLogger::LogHex64(proc->stk_canary_rsp);
                    SerialLogger::Log(" site=");
                    SerialLogger::LogDec((int)proc->last_save_site);
                    SerialLogger::Log(" saveseq=");
                    SerialLogger::LogHex((uint32_t)proc->save_seq);
                    SerialLogger::Log(" urip=");
                    SerialLogger::LogHex64(proc->user_frame.rip);
                    SerialLogger::Log("\r\n");
                }
                SerialLogger::Log("[STKCORRUPT] +");
                SerialLogger::LogHex((uint32_t)q);
                SerialLogger::Log(" ");
                SerialLogger::LogHex64(ov);
                SerialLogger::Log(" -> ");
                SerialLogger::LogHex64(nv);
                SerialLogger::Log("\r\n");
            }
        }
    }

    SetCurrentForThisCpu(proc);   // per-cpu: bsp global / ap PerCpu.current
    g_slice_start_ms[SMP::CpuIndex() % SMP_MAX_CPUS] = NowMs();
    proc->last_run_cpu = (uint8_t)SMP::CpuIndex();   // cross-cpu resume grace
    // frame is now live on THIS cpu - mark on_cpu so no other cpu resumes it
    // until we save + release it. plain store: this cpu is the sole writer, and
    // the picker's ACQUIRE-load pairs with our later RELEASE-store to 0.
    if (g_sched_v2) hazard_check(proc);   // sched=2 hand-off diagnostic
    proc->on_cpu = 1;
    // old order (kurono.termcheck=0): the state CAS runs after current/on_cpu are
    // published, so a Terminated task still returns true here.
    if (!termcheck) {
        int st = __atomic_load_n((int*)&proc->state, __ATOMIC_ACQUIRE);
        while (st != (int)Process_Terminated &&
               !__atomic_compare_exchange_n((int*)&proc->state, &st, (int)Process_Running, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
        RunMark(proc);
    }
    if (termcheck &&
        (__atomic_thread_fence(__ATOMIC_SEQ_CST),
         __atomic_load_n((int*)&proc->state, __ATOMIC_ACQUIRE) == (int)Process_Terminated)) {
        // killed between the state transition and the publish: undo and let the
        // caller choose another task (frame is untouched).
        if (g_sched_v2) ReleaseOnCpu(proc);
        else __atomic_store_n(&proc->on_cpu, (uint8_t)0, __ATOMIC_RELEASE);
        SetCurrentForThisCpu(nullptr);
        return false;
    }
    // the net under SetLiveState: a task that a group kill has queued for freeing (reaped set), or
    // one whose tables are gone, never gets a cpu again. say so, whoever revived it is a bug.
    if (g_dead_guard && (__atomic_load_n(&proc->reaped, __ATOMIC_ACQUIRE) != 0 ||
                        (proc->address_space && !KernelVMM::RootAlive(proc->address_space)))) {
        static uint32_t s_dead = 0;
        if (__atomic_fetch_add(&s_dead, 1u, __ATOMIC_RELAXED) < 16) {
            SerialLogger::Log("[deadtask] BUG: a finished task was about to run: pid="); SerialLogger::LogDec((int)proc->pid);
            SerialLogger::Log(" "); SerialLogger::Log(proc->name);
            SerialLogger::Log(" reaped="); SerialLogger::LogDec((int)proc->reaped);
            SerialLogger::Log(" state="); SerialLogger::LogDec((int)proc->state);
            SerialLogger::Log(" root="); SerialLogger::LogHex64(proc->address_space);
            SerialLogger::Log(" from="); SerialLogger::LogHex64((uint64_t)(uintptr_t)__builtin_return_address(0));
            SerialLogger::Log("\r\n");
        }
        __atomic_store_n((int*)&proc->state, (int)Process_Terminated, __ATOMIC_RELEASE);
        if (g_sched_v2) ReleaseOnCpu(proc);
        else __atomic_store_n(&proc->on_cpu, (uint8_t)0, __ATOMIC_RELEASE);
        SetCurrentForThisCpu(nullptr);
        return false;
    }
    HAL::SetKernelStack(proc->kernel_stack_top);
    KernelVMM::ActivateAddressSpace(proc->address_space);

    // restore this task's tls (fs base) + vector state.
    constexpr uint32_t MSR_FS_BASE = 0xC0000100;
    uint32_t lo = (uint32_t)proc->fs_base, hi = (uint32_t)(proc->fs_base >> 32);
    __asm__ __volatile__("wrmsr" : : "c"(MSR_FS_BASE), "a"(lo), "d"(hi));
    __asm__ __volatile__("fxrstor %0" : : "m"(proc->fpu_state));

    // the thread's %gs base. it goes into KERNEL_GS_BASE because swapgs on the way out swaps the
    // two. firefox's sandboxed libraries read their thread data through it.
    constexpr uint32_t MSR_KERNEL_GS_BASE_ = 0xC0000102;
    uint32_t glo = (uint32_t)proc->gs_base, ghi = (uint32_t)(proc->gs_base >> 32);
    __asm__ __volatile__("wrmsr" : : "c"(MSR_KERNEL_GS_BASE_), "a"(glo), "d"(ghi));

    if (g_wakelat) wl_note_run(proc, SMP::CpuIndex());   // kurono.wakelat
    *frame = proc->user_frame;
    UbNoteLoad(proc, frame);   // [ubchk]
    return true;
}

// affinity gate: a thread with cpu_affinity 0 may run on any cpu; otherwise bit
// n must be set to run on cpu n.
static inline bool cpu_allowed(const Process* p, uint32_t cpu) {
    if (p->cpu_affinity == 0) return true;
    // cpu_affinity is 8 bits and struct Process must not grow. old mode: a
    // nonzero mask never allows cpu 8+ (unchanged). sched=2: a mask that allows
    // every one of cpus 0..7 is read as "any cpu", which is what a full linux
    // mask stored through SetAffinity means.
    if (cpu >= 8) return g_sched_v2 && p->cpu_affinity == 0xFF;
    return (p->cpu_affinity & (1u << cpu)) != 0;
}

// a cpu that switched away from a task still stands on its stack until its iretq. another cpu
// waits about 2 ms before it takes the task over.
// by default a user thread stays on the cpu it last ran on. moving it could lose a store and
// wedge firefox's start in about half of the boots. kurono.pincpu=0 lets threads move.
static bool g_pin_cpu = true;
void Scheduler::SetPinCpu(bool on) { g_pin_cpu = on; }

// sched=2 state (see scheduler.h)
void Scheduler::SetSchedMode(int mode) {
    g_sched_v2 = (mode == 2);
    // the stack hand-off below makes cross-cpu resume safe, so sched=2 runs
    // unpinned with no migration grace.
    if (g_sched_v2) g_pin_cpu = false;
}
bool Scheduler::SchedV2() { return g_sched_v2; }
// kurono.termcheck=0: revert the teardown-race checks (default: on).
static int8_t g_termcheck = -1;
bool Scheduler::TermCheck() {
    int8_t v = __atomic_load_n(&g_termcheck, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* s = Kos::Cmdline();
        const char* tok = "kurono.termcheck=0";
        int n = 0; while (tok[n]) n++;
        bool off = false;
        if (s) {
            for (const char* p = s; *p; ) {
                while (*p == ' ' || *p == '\t') p++;
                const char* q = p;
                while (*q && *q != ' ' && *q != '\t') q++;
                if (q - p == n) {
                    int i = 0; while (i < n && p[i] == tok[i]) i++;
                    if (i == n) { off = true; break; }
                }
                p = q;
            }
        }
        v = off ? 0 : 1;
        __atomic_store_n(&g_termcheck, v, __ATOMIC_RELAXED);
    }
    return v != 0;
}
bool Scheduler::TaskMayUseRecord(Process* t) {
    if (!t) return false;
    // sched=1 never publishes on_cpu=0 for an exited task (userspace.cpp:542),
    // so on_cpu is not the old-mode liveness proof: "current on no cpu" is.
    if (g_sched_v2) {
        if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) return true;
    } else if (IsCurrentAnywhere(t)) {
        return true;
    }
    if (current_process == t) return true;
    for (uint32_t ci = 0; ci < SMP::CpuCount(); ci++) {
        PerCpu* pc = SMP::ByIndex(ci);
        if (pc && cpu_current(pc) == t) return true;
    }
    return __atomic_load_n((int*)&t->state, __ATOMIC_ACQUIRE) != (int)Process_Terminated;
}
// kurono.termrace=1 is a regression test for the teardown race. It holds the pick to
// load window on an ap for the test address space, then a second kernel process group
// kills the process. A cpu that keeps running a ring 3 frame with current == NULL is
// counted by the ApUserIrqCheck hook.
static volatile uint64_t g_termrace_as = 0;
static volatile uint32_t g_termrace_hold_ms = 0;
static volatile int g_termrace_armed = 0;
static volatile int g_termrace_in_window = 0;
static volatile int g_termrace_windows = 0;
static volatile int g_termrace_nullcur = 0;
void Scheduler::TermRaceArm(uint64_t as, uint32_t hold_ms) {
    __atomic_store_n(&g_termrace_in_window, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_termrace_windows, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_termrace_nullcur, 0, __ATOMIC_RELEASE);
    g_termrace_as = as;
    g_termrace_hold_ms = hold_ms;
    __atomic_store_n(&g_termrace_armed, 1, __ATOMIC_SEQ_CST);
}
void Scheduler::TermRaceDisarm() {
    __atomic_store_n(&g_termrace_armed, 0, __ATOMIC_SEQ_CST);
    g_termrace_as = 0;
}
int Scheduler::TermRaceInWindow() { return __atomic_load_n(&g_termrace_in_window, __ATOMIC_ACQUIRE); }
int Scheduler::TermRaceWindows() { return __atomic_load_n(&g_termrace_windows, __ATOMIC_ACQUIRE); }
int Scheduler::TermRaceNullCurrent() { return __atomic_load_n(&g_termrace_nullcur, __ATOMIC_ACQUIRE); }
void Scheduler::TermRaceNoteNullCurrent() {
    if (!__atomic_load_n(&g_termrace_armed, __ATOMIC_RELAXED)) return;
    if (__atomic_add_fetch(&g_termrace_nullcur, 1, __ATOMIC_RELAXED) <= 3) {
        SerialLogger::Log("[termrace] BUG: ring-3 frame with current==NULL cpu=");
        SerialLogger::LogDec((int)SMP::CpuIndex());
        SerialLogger::Log("\r\n");
    }
}
static void termrace_window(Process* next) {
    if (!__atomic_load_n(&g_termrace_armed, __ATOMIC_RELAXED)) return;
    if (SMP::CpuIndex() == 0) return;   // the race only matters on the aps, so the bsp returns early.
    if (!next || !next->is_user() || !g_termrace_as || next->address_space != g_termrace_as) return;
    uint32_t ms = g_termrace_hold_ms;
    if (!ms) return;
    uint64_t flags;
    __asm__ __volatile__("pushfq; pop %0" : "=r"(flags));
    __asm__ __volatile__("cli" ::: "memory");
    __atomic_add_fetch(&g_termrace_in_window, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&g_termrace_windows, 1, __ATOMIC_RELAXED);
    uint64_t t0 = Timer::GetRealMs64();
    while (Timer::GetRealMs64() - t0 < ms) __asm__ __volatile__("pause");
    __atomic_sub_fetch(&g_termrace_in_window, 1, __ATOMIC_SEQ_CST);
    if (flags & 0x200u) __asm__ __volatile__("sti" ::: "memory");
}
void Scheduler::SetDeferredRelease(bool on) { g_sched_defer_rel = on; }
static bool g_sched_detached = true;
static bool g_sched_allcpus = true;   // kurono.schedcpus=0 keeps the old 1-cpu affinity report
void Scheduler::SetReportAllCpus(bool on) { g_sched_allcpus = on; }
bool Scheduler::ReportAllCpus() { return g_sched_v2 && g_sched_allcpus && SMP::OnlineCount() > 1; }
void Scheduler::SetDetachedLaunch(bool on) { g_sched_detached = on; }
bool Scheduler::DetachedLaunch() { return g_sched_v2 && g_sched_detached; }

bool Scheduler::ApResumable(const Process* p) {
    if (!p) return false;
    if (p->is_thread()) return true;
    // old mode too since the async spawn: AP_OK is set there only by
    // Userspace::SpawnDetached, on a leader pinned to one ap.
    return (p->flags & PROCESS_FLAG_AP_OK) != 0;
}

// two pending slots per cpu: a task is queued when this cpu stops running it
// and stays queued until this cpu is provably off its kernel stack. two, not
// one, so a second release while the first is still unpublishable (we are
// still on its stack) never has to drop either.
static volatile uint64_t g_release_forced = 0;   // overflow counter, expected 0

static inline bool rsp_in_task_kstack(const Process* p) {
    uint64_t top = p->kernel_stack_top;
    if (!top) return false;
    uint64_t rsp;
    __asm__ __volatile__("mov %%rsp, %0" : "=r"(rsp));
    return rsp < top && rsp >= top - KERNEL_STACK_BYTES;
}

// hazard diagnostic: in the kurono.schedrel=0 a/b arm the slots below still
// record "this cpu has not left the task's stack yet" (without holding on_cpu),
// and LoadUserFrame counts every resume of a task another cpu is still
// unwinding on - the exact window section 1.5 of the design describes. in the
// deferred arm the count must stay 0 by construction.

void Scheduler::ReleaseOnCpu(Process* p) {
    if (!p) return;
    if (!g_sched_v2) {
        __atomic_store_n(&p->on_cpu, (uint8_t)0, __ATOMIC_RELEASE);
        return;
    }
    if (!g_sched_defer_rel) {
        __atomic_store_n(&p->on_cpu, (uint8_t)0, __ATOMIC_RELEASE);
        IrqGuard g;
        uint32_t c = SMP::CpuIndex() % SMP_MAX_CPUS;
        Process** slot = g_release_pending[c];
        if (slot[0] != p && slot[1] != p) { slot[1] = slot[0]; slot[0] = p; }
        return;
    }
    IrqGuard g;
    uint32_t c = SMP::CpuIndex() % SMP_MAX_CPUS;
    Process** slot = g_release_pending[c];
    if (slot[0] == p || slot[1] == p) return;   // already queued
    for (int i = 0; i < 2; i++) {
        // publish whatever is already safe first, freeing its slot.
        Process* q = slot[i];
        if (q && !rsp_in_task_kstack(q)) {
            slot[i] = nullptr;
            __atomic_store_n(&q->on_cpu, (uint8_t)0, __ATOMIC_RELEASE);
        }
    }
    for (int i = 0; i < 2; i++) {
        if (!slot[i]) { slot[i] = p; return; }
    }
    // both slots hold tasks whose stack we are on - cannot happen (a cpu is on
    // one stack at a time). publish the older one rather than lose p.
    __atomic_add_fetch(&g_release_forced, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&slot[0]->on_cpu, (uint8_t)0, __ATOMIC_RELEASE);
    slot[0] = slot[1];
    slot[1] = p;
}

void Scheduler::FinishSwitch() {
    if (!g_sched_v2) return;
    IrqGuard g;
    uint32_t c = SMP::CpuIndex() % SMP_MAX_CPUS;
    Process** slot = g_release_pending[c];
    if (!slot[0] && !slot[1]) return;
    Process* me = GetCurrentProcess();
    for (int i = 0; i < 2; i++) {
        Process* q = slot[i];
        if (!q) continue;
        // still on its stack, or it is running here again (LoadUserFrame set
        // on_cpu=1 for its new run): keep it queued.
        if (q == me || rsp_in_task_kstack(q)) continue;
        slot[i] = nullptr;
        if (g_sched_defer_rel) {
            __atomic_store_n(&q->on_cpu, (uint8_t)0, __ATOMIC_RELEASE);
            // store to load: x86 may let the state load pass the on_cpu store. A waker that stored
            // Ready and kicked an ap which still saw on_cpu == 1, while we read the old Blocked
            // here, lost the wake until a 10 ms tick. The full fence pairs with the waker's locked
            // cas.
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (__atomic_load_n((int*)&q->state, __ATOMIC_ACQUIRE) == (int)Process_Ready)
                if (!SMP::KickIdleFor(q) && g_rt_on && q->is_user() && rt_ok(q)) rt_kick(q);
        }
    }
}

static void hazard_check(Process* proc) {
    uint32_t me = SMP::CpuIndex();
    uint32_t n = SMP::CpuCount();
    for (uint32_t c = 0; c < n && c < SMP_MAX_CPUS; c++) {
        if (c == me) continue;
        if (g_release_pending[c][0] != proc && g_release_pending[c][1] != proc) continue;
        uint64_t h = __atomic_add_fetch(&g_hazard_hits, 1u, __ATOMIC_RELAXED);
        if (h == 1 || h == 10 || h == 100 || h == 1000 || h == 10000 || h == 100000) {
            SerialLogger::Log("[sched2] HAZARD resume of a task cpu");
            SerialLogger::LogDec((int)c);
            SerialLogger::Log(" is still unwinding on, count=");
            SerialLogger::LogDec((int)h);
            SerialLogger::Log("\r\n");
        }
        return;
    }
}

// sched=2 cpu partition for the user picker. a non-resumable task (a leader
// started by the old launcher) runs only on the cpu that holds its
// RunProcessWithArgs frame - resumed anywhere else its exit would iret into
// that cpu's dispatch loop and the launcher would wait forever - or on the bsp
// while it has no frame yet (the old default). old mode: no restriction.
static inline bool sched2_cpu_may_run(const Process* c, uint32_t cpu) {
    if (!g_sched_v2) return true;
    // the bsp is the kernel-services cpu: with aps online it runs no thread and
    // no detached program, so ring 3 can never starve input, audio, the gui,
    // the network or the shell again.
    // a service cpu (kurono.svccpu) hosts kernel procs only.
    if (Scheduler::ApResumable(c)) return (cpu != 0 && !svc_cpu(cpu)) || SMP::OnlineCount() < 2;
    int sc = Userspace::SessionCpuOf(c);
    return (sc < 0) ? (cpu == 0) : ((uint32_t)sc == cpu);
}

int Scheduler::DebugReleasePendingCpu(const Process* p) {
    for (uint32_t c = 0; c < SMP_MAX_CPUS; c++)
        if (g_release_pending[c][0] == p || g_release_pending[c][1] == p) return (int)c;
    return -1;
}

void Scheduler::KickIdleCpu() {
    if (g_sched_v2) SMP::KickOneIdle();   // halted aps + resched ipi
}

// may `cpu` run this user task right now? That covers the affinity, the clone pin and the sched=2 cpu
// partition. It lets a wake kick an idle cpu that can actually take the task. is p the current task of
// any cpu, or the bsp's tracked current?
bool Scheduler::IsCurrentAnywhere(const Process* p) {
    if (!p) return false;
    if (current_process == p) return true;
    for (uint32_t ci = 0; ci < SMP::CpuCount(); ci++) {
        PerCpu* pc = SMP::ByIndex(ci);
        if (cpu_current(pc) == p) return true;
    }
    return false;
}

bool Scheduler::CpuMayRun(const Process* p, uint32_t cpu) {
    return p && cpu_allowed(p, cpu) && sched2_cpu_may_run(p, cpu);
}

void Scheduler::MarkApResumable(Process* p) {
    if (!p) return;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    p->flags |= PROCESS_FLAG_AP_OK;
    g_sched_lock.UnlockIrqRestore(f);
}

// cached pack-min vruntime, refreshed by every pick scan. It is racy by design: a
// minimum that is one tick stale only loosens the vruntime clamps a little. The clone
// debt cap at line 550 needs it, so it sits at the top of the file.

static inline bool cross_run_grace_ok(const Process* p, uint32_t cpu) {
    // the same cpu may always take its own task back. another one waits 50 ms, so that a thread
    // that blocks for a moment stays where it is. this hides a race in moving threads, it doesn't
    // solve it: the real fix is one owner for a task's state.
    if ((uint32_t)p->last_run_cpu == cpu) return true;
    // frame-handoff barrier (the correctness fix): another cpu may resume p only
    // once its owning cpu RELEASE-stored on_cpu=0 (frame fully saved). ACQUIRE-load
    // pairs with that release -> never a half-saved user_frame -> no RIP=0x3/#PF.
    if (__atomic_load_n(&p->on_cpu, __ATOMIC_ACQUIRE) != 0) return false;
    // sched=2: on_cpu is published only after the releasing cpu left the task's
    // kernel stack (FinishSwitch), which is the whole hazard the pin and the
    // grace below were standing in for. no pin, no time grace.
    if (g_sched_v2 && g_sched_defer_rel) return true;
    // never on another cpu. even a 40 ms window brought the lost stores back.
    if (g_pin_cpu) return false;
    // how long another cpu has to wait before it may take this task over. when the cpu it last ran
    // on is free, 50 ms: that one will pick it up again right away. when that cpu is busy with
    // something else, only 2 ms, so firefox's threads don't sit around during its start.
    // the wait hides a race in moving threads that is not solved yet.
    uint64_t now = Scheduler::NowMs();
    uint64_t g = 2;
    {
        PerCpu* home = SMP::ByIndex((uint32_t)p->last_run_cpu);
        Process* home_cur = cpu_current(home);
        bool home_busy_elsewhere = home_cur && home_cur != p;
        if (!home_busy_elsewhere) g = 50;
    }
    return now > p->released_ms + g;
}

// picks the next user thread for this cpu. it is marked running under the same lock, so two
// cores never get the same one.
// a thread that wakes another and then waits hands its turn straight to it. without that, a
// woken thread could wait many ms behind the rest.
static Process* g_wake_next[SMP_MAX_CPUS] = {};
void Scheduler::NoteWakeNext(Process* woken) {
    if (!woken) return;
    // wakelat: attribute the wake before any picker can consume it. a state of
    // Running means a cpu already picked it between publish and this line (a
    // wake that was not needed), Blocked means it re-blocked (late or lost).
    if (g_wakelat) {
        int st = __atomic_load_n((int*)&woken->state, __ATOMIC_ACQUIRE);
        if (st != (int)Process_Ready) {
            // a wake that found the task Running (already picked) or still
            // Blocked did not make it Ready; stamping it would inflate every
            // later latency for that task. count it, do not stamp.
            __atomic_add_fetch(&g_wl_wake_not_ready, 1u, __ATOMIC_RELAXED);
            if (st == (int)Process_Blocked) __atomic_add_fetch(&g_wl_wake_still_blocked, 1u, __ATOMIC_RELAXED);
            else if (st == (int)Process_Running) __atomic_add_fetch(&g_wl_wake_already_run, 1u, __ATOMIC_RELAXED);
        } else {
            wl_stamp_wake(woken);
        }
    }
    if (g_claim_age && woken->is_user())
        woken->ready_since_ms = Scheduler::NowMs();   // task-28 age from the WAKE (claimage a/b)
    // sched=2: every wake site comes through here, so this is where a halted ap
    // gets woken to pick the task up.
    if (g_sched_v2 && !SMP::KickIdleFor(woken) && g_rt_on && woken->is_user() && rt_ok(woken)) rt_kick(woken);   // an idle cpu that may run it
    uint32_t c = SMP::CpuIndex();
    if (c < SMP_MAX_CPUS) g_wake_next[c] = woken;
}

// the task that gives way to a sound thread goes on as soon as that one sleeps again.
// put back in the queue it would wait behind everyone and two threads handing work
// back and forth would hand over slowly. limited to while the queue has had its say in 64 ms.
static uint64_t g_fair_ms[SMP_MAX_CPUS];
static void rt_gives_way(Process* after, const Process* to, uint32_t cpu) {
    if (!g_rt_on || cpu >= SMP_MAX_CPUS || !after || after == to || !rt_class(to) || rt_class(after)) return;
    if (!after->is_user() || after->state != Process_Ready || Scheduler::NowMs() - g_fair_ms[cpu] > 64) return;
    g_wake_next[cpu] = after;
}

static Process* pick_next_user_nolock(Process* after, uint32_t cpu) {
    if (!Scheduler::ready_queue) return nullptr;
    // cgroup cpu.max: skip a task whose bandwidth pool is exhausted until its
    // period refills. the stamp is 0 for every task outside a quota'd cgroup,
    // so the common case is a single compare per candidate; the clock is read
    // once per pick and only when some candidate carries a stamp.
    uint64_t cg_now = 0;
    auto cg_throttled = [&](Process* c) -> bool {
        if (c->cgroup_throttle_until_ms == 0) return false;
        if (cg_now == 0) cg_now = Timer::GetRealMs64();
        return c->cgroup_throttle_until_ms > cg_now;
    };
    // wake-next hand-off: if this cpu just woke a thread, run it now.
    if (cpu < SMP_MAX_CPUS) {
        Process* wn = g_wake_next[cpu];
        const bool rt_waits = g_rt_want[cpu] != 0;
        g_rt_want[cpu] = 0;
        if (wn && !(rt_waits && !rt_class(wn))) {
            g_wake_next[cpu] = nullptr;
            if (wn != after && wn->is_user() && wn->state == Process_Ready &&
                wn->has_user_frame && cpu_allowed(wn, cpu) &&
                cross_run_grace_ok(wn, cpu) && !cg_throttled(wn) &&
                sched2_cpu_may_run(wn, cpu) && wn->sched_class != 3) {
                rt_gives_way(after, wn, cpu);
                return wn;
            }
        }
    }
    Process* best = nullptr;
    Process* fifo = nullptr;
    // a thread that has been ready for more than 64 ms and never got its turn wins this pick.
    Process* starved = nullptr;
    Process* victim = nullptr;   // kurono.wakelat: old Ready CFS task passed over
    uint64_t now_ms = 0;
    uint64_t wl_now = g_wakelat ? Scheduler::NowMs() : 0;
    uint64_t scan_min = ~0ull;   // start the pack minimum at the largest value.
    TaskWalk walk(false);
    for (Process* c = walk.next(); c; c = walk.next()) {
        if (!c->is_user()) continue;
        if (Scheduler::TermCheck() && c->state == Process_Terminated) continue;   // never pick a killed task
        // pack-min: track Ready AND Running cfs tasks regardless of this cpu's
        // eligibility - the clamps compare against the whole pack.
        if ((c->state == Process_Ready || c->state == Process_Running) &&
            c->sched_class == 0 && c->vruntime < scan_min) scan_min = c->vruntime;
        if (c->state != Process_Ready || !c->has_user_frame) continue;
        if (g_wakelat && c->sched_class == 0) {
            WakeLatTask* we = wl_task(c, false);
            if (we && we->pending && wl_now > we->wake_ms && wl_now - we->wake_ms > 200) {
                if (!cpu_allowed(c, cpu)) g_wl_old_aff++;
                else if (!sched2_cpu_may_run(c, cpu)) g_wl_old_sched2++;
                else if (!cross_run_grace_ok(c, cpu)) g_wl_old_grace++;
                else g_wl_old_elig++;
            }
        }
        if (!cpu_allowed(c, cpu)) continue;
        if (!sched2_cpu_may_run(c, cpu)) continue;   // sched=2 bsp/ap partition
        if (!cross_run_grace_ok(c, cpu)) {           // old cpu may still be unwinding
            if (g_rt_on && cpu < SMP_MAX_CPUS && rt_ok(c)) g_rt_want[cpu] = 1;   // look again at the next chance, not a tick later
            continue;
        }
        if (cg_throttled(c)) continue;               // cpu.max pool dry
        if (rt_ok(c)) {                                          // FIFO/RR
            if (!fifo || c->priority < fifo->priority || (c->priority == fifo->priority && newer(c, fifo))) fifo = c;
            continue;
        }
        if (c->sched_class == 3) continue;                       // IDLE last
        if (now_ms == 0) now_ms = Scheduler::NowMs();
        if (c->ready_since_ms == 0) c->ready_since_ms = now_ms;
        else if (now_ms - c->ready_since_ms > 64 &&
                 (!starved || c->ready_since_ms < starved->ready_since_ms ||
                  (c->ready_since_ms == starved->ready_since_ms && newer(c, starved))))
            starved = c;
        if (g_wakelat && c->sched_class == 0 && now_ms - c->ready_since_ms > 200 &&
            (!victim || c->ready_since_ms < victim->ready_since_ms))
            victim = c;
        if (!best || c->vruntime < best->vruntime || (c->vruntime == best->vruntime && newer(c, best))) best = c;
    }
    if (scan_min != ~0ull)
        __atomic_store_n(&g_pack_min_vr, scan_min, __ATOMIC_RELAXED);
    if (g_wakelat && victim) {
        Process* win = fifo ? fifo : (starved ? starved : best);
        if (win == victim) g_wl_old_chosen++;
        if (win != victim) {
            g_wl_pick_skip++;
            g_wl_skip_winvr = win ? win->vruntime : 0;
            g_wl_skip_vicvr = victim->vruntime;
            g_wl_skip_vicage = (uint32_t)(now_ms - victim->ready_since_ms);
            int k = 0;
            if (win) { for (; k < 31 && win->name[k]; k++) g_wl_skip_win[k] = win->name[k]; }
            else { const char* z = "-"; for (; k < 31 && z[k]; k++) g_wl_skip_win[k] = z[k]; }
            g_wl_skip_win[k] = 0;
            k = 0;
            for (; k < 31 && victim->name[k]; k++) g_wl_skip_vic[k] = victim->name[k];
            g_wl_skip_vic[k] = 0;
        }
    }
    if (fifo) {
        rt_gives_way(after, fifo, cpu);
        return fifo;
    }
    if (cpu < SMP_MAX_CPUS) g_fair_ms[cpu] = Scheduler::NowMs();
    if (starved) return starved;   // a task that has waited longest is picked first.
    if (best) return best;

    if (g_run_bits) {   // the same with the bits: the next older one after `after`, else the newest
        Process *next_older = nullptr, *newest = nullptr;
        TaskWalk rr(false);
        for (Process* c = rr.next(); c; c = rr.next()) {
            if (!c->is_user() || c->state != Process_Ready || !c->has_user_frame || !cpu_allowed(c, cpu) ||
                !cross_run_grace_ok(c, cpu) || cg_throttled(c) || !sched2_cpu_may_run(c, cpu)) continue;
            if (after && c->pid < after->pid && (!next_older || c->pid > next_older->pid)) next_older = c;
            if (!newest || c->pid > newest->pid) newest = c;
        }
        return next_older ? next_older : newest;
    }
    // Final fallback: round-robin starting after `after`.
    Process* start = (after && after->next) ? after->next : Scheduler::ready_queue;
    for (Process* cursor = start; cursor; cursor = cursor->next)
        if (cursor->is_user() && cursor->state == Process_Ready &&
            cursor->has_user_frame && cpu_allowed(cursor, cpu) &&
            cross_run_grace_ok(cursor, cpu) && !cg_throttled(cursor) &&
            sched2_cpu_may_run(cursor, cpu))
            return cursor;
    for (Process* cursor = Scheduler::ready_queue; cursor && cursor != start; cursor = cursor->next)
        if (cursor->is_user() && cursor->state == Process_Ready &&
            cursor->has_user_frame && cpu_allowed(cursor, cpu) &&
            cross_run_grace_ok(cursor, cpu) && !cg_throttled(cursor) &&
            sched2_cpu_may_run(cursor, cpu))
            return cursor;
    return nullptr;
}

Process* Scheduler::GetNextRunnableUser(Process* after) {
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    Process* p = pick_next_user_nolock(after, SMP::CpuIndex());
    g_sched_lock.UnlockIrqRestore(f);
    return p;
}

bool Scheduler::ScheduleNextUser(InterruptFrame* frame) {
    // per cpu and smp safe: release this cpu's current user thread and claim the next
    // Ready one this cpu may run. Every state transition happens under g_sched_lock, so
    // there is never a moment when a thread is Ready but unowned and another core could
    // claim it twice.
    uint32_t cpu = SMP::CpuIndex();
    Process* cur = GetCurrentProcess();
    // the failure path below must only resurrect a cur that was Running when we
    // entered; a Ready cur we set is ours, a Running one may be another cpu's.
    const bool cur_was_running = cur && cur->state == Process_Running;
    Process* next = nullptr;
    {
        uint64_t f; g_sched_lock.LockIrqSave(&f);
        if (cur) {
            // stamp the release BEFORE the pick: whatever happens next, this
            // cpu is abandoning cur's kernel context (its stack stays in use
            // until our iretq - the grace the pickers honour).
            cur->last_run_cpu = (uint8_t)cpu;
            cur->released_ms  = NowMs();
        }
        if (cur && cur->state == Process_Running) {
            // charge the thread that stops running. without this a worker that only spins kept the lowest
            // vruntime and got picked forever. kurono.vrblock=1 charges the real time.
            if (g_vr_block) vr_stint_charge(cur, cpu);
            else cur->vruntime += vr_slice(cur);
            // its wait starts now. a task that was picked again and again kept the stamp of its
            // first pick, so the "neglected for 64 ms" rule in the picker chose the task that
            // never stopped running over the one that waited: two busy programs on two cpus
            // froze every other program until one of them ended.
            cur->ready_since_ms = cur->released_ms;
            cur->state = Process_Ready;   // there is no runner cap, see NormalizeWakeVruntime.
        } else if (g_vr_block && cur && cur->is_user() && cur->state == Process_Blocked) {
            // the block path (park set Blocked before the switch) is charged too
            vr_stint_charge(cur, cpu);
        }
        Process* cand = pick_next_user_nolock(cur, cpu);
        if (cand && cand != cur) {
            cand->state = Process_Running;
            cand->ready_since_ms = 0;   // a picked task clears its starvation stamp.
            next = cand;
            // we are leaving cur and its registers are saved. on_cpu is only cleared after the next task is
            // loaded, so another cpu never sees a half saved one.
        } else if (cur && cur->is_user() && cur->state == Process_Ready) {
            // keep running cur - but ONLY if it was Ready because WE released it
            // above. resurrecting a Blocked/Terminated cur to Running here let a
            // thread that just exited on an ap live forever (and hid it from the
            // pickers). the block-undo paths set Running themselves.
            cur->state = Process_Running;
            // kurono.vrblock: the charge above ended the stint; this cpu keeps the
            // same task, so start a fresh stint or its next block would be free.
            if (g_vr_block) vr_stint_start(cur, cpu);
        }
        g_sched_lock.UnlockIrqRestore(f);
    }
    if (g_wakelat) wl_note_pick(cpu, next != nullptr);   // kurono.wakelat
    if (!next) return false;
    // old order (kurono.termcheck=0): publish next as this cpu's current before
    // the load, as before the teardown-race patch.
    if (!Scheduler::TermCheck()) {
        SetCurrentForThisCpu(next);
        bool ok = LoadUserFrame(next, frame);
        if (ok && cur && cur->is_user()) ReleaseOnCpu(cur);
        return ok;
    }
    termrace_window(next);   // debug: hold the pick->load window for the test
    if (LoadUserFrame(next, frame)) {
        if (cur && cur->is_user()) ReleaseOnCpu(cur);
        return true;
    }
    // LoadUserFrame refused `next` (it was killed in the pick->load window):
    // do not leave it marked Running, and keep this cpu on `cur` (the interrupted
    // frame is still in `frame`).
    {
        int st = (int)Process_Running;
        __atomic_compare_exchange_n((int*)&next->state, &st, (int)Process_Ready, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        RunMark(next);
    }
    if (!cur) { SetCurrentForThisCpu(nullptr); return false; }
    // move cur back from Ready to Running only if it was Running before the pick; a Running
    // cur is another cpu's claim, and a Terminated cur stays Terminated for the next tick or
    // ApUserIrqCheck.
    if (cur_was_running) {
        uint64_t f; g_sched_lock.LockIrqSave(&f);
        if (cur->state == Process_Ready) cur->state = Process_Running;
        g_sched_lock.UnlockIrqRestore(f);
    }
    // this cpu keeps running cur's kernel path / frame: keep on_cpu=1 (ReleaseOnCpu
    // only runs after a successful load now).
    __atomic_store_n(&cur->on_cpu, (uint8_t)1, __ATOMIC_RELEASE);
    SetCurrentForThisCpu(cur);
    return false;
}

// atomic bootstrap claim for an application processor that has no current user
// thread: pick + mark Running under the lock. returns null if nothing this cpu
// may run is Ready. the caller sets PerCpu.current and enters ring-3.
Process* Scheduler::ClaimNextUserForCpu(uint32_t cpu) {
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    Process* next = pick_next_user_nolock(nullptr, cpu);
    if (next) {
        next->state = Process_Running;
        if (g_claim_age) next->ready_since_ms = 0;   // new clear, gated
    }
    g_sched_lock.UnlockIrqRestore(f);
    return next;
}

// finds a program that never ran yet and may start on this cpu. one that was launched here and
// then interrupted has saved registers and must be resumed, a second launch would start it from
// zero.
static Process* g_ap_launched[SMP_MAX_CPUS];

static inline bool ap_launched_anywhere(const Process* c) {
    for (uint32_t i = 0; i < SMP_MAX_CPUS; i++) if (g_ap_launched[i] == c) return true;
    return false;
}

void Scheduler::EndApLaunch(uint32_t cpu) {
    if (cpu >= SMP_MAX_CPUS) return;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    g_ap_launched[cpu] = nullptr;
    g_sched_lock.UnlockIrqRestore(f);
}

Process* Scheduler::ClaimFreshUserForCpu(uint32_t cpu) {
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    // only programs that were pinned to this cpu. the launcher pins one when it is fully loaded, so
    // nobody starts it half mapped.
    Process* pick = nullptr;
    for (Process* c = ready_queue; c; c = c->next) {
        if (!c->is_user() || c->state != Process_Ready) continue;
        if (TermCheck() && c->state == Process_Terminated) continue;   // never pick a killed task
        // never LAUNCH a clone sibling thread - it must be RESUMED from its saved
        // frame (the timer-preempt ScheduleNextUser path does that on the core
        // running the parent). launching it via RunProcessWithArgs would build a
        // fresh stack over its real one and corrupt it (RIP jumps to garbage). only
        // the thread-group process is claimable here.
        if (c->is_thread()) continue;
        if ((c->cpu_affinity & (1u << cpu)) == 0) continue;   // explicit pin only
        if (ap_launched_anywhere(c)) continue;   // already launched: resume only
        pick = c; break;
    }
    if (pick) {
        pick->state = Process_Running;
        if (g_claim_age) pick->ready_since_ms = 0;   // new clear, gated
        // pin the leader to this cpu. While the launching cpu runs the process, the timer preempt
        // shares the process's threads with it and releases the leader back to Ready between slices.
        // Without the pin, another ap would see the released leader and launch a second copy.
        pick->cpu_affinity = (uint8_t)(1u << cpu);
        if (cpu < SMP_MAX_CPUS) g_ap_launched[cpu] = pick;
    }
    g_sched_lock.UnlockIrqRestore(f);
    return pick;
}

// resume-claim for the ap thread-dispatch loop: pick the lowest-vruntime Ready
// SIBLING THREAD this cpu may run and mark it Running under the lock. threads
// only - the thread-group leader is bsp-owned (its exit must unwind the bsp's
// userspace session), and a fresh process without a saved frame must be
// LAUNCHED (ClaimFreshUserForCpu), not resumed.
Process* Scheduler::ClaimReadyThreadForCpu(uint32_t cpu) {
    if (svc_cpu(cpu)) return nullptr;   // kernel procs only there
    // the idle dispatch loop is not a ring-0 hold: it is a scheduling point, and
    // it runs every timer tick while idle. close the detector here so halt time
    // is not counted as a hold.
    if (g_wakelat) wl_hold_close(cpu, Scheduler::NowMs());
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    if (cpu < SMP_MAX_CPUS) g_rt_want[cpu] = 0;   // this scan is the look that was asked for
    if (g_wakelat) g_wl_claim_calls++;
    uint64_t wl_now = g_wakelat ? Scheduler::NowMs() : 0;
    Process* pick = nullptr;
    Process* idle_pick = nullptr;   // the SCHED_IDLE fallback pick.
    Process* rt = nullptr;          // a sound thread goes first
    Process* any = nullptr;         // kurono.stress.race
    uint64_t cg_now = 0;   // lazy cpu.max clock, same pattern as the user pick
    uint64_t scan_min = ~0ull;   // kurono.vrblock: keep the wake clamp's min fresh
    Process* starved = nullptr;   // task-28 bound for this picker too
    uint64_t now_ms = Scheduler::NowMs();
    TaskWalk walk(false);
    for (Process* c = walk.next(); c; c = walk.next()) {
        // threads, plus sched=2 AP_OK leaders and fork children (ApResumable is is_thread() in
        // old mode), and the leader this cpu launched once it was preempted.
        if (!c->is_user()) continue;
        if (TermCheck() && c->state == Process_Terminated) continue;   // never pick a killed task
        if ((c->state == Process_Ready || c->state == Process_Running) &&
            c->sched_class == 0 && c->vruntime < scan_min) scan_min = c->vruntime;
        if (g_wakelat && c->state == Process_Ready && c->sched_class == 0) {
            WakeLatTask* we = wl_task(c, false);
            if (we && we->pending && wl_now > we->wake_ms && wl_now - we->wake_ms > 200) {
                if (!Scheduler::ApResumable(c) && !(cpu < SMP_MAX_CPUS && g_ap_launched[cpu] == c)) g_wl_cl_resum++;
                else if (!c->has_user_frame) g_wl_cl_frame++;
                else if (!cpu_allowed(c, cpu)) g_wl_cl_aff++;
                else if (!cross_run_grace_ok(c, cpu)) g_wl_cl_grace++;
                else g_wl_cl_elig++;
            }
        }
        if (!Scheduler::ApResumable(c) && !(cpu < SMP_MAX_CPUS && g_ap_launched[cpu] == c)) continue;
        if (c->state != Process_Ready || !c->has_user_frame) continue;
        if (!cpu_allowed(c, cpu)) continue;
        if (!cross_run_grace_ok(c, cpu)) continue;   // old cpu may still be unwinding
        if (c->cgroup_throttle_until_ms) {           // cpu.max pool dry?
            if (cg_now == 0) cg_now = Timer::GetRealMs64();
            if (c->cgroup_throttle_until_ms > cg_now) continue;
        }
        // idle class runs only when nothing else is claimable - but it MUST
        // still run on an otherwise-idle cpu (linux SCHED_IDLE semantics).
        // the old unconditional skip let an idle-class thread strand READY
        // forever while aps idled (the WaylandProxy wedge suspect).
        if (c->sched_class == 3) {
            if (!idle_pick || c->vruntime < idle_pick->vruntime || (c->vruntime == idle_pick->vruntime && newer(c, idle_pick))) idle_pick = c;
            continue;
        }
        if (__builtin_expect(Stress::g_race, 0) && (!any || (Stress::Rand() & 1))) any = c;
        if (g_rt_on && rt_ok(c)) { if (!rt || newer(c, rt)) rt = c; continue; }
        if (!pick || c->vruntime < pick->vruntime || (c->vruntime == pick->vruntime && newer(c, pick))) pick = c;
        // the 64 ms rule for idle cpus too: they pick here, and a woken thread could wait for seconds.
        if (g_claim_age && c->sched_class == 0) {
            if (c->ready_since_ms == 0) c->ready_since_ms = now_ms;
            else if (now_ms > c->ready_since_ms + 64 &&
                     (!starved || c->ready_since_ms < starved->ready_since_ms ||
                      (c->ready_since_ms == starved->ready_since_ms && newer(c, starved))))
                starved = c;
        }
    }
    if (__builtin_expect(Stress::g_race, 0) && any && (Stress::Rand() & 3) == 0) pick = any;   // out of turn, on another cpu
    else if (rt) pick = rt;
    else if (starved) {
        pick = starved;
        if (g_wakelat) __atomic_add_fetch(&g_wl_claim_starved, 1u, __ATOMIC_RELAXED);
    } else if (!pick) {
        pick = idle_pick;   // an idle cpu runs SCHED_IDLE work
    }
    if (g_claim_age && scan_min != ~0ull)
        __atomic_store_n(&g_pack_min_vr, scan_min, __ATOMIC_RELAXED);
    if (pick) {
        pick->state = Process_Running;
        pick->ready_since_ms = 0;   // the main pick path always clears the starvation stamp.
    }
    g_sched_lock.UnlockIrqRestore(f);
    return pick;
}
// see the header: undo LoadUserFrame's swapgs-oriented KERNEL_GS_BASE write for
// the no-swapgs IRQ path. after this, ring-3 iret resumes with active gs =
// resumed thread's user gs and KERNEL_GS_BASE = per-cpu ptr (so the next syscall
// entry swapgs still finds the per-cpu block). a thread that never set a gs base
// carries 0, which is the correct default.
void Scheduler::FixupGsAfterIsrSwitch() {
    Process* cur = GetCurrentProcess();
    uint64_t gs  = cur ? cur->gs_base : 0;
    uint64_t percpu = (uint64_t)(uintptr_t)SMP::Current();
    constexpr uint32_t MSR_GS_BASE        = 0xC0000101;
    constexpr uint32_t MSR_KERNEL_GS_BASE = 0xC0000102;
    uint32_t alo = (uint32_t)gs, ahi = (uint32_t)(gs >> 32);
    __asm__ __volatile__("wrmsr" : : "c"(MSR_GS_BASE), "a"(alo), "d"(ahi));
    uint32_t plo = (uint32_t)percpu, phi = (uint32_t)(percpu >> 32);
    __asm__ __volatile__("wrmsr" : : "c"(MSR_KERNEL_GS_BASE), "a"(plo), "d"(phi));
}

// SMP futex liveness (see scheduler.h): APs run the deferred-wake promotion and
// the linux futex repoll/timeout heal so a bsp wedge can't strand AP-parked
// render/rayon threads forever.
static void (*g_ap_futex_maint)() = nullptr;
void Scheduler::SetApFutexMaintHook(void (*fn)()) { g_ap_futex_maint = fn; }

// the idea, from linux: a thread that wakes up gets at most a small lag behind the others.
void Scheduler::NormalizeWakeVruntime(Process* p) {
    // does nothing here; the 64 ms rule handles this case instead.
    (void)p;
}

void Scheduler::PromoteDeferredWakes() {
    bool promoted = false;   // sched=2: kick a halted ap after the walk
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    TaskWalk walk(true);
    for (Process* p = walk.next(); p; p = walk.next()) {
        if (p->state == Process_Blocked && p->sleep_ticks > 0) {
            // a nanosleep/clock_nanosleep park wakes on its own wall-clock
            // deadline, not on the shared sleep_ticks cadence: several promotion
            // callers decrement that counter, so it can expire early. only the
            // linux sleeper side table sets this flag (poll/futex/epoll waits
            // are untouched).
            if (__atomic_load_n(&p->flags, __ATOMIC_ACQUIRE) & PROCESS_FLAG_SLEEPING) {
                if (Timer::GetRealMs64() < p->sleep_until_ms) continue;
                __atomic_and_fetch(&p->flags, ~PROCESS_FLAG_SLEEPING, __ATOMIC_RELEASE);
                p->sleep_ticks = 0;
                p->state = Process_Ready;
                if (g_claim_age && p->is_user()) p->ready_since_ms = Scheduler::NowMs();
                promoted = true;
                if (p->interactive_score < 16) p->interactive_score += 2;
                if (p->is_user() && p->sched_class == 0) p->vruntime += 1;
                continue;
            }
            if (--p->sleep_ticks == 0) {
                p->state = Process_Ready;
                if (g_claim_age && p->is_user()) p->ready_since_ms = Scheduler::NowMs();
                promoted = true;
                if (p->interactive_score < 16) p->interactive_score += 2;
                // deferred-tick self-wake (poll restart repoll, nanosleep park) prices its cycle, like
                // the futex sweep's twin charge; normal futex wakes stay free.
                if (p->is_user() && p->sched_class == 0) p->vruntime += 1;
            }
        }
        // do not add a continuous vruntime escalator: it perturbs the pick order and starves
        // the running thread.
    }
    g_sched_lock.UnlockIrqRestore(f);
    if (promoted && g_sched_v2) SMP::KickOneIdle();
}

// an idle cpu calls this about once per ms. it wakes sleepers whose time is up, which otherwise
// only happens while a program runs.
void Scheduler::ApIdleMaint() {
    if (g_ap_futex_maint) g_ap_futex_maint();   // linux futex repoll/timeout sweep
    PromoteDeferredWakes();                      // sleep_ticks -> Ready
}

static bool (*g_irq_sig_pending)(Process*) = nullptr;
static bool (*g_irq_sig_hook)(InterruptFrame*) = nullptr;
void Scheduler::SetIrqSignalHook(bool (*pending)(Process*), bool (*deliver)(InterruptFrame*)) {
    g_irq_sig_pending = pending;
    g_irq_sig_hook = deliver;
}

void Scheduler::KickTaskCpu(Process* t) {
    if (!g_sched_v2 || !t) return;
    for (uint32_t c = 0; c < SMP::CpuCount(); c++) {
        PerCpu* pc = SMP::ByIndex(c);
        if (cpu_current(pc) == t) { SMP::KickCpu(c); return; }
    }
}

// sched=2, at a ring-3 interrupt on an ap (the lapic tick, the resched ipi).
// returns true if it took this cpu away from the interrupted task.
bool Scheduler::ApUserIrqCheck(InterruptFrame* frame) {
    if (!g_sched_v2 || !frame || (frame->cs & 3) != 3) return false;
    Process* cur = GetCurrentProcess();
    if (!cur) TermRaceNoteNullCurrent();   // kurono.termrace test hook
    if (!cur || !cur->is_user()) return false;
    // a pending, unblocked signal with a fatal default (ctrl+c, kill): the
    // linux layer takes it here, marking the group dead. cheap peek first.
    if (cur->state != Process_Terminated && g_irq_sig_hook && g_irq_sig_pending && g_irq_sig_pending(cur))
        g_irq_sig_hook(frame);
    // a task killed while it ran here (group kill, task manager, fatal signal)
    // has state Terminated but would otherwise keep running in ring 3 forever
    // when nothing else is runnable on this cpu - ScheduleNextUser returns false
    // and the tick just resumes it. never resume it: switch to the next task, or
    // iret into this ap's dispatch loop. the frame is not saved (dead).
    if (cur->state == Process_Terminated) {
        if (ScheduleNextUser(frame)) {
            FixupGsAfterIsrSwitch();
        } else {
            SMP::LoadKernelCr3();   // off the dead group's cr3 before current goes null
            ReleaseOnCpu(cur);
            SetCurrentForThisCpu(nullptr);
            SMP::ApIdleFrame(frame);
        }
        return true;
    }
    // a sound thread woke and no cpu was idle: this one gives way now, not at its tick
    const uint32_t cpu = SMP::CpuIndex();
    if (cpu < SMP_MAX_CPUS && g_rt_want[cpu] && !rt_class(cur)) {
        SaveUserFrame(cur, frame, 4);
        if (ScheduleNextUser(frame)) { FixupGsAfterIsrSwitch(); return true; }
    }
    return false;
}

void Scheduler::ApTimerPreempt(InterruptFrame* frame) {
    if (g_wakelat && frame) {
        uint32_t wc = SMP::CpuIndex();
        if (wc < SMP_MAX_CPUS) {
            g_wl_cpu[wc].last_rip = frame->rip;
            g_wl_cpu[wc].last_cs = frame->cs;
            wl_note_tick(wc, (frame->cs & 3) == 3);   // tick + ring0 hold sample
        }
    }
    if (!frame || (frame->cs & 3) != 3) return;   // ring-3 user code only
    lsx::mm_from_ring3(1);
    Process* cur = GetCurrentProcess();
    if (!cur || !cur->is_user()) return;
    if (g_sched_v2 && ApUserIrqCheck(frame)) return;
    rt_charge(cur, SMP::CpuIndex());
    cur->cpu_ticks_total++;   // accounting only: an ap-run thread was charged nothing before (task manager cpu%)
    // ring-3 only, so this ap holds no kernel lock here -> it is safe to run the
    // futex heal + deferred-wake promotion (same safety argument as the bsp's
    // kls_timer_preempt). doing it on the ap is what keeps AP-parked render/rayon
    // threads live when the bsp main thread is itself blocked.
    if (g_ap_futex_maint) g_ap_futex_maint();   // linux futex repoll/timeout sweep
    PromoteDeferredWakes();                      // sleep_ticks -> Ready
    // cgroup cpu.max: charge the interrupted user thread one lapic-timer
    // period (~1ms) of bandwidth. a throttled thread goes back to Ready below
    // and the pick loops skip it until its cgroup pool refills. cgroup_id is 0
    // for everything but kinit service units, so this is one load normally.
    //
    if (cur->cgroup_id) cgroup_charge_cpu(cur, 1000);
    // save the interrupted thread's full state, then switch to the next runnable
    // user thread for this cpu. ScheduleNextUser rewrites *frame in place; the
    // ISR's iretq resumes whatever it picks. the threads of one process share cr3,
    // so no address-space switch is needed.
    SaveUserFrame(cur, frame, 4);   // site 4 = ap preempt
    if (ScheduleNextUser(frame)) {
        // isr path (no swapgs on iret): fix up gs so the resumed thread's user
        // gs is active and KERNEL_GS_BASE holds the per-cpu ptr.
        FixupGsAfterIsrSwitch();
    } else {
        // staying on the same thread: reload cr3 anyway so a stale translation
        // (a sibling's munmap/madvise on another core that raced the shootdown
        // ipi) is bounded to one timer period, not forever.
        uint64_t c3;
        __asm__ __volatile__("mov %%cr3, %0" : "=r"(c3));
        __asm__ __volatile__("mov %0, %%cr3" : : "r"(c3) : "memory");
    }
}

// bsp-starve heartbeat (see Schedule). volatile: read from the timer isr.
static volatile uint64_t g_last_schedule_ms = 0;
uint64_t Scheduler::LastScheduleMs() { return g_last_schedule_ms; }

// does anyone else still use this address space? if in doubt, yes: a wrong yes leaks one, a
// wrong no hands out memory that another core still walks.
bool Scheduler::AsRunningOnOtherCpu(uint64_t as, Process* self) {
    if (!as) return false;
    uint32_t me = SMP::CpuIndex();
    for (uint32_t ci = 0; ci < SMP::CpuCount(); ci++) {
        if (ci == me) continue;
        Process* c = cpu_current(SMP::ByIndex(ci));
        if (c && c != self && c->address_space == as) return true;
    }
    return false;
}

// a cpu that takes the next task names it as current first and loads its cr3 a moment later: in
// between it still runs on the tables of the last one. they were freed then, and the next timer
// interrupt found no apic behind them
static bool root_on_other_cpu(uint64_t as) {
    const uint32_t me = SMP::CpuIndex();
    for (uint32_t ci = 0; ci < SMP::CpuCount(); ci++)
        if (ci != me && KernelVMM::CpuMayRun(ci, as)) return true;
    return false;
}

static bool as_live_elsewhere(Process* proc) {
    if (!proc || !proc->address_space) return false;
    uint64_t as = proc->address_space;
    // that moment passes, waiting for it costs less than the retry ring
    for (int i = 0; i < 2000 && root_on_other_cpu(as); i++) __builtin_ia32_pause();
    if (root_on_other_cpu(as)) return true;
    uint32_t me = SMP::CpuIndex();
    for (uint32_t ci = 0; ci < SMP::CpuCount(); ci++) {
        PerCpu* pc = SMP::ByIndex(ci);
        Process* c = cpu_current(pc);   // read the cpu's current task once.
        if (!c) continue;
        // any task of this address space live on another cpu blocks the
        // destroy - INCLUDING proc itself still current on a different cpu
        // (mid-exit pre-iretq, its cr3 loaded there). only this cpu's own
        // ownership of proc is fine (the self-reap path switches to the
        // kernel root before destroying).
        if (c == proc) {
            if (ci != me) return true;
            continue;
        }
        if (c->address_space == as) return true;
    }
    bool live = false;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    for (Process* p = Scheduler::ready_queue; p; p = p->next) {
        if (p == proc || p->reaped || !p->is_user()) continue;
        if (p->state == Process_Terminated) continue;
        if (p->address_space == as) { live = true; break; }
    }
    g_sched_lock.UnlockIrqRestore(f);
    return live;
}

// frees page tables under the lock that guards them. if this cpu already holds the lock of
// another address space it can't take this one, so the free has to wait for a later try.
static bool destroy_as_deferred(uint64_t as) {
    return as && lsx::mm_locks_on() && lsx::mm_second_stripe_held(as);
}

static void destroy_as_serialized(uint64_t as) {
    if (!as) return;
    bool dmmh = lsx::mm_lock_as(as);
    bool kheld = false;
    // kls fallback only in the mm-revert mode (mm_locks_on() false); the
    // second-stripe refusal was filtered out by destroy_as_deferred.
    if (!dmmh && !lsx::mm_locks_on()) { kls_lock(); kheld = true; }
    KernelVMM::DestroyAddressSpace(as);
    if (kheld) kls_unlock();
    else if (dmmh) lsx::mm_unlock_as(as);
}

bool Scheduler::AddressSpaceLiveElsewhere(uint64_t as, Process* exclude) {
    if (!as) return false;
    if (root_on_other_cpu(as)) return true;
    for (uint32_t ci = 0; ci < SMP::CpuCount(); ci++) {
        PerCpu* pc = SMP::ByIndex(ci);
        Process* c = cpu_current(pc);
        if (c && c != exclude && c->address_space == as) return true;
    }
    bool live = false;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    for (Process* p = Scheduler::ready_queue; p; p = p->next) {
        if (p == exclude || p->reaped || !p->is_user()) continue;
        if (p->state == Process_Terminated) continue;
        if (p->address_space == as) { live = true; break; }
    }
    g_sched_lock.UnlockIrqRestore(f);
    return live;
}

// right after an exit the cpu still stands on the dead task's stack. the task waits here
// and is freed once no cpu uses it anymore.
extern Process* g_donor;   // defined with the donation code below
static Spinlock g_free_later_lock;
// the ring holds 4096 entries and frees 256 per heartbeat, enough for sustained churn
// without a full ring leaking a struct (512 entries once leaked 5877 structs, 1.8 GB,
// in 115 s). kurono.freelater=512 restores that 512-entry cap.
constexpr int FREE_LATER_CAP = 4096;
static int      g_free_later_cap = FREE_LATER_CAP;
static int      g_free_later_batch = 256;
void Scheduler::SetFreeLaterSmall(bool on) { g_free_later_cap = on ? 512 : FREE_LATER_CAP; g_free_later_batch = on ? 64 : 256; }
static Process* g_free_later[FREE_LATER_CAP];
static uint64_t g_free_later_ms[FREE_LATER_CAP];
static int      g_free_later_n = 0;
static volatile uint64_t g_free_later_done = 0, g_free_later_leaked = 0;
// a reaped struct is kept at least this long: a group kill that snapshotted it
// (CollectAddressSpaceGroup) before it was reaped is done marking within milliseconds,
// so the age rules out a killer still writing into it on top of the reaped-claim checks.
constexpr uint64_t FREE_LATER_MIN_AGE_MS = 2000;

// address spaces that were still in use when their program died. tried again until they are
// free. after a while it gives up and leaks one, better than freeing it too early.
struct AsRetry { Process* p; uint64_t as; uint64_t deadline_ms; uint8_t active; };
constexpr int AS_RETRY_CAP = 64;
constexpr uint64_t AS_RETRY_MS = 5000;
static AsRetry  g_as_retry[AS_RETRY_CAP];
static int      g_as_retry_n = 0;
static Spinlock g_as_retry_lock;
static volatile uint64_t g_as_retry_done = 0, g_as_retry_giveup = 0;

// kurono.asguard.retry=0: the old log-and-leak
static bool as_retry_boot_off() {
    const char* s = Kos::Cmdline();
    const char* tok = "kurono.asguard.retry=0";
    if (!s) return false;
    size_t n = 0; while (tok[n]) n++;
    for (const char* p = s; *p; p++) {
        if (p != s && p[-1] != ' ') continue;
        size_t i = 0; while (i < n && p[i] == tok[i]) i++;
        if (i == n && (p[n] == 0 || p[n] == ' ')) return true;
    }
    return false;
}
static bool as_retry_enabled() {
    static int s_enabled = -1;
    if (s_enabled < 0) s_enabled = as_retry_boot_off() ? 0 : 1;
    return s_enabled != 0;
}
static void as_retry_register_once() {
    static bool done = false;
    if (done) return;
    done = true;
    LockCheck::Register(&g_as_retry_lock, LockCheck::RANK_LEAF, "asretry");
}

static bool as_retry_pending(Process* p) {
    if (!p) return false;
    as_retry_register_once();
    bool found = false;
    uint64_t f; g_as_retry_lock.LockIrqSave(&f);
    for (int i = 0; i < g_as_retry_n; i++)
        if (g_as_retry[i].active && g_as_retry[i].p == p) { found = true; break; }
    g_as_retry_lock.UnlockIrqRestore(f);
    return found;
}

// returns true when the AS is now owned by the retry queue (the caller must
// keep the Process struct alive); false means "leak it as before".
static bool as_retry_push(Process* p) {
    if (!p || !p->address_space || !as_retry_enabled()) return false;
    as_retry_register_once();
    AsRetry e;
    e.p = p; e.as = p->address_space;
    e.deadline_ms = Scheduler::NowMs() + AS_RETRY_MS;
    e.active = 1;
    bool ok = false;
    uint64_t f; g_as_retry_lock.LockIrqSave(&f);
    for (int i = 0; i < g_as_retry_n; i++)
        if (g_as_retry[i].active && g_as_retry[i].p == p) { ok = true; break; }
    if (!ok && g_as_retry_n < AS_RETRY_CAP) { g_as_retry[g_as_retry_n++] = e; ok = true; }
    g_as_retry_lock.UnlockIrqRestore(f);
    if (ok) {
        SerialLogger::Log("[asguard] retry queued pid=");
        SerialLogger::LogDec((int)p->pid);
        SerialLogger::Log("\r\n");
    }
    return ok;
}

// heartbeat, single consumer, no lock held across the tests.
static void as_retry_drain() {
    if (g_as_retry_n == 0) return;
    AsRetry cand[AS_RETRY_CAP];
    int nc = 0;
    uint64_t now = Scheduler::NowMs();
    {
        uint64_t f; g_as_retry_lock.LockIrqSave(&f);
        for (int i = 0; i < g_as_retry_n; i++)
            if (g_as_retry[i].active) cand[nc++] = g_as_retry[i];
        g_as_retry_lock.UnlockIrqRestore(f);
    }
    if (!nc) return;
    Process* done_p[AS_RETRY_CAP];
    uint64_t done_as[AS_RETRY_CAP];
    int nd = 0, leaked = 0, freed = 0;
    for (int i = 0; i < nc; i++) {
        Process* p  = cand[i].p;
        uint64_t as = cand[i].as;
        bool finished = false;
        if (!p || p->address_space != as) {
            finished = true;   // resolved (or recycled) by another path
        } else if (now >= cand[i].deadline_ms) {
            finished = true; leaked++;
            SerialLogger::Log("[asguard] retry give-up pid=");
            SerialLogger::LogDec((int)p->pid);
            SerialLogger::Log("\r\n");
        } else if (!as_live_elsewhere(p) && !destroy_as_deferred(as)) {
            // drop the AS name BEFORE the tables go, so a stale reader (census,
            // a linux record not yet reaped) cannot load the freed root.
            __atomic_store_n(&p->address_space.v, (uint64_t)0, __ATOMIC_RELEASE);
            // page-table writer: mm when elided, kls in the mm-revert mode; the
            // release store above lets a kls-free user-memory walk revalidate
            // after it takes the same serializer and back out.
            destroy_as_serialized(as);
            LdKurono::ReleaseProcess(p);   // outside the page-table span: ld rank is not mm
            finished = true; freed++;
        }
        if (finished) {
            done_p[nd] = p; done_as[nd] = as; nd++;
        }
    }
    if (!nd) return;
    {
        uint64_t f; g_as_retry_lock.LockIrqSave(&f);
        int w = 0;
        for (int i = 0; i < g_as_retry_n; i++) {
            bool drop = false;
            for (int k = 0; k < nd && !drop; k++)
                if (g_as_retry[i].p == done_p[k] && g_as_retry[i].as == done_as[k]) drop = true;
            if (drop) continue;
            g_as_retry[w++] = g_as_retry[i];
        }
        g_as_retry_n = w;
        g_as_retry_lock.UnlockIrqRestore(f);
    }
    if (freed)  __atomic_add_fetch(&g_as_retry_done, (uint64_t)freed, __ATOMIC_RELAXED);
    if (leaked) __atomic_add_fetch(&g_as_retry_giveup, (uint64_t)leaked, __ATOMIC_RELAXED);
}

static bool in_release_slot(const Process* p) {
    for (uint32_t c = 0; c < SMP_MAX_CPUS; c++)
        if (g_release_pending[c][0] == p || g_release_pending[c][1] == p) return true;
    return false;
}

// kurono.freelater.stale=0 turns the stale-on_cpu release off (see task_freeable).
static bool g_freelater_stale = true;
static bool g_freelater_stale_read = false;
static bool freelater_stale_on() {
    if (!g_freelater_stale_read) {
        g_freelater_stale_read = true;
        const char* s = Kos::Cmdline();
        const char* tok = "kurono.freelater.stale=0";
        size_t n = 0; while (tok[n]) n++;
        for (const char* q = s ? s : ""; *q; q++) {
            if (q != s && q[-1] != ' ') continue;
            size_t i = 0; while (i < n && q[i] == tok[i]) i++;
            if (i == n && (q[n] == 0 || q[n] == ' ')) { g_freelater_stale = false; break; }
        }
    }
    return g_freelater_stale;
}
// a Terminated task whose on_cpu is still 1 this long after queueing is already off
// every cpu, since the hand-off store takes microseconds. without this, a child leader
// that parked into idle dispatch from exit pins its struct and kernel stack for good.
constexpr uint64_t FREE_LATER_STALE_ONCPU_MS = 30000;

static bool task_quiet_everywhere(Process* p, bool stale_on_cpu = false) {
    // old mode: an exited task is never switched away through the normal hand-off, so its
    // on_cpu stays 1 forever there; the cpu-current / kernel-rsp / own-rsp checks below
    // plus the ring's minimum age are the proof it is off every cpu.
    if (g_sched_v2 && !stale_on_cpu && __atomic_load_n(&p->on_cpu, __ATOMIC_ACQUIRE)) return false;
    if (Scheduler::current_process == p || p == g_donor) return false;
    // the schedrel=0 a/b arm publishes on_cpu early: the release slot is then the
    // only proof a cpu has left the stack.
    if (in_release_slot(p)) return false;
    uint64_t top = p->kernel_stack_top;
    uint64_t kbase = top ? top - KERNEL_STACK_BYTES : 0;
    for (uint32_t ci = 0; ci < SMP::CpuCount(); ci++) {
        PerCpu* pc = SMP::ByIndex(ci);
        if (!pc) continue;
        if (cpu_current(pc) == p) return false;
        // an ap keeps the last task's stack as rsp0 / gs:8 until its dispatch
        // loop (or the next task) replaces it.
        if (top && pc->kernel_rsp > kbase && pc->kernel_rsp <= top) return false;
    }
    if (top) {
        uint64_t rsp; __asm__ __volatile__("mov %%rsp, %0" : "=r"(rsp));
        if (rsp > kbase && rsp <= top) return false;
    }
    return true;
}

static void (*g_task_free_hook)(Process*) = nullptr;
static bool (*g_task_ref_hook)(Process*) = nullptr;
void Scheduler::SetTaskFreeHook(void (*fn)(Process*), bool (*referenced)(Process*)) {
    g_task_free_hook = fn;
    g_task_ref_hook = referenced;
}
static bool task_freeable(Process* p, bool stale_on_cpu = false) {
    return task_quiet_everywhere(p, stale_on_cpu) && !as_retry_pending(p) &&
           !(g_task_ref_hook && g_task_ref_hook(p));
}

// runs from the heartbeat only, with no lock held.
static void free_task_memory(Process* p) {
    // the linux layer drops its raw pointers first: futex waiter slots of a
    // killed task, its poll registration, signal group, file locks, vfork links.
    if (g_task_free_hook) g_task_free_hook(p);
    // per-cpu scheduler pointers, under the scheduler lock: the picker reads
    // g_wake_next under it and dereferences what it loads.
    {
        uint64_t f; g_sched_lock.LockIrqSave(&f);
        for (uint32_t wi = 0; wi < SMP_MAX_CPUS; wi++) {
            if (g_wake_next[wi] == p) g_wake_next[wi] = nullptr;
            for (int k = 0; k < 2; k++) {
                Process* expect = p;
                __atomic_compare_exchange_n(&g_release_pending[wi][k], &expect, (Process*)nullptr,
                                            false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
            }
        }
        g_sched_lock.UnlockIrqRestore(f);
    }
    if (p->kernel_stack_top) {
        uint64_t kbase = p->kernel_stack_top - KERNEL_STACK_BYTES;
        p->kernel_stack_top = 0;
        PMM::FreeBytes((void*)(uintptr_t)kbase, KERNEL_STACK_BYTES);
    }
    KernelHeap::Free(p);
    __atomic_add_fetch(&g_free_later_done, 1u, __ATOMIC_RELAXED);
}

// memcensus: why the structs left in the free-later ring are not freed. out = { ring entries,
// older than the min age, not quiet on every cpu, address-space retry pending, linux layer
// still holds a ref }. read-only, takes the ring lock only to copy the pointers. a struct counted
// in none of the last three but old is waiting for the next heartbeat drain batch.
extern "C" void sched_freelater_blocked(int* out) {
    static Process* snap[FREE_LATER_CAP];
    int n = 0; uint64_t now = Scheduler::NowMs();
    int old = 0, nq = 0, ar = 0, rf = 0, b_on = 0, b_cur = 0, b_rel = 0, b_cpu = 0, b_rsp = 0, b_none = 0;
    {
        uint64_t f; g_free_later_lock.LockIrqSave(&f);
        n = g_free_later_n;
        for (int i = 0; i < n; i++) snap[i] = g_free_later[i];
        for (int i = 0; i < n; i++) if (now - g_free_later_ms[i] >= FREE_LATER_MIN_AGE_MS) old++;
        g_free_later_lock.UnlockIrqRestore(f);
    }
    for (int i = 0; i < n; i++) {
        if (!task_quiet_everywhere(snap[i])) {
            nq++;
            // which clause of task_quiet_everywhere holds it (first match, same order)
            Process* q = snap[i];
            if (g_sched_v2 && __atomic_load_n(&q->on_cpu, __ATOMIC_ACQUIRE)) {
                b_on++;
                static int s_shown = 0;   // identify the first few
                if (s_shown < 12) {
                    s_shown++;
                    SerialLogger::Log("[freelater] stuck pid="); SerialLogger::LogDec((int)q->pid);
                    SerialLogger::Log(" name="); SerialLogger::Log(q->name);
                    SerialLogger::Log(" thread="); SerialLogger::LogDec(q->is_thread() ? 1 : 0);
                    SerialLogger::Log(" flags=0x"); SerialLogger::LogHex((uint32_t)q->flags);
                    SerialLogger::Log(" state="); SerialLogger::LogDec((int)q->state);
                    SerialLogger::Log(" lastcpu="); SerialLogger::LogDec((int)q->last_run_cpu);
                    SerialLogger::Log(" exit="); SerialLogger::LogDec((int)q->exit_code);
                    SerialLogger::Log("\r\n");
                }
            }
            else if (Scheduler::current_process == q || q == g_donor) b_cur++;
            else if (in_release_slot(q)) b_rel++;
            else {
                bool hit = false;
                uint64_t top = q->kernel_stack_top, kbase = top ? top - KERNEL_STACK_BYTES : 0;
                for (uint32_t ci = 0; ci < SMP::CpuCount() && !hit; ci++) {
                    PerCpu* pc = SMP::ByIndex(ci);
                    if (!pc) continue;
                    if (cpu_current(pc) == q) { b_cpu++; hit = true; }
                    else if (top && pc->kernel_rsp > kbase && pc->kernel_rsp <= top) { b_rsp++; hit = true; }
                }
                if (!hit) b_none++;
            }
        }
        if (as_retry_pending(snap[i])) ar++;
        if (g_task_ref_hook && g_task_ref_hook(snap[i])) rf++;
    }
    out[0] = n; out[1] = old; out[2] = nq; out[3] = ar; out[4] = rf;
    out[5] = b_on; out[6] = b_cur; out[7] = b_rel; out[8] = b_cpu; out[9] = b_rsp; out[10] = b_none;
}

void Scheduler::ReapStats(uint64_t* freed, int* pending, uint64_t* leaked) {
    if (freed) *freed = g_free_later_done;
    if (pending) *pending = g_free_later_n;
    if (leaked) *leaked = g_free_later_leaked;
}

static void free_later_push(Process* p) {
    uint64_t now = Scheduler::NowMs();
    uint64_t f; g_free_later_lock.LockIrqSave(&f);
    bool ok = g_free_later_n < g_free_later_cap;
    if (ok) { g_free_later_ms[g_free_later_n] = now; g_free_later[g_free_later_n++] = p; }
    g_free_later_lock.UnlockIrqRestore(f);
    if (!ok) __atomic_add_fetch(&g_free_later_leaked, 1u, __ATOMIC_RELAXED);   // ring full: old leak
}

// heartbeat drain: copy the old-enough entries out under the lock, test them
// with no lock held, free the ones that are quiet. the heartbeat is the only
// consumer, so an entry seen here cannot disappear meanwhile.
static void free_later_drain() {
    static Process* cand[FREE_LATER_CAP];
    static uint64_t cand_age[FREE_LATER_CAP];
    int nc = 0;
    uint64_t now = Scheduler::NowMs();
    {
        uint64_t f; g_free_later_lock.LockIrqSave(&f);
        for (int i = 0; i < g_free_later_n; i++)
            if (now - g_free_later_ms[i] >= FREE_LATER_MIN_AGE_MS) { cand_age[nc] = now - g_free_later_ms[i]; cand[nc++] = g_free_later[i]; }
        g_free_later_lock.UnlockIrqRestore(f);
    }
    // pick the freeable ones with no lock held, then take them all out of the ring in one
    // locked pass. A rescan for every entry would cost batch times ring steps, about 1M
    // with interrupts off at 256 by 4096, so the pass runs once. Then free them.
    static Process* go[FREE_LATER_CAP];
    int ng = 0;
    for (int k = 0; k < nc && ng < g_free_later_batch; k++)
        if (task_freeable(cand[k], cand_age[k] >= FREE_LATER_STALE_ONCPU_MS &&
                                   cand[k]->state == Process_Terminated && freelater_stale_on()))
            go[ng++] = cand[k];
    if (!ng) return;
    // sort by pointer (insertion sort, at most 256) for the binary search below
    for (int a = 1; a < ng; a++) {
        Process* v = go[a]; int b = a - 1;
        while (b >= 0 && (uintptr_t)go[b] > (uintptr_t)v) { go[b + 1] = go[b]; b--; }
        go[b + 1] = v;
    }
    auto in_go = [&](Process* p) {
        int lo = 0, hi = ng - 1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            if (go[mid] == p) return true;
            if ((uintptr_t)go[mid] < (uintptr_t)p) lo = mid + 1; else hi = mid - 1;
        }
        return false;
    };
    {
        uint64_t f; g_free_later_lock.LockIrqSave(&f);
        int w = 0;
        for (int i = 0; i < g_free_later_n; i++) {
            if (in_go(g_free_later[i])) continue;
            g_free_later[w] = g_free_later[i];
            g_free_later_ms[w] = g_free_later_ms[i];
            w++;
        }
        g_free_later_n = w;
        g_free_later_lock.UnlockIrqRestore(f);
    }
    for (int k = 0; k < ng; k++) free_task_memory(go[k]);
}

void Scheduler::ReapProcess(Process* proc) {
    if (!proc || proc->reaped || proc->state != Process_Terminated) return;
    DestroyProcess(proc);
}

void Scheduler::DestroyProcess(Process* proc) {
    // claim the reap atomically (0 to 3 while it is being destroyed, 1 when done). Two
    // reapers, RetireExitedThread on one cpu and a waitpid ReapProcess on another, could
    // both pass a plain `reaped == 0` test and push the same struct to free-later twice.
    // A queued group member (reaped 2) stays with the deferred reaper.
    if (!proc) return;
    {
        uint8_t z = 0;
        if (!__atomic_compare_exchange_n(&proc->reaped, &z, (uint8_t)3, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    }

    sched_log_process_event(proc, "destroyed", proc->is_user() ? "native user task released" : "native kernel task released");

    hal_pid_cpu_forget(proc->pid);   // a recycled pid must not inherit this task's cpu time

    remove_from_ready_queue(proc);

    // a dying thread gives the threads it made to its own parent. an orphan would look for memory
    // regions in its own empty table, and firefox crashed on that.
    detach_from_family(proc);   // one tree lock hold for the whole detach.

    if (current_process == proc) current_process = nullptr;

    // is somebody still using this task's stack? either we are in its own exit call, or another cpu
    // is just leaving it.
    bool ctx_live = false;
    {
        uint64_t rsp_now;
        __asm__ __volatile__("mov %%rsp, %0" : "=r"(rsp_now));
        uint64_t kbase = proc->kernel_stack_top - KERNEL_STACK_BYTES;
        if (proc->kernel_stack_top &&
            rsp_now >= kbase && rsp_now < proc->kernel_stack_top) ctx_live = true;
        if (current_process == proc) ctx_live = true;
        // sched=2: on_cpu stays 1 until the last cpu that ran proc is off its
        // kernel stack (FinishSwitch). a waitpid reap on another cpu used to
        // free that stack while the exiting cpu still unwound on it.
        if (g_sched_v2 && proc->is_user() &&
            __atomic_load_n(&proc->on_cpu, __ATOMIC_ACQUIRE) != 0) ctx_live = true;
        for (uint32_t ci = 0; ci < SMP::CpuCount(); ci++) {
            PerCpu* pc = SMP::ByIndex(ci);
            if (cpu_current(pc) == proc) ctx_live = true;
        }
    }

    if (proc->is_user()) {
        // threads share the address space, only its owner may free it. and not while another thread
        // could still run in it.
        if (proc->address_space && !proc->is_thread()) {
            uint64_t as = proc->address_space;
            // self reap: sys_exit, wake_waiting_parent and ReapProcess run on the dying task's own
            // cpu. This cpu's cr3 is still the address space about to be destroyed. A kernel tlb
            // miss before HandleProcessExit switches to the kernel address space would walk freed
            // tables, so switch to the kernel root first.
            {
                uint64_t cur3;
                __asm__ __volatile__("mov %%cr3, %0" : "=r"(cur3));
                if (cur3 == as) SMP::LoadKernelCr3();
            }
            if (!as_live_elsewhere(proc) && !destroy_as_deferred(as)) {
                // clear before the free so a kls-free user-memory walk (wait
                // status, ctid/tid) revalidates inside its serializer and backs
                // out; then mm when elided, kls in the mm-revert mode.
                __atomic_store_n(&proc->address_space.v, (uint64_t)0, __ATOMIC_RELEASE);
                destroy_as_serialized(as);
                LdKurono::ReleaseProcess(proc);   // its loader slot + lib images, outside the page-table span
            } else if (!as_retry_push(proc)) {
                SerialLogger::Log("[asguard] leak: as still live elsewhere pid=");
                SerialLogger::LogDec((int)proc->pid);
                SerialLogger::Log("\r\n");
            }
        }
        if (proc->kernel_stack_top && !ctx_live && !g_sched_v2) {
            // never free the kernel stack a cpu is still EXECUTING ON (a thread
            // reaped from inside its own exit syscall, or a cross-cpu reap racing
            // the exiting cpu's unwind): with smp another core reuses + zeroes
            // the frames immediately, smashing the live exit path under its
            // feet. leak it instead - rare, and only 64k.
            uint64_t kbase = proc->kernel_stack_top - KERNEL_STACK_BYTES;
            PMM::FreeBytes((void*)(uintptr_t)kbase, KERNEL_STACK_BYTES);
            proc->kernel_stack_top = 0;   // the struct may wait in the free-later ring, which frees a stack that is still set
        }
    }

    proc->reaped = 1;
    proc->state  = Process_Terminated;
    live_release();   // free a live-task slot
    // a wake-next slot may still hold this proc after an idle ap stashed it and never picked
    // it. clear every match before the free, or the fast path derefs recycled heap (the
    // documented rip=0x3 seed).
    for (uint32_t wi = 0; wi < SMP_MAX_CPUS; wi++)
        if (g_wake_next[wi] == proc) g_wake_next[wi] = nullptr;
    // freeing the struct while a cpu still unwinds on it hands the heap a block
    // that gets recycled instantly (path buffers were observed landing in it) -
    // the cpu then iretq's through ascii garbage (#UD/#GP with string-data
    // registers). leak it in the live cases, same tradeoff as the stack.
    if (g_sched_v2 && proc->is_user()) {
        // sched=2: stack + struct are never leaked any more. they go through
        // the free-later ring: freed on the heartbeat, with no lock held, once
        // quiet on every cpu and past the minimum age.
        (void)ctx_live;
        free_later_push(proc);
        return;
    }
    // still in use, so it goes to the ring that frees things later. it also has to stay while its
    // address space waits for another try.
    if (ctx_live || as_retry_pending(proc)) { free_later_push(proc); return; }
    if (!ctx_live) KernelHeap::Free(proc);
}

// ends a program with all its threads. mark all of them dead, wait until no cpu runs one, mark
// them again, and only then free the memory. the structs go later, others may still point at
// them.

// frees one thread of a dead group, but not its struct. reaped: 1 = done, 2 = waiting in the
// list, only the list may free it.
// the task that lent its time to the kernel, see DonateToKernelProcs. needed further down.
Process* g_donor          = nullptr;
uint64_t g_donor_until_ms = 0;

static void reap_group_member(Process* m) {
    if (!m) return;
    // claim it (0 or 2 -> 3): a DestroyProcess already running on it (3) or done (1)
    // owns it.
    {
        uint8_t cur = __atomic_load_n(&m->reaped, __ATOMIC_ACQUIRE);
        for (;;) {
            if (cur == 1 || cur == 3) return;
            if (__atomic_compare_exchange_n(&m->reaped, &cur, (uint8_t)3, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) break;
        }
    }
    sched_log_process_event(m, "killed", "thread-group kill (task manager)");
    remove_from_ready_queue(m);
    detach_from_family(m);   // see DestroyProcess
    // not this stack: the task lent its time to the kernel and comes back to it.
    if (m->kernel_stack_top && m != g_donor) {
        uint64_t kbase = m->kernel_stack_top - KERNEL_STACK_BYTES;
        PMM::FreeBytes((void*)(uintptr_t)kbase, KERNEL_STACK_BYTES);
        m->kernel_stack_top = 0;
    }
    bool as_retry_owned = false;
    if (m->address_space && !m->is_thread()) {
        uint64_t as = m->address_space;
        // same straggler guard as DestroyProcess: the quiesce wait can time out
        // (kr==2 give-up) with a member still resumable - retry later, never
        // free live page tables.
        if (!as_live_elsewhere(m) && !destroy_as_deferred(as)) {
            // clear before the free so a kls-free user-memory walk revalidates
            // and backs out; mm when elided, kls in the mm-revert mode.
            __atomic_store_n(&m->address_space.v, (uint64_t)0, __ATOMIC_RELEASE);
            destroy_as_serialized(as);
            LdKurono::ReleaseProcess(m);   // its loader slot + lib images, outside the page-table span
        } else if (as_retry_push(m)) {
            as_retry_owned = true;   // the retry needs the AS field
        } else {
            SerialLogger::Log("[asguard] group-reap leak: as live elsewhere pid=");
            SerialLogger::LogDec((int)m->pid);
            SerialLogger::Log("\r\n");
        }
    }
    if (!as_retry_owned) m->address_space = 0;
    m->reaped = 1;
    m->state  = Process_Terminated;
    live_release();
    // the ring frees the struct once nobody can reach it anymore.
    if ((m->is_user() || as_retry_pending(m)) && m != g_donor) free_later_push(m);
}

int Scheduler::CollectAddressSpaceGroup(uint32_t pid, Process** out, int max) {
    if (!out || max <= 0) return 0;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    Process* leader = nullptr;
    for (Process* p = ready_queue; p; p = p->next) {
        if (p->pid == pid && !p->reaped) { leader = p; break; }
    }
    int n = 0;
    if (leader && leader->is_user() && leader->address_space) {
        uint64_t as = leader->address_space;
        for (Process* p = ready_queue; p && n < max; p = p->next) {
            if (!p->is_user() || p->reaped) continue;
            if (p->address_space != as) continue;
            // under sched=2 an exited thread is already dead and belongs to the retire and reap
            // path, which may free it. A kill must not keep a pointer to it.
            if (g_sched_v2 && p->is_thread() && p->state == Process_Terminated) continue;
            out[n++] = p;
        }
    }
    g_sched_lock.UnlockIrqRestore(f);
    Limits::Used(Limits::GROUP, (uint32_t)n);
    if (n >= max) Limits::Full(Limits::GROUP);   // some threads are left out
    return n;
}

// the group kill looks its leader up by pid in ready_queue, but a crashed leader
// was already marked exited and dequeued, so callers holding only the dead
// leader find the surviving threads through the address space instead.
uint32_t Scheduler::FindLivePidInAddressSpace(uint64_t as) {
    if (!as) return 0;
    uint32_t pid = 0;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    for (Process* p = ready_queue; p; p = p->next) {
        if (p->is_user() && !p->reaped && p->address_space == as) { pid = p->pid; break; }
    }
    g_sched_lock.UnlockIrqRestore(f);
    return pid;
}

int Scheduler::CollectAddressSpacePids(uint32_t pid, uint32_t* out, int max) {
    // identity-only variant: pids are copied out while the lock is held, so the
    // caller never dereferences a Process* a concurrent DestroyProcess may have
    // heap-freed the instant the lock dropped.
    if (!out || max <= 0) return 0;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    Process* leader = nullptr;
    for (Process* p = ready_queue; p; p = p->next) {
        if (p->pid == pid && !p->reaped) { leader = p; break; }
    }
    int n = 0;
    if (leader && leader->is_user() && leader->address_space) {
        uint64_t as = leader->address_space;
        for (Process* p = ready_queue; p && n < max; p = p->next) {
            if (!p->is_user() || p->reaped) continue;
            if (p->address_space != as) continue;
            out[n++] = p->pid;
        }
    }
    g_sched_lock.UnlockIrqRestore(f);
    return n;
}

// groups that wait to be freed. the killer can't wait for them itself, because it holds the lock
// their threads need to get out. a kernel task empties this list.
// 256 threads, because firefox uses more than 64 on a big machine.
struct DeferredReap { Process* members[256]; int n; uint32_t attempts; bool active; };
static DeferredReap g_deferred_reaps[8];
static Spinlock g_reap_lock;

void Scheduler::QueueDeferredReap(Process** members, int n) {
    if (!members || n <= 0) return;
    if (n > 256) n = 256;
    uint64_t f; g_reap_lock.LockIrqSave(&f);
    for (int e = 0; e < 8; e++) {
        DeferredReap* r = &g_deferred_reaps[e];
        if (r->active) continue;
        int kept = 0;
        for (int i = 0; i < n; i++) {
            if (!members[i]) continue;
            // mark it as waiting, so that waitpid doesn't free it while this list still points at it.
            // one that somebody else already claimed is left out.
            uint8_t z = 0;
            if (!__atomic_compare_exchange_n(&members[i]->reaped, &z, (uint8_t)2, false,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                continue;
            r->members[kept++] = members[i];
        }
        if (kept == 0) { g_reap_lock.UnlockIrqRestore(f); return; }
        r->n = kept;
        r->attempts = 0;
        r->active = true;
        g_reap_lock.UnlockIrqRestore(f);
        return;
    }
    g_reap_lock.UnlockIrqRestore(f);
    // when the table is full, the members are already marked dead and dequeued, and the
    // records leak instead of blocking the caller.
    sched_log_process_event(members[0], "kill-group",
                            "deferred-reap table full - leaked group resources");
}

bool Scheduler::KillProcessGroupAsync(uint32_t pid, Process* skip, bool allow_self) {
    Process* members[256];
    int n = CollectAddressSpaceGroup(pid, members, 256);
    if (n <= 0) return false;
    Process* self = GetCurrentProcess();
    if (!skip && !allow_self) {   // allow_self: a fatal signal taken at this task's own ring-3 irq; refusing left it running while the parent freed its memory
        for (int i = 0; i < n; i++) {
            if (members[i] == self) return false;   // refuse killing our own group
        }
    }
    // compact out the exempted task (a fatal-signal self-exit: its own exit
    // syscall walks the normal teardown).
    int m = 0;
    for (int i = 0; i < n; i++) {
        if (members[i] != skip) members[m++] = members[i];
    }
    if (m <= 0) return false;
    for (int i = 0; i < m; i++) MarkProcessExited(members[i], -9);
    QueueDeferredReap(members, m);
    return true;
}

int Scheduler::KillProcessGroup(uint32_t pid) {
    Process* members[256];
    int n = CollectAddressSpaceGroup(pid, members, 256);
    if (n <= 0) return 0;

    Process* self = GetCurrentProcess();
    for (int i = 0; i < n; i++) {
        if (members[i] == self) return 0;   // refuse killing our own group
    }

    // under sched=2 the callers, such as the task manager, run inside a kernel proc's kls section.
    // Members mid syscall on the aps spin on that kls, so a quiesce sleep here could never finish, and
    // it stalled every syscall for 1.6 s. Mark the members dead instead and let the deferred reaper
    // free them once they are off every cpu.
    if (g_sched_v2) {
        for (int i = 0; i < n; i++) MarkProcessExited(members[i], -9);
        QueueDeferredReap(members, n);
        return 2;
    }

    // mark + drain, repeated: a member blocked in a futex when first marked
    // can re-store Blocked from its own kernel path and even get CAS-woken
    // back to Ready before it leaves the cpu, so re-mark until the whole
    // group reads Terminated while simultaneously off every cpu.
    bool quiesced = false;
    for (int attempt = 0; attempt < 4 && !quiesced; attempt++) {
        for (int i = 0; i < n; i++) MarkProcessExited(members[i], -9);

        uint64_t deadline = NowMs() + 400;
        while (NowMs() < deadline) {
            bool off = true;
            for (int i = 0; i < n && off; i++) {
                Process* m = members[i];
                if (m->on_cpu) off = false;
                if (m->state != Process_Terminated) off = false;
                if (current_process == m) off = false;   // bsp current is tracked separately
                for (uint32_t ci = 0; ci < SMP::CpuCount() && off; ci++) {
                    PerCpu* pc = SMP::ByIndex(ci);
                    if (cpu_current(pc) == m) off = false;
                }
            }
            if (off) { quiesced = true; break; }
            SleepMs(2);   // let the ap preempt ticks move the members off
        }
    }

    if (!quiesced) {
        // a core never let go - hand the group to the deferred reaper instead
        // of leaking it forever, and tell the caller (return 2) NOT to tear
        // per-process records down under a still-executing member.
        sched_log_process_event(members[0], "kill-group",
                                "drain timeout - deferred to reaper");
        QueueDeferredReap(members, n);
        return 2;
    }

    // reap threads first, the address-space owner last, so the shared space
    // is only torn down once nothing else in the group exists.
    for (int i = 0; i < n; i++) {
        if (members[i]->is_thread()) reap_group_member(members[i]);
    }
    for (int i = 0; i < n; i++) {
        if (!members[i]->is_thread()) reap_group_member(members[i]);
    }
    return 1;
}

void Scheduler::DrainDeferredReaps() {
    // single consumer: besides the scheduler kernel process, a waiting parent drains in
    // the old mode (see sys_waitpid), and the table walk below assumes one drainer.
    static volatile uint32_t s_draining = 0;
    if (__atomic_exchange_n(&s_draining, 1u, __ATOMIC_ACQUIRE)) return;
    drain_deferred_reaps_locked();
    __atomic_store_n(&s_draining, 0u, __ATOMIC_RELEASE);
}

void Scheduler::drain_deferred_reaps_locked() {
    as_retry_drain();     // resolve queued [asguard] address spaces first
    free_later_drain();   // both modes now: the old mode queues its live-context reaps too
    for (int e = 0; e < 8; e++) {
        Process* local[256];
        int n = 0;
        {
            // short bookkeeping hold only: copy the entry out. content is
            // stable outside the lock - this drain is the single consumer
            // (one kernel process), and the queue never reuses an active
            // slot. holding an irq-off lock across MarkProcessExited was a
            // multi-ms irq blackout (its RuntimeLog line appends to kvfs).
            uint64_t f; g_reap_lock.LockIrqSave(&f);
            DeferredReap* r = &g_deferred_reaps[e];
            if (!r->active) { g_reap_lock.UnlockIrqRestore(f); continue; }
            for (int i = 0; i < r->n; i++) local[i] = r->members[i];
            n = r->n;
            g_reap_lock.UnlockIrqRestore(f);
        }
        if (n <= 0) continue;
        // re-assert terminated: a member mid futex-block can re-store Blocked
        // from its own kernel path (same reason the sync path re-marks per
        // attempt).
        for (int i = 0; i < n; i++) {
            if (local[i] && local[i]->state != Process_Terminated)
                MarkProcessExited(local[i], -9);
        }
        bool off = true;
        for (int i = 0; i < n && off; i++) {
            Process* m = local[i];
            if (!m) continue;
            if (m->on_cpu) off = false;
            if (m->state != Process_Terminated) off = false;
            if (current_process == m) off = false;
            for (uint32_t ci = 0; ci < SMP::CpuCount() && off; ci++) {
                PerCpu* pc = SMP::ByIndex(ci);
                if (cpu_current(pc) == m) off = false;
            }
        }
        if (!off) {
            // not yet - retry on a later heartbeat; give up (leak, the old
            // behavior) only after ~5 minutes of a core never letting go. the
            // give-up log uses the LOCAL snapshot, not the (now reusable)
            // table slot.
            bool gave_up = false;
            {
                uint64_t f; g_reap_lock.LockIrqSave(&f);
                DeferredReap* r = &g_deferred_reaps[e];
                if (r->active && ++r->attempts > 6000) { r->active = false; gave_up = true; }
                g_reap_lock.UnlockIrqRestore(f);
            }
            if (gave_up)
                sched_log_process_event(local[0], "kill-group",
                                        "deferred reap gave up - leaked group resources");
            continue;
        }
        {
            uint64_t f; g_reap_lock.LockIrqSave(&f);
            g_deferred_reaps[e].active = false;
            g_reap_lock.UnlockIrqRestore(f);
        }
        // reap OUTSIDE the bookkeeping lock (address-space teardown + pmm frees
        // are long); threads first, the address-space owner last.
        for (int i = 0; i < n; i++) {
            if (local[i] && local[i]->is_thread()) reap_group_member(local[i]);
        }
        for (int i = 0; i < n; i++) {
            if (local[i] && !local[i]->is_thread()) reap_group_member(local[i]);
        }
    }
}

void Scheduler::Schedule() {
    // heartbeat for the bsp-starve detector (kls_timer_preempt): if this stamp
    // goes stale while ring-3 keeps ticking, a user thread is monopolizing the
    // bsp and the cooperative kernel (desktop, wayland, reaper) is starved.
    g_last_schedule_ms = Timer::GetRealMs64();
    // hold the cross-core scheduler lock for the whole pick: an application
    // processor may be removing a just-exited user thread from ready_queue at the
    // same time. SpinLockGuard does cli + lock and releases on every return path.
    //
    SpinLockGuard g(g_sched_lock);
    if (!ready_queue) return;

    if (current_process && current_process->state == Process_Running) {
        current_process->state = Process_Ready;
    }

    // CFS pick with interactivity bias: tasks recently woken by I/O get
    // a small effective-vruntime discount so they preempt CPU hogs.
    Process* best = nullptr;
    uint64_t best_eff = (uint64_t)-1;
    for (Process* p = ready_queue; p; p = p->next) {
        if (p->state != Process_Ready) continue;
        // Discount up to ~interactive_score * 65536 ticks of vruntime.
        uint64_t bias = (uint64_t)p->interactive_score << 16;
        uint64_t eff  = (p->vruntime > bias) ? (p->vruntime - bias) : 0;
        if (!best || eff < best_eff) { best = p; best_eff = eff; }
    }

    if (best) {
        current_process = best;
        current_process->state = Process_Running;
        if (current_process->is_user()) {
            HAL::SetKernelStack(current_process->kernel_stack_top);
        }
    } else if (current_process && current_process->state != Process_Running) {
        // nothing to run. current_process keeps pointing at the old task, so nobody trips over a null.
    }
}

void Scheduler::Sleep(uint32_t ticks) {
    if (__builtin_expect(g_lockcheck_on, 0)) LockCheck::OnBlock((uint64_t)__builtin_return_address(0));   // lockdep-lite
    if (current_process) {
        current_process->sleep_ticks = ticks;
        current_process->state = Process_Blocked;
        Schedule();
    }
}

void Scheduler::Tick() {
    static const uint32_t nice_weight[40] = {
        88761, 71755, 56483, 46273, 36291,
        29154, 23254, 18705, 14949, 11916,
         9548,  7620,  6100,  4904,  3906,
         3121,  2501,  1991,  1586,  1277,
         1024,   820,   655,   526,   423,
          335,   272,   215,   172,   137,
          110,    87,    70,    56,    45,
           36,    29,    23,    18,    15
    };
    bool need_resched = false;
    {
        IrqGuard g;
        Process* cur = current_process;
        if (cur && cur->state == Process_Running) {
            cur->cpu_ticks_total++;
            int n = cur->nice;
            if (n < -20) n = -20;
            if (n > 19) n = 19;
            uint32_t w = nice_weight[n + 20];
            cur->vruntime += (1024u * 1024u) / (w ? w : 1);

            // cgroup cpu.max: one cooperative tick approximates 1ms of cpu.
            // no-op for tasks outside a cgroup.
            if (cur->cgroup_id) cgroup_charge_cpu(cur, 1000);

            // Decay interactivity under sustained CPU burn.
            if (cur->interactive_score > 0 && (cur->cpu_ticks_total & 0x3) == 0) {
                cur->interactive_score--;
            }

            // Preemptive timeslice for the cooperative path too.
            if (cur->timeslice_ms_left == 0) {
                cur->timeslice_ms_left = PROCESS_TIMESLICE_MS[prio_tier_for_safe(cur)];
                need_resched = true;
            } else if (cur->timeslice_ms_left == 1) {
                cur->timeslice_ms_left = 0;
                need_resched = true;
            } else {
                cur->timeslice_ms_left--;
            }
        }

    }
    // runs from the kernel's main loop, so sleeping threads get checked even when no program is
    // running. without this firefox could wait forever.
    if (g_ap_futex_maint) g_ap_futex_maint();   // linux futex repoll/timeout heal
    PromoteDeferredWakes();                      // sleep_ticks -> Ready

    // Service hrtimers only when preemptive scheduler isn't already driving
    // them from the PIT IRQ - avoids double dispatch.
    if (!g_preemptive_active) HRTimer::Tick();

    if (need_resched) Schedule();

    // the load average is sampled from the run queue length about every 5 seconds (every
    // 500 ticks at HZ=100). Three exponential averages take each sample, with the weights
    // Linux uses: 1m 0.92044, 5m 0.98341, 15m 0.99445. The values are scaled by FIXED_1,
    // which is 1<<11 = 2048.
    extern uint32_t g_load_tick_acc;
    extern uint32_t g_load_avg_fixed[3];
    g_load_tick_acc++;
    if (g_load_tick_acc >= 500) {
        g_load_tick_acc = 0;
        // active is ready plus running. The walk runs under g_sched_lock, because a concurrent
        // remove nulls `next`, and in the old mode the destroyed struct is freed at once.
        uint32_t active = 0;
        {
            SpinLockGuard lg(g_sched_lock);
            for (Process* it = ready_queue; it; it = it->next)
                if (it->state == Process_Ready || it->state == Process_Running)
                    active++;
        }
        // sample in fixed-point
        uint32_t sample = active << 11;
        // EXP weights * 2048: ~1885, ~2014, ~2037
        static const uint32_t exp_w[3] = { 1885, 2014, 2037 };
        for (int i = 0; i < 3; i++) {
            uint64_t a = (uint64_t)g_load_avg_fixed[i] * exp_w[i];
            uint64_t b = (uint64_t)sample * (2048u - exp_w[i]);
            g_load_avg_fixed[i] = (uint32_t)((a + b) >> 11);
        }
    }
}

uint32_t Scheduler::LiveTaskCount() { return g_live_proc_count; }

bool Scheduler::RetireExitedThread(Process* t) {   // see scheduler.h
    if (!t || !t->is_thread()) return true;
    if (t->reaped != 0) return true;
    if (t->state != Process_Terminated) return true;   // not ours to retire
    // sched=2: a real reap. on_cpu is published correctly here (the exiting
    // cpu releases the task when it leaves its stack), so DestroyProcess can
    // unlink it and free its stack + struct, now or from the heartbeat. the
    // caller has already scrubbed the linux-side tables (futex, poll).
    if (g_sched_v2) {
        if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) return false;
        // claim it under the scheduler lock: a group kill or reaper that got
        // there first (reaped != 0) owns it instead.
        bool mine = false;
        {
            uint64_t f; g_sched_lock.LockIrqSave(&f);
            mine = (t->reaped == 0 && t->state == Process_Terminated);
            g_sched_lock.UnlockIrqRestore(f);
        }
        if (mine) DestroyProcess(t);
        return true;
    }
    // it may still be running its exit path on some cpu. An address space teardown must keep counting
    // it as live until it is off every cpu. on_cpu cannot tell us that, because an exited thread is
    // never switched away from through the normal handoff, so on_cpu stays 1 forever (64 of 64 exited
    // threads). The caller adds an age guard instead.
    if (current_process == t) return false;
    for (uint32_t ci = 0; ci < SMP::CpuCount(); ci++) {
        PerCpu* pc = SMP::ByIndex(ci);
        if (cpu_current(pc) == t) return false;
    }
    // the struct stays allocated, because futex and wake slots may still hold raw pointers
    // to it. The number of retirements is therefore capped: past this many, clone gets
    // EAGAIN instead of leaking about 200 kB per thread without limit. Reaping exited
    // threads properly belongs to the scheduler rewrite.
    static uint32_t s_retired = 0;
    if (s_retired >= 1024) return true;
    // the kernel stack can go once no cpu can still land on it: not current
    // anywhere (checked above), not the donor, and no cpu's rsp0 (PerCpu
    // kernel_rsp mirrors tss rsp0/ist1) inside it - an idle ap can keep a dead
    // thread's stack as rsp0 until it switches.
    bool free_stack = t->kernel_stack_top && t != g_donor;
    if (free_stack) {
        uint64_t kbase = t->kernel_stack_top - KERNEL_STACK_BYTES;
        for (uint32_t ci = 0; ci < SMP::CpuCount() && free_stack; ci++) {
            PerCpu* pc = SMP::ByIndex(ci);
            if (pc && pc->kernel_rsp > kbase && pc->kernel_rsp <= t->kernel_stack_top) free_stack = false;
        }
    }
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    bool did = false;
    uint8_t z0 = 0;
    if (__atomic_compare_exchange_n(&t->reaped, &z0, (uint8_t)1, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {   // claim, see DestroyProcess
        live_release();
        s_retired++;
        did = true;
    }
    uint64_t kstack = 0;
    if (did && free_stack) { kstack = t->kernel_stack_top - KERNEL_STACK_BYTES; t->kernel_stack_top = 0; }
    g_sched_lock.UnlockIrqRestore(f);
    if (kstack) PMM::FreeBytes((void*)(uintptr_t)kstack, KERNEL_STACK_BYTES);
    if (did) {
        // the thread leaves the family lists first. Its child threads go to its parent, see
        // DestroyProcess. Then the struct goes into the free-later ring. That ring clears the
        // futex, poll and wake slots through the linux hook before the free, and it waits
        // until the thread is off every cpu and unreferenced.
        detach_from_family(t);   // t->is_thread() holds here (checked at the top)
        free_later_push(t);
    }
    return true;
}

uint32_t Scheduler::GetProcessCount() {
    uint32_t c = 0;
    SpinLockGuard lg(g_sched_lock);
    for (Process* p = ready_queue; p; p = p->next) c++;
    return c;
}

const char* Scheduler::GetCurrentProcessName() {
    Process* cp = GetCurrentProcess();   // per cpu
    if (cp) return cp->name;
    return "None";
}

Process* Scheduler::GetCurrentProcess() {
    // per-cpu: an application processor tracks its own running task in its PerCpu
    // block; the bsp keeps using the global. so the (shared) syscall handler asks
    // GetCurrentProcess() and transparently gets the right task per core.
    if (SMP::CpuIndex() != 0) return SMP::Current()->current;
    return current_process;
}

// /proc/stat: context switches, one slot per cpu so nothing is shared
static uint64_t g_ctxt_count[SMP_MAX_CPUS];
uint64_t sched_ctxt_total() {
    uint64_t n = 0;
    for (int i = 0; i < SMP_MAX_CPUS; i++) n += __atomic_load_n(&g_ctxt_count[i], __ATOMIC_RELAXED);
    return n;
}
// user tasks that are running or waiting for a cpu
uint32_t Scheduler::CountRunnableUser() {
    SpinLockGuard lg(g_sched_lock);
    uint32_t n = 0; int guard = 0;
    for (Process* p = ready_queue; p && ++guard <= 4096; p = p->next)
        if (p->is_user() && (p->state == Process_Ready || p->state == Process_Running)) n++;
    return n;
}

// set the calling cpu's current task (global on the bsp, PerCpu.current on an ap).
void Scheduler::SetCurrentForThisCpu(Process* p) {
    uint32_t c = SMP::CpuIndex();
    Process* was = c != 0 ? SMP::Current()->current : current_process;
    if (was != p && c < SMP_MAX_CPUS) g_ctxt_count[c]++;
    StallRec::Switch(c, p);
    if (c != 0) SMP::Current()->current = p;
    else current_process = p;
    // kurono.vrblock: a user task starts its stint when this cpu takes it. both
    // the pick and the iret dispatch pass here, so the stamp is never missed.
    if (p && p->is_user()) vr_stint_start(p, SMP::CpuIndex() % SMP_MAX_CPUS);
}

Process* Scheduler::FindProcessByPid(uint32_t pid) {
    // the walk is locked. An unlocked walker could stop early at a node that a concurrent
    // remove had just cut loose, so a live pid would look gone. The returned pointer holds
    // no reference, so callers must not keep it.
    SpinLockGuard lg(g_sched_lock);
    for (Process* proc = ready_queue; proc; proc = proc->next) {
        if (proc->pid == pid) return proc;
    }
    return nullptr;
}

// copy one live task into the public snapshot shape. callers hold g_sched_lock
// (or accept a tearing read, as the task manager always has).
static void sched_fill_snapshot(Process* proc, SchedulerProcessSnapshot& snap, bool with_mem = true) {
    memset(&snap, 0, sizeof(snap));
    snap.pid = proc->pid;
    memcpy(snap.name, proc->name, sizeof(snap.name));
    snap.state = proc->state;
    snap.priority = proc->priority;
    snap.flags = proc->flags;
    snap.cpu_ticks_total = hal_pid_busy_ms(proc->pid);   // busy ms sampled by the timer irqs, not loop iterations
    snap.memory_kb = with_mem ? estimate_process_memory_kb(proc) : 0;
    snap.address_space = proc->is_user() ? proc->address_space : 0ull;
    snap.nice = proc->nice;
    snap.sched_class = proc->sched_class;
    snap.prio_tier = proc->prio_tier;
    snap.stack_kb = (uint32_t)(proc->kstack.bytes / 1024);
    snap.stack_cap_kb = (uint32_t)(proc->kstack.cap_bytes / 1024);
    snap.cpu_ms_total = (uint32_t)proc->cpu_ms_total;
    snap.parent_pid = proc->parent_pid;
    snap.stack_grow_count = proc->kstack.grow_count;
    snap.is_kernel_proc = proc->is_kernel_proc;
}

// backstop against a corrupt/cyclic ready_queue: a bad `next` (e.g. a
// freed-then-reused node, or memory clobbered by an out-of-bounds write) would
// otherwise be dereferenced and #gp on a non-canonical address.
static bool sched_proc_plausible(Process* proc) {
    uintptr_t pa = (uintptr_t)proc;
    if ((pa & 0x7u) || pa < 0x100000ULL || pa >= PMM::GetPhysTop()) return false;
    return true;
}

int Scheduler::GetProcessSnapshot(SchedulerProcessSnapshot* out, int max_count) {
    if (!out || max_count <= 0) return 0;

    // copied under the lock, except for memory_kb: that walks a big table and would hold it too
    // long. that is read afterwards, if the pid is still the same.
    static Process* s_ptr[512];
    static Spinlock s_snap_lock;
    s_snap_lock.Lock();
    int count = 0;
    int guard = 0;
    {
        SpinLockGuard lg(g_sched_lock);
        for (Process* proc = ready_queue; proc && count < max_count; proc = proc->next) {
            if (!sched_proc_plausible(proc)) break;
            if (++guard > 4096) break;
            sched_fill_snapshot(proc, out[count], false);
            s_ptr[count < 512 ? count : 511] = (count < 512) ? proc : nullptr;
            count++;
        }
    }
    for (int i = 0; i < count && i < 512; i++) {
        Process* proc = s_ptr[i];
        if (proc && proc->pid == out[i].pid) out[i].memory_kb = estimate_process_memory_kb(proc);
    }
    s_snap_lock.Unlock();

    return count;
}

int Scheduler::GetProcessSnapshotByPid(uint32_t pid, SchedulerProcessSnapshot* out) {
    if (!out || pid == 0) return 0;
    int found = 0;
    int guard = 0;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    for (Process* proc = ready_queue; proc; proc = proc->next) {
        if (!sched_proc_plausible(proc)) break;
        if (++guard > 4096) break;
        if (proc->pid != pid) continue;
        sched_fill_snapshot(proc, *out);
        found = 1;
        break;
    }
    g_sched_lock.UnlockIrqRestore(f);
    return found;
}

int Scheduler::CollectKernelTaskPids(uint32_t* out, int max) {
    if (!out || max <= 0) return 0;
    int n = 0;
    int guard = 0;
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    for (Process* proc = ready_queue; proc && n < max; proc = proc->next) {
        if (!sched_proc_plausible(proc)) break;
        if (++guard > 4096) break;
        if (proc->pid == 0 || proc->reaped || proc->is_user()) continue;
        out[n++] = proc->pid;
    }
    g_sched_lock.UnlockIrqRestore(f);
    return n;
}



uint32_t g_load_tick_acc       = 0;
uint32_t g_load_avg_fixed[3]   = { 0, 0, 0 };

void Scheduler::GetLoadAverage(uint32_t out_fixed[3]) {
    out_fixed[0] = g_load_avg_fixed[0];
    out_fixed[1] = g_load_avg_fixed[1];
    out_fixed[2] = g_load_avg_fixed[2];
}

void Scheduler::GetLoadAverageStr(char* out, int max_len) {
    if (!out || max_len < 32) return;
    int p = 0;
    auto put = [&](char c){ if (p < max_len-1) out[p++] = c; };
    auto put_load = [&](uint32_t fx){
        // integer.fraction (2 decimal digits) from FIXED_1=2048
        uint32_t whole = fx >> 11;
        uint32_t frac  = ((fx & 0x7FFu) * 100u) >> 11;
        char tmp[12]; int ti = 0;
        if (whole == 0) tmp[ti++] = '0';
        while (whole) { tmp[ti++] = (char)('0' + (whole % 10)); whole /= 10; }
        while (ti) put(tmp[--ti]);
        put('.');
        put((char)('0' + (frac / 10)));
        put((char)('0' + (frac % 10)));
    };
    put_load(g_load_avg_fixed[0]); put(' ');
    put_load(g_load_avg_fixed[1]); put(' ');
    put_load(g_load_avg_fixed[2]); put(' ');
    // running/total + last_pid
    uint32_t total = 0, running = 0;
    {
        SpinLockGuard lg(g_sched_lock);
        for (Process* it = ready_queue; it; it = it->next) {
            total++;
            if (it->state == Process_Running || it->state == Process_Ready) running++;
        }
    }
    char tmp[12]; int ti = 0;
    if (running == 0) tmp[ti++] = '0';
    { uint32_t v = running; ti = 0; if (v==0) tmp[ti++]='0'; while(v){tmp[ti++]=(char)('0'+(v%10));v/=10;} }
    while (ti) put(tmp[--ti]);
    put('/');
    { uint32_t v = total ? total : 1; ti = 0; if (v==0) tmp[ti++]='0'; while(v){tmp[ti++]=(char)('0'+(v%10));v/=10;} }
    while (ti) put(tmp[--ti]);
    put(' ');
    { uint32_t v = next_pid ? next_pid - 1 : 1; ti = 0; if (v==0) tmp[ti++]='0';
      while(v){tmp[ti++]=(char)('0'+(v%10));v/=10;} }
    while (ti) put(tmp[--ti]);
    put('\n');
    if (p < max_len) out[p] = 0;
}

int Scheduler::SetAffinity(uint32_t pid, uint8_t mask) {
    if (mask == 0) return -1;                  // EINVAL: empty mask
    // this walk holds the lock. Under sched=2, an affinity of exactly 1 (bsp only) on a user thread is
    // the clone pin. The syscall never stores 1 there, and the thread is still half built. Overwriting
    // the pin would let an ap claim it before clone has made its linux record, so the call refuses it
    // like a missing pid until clone releases the pin.
    SpinLockGuard lg(g_sched_lock);
    for (Process* p = ready_queue; p; p = p->next) {
        if (p->pid != pid) continue;
        if (g_sched_v2 && p->is_user() && p->cpu_affinity == 1) return -1;
        p->cpu_affinity = mask;
        return 0;
    }
    return -1;                                 // ESRCH
}

int Scheduler::GetAffinity(uint32_t pid, uint8_t* out_mask) {
    if (!out_mask) return -1;
    SpinLockGuard lg(g_sched_lock);
    for (Process* p = ready_queue; p; p = p->next) {
        if (p->pid == pid) {
            *out_mask = p->cpu_affinity;
            return 0;
        }
    }
    return -1;
}

//  Preemptive scheduler internals
//
//  The original cooperative scheduler API is preserved above so existing
//  callers (test_suite, linux_syscall, kurono_kernel boot) keep working.
//  Below are the new pieces required for full preemptive multitasking with
//  PMM-backed adaptive kernel stacks.

// True once Scheduler::Start() has run.  File scope so SleepMs/YieldNow and
// other TUs (via Scheduler::IsPreemptiveKernelSchedulerActive) can see it.
bool g_preemptive_active = false;

namespace {

constexpr uint64_t KP_PAGE_SIZE   = 4096ULL;
constexpr uint64_t KP_GUARD_PAGES = 1;     // single guard page per process
// soft cap on tracked kernel procs
// 64 was full on the laptop (4 + 56 + 3 + 1) when the linux guest started: its three vcpu
// threads were spawned, found no slot and never ran, so the guest had one cpu.
constexpr int      KP_MAX         = 160;
static int         g_kp_limit     = KP_MAX;    // kurono.kp.max=64: the old table size

// Tracking table for kernel processes (those with adaptive stacks).
// Used by Scheduler::TryGrowGuardPage() when handling #PF faults.
Process* g_kernel_procs[KP_MAX] = {};
int      g_kernel_proc_count    = 0;

// service cpus (kurono.svccpu, sched=2): a kernel proc lives on one cpu, its
// "home". every cpu that hosts kernel procs runs its own cooperative loop over
// the procs homed there; a proc never moves. side table indexed like
// g_kernel_procs, so struct Process does not grow. home 0 everywhere = the old
// single-cpu behaviour.
uint8_t  g_kp_home[KP_MAX] = {};
Spinlock g_kp_track_lock;
// a worker that ended keeps its struct and its stack, and the next one gets them (the pickers of
// other cpus read the table without a lock, so nothing in it is ever freed). its home cpu gives
// the slot back once it runs something else, by taking the home away; the new owner's home is
// written last, so a picker sees either nobody's slot or a whole process.
constexpr uint8_t KP_NOWHERE = 0xFF;
static uint8_t    g_kp_ended[KP_MAX] = {};          // 1 = may be used again
static int        g_kp_reserved = 0;                // new slots promised, not in the table yet
static volatile uint32_t g_kp_left[SMP_MAX_CPUS] = {};   // ended on this cpu, not given back yet
// per-ap resched request for the kernel procs of a service cpu (cpu 0 keeps
// g_need_resched below).
volatile bool g_need_resched_ap[SMP_MAX_CPUS] = {};

// Cumulative milliseconds of wall time the scheduler has observed.
volatile uint64_t g_sched_now_ms = 0;
// NowMs() is read from the tsc once Start() has set this: the tick count lost a third of
// the time when interrupts came late, and the log clock and every timeout on it with it.
// same unit, and it goes on from the count.
static uint64_t g_now_base = 0;
static bool     g_now_tsc  = false;

// Set by OnTimerTick() when the running process exhausts its
// timeslice; consumed by SleepMs/YieldNow/CheckPreempt.
volatile bool g_need_resched = false;

// (g_preemptive_active lives at file scope above)

// Bootstrap process representing kernel_main itself.  We never destroy
// it; it just owns the boot stack.
Process g_bootstrap_proc;

inline void kp_serial_log(const char* msg) {
    SerialLogger::Log(msg);
}

inline uint64_t now_ms() {
    // real milliseconds from the tsc. a vm swallows timer interrupts, and counting those made every
    // sleep about ten times too long.
    return Timer::GetRealMs64();
}

inline uint8_t prio_tier_for(Process* p) {
    if (!p) return PRIO_NORMAL;
    if (p->prio_tier < PRIO_TIER_COUNT) return p->prio_tier;
    return PRIO_NORMAL;
}

inline uint32_t timeslice_for(Process* p) {
    return PROCESS_TIMESLICE_MS[prio_tier_for(p)];
}

static bool kp_name_is(const char* n, const char* w) {
    if (!n || !w) return false;
    while (*n && *w && *n == *w) { n++; w++; }
    return *n == 0 && *w == 0;
}

// the kernel services that touch no window, desktop or terminal state (or touch
// it only under kls) and may run in parallel with the desktop.
static bool kp_is_service(const char* n) {
    static const char* const svc[] = {
        "audio", "network", "timekeeper", "scheduler", "logging", "disklog",
        "kmemx", "vmhost", "r3audio",
        // the installer's disk job (sched=2, installer_service.cpp): it shares
        // no state with the desktop and must not take the gui cpu for the
        // seconds of a KURONO.KFS fill
        "installer-job",
        // writes the user's changed files to the disk (power.cpp). it only touches kvfs and the
        // store, both behind their locks; on the desktop's cpu a big save held the picture
        "saver",
        // reads one firmware file into kvfs for a driver container (kld_fw.cpp)
        "fw-load",
        // reads and scales a theme's wallpaper while the desktop draws on
        "wall-load", nullptr };
    for (int i = 0; svc[i]; i++) if (kp_name_is(n, svc[i])) return true;
    return false;
}

// which cpu a kernel task lives on, by its name. everything around the desktop was written for
// one cpu, so it all stays on one. only the listed services stay on cpu 0.
static uint8_t kp_home_for(const char* n) {
    if (g_svc_io && (kp_name_is(n, "audio") || kp_name_is(n, "network") || kp_name_is(n, "timekeeper")))
        return (uint8_t)g_svc_io;
    if (g_svc_vm && kp_name_is(n, "vmhost")) return (uint8_t)g_svc_vm;
    if (n && n[0] == 'v' && n[1] == 'm' && n[2] == 'c' && n[3] == 'p' && n[4] == 'u' && n[5] >= '1' && n[5] <= '7' && !n[6])
        return (uint8_t)g_svc_vcpu[n[5] - '0'];      // a vcpu thread, on a cpu of its own
    if (kp_is_service(n)) return 0;
    return (uint8_t)g_svc_ui;   // 0 when the desktop stays on cpu 0
}

static uint64_t kp_stack_bytes(uint64_t init, uint64_t cap);

// a place for a new process: an ended one's with a stack that fits (*old), or room for a new
// slot (-1). false = the table is full.
static bool kp_reserve(uint64_t init, uint64_t cap, int* old) {
    const uint64_t want = kp_stack_bytes(init, cap);
    uint64_t f; g_kp_track_lock.LockIrqSave(&f);
    int best = -1;
    for (int i = 0; i < g_kernel_proc_count; i++) {
        if (!g_kp_ended[i]) continue;
        const KernelStackInfo& k = g_kernel_procs[i]->kstack;
        if (k.bytes < want || k.cap_bytes < cap) continue;
        if (best < 0 || k.bytes < g_kernel_procs[best]->kstack.bytes) best = i;
    }
    bool ok = true;
    if (best >= 0) g_kp_ended[best] = 0;
    else if (g_kernel_proc_count + g_kp_reserved < g_kp_limit) g_kp_reserved++;
    else ok = false;
    g_kp_track_lock.UnlockIrqRestore(f);
    *old = best;
    return ok;
}
static void kp_unreserve() {
    uint64_t f; g_kp_track_lock.LockIrqSave(&f);
    g_kp_reserved--;
    g_kp_track_lock.UnlockIrqRestore(f);
}

// runs in another process on the cpu the ended ones lived on: they are off their stacks and are
// never switched to again.
static void kp_collect(uint32_t cpu, const Process* cur) {
    IrqGuard g;
    uint64_t f; g_kp_track_lock.LockIrqSave(&f);
    for (int i = 0; i < g_kernel_proc_count && g_kp_left[cpu]; i++) {
        Process* p = g_kernel_procs[i];
        if (g_kp_home[i] != cpu || !p || p == cur || p->state != Process_Terminated) continue;
        g_kp_home[i] = KP_NOWHERE;
        g_kp_ended[i] = 1;
        g_kp_left[cpu]--;
    }
    g_kp_track_lock.UnlockIrqRestore(f);
}

static void kp_track(Process* p, int old) {
    if (!p) return;
    if (old >= 0) {   // the slot points at it already
        uint64_t f; g_kp_track_lock.LockIrqSave(&f);
        __atomic_store_n(&g_kp_home[old], kp_home_for(p->name), __ATOMIC_RELEASE);
        g_kp_track_lock.UnlockIrqRestore(f);
        return;
    }
    // spawns can come from kernel procs on more than one cpu now. the home and
    // domain are written before the count publishes the slot, so no picker ever
    // sees the proc with a stale home.
    uint64_t f; g_kp_track_lock.LockIrqSave(&f);
    g_kp_reserved--;
    {
        int i = g_kernel_proc_count;
        g_kp_home[i] = kp_home_for(p->name);
        g_kernel_procs[i] = p;
        __atomic_store_n(&g_kernel_proc_count, i + 1, __ATOMIC_RELEASE);
        Limits::Used(Limits::KPROCS, (uint32_t)i + 1);
    }
    g_kp_track_lock.UnlockIrqRestore(f);
}

// Round up to whole pages.
inline uint64_t round_up_page(uint64_t bytes) {
    return (bytes + KP_PAGE_SIZE - 1ULL) & ~(KP_PAGE_SIZE - 1ULL);
}

// Allocate a contiguous PMM region for the initial kernel stack and
// configure the KernelStackInfo metadata.  Maps a guard page just
// below `low` (zero-mapped, marked not-present so #PF triggers grow).
//
// Layout (low to high addresses):
//
//   guard_page  [unmapped]      <-- triggers #PF on overflow
//   low         [mapped]
//   ...         [mapped]
//   high - PAGE [mapped]
//   high                         <-- initial top of stack (rsp starts here)
//
// On growth, guard_page is decremented by one page, the previously-
// the page below the stack is not mapped, so an overflow faults right away and the log names the
// task. the stack is painted to see how much of it was ever used. kurono.kstackguard=0 turns it
// off.
static bool g_kstack_guard = false;
constexpr uint8_t KSTACK_PAINT = 0xA5;

// the bytes alloc_adaptive_stack takes for these two sizes
static uint64_t kp_stack_bytes(uint64_t init, uint64_t cap) {
    init = round_up_page(init); cap = round_up_page(cap);
    if (init < KP_PAGE_SIZE) init = KP_PAGE_SIZE;
    if (cap < init) cap = init;
    if (g_kstack_guard) { if (init < 128 * 1024) init = 128 * 1024; if (init > cap) init = cap; }
    return init;
}

static bool alloc_adaptive_stack(KernelStackInfo* k,
                                 uint64_t init_bytes,
                                 uint64_t cap_bytes) {
    init_bytes = round_up_page(init_bytes);
    cap_bytes  = round_up_page(cap_bytes);
    if (init_bytes < KP_PAGE_SIZE) init_bytes = KP_PAGE_SIZE;
    if (cap_bytes < init_bytes) cap_bytes = init_bytes;

    if (g_kstack_guard) {
        // guarded mode does not grow. The stack has a fixed size, the initial size, at least
        // 128 kB and never more than the cap. The [kstack] census found the deepest kernel proc
        // stack at 19 kB across firefox, churn and terminal runs. The whole cap would be about
        // 120 MB of stacks.
        uint64_t want = init_bytes;
        if (want < 128 * 1024) want = 128 * 1024;
        if (want > cap_bytes) want = cap_bytes;
        init_bytes = round_up_page(want);
        void* mem = PMM::AllocBytes(init_bytes + KP_PAGE_SIZE);
        if (!mem) {
            kp_serial_log("[Sched] FATAL: PMM out of memory for kernel stack\r\n");
            return false;
        }
        uint64_t gp = (uint64_t)(uintptr_t)mem;
        // MapPage over an identity huge page demotes it to 4 kb ptes (same
        // phys), then the guard pte alone is removed.
        bool demoted = KernelVMM::MapPage(gp, gp, PTE_PRESENT | PTE_WRITABLE);
        KernelVMM::UnmapPage(gp, false);
        KernelVMM::InvalidatePage(gp);
        SMP::BroadcastTlbFlush();
        if (!demoted || KernelVMM::QueryMapping(gp)) {
            // still mapped: say so - a guard that is not there must not look
            // like one. the stack itself is fine.
            kp_serial_log("[Sched] kernel stack guard NOT installed (page still mapped)\r\n");
        }
        k->low        = gp + KP_PAGE_SIZE;
        k->high       = k->low + init_bytes;
        k->guard_page = gp;
        k->init_bytes = init_bytes;
        k->cap_bytes  = cap_bytes;
        k->bytes      = init_bytes;
        k->grow_count = 0;
        for (uint64_t* a = (uint64_t*)(uintptr_t)k->low; a < (uint64_t*)(uintptr_t)k->high; a++)
            *a = 0xA5A5A5A5A5A5A5A5ull;   // the paint the census reads
        return true;
    }

    void* mem = PMM::AllocBytes(init_bytes);
    if (!mem) {
        kp_serial_log("[Sched] FATAL: PMM out of memory for kernel stack\r\n");
        return false;
    }

    k->low        = (uint64_t)(uintptr_t)mem;
    k->high       = k->low + init_bytes;
    k->guard_page = k->low - KP_PAGE_SIZE;
    k->init_bytes = init_bytes;
    k->cap_bytes  = cap_bytes;
    k->bytes      = init_bytes;
    k->grow_count = 0;
    return true;
}

extern "C" void kproc_returned_stub();
extern "C" [[noreturn]] void kproc_returned() {
    Process* p = Scheduler::GetCurrentProcess();
    SerialLogger::Log("[sched] kernel process returned from its entry, ended: ");
    SerialLogger::Log(p ? p->name : "?");
    SerialLogger::Log("\r\n");
    Scheduler::Exit();
    for (;;) HAL::Halt();
}
__asm__(".text\n.globl kproc_returned_stub\nkproc_returned_stub:\n    call kproc_returned\n    ud2\n");

static void seed_kernel_stack(Process* proc, KernelProcessEntry entry) {
    uint64_t* sp = (uint64_t*)(uintptr_t)proc->kstack.high;
    *(--sp) = (uint64_t)(uintptr_t)&kproc_returned_stub;   // entry's return address @ high-8
    *(--sp) = (uint64_t)(uintptr_t)entry;          // ret address @ high-16
    *(--sp) = 0x0000000000000202ULL;               // rflags: IF=1, reserved bit
    *(--sp) = 0;                                   // rbp
    *(--sp) = 0;                                   // rbx
    *(--sp) = 0;                                   // r12
    *(--sp) = 0;                                   // r13
    *(--sp) = 0;                                   // r14
    *(--sp) = 0;                                   // r15

    proc->saved_rsp = (uint64_t)(uintptr_t)sp;
}

// from saved_rsp to the return address. the same for every parked kernel task, because
// switch_to.asm pushes the same registers in the same order.
constexpr uint64_t SEED_RET_OFF = 56;

// who perform_switch is currently switching TO. the asm-side return-address
// guard runs after the stack pivot and has no way to know this, so stash it
// here for the reporter. bsp-only cooperative switching, so a plain global is
// adequate; it is forensics, not control flow.
static Process* g_switch_victim = nullptr;

// Find the next runnable kernel process using a priority-tiered round
// robin.  We always prefer the highest tier with a Ready/Running task
// _other than `after`_, falling back to `after` only if literally no
// other process is runnable.  Excluding `after` lets a busy process
// (e.g. GUI calling YieldNow without sleeping) actually hand off to
// lower tiers; otherwise the picker would loop on the same process and
// LOW tier would starve forever.
// the user task that lent its time to the kernel. it has its own slot and is not in the list of
// kernel tasks: from there it could be woken as a normal program, while its kernel stack is
// still parked. two schedulers must never own one task.

// when a kernel task last got the cpu. LastScheduleMs() belongs to the user threads and always
// looks fresh.
static uint64_t g_last_kswitch_ms = 0;
// at most one donation per 10 ms, or firefox would be the one that starves.
static uint64_t g_last_donate_ms  = 0;
static uint64_t g_donate_gated    = 0;
// off by default: kernel tasks wait less with it, but firefox does not start any better.
// kurono.donate=1 turns it on.
static bool     g_donate_enabled  = false;

static bool g_picktrace = false;
static uint64_t g_picktrace_next = 0;

// a kernel proc runs only on its home cpu.
static inline bool kp_here(int idx, uint32_t cpu) { return g_kp_home[idx] == cpu; }

static Process* pick_next_kernel(Process* after) {
    uint32_t pcpu = SMP::CpuIndex();
    // hand the slice back as soon as the donation deadline passes - FIRST, not
    // as a fallback: a busy kernel-proc set would otherwise never return to the
    // user task and the syscall would hang. this bounds the donation to `ms`
    // plus one kernel-proc slice.
    if (pcpu == 0 && g_donor && g_donor != after && !g_donor->reaped &&
        g_donor->state == Process_Sleeping && g_donor_until_ms <= now_ms()) {
        return g_donor;
    }

    if (g_kernel_proc_count == 0) return nullptr;

    int start = 0;
    int after_idx = -1;
    if (after) {
        for (int i = 0; i < g_kernel_proc_count; i++) {
            if (g_kernel_procs[i] == after) {
                start = i + 1;
                after_idx = i;
                break;
            }
        }
    }

    uint64_t t = now_ms();

    // Pass 1: highest-tier first, within tier pick the most-interactive
    // candidate (highest interactive_score); ties go to round-robin order.
    // Skip cgroup-throttled tasks unless their bucket has refilled.
    for (uint8_t tier = 0; tier < PRIO_TIER_COUNT; tier++) {
        Process* best = nullptr;
        int best_score = -1;
        for (int step = 0; step < g_kernel_proc_count; step++) {
            int idx = (start + step) % g_kernel_proc_count;
            Process* cand = g_kernel_procs[idx];
            if (!cand || cand == after || cand->reaped) continue;
            if (!kp_here(idx, pcpu)) continue;   // another cpu's proc
            if (cand->prio_tier != tier) continue;
            if (cand->state != Process_Ready &&
                cand->state != Process_Running) continue;
            if (cand->cgroup_throttle_until_ms > t) continue;
            if (g_picktrace && cand->name[0] == 'p' && cand->name[1] == 'o' &&
                cand->name[2] == 'w' && cand->name[3] == 'e' && cand->name[4] == 'r' &&
                t >= g_picktrace_next) {
                g_picktrace_next = t + 1000;
                SerialLogger::Log("[picktrace] power candidate tier=");
                SerialLogger::LogDec((int)cand->prio_tier);
                SerialLogger::Log(" state=");
                SerialLogger::LogDec((int)cand->state);
                SerialLogger::Log(" score=");
                SerialLogger::LogDec((int)cand->interactive_score);
                SerialLogger::Log(" cg=");
                SerialLogger::LogDec((int)cand->cgroup_throttle_until_ms);
                SerialLogger::Log(" after=");
                SerialLogger::Log(after ? after->name : "none");
                SerialLogger::Log("\r\n");
            }
            int score = (int)cand->interactive_score;
            if (score > best_score) {
                best = cand;
                best_score = score;
            }
        }
        if (best) {
            if (g_picktrace && best->name[0] == 'p' && best->name[1] == 'o' &&
                best->name[2] == 'w' && best->name[3] == 'e' && best->name[4] == 'r')
                SerialLogger::Log("[picktrace] picked power\r\n");
            return best;
        }
    }

    // Pass 2: relax cgroup throttling - would-be-throttled tasks may run
    // rather than leaving the CPU idle (Linux's CFS bandwidth approach).
    for (uint8_t tier = 0; tier < PRIO_TIER_COUNT; tier++) {
        for (int step = 0; step < g_kernel_proc_count; step++) {
            int idx = (start + step) % g_kernel_proc_count;
            Process* cand = g_kernel_procs[idx];
            if (!cand || cand == after || cand->reaped) continue;
            if (!kp_here(idx, pcpu)) continue;
            if (cand->prio_tier != tier) continue;
            if (cand->state != Process_Ready &&
                cand->state != Process_Running) continue;
            return cand;
        }
    }

    if (after && !after->reaped &&
        (after->state == Process_Ready || after->state == Process_Running) &&
        (after_idx < 0 || kp_here(after_idx, pcpu))) {
        return after;
    }
    return nullptr;
}

// Update Process_Sleeping -> Process_Ready when the deadline passes.
// Apply an I/O-wake interactivity boost proportional to sleep length:
// short sleeps (typical of interactive event-loops) get the biggest bump.
static void wake_due_processes() {
    // this runs from BOTH IRQ0 (OnTimerTick) and process context (SleepMs idle
    // loop, ServiceSleepQueue) and does non-atomic RMW on p->state /
    // interactive_score. without the guard, IRQ0 firing mid-scan in process
    // context loses or double-applies a wake. IrqGuard is save/restore, so it
    // nests harmlessly when already called from IRQ context.
    IrqGuard _g;
    uint64_t t = now_ms();
    // only this cpu's own procs: a proc's state is written by its home cpu alone
    // (the ap service ticks wake theirs).
    uint32_t wcpu = SMP::CpuIndex();
    for (int i = 0; i < g_kernel_proc_count; i++) {
        if (g_kp_home[i] != wcpu) continue;   // first: the others' tasks are in other caches
        Process* p = g_kernel_procs[i];
        if (!p || p->reaped) continue;
        if (p->state == Process_Sleeping && p->sleep_until_ms <= t) {
            p->state = Process_Ready;
            p->last_wake_ms = t;
            if (g_wakelat) wl_stamp_wake(p);   // kurono.wakelat
            uint64_t slept = (p->sleep_start_ms && t > p->sleep_start_ms)
                             ? (t - p->sleep_start_ms) : 0;
            uint8_t bump = (slept <= 4) ? 4 : (slept <= 16 ? 2 : 1);
            uint32_t s = (uint32_t)p->interactive_score + bump;
            p->interactive_score = (uint8_t)(s > 16 ? 16 : s);
        }
    }
}

// kurono.kplat=1 measures how long kernel tasks wait for the cpu, and which one kept it the
// longest. printed every 10 s.
static bool     g_kplat = false;
static uint64_t g_kplat_in_ms[KP_MAX];     // when the slot last switched in
static uint64_t g_kplat_seen_wake[KP_MAX]; // last_wake_ms already counted
static uint32_t g_kplat_wakes[KP_MAX];
static uint64_t g_kplat_wait_sum[KP_MAX];
static uint32_t g_kplat_wait_max[KP_MAX];
static uint32_t g_kplat_wait_16[KP_MAX];   // waits over 16 ms
static uint32_t g_kplat_run_max[KP_MAX];

static int kplat_slot(const Process* p) {
    for (int i = 0; i < g_kernel_proc_count; i++) if (g_kernel_procs[i] == p) return i;
    return -1;
}

static void kplat_switch(Process* prev, Process* next) {
    uint64_t t = now_ms();
    int ps = prev ? kplat_slot(prev) : -1;
    if (ps >= 0) {
        uint64_t ran = t - g_kplat_in_ms[ps];
        if (g_kplat_in_ms[ps] && ran > g_kplat_run_max[ps]) g_kplat_run_max[ps] = (uint32_t)ran;
    }
    int ns = next ? kplat_slot(next) : -1;
    if (ns < 0) return;
    g_kplat_in_ms[ns] = t;
    uint64_t w = next->last_wake_ms;
    if (w && w != g_kplat_seen_wake[ns] && t >= w) {
        g_kplat_seen_wake[ns] = w;
        uint32_t d = (uint32_t)(t - w);
        g_kplat_wakes[ns]++;
        g_kplat_wait_sum[ns] += d;
        if (d > g_kplat_wait_max[ns]) g_kplat_wait_max[ns] = d;
        if (d > 16) g_kplat_wait_16[ns]++;
    }
}

// Perform the actual switch.  Saves prev's state, updates TSS.RSP0 to
// next's stack top (so any subsequent IRQ uses the right stack), and
// jumps via the asm helper.  Caller must hold IRQs disabled - the asm
// helper restores IF from the saved rflags slot on the new stack.
static void perform_switch(Process* prev, Process* next) {
    if (!next || prev == next) return;

    // the kernel-proc heartbeat. only stamp for a real kernel proc: switching
    // BACK to a donation donor is a user task and must not look like the
    // cooperative kernel having run.
    if (next->is_kernel_proc && SMP::CpuIndex() == 0) g_last_kswitch_ms = now_ms();

    // checks the return address before a switch. nothing below 1 MB is kernel code, so a small
    // number there means the stack was overwritten. it is repaired and logged, so the machine
    // stays up. that is not a fix for whatever wrote there.
    g_switch_victim = next;
    if (g_kplat) kplat_switch(prev, next);   // kurono.kplat=1
    // kurono.vrblock: a donation switches a running USER task to a kernel proc
    // without ScheduleNextUser; end its stint. the way back (next is user) is
    // stamped by SetCurrentForThisCpu below.
    if (prev && prev->is_user()) vr_stint_charge(prev, SMP::CpuIndex() % SMP_MAX_CPUS);
    if (g_wakelat) wl_note_run(next, SMP::CpuIndex());   // kurono.wakelat

    // per cpu: the global on cpu 0, PerCpu.current on a service cpu.
    Scheduler::SetCurrentForThisCpu(next);
    if (next->is_user()) Scheduler::SetLiveState(next, Process_Running); else next->state = Process_Running;   // a user task here gets its lent slice back
    next->timeslice_ms_left = timeslice_for(next);
    {
        uint32_t c = SMP::CpuIndex();
        if (c == 0) g_need_resched = false;
        else if (c < SMP_MAX_CPUS) g_need_resched_ap[c] = false;
    }
    // TSS.RSP0 must be the stack that task's next ring-3 -> ring-0 entry will
    // land on. kernel procs run on kstack.high; a USER task (only ever seen here
    // as a donation donor) runs on kernel_stack_top, and its kstack is the
    // all-zero {} every non-SpawnKernelProcess task gets. loading kstack.high
    // for one would point RSP0 at address 0.
    HAL::SetKernelStack(next->is_kernel_proc ? next->kstack.high
                                             : next->kernel_stack_top);

    if (prev) {
        if (prev->state == Process_Running) prev->state = Process_Ready;
        scheduler_switch_to(&prev->saved_rsp, next->saved_rsp);
    } else {
        scheduler_jump_to(next->saved_rsp);
    }
}

} // namespace

bool Scheduler::KernelProcDebug(const char* name, uint32_t* pid, uint32_t* cpu,
                                uint64_t* saved_rsp, uint64_t* kstack_low, uint64_t* kstack_high) {
    if (!name) return false;
    uint64_t f; g_kp_track_lock.LockIrqSave(&f);
    bool ok = false;
    int n = g_kernel_proc_count;
    for (int i = 0; i < n; i++) {
        Process* p = g_kernel_procs[i];
        if (!p || p->reaped) continue;
        if (!kp_name_is(p->name, name)) continue;
        if (pid) *pid = p->pid;
        if (cpu) *cpu = (uint32_t)g_kp_home[i];
        if (saved_rsp) *saved_rsp = p->saved_rsp;
        if (kstack_low) *kstack_low = p->kstack.low;
        if (kstack_high) *kstack_high = p->kstack.high;
        ok = true;
        break;
    }
    g_kp_track_lock.UnlockIrqRestore(f);
    return ok;
}


// called from switch_to.asm just before a `ret` would jump to an address below 1 MB. It
// dumps who was being resumed and the memory around the clobbered slot. The neighbouring
// words usually identify the writer, because a stray struct write leaves its other
// fields next to the damage. It does not return, and the asm halts.
extern "C" void kp_ret_corrupt_report(uint64_t bad_value, uint64_t slot_va) {
    SerialLogger::Log("\r\n[RETCORRUPT] about to ret to ");
    SerialLogger::LogHex64(bad_value);
    SerialLogger::Log(" from slot ");
    SerialLogger::LogHex64(slot_va);
    Process* v = g_switch_victim;
    if (v) {
        SerialLogger::Log("\r\n[RETCORRUPT] victim=");
        SerialLogger::Log(v->name);
        SerialLogger::Log(" pid=");
        SerialLogger::LogDec((int)v->pid);
        SerialLogger::Log(" is_kproc=");
        SerialLogger::LogDec((int)v->is_kernel_proc);
        SerialLogger::Log(" state=");
        SerialLogger::LogDec((int)v->state);
        SerialLogger::Log(" saved_rsp=");
        SerialLogger::LogHex64(v->saved_rsp);
        SerialLogger::Log(" kstack.low=");
        SerialLogger::LogHex64(v->kstack.low);
        SerialLogger::Log(" kstack.high=");
        SerialLogger::LogHex64(v->kstack.high);
    }
    // 16 words either side of the damage.
    SerialLogger::Log("\r\n[RETCORRUPT] window:");
    const volatile uint64_t* p = (const volatile uint64_t*)(uintptr_t)slot_va;
    for (int i = -16; i <= 16; i++) {
        if ((i & 3) == 0) {
            SerialLogger::Log("\r\n  ");
            SerialLogger::LogHex64((uint64_t)(uintptr_t)(p + i));
            SerialLogger::Log(":");
        }
        SerialLogger::Log(i == 0 ? " >>" : " ");
        SerialLogger::LogHex64(p[i]);
    }
    SerialLogger::Log("\r\n[RETCORRUPT] halted (guard fired BEFORE the wild jump)\r\n");
}

// called when an interrupt would return to an address in the first page. prints the frame and
// what is around it, and does not come back.
extern "C" void kp_iret_corrupt_report(uint64_t bad_rip, uint64_t frame_va,
                                       uint64_t saved_cs) {
    SerialLogger::Log("\r\n[IRETCORRUPT] rip=");
    SerialLogger::LogHex64(bad_rip);
    SerialLogger::Log(" cs=");
    SerialLogger::LogHex64(saved_cs);
    SerialLogger::Log(" frame=");
    SerialLogger::LogHex64(frame_va);
    SerialLogger::Log(" cpu=");
    SerialLogger::LogDec((int)SMP::CpuIndex());
    Process* c = Scheduler::current_process;
    if (c) {
        SerialLogger::Log("\r\n[IRETCORRUPT] current=");
        SerialLogger::Log(c->name);
        SerialLogger::Log(" pid=");
        SerialLogger::LogDec((int)c->pid);
        SerialLogger::Log(" is_kproc=");
        SerialLogger::LogDec((int)c->is_kernel_proc);
        SerialLogger::Log(" kstack.low=");
        SerialLogger::LogHex64(c->kstack.low);
        SerialLogger::Log(" kstack.high=");
        SerialLogger::LogHex64(c->kstack.high);
        SerialLogger::Log(" kernel_stack_top=");
        SerialLogger::LogHex64(c->kernel_stack_top);
    }
    SerialLogger::Log("\r\n[IRETCORRUPT] window:");
    const volatile uint64_t* p = (const volatile uint64_t*)(uintptr_t)frame_va;
    for (int i = -20; i <= 12; i++) {
        if ((i & 3) == 0) {
            SerialLogger::Log("\r\n  ");
            SerialLogger::LogHex64((uint64_t)(uintptr_t)(p + i));
            SerialLogger::Log(":");
        }
        SerialLogger::Log(i == 0 ? " >>" : " ");
        SerialLogger::LogHex64(p[i]);
    }
    SerialLogger::Log("\r\n[IRETCORRUPT] halted BEFORE the wild jump\r\n");
}

bool Scheduler::IsPreemptiveKernelSchedulerActive() {
    return g_preemptive_active;
}

// defined out here, not beside g_last_kswitch_ms: that variable lives in the
// file's anonymous namespace, and a Scheduler:: member cannot be defined
// inside one.
uint64_t Scheduler::LastKernelSwitchMs() { return g_last_kswitch_ms; }
void Scheduler::SetDonateEnabled(bool on) { g_donate_enabled = on; }
bool Scheduler::DonateEnabled() { return g_donate_enabled; }

uint64_t Scheduler::NowMs() {
    if (g_now_tsc) return Timer::GetRealMs64() - g_now_base;
    return g_sched_now_ms;
}

Process* Scheduler::SpawnKernelProcess(const char* name,
                                       KernelProcessEntry entry,
                                       ProcessPriorityTier tier,
                                       uint32_t init_stack_kb,
                                       uint32_t cap_stack_kb) {
    if (!entry) return nullptr;
    int old = -1;
    if (!kp_reserve((uint64_t)init_stack_kb * 1024ULL, (uint64_t)cap_stack_kb * 1024ULL, &old)) {
        // the kernel process limit is full, and the caller is told so.
        Limits::Full(Limits::KPROCS);
        SerialLogger::Log("[sched] kernel process table full, not started: ");
        SerialLogger::Log(name ? name : "kproc");
        SerialLogger::Log("\r\n");
        return nullptr;
    }
    Process* proc = old >= 0 ? g_kernel_procs[old] : (Process*)KernelHeap::Alloc(sizeof(Process));
    if (!proc) { kp_unreserve(); return nullptr; }
    const KernelStackInfo had = old >= 0 ? proc->kstack : KernelStackInfo{};
    if (old < 0) __atomic_add_fetch(&g_live_proc_count, 1u, __ATOMIC_ACQ_REL);   // kernel procs are not capped

    init_process_common(proc, name ? name : "kproc", (uint32_t)tier);
    proc->prio_tier         = (uint8_t)tier;
    proc->is_kernel_proc    = true;
    proc->state             = Process_Ready;
    proc->timeslice_ms_left = PROCESS_TIMESLICE_MS[tier];

    if (old >= 0) proc->kstack = had;
    else if (!alloc_adaptive_stack(&proc->kstack,
                              (uint64_t)init_stack_kb * 1024ULL,
                              (uint64_t)cap_stack_kb  * 1024ULL)) {
        KernelHeap::Free(proc);
        live_release();
        kp_unreserve();
        return nullptr;
    }
    proc->kernel_stack_top = proc->kstack.high;
    seed_kernel_stack(proc, entry);

    enqueue_process(proc);
    kp_track(proc, old);
    sched_log_process_event(proc, "spawned", "kernel process");
    return proc;
}

[[noreturn]] void Scheduler::Start() {
    // the scheduler clock is live from here - stamp every serial line with
    // boot-ms so the log doubles as a startup profile.
    SerialLogger::SetTimestampSource(&Scheduler::NowMs);

    Process* first = pick_next_kernel(nullptr);
    if (!first) {
        kp_serial_log("[Sched] FATAL: Start() with no kernel processes\r\n");
        for (;;) HAL::Halt();
    }

    // The kernel boot path becomes the bootstrap process so that future
    // switches have somewhere to "save" prev state.  We never resume it.
    memset(&g_bootstrap_proc, 0, sizeof(g_bootstrap_proc));
    int i = 0;
    const char* nm = "boot_idle";
    while (nm[i] && i < 31) { g_bootstrap_proc.name[i] = nm[i]; i++; }
    g_bootstrap_proc.name[i] = 0;
    g_bootstrap_proc.state = Process_Terminated;
    g_bootstrap_proc.is_kernel_proc = true;

    g_preemptive_active = true;
    {
        const uint64_t t = Timer::GetRealMs64();
        if (Timer::TscClock()) { g_now_base = t - g_sched_now_ms; g_now_tsc = true; }
    }

    // Hard-enable interrupts so PIT IRQ0 starts driving preemption.
    HAL::EnableInterrupts();

    perform_switch(nullptr, first);

    // perform_switch() with prev==nullptr never returns.
    for (;;) HAL::Halt();
}

// never returns for a kernel process. Schedule() only moves the current pointer and does
// not switch, so the exited process went on running on its own stack as whoever had been
// picked, and the next SleepMs saved that stack into the other process.
void Scheduler::Exit() {
    Process* cur = GetCurrentProcess();
    if (g_preemptive_active && cur && cur->is_kernel_proc) {
        IrqGuard g;
        const uint32_t cpu = SMP::CpuIndex();
        if (g_kp_left[cpu]) kp_collect(cpu, cur);   // earlier ones that ended on this cpu
        MarkProcessExited(cur, cur->exit_code);
        g_kp_left[cpu]++;   // whoever runs next on this cpu gives the slot back
        SetCurrentForThisCpu(cur);   // the tick needs a task while this cpu idles here
        for (;;) {
            Process* next = pick_next_kernel(cur);
            if (next) perform_switch(cur, next);   // a terminated process is never picked again
            HAL::WaitForInterrupt();
            wake_due_processes();
            __asm__ __volatile__("cli" ::: "memory");
        }
    }
    if (current_process) {
        MarkProcessExited(current_process, current_process->exit_code);
        Schedule();
    }
}

// tests: the wait of a cpu while the clocks may jump, see stress.h
static void warp_wait(uint32_t cpu) {
    __asm__ __volatile__("cli" ::: "memory");
    Stress::Idle(cpu, true);
    if (cpu == 0) Stress::TryWarp();
    wake_due_processes();
    bool due = false;
    for (int i = 0; i < g_kernel_proc_count; i++) if (g_kp_home[i] == cpu && g_kernel_procs[i] && g_kernel_procs[i]->state == Process_Ready) due = true;
    if (due) __asm__ __volatile__("sti" ::: "memory");
    else HAL::WaitForInterrupt();
    Stress::Idle(cpu, false);
}

// the next moment anything waits for: kernel processes by their time, programs by theirs or by what is left of it
uint64_t Scheduler::NextDue() {
    const uint64_t t = now_ms();
    uint64_t due = t + 900;
    for (int i = 0; i < g_kernel_proc_count; i++) {
        Process* p = g_kernel_procs[i];
        if (!p || p->reaped) continue;
        if (p->state == Process_Ready || (p->state == Process_Running && p != GetCurrentProcess() && g_kp_home[i] == 0)) return t;
        if (p->state == Process_Sleeping && p->sleep_until_ms < due) due = p->sleep_until_ms;
    }
    uint64_t f; g_sched_lock.LockIrqSave(&f);
    TaskWalk run(false);
    for (Process* q = run.next(); q; q = run.next()) if (q->is_user() && (q->state == Process_Ready || q->state == Process_Running)) due = t;
    TaskWalk walk(true);
    for (Process* q = walk.next(); q; q = walk.next()) {
        if (!q->is_user() || q->state != Process_Blocked || !q->sleep_ticks) continue;
        const uint64_t w = (__atomic_load_n(&q->flags, __ATOMIC_ACQUIRE) & PROCESS_FLAG_SLEEPING) ? q->sleep_until_ms : t + q->sleep_ticks;
        if (w < due) due = w;
    }
    g_sched_lock.UnlockIrqRestore(f);
    return due;
}

void Scheduler::SleepMs(uint32_t ms) {
    if (__builtin_expect(lsx::mm_lock_held_any(), 0)) lsx::mm_held_misuse("sleep", (uint64_t)__builtin_return_address(0));
    if (__builtin_expect(g_lockcheck_on, 0)) LockCheck::OnBlock((uint64_t)__builtin_return_address(0));   // lockdep-lite
    // the calling cpu's current task: kernel procs run on service aps too now.
    // (the global alone named cpu 0's proc on every cpu.)
    Process* cur = GetCurrentProcess();
    if (!g_preemptive_active || !cur || !cur->is_kernel_proc) {
        // Pre-Start() fallback: HLT until the next IRQ, never busy spin.
        uint64_t target = now_ms() + ms;
        while (now_ms() < target) {
            HAL::WaitForInterrupt();
        }
        return;
    }

    uint32_t cpu = SMP::CpuIndex();
    if (g_kp_left[cpu] && cur->state != Process_Terminated) kp_collect(cpu, cur);
    Process* prev = cur;
    Process* next = nullptr;
    {
        IrqGuard g;
        uint64_t t = now_ms();
        prev->sleep_start_ms = t;
        prev->sleep_until_ms = t + ms;
        prev->state = Process_Sleeping;
        next = pick_next_kernel(prev);
    }

    if (!next) {
        // Nothing else runnable - true HLT idle.  WaitForInterrupt is
        // atomic `sti; hlt`, so any pending wake is not missed.
        while (prev->state == Process_Sleeping) {
            if (__builtin_expect(Stress::g_warp, 0)) warp_wait(cpu);
            else HAL::WaitForInterrupt();
            wake_due_processes();
            // another kernel proc may come due while we idle through our own sleep, which can last
            // seconds. Hand it the cpu instead of making it wait. Input polling once stalled 5000 ms
            // behind a 5 s sleeper.
            IrqGuard g2;
            if (prev->state == Process_Sleeping) {
                Process* n2 = pick_next_kernel(prev);
                if (n2) { perform_switch(prev, n2); return; }
            }
        }
        // our own deadline just passed: if a lower-tier or same-tier proc is
        // already Ready, run it before returning, otherwise a chain of HLT
        // sleepers that wake themselves starves every other kernel proc (the
        // power worker never ran again once firefox loaded the bsp).
        {
            IrqGuard g3;
            Process* n3 = pick_next_kernel(prev);
            if (n3 && n3 != prev) { perform_switch(prev, n3); return; }
        }
        prev->state = Process_Running;
        return;
    }

    IrqGuard g;
    perform_switch(prev, next);
}

// lets a program give a little of its time to the kernel's own tasks. a firefox thread that
// never waits can keep the desktop from running, while it is waiting for the desktop.
//
// the program is parked in a slot of its own and is the first to run again when the time is up.
// only on the first cpu, from a system call, and with the big lock released.
static uint64_t g_donate_calls = 0;   // valve fired
static uint64_t g_donate_ok    = 0;   // a slice was actually handed over
static uint64_t g_donate_none  = 0;   // nothing runnable to donate to

void Scheduler::GetDonateStats(uint64_t* calls, uint64_t* ok, uint64_t* none) {
    if (calls) *calls = g_donate_calls;
    if (ok)    *ok    = g_donate_ok;
    // report the rate-limited count as `none`'s companion via the same slot the
    // caller prints: gated dwarfs everything else once the valve works, and it
    // is the number that says the trigger is live.
    if (none)  *none  = g_donate_gated;
}

bool Scheduler::DonateToKernelProcs(uint32_t ms) {
    // count at the TOP so `calls` means "the valve got here". calls-ok-none is
    // then exactly the number rejected by the guards below, which is what tells
    // a "never fired" stall apart from a "fired and did not help" one.
    g_donate_calls++;
    if (!g_donate_enabled) return false;           // kurono.donate=0
    if (!g_preemptive_active) return false;
    Process* me = current_process;
    if (!me || me->is_kernel_proc) return false;   // kernel procs use SleepMs
    if (me->reaped) return false;
    // the stack we are actually running on. NOT kstack.high - that is the
    // kernel-proc-only field and is the zeroed {} for every user task, so
    // gating on it silently rejected 100% of donations and the valve never
    // fired at all.
    if (!me->kernel_stack_top) return false;
    if (g_donor) return false;                     // one donation at a time
    {
        uint64_t t = now_ms();
        if (t - g_last_donate_ms < 10) { g_donate_gated++; return false; }
        g_last_donate_ms = t;
    }

    Process* next = nullptr;
    {
        IrqGuard g;
        // claim the slot, then sleep. Sleeping (not Ready) is what keeps the
        // user picker from ever seeing us while we are parked.
        uint64_t t = now_ms();
        if (!SetLiveState(me, Process_Sleeping)) return false;   // killed meanwhile: nothing to lend
        me->sleep_start_ms  = t;
        me->sleep_until_ms  = t + (ms ? ms : 1);
        g_donor             = me;
        g_donor_until_ms    = me->sleep_until_ms;
        // pass `me` as `after` so the picker's own donor fast-path cannot hand
        // us straight back to ourselves.
        next = pick_next_kernel(me);
        if (!next || next == me) {
            // nothing runnable to donate to: undo cleanly and tell the caller,
            // so it can fall back to the old breathe-and-continue.
            g_donor    = nullptr;
            SetLiveState(me, Process_Running);
            g_donate_none++;
            return false;
        }
    }

    // save the program's sse state and its thread pointer: the switch only keeps the normal
    // registers, and the desktop copies pictures with sse.
    constexpr uint32_t MSR_FS_BASE_DON = 0xC0000100;
    uint32_t fs_lo, fs_hi;
    __asm__ __volatile__("rdmsr" : "=a"(fs_lo), "=d"(fs_hi) : "c"(MSR_FS_BASE_DON));
    // eager scheme: me->fpu_state already holds the user's state and the
    // registers are kernel scratch; saving them would overwrite it.
    if (!fx_in_memory(me)) __asm__ __volatile__("fxsave %0" : "=m"(me->fpu_state));

    {
        IrqGuard g;
        perform_switch(me, next);
    }

    // resumed: a kernel proc handed the slice back. release the slot.
    if (!fx_in_memory(me)) __asm__ __volatile__("fxrstor %0" : : "m"(me->fpu_state));
    __asm__ __volatile__("wrmsr" : : "a"(fs_lo), "d"(fs_hi), "c"(MSR_FS_BASE_DON));

    {
        IrqGuard g;
        g_donor    = nullptr;
        SetLiveState(me, Process_Running);
    }
    g_donate_ok++;
    // log the first three, to see that it works at all.
    if (g_donate_ok <= 3) {
        kp_serial_log("[donate] handed a slice to the kernel procs, ok=");
        SerialLogger::LogDec((int)g_donate_ok);
        kp_serial_log(" gated=");
        SerialLogger::LogDec((int)g_donate_gated);
        kp_serial_log("\r\n");
    }
    return true;
}

bool Scheduler::DonateToKernelProc(Process* target, uint32_t ms) {
    if (!g_preemptive_active) return false;
    Process* me = current_process;
    if (!me || me->is_kernel_proc || me->reaped) return false;
    if (!me->kernel_stack_top) return false;
    if (!target || target->reaped || target->is_user()) return false;
    if (g_donor) return false;
    // only a proc that lives on cpu 0 can take a slice here (kurono.svccpu).
    for (int i = 0; i < g_kernel_proc_count; i++)
        if (g_kernel_procs[i] == target && g_kp_home[i] != 0) return false;
    {
        IrqGuard g;
        if (target->state != Process_Sleeping && target->state != Process_Ready) return false;
        uint64_t t = now_ms();
        me->sleep_start_ms = t;
        me->sleep_until_ms = t + (ms ? ms : 1);
        if (!SetLiveState(me, Process_Sleeping)) return false;
        target->sleep_until_ms = t;      // wake now
        target->interactive_score = 16;  // win the tier scan until it runs
        target->state = Process_Ready;
        g_donor           = me;
        g_donor_until_ms  = me->sleep_until_ms;
    }
    constexpr uint32_t MSR_FS_BASE_DON = 0xC0000100;
    uint32_t fs_lo, fs_hi;
    __asm__ __volatile__("rdmsr" : "=a"(fs_lo), "=d"(fs_hi) : "c"(MSR_FS_BASE_DON));
    // eager scheme: fpu_state is already the user's; the registers are kernel scratch.
    if (!fx_in_memory(me)) __asm__ __volatile__("fxsave %0" : "=m"(me->fpu_state));
    {
        IrqGuard g;
        perform_switch(me, target);
    }
    if (!fx_in_memory(me)) __asm__ __volatile__("fxrstor %0" : : "m"(me->fpu_state));
    __asm__ __volatile__("wrmsr" : : "a"(fs_lo), "d"(fs_hi), "c"(MSR_FS_BASE_DON));
    {
        IrqGuard g;
        g_donor   = nullptr;
        SetLiveState(me, Process_Running);
    }
    g_donate_ok++;
    return true;
}

void Scheduler::YieldNow() {
    if (__builtin_expect(g_lockcheck_on, 0)) LockCheck::OnBlock((uint64_t)__builtin_return_address(0));   // lockdep-lite
    Process* prev = GetCurrentProcess();   // per cpu (kurono.svccpu)
    if (!g_preemptive_active || !prev || !prev->is_kernel_proc) {
        return;
    }
    IrqGuard g;
    Process* next = pick_next_kernel(prev);
    if (!next || next == prev) return;
    perform_switch(prev, next);
}

bool Scheduler::TaskStateByPid(uint32_t pid, const Process* expect, int* state, int* exit_code) {
    SpinLockGuard lg(g_sched_lock);
    for (Process* p = ready_queue; p; p = p->next) {
        if (p->pid != pid) continue;
        if (expect && p != expect) return false;
        if (state) *state = (int)p->state;
        if (exit_code) *exit_code = p->exit_code;
        return true;
    }
    return false;
}

static uint32_t g_cond_resched_count = 0;   // yields taken, for the kplat line
void Scheduler::CondResched() {
    if (!g_preemptive_active) return;
    uint32_t cpu = SMP::CpuIndex();
    // cpu 0 or a service cpu (kurono.svccpu).
    bool want = (cpu == 0) ? g_need_resched : (svc_cpu(cpu) && g_need_resched_ap[cpu]);
    if (!want) return;
    Process* cur = GetCurrentProcess();
    if (!cur || !cur->is_kernel_proc) return;
    if (cpu != 0 && !svc_cpu(cpu)) return;
    uint64_t fl; __asm__ __volatile__("pushfq; popq %0" : "=r"(fl));
    if (!(fl & 0x200)) return;                 // an irq-off section
    if (LinuxSyscall::KlsHeldHere()) return;   // never switch holding kls
    if (g_cond_resched_count < 0xFFFFFFFFu) g_cond_resched_count++;
    YieldNow();
}

void Scheduler::ServiceSleepQueue() {
    wake_due_processes();
}

void Scheduler::PokeSleeper(Process* p) {
    if (!p || !p->is_kernel_proc || p->state != Process_Sleeping) return;
    p->sleep_until_ms = now_ms();   // only ever shortens a sleep
    for (int i = 0; i < g_kernel_proc_count; i++) {
        if (g_kernel_procs[i] != p) continue;
        SMP::KickCpu(g_kp_home[i]);   // no-op on this cpu: the interrupt ends the hlt itself
        break;
    }
}

void Scheduler::OnTimerTick(uint32_t ms_elapsed) {
    if (g_wakelat) wl_note_tick(0, false);   // cpu0's irq0 entries
    // a late or merged tick stands for all the time since the one before it: the parked
    // polls and time slices below count real milliseconds, not interrupts
    if (g_now_tsc) {
        static uint64_t s_last = 0;
        const uint64_t t = Timer::GetRealMs64();
        const uint64_t d = s_last ? t - s_last : ms_elapsed;
        s_last = t;
        ms_elapsed = d > 1000u ? 1000u : (uint32_t)d;
        StallRec::Ticks(1);
    }
    g_sched_now_ms += ms_elapsed;
    // refresh the userspace vdso time page (seqlock write, no heap/kvfs/port-io
    // -> irq-safe, same discipline as the g_sched_now_ms bump above). this is
    // what lets firefox's clock_gettime convoy read time in userspace with zero
    // syscall (the ~85x boot-speed fix).
    KernelVdso::Tick();
    // HRTimer::Tick() is not called here: its callbacks write files, and doing that inside an
    // interrupt broke the heap. a kernel task calls it every ms instead.
    wake_due_processes();

    // sound is not refilled from here either. mixing takes too long for an interrupt.

    // wakes programs whose poll() time is up. the code that normally does this doesn't run while a
    // program is using the cpu.
    {
        // hold the cross-core scheduler lock for the walk: with smp thread
        // dispatch an ap may be claiming/removing queue nodes at this exact
        // moment (the documented -smp 4 re-ready race). LockIrqSave is safe
        // here (irq context, cli while held, aps hold it only briefly).
        bool tick_promoted = false;
        uint64_t lf; g_sched_lock.LockIrqSave(&lf);
        TaskWalk walk(true);
        for (Process* q = walk.next(); q; q = walk.next()) {
            if (q->is_user() && q->state == Process_Blocked && q->sleep_ticks > 0) {
                // a nanosleep park is wall-clock scheduled (see PromoteDeferredWakes);
                // leave its counter alone until sleep_until_ms has passed.
                if (__atomic_load_n(&q->flags, __ATOMIC_ACQUIRE) & PROCESS_FLAG_SLEEPING) {
                    if (Timer::GetRealMs64() < q->sleep_until_ms) continue;
                    __atomic_and_fetch(&q->flags, ~PROCESS_FLAG_SLEEPING, __ATOMIC_RELEASE);
                    q->sleep_ticks = 0;
                    q->state = Process_Ready;
                    if (g_claim_age && q->is_user()) q->ready_since_ms = Scheduler::NowMs();
                    if (q->interactive_score < 16) q->interactive_score += 2;
                    tick_promoted = true;
                    continue;
                }
                if (q->sleep_ticks > ms_elapsed) {
                    q->sleep_ticks -= ms_elapsed;
                } else {
                    q->sleep_ticks = 0;
                    q->state = Process_Ready;
                    if (g_claim_age && q->is_user()) q->ready_since_ms = Scheduler::NowMs();
                    if (q->interactive_score < 16) q->interactive_score += 2;
                    tick_promoted = true;
                }
            }
        }
        g_sched_lock.UnlockIrqRestore(lf);
        if (tick_promoted && g_sched_v2) SMP::KickOneIdle();   // sched=2
    }

    Process* p = current_process;
    if (!p || !p->is_kernel_proc) return;

    p->cpu_ms_total += ms_elapsed;

    // cgroup cpu.max: charge this slice against the process's bandwidth pool;
    // when it throttles, ask for a resched so pick_next_kernel (which already
    // skips tasks whose cgroup_throttle_until_ms is in the future) can hand
    // the cpu to someone else at the next safe point.
    if (p->cgroup_id) {
        cgroup_charge_cpu(p, (uint64_t)ms_elapsed * 1000ull);
        if (p->cgroup_throttle_until_ms > Timer::GetRealMs64()) g_need_resched = true;
    }

    // CPU-burn decay of interactivity.  A long-running compute task
    // gradually loses its interactive_score, so when an interactive task
    // wakes, the picker prefers it.
    if (p->interactive_score > 0 && (p->cpu_ms_total & 0x7) == 0) {
        p->interactive_score--;
    }

    if (p->timeslice_ms_left <= ms_elapsed) {
        p->timeslice_ms_left = 0;
        g_need_resched = true;
    } else {
        p->timeslice_ms_left -= ms_elapsed;
    }

    // Higher-priority preemption: if a strictly higher tier task is now
    // ready, request a resched at the next safe point.  We can't switch
    // from inside the IRQ stack, but flagging it means the very next
    // SleepMs/YieldNow handles the handoff with single-ms latency.
    for (int i = 0; i < g_kernel_proc_count; i++) {
        Process* cand = g_kernel_procs[i];
        if (!cand || cand == p || cand->reaped) continue;
        if (g_kp_home[i] != 0) continue;   // a service cpu's proc
        if (cand->state != Process_Ready) continue;
        if (cand->prio_tier < p->prio_tier) {
            g_need_resched = true;
            break;
        }
    }
}

// service cpus (kurono.svccpu)
void Scheduler::SetServiceCpus(bool on) { g_svc_enabled = on; }
void Scheduler::SetServiceCpuRequest(int ui, int io, int vm) {
    if (ui >= 0) g_svc_ui_req = ui;
    if (io >= 0) g_svc_io_req = io;
    if (vm >= 0) g_svc_vm_req = vm;
}
bool Scheduler::IsServiceCpu(uint32_t cpu) { return svc_cpu(cpu); }
uint32_t Scheduler::UiCpu() { return g_svc_ui; }
uint32_t Scheduler::VmCpu() { return g_svc_vm; }
void Scheduler::SetKernelProcMax(int n) { g_kp_limit = n < 8 ? 8 : (n > KP_MAX ? KP_MAX : n); }
int  Scheduler::KernelProcCount() { return g_kernel_proc_count; }
bool Scheduler::KernelProcListed(const Process* p) {   // false = it was spawned into a full table and never runs
    const int n = __atomic_load_n(&g_kernel_proc_count, __ATOMIC_ACQUIRE);
    for (int i = 0; p && i < n; i++) if (g_kernel_procs[i] == p) return true;
    return false;
}
void Scheduler::SetVcpuCpus(int n) { g_vcpu_cpus_req = n < 0 ? 0 : (n > 7 ? 7 : n); }
uint32_t Scheduler::VcpuCpu(int k) { return (k >= 1 && k < 8) ? g_svc_vcpu[k] : 0; }
bool Scheduler::KernelProcCpu(uint32_t cpu) { return cpu == 0 || svc_cpu(cpu); }
uint32_t Scheduler::FirstProgramCpu() {
    uint32_t n = SMP::OnlineCount();
    for (uint32_t c = 1; c < n && c < SMP_MAX_CPUS; c++) if (!svc_cpu(c)) return c;
    return 1;
}

// who gets which cpu. with 20: 0 the kernel's services, 1 the desktop, 2 sound and network,
// 3 the vm, the rest programs. with 4 to 11 only the desktop moves, below 4 nothing does.
// kurono.svc.ui, .io and .vm pick one by hand. has to run before the kernel tasks start.
void Scheduler::PlanServiceCpus() {
    g_svc_ui = g_svc_io = g_svc_vm = 0;
    for (uint32_t c = 0; c < SMP_MAX_CPUS; c++) g_svc_cpu[c] = 0;
    uint32_t n = SMP::OnlineCount();
    // the detached launch is what keeps a program off the cpu its launcher runs
    // on (kurono.schedlaunch=0 runs it in place, which would put it on the
    // desktop cpu), so service cpus need it.
    if (!g_sched_v2 || !g_svc_enabled || !DetachedLaunch()) {
        if (g_sched_v2) SerialLogger::Log("[svc] service cpus off (kurono.svccpu=0 or schedlaunch=0): kernel procs on cpu 0\r\n");
        return;
    }
    uint32_t ui = 0, io = 0, vm = 0;
    if (n >= 4) ui = 1;
    if (n >= 12) { io = 2; vm = 3; }
    auto pick = [&](int req, uint32_t def) -> uint32_t {
        if (req < 0) return def;
        if (req == 0) return 0;
        PerCpu* pc = SMP::ByIndex((uint32_t)req);
        return (pc && pc->online && (uint32_t)req < n) ? (uint32_t)req : def;
    };
    ui = pick(g_svc_ui_req, ui); io = pick(g_svc_io_req, io); vm = pick(g_svc_vm_req, vm);
    // at least one cpu must stay free for programs.
    uint32_t used = 0;
    for (uint32_t c = 1; c < n && c < SMP_MAX_CPUS; c++) if (c == ui || c == io || c == vm) used++;
    if (n < 2 || used + 1 >= n) { ui = io = vm = 0; }
    g_svc_ui = ui; g_svc_io = io; g_svc_vm = vm;
    for (int k = 0; k < 8; k++) g_svc_vcpu[k] = 0;
    {   // extra cpus for parallel vcpus: the next free cpus, always leaving two program cpus
        uint32_t c = 1;
        for (int k = 1; k <= g_vcpu_cpus_req && k < 8; k++) {
            while (c < n && (c == ui || c == io || c == vm)) c++;
            uint32_t taken = 0; for (uint32_t x = 1; x < n; x++) if (x == ui || x == io || x == vm) taken++;
            for (int j = 1; j < k; j++) taken++;
            if (c >= n || n - 1 - taken < 3) break;
            g_svc_vcpu[k] = c; c++;
        }
    }
    for (int k = 1; k < 8; k++) if (g_svc_vcpu[k]) g_svc_cpu[g_svc_vcpu[k]] = 1;
    if (ui) g_svc_cpu[ui] = 1;
    if (io) g_svc_cpu[io] = 1;
    if (vm) g_svc_cpu[vm] = 1;
    SerialLogger::Log("[svc] plan: cpus="); SerialLogger::LogDec((int)n);
    SerialLogger::Log(" ui=cpu"); SerialLogger::LogDec((int)ui);
    SerialLogger::Log(" io=cpu"); SerialLogger::LogDec((int)io);
    SerialLogger::Log(" vm=cpu"); SerialLogger::LogDec((int)vm);
    uint32_t progs = 0;
    for (uint32_t c = 1; c < n; c++) if (!svc_cpu(c)) progs++;
    SerialLogger::Log(" program cpus="); SerialLogger::LogDec((int)progs);
    SerialLogger::Log("\r\n");
}

// the lapic tick of a service cpu (1 khz there): wake this cpu's sleepers and
// keep the slice / tier bookkeeping OnTimerTick keeps for cpu 0. irq context.
//
void Scheduler::ServiceCpuTick() {
    uint32_t cpu = SMP::CpuIndex();
    if (!svc_cpu(cpu) || !g_preemptive_active) return;
    wake_due_processes();
    Process* p = GetCurrentProcess();
    if (!p || !p->is_kernel_proc || p->state != Process_Running) return;
    p->cpu_ms_total += 1;
    if (p->timeslice_ms_left <= 1) { p->timeslice_ms_left = 0; g_need_resched_ap[cpu] = true; }
    else p->timeslice_ms_left -= 1;
    for (int i = 0; i < g_kernel_proc_count; i++) {
        Process* cand = g_kernel_procs[i];
        if (!cand || cand == p || cand->reaped || g_kp_home[i] != cpu) continue;
        if (cand->state == Process_Ready && cand->prio_tier < p->prio_tier) {
            g_need_resched_ap[cpu] = true;
            break;
        }
    }
}

// a service ap leaves its dispatch loop for good: it waits (hlt) until the
// cooperative kernel scheduler is live, then switches into the first of its procs
// and from then on runs only kernel procs, like cpu 0 since Start().
[[noreturn]] void Scheduler::ServiceCpuLoop() {
    SMP::CheckStack(2);
    uint32_t cpu = SMP::CpuIndex();
    SMP::SetLapicTickHz(1000);   // SleepMs granularity: 1 ms, as on cpu 0
    SetCurrentForThisCpu(nullptr);
    bool said = false;
    for (;;) {
        __asm__ __volatile__("cli" ::: "memory");
        if (g_preemptive_active) {
            if (!said) {
                said = true;
                SerialLogger::Log("[svc] cpu"); SerialLogger::LogDec((int)cpu);
                SerialLogger::Log(" runs its kernel procs\r\n");
            }
            wake_due_processes();
            Process* first = pick_next_kernel(nullptr);
            if (first) perform_switch(nullptr, first);   // does not return
        }
        __asm__ __volatile__("sti; hlt" ::: "memory");
    }
}

// one [svc] line: per service cpu its procs, plus the desktop-domain census.
void Scheduler::ServiceCensus(char* out, int max) {
    if (!out || max <= 0) return;
    int p = 0;
    auto put = [&](const char* t) { while (*t && p < max - 1) out[p++] = *t++; };
    auto num = [&](uint64_t v) { char b[24]; int k = 0; do { b[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 23); while (k) { if (p < max - 1) out[p++] = b[--k]; else k--; } };
    // per cpu that hosts kernel procs: how many live there, then the cpu-0
    // services by name (the rest of a service cpu's list is the desktop's).
    for (uint32_t c = 0; c < SMP_MAX_CPUS; c++) {
        if (c != 0 && !svc_cpu(c)) continue;
        int k = 0;
        for (int i = 0; i < g_kernel_proc_count; i++) if (g_kp_home[i] == c && g_kernel_procs[i]) k++;
        if (p) put(" ");
        put("cpu"); num(c); put("="); num((uint64_t)k);
        if (c == g_svc_ui && c) put("(desktop)");
        if (c == g_svc_io && c) put("(io)");
        if (c == g_svc_vm && c) put("(vm)");
    }
    put(" cpu0:");
    for (int i = 0; i < g_kernel_proc_count; i++) {
        if (g_kp_home[i] || !g_kernel_procs[i]) continue;
        put(" "); put(g_kernel_procs[i]->name);
    }
    // the busiest kernel procs since the last census, from the per-pid busy
    // table of the timer samplers (hal.cpp: hlt and sleeping time excluded).
    static uint64_t s_last_ms[KP_MAX];
    int top[4] = { -1, -1, -1, -1 }; uint64_t topv[4] = { 0, 0, 0, 0 };
    for (int i = 0; i < g_kernel_proc_count; i++) {
        Process* q = g_kernel_procs[i];
        if (!q) continue;
        uint64_t b = hal_pid_busy_ms(q->pid);
        uint64_t d = b >= s_last_ms[i] ? b - s_last_ms[i] : 0;
        s_last_ms[i] = b;
        for (int k = 0; k < 4; k++) {
            if (d > topv[k]) {
                for (int m = 3; m > k; m--) { top[m] = top[m - 1]; topv[m] = topv[m - 1]; }
                top[k] = i; topv[k] = d;
                break;
            }
        }
    }
    put(" busiest:");
    for (int k = 0; k < 4; k++) {
        if (top[k] < 0) break;
        put(" "); put(g_kernel_procs[top[k]]->name); put("@"); num(g_kp_home[top[k]]);
        put("="); num(topv[k]); put("ms");
    }
    for (uint32_t c = 1; c < SMP_MAX_CPUS; c++) {
        if (!svc_cpu(c)) continue;
        PerCpu* pc = SMP::ByIndex(c);
        Process* cur = pc ? cpu_current(pc) : nullptr;
        put(" cur"); num(c); put("="); put(cur ? cur->name : "-");
    }
    out[p] = 0;
}

// heartbeat census (guarded mode): the deepest point each kernel proc's stack
// ever reached, from the paint. one [kstack] line listing procs above half of
// their stack, at most every 30 s, only when a high-water mark moved.
void Scheduler::SetKstackGuard(bool on) { g_kstack_guard = on; }

void Scheduler::SetKprocLatProbe(bool on) { g_kplat = on; }

void Scheduler::SetPickTrace(bool on) { g_picktrace = on; }

// one [kplat] line per kernel proc that woke or ran in the window: wakes, mean / max
// wake-to-run ms, waits over 16 ms, longest run without switching away. heartbeat
// context, no lock held; the counters are read and reset with IF off so a switch
// from this cpu cannot interleave (all kernel procs run on the bsp).
void Scheduler::KprocLatReport() {
    if (!g_kplat) return;
    static uint64_t s_next = 10000;
    uint64_t now = now_ms();
    if (now < s_next) return;
    // two reporters (the heartbeat, the bsp syscall exit): one claims the window.
    static volatile uint32_t s_rep = 0;
    if (__atomic_exchange_n(&s_rep, 1u, __ATOMIC_ACQUIRE)) return;
    if (now < s_next) { __atomic_store_n(&s_rep, 0u, __ATOMIC_RELEASE); return; }
    s_next = now + 10000;
    // pend = a wake not served yet (Ready, never switched in since): a proc that
    // starves completely leaves no wait sample, only this.
    struct Row { char name[20]; uint32_t wakes, mean, wmax, w16, rmax, pend; };
    static Row rows[KP_MAX];
    int n = 0;
    {
        IrqGuard g;
        for (int i = 0; i < g_kernel_proc_count && i < KP_MAX; i++) {
            Process* k = g_kernel_procs[i];
            if (!k) continue;
            uint32_t pend = 0;
            if (k->state == Process_Ready && k->last_wake_ms && k->last_wake_ms != g_kplat_seen_wake[i] &&
                now > k->last_wake_ms) pend = (uint32_t)(now - k->last_wake_ms);
            if (!g_kplat_wakes[i] && !g_kplat_run_max[i] && !pend) continue;
            Row& r = rows[n++];
            r.pend = pend;
            int j = 0; while (k->name[j] && j < 19) { r.name[j] = k->name[j]; j++; } r.name[j] = 0;
            r.wakes = g_kplat_wakes[i];
            r.mean = g_kplat_wakes[i] ? (uint32_t)(g_kplat_wait_sum[i] / g_kplat_wakes[i]) : 0;
            r.wmax = g_kplat_wait_max[i]; r.w16 = g_kplat_wait_16[i]; r.rmax = g_kplat_run_max[i];
            g_kplat_wakes[i] = 0; g_kplat_wait_sum[i] = 0; g_kplat_wait_max[i] = 0;
            g_kplat_wait_16[i] = 0; g_kplat_run_max[i] = 0;
        }
    }
    SerialLogger::Log("[kplat] cond_resched yields="); SerialLogger::LogDec((int)g_cond_resched_count);
    SerialLogger::Log("\r\n");
    for (int i = 0; i < n; i++) {
        SerialLogger::Log("[kplat] "); SerialLogger::Log(rows[i].name);
        SerialLogger::Log(" wakes="); SerialLogger::LogDec((int)rows[i].wakes);
        SerialLogger::Log(" wait_mean="); SerialLogger::LogDec((int)rows[i].mean);
        SerialLogger::Log(" wait_max="); SerialLogger::LogDec((int)rows[i].wmax);
        SerialLogger::Log(" over16="); SerialLogger::LogDec((int)rows[i].w16);
        SerialLogger::Log(" run_max="); SerialLogger::LogDec((int)rows[i].rmax);
        SerialLogger::Log(" pend="); SerialLogger::LogDec((int)rows[i].pend);
        SerialLogger::Log("\r\n");
    }
    __atomic_store_n(&s_rep, 0u, __ATOMIC_RELEASE);
}

void Scheduler::KstackCensus() {
    if (!g_kstack_guard) return;
    // walk the stacks once every 30 s, the first time at 20 s, whether or not the walk prints
    // anything.
    static uint64_t s_next_ms = 20000, s_last_sum = 0;
    uint64_t now = NowMs();
    if (now < s_next_ms) return;
    s_next_ms = now + 30000;
    uint64_t sum = 0, mx = 0, tot = 0;
    char line[512]; int n = 0;
    auto put = [&](const char* s) { while (*s && n < (int)sizeof(line) - 1) line[n++] = *s++; };
    auto putu = [&](uint64_t v) { char t[24]; int k = 0; if (!v) t[k++] = '0'; while (v) { t[k++] = (char)('0' + v % 10); v /= 10; } while (k && n < (int)sizeof(line) - 1) line[n++] = t[--k]; };
    put("[kstack] used_kb/size_kb:");
    for (int i = 0; i < g_kernel_proc_count; i++) {
        Process* p = g_kernel_procs[i];
        if (!p) continue;
        KernelStackInfo* k = &p->kstack;
        // up from low to the first word the stack ever wrote.
        uint64_t* a = (uint64_t*)(uintptr_t)k->low;
        uint64_t* top = (uint64_t*)(uintptr_t)k->high;
        while (a < top && *(volatile uint64_t*)a == 0xA5A5A5A5A5A5A5A5ull) a++;
        uint64_t used = k->high - (uint64_t)(uintptr_t)a;
        sum += used; tot += k->bytes + KP_PAGE_SIZE;
        if (used > mx) mx = used;
        if (used * 4 >= k->bytes || used >= 64 * 1024) {   // a quarter or more: worth watching
            put(" "); put(p->name); put("="); putu(used / 1024); put("/"); putu(k->bytes / 1024);
        }
    }
    put(" | deepest_kb="); putu(mx / 1024); put(" procs="); putu((uint64_t)g_kernel_proc_count);
    put(" total_kb="); putu(tot / 1024);
    line[n] = 0;
    if (sum == s_last_sum) return;
    s_last_sum = sum;
    kp_serial_log(line);
    kp_serial_log("\r\n");
}

bool Scheduler::KstackGuardHit(uint64_t cr2) {
    if (!g_kstack_guard) return false;
    return TryGrowGuardPage(cr2);   // guarded mode: a hit panics with the proc's name
}

bool Scheduler::TryGrowGuardPage(uint64_t cr2) {
    // every page fault of every program came by here and looked at each service's stack. those are
    // in the kernel's half, or below it where the kernel's own view of ram is.
    if (g_run_bits && cr2 >= PMM::IDENTITY_CEIL_BYTES && cr2 <= USER_SPACE_TOP) return false;
    uint64_t fault_page = cr2 & ~(KP_PAGE_SIZE - 1ULL);
    for (int i = 0; i < g_kernel_proc_count; i++) {
        Process* p = g_kernel_procs[i];
        if (!p) continue;
        if (g_kp_home[i] == KP_NOWHERE) continue;   // ended, or being filled
        KernelStackInfo* k = &p->kstack;
        if (fault_page != k->guard_page) continue;
        if (g_kstack_guard) {
            // a real overflow: the guard is genuinely unmapped. never remap.
            kp_serial_log("[Sched] KERNEL STACK OVERFLOW (guard page hit) in process: ");
            kp_serial_log(p->name);
            kp_serial_log("\r\n");
            KernelPanic::KeBugCheckEx(StopCode::STACK_OVERFLOW_FAULT,
                                       (uint64_t)(uintptr_t)p->name, cr2, k->bytes, 0,
                                       "kernel stack overflow (guard page)",
                                       __FILE__, (uint32_t)__LINE__);
            return false;
        }

        // Detect cap exhaustion.
        if (k->bytes + KP_PAGE_SIZE > k->cap_bytes) {
            kp_serial_log("[Sched] STACK OVERFLOW (cap reached) in process: ");
            kp_serial_log(p->name);
            kp_serial_log("\r\n");
            KernelPanic::KeBugCheckEx(StopCode::STACK_OVERFLOW_FAULT,
                                       (uint64_t)(uintptr_t)p->name,
                                       cr2,
                                       k->cap_bytes,
                                       0,
                                       "kernel stack overflow",
                                       __FILE__, (uint32_t)__LINE__);
            return false;
        }

        // Allocate new page; the PMM identity-maps it so no MapPage
        // is required (matches alloc_kernel_stack's contract).
        void* page = PMM::AllocBytes(KP_PAGE_SIZE);
        if (!page) {
            kp_serial_log("[Sched] STACK GROW: PMM exhausted for ");
            kp_serial_log(p->name);
            kp_serial_log("\r\n");
            KernelPanic::KeBugCheckEx(StopCode::OUT_OF_MEMORY,
                                       (uint64_t)(uintptr_t)p->name,
                                       cr2, 0, 0,
                                       "kernel stack grow PMM exhausted",
                                       __FILE__, (uint32_t)__LINE__);
            return false;
        }

        // The freshly allocated page becomes the new low; the previous
        // low remains, and the guard page moves down by one page.
        // PMM::AllocBytes returns identity-mapped memory, so for the
        // grow to be contiguous we require the new page to land just
        // below `k->low`.  In practice the buddy allocator does NOT
        // guarantee adjacency, so we instead remap the new physical
        // frame at (k->low - PAGE) using KernelVMM.
        uint64_t new_low = k->low - KP_PAGE_SIZE;
        uint64_t phys    = (uint64_t)(uintptr_t)page;

        // If PMM happened to return adjacent memory we can skip the
        // remap; either way we set up the virt mapping explicitly.
        KernelVMM::MapPage(new_low, phys, PTE_PRESENT | PTE_WRITABLE);
        KernelVMM::InvalidatePage(new_low);

        k->low        = new_low;
        k->bytes     += KP_PAGE_SIZE;
        k->guard_page = new_low - KP_PAGE_SIZE;
        k->grow_count++;

        kp_serial_log("[Sched] stack grew for ");
        kp_serial_log(p->name);
        kp_serial_log("\r\n");
        return true;
    }
    return false;
}

int Scheduler::DumpKernelProcessTable(char* buf, int max_len) {
    if (!buf || max_len <= 0) return 0;
    int p = 0;
    auto put = [&](const char* s) {
        while (*s && p < max_len - 1) buf[p++] = *s++;
    };
    auto put_u32 = [&](uint32_t v) {
        char tmp[16]; int ti = 0;
        if (v == 0) tmp[ti++] = '0';
        while (v) { tmp[ti++] = (char)('0' + (v % 10)); v /= 10; }
        while (ti) { if (p < max_len - 1) buf[p++] = tmp[--ti]; }
    };
    static const char* tier_names[PRIO_TIER_COUNT] = { "RT", "HI", "NM", "LO" };
    for (int i = 0; i < g_kernel_proc_count; i++) {
        Process* k = g_kernel_procs[i];
        if (!k) continue;
        put(k->name); put(" tier="); put(tier_names[prio_tier_for(k)]);
        put(" stack="); put_u32((uint32_t)(k->kstack.bytes / 1024));
        put("/"); put_u32((uint32_t)(k->kstack.cap_bytes / 1024)); put("KB");
        put(" cpu="); put_u32((uint32_t)k->cpu_ms_total); put("ms\n");
    }
    if (p < max_len) buf[p] = 0;
    return p;
}
