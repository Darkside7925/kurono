// sig area: signals, pty/tty, sched syscalls and sleeps, timers
#include "ls_internal.h"
#include "../system/limits.h"
#include "ls_sig.h"
#include "ls_proclim.h"
#include "ls_seccomp.h"

// local forward refs of this area's static helpers
static void job_continue_group(LinuxProcess* target);
static void sleep_wake_for_signal(Process* task, LinuxProcess* p, int sig);
static void sig_post_effects(LinuxProcess* target, int sig);

void sig_post(LinuxProcess* target, int sig) {
    if (!target || sig <= 0 || sig >= 64) return;
    __atomic_or_fetch(&target->sig_pending, (1ull << sig), __ATOMIC_SEQ_CST);
    sig_post_effects(target, sig);
}

// everything sig_post does after the pending bit is set: the SIGCONT group
// release and the wake of a parked sleep/poll/futex wait. split out so the
// kill phase B can run it under kls without posting the bit a second time
// (the target may already have taken it).
namespace lsx {
// hazard slots for a wake: publish the Process before dereferencing it, then revalidate. free-
// keeps the struct while a slot holds it, so a stalled cpu cannot touch freed memory. four slots
// per cpu because an alarm sweep can nest on a syscall wake.
static Process* volatile g_wake_hp[SMP_MAX_CPUS][4];
bool sig_wake_hp_held(Process* t) {
    for (uint32_t c = 0; c < SMP_MAX_CPUS; c++)
        for (int k = 0; k < 4; k++)
            if (__atomic_load_n(&g_wake_hp[c][k], __ATOMIC_SEQ_CST) == t) return true;
    return false;
}
}
struct WakeHp {
    Process* volatile* slot;
    WakeHp(Process* t) : slot(nullptr) {
        uint32_t c = SMP::CpuIndex(); if (c >= SMP_MAX_CPUS) c = 0;
        for (int k = 0; k < 4 && !slot; k++) {
            Process* expect = nullptr;
            if (__atomic_compare_exchange_n(&lsx::g_wake_hp[c][k], &expect, t, false,
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                slot = &lsx::g_wake_hp[c][k];
        }
    }
    ~WakeHp() { if (slot) __atomic_store_n(slot, (Process*)nullptr, __ATOMIC_SEQ_CST); }
};

static void sig_post_effects(LinuxProcess* target, int sig) {
    if (sig == 18) job_continue_group(target);
    // wake a task from a parked poll or futex wait so it reaches the syscall boundary and takes the
    // signal, in both scheduler modes. only a signal that will actually act does this; ignored and
    // default-ignore signals wake nothing. load the task pointer once, because exit may clear it
    // without kls.
    Process* tt = __atomic_load_n(&target->task, __ATOMIC_ACQUIRE);
    WakeHp hp(tt);   // keep the struct alive for the wake below
    if (tt && __atomic_load_n(&target->task, __ATOMIC_SEQ_CST) != tt) return;   // reaped meanwhile: nothing parked
    if (tt && sig_wakes_waiter(target, sig)) {
        // a sleeper is woken by the signal itself: EINTR + rem are written by
        // the waker, because the parked task resumes straight to user space and
        // never re-enters this syscall.
        if (__atomic_load_n(&tt->flags, __ATOMIC_ACQUIRE) & PROCESS_FLAG_SLEEPING)
            sleep_wake_for_signal(tt, target, sig);
        // a futex wait ends early only for a signal that kills: linux restarts
        // FUTEX_WAIT transparently after an SA_RESTART handler, and an EINTR
        // there is a return firefox's code never sees on linux. the old
        // scheduler (kurono.sched=1) changes only for those killing signals: it
        // is the escape hatch and keeps its old poll behaviour otherwise.
        bool fatal = sig_is_fatal_default(target, sig);
        if (Scheduler::SchedV2() || fatal) poll_wake_task(tt);
        // a caught signal also ends a futex wait with -EINTR, so libraries see a spurious wake and the
        // handler runs. otherwise a task parked in a condvar never answers. JSC's GC stops the world and
        // needs this, and a freeze showed Collector Thread stuck in sem_wait (kurono.dbgwatch).
        // kurono.futexsig=0 restores the fatal-only release.
        if (fatal || g_futex_sig) futex_release_for_signal(tt);
        if (Scheduler::SchedV2()) Scheduler::KickTaskCpu(tt);   // a ring-3 spinner takes it now
        if (tt->waiting_for_child && lsx::proc_wait_clear_stop(tt, 0)) {
            // a plain wait4 is not in the poll registry: the signal must wake it and
            // send it back through the syscall so the boundary takes TERM/INT/TSTP
            uint64_t sf; Scheduler::StateLock(&sf);
            if (wake_blocked_claim(tt)) { tt->sleep_ticks = 0; wake_publish_ready(tt); }
            Scheduler::StateUnlock(sf);
            Scheduler::KickIdleCpu();
        }
    } else if (tt && lsx::sig_timedwait_wants(LinuxSyscall::SlotOf(target), sig)) {
        // rt_sigtimedwait waits for signals it keeps BLOCKED, so the test above
        // never wakes it: its parked wait takes the signal itself.
        poll_wake_task(tt);
        if (Scheduler::SchedV2()) Scheduler::KickTaskCpu(tt);
    }
}


// kill, tkill, tgkill and sigqueue run without kls. the first step finds the target and sets its
// pending bit without touching the Process. the second step takes kls and runs the wake effects
// through the page tables. a target that has exited or already took the signal is skipped. SIGKILL
// across processes still runs under kls.
namespace lsx {
int32_t sig_kill_a(int kind, int pidarg, int sig, SigKillCtx* c) {
    proc_lock_ensure_registered();   // [lockchk] must see this lock
    c->wake = false; c->slot = -1; c->pid = 0; c->gen = 0; c->sig = sig;
    LinuxProcess* lp = LinuxSyscall::Current();
    const bool kt = kind <= 1;   // kill / tkill
    if (kind == 0 && pidarg <= 0 && lp && sig >= 0 && sig < 64) return SIG_KILL_NEED_KLS;
    bool prompted = false;
    int slot0 = -1; uint32_t gen0 = 0;
    for (;;) {
        LinuxProcess* tg = nullptr;
        int slot = -1; uint32_t gen = 0, tuid = 0, tpid = 0; bool has_task = false;
        uint64_t f;
        g_proc_lock.LockIrqSave(&f);
        if (kt && pidarg <= 0) tg = lp;
        else {
            for (int i = 0; i < LINUX_MAX_PROCS; i++) {
                LinuxProcess* q = LinuxSyscall::GetProcess(i);
                if (q && q->active && (int)q->pid == pidarg && !proc_told(i)) { tg = q; break; }   // not one that was waited for already
            }
        }
        if (tg) {
            slot = LinuxSyscall::SlotOf(tg); gen = proc_gen_of(slot);
            tuid = tg->uid; tpid = tg->pid; has_task = tg->task != nullptr;
        }
        if (prompted && (!tg || slot != slot0 || gen != gen0)) {
            g_proc_lock.UnlockIrqRestore(f);
            return -3;   // the target went away during the prompt
        }
        if (!tg) {
            g_proc_lock.UnlockIrqRestore(f);
            return kt ? SIG_KILL_NEED_KLS : -3;   // kt: the kernel-service lookup is the old body's
        }
        if (kt && sig == 9 && tg != lp && has_task) {
            g_proc_lock.UnlockIrqRestore(f);
            return SIG_KILL_NEED_KLS;   // SIGKILL of another process stays fully under kls
        }
        bool need_perm = lp && tg != lp && tuid != lp->euid;   // tgkill (kind 2) too
        if (need_perm && !prompted) {
            g_proc_lock.UnlockIrqRestore(f);
            bool ok = AdminGate::Authorize("kill process", kt ? "signal a process owned by another user"
                                                              : "queue a signal to another user's process");
            if (!ok) return -1;
            prompted = true; slot0 = slot; gen0 = gen;
            continue;
        }
        int32_t r = 0;
        if (kind <= 2) {
            if (sig == 0) r = 0;
            else if (sig < 1 || sig >= 64) r = -22;
            else r = 1;
        } else {
            r = (sig > 0 && sig < 64) ? 1 : 0;
        }
        if (r == 1) {
            plim::siginfo_set(tg, sig, kind == 0 ? 0 : -6, lp ? lp->pid : 0, lp ? lp->uid : 0);
            __atomic_or_fetch(&tg->sig_pending, (1ull << sig), __ATOMIC_SEQ_CST);
            c->slot = slot; c->pid = tpid; c->gen = gen;
            // a blocked signal wakes nothing (sig_wakes_waiter's first test); SIGCONT
            // always needs the group release. no Process is dereferenced here.
            c->wake = (sig == 18) ||
                      (has_task && (sig == 9 || sig == 19 || !(tg->sig_blocked & (1ull << sig)) ||
                                    sig_timedwait_wants(slot, sig)));   // a parked sigwaitinfo
            r = 0;
        }
        g_proc_lock.UnlockIrqRestore(f);
        return r;
    }
}

// phase B needs kls only for SIGCONT, because job continue reads the process table and stopped
// flags. the sleep, poll and futex wake callees take their own locks and already run without kls
// from the timer sweep. a revert flag keeps all of phase B under kls.
bool sig_kill_b_needs_kls(const SigKillCtx* c) {
    static int8_t s_forced = -1;
    if (s_forced < 0)
        s_forced = (ls_kls_global() || ls_boot_flag("kurono.kls.killwake=global")) ? 1 : 0;
    return s_forced || (c && c->sig == 18);
}

// phase B's caller holds kls only when told to; no other lock is held. target Process is freed
// only through free-later, so a loaded task pointer stays valid. a task that already exited finds
// nothing parked, and a reused slot gets at most a spurious wake.
void sig_kill_b(const SigKillCtx* c) {
    proc_lock_ensure_registered();
    if (!c || !c->wake || c->slot < 0 || c->slot >= LINUX_MAX_PROCS) return;
    LinuxProcess* q = LinuxSyscall::GetProcess(c->slot);
    if (!q) return;
    {
        uint64_t f;
        g_proc_lock.LockIrqSave(&f);
        bool same = q->active && q->pid == c->pid && proc_gen_of(c->slot) == c->gen;
        g_proc_lock.UnlockIrqRestore(f);
        if (!same) return;
    }
    if (c->sig != 18 && !(__atomic_load_n(&q->sig_pending, __ATOMIC_ACQUIRE) & (1ull << c->sig))) return;
    sig_post_effects(q, c->sig);
}
}


// each LinuxProcess slot has one real-time timer for alarm and setitimer(ITIMER_REAL).
// the PIT tick and the AP hook sweep it, so it fires even while all user threads are parked
// or spinning.

static uint64_t g_alarm_deadline[LINUX_MAX_PROCS];   // 0 = disarmed

static uint32_t g_alarm_pid[LINUX_MAX_PROCS];        // expected record pid

static uint64_t g_alarm_interval[LINUX_MAX_PROCS];   // it_interval, ms

static uint32_t g_alarm_live = 0;                    // armed entries, skip the walk at 0

static Spinlock g_alarm_lock;



static inline int alarm_slot_of(const LinuxProcess* lp) {
    if (!lp) return -1;
    for (int i = 0; i < LINUX_MAX_PROCS; i++)
        if (LinuxSyscall::GetProcess(i) == lp) return i;
    return -1;
}


// remaining time of slot's alarm in ms (0 if none). caller holds g_alarm_lock.

static uint64_t alarm_remaining_ms_locked(int slot, uint64_t now) {
    if (slot < 0 || slot >= LINUX_MAX_PROCS || !g_alarm_pid[slot]) return 0;
    return g_alarm_deadline[slot] > now ? g_alarm_deadline[slot] - now : 0;
}


// arm (ms > 0) or cancel (ms == 0) the slot's real-time timer, returning the
// pre-existing remaining ms.

namespace lsx {
uint64_t alarm_set_ms(LinuxProcess* lp, uint64_t ms) {
    int slot = alarm_slot_of(lp);
    if (slot < 0) return 0;
    uint64_t now = Timer::GetRealMs64();
    uint64_t prev;
    SpinLockGuard g(g_alarm_lock);
    prev = alarm_remaining_ms_locked(slot, now);
    if (g_alarm_pid[slot]) { g_alarm_pid[slot] = 0; if (g_alarm_live) g_alarm_live--; }
    g_alarm_interval[slot] = 0;
    if (ms) {
        g_alarm_deadline[slot] = (ms > ~0ull - now) ? ~0ull : now + ms;
        g_alarm_pid[slot] = lp->pid;
        g_alarm_live++;
    }
    return prev;
}
}


// x86_64 struct itimerval: two timevals { int64 tv_sec; int64 tv_usec; }.
struct LinuxItimerval64 { int64_t isec, iusec, vsec, vusec; };

// setitimer(ITIMER_REAL, new, old): arm/cancel from the it_value field and
// report the previous timer in old.

namespace lsx {
int32_t alarm_setitimer(LinuxProcess* lp, uint64_t newp, uint64_t oldp) {
    LinuxItimerval64 nv;
    memset(&nv, 0, sizeof(nv));
    if (!newp || UAccess::AccessOk(newp, sizeof(nv)) == false ||
        UAccess::CopyFromUser(&nv, newp, sizeof(nv)) != 0) return -14;
    uint64_t ms = 0;
    if (nv.vsec || nv.vusec) {
        if (nv.vsec < 0 || nv.vusec < 0) return -22;
        uint64_t usec = (uint64_t)nv.vusec;
        uint64_t add = usec ? (usec + 999) / 1000 : 0;   // round up to our 1ms tick
        if ((uint64_t)nv.vsec > (~0ull - add) / 1000ull) ms = ~0ull;
        else ms = (uint64_t)nv.vsec * 1000ull + add;
        if (ms == 0) ms = 1;   // a sub-ms timer still fires
    }
    uint64_t iv = 0;
    if (nv.isec < 0 || nv.iusec < 0) return -22;
    if (ms && (nv.isec || nv.iusec)) {
        iv = (uint64_t)(nv.isec > 0x7FFFFFFF ? 0x7FFFFFFF : nv.isec) * 1000ull + ((uint64_t)nv.iusec + 999) / 1000;
        if (!iv) iv = 1;
    }
    const int aslot = alarm_slot_of(lp);
    uint64_t old_iv = aslot >= 0 ? g_alarm_interval[aslot] : 0;
    uint64_t prev = alarm_set_ms(lp, ms);
    if (aslot >= 0) g_alarm_interval[aslot] = iv;
    if (oldp) {
        LinuxItimerval64 ov;
        memset(&ov, 0, sizeof(ov));
        ov.isec  = (int64_t)(old_iv / 1000ull);
        ov.iusec = (int64_t)((old_iv % 1000ull) * 1000ull);
        ov.vsec  = (int64_t)(prev / 1000ull);
        ov.vusec = (int64_t)((prev % 1000ull) * 1000ull);
        if (UAccess::CopyToUser(oldp, &ov, sizeof(ov)) != 0) return -14;
    }
    return 0;
}
}



namespace lsx {
int32_t alarm_getitimer(LinuxProcess* lp, uint64_t oldp) {
    LinuxItimerval64 ov;
    memset(&ov, 0, sizeof(ov));
    int slot = alarm_slot_of(lp);
    uint64_t now = Timer::GetRealMs64();
    uint64_t rem = 0;
    { SpinLockGuard g(g_alarm_lock); rem = alarm_remaining_ms_locked(slot, now); }
    ov.vsec  = (int64_t)(rem / 1000ull);
    ov.vusec = (int64_t)((rem % 1000ull) * 1000ull);
    if (slot >= 0) {
        ov.isec  = (int64_t)(g_alarm_interval[slot] / 1000ull);
        ov.iusec = (int64_t)((g_alarm_interval[slot] % 1000ull) * 1000ull);
    }
    if (oldp && UAccess::CopyToUser(oldp, &ov, sizeof(ov)) != 0) return -14;
    return 0;
}
}


// fire due real-time timers. runs from the 1 khz tick while the target may be
// parked in a syscall or spinning in ring-3 on any cpu.

static void ptimer_sweep();
void alarm_sweep() {
    ptimer_sweep();   // posix timers ride the same tick
    if (!g_alarm_live) return;
    uint64_t now = Timer::GetRealMs64();
    uint32_t pids[LINUX_MAX_PROCS]; int slots[LINUX_MAX_PROCS]; int n = 0;
    {
        SpinLockGuard g(g_alarm_lock);
        for (int i = 0; i < LINUX_MAX_PROCS; i++) {
            if (!g_alarm_pid[i] || now < g_alarm_deadline[i]) continue;
            pids[n] = g_alarm_pid[i]; slots[n] = i; n++;
            if (g_alarm_interval[i]) g_alarm_deadline[i] = now + g_alarm_interval[i];
            else {
                g_alarm_pid[i] = 0;
                if (g_alarm_live) g_alarm_live--;
            }
        }
    }
    for (int i = 0; i < n; i++) {
        LinuxProcess* p = LinuxSyscall::GetProcess(slots[i]);
        if (!p || !p->active || p->exited || p->pid != pids[i]) continue;
        plim::siginfo_set(p, 14, 0x80, 0, 0);
        sig_post(p, 14);   // SIGALRM
    }
}


// posix timers: create, set, get, overrun and delete were missing, and rt_sigtimedwait returned
// EAGAIN. one table for the system, swept on the 1 khz tick at ms resolution. a process's timers
// are deleted on exec and when its leader is freed; kurono.ptimer=0 restores ENOSYS.
namespace {
constexpr int PTIMER_MAX = 128;
struct PTimer {
    uint32_t used;          // 1 = allocated
    uint32_t owner_tgid;    // getpid() of the creator
    int      target_slot;   // LinuxProcess slot that gets the signal
    uint32_t target_pid;    // its pid, for revalidation against slot reuse
    int      signo;         // 0 = SIGEV_NONE
    int      clockid;
    uint64_t sigval;
    uint64_t deadline_ms;   // Timer::GetRealMs64 base; 0 = disarmed
    uint64_t interval_ms;
    uint32_t overrun;       // expiries folded into the queued signal
    uint32_t last_overrun;  // what timer_getoverrun reports
    uint32_t queued;        // signal posted, not yet taken
    Process* owner_leader;  // the creator's group leader: exec / exit tear it down
    Process* target_task;   // the signalled thread: its exit disarms the timer
};
PTimer g_ptimers[PTIMER_MAX];
Spinlock g_ptimer_lock;
uint32_t g_ptimer_armed = 0;   // armed entries: the sweep is free at 0
// rt_sigtimedwait: the set each parked waiter (by record slot) waits for. a
// signal in the set is BLOCKED (that is how sigwaitinfo is used), so the normal
// wake test never wakes it; sig_post_effects and sig_kill_a also look here.
volatile uint64_t g_sw_mask[LINUX_MAX_PROCS];
}

static bool ptimer_on() {
    static int8_t s = -1;
    if (s < 0) s = ls_boot_flag("kurono.ptimer=0") ? 0 : 1;
    return s != 0;
}

// is a thread group (tgid) still alive? the leader record carries pid == tgid.
static bool ptimer_owner_alive(uint32_t tgid) {
    LinuxProcess* q = lp_find_pid((int)tgid);
    return q && !q->exited;
}

// getpid() of the caller: the thread group leader's pid, as sys_getpid.
static uint32_t ptimer_tgid() {
    Process* t = Scheduler::GetCurrentProcess();
    if (t && t->is_user()) {
        Process* leader = region_owner(t);
        if (leader) return lpid_of_task(leader);
    }
    LinuxProcess* p = LinuxSyscall::Current();
    return p ? p->pid : 0;
}

static void ptimer_sweep() {
    if (!__atomic_load_n(&g_ptimer_armed, __ATOMIC_RELAXED)) return;
    uint64_t now = Timer::GetRealMs64();
    struct Fire { int slot; uint32_t pid; int sig; };
    Fire fires[16]; int n = 0;
    {
        SpinLockGuard g(g_ptimer_lock);
        for (int i = 0; i < PTIMER_MAX && n < 16; i++) {
            PTimer* t = &g_ptimers[i];
            if (!t->used || !t->deadline_ms || now < t->deadline_ms) continue;
            LinuxProcess* tp = LinuxSyscall::GetProcess(t->target_slot);
            uint64_t bit = (t->signo > 0 && t->signo < 64) ? (1ull << t->signo) : 0;
            // the last signal was taken some other way (a handler): a new one may queue
            if (t->queued && tp && bit && !(__atomic_load_n(&tp->sig_pending, __ATOMIC_ACQUIRE) & bit)) {
                t->last_overrun = t->overrun; t->queued = 0; t->overrun = 0;
            }
            if (t->interval_ms) {
                uint64_t late = now - t->deadline_ms;
                uint64_t k = late / t->interval_ms;   // whole periods missed
                t->deadline_ms += (k + 1) * t->interval_ms;
                if (t->queued) t->overrun += (uint32_t)(k + 1);
                else t->overrun += (uint32_t)k;
            } else {
                t->deadline_ms = 0;
                if (g_ptimer_armed) g_ptimer_armed--;
                if (t->queued) t->overrun++;
            }
            if (!bit || t->queued) continue;
            t->queued = 1;
            fires[n].slot = t->target_slot; fires[n].pid = t->target_pid; fires[n].sig = t->signo; n++;
        }
    }
    for (int i = 0; i < n; i++) {
        LinuxProcess* p = LinuxSyscall::GetProcess(fires[i].slot);
        if (!p || !p->active || p->exited || p->pid != fires[i].pid) continue;   // target gone: dropped
        sig_post(p, fires[i].sig);
    }
}

// user clock value (ms) -> Timer::GetRealMs64 base, the clocks sys_clock_gettime
// serves: realtime is the base seconds plus the same ms counter.
static uint64_t ptimer_abs_to_ms(int clockid, uint64_t user_ms) {
    if (clockid == 0 || clockid == 8) {
        uint64_t base = TimeManager::RealtimeBaseSeconds() * 1000ull;
        return user_ms > base ? user_ms - base : 1;
    }
    return user_ms ? user_ms : 1;
}

struct LinuxItimerspec64 { int64_t isec, insec, vsec, vnsec; };

static bool ts_to_ms(int64_t sec, int64_t nsec, uint64_t* out) {
    if (sec < 0 || nsec < 0 || nsec >= 1000000000ll) return false;
    uint64_t add = ((uint64_t)nsec + 999999ull) / 1000000ull;   // round up to the 1 ms tick
    if ((uint64_t)sec > (~0ull - add) / 1000ull) *out = ~0ull >> 2;
    else *out = (uint64_t)sec * 1000ull + add;
    return true;
}

namespace lsx {
int32_t ptimer_create(LinuxProcess* lp, int clockid, uint64_t sevp, uint64_t idp) {
    if (!ptimer_on()) return -38;
    if (!lp || !idp) return -14;
    // realtime, monotonic, boottime (+ the _ALARM forms). cpu-time clocks have no
    // accounting backend here.
    if (!(clockid == 0 || clockid == 1 || clockid == 7 || clockid == 8 || clockid == 9)) return -22;
    uint32_t tgid = ptimer_tgid();
    int signo = 14; uint64_t sigval = 0; int notify = 0; int tid = 0;
    bool have_ev = false;
    if (sevp) {
        uint8_t ev[64];
        if (UAccess::CopyFromUser(ev, sevp, sizeof(ev)) != 0) return -14;
        sigval = *(uint64_t*)&ev[0];
        signo  = *(int32_t*)&ev[8];
        notify = *(int32_t*)&ev[12];
        tid    = *(int32_t*)&ev[16];
        have_ev = true;
    }
    // SIGEV_SIGNAL 0, SIGEV_NONE 1, SIGEV_THREAD_ID 4 (SIGEV_THREAD 2 is libc's
    // business, the kernel refuses it as linux does).
    if (notify != 0 && notify != 1 && notify != 4) return -22;
    if (notify != 1 && (signo < 1 || signo > 63)) return -22;
    // SIGKILL and the job-control signals are not posted from the tick: their
    // effects (group stop/continue) need kls (sig_kill_b_needs_kls). refused here,
    // where linux would accept them.
    if (notify != 1 && (signo == 9 || (signo >= 18 && signo <= 22))) return -22;
    int target_slot = -1; uint32_t target_pid = 0; Process* target_task = nullptr;
    Process* me = Scheduler::GetCurrentProcess();
    Process* owner_leader = me ? region_owner(me) : nullptr;
    if (!owner_leader) owner_leader = me;
    if (notify == 4) {
        // the thread must be in the caller's thread group
        uint64_t f; g_proc_lock.LockIrqSave(&f);
        for (int i = 0; i < LINUX_MAX_PROCS; i++) {
            LinuxProcess* q = LinuxSyscall::GetProcess(i);
            if (!q || !q->active || q->exited || (int)q->pid != tid || !q->task) continue;
            Process* lead = region_owner(q->task);
            if (lead && lpid_of_task(lead) == tgid) { target_slot = i; target_pid = q->pid; target_task = q->task; }
            break;
        }
        g_proc_lock.UnlockIrqRestore(f);
        if (target_slot < 0) return -22;
    } else {
        LinuxProcess* lead = lp_find_pid((int)tgid);
        if (!lead) lead = lp;
        target_slot = LinuxSyscall::SlotOf(lead); target_pid = lead->pid; target_task = lead->task;
        if (target_slot < 0) return -22;
    }
    int id = -1;
    {
        SpinLockGuard g(g_ptimer_lock);
        for (int i = 0; i < PTIMER_MAX && id < 0; i++) if (!g_ptimers[i].used) id = i;
        if (id >= 0) Limits::Used(Limits::PTIMER, (uint32_t)id + 1);
        if (id < 0) {   // reclaim timers whose process is gone
            for (int i = 0; i < PTIMER_MAX; i++) {
                PTimer* t = &g_ptimers[i];
                if (!t->used || ptimer_owner_alive(t->owner_tgid)) continue;
                if (t->deadline_ms && g_ptimer_armed) g_ptimer_armed--;
                memset(t, 0, sizeof(*t));
                if (id < 0) id = i;
            }
        }
        if (id < 0) Limits::Full(Limits::PTIMER);
        if (id < 0) return -11;   // -EAGAIN, as linux on exhaustion
        PTimer* t = &g_ptimers[id];
        memset(t, 0, sizeof(*t));
        t->used = 1; t->owner_tgid = tgid; t->clockid = clockid;
        t->target_slot = target_slot; t->target_pid = target_pid;
        t->signo = (notify == 1) ? 0 : signo;
        t->sigval = have_ev ? sigval : (uint64_t)id;   // NULL sevp: sigval = the id
        t->owner_leader = owner_leader; t->target_task = target_task;
    }
    int32_t uid = id;
    if (UAccess::CopyToUser(idp, &uid, sizeof(uid)) != 0) {
        SpinLockGuard g(g_ptimer_lock);
        if (g_ptimers[id].owner_tgid == tgid) {   // a sibling may have armed it meanwhile
            if (g_ptimers[id].deadline_ms && g_ptimer_armed) g_ptimer_armed--;
            memset(&g_ptimers[id], 0, sizeof(PTimer));
        }
        return -14;
    }
    return 0;
}

// the caller's timer or null; g_ptimer_lock held.
static PTimer* ptimer_own(int id, uint32_t tgid) {
    if (id < 0 || id >= PTIMER_MAX) return nullptr;
    PTimer* t = &g_ptimers[id];
    return (t->used && t->owner_tgid == tgid) ? t : nullptr;
}

static void ptimer_cur(PTimer* t, uint64_t now, LinuxItimerspec64* o) {
    memset(o, 0, sizeof(*o));
    o->isec = (int64_t)(t->interval_ms / 1000ull); o->insec = (int64_t)((t->interval_ms % 1000ull) * 1000000ull);
    if (t->deadline_ms) {
        uint64_t rem = t->deadline_ms > now ? t->deadline_ms - now : 1;   // due: still armed
        o->vsec = (int64_t)(rem / 1000ull); o->vnsec = (int64_t)((rem % 1000ull) * 1000000ull);
    }
}

int32_t ptimer_settime(int id, int flags, uint64_t newp, uint64_t oldp) {
    if (!ptimer_on()) return -38;
    if (!newp) return -14;
    LinuxItimerspec64 nv;
    if (UAccess::CopyFromUser(&nv, newp, sizeof(nv)) != 0) return -14;
    uint64_t ival = 0, val = 0;
    if (!ts_to_ms(nv.isec, nv.insec, &ival) || !ts_to_ms(nv.vsec, nv.vnsec, &val)) return -22;
    uint32_t tgid = ptimer_tgid();
    LinuxItimerspec64 ov;
    {
        SpinLockGuard g(g_ptimer_lock);
        PTimer* t = ptimer_own(id, tgid);
        if (!t) return -22;
        uint64_t now = Timer::GetRealMs64();
        ptimer_cur(t, now, &ov);
        bool was = t->deadline_ms != 0;
        uint64_t dl = 0;
        if (val) {
            if (flags & 1) {   // TIMER_ABSTIME
                // the absolute value in ms of the timer's clock: ts_to_ms rounds
                // up (never early) and clamps a huge value to "never"
                dl = ptimer_abs_to_ms(t->clockid, val);
                if (dl <= now) dl = now ? now : 1;   // already passed: fires on the next tick
            } else {
                dl = (val > ~0ull - now) ? (~0ull >> 1) : now + val;
            }
        }
        t->deadline_ms = dl; t->interval_ms = dl ? ival : 0;
        t->overrun = 0;
        if (was && !dl && g_ptimer_armed) g_ptimer_armed--;
        if (!was && dl) g_ptimer_armed++;
    }
    if (oldp && UAccess::CopyToUser(oldp, &ov, sizeof(ov)) != 0) return -14;
    return 0;
}

int32_t ptimer_gettime(int id, uint64_t curp) {
    if (!ptimer_on()) return -38;
    uint32_t tgid = ptimer_tgid();
    LinuxItimerspec64 ov;
    {
        SpinLockGuard g(g_ptimer_lock);
        PTimer* t = ptimer_own(id, tgid);
        if (!t) return -22;
        ptimer_cur(t, Timer::GetRealMs64(), &ov);
    }
    if (!curp || UAccess::CopyToUser(curp, &ov, sizeof(ov)) != 0) return -14;
    return 0;
}

int32_t ptimer_getoverrun(int id) {
    if (!ptimer_on()) return -38;
    uint32_t tgid = ptimer_tgid();
    SpinLockGuard g(g_ptimer_lock);
    PTimer* t = ptimer_own(id, tgid);
    if (!t) return -22;
    return (int32_t)(t->last_overrun > 0x7fffffffu ? 0x7fffffffu : t->last_overrun);
}

int32_t ptimer_delete(int id) {
    if (!ptimer_on()) return -38;
    uint32_t tgid = ptimer_tgid();
    SpinLockGuard g(g_ptimer_lock);
    PTimer* t = ptimer_own(id, tgid);
    if (!t) return -22;
    if (t->deadline_ms && g_ptimer_armed) g_ptimer_armed--;
    memset(t, 0, sizeof(*t));
    return 0;
}

// rt_sigtimedwait takes a pending signal from the set or waits for one, filling siginfo including
// SI_TIMER, and returns -EINTR if an outside signal would act. the wait parks like poll and is
// registered with the poll waker. kurono.ptimer=0 keeps the old EAGAIN.
int32_t sig_timedwait(LinuxProcess* lp, uint64_t setp, uint64_t infop, uint64_t tsp, uint64_t setsize) {
    if (!ptimer_on()) return -11;
    if (!lp) return -11;
    int slot = LinuxSyscall::SlotOf(lp);
    if (slot < 0 || slot >= LINUX_MAX_PROCS) return -11;
    Process* task = lp->task;
    // every return of this call ends its wait state: a re-run after a park that
    // fails (a sibling unmapped the set) must not leave poll_blocking set for the
    // thread's next poll, or the set in g_sw_mask
    auto finish = [&]() {
        __atomic_store_n(&g_sw_mask[slot], 0ull, __ATOMIC_SEQ_CST);
        if (lp->poll_blocking) { lp->poll_blocking = false; if (task) poll_unregister(task); }
    };
    if (setsize != 8) { finish(); return -22; }
    uint64_t uset = 0;
    if (!setp || UAccess::CopyFromUser(&uset, setp, sizeof(uset)) != 0) { finish(); return -14; }
    uint64_t kset = sigset_from_user(uset) & ~((1ull << 9) | (1ull << 19) | 1ull);
    bool timed = false; uint64_t wait_ms = 0;
    if (tsp) {
        int64_t ts[2];
        if (UAccess::CopyFromUser(ts, tsp, sizeof(ts)) != 0) { finish(); return -14; }
        if (!ts_to_ms(ts[0], ts[1], &wait_ms)) { finish(); return -22; }
        timed = true;
    }
    for (;;) {
        uint64_t pend = __atomic_load_n(&lp->sig_pending, __ATOMIC_ACQUIRE) & kset;
        if (pend) {
            int sig = __builtin_ctzll(pend);
            uint64_t bit = 1ull << sig;
            uint8_t info[128]; memset(info, 0, sizeof(info));
            *(int32_t*)&info[0] = sig;
            *(int32_t*)&info[8] = -6;   // SI_TKILL unless a timer queued it
            {
                // the bit is taken under g_ptimer_lock: the sweep's "queued but
                // the bit is gone" test then never sees the gap between taking
                // the bit and claiming the timer's siginfo
                SpinLockGuard g(g_ptimer_lock);
                if (!(__atomic_fetch_and(&lp->sig_pending, ~bit, __ATOMIC_SEQ_CST) & bit)) continue;   // taken meanwhile
                for (int i = 0; i < PTIMER_MAX; i++) {
                    PTimer* t = &g_ptimers[i];
                    if (!t->used || !t->queued || t->signo != sig ||
                        t->target_slot != slot || t->target_pid != lp->pid) continue;
                    *(int32_t*)&info[8]  = -2;   // SI_TIMER
                    *(int32_t*)&info[16] = i;    // si_timerid
                    *(int32_t*)&info[20] = (int32_t)(t->overrun > 0x7fffffffu ? 0x7fffffffu : t->overrun);
                    *(uint64_t*)&info[24] = t->sigval;
                    t->last_overrun = t->overrun;
                    t->queued = 0; t->overrun = 0;
                    break;
                }
            }
            plim::SigInfo qi;
            if (plim::siginfo_take(slot, sig, &qi) && *(int32_t*)&info[8] != -2) {
                uint8_t b[32];
                plim::siginfo_bytes(qi, sig, b);
                memcpy(&info[8], &b[8], 24);
            }
            finish();
            if (infop && UAccess::CopyToUser(infop, info, sizeof(info)) != 0) return -14;
            return sig;
        }
        uint64_t now = Time::GetTicks();
        if (!lp->poll_blocking) {   // first pass of this wait: arm the deadline
            if (timed && wait_ms == 0) { finish(); return -11; }
            lp->poll_blocking = true;
            lp->poll_deadline_ms = timed ? now + wait_ms : 0xFFFFFFFFFFFFFFFFULL;
        }
        if (now >= lp->poll_deadline_ms) { finish(); return -11; }   // -EAGAIN
        // publish the set and the poll registration BEFORE the last pending
        // check: a post between that check and the park then finds the waker.
        __atomic_store_n(&g_sw_mask[slot], kset, __ATOMIC_SEQ_CST);
        if (task) poll_register_task_only(task);   // sig_post_effects wakes it by task
        if (__atomic_load_n(&lp->sig_pending, __ATOMIC_ACQUIRE) & kset) continue;
        if (poll_signal_deliverable(lp)) { finish(); return -4; }   // -EINTR: a handler runs
        uint32_t c = SMP::CpuIndex(); if (c >= SMP_MAX_CPUS) c = 0;
        if (g_x64_entry[c] && poll_try_deschedule(lp, 128)) return 0;   // parked; re-runs on wake
        // no park (bsp / no sibling): a short breath with the kls released
        if (c == 0) pump_ui_throttled();
        kls_relax_sleep_ms(1);
    }
}

// sig_kill_a / sig_post_effects: is slot parked in rt_sigtimedwait for sig?
bool sig_timedwait_wants(int slot, int sig) {
    if (slot < 0 || slot >= LINUX_MAX_PROCS || sig <= 0 || sig >= 64) return false;
    return (__atomic_load_n(&g_sw_mask[slot], __ATOMIC_ACQUIRE) >> sig) & 1;
}

// handler delivery of sig to (slot, pid): if a posix timer queued it, the
// SI_TIMER siginfo fields (bytes 8..31 of info) and the timer is free to queue
// again. no other lock may be held but kls (g_ptimer_lock is a leaf).
bool ptimer_take_siginfo(int slot, uint32_t pid, int sig, uint8_t* info) {
    memset(info, 0, 32);
    SpinLockGuard g(g_ptimer_lock);
    for (int i = 0; i < PTIMER_MAX; i++) {
        PTimer* t = &g_ptimers[i];
        if (!t->used || !t->queued || t->signo != sig || t->target_slot != slot || t->target_pid != pid) continue;
        *(int32_t*)&info[8]  = -2;   // SI_TIMER
        *(int32_t*)&info[16] = i;
        *(int32_t*)&info[20] = (int32_t)(t->overrun > 0x7fffffffu ? 0x7fffffffu : t->overrun);
        *(uint64_t*)&info[24] = t->sigval;
        t->last_overrun = t->overrun; t->queued = 0; t->overrun = 0;
        return true;
    }
    return false;
}

// execve of a group leader: its posix timers are deleted, as on linux (a
// periodic SIGALRM would otherwise kill the new image).
void ptimer_exec(Process* leader) {
    if (!leader) return;
    SpinLockGuard g(g_ptimer_lock);
    for (int i = 0; i < PTIMER_MAX; i++) {
        PTimer* t = &g_ptimers[i];
        if (!t->used || t->owner_leader != leader) continue;
        if (t->deadline_ms && g_ptimer_armed) g_ptimer_armed--;
        memset(t, 0, sizeof(*t));
    }
}

// a task's struct is being freed: its group's timers go (it was the leader), a
// timer aimed at it is disarmed. keyed by the Process*, cleared before reuse.
void ptimer_task_gone(Process* t) {
    if (!t) return;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {   // a waiter torn down while parked
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (q && q->task == t) __atomic_store_n(&g_sw_mask[i], 0ull, __ATOMIC_SEQ_CST);
    }
    SpinLockGuard g(g_ptimer_lock);
    for (int i = 0; i < PTIMER_MAX; i++) {
        PTimer* p = &g_ptimers[i];
        if (!p->used) continue;
        if (p->owner_leader == t) {
            if (p->deadline_ms && g_ptimer_armed) g_ptimer_armed--;
            memset(p, 0, sizeof(*p));
        } else if (p->target_task == t) {
            if (p->deadline_ms && g_ptimer_armed) g_ptimer_armed--;
            p->deadline_ms = 0; p->interval_ms = 0; p->target_task = nullptr;
        }
    }
}
}  // namespace lsx


// sessions, controlling terminals and job control. the pty table owns each tty's session and
// foreground group, so setsid drops the controlling tty by itself. here are the launch context,
// setsid and setpgid rules, tty signals to one group, stop and continue, and wait4 reports.


namespace lsx {
bool g_ptytrace = false;             // kurono.ptytrace=1
}

namespace lsx {
bool g_pty_legacy = false;           // kurono.pty=0: the old single-session console
}

bool LinuxSyscall::PtyLegacy() { return g_pty_legacy; }

void LinuxSyscall::SetPtyLegacy(bool legacy) { g_pty_legacy = legacy; if (legacy == false) {} }

void LinuxSyscall::SetPtyTrace(bool on) { g_ptytrace = on; }



int lp_slot_of(const LinuxProcess* p) { return LinuxSyscall::SlotOf(p); }   // the table slot, not pid-100 (pids are monotonic now)



extern bool g_conn_park;   // kurono.connpark=0: the old ring-0 connect wait (defined below)


// blocking AF_INET connect keeps per-task state in a side table because the call restarts after
// a park. re-entry must not call Connect again, re-arm the deadline or log; keyed by the
// linux process slot and cleared on exit.
struct ConnWaitState {
    Process* task;
    int      fd;
    int      backend;       // bridge socket slot at the first entry
    uint32_t instance;      // that slot's instance id (slot reuse detection)
    uint64_t deadline_ms;   // absolute, armed on the FIRST entry (Scheduler::NowMs)
};

static ConnWaitState g_conn_wait[LINUX_MAX_PROCS];

static Spinlock      g_conn_wait_lock;



namespace lsx {
bool conn_wait_get(int slot, Process* t, int* fd, int* backend, uint32_t* inst,
                          uint64_t* dl) {
    if (slot < 0 || slot >= LINUX_MAX_PROCS || !t) return false;
    SpinLockGuard g(g_conn_wait_lock);
    ConnWaitState* e = &g_conn_wait[slot];
    if (e->task != t) return false;
    if (fd) *fd = e->fd;
    if (backend) *backend = e->backend;
    if (inst) *inst = e->instance;
    if (dl) *dl = e->deadline_ms;
    return true;
}
}

namespace lsx {
void conn_wait_set(int slot, Process* t, int fd, int backend, uint32_t inst, uint64_t dl) {
    if (slot < 0 || slot >= LINUX_MAX_PROCS || !t) return;
    SpinLockGuard g(g_conn_wait_lock);
    ConnWaitState* e = &g_conn_wait[slot];
    e->task = t; e->fd = fd; e->backend = backend; e->instance = inst; e->deadline_ms = dl;
}
}

namespace lsx {
void conn_wait_clear(int slot) {
    if (slot < 0 || slot >= LINUX_MAX_PROCS) return;
    SpinLockGuard g(g_conn_wait_lock);
    g_conn_wait[slot].task = nullptr;
    g_conn_wait[slot].fd = -1;
    g_conn_wait[slot].backend = -1;
    g_conn_wait[slot].instance = 0;
    g_conn_wait[slot].deadline_ms = 0;
}
}

void conn_wait_clear_task(Process* t) {
    if (!t) return;
    SpinLockGuard g(g_conn_wait_lock);
    for (int i = 0; i < LINUX_MAX_PROCS; i++)
        if (g_conn_wait[i].task == t) {
            g_conn_wait[i].task = nullptr; g_conn_wait[i].fd = -1;
            g_conn_wait[i].backend = -1; g_conn_wait[i].instance = 0; g_conn_wait[i].deadline_ms = 0;
        }
}


// a pending signal that ACTS (same policy sig_post uses): an ignored or
// default-ignore signal must not interrupt a parked connect.

namespace lsx {
bool conn_signal_acts(LinuxProcess* lp) {
    if (!lp) return false;
    uint64_t d = __atomic_load_n(&lp->sig_pending, __ATOMIC_ACQUIRE) &
                 ~__atomic_load_n(&lp->sig_blocked, __ATOMIC_ACQUIRE);
    while (d) {
        int sig = __builtin_ctzll(d);
        d &= d - 1;
        if (sig > 0 && sig < 64 && sig_wakes_waiter(lp, sig)) return true;
    }
    return false;
}
}


// wait for an in-flight connect: returns the result, -110 at the deadline or -4 on a signal.
// registration is before the state check so a completion cannot be missed. a park-restart wait
// clock keeps the absolute deadline in a side table, one per task.
struct WaitClock {
    Process* task;
    uint8_t  kind;
    uint64_t deadline_ms;
    uint64_t aux;        // progress across a park restart (pty write bytes)
};

static WaitClock g_wait_clock[LINUX_MAX_PROCS];

static Spinlock  g_wait_clock_lock;



namespace lsx {
uint64_t wait_clock_arm(int slot, Process* t, uint8_t kind, uint64_t ms) {
    if (slot < 0 || slot >= LINUX_MAX_PROCS || !t) return Scheduler::NowMs() + ms;
    SpinLockGuard g(g_wait_clock_lock);
    WaitClock* e = &g_wait_clock[slot];
    if (e->task == t && e->kind == kind && e->deadline_ms) return e->deadline_ms;
    e->task = t; e->kind = kind; e->aux = 0;
    e->deadline_ms = Scheduler::NowMs() + ms;
    return e->deadline_ms;
}
}

static bool wait_clock_get(int slot, Process* t, uint8_t kind, uint64_t* dl) {
    if (slot < 0 || slot >= LINUX_MAX_PROCS || !t) return false;
    SpinLockGuard g(g_wait_clock_lock);
    WaitClock* e = &g_wait_clock[slot];
    if (e->task != t || e->kind != kind) return false;
    if (dl) *dl = e->deadline_ms;
    return true;
}

static bool wait_clock_get_aux(int slot, Process* t, uint8_t kind, uint64_t* dl, uint64_t* aux) {
    if (slot < 0 || slot >= LINUX_MAX_PROCS || !t) return false;
    SpinLockGuard g(g_wait_clock_lock);
    WaitClock* e = &g_wait_clock[slot];
    if (e->task != t || e->kind != kind) return false;
    if (dl) *dl = e->deadline_ms;
    if (aux) *aux = e->aux;
    return true;
}

static void wait_clock_set_aux(int slot, Process* t, uint8_t kind, uint64_t aux, uint64_t dl) {
    if (slot < 0 || slot >= LINUX_MAX_PROCS || !t) return;
    SpinLockGuard g(g_wait_clock_lock);
    WaitClock* e = &g_wait_clock[slot];
    if (e->task != t || e->kind != kind) return;
    e->aux = aux;
    e->deadline_ms = dl;
}

namespace lsx {
void wait_clock_clear(int slot) {
    if (slot < 0 || slot >= LINUX_MAX_PROCS) return;
    SpinLockGuard g(g_wait_clock_lock);
    g_wait_clock[slot].task = nullptr;
    g_wait_clock[slot].kind = 0;
    g_wait_clock[slot].deadline_ms = 0;
    g_wait_clock[slot].aux = 0;
}
}

void wait_clock_clear_task(Process* t) {
    if (!t) return;
    SpinLockGuard g(g_wait_clock_lock);
    for (int i = 0; i < LINUX_MAX_PROCS; i++)
        if (g_wait_clock[i].task == t) {
            g_wait_clock[i].task = nullptr; g_wait_clock[i].kind = 0;
            g_wait_clock[i].deadline_ms = 0; g_wait_clock[i].aux = 0;
        }
}



namespace lsx {
int32_t conn_wait_loop(LinuxProcess* lp, int fd, int slot, uint64_t deadline_ms) {
    int backend = lp->fds[fd].backend_fd;
    bool ap_park = g_conn_park && SMP::CpuIndex() != 0;
    for (;;) {
        if (conn_signal_acts(lp)) {
            if (ap_park) poll_unregister(lp->task);
            conn_wait_clear(slot);
            return -4;   // -EINTR; the boundary delivers the signal
        }
        if (ap_park) poll_register_fdlist(lp->task, lp, &fd, 1);
        int r = LinuxNetBridge::ConnectPoll(backend);
        if (r != -115) {
            if (ap_park) poll_unregister(lp->task);
            conn_wait_clear(slot);
            return r;
        }
        if (Scheduler::NowMs() >= deadline_ms) {
            if (ap_park) poll_unregister(lp->task);
            conn_wait_clear(slot);
            return -110;   // -ETIMEDOUT at the FIRST entry's deadline
        }
        if (SMP::CpuIndex() == 0) {
            LinuxNetBridge::PumpTick();
            pump_ui_throttled();
        } else if (ap_park && poll_try_deschedule(lp, 42)) {
            // release the only program cpu while a connect waits, or a wait for the whole
            // deadline starves every ready thread. the in-flight state stays; re-entry resumes
            // this loop at once.
            Scheduler::WakeLatNoteConnPark();
            return 0;
        }
        if (ap_park) poll_unregister(lp->task);
        kls_relax_sleep_ms(1);
    }
}
}



LinuxProcess* lp_find_pid(int pid) {
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (q && q->active && (int)q->pid == pid && !lsx::proc_told(i)) return q;
    }
    return nullptr;
}


// the launch context of one kernel proc: its Terminal window's pair (term) and the console
// capture pair (cap) the shell builtins read their program's output from.
struct LaunchCtx { Process* who; int term; int cap; int bridge; };

static LaunchCtx g_launch[16];

static Spinlock  g_launch_lock;

static LaunchCtx* launch_find(Process* who, bool create) {
    if (!who) return nullptr;
    SpinLockGuard g(g_launch_lock);
    for (int i = 0; i < 16; i++) if (g_launch[i].who == who) return &g_launch[i];
    if (!create) return nullptr;
    for (int i = 0; i < 16; i++) if (!g_launch[i].who) {
        g_launch[i].who = who; g_launch[i].term = -1; g_launch[i].cap = -1; g_launch[i].bridge = -1;
        return &g_launch[i];
    }
    return nullptr;
}

void LinuxSyscall::SetTerminalTty(int t) {
    LaunchCtx* c = launch_find(Scheduler::GetCurrentProcess(), t >= 0);
    if (c) c->term = t;
}

void LinuxSyscall::SetBridgeTty(int t) {
    LaunchCtx* c = launch_find(Scheduler::GetCurrentProcess(), t >= 0);
    if (c) c->bridge = t;
}

int LinuxSyscall::BridgeTty() {
    LaunchCtx* c = launch_find(Scheduler::GetCurrentProcess(), false);
    return c ? c->bridge : -1;
}

int LinuxSyscall::TerminalTty() {
    LaunchCtx* c = launch_find(Scheduler::GetCurrentProcess(), false);
    return c ? c->term : -1;
}



static void std_fd_pty(LinuxFd* f, int t, int which) {
    static const char* names[3] = { "/dev/stdin", "/dev/stdout", "/dev/stderr" };
    f->type = LFD_PTY_SLAVE;
    f->backend_fd = t;
    (void)names;
    { char num[16]; ls_itoa(t, num, 10); char pth[40]; ls_scpy(pth, "/dev/pts/", sizeof(pth)); ls_cat(pth, num, sizeof(pth)); fd_set_path(f, pth); }   // readlink /proc/self/fd/N names the tty
    f->flags = L_O_RDWR;
    f->offset = 0;
    f->open = true;
}


// a program a KERNEL proc launches starts a new session of its own (setsid), so no tty
// signal can ever reach it by accident. what it gets for stdio: its Terminal window's pair
// (which then becomes its controlling tty), else the calling proc's console capture pair,
// else the serial-only console (the desktop launch: no tty at all).

void apply_launch_ctx(LinuxProcess* p) {
    if (g_pty_legacy) return;
    Process* me = Scheduler::GetCurrentProcess();
    if (!me || !me->is_kernel_proc) return;       // a fork/clone from a user task inherits
    p->sid = p->pid; p->pgid = p->pid; p->is_session_leader = true; p->ctty_pgrp = -1;
    LaunchCtx* c = launch_find(me, false);
    int t = -1; bool ctty = false;
    if (c) {
        if (c->term >= 0 && Kpty::Valid(c->term)) { t = c->term; ctty = true; }
        else if (c->bridge >= 0 && Kpty::Valid(c->bridge)) t = c->bridge;   // the exec bridge: stdio only
        else if (c->cap >= 0 && Kpty::Valid(c->cap)) t = c->cap;
    }
    if (t < 0) return;
    for (int i = 0; i < 3; i++) std_fd_pty(&p->fds[i], t, i);
    Kpty::SlaveRef(t, 3);
    if (ctty) {
        Kpty::SetSession(t, (int)p->sid, (int)p->pgid);
        p->ctty_pgrp = (int)p->pgid;
    }
}


// console capture: a per-kernel-proc pty pair replaces the one global ring, so two terminals'
// commands can never clear or mix each other's output.

bool LinuxSyscall::HasConsoleOutput() {
    if (g_pty_legacy) return console_head != console_tail;
    LaunchCtx* c = launch_find(Scheduler::GetCurrentProcess(), false);
    return c && c->cap >= 0 && Kpty::MasterHasData(c->cap);
}

int LinuxSyscall::ReadConsoleOutput(char* buf, int max_len) {
    if (g_pty_legacy) {
        int read = 0;
        while (read < max_len && console_head != console_tail) {
            buf[read++] = console_buf[console_tail];
            console_tail = (console_tail + 1) % CONSOLE_BUF_SIZE;
        }
        return read;
    }
    LaunchCtx* c = launch_find(Scheduler::GetCurrentProcess(), false);
    if (!c || c->cap < 0 || max_len <= 0) return 0;
    return Kpty::MasterRead(c->cap, (uint8_t*)buf, max_len);
}

void LinuxSyscall::ClearConsoleOutput() {
    if (g_pty_legacy) { console_head = 0; console_tail = 0; return; }
    LaunchCtx* c = launch_find(Scheduler::GetCurrentProcess(), true);
    if (!c) { console_head = 0; console_tail = 0; return; }
    if (c->cap < 0 || !Kpty::Valid(c->cap)) c->cap = Kpty::Alloc(80, 25, Kpty::F_CAPTURE);
    else Kpty::Reset(c->cap, 80, 25);
}


// process groups and sessions

// is any live process in group `pgid` a member of session `sid`?

namespace lsx {
bool pgrp_in_session(int pgid, int sid) {
    // an exited child nobody has waited for yet (a zombie) is still a member,
    // as on linux. without it, `ls | wc -l` in an interactive ash lost the race
    // when ls exited before the shell's setpgid/tcsetpgrp for the pipeline:
    // "can't set tty process group: No such process" and no output
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (q && q->active && (g_pgrp_zombies || !q->exited) && (int)q->pgid == pgid && (int)q->sid == sid) return true;
    }
    return false;
}
}

