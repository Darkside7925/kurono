#pragma once
#include "../kernel/types.h"
#include "../hal/hal.h"

// process scheduler
// manages execution of tasks, priority queues, and context switching.

enum ProcessState {
    Process_Ready,
    Process_Running,
    Process_Blocked,
    Process_Sleeping,
    Process_Terminated
};

// Priority tiers for the preemptive kernel-process scheduler.  The
// existing numeric `priority` field (0=high..255=low) maps onto these
// tiers via the helper Process::TierFromPriority(); the timeslice budget
// and round-robin behaviour are picked from the tier.
enum ProcessPriorityTier {
    PRIO_REALTIME = 0,   //  1ms slice
    PRIO_HIGH     = 1,   //  3ms slice
    PRIO_NORMAL   = 2,   // 10ms slice
    PRIO_LOW      = 3,   // 25ms slice
    PRIO_TIER_COUNT
};

// Timeslice (milliseconds) assigned to a tier.  Centralised so the IRQ0
// preemption hook and the snapshot/Task Manager view stay in sync.
constexpr uint32_t PROCESS_TIMESLICE_MS[PRIO_TIER_COUNT] = {
    1,   // REALTIME
    3,   // HIGH
    10,  // NORMAL
    25,  // LOW
};

// Adaptive kernel-stack metadata.  Each kernel process owns a region of
// physical memory that grows on demand: a guard page sits just below
// `low` (non-present) and is moved further down as the page-fault
// handler allocates additional pages.  `cap` is the hard ceiling.
struct KernelStackInfo {
    uint64_t low;        // virtual address of lowest mapped page
    uint64_t high;       // virtual address one past the top page (= top)
    uint64_t guard_page; // page just below `low` (PTE_PRESENT == 0)
    uint64_t init_bytes; // initial committed size
    uint64_t cap_bytes;  // hard cap before panic
    uint64_t bytes;      // currently mapped bytes (high - low)
    uint32_t grow_count; // number of times we've grown via guard fault
};

enum UserMemoryRegionFlags : uint32_t {
    USER_REGION_NONE        = 0,
    USER_REGION_DEMAND_ZERO = 1 << 0,
    USER_REGION_HEAP        = 1 << 1,
    USER_REGION_MMAP        = 1 << 2,
    // the main thread's initial stack was mapped but never recorded as a region. the mmap arena
    // from USER_MMAP_BASE eventually handed a clone stack right on top of it, and the font loader
    // overwrote the main thread's frame. registering the stack makes the overlap check reserve it.
    USER_REGION_STACK       = 1 << 3,
};

// firefox's gecko closure is about 54 shared objects, and libxul plus musl arenas and per-dso
// anonymous maps overflowed 32 regions. 256 was enough to load, but the webrender thread's malloc
// chunks exhausted it. 4096 slots cost about 114 kb per process and give startup room.
constexpr int PROCESS_MAX_USER_REGIONS = 4096;

// most thread-group members one group kill handles in one pass; matches the
// 256 the scheduler's kill/reap paths use. the #pf containment in hal.cpp used
// a literal 64 while firefox with a few tabs runs ~80-120 threads, so members
// past 64 kept running on an address space about to be freed.
constexpr int SCHED_GROUP_MAX = 768;

struct UserMemoryRegion {
    uint64_t start;
    uint64_t end;
    uint64_t page_flags;
    uint32_t flags;
    bool     active;
    // what file and offset backs this reservation, so a later MAP_FIXED overlay of the same
    // bytes (musl remaps every PT_LOAD over the whole-image map) can keep the frame instead
    // of re-allocating and copying it. file_off_base == ~0ull means not file-backed.
    const void* file_node;
    uint64_t    file_off_base;
};

constexpr uint32_t PROCESS_FLAG_NONE = 0;
constexpr uint32_t PROCESS_FLAG_USER = 1 << 0;
// task is a thread that shares its parent's address space (clone with
// clone_vm|clone_thread). such a task must not free the shared address_space
// or the shared user stack when it exits - only its own kernel stack.
constexpr uint32_t PROCESS_FLAG_THREAD = 1 << 1;
// the user stack (argc/argv/envp/auxv) is already built - by ld-kurono's
// ExecPIE for a dynamic pie - so the runner must enter at proc->rsp as-is and
// must NOT rebuild the stack (that would drop ld-kurono's complete auxv).
constexpr uint32_t PROCESS_FLAG_STACK_READY = 1 << 2;
// sched=2: this non-thread task (a detached leader or a finished fork child) is
// fully built and may be claimed + resumed + parked by any application
// processor, exactly like a clone thread. a bit in the existing flags word, so
// struct Process keeps its size and layout.
constexpr uint32_t PROCESS_FLAG_AP_OK = 1 << 3;
// the task is parked in interruptible nanosleep. sleep_until_ms is its absolute wake deadline and
// only the linux sleeper table owns it, so tick promotion must not re-ready it early; a signal
// end it with -EINTR. never set for poll or futex waits.
constexpr uint32_t PROCESS_FLAG_SLEEPING = 1 << 4;

