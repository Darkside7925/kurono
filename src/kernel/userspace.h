#pragma once

#include "types.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"        // SMP_MAX_CPUS - userspace state is per-cpu now

struct UserspaceReturnContext {
    uint64_t kernel_rsp;
    uint64_t resume_rip;
    int32_t exit_code;
    uint32_t reserved;
    // the cpu's per-cpu %gs base, saved before loading the gs selector clears it. without
    // this, after one process exits the next syscall swaps to base 0 and faults.
    uint64_t percpu_gs_base;
} __attribute__((packed));

// per-cpu user-execution context. each cpu (the bsp and every application
// processor) runs its own active user process with its own return context, so an
// exit or fault longjmps to that cpu's RunProcessWithArgs frame; on the bsp it is index 0.
struct UserspaceCpuState {
    uint64_t kernel_address_space;
    Process* previous_process;
    int      previous_linux_process;
    Process* active_process;
    int      active_linux_process;
    UserspaceReturnContext return_context;
    // true only inside a launcher frame; a dispatched thread has no context to return to.
    bool     return_context_valid;
};

extern "C" int UserspaceEnter(uint64_t rip, uint64_t rsp, UserspaceReturnContext* ctx,
                              uint64_t fs_base);
extern "C" void UserspaceResume(UserspaceReturnContext* ctx, int exit_code);

// a program started with Userspace::SpawnDetached (no launcher frame).
struct DetachedHandle {
    Process* proc = nullptr;
    int      slot = -1;      // its LinuxProcess slot
    uint32_t lpid = 0;
    uint64_t as   = 0;
    uint64_t as_gen = 0;     // KernelVMM::AddressSpaceGen(as) at spawn: a recycled root is not ours
    uint32_t kpid = 0;       // scheduler pid: liveness is checked by pid, never through proc
    int      exit_code = -1; // copied the first time DetachedAlive sees the leader Terminated
    bool     exit_known = false;
};

class Userspace {
public:
    // async ring-3 spawn: start proc on an ap and return at once (sched=2 any ap;
    // otherwise pinned to one ap, never the bsp). CanSpawnDetached() says if this boot
    // can (apthreads, an ap online); the caller polls DetachedAlive and calls ReapDetached.
    static bool CanSpawnDetached();
    static int  SpawnDetached(Process* proc, const char* const* argv, const char* const* envp,
                              uint32_t uid, uint32_t gid, DetachedHandle* h);
    static bool DetachedAlive(DetachedHandle& h);
    static int  ReapDetached(DetachedHandle& h);
    static void Init();
    static bool IsReady();
    static bool IsActive();
    // which cpu holds a live RunProcessWithArgs launcher frame for p, or -1.
    // the sched=2 partition keeps such a leader on that cpu.
    static int SessionCpuOf(const Process* p);
    // the rsp an ap's idle loop may use when this cpu holds a live
    // RunProcessWithArgs launcher frame (the kurono.apsched path): just below
    // that frame, so the loop never overwrites it. 0 = no session here.
    static uint64_t SessionIdleRsp(uint32_t cpu);
    // sched=2: the waiting launcher (a kernel proc) asks this probe whether the
    // user cancelled (ctrl+c in the terminal) and kills the program if so. only
    // the registered owner proc is cancelled - a desktop launcher is not. owner
    // nullptr = any waiter; the probe itself answers per caller (the terminal
    // workers' per-context cancel flag).
    static void SetCancelProbe(Process* owner, bool (*probe)());
    // smp thread dispatch: mark a directly-resumed thread as this cpu's active
    // user process. an ap that irets into a claimed sibling thread never goes
    // through RunProcessWithArgs, and IsActive() (per-cpu) gates the syscall
    // entry's frame save + linux-current sync AND sys_exit's switch path - all
    // of which silently no-op'd on the aps without this.
    static void SetActiveForThisCpu(Process* p);
    // this cpu's userspace session root (the process RunProcessWithArgs entered),
    // or nullptr. the task manager must not quiesce + reap that group from inside
    // the session; it ends it through the signal path instead.
    static Process* ActiveProcess();

    static Process* CreateDemoProcess();
    static int RunProcess(Process* proc);
    // run a program with arguments and environment pushed onto its user stack. the
    // default uid and gid are 0 for kernel runners, while app launches pass 1000 so they
    // are normal users.
    static int RunProcessWithArgs(Process* proc, const char* const* argv,
                                  const char* const* envp,
                                  uint32_t uid = 0, uint32_t gid = 0);
    static void HandleProcessExit(int exit_code);

private:
    // sched=2 detached launch (see RunProcessWithArgs).
    static int RunDetached(Process* proc, const char* const* argv,
                           const char* const* envp, uint32_t uid, uint32_t gid);
    static bool MapUserPage(Process* proc, uint64_t virt_addr, const void* data,
                            size_t len, uint64_t flags);

    static bool initialized;
    // one user-execution context per cpu; cpu() returns the caller's.
    static UserspaceCpuState cpu_state[SMP_MAX_CPUS];
    static UserspaceCpuState& cpu();
};