// POSIX 2.2.2.52: a group is orphaned when no member has a parent in another group of the
// same session.

static bool pgrp_orphaned(int pgid) {
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* m = LinuxSyscall::GetProcess(i);
        if (!m || !m->active || m->exited || (int)m->pgid != pgid) continue;
        LinuxProcess* par = lp_find_pid((int)m->ppid);
        if (par && !par->exited && (int)par->pgid != pgid && par->sid == m->sid) return false;
    }
    return true;
}



int LinuxSyscall::SessionMembers(int sid) {
    int n = 0;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = &procs[i];
        if (q->active && !q->exited && (int)q->sid == sid && !(q->task && q->task->is_thread())) n++;
    }
    return n;
}


// job control: stop / continue
// a stopped thread group sits Blocked (sleep_ticks 0: no timer wake) on the saved syscall-exit
// frame of each thread; SIGCONT and SIGKILL are the only ways out. a thread parks at its next
// syscall boundary (DeliverPendingSignals), which is where every signal is taken here.

uint8_t g_job_stopped[LINUX_MAX_PROCS];   // this record's thread group is stopped

uint8_t g_job_stopsig[LINUX_MAX_PROCS];   // leader record: the stop signal

uint8_t g_job_report[LINUX_MAX_PROCS];    // leader record: 1 stop not yet waited for, 2 continue