// DO NOT add fields to this struct. last time i did, the APs started crashing 1 in 5 boots and firefox stopped painting. use a side table
// the state and the sleep counter of a task tell the scheduler when they are set, so its pickers
// look at the tasks that can run (or have a counter) and not at all of them: see run_ix. a compare
// and swap or a store through a pointer does not, it is followed by Scheduler::RunMark.
struct RunState {
    ProcessState v;
    operator ProcessState() const { return v; }
    void operator=(ProcessState s);
};
struct SleepTicks {
    uint32_t v;
    operator uint32_t() const { return v; }
    void operator=(uint32_t n);
    void operator-=(uint32_t n) { v -= n; }
    uint32_t operator--() { return --v; }
};

template <bool B, class T = void> struct SpaceIf_s {};
template <class T> struct SpaceIf_s<true, T> { typedef T type; };
template <bool B, class T = void> using SpaceIf_t = typename SpaceIf_s<B, T>::type;
// the page tables of a task, noted in a dense array as well: who asks for the threads of one
// program looks there first and not at every task.
struct SpaceRef {
    uint64_t v;
    // "t ? t->address_space : 0" is an int: with tables above 4 gb the upper half is lost
    // and the wrong lock is taken. these two make it not compile; write 0ull instead.
    SpaceRef() = default;
    template <class T, SpaceIf_t<__is_same(T, int), int> = 0> SpaceRef(T) = delete;
    operator uint64_t() const { return v; }
    void operator=(uint64_t as);
};

struct Process {
    uint32_t pid;
    uint32_t parent_pid;
    char name[32];
    RunState state;
    uint32_t priority; // 0 = high, 255 = low
    uint32_t flags;
    uintptr_t rsp;     // stack pointer (64-bit in long mode)
    uintptr_t rbp;     // base pointer
    uintptr_t rip;     // instruction pointer (for resume)
    SleepTicks sleep_ticks;
    SpaceRef address_space;
    uint64_t user_stack_top;
    uint64_t kernel_stack_top;

    // Preemptive scheduler state
    // The kernel-side stack pointer captured by scheduler_switch_to.
    // Treated as opaque: the asm helper writes/reads this field directly
    // and the C++ side just plumbs it.  Zero on a fresh process.
    uint64_t saved_rsp;
    // do not add fields to this struct. inserting two caused a deterministic #GP on the APs and took
    // paint from 45% to 0%. something depends on its layout or size; instrument in a side table.

    // Adaptive kernel stack metadata (zero-initialised for legacy user
    // processes that use the old fixed allocator).
    KernelStackInfo kstack;

    // Priority tier + timeslice tracking driven by the PIT IRQ.
    uint8_t  prio_tier;          // PRIO_REALTIME..PRIO_LOW
    uint32_t timeslice_ms_left;  // ticks down on each PIT IRQ
    uint64_t sleep_until_ms;     // wake target for Process_Sleeping
    uint64_t cpu_ms_total;       // wall-time the process has run
    bool     is_kernel_proc;     // true for processes spawned by SpawnKernelProcess

    int exit_code;
    InterruptFrame user_frame;
    bool has_user_frame;
    uint16_t run_ix;            // place + 1 in the scheduler's table, 0 = not in it. it sits in a gap, the layout is as before
    // clone child_cleartid: user va whose word is zeroed + futex-woken on thread
    // exit (0 = unset). recorded so a joiner blocked in futex wakes up.
    uint64_t clear_child_tid;
    bool waiting_for_child;
    uint32_t waiting_child_pid;
    uint64_t waiting_status_ptr;
    uint64_t next_mmap_base;
    UserMemoryRegion regions[PROCESS_MAX_USER_REGIONS];
    Process* parent;
    Process* first_child;
    Process* next_sibling;

    // CFS-style scheduling state
    uint64_t vruntime;          // weighted virtual runtime (ticks * 1024 / weight)
    uint64_t cpu_ticks_total;   // cumulative scheduler ticks charged to this task
    int      nice;              // -20..+19, default 0
    uint8_t  sched_class;       // 0=NORMAL/CFS, 1=FIFO, 2=RR, 3=IDLE
    uint8_t  cpu_affinity;      // bitmask of allowed CPUs (bit n = CPU n)
    // smp thread dispatch: which cpu last executed this task + when that cpu
    // last switched away from it.
    uint8_t  last_run_cpu;
    // the frame-handoff barrier. on_cpu 1 means the user frame is live on last_run_cpu and being
    // changed; 0 means that cpu finished saving it and another cpu may load it. set in LoadUserFrame,
    // release-store 0 after the save in ScheduleNextUser, and acquire-load in the picker.
    volatile uint8_t on_cpu;
    uint64_t released_ms;
    uint8_t  interactive_score; // 0..16; recent I/O wakes bump it, CPU burn decays it
    uint8_t  reaped;            // 1 once DestroyProcess has freed the struct (double-free guard)
    uint64_t last_wake_ms;      // wall-time of most recent block->ready transition
    uint64_t sleep_start_ms;    // wall-time the task entered the most recent sleep
    uint64_t cgroup_quota_left_us; // remaining bandwidth in current refill window
    uint64_t cgroup_throttle_until_ms; // 0 if not throttled
    uint32_t cgroup_id;         // cgroup v2 membership
    uint32_t ns_pid;            // pid namespace id
    uint32_t ns_mnt;            // mount namespace id
    uint32_t ns_net;            // network namespace id
    uint32_t ns_user;           // user namespace id
    uint32_t ns_uts;            // uts namespace id
    uint32_t ns_ipc;            // ipc namespace id
    uint32_t ns_cgroup;         // cgroup namespace id