uint8_t g_wait_opts[LINUX_MAX_PROCS];     // a blocked wait4's options, by the parent's record

static const uint64_t STOP_SIGS_MASK = (1ull << 19) | (1ull << 20) | (1ull << 21) | (1ull << 22);



static int job_leader_slot(LinuxProcess* p) {
    int best = lp_slot_of(p);
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (q && q->active && q->fds == p->fds && q->task && !q->task->is_thread()) return i;
    }
    return best;
}


// tell a parent blocked in wait4(WUNTRACED/WCONTINUED) that a child changed state: its wait is
// re-run (rip back onto the syscall instruction) and finds the report.

static void job_notify_parent(LinuxProcess* leader) {
    LinuxProcess* par = lp_find_pid((int)leader->ppid);
    if (!par || !par->task) return;
    Process* pt = par->task;
    int ps = lp_slot_of(par);
    if (ps < 0 || ps >= LINUX_MAX_PROCS) return;
    if (!pt->waiting_for_child || !(g_wait_opts[ps] & (2 | 8))) return;
    // the handshake fields are guarded by proc_lock. the helper rechecks the waiter's arm under
    // that lock.
    if (!proc_wait_clear_stop(pt, leader->pid)) return;
    uint64_t sf; Scheduler::StateLock(&sf);
    if (wake_blocked_claim(pt)) { pt->sleep_ticks = 0; wake_publish_ready(pt); }
    Scheduler::StateUnlock(sf);
    Scheduler::KickIdleCpu();
}



static void job_stop_group(LinuxProcess* p, int sig) {
    int ls = job_leader_slot(p);
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (q && q->active && !q->exited && q->fds == p->fds) g_job_stopped[i] = 1;
    }
    if (ls >= 0 && ls < LINUX_MAX_PROCS) {
        g_job_stopsig[ls] = (uint8_t)sig;
        g_job_report[ls] = 1;
        LinuxProcess* lead = LinuxSyscall::GetProcess(ls);
        if (lead) job_notify_parent(lead);
    }
}


// SIGCONT takes effect when it is SENT (prepare_signal in linux): every thread of the group
// is released, and stop signals still pending are discarded.

static void job_continue_group(LinuxProcess* target) {
    if (!target) return;
    bool any = false;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (!q || !q->active || q->fds != target->fds) continue;
        __atomic_and_fetch(&q->sig_pending, ~STOP_SIGS_MASK, __ATOMIC_SEQ_CST);
        if (g_job_stopped[i]) {
            g_job_stopped[i] = 0;
            any = true;
            Process* qt = q->task;
            if (qt) {
                uint64_t sf; Scheduler::StateLock(&sf);
                if (wake_blocked_claim(qt)) { qt->sleep_ticks = 0; wake_publish_ready(qt); }
                Scheduler::StateUnlock(sf);
            }
        }
    }
    if (any) {
        Scheduler::KickIdleCpu();
        int ls = job_leader_slot(target);
        if (ls >= 0 && ls < LINUX_MAX_PROCS) {
            g_job_report[ls] = 2;
            LinuxProcess* lead = LinuxSyscall::GetProcess(ls);
            if (lead) job_notify_parent(lead);
        }
    }
}


// park the calling thread until its group is continued. its syscall-exit frame is already
// saved. returns true when the cpu switched away, so `frame` now belongs to another task.
// returns false when it ran in place because nothing else was ready to run, and the group is
// running again.

static bool job_park_current(LinuxProcess* p, InterruptFrame* frame) {
    Process* task = p ? p->task : nullptr;
    int slot = lp_slot_of(p);
    if (!task || slot < 0 || slot >= LINUX_MAX_PROCS || !frame) return false;
    for (;;) {
        { uint64_t sf; Scheduler::StateLock(&sf); Scheduler::SetLiveState(task, Process_Blocked); task->sleep_ticks = 0; Scheduler::StateUnlock(sf); }
        if (!g_job_stopped[slot]) {      // SIGCONT landed before the Blocked commit: undo
            uint64_t sf; Scheduler::StateLock(&sf);
            Scheduler::SetLiveState(task, Process_Running); task->sleep_ticks = 0;
            Scheduler::StateUnlock(sf);
            return false;
        }
        if (switch_to_ready_user(frame)) return true;
        if (SMP::CpuIndex() != 0 && Scheduler::ApResumable(task)) {
            bool park_ok = false;
            {
                uint64_t sf; Scheduler::StateLock(&sf);
                if (__atomic_load_n((int*)&task->state, __ATOMIC_RELAXED) == (int)Process_Blocked) {
                    task->last_run_cpu = (uint8_t)SMP::CpuIndex();
                    task->released_ms  = Scheduler::NowMs();
                    park_ok = true;
                }
                Scheduler::StateUnlock(sf);
            }
            if (park_ok) {
                Scheduler::ReleaseOnCpu(task);
                SMP::ApIdleFrame(frame);
                current_frame_rewritten = true;
                return true;
            }
        }
        // nobody else to run: wait in place (the bsp of the old mode), pumping the desktop so
        // the keyboard that will send SIGCONT keeps working.
        { uint64_t sf; Scheduler::StateLock(&sf); Scheduler::SetLiveState(task, Process_Running); task->sleep_ticks = 0; Scheduler::StateUnlock(sf); }
        while (g_job_stopped[slot]) {
            if (SMP::CpuIndex() == 0) pump_ui_throttled();
            if (g_job_park && SMP::CpuIndex() == 0) Scheduler::SleepMs(1);   // yield the bsp, not a 2 ms spin
            else kls_relax_sleep_ms(2);
            if (task->state == Process_Terminated) return false;
        }
        return false;
    }
}


// __tty_check_change: a background process of the tty's session that reads (SIGTTIN) or sets
// its state (SIGTTOU) is stopped; an ignored/blocked signal lets the call through (EIO for a
// read), an orphaned group gets EIO. returns 0 to proceed, -5 EIO, or 1 = "signal posted:
// restart the call after the stop".

static bool sig_ignored_or_blocked(LinuxProcess* p, int sig) {
    if (p->sig_blocked & (1ull << sig)) return true;
    Process* leader = p->task ? region_owner(p->task) : nullptr;
    LinuxSigaction a;
    return leader && sig_action_get(leader, sig, &a) && a.handler == 1;   // copy under g_sig_lock
}

// does posting `sig` to p have to end p's wait (sig_post)? SIGKILL / SIGSTOP
// always; otherwise not when blocked, not when SIG_IGN, and not for SIG_DFL of
// the default-ignore signals (SIGCHLD 17, SIGCONT 18 - its continue is done at
// send time, SIGURG 23, SIGWINCH 28). a handler or a fatal / stop default
// does.

namespace lsx {
bool sig_wakes_waiter(LinuxProcess* p, int sig) {
    if (sig == 9 || sig == 19) return true;
    if (p->sig_blocked & (1ull << sig)) return false;
    Process* leader = p->task ? region_owner(p->task) : nullptr;
    LinuxSigaction a;
    uint64_t h = (leader && sig_action_get(leader, sig, &a)) ? a.handler : 0;   // copy
    if (h == 1) return false;                       // SIG_IGN
    if (h == 0 && (sig == 17 || sig == 18 || sig == 23 || sig == 28)) return false;
    return true;
}
}


// the signal kills p when delivered: SIGKILL, or no handler and a terminating
// default action (everything but the ignore, stop and continue defaults).

bool sig_is_fatal_default(LinuxProcess* p, int sig) {
    if (sig == 9) return true;
    if (sig == 17 || sig == 18 || sig == 19 || sig == 20 || sig == 21 || sig == 22 ||
        sig == 23 || sig == 28) return false;
    if (p->sig_blocked & (1ull << sig)) return false;
    Process* leader = p->task ? region_owner(p->task) : nullptr;
    LinuxSigaction a;
    return !leader || !sig_action_get(leader, sig, &a) || a.handler == 0;   // copy
}



static int tty_check_change(LinuxProcess* p, int t, int sig) {
    if (g_pty_legacy || !Kpty::Valid(t)) return 0;
    int group = 0, ret = 0;
    {
        // the job-control walks (pgrp_orphaned/lp_find_pid) and the handler
        // lookup are proc_lock + sig state now that this runs without kls. the
        // post is NOT made here: job_continue_group's parent handshake takes the
        // same non-recursive g_proc_lock. the pair lock sits below proc_lock
        // (kls -> proc -> pair); g_sig_lock nests the same way.
        uint64_t f;
        lsx::g_proc_lock.LockIrqSave(&f);
        int sid = Kpty::SessionOf(t);
        if (sid == (int)p->sid && p->sid != 0) {
            int fg = Kpty::ForegroundPgrp(t);
            if (fg > 0 && (int)p->pgid != fg) {
                if (sig_ignored_or_blocked(p, sig)) ret = (sig == 21) ? -5 : 0;
                else if (pgrp_orphaned((int)p->pgid)) ret = -5;
                else { group = (int)p->pgid; ret = 1; }
            }
        }
        lsx::g_proc_lock.UnlockIrqRestore(f);
    }
    if (group > 0) {
        // the in-kernel SignalGroup is one of the kls-held fan-out walkers: its targets
        // must not be reaped mid-walk. from the elided ioctl kls is not held, so take it
        // just for the post.
        bool need = !LinuxSyscall::KlsHeldHere();
        if (need) kls_lock();
        LinuxSyscall::SignalGroup(group, sig);
        if (need) kls_unlock();
    }
    return ret;
}


// tty signal fan-out

// the controlling tty of `sid` went away: SIGHUP then SIGCONT to every process of the
// session (the leader is what linux signals; the rest cover a shell that exits without
// hanging its jobs up).

void LinuxSyscall::TtyHangupSession(int sid) {
    if (sid <= 0) return;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < LINUX_MAX_PROCS; i++) {
            LinuxProcess* q = &procs[i];
            if (!q->active || q->exited || (int)q->sid != sid) continue;
            if (q->task && q->task->is_thread()) continue;
            sig_post(q, pass == 0 ? 1 : 18);     // SIGHUP, then SIGCONT
        }
    }
}


// a session leader exiting releases its controlling tty and hangs up the foreground group
// (disassociate_ctty(on_exit)).

void LinuxSyscall::SessionLeaderExit(int pid_idx) {
    if (g_pty_legacy || pid_idx < 0 || pid_idx >= LINUX_MAX_PROCS) return;
    LinuxProcess* p = &procs[pid_idx];
    if (!p->is_session_leader || p->sid != p->pid) return;
    int t = Kpty::FindBySession((int)p->sid);
    if (t < 0) return;
    int fg = Kpty::ForegroundPgrp(t);
    Kpty::ClearSession(t);
    if (fg > 0) {
        for (int i = 0; i < LINUX_MAX_PROCS; i++) {
            LinuxProcess* q = &procs[i];
            if (!q->active || q->exited || i == pid_idx || (int)q->pgid != fg) continue;
            if (q->task && q->task->is_thread()) continue;
            sig_post(q, 1);
            sig_post(q, 18);
        }
    }
}


// poll wake for a pty object: kind 0 = slave readable, 1 = master readable

void LinuxSyscall::PtyWake(int t, int kind) {
    poll_wake_key(poll_obj_key(kind == 0 ? 5 : 6, t));
}



// signals whose DEFAULT action is "ignore" (no handler => nothing happens).
// SIGCHLD(17) SIGCONT(18) SIGURG(23) SIGWINCH(28). everything else fatal by
// default.

bool sig_default_ignore(int sig) {
    return sig == 17 || sig == 18 || sig == 23 || sig == 28;
}



// the signal frame writes are page-table writes on a live address space, so they take its mm lock
// before the sleep and scheduler locks. this can run from the AP timer with interrupts off, so
// acquire with IF on and restore it; the fast try handles the reentrant case.
namespace {
struct SigMmGuard {
    uint64_t as;
    bool held;
    explicit SigMmGuard(uint64_t a) : as(a), held(false) {
        if (!a) return;
        if (lsx::mm_trylock_as(a)) { held = true; return; }
        uint64_t fl;
        __asm__ __volatile__("pushfq; popq %0; sti" : "=r"(fl) :: "cc", "memory");
        held = lsx::mm_lock_as(a);
        __asm__ __volatile__("pushq %0; popfq" :: "r"(fl) : "cc", "memory");
    }
    ~SigMmGuard() { if (held) lsx::mm_unlock_as(as); }
    SigMmGuard(const SigMmGuard&) = delete;
    SigMmGuard& operator=(const SigMmGuard&) = delete;
};
}  // namespace

// is this the caller's own memory, reachable through the loaded page tables?
static bool sig_own_memory(Process* task) {
    return task == Scheduler::GetCurrentProcess() && task->is_user() &&
           KernelVMM::GetCurrentAddressSpace() == task->address_space;
}

// copy kernel bytes out to a user address. the running task uses the checked user copy; a sleeper
// woken on another cpu is written through its physical alias, so the page must belong to the task
// and be writable. otherwise a stack pointer in the kernel half could write kernel memory.
static bool sig_write_user(Process* task, uint64_t va, const void* src, uint64_t n) {
    if (sig_own_memory(task)) return UAccess::CopyToUser(va, src, n) == 0;
    if (!UAccess::AccessOk(va, n)) return false;
    // hold the target address space mm across every mapping and phys store, so an
    // elided munmap cannot release the frame between them.
    SigMmGuard mmg(task->address_space);
    const uint8_t* s = (const uint8_t*)src;
    for (uint64_t i = 0; i < n;) {
        uint64_t a = va + i, k = PAGE_SIZE - (a & 0xFFFULL);
        if (k > n - i) k = n - i;
        if (!proc_ensure_user_page(task, nullptr, a)) return false;
        uint64_t phys = KernelVMM::QueryMappingInAddressSpace(task->address_space, a & ~0xFFFULL);
        if (!phys) return false;
        memcpy((uint8_t*)PMM::PhysToVirt(phys & ~0xFFFULL) + (a & 0xFFFULL), s + i, (size_t)k);   // direct map
        i += k;
    }
    return true;
}


// read user bytes into a kernel buffer, only from pages the program itself may read:
// rt_sigreturn follows pointers in a frame the program wrote.

namespace lsx {
bool sig_read_user(Process* task, uint64_t va, void* dst, uint64_t n) {
    if (sig_own_memory(task)) return UAccess::CopyFromUser(dst, va, n) == 0;
    if (!UAccess::AccessOk(va, n)) return false;
    SigMmGuard mmg(task->address_space);   // race 9: same window on the read
    uint8_t* d = (uint8_t*)dst;
    for (uint64_t i = 0; i < n;) {
        uint64_t a = va + i, k = PAGE_SIZE - (a & 0xFFFULL);
        if (k > n - i) k = n - i;
        uint64_t fl = KernelVMM::QueryPageFlagsInAddressSpace(task->address_space, a & ~0xFFFULL);
        uint64_t phys = KernelVMM::QueryMappingInAddressSpace(task->address_space, a & ~0xFFFULL);
        if (!phys || !(fl & PTE_PRESENT) || !(fl & PTE_USER)) return false;
        memcpy(d + i, (const uint8_t*)PMM::PhysToVirt(phys & ~0xFFFULL) + (a & 0xFFFULL), (size_t)k);
        i += k;
    }
    return true;
}
}


// the rt sigframe is pretcode, ucontext and siginfo, and mcontext sits at
// ucontext+40. the handler enters at pretcode, so its ret pops the restorer and
// leaves RSP at ucontext.

struct SigAltSnap { uint64_t sp, size; uint32_t flags; bool have; };

// the interrupted fpu state goes into the sigframe as a 512 byte fxsave image
// pointed to by sigcontext.fpstate. kurono.fxeager=0 builds the old frame.
extern bool g_sched_fx_eager;
static const int MC_FPSTATE = 184;
static const int SIG_FXSAVE_BYTES = 512;