    // real on-disk path of the executed image, recorded at exec time so
    // /proc/self/exe (readlink + open) resolves to the actual install path
    // (e.g. /apps/firefox/firefox) instead of a synthesized /system/bin/<name>.
    // gecko 140 anchors its app directory off this; empty = unknown.
    char     exe_path[4096];

    // elf program-header info for the sysv auxv (musl uses at_phdr to locate
    // pt_tls / pt_gnu_relro). zero for non-elf / kernel processes.
    uint64_t user_phdr_va;      // user va of the program headers (0 if unknown)
    uint16_t user_phnum;        // e_phnum
    uint16_t user_phent;        // e_phentsize

    Process* next;

    // per-task fs base (tls) and x87/sse state, saved on switch-out and
    // restored on switch-in so concurrent threads don't clobber each other's
    // tls or vector registers. fpu_state is the 512-byte fxsave image and must
    // stay 16-byte aligned.
    uint64_t fs_base;
    // per-thread user gs base, set through arch_prctl. firefox's wasm sandbox reads locals through
    // %gs, and must be restored on every switch-in like fs_base. it changes only through arch_prctl,
    // the stored value is authoritative.
    uint64_t gs_base;
    alignas(16) uint8_t fpu_state[512];

    // torn-frame forensics: which save path last wrote this frame (1 int80 entry, 2 exit, 3 bsp
    // preempt, 4 ap preempt, 5 fault, 6 signal, 7 sched_yield, 8 execve, 0 other) plus a counter. the
    // fault dump prints them to show which save the faulting thread resumed from.
    uint8_t  last_save_site;
    uint32_t save_seq;

    // canary for parked stacks: snapshot 256 bytes above saved user rsp when a parker (expected
    // 0xFFFFFFFF) blocks, and compare at the next LoadUserFrame. any change is a stray write into a
    // parked stack. musl condvar waiters are not checked because siblings write their wait nodes.
    uint8_t  stk_canary[256];
    uint64_t stk_canary_rsp;
    uint16_t stk_canary_len;
    uint8_t  stk_canary_valid;

    // saved-frame integrity check: hash callee-saved regs (rbx, rbp, r12-r15) at save and verify
    // at load. they cannot change between a save and restore, so a mismatch means a stray kernel
    // kernel write into the frame.
    uint64_t frame_csum;
    uint8_t  frame_csum_valid;

    // [YRET] instrument (the lost-store hunt): at a site-7 sched_yield save,
    // fingerprint the just-pushed yield-return slot ([user rsp+8]) - value +
    // backing phys + the save_seq it belongs to. LoadUserFrame re-verifies at
    // the paired resume; any mismatch names the mechanism (stale-tlb split
    // view / generation swap / in-place writer / stale resume).
    uint64_t yret_va;
    uint64_t yret_val;
    uint64_t yret_phys;
    uint32_t yret_seq;
    uint32_t last_load_seq;   // save_seq of the frame this task last RESUMED from
    uint8_t  yprot_armed;     // set while the fingerprint page is write-protected.

    // the picker stamps this when it first sees the task Ready, and every successful pick
    // clears it. A task that has been Ready and unpicked for more than 64 ms wins the pick
    // through the starvation override.
    uint64_t ready_since_ms;

    // a sibling thread may munmap this thread's stack range while this thread is still live.
    // The pages and the address are then kept, and the munmap is deferred here. sys_exit
    // runs it again as this thread, which releases the address and the frames. 0 means
    // nothing is pending.
    uint64_t stk_unmap_start;
    uint64_t stk_unmap_end;

    bool is_user() const { return (flags & PROCESS_FLAG_USER) != 0; }
    bool is_thread() const { return (flags & PROCESS_FLAG_THREAD) != 0; }
};

struct SchedulerProcessSnapshot {
    uint32_t pid;
    char name[32];
    ProcessState state;
    uint32_t priority;
    uint32_t flags;
    uint64_t cpu_ticks_total;
    uint32_t memory_kb;
    uint64_t address_space;      // cr3 of the task (0 for kernel tasks): lets the task manager walk its page tables for rss
    int nice;
    uint8_t sched_class;
    uint8_t  prio_tier;          // PRIO_REALTIME..PRIO_LOW
    uint32_t stack_kb;           // current committed kernel stack size
    uint32_t stack_cap_kb;       // hard ceiling
    uint32_t cpu_ms_total;       // wall-time charged to this process
    uint32_t parent_pid;         // scheduler pid of the parent (kernel task /proc)
    uint32_t stack_grow_count;   // adaptive growths so far
    bool     is_kernel_proc;
};