static bool sig_build_frame(InterruptFrame* frame, Process* task, int sig,
                            const LinuxSigaction* act, uint64_t blocked_before,
                            const SigAltSnap* alt_snap = nullptr, bool alt_disarmed = false,
                            const uint8_t* tinfo = nullptr, const lsx::SyncSignal* sync = nullptr) {
    uint64_t sp = frame->rsp;
    // SA_ONSTACK with an armed alternate stack that we are not already on: the
    // frame goes at the top of the alternate stack, no red zone to skip. an
    // alt_snap is the sleep waker's pre-copy (it must not take g_sigalt_lock
    // under the sleep/sched locks)
    uint64_t alt_sp = 0, alt_size = 0; uint32_t alt_flags = 0;
    bool have_alt = alt_snap ? (alt_snap->have && !(alt_snap->flags & L_SS_DISABLE) && alt_snap->size)
                             : (sigalt_get(task, &alt_sp, &alt_size, &alt_flags) &&
                                !(alt_flags & L_SS_DISABLE) && alt_size);
    if (alt_snap) { alt_sp = alt_snap->sp; alt_size = alt_snap->size; alt_flags = alt_snap->flags; }
    bool on_alt = have_alt && sigalt_on(frame->rsp, alt_sp, alt_size);
    if (have_alt && (act->flags & L_SA_ONSTACK) && !on_alt) {
        sp = alt_sp + alt_size;
        if ((alt_flags & L_SS_AUTODISARM) && !alt_disarmed) sigalt_set(task, 0, 0, 0);
    } else {
        sp -= 128;                   // skip the red zone
    }
    uint64_t fp_addr = 0;
    if (g_sched_fx_eager) {
        sp -= SIG_FXSAVE_BYTES; sp &= ~0x3FULL; fp_addr = sp;   // fxsave image, 64-aligned like linux
    }
    sp -= 128; uint64_t info_addr = sp;             // siginfo_t
    sp -= UC_SIZE; uint64_t uc_addr = sp;           // ucontext_t
    uc_addr &= ~0xFULL;                              // 16-align the ucontext
    uint64_t pretcode_addr = uc_addr - 8;            // handler entry RSP

    // siginfo: zeroed, si_signo set.
    uint8_t info[128]; memset(info, 0, sizeof(info));
    *(int32_t*)&info[0] = sig;
    // a posix timer's signal: si_code SI_TIMER, si_timerid, si_overrun, si_value
    if (tinfo) memcpy(&info[8], &tinfo[8], 24);
    if (sync) {   // raised by the thread itself: code, address, and for SIGSYS the call
        *(int32_t*)&info[4] = sync->err_no;
        *(int32_t*)&info[8] = sync->code;
        *(uint64_t*)&info[16] = sync->addr;
        *(uint64_t*)&info[24] = sync->extra;
    }

    // ucontext: zeroed, mcontext filled with the interrupted register state.
    uint8_t uc[UC_SIZE]; memset(uc, 0, sizeof(uc));
    uint8_t* mc = uc + UC_MCONTEXT_OFF;
    // uc_stack (stack_t at ucontext+16): what sigaltstack would report.
    if (have_alt) {
        *(uint64_t*)(uc + 16) = alt_sp;
        *(int32_t*)(uc + 24)  = (int32_t)((alt_flags & L_SS_AUTODISARM) | (on_alt ? L_SS_ONSTACK : 0));
        *(uint64_t*)(uc + 32) = alt_size;
    } else {
        *(int32_t*)(uc + 24) = (int32_t)L_SS_DISABLE;
    }
    *(uint64_t*)(mc + MC_R8)  = frame->r8;   *(uint64_t*)(mc + MC_R9)  = frame->r9;
    *(uint64_t*)(mc + MC_R10) = frame->r10;  *(uint64_t*)(mc + MC_R11) = frame->r11;
    *(uint64_t*)(mc + MC_R12) = frame->r12;  *(uint64_t*)(mc + MC_R13) = frame->r13;
    *(uint64_t*)(mc + MC_R14) = frame->r14;  *(uint64_t*)(mc + MC_R15) = frame->r15;
    *(uint64_t*)(mc + MC_RDI) = frame->rdi;  *(uint64_t*)(mc + MC_RSI) = frame->rsi;
    *(uint64_t*)(mc + MC_RBP) = frame->rbp;  *(uint64_t*)(mc + MC_RBX) = frame->rbx;
    *(uint64_t*)(mc + MC_RDX) = frame->rdx;  *(uint64_t*)(mc + MC_RAX) = frame->rax;
    *(uint64_t*)(mc + MC_RCX) = frame->rcx;  *(uint64_t*)(mc + MC_RSP) = frame->rsp;
    *(uint64_t*)(mc + MC_RIP) = frame->rip;  *(uint64_t*)(mc + MC_EFL) = frame->rflags;
    *(uint16_t*)(mc + MC_CS)  = (uint16_t)frame->cs;
    *(uint16_t*)(mc + 150)    = (uint16_t)frame->ss;
    *(uint64_t*)(mc + MC_OLDMASK) = sigset_to_user(blocked_before);   // kernel bit -> user bit
    *(uint64_t*)(mc + MC_CR2) = sync ? sync->cr2 : frame->cr2;
    if (sync) { *(uint64_t*)(mc + MC_ERR) = sync->err; *(uint64_t*)(mc + MC_TRAPNO) = sync->trap; }
    *(uint64_t*)(uc + UC_SIGMASK_OFF) = sigset_to_user(blocked_before);
    *(uint64_t*)(mc + MC_FPSTATE) = fp_addr;

    if (fp_addr) {
        // bytes 464..511 are linux's sw_reserved (the xstate magic): zero, so
        // nobody takes this plain fxsave image for an xsave one.
        uint8_t zero[SIG_FXSAVE_BYTES - 464]; memset(zero, 0, sizeof(zero));
        if (!sig_write_user(task, fp_addr, task->fpu_state, 464)) return false;
        if (!sig_write_user(task, fp_addr + 464, zero, sizeof(zero))) return false;
    }
    if (!sig_write_user(task, info_addr, info, 128)) return false;
    if (!sig_write_user(task, uc_addr, uc, UC_SIZE)) return false;
    uint64_t ret = act->restorer;
    if (!sig_write_user(task, pretcode_addr, &ret, 8)) return false;
    if (fp_addr) {
        // the handler starts from the fpu init state: fcw 0x37f, mxcsr 0x1f80,
        // all else 0. the exit path loads fpu_state into the registers.
        uint32_t mask = *(uint32_t*)(task->fpu_state + 28);
        memset(task->fpu_state, 0, SIG_FXSAVE_BYTES);
        *(uint16_t*)(task->fpu_state + 0)  = 0x037F;
        *(uint32_t*)(task->fpu_state + 24) = 0x1F80;
        *(uint32_t*)(task->fpu_state + 28) = mask;
    }

    // rewrite the trap frame to call the handler: rdi=signo, rsi=&siginfo,
    // rdx=&ucontext, rip=handler, rsp=&pretcode.
    frame->rdi = (uint64_t)sig;
    frame->rsi = info_addr;
    frame->rdx = uc_addr;
    frame->rip = act->handler;
    frame->rsp = pretcode_addr;
    // direction, trap and resume flag off, as linux: a tick inside a backwards memmove made
    // every string copy of the handler run backwards. sigreturn brings them back.
    frame->rflags &= ~0x10500ull;
    frame->rax = 0;
    return true;
}


// save a rewritten frame for a task another cpu is waking. unlike
// Scheduler::SaveUserFrame this must NOT capture the waker's fs base / fpu:
// the target keeps its own (already saved) tls and sse state.

static void sleep_save_user_frame(Process* task, const InterruptFrame* frame) {
    if (!task || !frame) return;
    task->user_frame = *frame;
    task->has_user_frame = true;
    task->last_save_site = 6;   // 6 = signal delivery
    task->save_seq++;
    task->rip = (uintptr_t)frame->rip;
    task->rsp = (uintptr_t)frame->rsp;
    task->rbp = (uintptr_t)frame->rbp;
    task->frame_csum_valid = 0;
    task->stk_canary_valid = 0;
}


// write the remaining-time timespec into a sleeping task's rem through ITS page
// tables: the waker may be a different task on another cpu, so a normal user
// write would land in the wrong address space. returns false on a fault.

static bool sleep_store_rem(Process* task, LinuxProcess* lp, uint64_t rem,
                            uint8_t width, uint64_t remain_ms) {
    if (!rem || width == 0) return true;
    if (!UAccess::AccessOk(rem, width)) return false;
    uint8_t buf[16];
    if (width == 16) {
        struct { int64_t sec; int64_t nsec; } ts;
        ts.sec  = (int64_t)(remain_ms / 1000ull);
        ts.nsec = (int64_t)((remain_ms % 1000ull) * 1000000ull);
        memcpy(buf, &ts, 16);
    } else {
        struct { int32_t sec; int32_t nsec; } ts;
        uint64_t s = remain_ms / 1000ull;
        if (s > 0x7FFFFFFFull) s = 0x7FFFFFFFull;   // i386 time_t
        ts.sec  = (int32_t)s;
        ts.nsec = (int32_t)((remain_ms % 1000ull) * 1000000ull);
        memcpy(buf, &ts, 8);
    }
    for (uint64_t i = 0; i < width; i++) {
        uint64_t a = rem + i;
        if (!proc_ensure_user_page(task, lp, a)) return false;
        uint64_t phys = KernelVMM::QueryMappingInAddressSpace(task->address_space, a & ~0xFFFULL);
        if (!phys) return false;
        *(volatile uint8_t*)PMM::PhysToVirt((phys & ~0xFFFULL) + (a & 0xFFFULL)) = buf[i];
    }
    return true;
}


// deliver one handled signal onto the saved frame of a task we just claimed.
// the sleeper resumes straight to user space from this frame, so it would
// otherwise miss the syscall-boundary delivery that normally builds the handler
// frame. default actions (fatal/stop) stay pending for the next boundary or the
// sched=2 irq hook.

static bool sleep_deliver_handled(Process* task, LinuxProcess* p, int sig,
                                  const LinuxSigaction* act, const SigAltSnap* alt, bool alt_disarmed) {
    if (!task || !p || sig <= 0 || sig >= 64) return false;
    if (p->sig_blocked & (1ull << sig)) return false;
    if (!(__atomic_load_n(&p->sig_pending, __ATOMIC_ACQUIRE) & (1ull << sig))) return false;
    if (!act || act->handler <= 1 || !act->restorer) return false;   // dfl/ign/no-restorer
    InterruptFrame f = task->user_frame;
    uint8_t info[32];
    plim::SigInfo qi;   // the sender, for si_pid
    const bool have = plim::siginfo_take(LinuxSyscall::SlotOf(p), sig, &qi);
    if (have) plim::siginfo_bytes(qi, sig, info);
    if (!sig_build_frame(&f, task, sig, act, p->sig_blocked, alt, alt_disarmed, have ? info : nullptr)) return false;
    __atomic_and_fetch(&p->sig_pending, ~(1ull << sig), __ATOMIC_SEQ_CST);
    uint64_t newblock = p->sig_blocked | act->mask;
    if (!(act->flags & L_SA_NODEFER)) newblock |= (1ull << sig);
    p->sig_blocked = newblock;
    sleep_save_user_frame(task, &f);
    return true;
}


// a signal posted to a task parked in nanosleep/clock_nanosleep ends the sleep:
// -EINTR in rax, the remaining time in rem (relative sleeps only), then one
// handled signal delivered on the saved frame. the claim makes the task
// unpickable until the frame is fully rewritten (futex claim protocol).

static void sleep_wake_for_signal(Process* task, LinuxProcess* p, int sig) {
    if (!task || !p) return;
    // copy the handler entry and alt-stack setting before the sleep and sched locks.
    // delivery must not take g_sig_lock or g_sigalt_lock under them.
    Process* leader = region_owner(task);
    LinuxSigaction act; bool have_act = false;
    if (leader && sig != 9 && sig != 19 && !(p->sig_blocked & (1ull << sig)))
        have_act = sig_action_get(leader, sig, &act) && act.handler > 1 && act.restorer;
    SigAltSnap alt; alt.sp = 0; alt.size = 0; alt.flags = 0; alt.have = false;
    bool alt_disarmed = false;
    if (have_act && (act.flags & L_SA_ONSTACK)) {
        uint64_t asp = 0, asz = 0; uint32_t afl = 0;
        if (sigalt_get(task, &asp, &asz, &afl) && !(afl & L_SS_DISABLE) && asz) {
            alt.sp = asp; alt.size = asz; alt.flags = afl; alt.have = true;
            if (!sigalt_on(task->user_frame.rsp, asp, asz) && (afl & L_SS_AUTODISARM)) {
                sigalt_set(task, 0, 0, 0); alt_disarmed = true;
            }
        }
    }
    // step B: take mm BEFORE the sleep/sched locks (mm is the higher rank), so
    // the frame's page ensure below is serialized against munmap.
    SigMmGuard smmg(task->address_space);
    bool delivered = false;
    {
        SpinLockGuard g(g_sleep_wait_lock);
        SleepWait* e = nullptr;
        for (int i = 0; i < g_sleep_hi; i++) {
            SleepWait* w = &g_sleep_waits[i];
            if (!w->active || w->task != task || w->pid != p->pid) continue;
            e = w; break;
        }
        if (e) {
            // g_sched_lock serializes the claim + frame rewrite + Ready publish
            // with the sleeper's own ScheduleNextUser, so a pick can never
            // resume a half-written frame.
            uint64_t sf; Scheduler::StateLock(&sf);
            if (wake_blocked_claim(task)) {
                uint64_t now = Timer::GetRealMs64();
                uint64_t remain = (e->deadline_ms == ~0ull) ? ~0ull
                                : (e->deadline_ms > now ? e->deadline_ms - now : 0);
                task->user_frame.rax = (uint64_t)(int64_t)-4;   // -EINTR
                if (e->rem_width &&
                    !sleep_store_rem(task, p, e->rem_ptr, e->rem_width, remain))
                    task->user_frame.rax = (uint64_t)(int64_t)-14;   // rem fault -> -EFAULT
                task->sleep_ticks = 0;
                __atomic_and_fetch(&task->flags, ~PROCESS_FLAG_SLEEPING, __ATOMIC_RELEASE);
                e->active = 0;
                // still Running (unpickable): build the handler frame before
                // publishing Ready so no cpu can resume a stale rip/rax mix.
                delivered = sleep_deliver_handled(task, p, sig, have_act ? &act : nullptr,
                                                  alt.have ? &alt : nullptr, alt_disarmed);
                wake_publish_ready(task);
            }
            Scheduler::StateUnlock(sf);
        }
    }
    // rev-b: if the wake did not happen, put the AUTODISARM alt stack back; a
    // disarmed-but-not-delivered handler would silently lose SA_ONSTACK.
    if (alt_disarmed && !delivered) sigalt_set(task, alt.sp, alt.size, alt.flags);
    // SA_RESETHAND after the sleep locks are gone (it takes g_sig_lock).
    if (delivered && have_act && (act.flags & L_SA_RESETHAND) && leader)
        sig_action_reset_if(leader, sig, act.handler);
}



namespace lsx {
// whose handler table a task goes by: its thread group's, but a vfork child that set
// handlers of its own has its own (rt_sigaction). user mode linux tests its seccomp
// handler in such a child.
Process* sig_table_owner(Process* task) {
    Process* leader = region_owner(task);
    if (g_vfsig_own && leader && leader != task && vfork_is_child(task) && sig_group_for(task, false)) return task;
    return leader;
}
}

namespace lsx {
// an optional record: an elided caller resolves its own record from its task (the
// per-cpu index is stale on that path - see the prctl note), and passes it in.
void sig_force_segv(Process* task, LinuxProcess* p) {
    if (!task || !p) return;
    sig_action_force_default(sig_table_owner(task), 11);   // unconditional, under g_sig_lock
    p->sig_blocked &= ~(1ull << 11);
    __atomic_or_fetch(&p->sig_pending, (1ull << 11), __ATOMIC_SEQ_CST);
}
}



// a signal the running instruction caused (page fault, divide, ud2, int3, gp) or a
// seccomp trap: enter its handler now. before this every such fault ended the
// program, handler or not. a blocked or ignored one still ends it, as on linux.
// called with interrupts off, from ring 3, no lock held.
namespace lsx {
bool sig_deliver_sync(InterruptFrame* frame, const SyncSignal& s) {
    if (!frame || frame->cs != 0x23 || !g_sched_fx_eager) return false;   // 64-bit programs
    Process* task = Scheduler::GetCurrentProcess();
    if (!task || !task->is_user()) return false;
    LinuxProcess* p = LinuxSyscall::GetProcess(find_process_index_by_task(task));
    if (!p || p->task != task || p->exited) return false;
    Process* leader = sig_table_owner(task);
    LinuxSigaction act;
    if (!leader || !sig_action_get(leader, s.sig, &act)) return false;
    if (act.handler <= 1 || !act.restorer || (p->sig_blocked & (1ull << s.sig))) return false;
    HAL::EnableInterrupts();
    kls_lock();
    uint64_t before = p->sig_blocked;
    bool ok = sig_build_frame(frame, task, s.sig, &act, before, nullptr, false, nullptr, &s);
    if (ok) {
        uint64_t nb = before | act.mask;
        if (!(act.flags & L_SA_NODEFER)) nb |= (1ull << s.sig);
        p->sig_blocked = nb;
        if (act.flags & L_SA_RESETHAND) sig_action_reset_if(leader, s.sig, act.handler);
        Scheduler::SaveUserFrame(task, frame, 6);
    }
    kls_unlock();
    HAL::DisableInterrupts();
    return ok;
}
}

// a cpu exception taken in ring 3 that nobody in the kernel could serve
bool LinuxSyscall::FaultSignal(InterruptFrame* frame) {
    static int8_t on = -1;
    if (on < 0) on = ls_boot_flag("kurono.faultsig=0") ? 0 : 1;
    if (!on || !frame) return false;
    lsx::SyncSignal s; memset(&s, 0, sizeof(s));
    s.trap = frame->vector; s.err = frame->error_code; s.addr = frame->rip; s.cr2 = frame->cr2;
    switch (frame->vector) {
        case 0:  s.sig = 8;  s.code = 1; break;                    // FPE_INTDIV
        case 1:  s.sig = 5;  s.code = 2; break;                    // TRAP_TRACE
        case 3:  s.sig = 5;  s.code = 128; s.addr = 0; break;      // SI_KERNEL
        case 4:  s.sig = 11; s.code = 128; s.addr = 0; break;
        case 6:  s.sig = 4;  s.code = 2; break;                    // ILL_ILLOPN
        case 12: s.sig = 7;  s.code = 128; s.addr = 0; break;
        case 13: s.sig = 11; s.code = 128; s.addr = 0; break;
        case 14:
            s.sig = 11; s.addr = frame->cr2;
            // the kernel's own page is there, but to the program that is a hole
            if (!(KernelVMM::QueryPageFlagsInAddressSpace(Scheduler::GetCurrentProcess()->address_space, frame->cr2 & ~0xFFFULL) & PTE_USER))
                s.err &= ~1ull;
            s.code = (s.err & 1) || find_region(region_owner(Scheduler::GetCurrentProcess()), frame->cr2) ? 2 : 1;   // accerr, maperr
            break;
        case 16: case 19: s.sig = 8; s.code = 0; break;
        case 17: s.sig = 7;  s.code = 1; break;                    // BUS_ADRALN
        default: return false;
    }
    extern char g_strace_name[16];
    if (g_strace_name[0]) {   // the call trace names the faults between the calls
        Process* ft = Scheduler::GetCurrentProcess();
        bool same = ft != nullptr;
        for (int i = 0; same && i < 16 && (i == 0 || g_strace_name[i - 1]); i++) same = ft->name[i] == g_strace_name[i];
        char txt[72];
        if (same) {
            const int64_t tn = UAccess::StrNCopyFromUser(txt, frame->rdi, 71);
            for (int i = 0; tn >= 0 && txt[i]; i++) if (txt[i] < 32 || txt[i] > 126) txt[i] = '.';
            SerialLogger::Log("[st] fault rip="); SerialLogger::LogHex64(frame->rip);
            SerialLogger::Log(" addr="); SerialLogger::LogHex64(s.addr);
            SerialLogger::Log(" rdi="); SerialLogger::LogHex64(frame->rdi);
            if (tn >= 0) { SerialLogger::Log(" \""); SerialLogger::Log(txt); SerialLogger::Log("\""); }
            SerialLogger::Log("\r\n");
            uint64_t w[120]; memset(w, 0, sizeof(w));
            if (s.addr < 4096 && UAccess::CopyFromUser(w, frame->rsp, sizeof(w)) < sizeof(w)) {
                SerialLogger::Log("[st] stack");   // a null pointer: who called
                for (int i = 0, n = 0; i < 120 && n < 14; i++)
                    if (w[i] >= 0x400000 && w[i] < PMM::ImageWindowHi()) { SerialLogger::Log(" "); SerialLogger::LogHex((uint32_t)w[i]); n++; }
                SerialLogger::Log("\r\n");
            }
        }
    }
    if (!sig_deliver_sync(frame, s)) return false;
    // one line per program, or its next crash report would lack the first fault
    static uint32_t s_last = 0, s_n = 0;
    Process* t = Scheduler::GetCurrentProcess();
    if (t && t->pid != s_last && s_n < 100) {
        s_last = t->pid; s_n++;
        SerialLogger::Log("[usrflt] handled by the program: pid="); SerialLogger::LogDec((int)t->pid);
        SerialLogger::Log(" "); SerialLogger::Log(t->name);
        SerialLogger::Log(" vec="); SerialLogger::LogDec((int)s.trap);
        SerialLogger::Log(" addr="); SerialLogger::LogHex64(s.addr);
        // why it faulted: the fault bits and what the address belongs to
        SerialLogger::Log(" rip="); SerialLogger::LogHex64(frame->rip);
        SerialLogger::Log(" err="); SerialLogger::LogHex((uint32_t)s.err);
        UserMemoryRegion* ur = find_region(region_owner(t), s.addr);
        if (ur) {
            SerialLogger::Log(" region="); SerialLogger::LogHex64(ur->start);
            SerialLogger::Log("-"); SerialLogger::LogHex64(ur->end);
            SerialLogger::Log(" pte="); SerialLogger::LogHex64(ur->page_flags);
            SerialLogger::Log(" flags="); SerialLogger::LogHex(ur->flags);
        } else {
            SerialLogger::Log(" region=none");
        }
        SerialLogger::Log("\r\n");
    }
    return true;
}

// on the way back to ring 3 from an interrupt, after its eoi: a pending signal with a
// handler is taken here. a loop that makes no system calls never saw one before: no
// timer tick, no thread suspension of a garbage collector. kurono.irqsig=0 reverts.
void LinuxSyscall::IrqSignalExit(InterruptFrame* frame) {
    if (!frame || frame->cs != 0x23 || !g_sched_fx_eager || !Scheduler::SchedV2()) return;
    Process* task = Scheduler::GetCurrentProcess();
    if (!task || !task->is_user() || task->state != Process_Running) return;
    int idx = find_process_index_by_task(task);
    LinuxProcess* p = GetProcess(idx);
    if (!p || p->task != task) return;
    if (!(__atomic_load_n(&p->sig_pending, __ATOMIC_ACQUIRE) & ~p->sig_blocked)) return;
    static int8_t on = -1;
    if (on < 0) on = ls_boot_flag("kurono.irqsig=0") ? 0 : 1;
    if (!on || !sig_group_for(sig_table_owner(task), false)) return;
    HAL::EnableInterrupts();
    // rip on a system call instruction: a parked call that is started again, and it is the
    // one that has to answer EINTR. entering the handler here used the signal up and the
    // call waited on (pause, poll, sigsuspend). it delivers in one instruction.
    uint8_t in2[2] = { 0, 0 };
    if (UAccess::CopyFromUser(in2, frame->rip, 2) == 0 &&
        ((in2[0] == 0x0F && in2[1] == 0x05) || (in2[0] == 0xCD && in2[1] == 0x80))) {
        HAL::DisableInterrupts();
        return;
    }
    kls_lock();
    if (GetProcess(idx) == p && p->task == task && !p->exited && task->state == Process_Running) {
        SetCurrent(idx);
        DeliverPendingSignals(frame, true);
    }
    kls_unlock();
    HAL::DisableInterrupts();
}

void LinuxSyscall::DeliverPendingSignals(InterruptFrame* frame, bool handled_only) {
    if (!frame) return;
    if ((frame->cs & 3) != 3) return;             // only when returning to ring-3
    Process* task = Scheduler::GetCurrentProcess();
    if (!task || !task->is_user()) return;
    LinuxProcess* p = Current();
    if (!p) return;

    // a stopped thread group parks every thread at its next syscall boundary
    {
        int js = lp_slot_of(p);
        if (!handled_only && js >= 0 && js < LINUX_MAX_PROCS && g_job_stopped[js] && job_park_current(p, frame)) return;
    }

    // a rewound call that will look at the signal itself
    if (!handled_only && sig_left_to_restart(p, frame->rip)) return;

    uint64_t deliverable = p->sig_pending & ~p->sig_blocked;
    // from an interrupt: only signals with a handler. ending, stopping and ignoring
    // stay with the next system call and the irq kill.
    if (handled_only) {
        Process* hl = sig_table_owner(task);
        LinuxSigaction ha;
        for (int sig = 1; sig < 64; sig++)
            if ((deliverable & (1ull << sig)) &&
                (sig == 9 || sig == 19 || !hl || !sig_action_get(hl, sig, &ha) || ha.handler <= 1 || !ha.restorer))
                deliverable &= ~(1ull << sig);
    }
    if (!deliverable) return;

    // a sigsuspend that was woken by this signal: the real mask comes back now, so the
    // handler frame saves it and rt_sigreturn restores it.
    {
        int ssi = (int)(p - procs);
        if (ssi >= 0 && ssi < LINUX_MAX_PROCS && g_ss_valid[ssi]) {
            g_ss_valid[ssi] = false;
            p->sig_blocked = g_ss_old[ssi];
        }
    }

    Process* leader = sig_table_owner(task);

    for (int sig = 1; sig < 64; sig++) {
        if (!(deliverable & (1ull << sig))) continue;

        // consume this pending bit now (delivered or defaulted).
        __atomic_and_fetch(&p->sig_pending, ~(1ull << sig), __ATOMIC_SEQ_CST);

        // SIGKILL (9) and SIGSTOP (19) cannot be caught, so they always take the default action. the
        // entry is copied under g_sig_lock, because an rt_sigaction running without kls on another cpu
        // may be rewriting it.
        LinuxSigaction act_copy; const LinuxSigaction* act = nullptr;
        if (leader && sig != 9 && sig != 19 && sig_action_get(leader, sig, &act_copy)) act = &act_copy;
        uint64_t handler = act ? act->handler : 0;

        if (handler == 0) {                       // SIG_DFL
            if (sig_default_ignore(sig)) continue;
            // SIGSTOP/SIGTSTP/SIGTTIN/SIGTTOU: the default action stops the thread group. the
            // tty stops are ignored in an orphaned group (nobody could continue it).
            if (sig >= 19 && sig <= 22) {
                if (sig != 19 && pgrp_orphaned((int)p->pgid)) continue;
                job_stop_group(p, sig);
                if (job_park_current(p, frame)) return;
                continue;
            }
            // a fatal signal kills the whole thread group, so this marks every sibling dead
            // and defers their reap. a negative exit code means ended by this signal.
            sys_exit_group(sig > 1 ? (uint32_t)-sig : (uint32_t)(128 + sig));
            return;
        }
        if (handler == 1) continue;               // SIG_IGN
        if (!act->restorer) {
            // musl ALWAYS installs SA_RESTORER; a handler without one cannot round
            // trip through rt_sigreturn, so decline delivery loudly rather than
            // jump into it.
            SerialLogger::Log("[sig] no SA_RESTORER for handler; skipping delivery sig=");
            SerialLogger::LogDec(sig); SerialLogger::Log("\r\n");
            continue;
        }

        uint64_t blocked_before = p->sig_blocked;
        uint8_t tinfo[32];
        bool have_ti = ptimer_take_siginfo(LinuxSyscall::SlotOf(p), p->pid, sig, tinfo);
        plim::SigInfo qi;
        if (plim::siginfo_take(LinuxSyscall::SlotOf(p), sig, &qi) && !have_ti) {   // si_pid and friends
            plim::siginfo_bytes(qi, sig, tinfo);
            have_ti = true;
        }
        if (!sig_build_frame(frame, task, sig, act, blocked_before, nullptr, false, have_ti ? tinfo : nullptr)) {
            SerialLogger::Log("[sig] failed to build sigframe sig=");
            SerialLogger::LogDec(sig); SerialLogger::Log("\r\n");
            // no stack for the handler: the program ends, as on linux. the signal used
            // to be lost and the program went on.
            sig_force_segv(task, p);
            if (!handled_only) DeliverPendingSignals(frame);   // from an interrupt the next tick ends it
            return;
        }
        // block sa_mask + this signal for the duration of the handler (unless
        // SA_NODEFER); rt_sigreturn restores blocked_before from the ucontext.
        uint64_t newblock = blocked_before | act->mask;
        if (!(act->flags & L_SA_NODEFER)) newblock |= (1ull << sig);
        p->sig_blocked = newblock;
        // SA_RESETHAND makes the handler one-shot. the entry goes back to the default action only if
        // it still holds the handler that just ran.
        if ((act->flags & L_SA_RESETHAND) && leader)
            sig_action_reset_if(leader, sig, act_copy.handler);
        Scheduler::SaveUserFrame(task, frame, 6);   // site 6 = signal delivery
        return;                                   // one signal per boundary
    }
}

static int32_t pty_restart(int nr) {
    if (!current_syscall_frame) return -4;
    current_syscall_frame->rip -= 2;      // re-issue the syscall once the stop ends
    return rd_restart(nr);
}


// read and write on a pty slave run without kls, holding a slave reference
// dropped before any park. the master keeps kls; kurono.kls.ptyio=global reverts,
// as do kurono.kls.pty and kurono.kls.
bool ls_ptyio_on() {
    static int v = -1;
    if (v < 0) v = (!ls_kls_global() && !ls_boot_flag("kurono.kls.ptyio=global") &&
                    !ls_boot_flag("kurono.kls.pty=global")) ? 1 : 0;
    return v == 1;
}

namespace lsx {
bool PtyIoRef::hold(LinuxProcess* p, int fd) {
    held = false;
    if (t < 0 || !p || fd < 0 || fd >= LINUX_MAX_FDS) return false;
    SpinLockGuard g(fdt_hdr(p->fds)->lock);
    LinuxFd* f = &p->fds[fd];
    if (!f->open || f->type != LFD_PTY_SLAVE || f->backend_fd != t) return false;   // closed or reused: stop
    if (!Kpty::Valid(t)) return false;
    Kpty::SlaveRef(t, 1);
    held = true;
    return true;
}
void PtyIoRef::drop() {
    if (!held) return;
    held = false;
    Kpty::SlaveRef(t, -1);   // lock-free: wakes a master reader only when it was the last
}

int32_t pty_read_nokls(LinuxProcess* p, int fd, uintptr_t buf, uint64_t count) {
    LinuxFd snap; FdPathRef snap_path; PtyIoRef pin;
    {
        SpinLockGuard g(fdt_hdr(p->fds)->lock);
        LinuxFd* f = &p->fds[fd];
        if (!f->open || f->type != LFD_PTY_SLAVE || f->backend_fd < 0) return -9;
        if (!Kpty::Valid(f->backend_fd)) return -9;
        snap = *f;
        snap_path.retain_from(&snap);   // the body may park after the lock drops
        pin.t = f->backend_fd;
        Kpty::SlaveRef(pin.t, 1);
        pin.held = true;
    }
    int32_t r = pty_read(p, &snap, fd, buf, count, &pin);
    pin.drop();   // no-op when the body dropped it for a park
    return r;
}

int32_t pty_write_nokls(LinuxProcess* p, int fd, uintptr_t buf, uint64_t count) {
    LinuxFd snap; FdPathRef snap_path; PtyIoRef pin;
    {
        SpinLockGuard g(fdt_hdr(p->fds)->lock);
        LinuxFd* f = &p->fds[fd];
        if (!f->open || f->type != LFD_PTY_SLAVE || f->backend_fd < 0) return -9;
        if (!Kpty::Valid(f->backend_fd)) return -9;
        snap = *f;
        snap_path.retain_from(&snap);   // the body may park after the lock drops
        pin.t = f->backend_fd;
        Kpty::SlaveRef(pin.t, 1);
        pin.held = true;
    }
    int32_t r = pty_write(p, &snap, fd, buf, count, &pin);
    pin.drop();   // no-op when the body dropped it for a park
    return r;
}

int32_t pty_read(LinuxProcess* p, LinuxFd* lfd, int fd, uintptr_t buf, uint64_t count, PtyIoRef* pin) {
    int t = lfd->backend_fd;
    bool master = lfd->type == LFD_PTY_MASTER;
    if (!Kpty::Valid(t)) return 0;
    uint8_t* dst = (uint8_t*)buf;
    if (!master) {
        int ck = tty_check_change(p, t, 21);                    // SIGTTIN
        if (ck != 0 && g_ptytrace) {
            SerialLogger::Log("[pty] read check pid="); SerialLogger::LogDec((int)p->pid);
            SerialLogger::Log(" ck="); SerialLogger::LogDec(ck);
            SerialLogger::Log(" pgid="); SerialLogger::LogDec((int)p->pgid);
            SerialLogger::Log(" fg="); SerialLogger::LogDec(Kpty::ForegroundPgrp(t));
            SerialLogger::Log("\r\n");
        }
        if (ck < 0) return ck;
        if (ck > 0) return g_read_direct[SMP::CpuIndex()] ? pty_restart(0) : -4;
    }
    uint8_t kb[1024];
    int want = (int)(count > sizeof(kb) ? sizeof(kb) : count);
    if (want > 0 && !user_span_valid(p->task, buf, (uint64_t)want)) return -14;
    int r;
    if (master) {
        r = Kpty::MasterRead(t, kb, want);
        if (r == 0 && want > 0) r = Kpty::MasterSlaveGone(t) || Kpty::Hungup(t) ? -5 : -11;   // eio when the slave closed
    } else {
        r = Kpty::SlaveRead(t, kb, want);
    }
    if (g_ptytrace && r <= 0 && r != -11) {
        static uint32_t rn = 0;
        if (rn++ < 60) {
            SerialLogger::Log("[pty] read pid="); SerialLogger::LogDec((int)p->pid);
            SerialLogger::Log(" r="); SerialLogger::LogDec(r);
            SerialLogger::Log(master ? " master" : " slave");
            SerialLogger::Log(" hup="); SerialLogger::LogDec(Kpty::Hungup(t) ? 1 : 0);
            KTermios tt; Kpty::GetTermios(t, &tt);
            SerialLogger::Log(" lflag="); SerialLogger::LogHex(tt.c_lflag);
            SerialLogger::Log(" vmin="); SerialLogger::LogDec(tt.c_cc[6]);
            SerialLogger::Log("\r\n");
        }
    }
    if (r > 0) {
        if (__builtin_expect(g_mmlk_test, 0)) mm_test_foreign_lock();
        // locks the space of the loaded tables, and a bad buffer is EFAULT.
        if (UAccess::CopyToUser((uint64_t)(uintptr_t)dst, kb, (uint64_t)r) != 0) return -14;
    }
    if (r == -11 && !(lfd->flags & L_O_NONBLOCK) && g_read_direct[SMP::CpuIndex()]) {
        // a pending signal must end the wait: an interactive shell's read has to
        // return EINTR on ctrl+c, not re-issue forever inside the kernel.
        if (poll_signal_deliverable(p)) return -4;              // -EINTR
        poll_register_fdlist(p->task, p, &fd, 1);
        if (pin) pin->drop();            // a park abandons this stack, so never hold the pair ref.
        if (poll_try_deschedule(p, 0)) return 0;                // switched; frame rewritten
        poll_unregister(p->task);
        if (pin && !pin->hold(p, fd)) return -9;                // in place: re-pin (the fd may be gone)
        if (SMP::CpuIndex() == 0) pump_ui_throttled();
        kls_relax_sleep_ms(1);
        if (!current_syscall_frame) return -11;
        current_syscall_frame->rip -= 2;
        sig_leave_to_restart(p->task, current_syscall_frame->rip);
        return rd_restart(0);                                   // re-issue read in place (rax = nr 0, or 19 in a readv)
    }
    return r;
}
}