// Forward declared opaque function pointer for kernel processes.  Each
// kernel process is a `void(*)()` that runs forever or calls Exit().
typedef void (*KernelProcessEntry)();

class Scheduler {
public:
    static Process* current_process;
    static Process* ready_queue;
    static uint32_t next_pid;
    
    static void Init();
    static Process* CreateProcess(const char* name, void (*entry_point)(), uint32_t priority);
    static Process* CreateUserProcess(const char* name, uint64_t entry_point, uint32_t priority);
    static Process* CloneUserProcess(Process* parent);
    // create a thread that shares the parent's address space, for clone with CLONE_VM|CLONE_THREAD.
    // it gets its own kernel stack and the caller's user stack, and its frame is copied from the
    // so it returns from clone with rax 0.
    static Process* CreateUserThread(Process* parent, uint64_t child_stack,
                                     uint64_t tls_base, bool set_tls);
    static void MarkProcessExited(Process* proc, int exit_code);
    static Process* WaitForChild(Process* parent, uint32_t child_pid, int* exit_code);
    static bool WaitForProcess(Process* proc, int* exit_code);
    static void SaveUserFrame(Process* proc, const InterruptFrame* frame,
                              uint8_t save_site = 0);
    static bool LoadUserFrame(Process* proc, InterruptFrame* frame);
    // task state and sleep_ticks are written only under g_sched_lock. futex transitions nest
    // g_futex_lock before g_sched_lock, never the reverse, so state is never torn between the two
    // locks. a killed task stays killed, so a timeout cannot re-ready it in a dead address space.
    static bool SetLiveState(Process* t, ProcessState s);
    static void RunMark(Process* p);     // its state became Ready or Running
    static void SleepMark(Process* p);   // its sleep counter was set
    static void CheckRunBits();          // the net: a full walk now and then, repairs and says so
    static void SpaceMark(Process* p);   // it got page tables
    // the clear_child_tid of every task of a program that has one: how many there are, the first max in out
    static int TidWords(uint64_t as, uint64_t* out, int max);
    static void StateLock(uint64_t* out_flags);
    static void StateUnlock(uint64_t flags);
    static Process* GetNextRunnableUser(Process* after);
    static bool ScheduleNextUser(InterruptFrame* frame);
    // true once the running user thread has had its slice on this cpu (restarts it).
    static bool SliceExpired();
    // atomically claim a Ready user thread this cpu may run. The application processor
    // dispatch loop calls this to bootstrap a thread. The winner is marked Running under the
    // scheduler lock, so no two cores claim one thread. Returns null if nothing runnable is
    // allowed on this cpu.
    static Process* ClaimNextUserForCpu(uint32_t cpu);
    // claim a fresh (never-entered) Ready user process this cpu may LAUNCH (the AP
    // dispatch loop runs it via Userspace::RunProcessWithArgs). marks it Running
    // under the lock; returns null if none is allowed on this cpu.
    static Process* ClaimFreshUserForCpu(uint32_t cpu);
    static void EndApLaunch(uint32_t cpu);
    // claim a ready sibling thread for this cpu to resume, the smp dispatch path. an AP takes a
    // ready thread of a multi-threaded process and returns into its saved frame. the leader is never
    // claimed, and the winner is marked Running under the scheduler lock.
    static Process* ClaimReadyThreadForCpu(uint32_t cpu);
    // called from an application processor's LAPIC timer interrupt to preempt the user thread
    // running there. It saves the interrupted frame and switches to the next runnable user
    // thread for this cpu. The threads of one process share an address space, so cr3 does not
    // change. Only ring 3 frames are handled. A tick in the kernel or in idle is ignored.
    static void ApTimerPreempt(InterruptFrame* frame);
    // gs-base fixup for the IRQ preempt paths (kls_timer_preempt / ApTimerPreempt).
    // those enter via isr_common, which does NOT swapgs, so on iret the ACTIVE gs
    // must already hold the resumed thread's user gs and KERNEL_GS_BASE must hold
    // the per-cpu ptr - the opposite of the syscall (swapgs) path that LoadUserFrame
    // targets. call after a successful ScheduleNextUser in an IRQ context.
    static void FixupGsAfterIsrSwitch();
    static void ReapProcess(Process* proc);
    static void DestroyProcess(Process* proc);
    // is this address space still live on any cpu or in any non-terminated
    // task other than `exclude`? callers that destroy an address space use
    // this to defer/leak instead of freeing live page tables (execve old-as
    // guard).
    static bool AddressSpaceLiveElsewhere(uint64_t as, Process* exclude);
    static void Schedule();
    static void Sleep(uint32_t ticks);
    static void Exit();
    static void Tick(); // called by timer interrupt
    // last time the cooperative Schedule() loop ran - the bsp-starve detector
    // reads this from the timer isr to catch a ring-3 monopolist.
    static uint64_t LastScheduleMs();
    // when the cooperative KERNEL-PROC scheduler last handed over the cpu. this
    // is the clock the starvation valve must watch: LastScheduleMs() tracks the
    // USER-thread picker, which IRQ0 refreshes every tick and so never goes
    // stale enough to trip a >50ms trigger.
    static uint64_t LastKernelSwitchMs();
    // kurono.donate=0. lets the A/B run one binary on both arms.
    static void SetDonateEnabled(bool on);
    static bool DonateEnabled();
    // capture the parked-stack canary for a PARKER futex waiter (see the
    // Process fields). called by the futex block path right after the block
    // commits; verified inside LoadUserFrame on the next resume.
    static void CaptureStackCanary(Process* proc);
    // find a live user task in address space `as` (other than `exclude`) whose
    // saved rsp falls in [start,end) - the unmap-overlaps-live-stack detector.
    // returns null if none.
    static Process* FindStackOwnerInRange(uint64_t as, Process* exclude,
                                          uint64_t start, uint64_t end);
    // is page `pg` (page-aligned) at or above the saved rsp of a LIVE thread in
    // address space `as` (other than `exclude`), within `window` bytes of that
    // rsp? i.e. is it IN-USE stack the kernel must not free out from under a
    // running thread.
    static bool PageIsLiveStack(uint64_t as, Process* exclude, uint64_t pg,
                                uint64_t window);

    // Preemptive multitasking API
    // Spawn a long-running kernel-mode process backed by an adaptive
    // PMM-mapped stack.  init_stack_kb is committed up-front; cap_stack_kb
    // is the hard cap before the page-fault handler panics.
    static Process* SpawnKernelProcess(const char* name,
                                       KernelProcessEntry entry,
                                       ProcessPriorityTier tier,
                                       uint32_t init_stack_kb,
                                       uint32_t cap_stack_kb);

    // Boot the preemptive scheduler.  Picks the first ready process,
    // primes TSS.RSP0 + IF=1, switches to it and never returns.
    [[noreturn]] static void Start();

    // Voluntary sleep / yield used inside kernel-process loops.  Sleep
    // is millisecond-granularity; Yield gives up the remaining
    // timeslice without any sleep deadline.
    static void SleepMs(uint32_t ms);
    static void YieldNow();
    // voluntary preemption point (linux cond_resched) for long kernel-proc work: it yields
    // only when the timer asked for a resched (slice used up or a higher tier is ready), and
    // only from a kernel proc on the bsp with IF on and no kls held. a no-op anywhere else.
    static void CondResched();
    // service cpus (kurono.svccpu, sched=2): kernel procs homed on aps of their
    // own (the desktop, audio + network, the vm host), each such ap running its
    // own cooperative kernel-proc loop. see scheduler.cpp.
    static void SetServiceCpus(bool on);
    static void SetServiceCpuRequest(int ui, int io, int vm);   // -1 = default
    static void PlanServiceCpus();            // after SMP::StartAPs, before SpawnAll
    static bool IsServiceCpu(uint32_t cpu);
    static uint32_t UiCpu();                  // 0 = the desktop stays on cpu 0
    static uint32_t VmCpu();
    // parallel vm vcpus: kurono.vm.par asks for n extra service cpus (cpu of vcpu k+1 = VcpuCpu(k+1)),
    // 0 = none was planned. call before PlanServiceCpus
    static void SetVcpuCpus(int n);
    static void SetKernelProcMax(int n);   // kurono.kp.max
    static int  KernelProcCount();
    static bool KernelProcListed(const Process* p);
    static uint32_t VcpuCpu(int k);
    static bool KernelProcCpu(uint32_t cpu);  // cpu 0 or a service cpu
    static uint32_t FirstProgramCpu();        // lowest cpu that runs programs
    [[noreturn]] static void ServiceCpuLoop();
    static void ServiceCpuTick();             // lapic tick of a service cpu
    static void ServiceCensus(char* out, int max);
    // is the task with this scheduler pid still in the task list (and, if expect is
    // set, the same struct)? copies its state / exit code under the scheduler lock, so
    // a supervisor never reads a reaped struct the free-later ring may recycle.
    static bool TaskStateByPid(uint32_t pid, const Process* expect, int* state, int* exit_code);

    // donate a slice from a user task in a bsp syscall to cooperative kernel processes. SleepMs and
    // YieldNow do nothing for a non-kernel caller, so without this user code can never run a kernel
    // proc. the caller must have released kls.
    static bool DonateToKernelProcs(uint32_t ms);
    // targeted version for the power worker: same user-task bracket and donor
    // slot, but the caller names the kernel proc. a power request must not
    // depend on the general picker's starvation heuristics.
    static bool DonateToKernelProc(Process* target, uint32_t ms);
    // donation telemetry: (valve fired, slice handed over, nothing runnable).
    // a null stall result with ok==0 means the trigger never tripped, which is
    // a different bug from "donated and it did not help".
    static void GetDonateStats(uint64_t* calls, uint64_t* ok, uint64_t* none);