namespace lsx {
int32_t pty_write(LinuxProcess* p, LinuxFd* lfd, int fd, uintptr_t buf, uint64_t count, PtyIoRef* pin) {
    int t = lfd->backend_fd;
    bool master = lfd->type == LFD_PTY_MASTER;
    if (!Kpty::Valid(t)) return -5;
    if (!user_span_valid(p->task, buf, count)) return -14;
    if (!master) {
        KTermios tio; Kpty::GetTermios(t, &tio);
        if (tio.c_lflag & 0x100u) {                             // TOSTOP: a background write is SIGTTOU
            int ck = tty_check_change(p, t, 22);
            if (ck < 0) return ck;
            if (ck > 0) return pty_restart(1);
        }
    }
    uint8_t kb[1024];
    uint32_t wcpu = SMP::CpuIndex(); if (wcpu >= SMP_MAX_CPUS) wcpu = 0;
    const uint8_t vec = g_pty_vec[wcpu];
    bool ppark = g_pty_park && wcpu != 0 && g_x64_entry[wcpu] && (g_write_direct[wcpu] || vec == 1);
    int wslot = lp_slot_of(p);
    uint64_t done = 0, t0 = Timer::GetRealMs64();
    uint64_t total = count, dl = 0, prev_done = 0;
    if (ppark) {
        if (wait_clock_get_aux(wslot, p->task, WC_PTY_WRITE, &dl, &prev_done)) {
            if (prev_done >= count) { wait_clock_clear(wslot); return (int32_t)count; }
            done = prev_done;   // ONE cursor: src/count stay the original ones
        } else {
            dl = wait_clock_arm(wslot, p->task, WC_PTY_WRITE, 4000);
        }
    }
    while (done < count) {
        uint64_t chunk = count - done; if (chunk > sizeof(kb)) chunk = sizeof(kb);
        // SMAP: the piece is a declared user read; CopyFromUser also takes the
        // address-space lock (race 9) and page-checks each page.
        if (UAccess::CopyFromUser(kb, (uint64_t)buf + done, chunk) != 0) {
            if (ppark) wait_clock_clear(wslot);
            return done ? (int32_t)done : -14;
        }
        int r;
        if (!master && Kpty::IsCapture(t)) {
            // a console capture still shows on serial, as the old ring did
            for (uint64_t bi = 0; bi < chunk; bi++) { char sc[2] = { (char)kb[bi], 0 }; SerialLogger::Log(sc); }
        }
        if (master) {
            if (Kpty::Hungup(t)) { if (ppark) wait_clock_clear(wslot); return done ? (int32_t)done : -5; }
            const int room = Kpty::MasterRoom(t);
            r = room < (int)chunk ? room : (int)chunk;
            if (r <= 0 && done == 0 && chunk <= 8) r = (int)chunk;   // a key press (ctrl+c) always gets through; not the tail of a paste
            if (r > 0) Kpty::MasterWrite(t, kb, r);
        } else {
            r = Kpty::SlaveWrite(t, kb, (int)chunk);
            if (r == -5) { if (ppark) wait_clock_clear(wslot); return done ? (int32_t)done : -5; }
        }
        if (r > 0) {
            done += (uint64_t)r;
            t0 = Timer::GetRealMs64();
            if (ppark) wait_clock_set_aux(wslot, p->task, WC_PTY_WRITE, done,
                                          Scheduler::NowMs() + 4000);   // progress resets the bound
            continue;
        }
        if (lfd->flags & L_O_NONBLOCK) {
            if (ppark) wait_clock_clear(wslot);
            return done ? (int32_t)done : -11;
        }
        // a writev with bytes already out cannot restart: it ends short, the program
        // writes the rest
        if (vec && g_pty_park && wcpu != 0 && (done || vec == 2)) {
            if (ppark) wait_clock_clear(wslot);
            return (int32_t)done;
        }
        // a full ring blocks the writer while the master drains it; after 4 s with no reader the
        // rest is dropped so a stuck terminal can never wedge a program for good.
        if (ppark) {
            if (!master && Scheduler::NowMs() >= dl) break;   // the stored absolute bound (B2)
            if (conn_signal_acts(p)) {
                wait_clock_clear(wslot);
                return done ? (int32_t)done : -4;   // bytes so far, else EINTR
            }
            wait_clock_set_aux(wslot, p->task, WC_PTY_WRITE, done, dl);
            if (pin) pin->drop();              // a park abandons this stack, so never hold the pair ref.
            if (poll_try_deschedule(p, vec ? 20 : 1)) {   // x64 write restarts at `done`
                Scheduler::WakeLatNoteWaitPark(2);
                return 0;
            }
            if (pin && !pin->hold(p, fd)) {     // in place: re-pin (the fd may be gone)
                wait_clock_clear(wslot);
                return -9;
            }
        } else {
            if (!master && Timer::GetRealMs64() - t0 > 4000) break;
            if (wcpu == 0) pump_ui_throttled();
            kls_relax_sleep_ms(2);
        }
    }
    if (ppark) wait_clock_clear(wslot);
    return (int32_t)total;
}
}


// open slave side of pair t on the free fd `lfd`, becoming the caller's controlling tty
// the way tty_open_proc_set_tty does.
namespace lsx {
void pty_attach_slave(LinuxProcess* p, LinuxFd* lfd, int t, uint32_t flags, const char* path) {
    lfd->type = LFD_PTY_SLAVE;
    lfd->backend_fd = t;
    lfd->flags = flags;
    lfd->offset = 0;
    fd_set_path(lfd, path);
    lfd->open = true;
    Kpty::SlaveRef(t, 1);
    const uint32_t O_NOCTTY_ = 0x100;
    if (!(flags & O_NOCTTY_) && p->is_session_leader && p->sid == p->pid &&
        Kpty::FindBySession((int)p->sid) < 0 && Kpty::SessionOf(t) == 0 && !Kpty::Hungup(t) &&
        (flags & 3u) != L_O_WRONLY) {
        Kpty::SetSession(t, (int)p->sid, (int)p->pgid);
        p->ctty_pgrp = (int)p->pgid;
    }
}
}



static void pts_path(int t, char* out, int mx) {
    char num[16]; ls_itoa(t, num, 10);
    out[0] = 0; ls_cat(out, "/dev/pts/", mx); ls_cat(out, num, mx);
}


// the tty ioctls. t < 0: the console has no pair (cooked 80x25 defaults, writes accepted).

namespace lsx {
int32_t tty_ioctl(LinuxProcess* p, LinuxFd* lfd, int t, bool master, uint32_t cmd, uint64_t arg) {
    bool live = t >= 0 && Kpty::Valid(t);
    switch (cmd) {
    case 0x5401u: {                           // TCGETS
        KTermios tio;
        if (live) Kpty::GetTermios(t, &tio); else Kpty::DefaultTermios(&tio);
        if (!arg || UAccess::CopyToUser(arg, &tio, sizeof(tio)) != 0) return -14;
        return 0;
    }
    case 0x5402u: case 0x5403u: case 0x5404u: {   // TCSETS / TCSETSW / TCSETSF
        KTermios tio;
        if (!arg || UAccess::CopyFromUser(&tio, arg, sizeof(tio)) != 0) return -14;
        if (live && !master) {
            int ck = tty_check_change(p, t, 22);                  // SIGTTOU
            if (ck < 0) return ck == -5 ? -25 : ck;
            if (ck > 0) return pty_restart(16);
        }
        if (live) Kpty::SetTermios(t, &tio, cmd == 0x5404u ? 2 : (cmd == 0x5403u ? 1 : 0));
        return 0;
    }
    case 0x5413u: {                           // TIOCGWINSZ
        KWinsize w = { 25, 80, 0, 0 };
        if (live) Kpty::GetWinsize(t, &w);
        if (!arg || UAccess::CopyToUser(arg, &w, sizeof(w)) != 0) return -14;
        return 0;
    }
    case 0x5414u: {                           // TIOCSWINSZ
        KWinsize w;
        if (!arg || UAccess::CopyFromUser(&w, arg, sizeof(w)) != 0) return -14;
        if (live) {   // SIGWINCH to this tty's foreground group: kls-held fan-out
            bool need = !LinuxSyscall::KlsHeldHere();
            if (need) kls_lock();
            Kpty::SetWinsize(t, &w);
            if (need) kls_unlock();
        }
        return 0;
    }
    case 0x540Fu: {                           // TIOCGPGRP
        int32_t pg = live ? Kpty::ForegroundPgrp(t) : 0;
        if (!master && live && !g_pty_legacy && Kpty::SessionOf(t) != (int)p->sid) return -25;   // not our ctty
        if (pg <= 0 && !master) pg = (int32_t)p->pgid;
        if (!arg || UAccess::CopyToUser(arg, &pg, sizeof(pg)) != 0) return -14;
        return 0;
    }
    case 0x5410u: {                           // TIOCSPGRP
        int32_t pg = 0;
        if (!arg || UAccess::CopyFromUser(&pg, arg, sizeof(pg)) != 0) return -14;
        if (pg < 0) return -22;
        if (!live) return pg > 0 ? 0 : -22;
        if (g_pty_legacy) { if (pg > 0) Kpty::SetForegroundPgrp(t, pg); return pg > 0 ? 0 : -22; }
        if (!master) {
            int ck = tty_check_change(p, t, 22);
            if (ck == -5) return -25;
            if (ck < 0) return ck;
            if (ck > 0) return pty_restart(16);
        }
        if (Kpty::SessionOf(t) != (int)p->sid || p->sid == 0) return -25;   // ENOTTY
        bool in_sess = false, pg_exists = false;
        {
            // pgrp_in_session and lp_find_pid walk procs[] with no lock of their own. g_proc_lock guards
            // that walk, and the ioctl runs without kls.
            uint64_t f;
            lsx::g_proc_lock.LockIrqSave(&f);
            in_sess = pgrp_in_session(pg, (int)p->sid);
            if (!in_sess) pg_exists = lp_find_pid(pg) != nullptr;
            lsx::g_proc_lock.UnlockIrqRestore(f);
        }
        if (!in_sess) return pg_exists ? -1 : -3;   // EPERM / ESRCH
        Kpty::SetForegroundPgrp(t, pg);
        return 0;
    }
    case 0x5429u: {                           // TIOCGSID
        if (live && !g_pty_legacy && !master && Kpty::SessionOf(t) != (int)p->sid) return -25;
        int32_t sid = live && !g_pty_legacy ? Kpty::SessionOf(t) : (int32_t)p->sid;
        if (!arg || UAccess::CopyToUser(arg, &sid, sizeof(sid)) != 0) return -14;
        return 0;
    }
    case 0x540Eu: {                           // TIOCSCTTY (tiocsctty)
        if (!live || g_pty_legacy) return 0;
        if (p->is_session_leader && Kpty::SessionOf(t) == (int)p->sid && p->sid != 0) return 0;
        if (!p->is_session_leader || p->sid != p->pid || Kpty::FindBySession((int)p->sid) >= 0) return -1;   // EPERM
        if (Kpty::SessionOf(t) != 0) {
            if (arg == 1 && p->euid == 0) Kpty::ClearSession(t);   // steal it
            else return -1;
        }
        Kpty::SetSession(t, (int)p->sid, (int)p->pgid);
        p->ctty_pgrp = (int)p->pgid;
        return 0;
    }
    case 0x5422u: {                           // TIOCNOTTY (disassociate_ctty(0))
        if (!live || g_pty_legacy) return 0;
        if (!master && Kpty::SessionOf(t) != (int)p->sid) return -25;
        if (p->is_session_leader && p->sid == p->pid) {
            int fg = Kpty::ForegroundPgrp(t);
            Kpty::ClearSession(t);
            if (fg > 0) {
                bool need = !LinuxSyscall::KlsHeldHere();   // kls-held fan-out walker
                if (need) kls_lock();
                LinuxSyscall::SignalGroup(fg, 1); LinuxSyscall::SignalGroup(fg, 18);
                if (need) kls_unlock();
            }
        }
        p->ctty_pgrp = -1;
        return 0;
    }
    case 0x541Bu: {                           // FIONREAD / TIOCINQ
        int32_t n = live ? (master ? Kpty::MasterAvail(t) : Kpty::SlaveAvail(t)) : 0;
        if (!arg || UAccess::CopyToUser(arg, &n, sizeof(n)) != 0) return -14;
        return 0;
    }
    case 0x5411u: case 0x5424u: {             // TIOCOUTQ / TIOCGETD
        int32_t z = 0;
        if (arg) UAccess::CopyToUser(arg, &z, sizeof(z));
        return 0;
    }
    case 0x540Bu:                             // TCFLSH: 0 input, 1 output, 2 both
        if (live && (arg == 0 || arg == 2)) Kpty::FlushInput(t);
        if (live && (arg == 1 || arg == 2)) Kpty::FlushOutput(t);
        return 0;
    case 0x5450u: lfd->flags &= ~L_FD_CLOEXEC; return 0;     // FIONCLEX
    case 0x5451u: lfd->flags |= L_FD_CLOEXEC; return 0;      // FIOCLEX
    case 0x5409u: case 0x540Au:               // TCSBRK / TCXONC
    case 0x540Cu: case 0x540Du:               // TIOCEXCL / TIOCNXCL
        return 0;
    case 0x5420u: {                           // TIOCPKT: packet mode on the master
        if (!master || !live) return -25;
        int32_t v = 0;
        if (!arg || UAccess::CopyFromUser(&v, arg, sizeof(v)) != 0) return -14;
        Kpty::SetPacket(t, v != 0);
        return 0;
    }
    // the pty master only
    case 0x80045430u: {                       // TIOCGPTN: the number N of /dev/pts/N
        if (!master || !live) return -25;
        int32_t n = t;
        if (!arg || UAccess::CopyToUser(arg, &n, sizeof(n)) != 0) return -14;
        return 0;
    }
    case 0x40045431u: {                       // TIOCSPTLCK (unlockpt)
        if (!master || !live) return -25;
        int32_t v = 0;
        if (!arg || UAccess::CopyFromUser(&v, arg, sizeof(v)) != 0) return -14;
        Kpty::SetLocked(t, v != 0);
        return 0;
    }
    case 0x80045439u: {                       // TIOCGPTLCK
        if (!master || !live) return -25;
        int32_t v = Kpty::Locked(t) ? 1 : 0;
        if (!arg || UAccess::CopyToUser(arg, &v, sizeof(v)) != 0) return -14;
        return 0;
    }
    case 0x5441u: {                           // TIOCGPTPEER: an fd on the slave, no /dev/pts lookup
        if (!master || !live) return -25;
        int nfd;
        { FdTabHdr* ah = fdt_hdr(p->fds); SpinLockGuard ag(ah->lock); nfd = fd_alloc_locked(p->fds, ah, 0); }
        if (nfd < 0) return -24;
        LinuxFd* nf = &p->fds[nfd];
        fd_clear(nf);
        char path[32]; pts_path(t, path, sizeof(path));
        pty_attach_slave(p, nf, t, (uint32_t)arg | 0x100u, path);
        return nfd;
    }
    default: break;
    }
    return -25;                               // ENOTTY
}
}

// timespec64_valid + a saturating 64-bit ms conversion. a negative tv_sec or a
// tv_nsec outside [0, 1e9) is -EINVAL as on linux; an enormous tv_sec clamps to
// "practically forever" instead of wrapping the multiply to a short sleep.

static int sleep_ts_to_ms(int64_t sec, int64_t nsec, uint64_t* out_ms) {
    if (sec < 0 || nsec < 0 || nsec >= 1000000000LL) return -22;   // -EINVAL
    uint64_t add = (uint64_t)(nsec / 1000000);
    if ((uint64_t)sec > (~0ull - add) / 1000ull) *out_ms = ~0ull;
    else *out_ms = (uint64_t)sec * 1000ull + add;
    return 0;
}


// exported for the x64 dispatcher's direct nanosleep/clock_nanosleep cases.

int LinuxSyscall::TimespecToMs(int64_t sec, int64_t nsec, uint64_t* out_ms) {
    return sleep_ts_to_ms(sec, nsec, out_ms);
}


// a pending signal that will act ends an interruptible sleep. blocked, SIG_IGN
// and default-ignore signals do not (sig_wakes_waiter owns that policy).

static bool sleep_actionable_pending(LinuxProcess* p) {
    if (!p) return false;
    uint64_t deliverable = __atomic_load_n(&p->sig_pending, __ATOMIC_ACQUIRE) &
                           ~__atomic_load_n(&p->sig_blocked, __ATOMIC_ACQUIRE);
    while (deliverable) {
        int sig = __builtin_ctzll(deliverable);
        deliverable &= deliverable - 1;
        if (sig > 0 && sig < 64 && sig_wakes_waiter(p, sig)) return true;
    }
    return false;
}



static inline uint64_t sleep_remain_ms(uint64_t deadline) {
    if (deadline == ~0ull) return ~0ull;
    uint64_t now = Timer::GetRealMs64();
    return deadline > now ? deadline - now : 0;
}


// write the remaining time to rem in the CALLER's own context (the i386
// in-place path and the x64 no-sibling busy-wait). returns 0, or -EFAULT.

static int32_t sleep_write_rem_current(uint64_t rem, uint8_t width, uint64_t remain_ms) {
    if (!rem || width == 0) return 0;
    if (width == 16) {
        struct { int64_t sec; int64_t nsec; } ts;
        ts.sec  = (int64_t)(remain_ms / 1000ull);
        ts.nsec = (int64_t)((remain_ms % 1000ull) * 1000000ull);
        return UAccess::CopyToUser(rem, &ts, 16) ? -14 : 0;
    }
    struct { int32_t sec; int32_t nsec; } ts;
    uint64_t s = remain_ms / 1000ull;
    if (s > 0x7FFFFFFFull) s = 0x7FFFFFFFull;   // i386 time_t
    ts.sec  = (int32_t)s;
    ts.nsec = (int32_t)((remain_ms % 1000ull) * 1000000ull);
    return UAccess::CopyToUser(rem, &ts, 8) ? -14 : 0;
}