    // Service the sleep queue.  Called from the PIT IRQ0 hook (and from
    // any process via Yield) - wakes any process whose deadline has
    // passed.  Cheap O(N) scan; N is small.
    static uint64_t NextDue();   // tests, stress.h
    static void ServiceSleepQueue();
    // end a kernel proc's SleepMs now, from any cpu or an interrupt: its deadline
    // is moved to now and its cpu is woken from hlt. no-op when it is not asleep.
    //
    static void PokeSleeper(Process* p);

    // PIT-driven hook called once per IRQ0 (typically every 2 ms).
    // Charges runtime, decrements the timeslice, and notes if the
    // current process should be preempted at its next safe point.
    static void OnTimerTick(uint32_t ms_elapsed);

    // Adaptive stack growth: invoked by the page-fault handler when
    // CR2 falls in a kernel process's guard zone.  Returns true if the
    // fault was a legitimate stack grow and was satisfied.
    static bool TryGrowGuardPage(uint64_t cr2);
    // kernel-proc stack guard (see alloc_adaptive_stack): a genuinely unmapped
    // page below every kernel proc stack; kurono.kstackguard=1, default on under
    // sched=2. call before the first SpawnKernelProcess. KstackCensus prints the
    // high-water marks from the heartbeat.
    static void SetKstackGuard(bool on);
    static void KstackCensus();
    // kurono.kplat=1: kernel-proc wake-to-run latency + longest-run probe, one
    // [kplat] line per proc every 10 s from the heartbeat (step 5 measurement).
    static void SetKprocLatProbe(bool on);
    // diagnostic: log why the "power" kernel proc is or is not picked.
    static void SetPickTrace(bool on);
    static void KprocLatReport();
    // kurono.wakelat=1: permanent wake-to-run accounting in side tables, per task
    // and per cpu, with the Ready-vs-Blocked attribution. one [wakelat] block
    // every 10 s from the heartbeat. clock = Scheduler::NowMs (cpu 0 advances it,
    // every cpu reads the same word; no cross-cpu tsc subtraction).
    static void SetWakeLat(bool on);
    static void WakeLatReport();
    // kurono.vrblock=1: charge the real time a task ran at every deschedule,
    // including a block (default off: it changes pick order at every cpu count
    // and needs a real firefox batch before it ships).
    static void SetVrBlock(bool on);
    // kurono.claimage=1: the claim picker's ready_since override (default off;
    // also gates the eager Ready stamps and the claim pack-min refresh).
    static void SetClaimAge(bool on);
    // the kld broker's isr futex wake (LinuxSyscallFutexWakePhys) counts here.
    static void WakeLatNotePhysIrq(bool woke);
    // kurono.wakelat: a blocking connect took the park instead of a ring0 spin.
    static void WakeLatNoteConnPark();
    // ... and the gated lock(1)/pty(2)/job(3)/sigsuspend(4) parks.
    static void WakeLatNoteWaitPark(uint32_t kind);
    // kurono.wakelat: record the caller of a ring-0 wait loop (kls_relax_sleep_ms),
    // so a busy ap's spin names its syscall.
    static void WakeLatNoteRing0(uint64_t caller);
    // #DF path: an overflow whose #PF push itself faulted arrives as a double
    // fault with cr2 = the guard; name the proc there too.
    static bool KstackGuardHit(uint64_t cr2);

    // Diagnostic: walks all kernel processes and dumps a summary line
    // (name, tier, stack KB / cap KB, CPU%) into the supplied buffer.
    // Returns bytes written (excluding NUL).
    static int  DumpKernelProcessTable(char* buf, int max_len);

    /** After Scheduler::Start(): kproc multitasking is active. */
    static bool IsPreemptiveKernelSchedulerActive();

    /** Monotonic millisecond clock advanced by the PIT IRQ (reliable, unlike
     *  the polled Timer::PollUpdate clock). Use this for frame pacing. */
    static uint64_t NowMs();
    
    // performance monitoring
    static uint32_t GetProcessCount();
    static uint32_t LiveTaskCount();   // the live-task cap counter (MAX_LIVE_PROCS)
    // a CLONE_THREAD task that exits stops counting toward the live task cap. Without this,
    // the cap only grows and clone fails. The count is dropped, the task is marked reaped, and
    // its kernel stack is freed once no cpu can land on it. Retirements stop after 1024.
    static bool RetireExitedThread(Process* t);
    static const char* GetCurrentProcessName();
    static Process* GetCurrentProcess();
    // set the calling cpu's current task (bsp global / ap PerCpu.current).
    static void SetCurrentForThisCpu(Process* p);
    static Process* FindProcessByPid(uint32_t pid);
    static int GetProcessSnapshot(SchedulerProcessSnapshot* out, int max_count);
    // one task by scheduler pid, copied under g_sched_lock (short).
    static int GetProcessSnapshotByPid(uint32_t pid, SchedulerProcessSnapshot* out);
    // freeze record: home cpu and saved kernel stack of a named kernel proc
    static bool KernelProcDebug(const char* name, uint32_t* pid, uint32_t* cpu,
                                uint64_t* saved_rsp, uint64_t* kstack_low, uint64_t* kstack_high);
    // every non-user task's scheduler pid, copied under g_sched_lock.
    static int CollectKernelTaskPids(uint32_t* out, int max);

    // collect every live user task sharing pid's address space (the thread
    // group: leader + clone threads). returns the count written to out.
    static int CollectAddressSpaceGroup(uint32_t pid, Process** out, int max);
    // pid-only variant: copies the pids out UNDER the scheduler lock. callers
    // that only need identities must use this - raw Process* from the pointer
    // variant can be heap-freed by a concurrent DestroyProcess the instant the
    // lock drops (the task-manager refresh uaf).
    static uint32_t CountRunnableUser();   // /proc/stat procs_running
    static int CollectAddressSpacePids(uint32_t pid, uint32_t* out, int max);
    // end a whole user thread group: mark every member terminated, wait for every cpu to drop it,
    // then free the stacks and shared space. the Process structs are leaked on purpose because
    // futex slots may still point at them. returns 0 for unknown or bad pid, 1 reaped, 2 deferred.
    static int KillProcessGroup(uint32_t pid);
    // mark the group dead NOW and hand the quiesce+reap to the deferred reaper.
    // never sleeps - safe from the kls syscall body (the sync form quiesce-
    // slept under kls_lock while a target member spun on that same lock, an
    // unwinnable wait). `skip` is exempted (a fatal-signal self-exit whose own
    // exit path handles it).
    static bool KillProcessGroupAsync(uint32_t pid, Process* skip, bool allow_self = false);   // allow_self: the irq fatal-signal path kills the group it runs in
    // execve: the live user tasks of an address space without `self`, ending them (marked and handed to
    // the deferred reaper), whether one of them is still on a cpu, and the thread `self` moved to where
    // its leader stands in the process tree. see exec_end_group in ls_proc.cpp
    static int  CollectByAddressSpace(uint64_t as, Process* self, Process** out, int max);
    static void EndTasks(Process** m, int n);
    static bool TasksBusy(Process** m, int n);
    static void TakeLeaderPlace(Process* self, Process* leader);
    // true while a task of address space `as` other than `self` is current on
    // some other cpu (a killed sibling still running its last slice)
    static bool AsRunningOnOtherCpu(uint64_t as, Process* self);
    // bookkeeping-only enqueue of already-Terminated members for a later reap;
    // isr-safe (the hal fault containment queues from the #pf handler).
    // pid of any live (unreaped) user task in this address space, or 0.
    static uint32_t FindLivePidInAddressSpace(uint64_t as);
    static void QueueDeferredReap(Process** members, int n);
    // retry-per-call, never-sleeping drain: reap each queued group once every
    // member is observably off every cpu. runs from the scheduler kernel
    // process heartbeat.
    static void DrainDeferredReaps();
    static void drain_deferred_reaps_locked();   // DrainDeferredReaps body, one consumer at a time

    // the 1m, 5m and 15m moving averages of the run queue length, scaled by FIXED_1 = 1<<11.
    static void     GetLoadAverage(uint32_t out_fixed[3]);
    static void     GetLoadAverageStr(char* out, int max_len);  // "0.42 0.31 0.18"
    static int      SetAffinity(uint32_t pid, uint8_t mask);
    static int      GetAffinity(uint32_t pid, uint8_t* out_mask);