// register the caller in the sleeper side table before it publishes Blocked.
//

static void sleep_wait_register(Process* task, uint32_t pid, uint64_t deadline,
                                uint64_t rem, uint8_t width) {
    if (!task) return;
    SpinLockGuard g(g_sleep_wait_lock);
    SleepWait* e = nullptr;
    int free_i = -1;
    const int scap = (int)Limits::Cap(Limits::SLEEP);
    for (int i = 0; i < scap && (i < g_sleep_hi || free_i < 0); i++) {
        SleepWait* w = &g_sleep_waits[i];
        if (w->active && w->task == task) { e = w; break; }
        if (!w->active && free_i < 0) free_i = i;
    }
    if (!e) {
        if (free_i < 0) {
            // reclaim the oldest slot: a completed sleep clears the task's flag
            // but leaves its entry behind (the promotion path must not take this
            // lock, and a stale Process* must not be dereferenced here).
            uint64_t oldest = ~0ull;
            Limits::Full(Limits::SLEEP);   // the oldest record is taken over
            for (int i = 0; i < scap; i++) {
                SleepWait* w = &g_sleep_waits[i];
                if (w->deadline_ms <= oldest) { oldest = w->deadline_ms; free_i = i; }
            }
        }
        if (free_i < 0) return;   // cannot happen with SLEEP_WAIT_MAX >= procs
        e = &g_sleep_waits[free_i];
        if (free_i >= g_sleep_hi) g_sleep_hi = free_i + 1;
        Limits::Used(Limits::SLEEP, (uint32_t)free_i + 1);
    }
    e->task = task; e->pid = pid; e->deadline_ms = deadline;
    e->rem_ptr = rem; e->rem_width = width; e->active = 1;
}



static void sleep_wait_unregister(Process* task) {
    if (!task) return;
    SpinLockGuard g(g_sleep_wait_lock);
    for (int i = 0; i < g_sleep_hi; i++) {
        SleepWait* w = &g_sleep_waits[i];
        if (w->active && w->task == task) { w->active = 0; return; }
    }
}



int32_t LinuxSyscall::sys_nanosleep(uintptr_t req, uintptr_t rem) {
    struct { int32_t tv_sec; int32_t tv_nsec; } ts;
    // UACCESS: `req` was dereferenced with only a NULL check, so a kernel
    // pointer here had the kernel read 8 bytes of its own memory as a timespec.
    // A read-only leak into a sleep duration is low-severity on its own, but it
    // is the same hole and costs one line to close.
    if (!req || UAccess::CopyFromUser(&ts, req, sizeof(ts)) != 0) return -14;
    uint64_t ms = 0;
    int verr = sleep_ts_to_ms(ts.tv_sec, ts.tv_nsec, &ms);
    if (verr) return verr;
    if (ms == 0) return 0;   // keep the i386 sub-ms instant return
    LinuxProcess* lp = Current();
    uint64_t now = Timer::GetRealMs64();
    uint64_t deadline = (ms > ~0ull - now) ? ~0ull : now + ms;
    // this path never switches tasks, so the loop is the only waker: signals
    // posted from another cpu cannot claim a Running task.
    while (Timer::GetRealMs64() < deadline) {
        if (sleep_actionable_pending(lp)) {
            int32_t rr = sleep_write_rem_current(rem, 8, sleep_remain_ms(deadline));
            return rr ? rr : -4;   // -EINTR
        }
        if (SMP::CpuIndex() == 0 && deadline - Timer::GetRealMs64() > 50)
            pump_ui_throttled();   // bsp-only; not in the final ms (frame cost)
        // drop the kls lock across the wait so a multi-second sleep on one
        // core does not stall every other core syscalls.
        kls_relax();
        HAL::WaitForInterrupt();
    }
    return 0;
}


// the old route parsed a timespec as two 32-bit fields, so sub-second sleeps became
// instant. this truly deschedules the task with a wall deadline and a signal ends it with -EINTR.

int32_t LinuxSyscall::SleepMs64(uint64_t ms, uintptr_t rem, uint8_t rem_width) {
    if (ms == 0) return 0;
    Process* task = Scheduler::GetCurrentProcess();
    LinuxProcess* lp = Current();
    uint64_t now = Timer::GetRealMs64();
    uint64_t deadline = (ms > ~0ull - now) ? ~0ull : now + ms;
    if (!task || !task->is_user() || !current_syscall_frame) {
        // cooperative fallback: pump ui + pause-spin until elapsed, releasing
        // the kls each iteration so other cores' syscalls keep flowing. NO hlt (IF
        // is off on the bsp x64 path - a hlt would never wake).
        while (Timer::GetRealMs64() < deadline) {
            // skip the ui/net pump in the last few ms: one composited frame can
            // take tens of ms and would overshoot a precisely timed wake.
            if (SMP::CpuIndex() == 0 && deadline - Timer::GetRealMs64() > 50) {
                pump_ui_throttled();
                LinuxNetBridge::PumpTick();   // keep dns/tcp flowing like do_poll_wait
            }
            kls_relax();
            for (int i = 0; i < 256; i++) __asm__ __volatile__("pause" ::: "memory");
        }
        return 0;
    }
    // a signal already pending before we block: linux returns -EINTR at once.
    if (sleep_actionable_pending(lp)) {
        int32_t rr = sleep_write_rem_current(rem, rem_width, sleep_remain_ms(deadline));
        return rr ? rr : -4;
    }
    poll_unregister(task);   // a leftover poll registration must not end this sleep early
    sleep_wait_register(task, lp ? lp->pid : 0, deadline, rem, rem_width);
    {
        uint64_t sf; Scheduler::StateLock(&sf);
        task->user_frame.rax = 0;           // resume value of nanosleep
        Scheduler::SetLiveState(task, Process_Blocked);
        task->sleep_until_ms = deadline;    // wall-clock wake; promotions read this
        // sleep_ticks stays the promotion backstop and is uint32: clamp huge
        // sleeps safely (the deadline above is what actually wakes us).
        task->sleep_ticks = (deadline - now > 0xFFFFFFFFull)
                          ? 0xFFFFFFFFu : (uint32_t)(deadline - now);
        __atomic_or_fetch(&task->flags, PROCESS_FLAG_SLEEPING, __ATOMIC_RELEASE);
        Scheduler::StateUnlock(sf);
    }
    // a signal that landed between the pre-check and the Blocked publish could
    // not claim us while we were still Running; take it now.
    if (sleep_actionable_pending(lp)) {
        {
            uint64_t sf; Scheduler::StateLock(&sf);
            Scheduler::SetLiveState(task, Process_Running);
            task->sleep_ticks = 0;
            __atomic_and_fetch(&task->flags, ~PROCESS_FLAG_SLEEPING, __ATOMIC_RELEASE);
            Scheduler::StateUnlock(sf);
        }
        sleep_wait_unregister(task);
        int32_t rr = sleep_write_rem_current(rem, rem_width, sleep_remain_ms(deadline));
        return rr ? rr : -4;
    }
    if (switch_to_ready_user(current_syscall_frame)) return 0;
    if (SMP::CpuIndex() != 0 && Scheduler::ApResumable(task)) {
        // same commit protocol as the futex park: only park if still
        // Blocked (a promotion may have raced us back to Ready/Running).
        bool park_ok = false;
        {
            uint64_t sf2; Scheduler::StateLock(&sf2);
            if (__atomic_load_n((int*)&task->state, __ATOMIC_RELAXED) ==
                (int)Process_Blocked) {
                task->last_run_cpu = (uint8_t)SMP::CpuIndex();
                task->released_ms  = Scheduler::NowMs();
                park_ok = true;
            }
            Scheduler::StateUnlock(sf2);
        }
        if (park_ok) {
            Scheduler::ReleaseOnCpu(task);   // sched=2 defers until off this stack
            SMP::ApIdleFrame(current_syscall_frame);
            current_frame_rewritten = true;
            g_sleep_parked++;   // forensics
            return 0;
        }
    }
    // with no switchable sibling it stays armed and keeps trying the scheduler between
    // ticks. the waker publishes under g_sched_lock.
    for (;;) {
        bool taken = false;
        {
            uint64_t sf3; Scheduler::StateLock(&sf3);
            taken = (__atomic_load_n((int*)&task->state, __ATOMIC_RELAXED) !=
                     (int)Process_Blocked);
            Scheduler::StateUnlock(sf3);
        }
        if (taken) {
            // deadline promotion or a signal wake already rewrote user_frame.
            sleep_wait_unregister(task);
            if (switch_to_ready_user(current_syscall_frame)) return 0;
            *current_syscall_frame = task->user_frame;   // we kept this cpu: adopt it
            current_frame_rewritten = true;
            return 0;
        }
        if (Timer::GetRealMs64() >= deadline) {
            {
                uint64_t sf4; Scheduler::StateLock(&sf4);
                Scheduler::SetLiveState(task, Process_Running);
                task->sleep_ticks = 0;
                __atomic_and_fetch(&task->flags, ~PROCESS_FLAG_SLEEPING, __ATOMIC_RELEASE);
                Scheduler::StateUnlock(sf4);
            }
            sleep_wait_unregister(task);
            return 0;
        }
        if (switch_to_ready_user(current_syscall_frame)) return 0;
        // still Blocked, nobody else ready: breathe until the next tick and
        // retry. on_cpu stays 1, so no other cpu can pick us and race this
        // stack; the hlt wakes on the PIT tick. skip the ui/net pump in the last
        // few ms so a slow composited frame cannot overshoot the deadline.
        if (SMP::CpuIndex() == 0 && deadline - Timer::GetRealMs64() > 50) {
            pump_ui_throttled();
            LinuxNetBridge::PumpTick();   // keep dns/tcp flowing like do_poll_wait
        }
        kls_relax();
        HAL::WaitForInterrupt();
    }
}


// registers this file's leaf locks (level 7) and the pty pair and table locks with the lock
// order checker.
void ls_lockcheck_register_sig() {
    LockCheck::Register(&g_alarm_lock, LockCheck::RANK_SIG, "alarm");
    LockCheck::Register(&g_ptimer_lock, LockCheck::RANK_SIG, "ptimer");   // leaf, taken from the tick too
    LockCheck::Register(&g_wait_clock_lock, LockCheck::RANK_SIG, "waitclk");
    LockCheck::Register(&g_conn_wait_lock, LockCheck::RANK_SIG, "connw");
    proc_lockcheck_register();
    Kpty::LockcheckRegister();
}

// this hook decides which signal, sched, timer and sleep syscalls run without kls.
// kurono.kls.sig=global puts the first group back under kls, kurono.kls.sleep=global the sleep
// pair, kurono.kls.sig2=global the second group and kurono.kls.sigact=global rt_sigaction.
namespace {
// kurono.kls.pty=global restores the kls-held pty ioctl, and a proc-table revert
// forces it too. if the body disagrees it rescues kls.
static bool pty_elide_off() {
    static int8_t s = -1;
    if (s < 0)
        s = (ls_kls_global() || ls_boot_flag("kurono.kls.pty=global") ||
             ls_boot_flag("kurono.kls.proctab=global")) ? 1 : 0;
    return s != 0;
}
}
bool ls_sig_kls_elide(const InterruptFrame* frame) {
    if (!frame) return false;
    // ioctl(16) on a pty fd: the tty body copies user memory through UAccess,
    // takes only its own kpty pair/table locks, and takes g_proc_lock around the
    // job-control walks. console/DRM/blockdev ioctls keep kls. sched=2 only
    // (rev-b: the old-mode free paths do not follow the finer locks).
    if (frame->rax == 16) {
        if (pty_elide_off() || !Scheduler::SchedV2()) return false;
        LinuxProcess* lp = LinuxSyscall::Current();
        int fd = (int)frame->rdi;
        if (!lp || !lp->fds || fd < 0 || fd >= LINUX_MAX_FDS) return false;
        SpinLockGuard g(fdt_hdr(lp->fds)->lock);
        if (!lp->fds[fd].open) return false;
        return lp->fds[fd].type == LFD_PTY_MASTER || lp->fds[fd].type == LFD_PTY_SLAVE;
    }
    static int8_t s_forced = -1;      // -1 unread, 1 = kurono.kls.sig=global
    static int8_t s_sleep_forced = -1;
    static int8_t s_sig2_forced = -1; // 1 = kurono.kls.sig2=global
    static int8_t s_sigact_forced = -1; // 1 = kurono.kls.sigact=global
    switch (frame->rax) {
    case 35: case 230: {              // nanosleep, clock_nanosleep
        if (s_sleep_forced < 0)
            s_sleep_forced = ls_boot_flag("kurono.kls.sleep=global") ? 1 : 0;
        if (s_sleep_forced) return false;
        // SleepMs64 registers the wake in the g_sleep_waits table, then parks
        // under g_sched_lock. the waker claims Blocked->Running before it
        // writes -EINTR/rem and any handler frame, then publishes Ready (the
        // futex claim protocol), so no cpu resumes a half-written wake; and
        // the exempt-exit donation keeps the kernel procs running.
        return true;
    }
    default: break;
    }
    // in rt_sigaction the entry update and every reader take g_sig_lock (sig_action_*);
    // the user copies are UAccess.
    if (s_sigact_forced < 0)
        s_sigact_forced = ls_boot_flag("kurono.kls.sigact=global") ? 1 : 0;
    // kill family: phase A under proc_lock, phase B under a KlsRescue in the
    // body. needs sched=2 (the old scheduler frees a reaped Process inline) and
    // the proc_lock path (kurono.kls.proctab=global). kurono.kls.kill=global
    // keeps the old kls-held bodies.
    if (frame->rax == 62 || frame->rax == 200 || frame->rax == 234 ||
        frame->rax == 129 || frame->rax == 297) {
        static int8_t s_kill_forced = -1;
        if (s_kill_forced < 0)
            s_kill_forced = (ls_kls_global() || ls_boot_flag("kurono.kls.kill=global") ||
                             ls_boot_flag("kurono.kls.proctab=global")) ? 1 : 0;
        return !s_kill_forced && Scheduler::SchedV2();
    }
    // outside sched=2 the scheduler frees a reaped Process inline and ignores any pin,
    // so stay under kls.
    if (!s_sigact_forced && frame->rax == 13) return Scheduler::SchedV2();
    // everything here writes only the caller's own Process (sched class and nice), reads only this
    // thread's sig_pending (atomic writers), or returns a constant. the scheduler picker already
    // reads sched_class and nice under g_sched_lock without kls, so kls never excluded it.
    if (s_sig2_forced < 0)
        s_sig2_forced = ls_boot_flag("kurono.kls.sig2=global") ? 1 : 0;
    if (!s_sig2_forced) {
        switch (frame->rax) {
        case 141:   // setpriority (own nice)
        case 142:   // sched_setparam (stores nothing)
        case 144:   // sched_setscheduler (own sched_class)
        case 314:   // sched_setattr (own sched_class)
        case 127:   // rt_sigpending (own sig_pending)
        case 128:   // rt_sigtimedwait: own sig_pending (atomic), own lock tables, the poll park
            return true;
        default: break;
        }
    }
    // rt_sigsuspend swaps a temporary mask onto the caller's sig_blocked and parks
    // through the 128 machinery. kurono.kls.sigsus=global reverts it.
    if (frame->rax == 130) {
        static int8_t s_sigsus_forced = -1;
        if (s_sigsus_forced < 0)
            s_sigsus_forced = (ls_kls_global() || ls_boot_flag("kurono.kls.sigsus=global") ||
                               ls_boot_flag("kurono.kls.sig=global") ||
                               ls_boot_flag("kurono.kls.sig2=global")) ? 1 : 0;
        return s_sigsus_forced == 0 && Scheduler::SchedV2();
    }
    // rt_sigreturn restores the caller's own context from the sigframe and rewrites
    // the syscall frame. delivery still takes kls at exit, and kurono.kls.sigret=global reverts this.
    if (frame->rax == 15) {
        static int8_t s_sigret_forced = -1;
        if (s_sigret_forced < 0)
            s_sigret_forced = (ls_kls_global() || ls_boot_flag("kurono.kls.sigret=global") ||
                               ls_boot_flag("kurono.kls.sig=global") ||
                               ls_boot_flag("kurono.kls.sig2=global")) ? 1 : 0;
        return s_sigret_forced == 0 && Scheduler::SchedV2();
    }
    if (s_forced < 0) s_forced = ls_boot_flag("kurono.kls.sig=global") ? 1 : 0;
    if (s_forced) return false;
    switch (frame->rax) {
    // rt_sigprocmask: only this thread's sig_blocked word; a remote signal
    // wake can claim only a Blocked task, and delivery runs under kls.
    case 14:
    // sigaltstack: the g_sigalt side table has g_sigalt_lock.
    case 131:
        return true;
    // sched/priority reads: the caller's own task or constants; the affinity
    // lookups walk the ready queue under g_sched_lock.
    case 204:   // sched_getaffinity
    case 140:   // getpriority
    case 143:   // sched_getparam
    case 145:   // sched_getscheduler
    case 146:   // sched_get_priority_max
    case 147:   // sched_get_priority_min
    case 148:   // sched_rr_get_interval
    case 315:   // sched_getattr
        return true;
    // sched_setaffinity only changes the caller's own thread, because a foreign pid
    // could name a recycled record. the own-pid walk is safe.
    case 203: {
        LinuxProcess* lp = LinuxSyscall::Current();
        if (!lp || !lp->task) return false;
        uint32_t pid = (uint32_t)frame->rdi;
        return pid == 0 || pid == lp->pid;
    }
    // alarm/getitimer/setitimer: the g_alarm_* table under g_alarm_lock, the
    // same lock the PIT sweep takes (it drops the lock before sig_post).
    case 36: case 37: case 38:
        return true;
    default:
        return false;
    }
}