    // smp futex liveness: the AP timer now also advances deferred wakes and sweeps futex timeouts.
    // this only the bsp did, so when the bsp blocked on the render thread, parked AP workers were
    // never healed and the frame never completed.
    static void PromoteDeferredWakes();
    static void SetApFutexMaintHook(void (*fn)());
    // idle ap maintenance: futex heal and deferred wake promotion. The ap dispatch loop calls
    // this while the ap is parked in ring 0.
    static void ApIdleMaint();
    // this hard-pins threads to their last cpu (kurono.pincpu=1).
    static void SetPinCpu(bool on);
    // sched=2 (kurono.sched=2) is the smp scheduling mode and the default.
    // kurono.sched=1 boots the other mode. everything below does nothing when
    // it is off. call this before SMP::Init.
    static void SetSchedMode(int mode);
    static bool SchedV2();
    // kurono.termcheck=0 reverts the teardown-race fixes (killed-task resume,
    // null Current() dispatch, record teardown under a running task).
    static bool TermCheck();
    // true while a linux record's task may still execute or be about to:
    // on_cpu, some cpu's current, or not Terminated (runnable/claim window).
    static bool TaskMayUseRecord(Process* t);
    // debug (kurono.termrace=1): hold the pick->load window for the test address
    // space so a group kill can land inside it; window / null-current counters
    // drive the teardown-race regression test.
    static void TermRaceArm(uint64_t as, uint32_t hold_ms);
    static void TermRaceDisarm();
    static int  TermRaceInWindow();
    static int  TermRaceWindows();
    static int  TermRaceNullCurrent();
    static void TermRaceNoteNullCurrent();
    // kurono.schedrel=0 (a/b only): keep sched=2 but publish on_cpu=0 at the
    // pick, the old early release, so one binary can test the hand-off.
    static void SetDeferredRelease(bool on);
    // kurono.schedlaunch=0 (a/b only): keep sched=2 but launch programs the old
    // way (ring 3 on the calling bsp kernel proc). DetachedLaunch() is the gate.
    static void SetDetachedLaunch(bool on);
    static bool DetachedLaunch();
    // sched=2: sched_getaffinity reports every online cpu (musl's cpu count and
    // rust's available_parallelism read it). kurono.schedcpus=0 restores the
    // old one-cpu answer for an a/b.
    static void SetReportAllCpus(bool on);
    static bool ReportAllCpus();
    // finish_task_switch for the iret model. the cpu stopping a task still uses its kernel stack
    // until it returns, so on_cpu cannot clear yet or another cpu could push onto that stack. under
    // sched=2 ReleaseOnCpu queues it and FinishSwitch clears on_cpu once this cpu has left the stack.
    static void ReleaseOnCpu(Process* p);
    static void FinishSwitch();
    // may an application processor claim/resume/park this task? clone threads
    // always; under sched=2 also tasks marked PROCESS_FLAG_AP_OK.
    static bool ApResumable(const Process* p);
    // sched=2: mark a fully built non-thread task resumable by the aps (the
    // caller has already made it Ready).
    static void MarkApResumable(Process* p);
    // sched=2: wake one halted application processor so a task that just
    // became runnable is picked up now instead of at that cpu's next timer
    // tick. no-op in the old mode (the aps poll there).
    static void KickIdleCpu();
    static bool CpuMayRun(const Process* p, uint32_t cpu);
    static bool IsCurrentAnywhere(const Process* p);   // current on some cpu   // affinity + sched=2 partition
    // sched=2 asynchronous delivery: at every ring-3 interrupt on an ap (the
    // lapic tick, the resched ipi) a pending signal or a kill is acted on, so a
    // program spinning in ring 3 can be interrupted / killed. the linux layer
    // provides the delivery. KickTaskCpu sends the ipi to the cpu running t.
    static void SetIrqSignalHook(bool (*pending)(Process* t), bool (*deliver)(InterruptFrame* frame));
    static bool ApUserIrqCheck(InterruptFrame* frame);
    static void KickTaskCpu(Process* t);
    // sched=2: called right before a reaped task's struct is freed, so the linux
    // layer can drop every raw pointer it holds to it.
    static void SetTaskFreeHook(void (*fn)(Process*), bool (*referenced)(Process*));
    // sched=2 reap census: structs freed, waiting in the free-later ring, leaked (ring full).
    static void ReapStats(uint64_t* freed, int* pending, uint64_t* leaked);
    static void SetFreeLaterSmall(bool on);   // kurono.freelater=512: the old 512-entry reap ring
    // diagnostic: the cpu whose deferred-release slot still holds p, or -1.
    static int DebugReleasePendingCpu(const Process* p);
    // a woken task is clamped to the linux style min_vruntime, so it may lag the
    // runnable pack by at most one slice, never by its whole spin history.
    // the scan takes no lock and may race. any wake path can call it.
    static void NormalizeWakeVruntime(Process* p);
    // the thread this cpu just woke runs next on it, the way linux passes a
    // wakeup along. every wake site calls it.
    static void NoteWakeNext(Process* woken);
    // real time (sched_class 1 and 2): such a task takes the cpu from an ordinary one the
    // moment it wakes, for at most 80 of every 100 ms; past that it is an ordinary task until
    // they are over. kurono.rt=0: the class only wins the next pick.
    static void SetRealtime(bool on);
    static void NameTask(Process* p);        // a thread that names itself after sound work gets the class
    // is phys the yield-return page of a parked thread, recognised by its
    // fingerprint? kernel copy paths probe their write destinations with this.
    static Process* PhysIsParkedYieldStack(uint64_t phys);
    // a live sibling thread on the same musl stack slot as `top`. two threads
    // sharing one stack corrupt each other, so this is how that case is caught.
    static Process* LiveSiblingWithStackTop(uint64_t as, uint64_t top);
    // write-protects the fingerprinted page across the park, so a user writer faults into
    // [YWRITE]. arm at the site-7 save and auto-disarm at the resume verify; the fault hook
    // restores RW and retries the store.
    static bool YProtArm(Process* p);
    static void YProtDisarm(Process* p);
    static bool YProtCheckFault(uint64_t as, uint64_t fault_va, uint64_t rip);
};

inline void RunState::operator=(ProcessState s) {
    __atomic_store_n(&v, s, __ATOMIC_RELEASE);
    if (s == Process_Ready || s == Process_Running) Scheduler::RunMark((Process*)((char*)this - __builtin_offsetof(Process, state)));
}
inline void SpaceRef::operator=(uint64_t as) {
    __atomic_store_n(&v, as, __ATOMIC_RELEASE);
    Scheduler::SpaceMark((Process*)((char*)this - __builtin_offsetof(Process, address_space)));
}
inline void SleepTicks::operator=(uint32_t n) {
    v = n;
    if (n) Scheduler::SleepMark((Process*)((char*)this - __builtin_offsetof(Process, sleep_ticks)));
}
