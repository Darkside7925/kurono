// the supervisor restarts a container that exits nonzero, faults or misses
// heartbeats (60 s then 30 s, kurono.kld.sup.hang). it retries after 1 s and 4 s,
// then gives up; wi-fi never gives up. kurono.kld.sup=1 turns it on.

#include "kld_supervisor.h"
#include "kld_broker.h"
#include "elf_loader.h"
#include "userspace.h"
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"   // kld reload slots
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "kcrash.h"
#include "../system/kswap.h"   // swapping a running container
#include "kld_reset.h"   // device reset between a killed driver and the next start
#include "../fs/kvfs.h"   // reload log: image size
#include "../linux/linux_syscall.h"   // exit code from the linux record

namespace KldSupervisor {
namespace {

constexpr int      MAX_RESTARTS   = 2;
constexpr uint64_t FIRST_BEAT_MS  = 60000;
constexpr int      RC_UNOBSERVED  = -3;   // the leader vanished before its exit was seen
uint64_t g_hang_ms = 30000;
constexpr uint64_t RECOVERED_MS   = 30000;
constexpr int      HB_SLOTS       = 16;

bool g_enabled = false;
bool g_sup_off = false;   // sticky kurono.kld.sup=0
bool g_give_up = false;   // kurono.kld.sup.wifigiveup=1: wi-fi gives up after three stops
ExitHook g_exit_hook = nullptr;
PidHook g_pid_hook = nullptr;
StopHook g_stop_hook = nullptr;
NoRestartHook g_no_restart_hook = nullptr;
GoneHook g_gone_hook = nullptr;
bool g_kcrash_disk = false;          // kurono.kcrash=1: records + policy on disk
volatile uint32_t g_kcrash_state = 0;   // 0 not started, 1 running, 2 done

// the first family's runner opens the crash store; the others wait for it.
void kcrash_once()
{
    uint32_t z = 0;
    if (__atomic_compare_exchange_n(&g_kcrash_state, &z, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        KCrash::BootInit(g_kcrash_disk);
        __atomic_store_n(&g_kcrash_state, 2u, __ATOMIC_RELEASE);
        return;
    }
    while (__atomic_load_n(&g_kcrash_state, __ATOMIC_ACQUIRE) != 2) Scheduler::SleepMs(20);
}

void fill_record(KCrash::Record& r, const char* fam, uint32_t bdf, uint16_t ven, uint16_t dev,
                 int pid, int rc, bool hung, int attempt, bool gave_up, const char* action)
{
    uint8_t* b = (uint8_t*)&r;
    for (uint32_t i = 0; i < sizeof(r); i++) b[i] = 0;
    r.kind = KCrash::KIND_KLD;
    for (int i = 0; i < 15 && fam[i]; i++) r.family[i] = fam[i];
    r.bdf = bdf; r.vendor = ven; r.device = dev;
    r.pid = pid; r.rc = rc;
    // 128 + n is a death by signal n (139 = segv); 9 = we killed a hang.
    r.signal = hung ? 9 : (rc > 128 && rc < 128 + 65) ? rc - 128 : 0;
    r.attempt = (uint16_t)attempt;
    r.result = gave_up ? KCrash::RES_GAVE_UP : KCrash::RES_RESTARTING;
    for (int i = 0; i < 31 && action[i]; i++) r.action[i] = action[i];
}
char g_inject_family[16];
char g_inject_kind[16];   // "segv", "hang", "nobeat", "exit0" or "segv-always", empty = none

// heartbeat table keyed by address space. the broker writes, the runner reads.
// gen tells one container instance from the next that reuses the slot.
struct HbSlot {
    uint64_t as;
    uint64_t last_ms;
    bool     seen;
    uint32_t gen;
};
HbSlot g_hb[HB_SLOTS];
uint32_t g_hb_gen = 0;
volatile uint32_t g_hb_ops = 0;   // heartbeat ops ever received

// `kld reload <family>`: families currently under run_once, and a pending
// reload request per slot. one slot per family that ran; 37 families exist in the
// match table, so 64 slots leave room for all of them and a test family.
constexpr int RL_SLOTS = 64;
struct RlSlot {
    char fam[16];
    volatile uint32_t running, want, done, parked;
    volatile uint32_t kill_now, hanging, reset_req;
    volatile uint32_t starts, hangs, pid, last_rc;
    volatile uint32_t gave_up, stopped, off, restarting;
    volatile uint64_t since_ms;
    uint32_t reset_bdf;
    char reason[96];
};
RlSlot g_rl[RL_SLOTS];
WantHook g_want_hook = nullptr;
volatile uint32_t g_hold = 0, g_live = 0;   // asleep; containers in Run between load and release
Spinlock g_rl_lock;

int rl_slot(const char* fam, bool create)
{
    g_rl_lock.Lock();
    int free_i = -1;
    for (int i = 0; i < RL_SLOTS; i++) {
        if (g_rl[i].fam[0]) {
            bool eq = true;
            for (int k = 0; k < 16; k++) { if (g_rl[i].fam[k] != fam[k]) { eq = false; break; } if (!fam[k]) break; }
            if (eq) { g_rl_lock.Unlock(); return i; }
        } else if (free_i < 0) free_i = i;
    }
    if (create && free_i >= 0) {
        RlSlot& r = g_rl[free_i];
        uint8_t* b = (uint8_t*)&r;
        for (uint32_t k = 0; k < sizeof(RlSlot); k++) b[k] = 0;
        int k = 0;
        while (fam[k] && k < 15) { r.fam[k] = fam[k]; k++; }
        r.fam[k] = 0;
        r.since_ms = Timer::GetRealMs64();
    }
    g_rl_lock.Unlock();
    return create ? free_i : -1;
}

void rl_reason(int rl, const char* r)
{
    if (rl < 0) return;
    g_rl_lock.Lock();
    int k = 0;
    while (r && r[k] && k < 95) { g_rl[rl].reason[k] = r[k]; k++; }
    g_rl[rl].reason[k] = 0;
    g_rl[rl].since_ms = Timer::GetRealMs64();
    g_rl_lock.Unlock();
}
void rl_reason_rc(int rl, const char* a, int rc)
{
    if (rl < 0) return;
    g_rl_lock.Lock();
    int k = 0;
    while (a && a[k] && k < 80) { g_rl[rl].reason[k] = a[k]; k++; }
    char t[16]; int n = 0;
    if (rc < 0) { g_rl[rl].reason[k++] = '-'; rc = -rc; }
    do { t[n++] = (char)('0' + rc % 10); rc /= 10; } while (rc && n < 15);
    while (n && k < 95) g_rl[rl].reason[k++] = t[--n];
    g_rl[rl].reason[k] = 0;
    g_rl[rl].since_ms = Timer::GetRealMs64();
    g_rl_lock.Unlock();
}

bool streq(const char* a, const char* b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

const char* find_token(const char* s, const char* prefix)
{
    const char* p = s;
    while (p && *p) {
        while (*p == ' ' || *p == '\t') p++;
        const char* t = p;
        const char* q = prefix;
        while (*q && *t == *q) { t++; q++; }
        if (!*q) return t;
        while (*p && *p != ' ' && *p != '\t') p++;
    }
    return nullptr;
}

int hb_register(uint64_t as)
{
    for (int i = 0; i < HB_SLOTS; i++) {
        uint64_t z = 0;
        if (__atomic_compare_exchange_n(&g_hb[i].as, &z, as, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&g_hb[i].last_ms, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&g_hb[i].seen, false, __ATOMIC_RELEASE);
            __atomic_store_n(&g_hb[i].gen, __atomic_add_fetch(&g_hb_gen, 1u, __ATOMIC_ACQ_REL), __ATOMIC_RELEASE);
            return i;
        }
    }
    return -1;
}

void hb_clear(int slot)
{
    if (slot < 0) return;
    __atomic_store_n(&g_hb[slot].seen, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_hb[slot].as, 0, __ATOMIC_RELEASE);
}

void log_fam(const char* fam, const char* msg)
{
    SerialLogger::Log("[kld-sup] ");
    SerialLogger::Log(fam);
    SerialLogger::Log(msg);
}

// one container run. returns its exit code; *hung tells whether we killed it.
int run_once(Process* p, const char* const* av, const char* const* envp, int slot,
             const char* fam, bool* hung, bool* recovered_log, int rl, bool* reloaded, const char* arg)
{
    *hung = false;
    *reloaded = false;
    if (!Userspace::CanSpawnDetached()) {
        // no detached launch in this boot: the old blocking run, crash restart
        // only (no hang detection possible while we are inside it).
        return Userspace::RunProcessWithArgs(p, av, envp);
    }
    DetachedHandle h;
    int sr = Userspace::SpawnDetached(p, av, envp, 0, 0, &h);
    if (sr < 0) return Userspace::RunProcessWithArgs(p, av, envp);
    uint32_t gen = slot >= 0 ? __atomic_load_n(&g_hb[slot].gen, __ATOMIC_ACQUIRE) : 0;
    uint64_t t0 = Timer::GetRealMs64(), asked = t0, kill_at = 0;
    // the touchpad's driver is asked first and killed a moment later: it ends its transfer and puts
    // the pad to sleep. killed in the middle of one it leaves the pad waiting on the bus.
    auto end_it = [&]() {
        if (!streq(fam, "i2chid")) { Scheduler::KillProcessGroupAsync(h.kpid, nullptr); return; }
        LinuxSyscall::PostSignalIdx(h.slot, 15);
        kill_at = Timer::GetRealMs64() + 1500;
    };
    while (Userspace::DetachedAlive(h)) {
        uint64_t now = Timer::GetRealMs64();
        if (kill_at && now >= kill_at) {
            kill_at = 0;
            log_fam(fam, " did not end by itself, killed\r\n");
            Scheduler::KillProcessGroupAsync(h.kpid, nullptr);
        }
        if (!*hung && slot >= 0) {
            // the clock starts at container start: no first beat in 60 s is a
            // hang too, then g_hang_ms of silence after the last beat.
            bool seen = __atomic_load_n(&g_hb[slot].seen, __ATOMIC_ACQUIRE);
            uint64_t last = seen ? __atomic_load_n(&g_hb[slot].last_ms, __ATOMIC_ACQUIRE) : t0;
            uint64_t bound = seen ? g_hang_ms : FIRST_BEAT_MS;
            if (now > last && now - last > bound) {
                // same instance? (our slot generation + the scheduler still has
                // this pid as this struct, not yet terminated)
                int st = 0;
                bool same = __atomic_load_n(&g_hb[slot].gen, __ATOMIC_ACQUIRE) == gen &&
                            __atomic_load_n(&g_hb[slot].as, __ATOMIC_ACQUIRE) == h.as &&
                            Scheduler::TaskStateByPid(h.kpid, h.proc, &st, nullptr) &&
                            st != (int)Process_Terminated;
                if (same) {
                    *hung = true;
                    if (rl >= 0) {
                        __atomic_store_n(&g_rl[rl].hanging, 1u, __ATOMIC_RELEASE);
                        __atomic_store_n(&g_rl[rl].reset_req, 1u, __ATOMIC_RELEASE);
                        __atomic_add_fetch(&g_rl[rl].hangs, 1u, __ATOMIC_ACQ_REL);
                        char why[96]; int n = 0;
                        const char* a = seen ? "hung: no heartbeat for " : "hung: no first heartbeat in ";
                        while (*a && n < 80) why[n++] = *a++;
                        char t[16]; int tn = 0; int v = (int)(now - last);
                        if (v < 0) v = 0;
                        do { t[tn++] = (char)('0' + v % 10); v /= 10; } while (v && tn < 15);
                        while (tn && n < 90) why[n++] = t[--tn];
                        why[n++] = 'm'; why[n++] = 's'; why[n] = 0;
                        rl_reason(rl, why);
                    }
                    log_fam(fam, seen ? " hung (no heartbeat for " : " hung (no first heartbeat in ");
                    SerialLogger::LogDec((int)(now - last));
                    SerialLogger::Log(" ms)\r\n");
                    Scheduler::KillProcessGroupAsync(h.kpid, nullptr);
                }
            }
        }
        if (rl >= 0 && !*reloaded && __atomic_exchange_n(&g_rl[rl].kill_now, 0u, __ATOMIC_ACQ_REL)) {
            // --force or a hung container: kill it at once; the device is reset before the next start
            __atomic_store_n(&g_rl[rl].want, 0u, __ATOMIC_RELEASE);
            *reloaded = true;
            log_fam(fam, " force restart, killing the container\r\n");
            Scheduler::KillProcessGroupAsync(h.kpid, nullptr);
        }
        if (!*reloaded && __atomic_load_n(&g_hold, __ATOMIC_ACQUIRE) == 1) {
            *reloaded = true;   // started again after the wake, not a crash
            log_fam(fam, " stopping for sleep\r\n");
            end_it();
        }
        if (rl >= 0 && !*reloaded && __atomic_load_n(&g_rl[rl].want, __ATOMIC_ACQUIRE)) {
            // a requested reload: stop this instance, the loop loads the
            // (new) image from the same path without counting a crash
            __atomic_store_n(&g_rl[rl].want, 0u, __ATOMIC_RELEASE);
            *reloaded = true;
            log_fam(fam, " reload requested, stopping the container\r\n");
            end_it();
        }
        if (g_want_hook && !*reloaded && !*hung && now - asked >= 500) {
            asked = now;
            bool stop = false;
            const char* w = g_want_hook(fam, arg, &stop);
            if (stop || w != arg) {
                *reloaded = true;
                log_fam(fam, stop ? " switched off, stopping the container\r\n" : " starts again with other work\r\n");
                end_it();
            }
        }
        if (recovered_log && !*recovered_log && !*hung && now - t0 >= RECOVERED_MS) {
            *recovered_log = true;
            log_fam(fam, " recovered\r\n");
        }
        KCrash::FlushPending();   // records a busy disk deferred
        // 5 ms like RunDetached: a leader reaped between two polls is never
        // seen Terminated.
        Scheduler::SleepMs(5);
    }
    // the exit code is read by pid under the scheduler lock (DetachedAlive) or,
    // if the leader left the task list unseen, from its linux record (a static
    // table, revalidated by slot + linux pid under the layer lock) before
    // ReapDetached destroys it. never from the Process struct. still unknown
    // = a failure, never 0.
    bool known = h.exit_known;
    int lp_code = 0;
    if (!known) {
        LinuxSyscall::LayerLock();
        LinuxProcess* lp = LinuxSyscall::GetProcess(h.slot);
        if (lp && lp->pid == h.lpid && lp->exited) { lp_code = lp->exit_code; known = true; }
        LinuxSyscall::LayerUnlock();
    }
    int rc = Userspace::ReapDetached(h);
    if (h.exit_known == false && known) rc = lp_code;
    if (!known) {
        // a reload killed it on purpose: its exit code does not matter
        if (!*reloaded) log_fam(fam, " exit not observed, treated as a failure\r\n");
        rc = RC_UNOBSERVED;
    }
    return rc;
}

// nothing runs for this family: it gave up, ended by itself or was switched off.
// it waits until somebody asks (RequestReload) or the switch in settings changes,
// then returns the argument for the next start.
const char* park(const char* fam, const char* arg)
{
    int rl = rl_slot(fam, true);
    if (rl < 0) for (;;) Scheduler::SleepMs(60000);
    bool stop0 = false;
    if (g_stop_hook && g_stop_hook(fam)) {
        __atomic_store_n(&g_rl[rl].parked, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_rl[rl].want, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_rl[rl].stopped, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_rl[rl].off, 0u, __ATOMIC_RELEASE);
        rl_reason(rl, "stopped for good");
        if (g_gone_hook) g_gone_hook(fam);
        log_fam(fam, " stopped for good\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    const char* w0 = g_want_hook ? g_want_hook(fam, arg, &stop0) : arg;
    __atomic_store_n(&g_rl[rl].want, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_rl[rl].parked, 1u, __ATOMIC_RELEASE);
    if (stop0) { __atomic_store_n(&g_rl[rl].off, 1u, __ATOMIC_RELEASE); rl_reason(rl, "off: switched off"); }
    for (;;) {
        Scheduler::SleepMs(250);
        if (KCrash::Pending()) KCrash::FlushPending();   // whatever a busy disk still holds
        if (g_stop_hook && g_stop_hook(fam)) {
            __atomic_store_n(&g_rl[rl].parked, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&g_rl[rl].want, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&g_rl[rl].stopped, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&g_rl[rl].off, 0u, __ATOMIC_RELEASE);
            rl_reason(rl, "stopped for good");
            if (g_gone_hook) g_gone_hook(fam);
            log_fam(fam, " stopped for good\r\n");
            for (;;) Scheduler::SleepMs(60000);
        }
        bool stop = false;
        const char* w = g_want_hook ? g_want_hook(fam, arg, &stop) : arg;
        const bool asked = __atomic_exchange_n(&g_rl[rl].want, 0u, __ATOMIC_ACQ_REL) != 0;
        if (stop) {
            stop0 = true;
            if (!__atomic_load_n(&g_rl[rl].off, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(&g_rl[rl].off, 1u, __ATOMIC_RELEASE);
                rl_reason(rl, "off: switched off");
            }
            continue;                                        // switched off: the next change starts it
        }
        if (!asked && !stop0 && w == w0) continue;
        __atomic_store_n(&g_rl[rl].parked, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_rl[rl].stopped, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_rl[rl].off, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_rl[rl].gave_up, 0u, __ATOMIC_RELEASE);
        rl_reason(rl, asked ? "starting again on request" : "starting again, its switch changed");
        log_fam(fam, asked ? " started again on request\r\n" : " started again, its switch changed\r\n");
        return w;
    }
}

// the dead instance's address space (and its fixed image-window frames) goes
// to the deferred reaper; wait for it to drain before reloading, max 5 s. a
// fault-killed group may never show in the reap counters, so the load retry
// below covers the rest (up to 25 s).
void wait_old_freed(const char* fam, uint64_t freed_before)
{
    uint64_t t0 = Timer::GetRealMs64();
    for (;;) {
        uint64_t fr = 0, lk = 0; int pe = 0;
        Scheduler::ReapStats(&fr, &pe, &lk);
        uint64_t el = Timer::GetRealMs64() - t0;
        if ((fr > freed_before && pe == 0) || el >= 5000) {
            log_fam(fam, " waiting for the old instance to be freed (");
            SerialLogger::LogDec((int)el);
            SerialLogger::Log(" ms)\r\n");
            return;
        }
        Scheduler::SleepMs(100);
    }
}

}  // namespace

void BootInit(const char* cmdline)
{
    if (!cmdline) return;
    const char* s = find_token(cmdline, "kurono.kld.sup=");
    if (s && s[0] == '0' && (s[1] == 0 || s[1] == ' ' || s[1] == '\t')) g_sup_off = true;
    g_enabled = !g_sup_off && s && s[0] == '1';
    const char* gu = find_token(cmdline, "kurono.kld.sup.wifigiveup=");
    g_give_up = gu && gu[0] == '1';
    const char* hg = find_token(cmdline, "kurono.kld.sup.hang=");
    if (hg) {
        uint64_t v = 0;
        while (*hg >= '0' && *hg <= '9' && v < 100000) v = v * 10 + (uint64_t)(*hg++ - '0');
        if (v >= 5 && v <= 3600) g_hang_ms = v * 1000;
    }
    const char* kc = find_token(cmdline, "kurono.kcrash=");
    g_kcrash_disk = kc && kc[0] == '1';
    g_inject_family[0] = 0;
    g_inject_kind[0] = 0;
    const char* f = find_token(cmdline, "kurono.faultinject=kld:");
    if (!f) return;
    int n = 0;
    while (f[n] && f[n] != ':' && f[n] != ' ' && n < 15) { g_inject_family[n] = f[n]; n++; }
    g_inject_family[n] = 0;
    if (f[n] != ':') { g_inject_family[0] = 0; return; }
    const char* k = f + n + 1;
    int m = 0;
    while (k[m] && k[m] != ' ' && k[m] != '\t' && m < 15) { g_inject_kind[m] = k[m]; m++; }
    g_inject_kind[m] = 0;
    if (!streq(g_inject_kind, "segv") && !streq(g_inject_kind, "hang") &&
        !streq(g_inject_kind, "exit0") && !streq(g_inject_kind, "segv-always") &&
        !streq(g_inject_kind, "nobeat")) {
        g_inject_family[0] = 0;
        g_inject_kind[0] = 0;
    }
}

bool Enabled() { return g_enabled; }

const char* FaultInjectEnv(const char* family)
{
    if (!family || !g_inject_kind[0] || !streq(g_inject_family, family)) return nullptr;
    if (streq(g_inject_kind, "hang")) return "KLD_FAULTINJECT=hang";
    if (streq(g_inject_kind, "nobeat")) return "KLD_FAULTINJECT=nobeat";
    if (streq(g_inject_kind, "exit0")) return "KLD_FAULTINJECT=exit0";
    return "KLD_FAULTINJECT=segv";
}
void SetEnabled(bool on) { if (!(on && g_sup_off)) g_enabled = on; }
bool DisabledByBoot() { return g_sup_off; }
void SetExitHook(ExitHook hook) { g_exit_hook = hook; }
void SetJobHooks(PidHook pid, StopHook stop, NoRestartHook no_restart, GoneHook gone)
{
    g_pid_hook = pid; g_stop_hook = stop; g_no_restart_hook = no_restart; g_gone_hook = gone;
}
void SetWantHook(WantHook hook) { g_want_hook = hook; }

int RequestReloadEx(const char* family, bool force)
{
    if (g_sup_off) return -1;   // a wi-fi driver runs supervised also when nothing turned it on for all
    int i = rl_slot(family, false);
    if (i < 0 || (!__atomic_load_n(&g_rl[i].running, __ATOMIC_ACQUIRE) && !__atomic_load_n(&g_rl[i].parked, __ATOMIC_ACQUIRE))) return -2;
    if (force) {
        // a parked one is only started: a kill left behind would end the new container at once
        if (__atomic_load_n(&g_rl[i].running, __ATOMIC_ACQUIRE)) __atomic_store_n(&g_rl[i].kill_now, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_rl[i].reset_req, 1u, __ATOMIC_RELEASE);
    }
    rl_reason(i, force ? "restart requested (force)" : "restart requested");
    __atomic_store_n(&g_rl[i].want, 1u, __ATOMIC_RELEASE);
    return 0;
}

int RequestReload(const char* family)
{
    return RequestReloadEx(family, false);
}

bool Info(const char* family, FamilyInfo* out)
{
    if (!out) return false;
    for (uint32_t k = 0; k < sizeof(*out); k++) ((uint8_t*)out)[k] = 0;
    int i = rl_slot(family, false);
    if (i < 0) return false;
    g_rl_lock.Lock();
    out->known = true;
    out->running = __atomic_load_n(&g_rl[i].running, __ATOMIC_ACQUIRE) != 0;
    out->parked = __atomic_load_n(&g_rl[i].parked, __ATOMIC_ACQUIRE) != 0;
    out->hanging = __atomic_load_n(&g_rl[i].hanging, __ATOMIC_ACQUIRE) != 0;
    out->gave_up = __atomic_load_n(&g_rl[i].gave_up, __ATOMIC_ACQUIRE) != 0;
    out->stopped = __atomic_load_n(&g_rl[i].stopped, __ATOMIC_ACQUIRE) != 0;
    out->off = __atomic_load_n(&g_rl[i].off, __ATOMIC_ACQUIRE) != 0;
    out->starts = __atomic_load_n(&g_rl[i].starts, __ATOMIC_ACQUIRE);
    out->hangs = __atomic_load_n(&g_rl[i].hangs, __ATOMIC_ACQUIRE);
    out->pid = __atomic_load_n(&g_rl[i].pid, __ATOMIC_ACQUIRE);
    out->last_rc = __atomic_load_n(&g_rl[i].last_rc, __ATOMIC_ACQUIRE);
    out->since_ms = __atomic_load_n(&g_rl[i].since_ms, __ATOMIC_ACQUIRE);
    int k = 0;
    while (k < 95 && g_rl[i].reason[k]) { out->reason[k] = g_rl[i].reason[k]; k++; }
    out->reason[k] = 0;
    g_rl_lock.Unlock();
    return true;
}

bool Hold(bool on, uint32_t max_ms)
{
    __atomic_store_n(&g_hold, on ? 1u : 0u, __ATOMIC_SEQ_CST);
    if (!on) return true;
    uint64_t t0 = Timer::GetRealMs64();
    while (__atomic_load_n(&g_live, __ATOMIC_SEQ_CST)) {
        if (Timer::GetRealMs64() - t0 > max_ms) return false;
        Scheduler::SleepMs(20);
    }
    return true;
}

// the pc is about to restart or to go off and every program was asked to end: nothing is started any
// more. the touchpad's driver counted as crashed and was started anew right before the reset, which
// then cut it off in the middle of its talk with the pad.
void Ending(bool on) { __atomic_store_n(&g_hold, on ? 2u : 0u, __ATOMIC_SEQ_CST); }

uint32_t ReloadCount(const char* family)
{
    int i = rl_slot(family, false);
    return i < 0 ? 0 : __atomic_load_n(&g_rl[i].done, __ATOMIC_ACQUIRE);
}

bool Running(const char* family)
{
    int i = rl_slot(family, false);
    return i >= 0 && __atomic_load_n(&g_rl[i].running, __ATOMIC_ACQUIRE);
}

bool Parked(const char* family)
{
    int i = rl_slot(family, false);
    return i >= 0 && __atomic_load_n(&g_rl[i].parked, __ATOMIC_ACQUIRE);
}

void Heartbeat(uint64_t as)
{
    if (!as) return;
    // the first op ever is logged, so a boot without it proves none came.
    if (__atomic_fetch_add(&g_hb_ops, 1u, __ATOMIC_RELAXED) == 0)
        SerialLogger::Log("[kld-sup] first heartbeat op received\r\n");
    for (int i = 0; i < HB_SLOTS; i++) {
        if (__atomic_load_n(&g_hb[i].as, __ATOMIC_ACQUIRE) != as) continue;
        __atomic_store_n(&g_hb[i].last_ms, Timer::GetRealMs64(), __ATOMIC_RELEASE);
        __atomic_store_n(&g_hb[i].seen, true, __ATOMIC_RELEASE);
        return;
    }
}

bool IsWifi(const char* f)
{
    static const char* const k[] = { "iwlwifi", "mt7921e", "mt7925", "ath11k", "ath12k", "rtw89", "hwsim" };
    for (const char* w : k) if (streq(f, w)) return true;
    return false;
}

void Run(const char* family, const char* path, const char* arg, uint32_t pin)
{
    int restarts = 0;
    // hwsim's step test runs once and ends
    const bool keep = IsWifi(family) && !(streq(family, "hwsim") && !arg) && !g_give_up;
    bool first = true;
    kcrash_once();
    int rl = rl_slot(family, true);
    if (KCrash::FamilyDisabled(family)) {
        if (rl >= 0) {
            __atomic_store_n(&g_rl[rl].off, 1u, __ATOMIC_RELEASE);
            rl_reason(rl, "off: disabled in KDRIVERS.CFG");
        }
        log_fam(family, " disabled in KDRIVERS.CFG, not started\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    uint32_t bdf = 0; uint16_t ven = 0, dev = 0;
    bool parked = false;
    for (;;) {
        if (g_stop_hook && g_stop_hook(family)) {
            if (g_gone_hook) g_gone_hook(family);
            if (rl >= 0) {
                __atomic_store_n(&g_rl[rl].stopped, 1u, __ATOMIC_RELEASE);
                rl_reason(rl, "stopped for good");
            }
            log_fam(family, " stopped for good\r\n");
            for (;;) Scheduler::SleepMs(60000);
        }
        // here, before this one counts as live: a parked family must not hold up a sleep or a swap
        if (!parked && g_want_hook) {
            const char* w = g_want_hook(family, arg, &parked);
            if (!parked) arg = w;
            else if (rl >= 0) {
                __atomic_store_n(&g_rl[rl].off, 1u, __ATOMIC_RELEASE);
                rl_reason(rl, "off: switched off");
            }
        }
        if (parked) { arg = park(family, arg); parked = false; restarts = 0; continue; }
        int pid = 0;
        for (;;) {
            __atomic_add_fetch(&g_live, 1u, __ATOMIC_SEQ_CST);
            if (!__atomic_load_n(&g_hold, __ATOMIC_SEQ_CST)) break;
            __atomic_sub_fetch(&g_live, 1u, __ATOMIC_SEQ_CST);
            Scheduler::SleepMs(100);
        }
        struct Live { ~Live() { __atomic_sub_fetch(&g_live, 1u, __ATOMIC_SEQ_CST); } } live;
        if (rl >= 0 && __atomic_exchange_n(&g_rl[rl].reset_req, 0u, __ATOMIC_ACQ_REL)) {
            char how[64];
            how[0] = 0;
            const bool ok = KldReset::Device(family, g_rl[rl].reset_bdf, how, (int)sizeof(how), 2000);
            log_fam(family, " reset device: ");
            SerialLogger::Log(ok ? how : (how[0] ? how : "no reset method"));
            SerialLogger::Log("\r\n");
        }
        if (rl >= 0 && __atomic_load_n(&g_rl[rl].restarting, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&g_rl[rl].restarting, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&g_rl[rl].since_ms, Timer::GetRealMs64(), __ATOMIC_RELEASE);
        }
        const char* image_path = KSwap::DriverPath(family, path);
        Process* p = ElfLoader::LoadELF64FromVFS(image_path, family);
        // a restart can race the reaper (wait_old_freed bounds that); a load
        // that still fails counts as a failed restart.
        for (int tries = 0; !p && !first && tries < 50; tries++) {
            Scheduler::SleepMs(500);
            p = ElfLoader::LoadELF64FromVFS(image_path, family);
        }
        int rc;
        bool hung = false;
        bool recovered = false;
        bool reloaded = false;
        uint64_t ran = 0;
        if (!p) {
            SerialLogger::Log("[kld-auto] load FAILED\r\n");
            if (KSwap::DriverLoadFailed(family)) continue;
            if (rl >= 0) rl_reason(rl, first ? "container image did not load" : "reload failed: container image did not load");
            if (first && !keep) {
                if (g_gone_hook) g_gone_hook(family);
                if (rl >= 0) { __atomic_store_n(&g_rl[rl].stopped, 1u, __ATOMIC_RELEASE); __atomic_store_n(&g_rl[rl].parked, 1u, __ATOMIC_RELEASE); }
                parked = true;
                continue;
            }
            log_fam(family, " reload FAILED\r\n");
            rc = -2;
        } else {
            // the fault injection goes to the FIRST start only, so the restart must
            // come up clean.
            // segv-always (test only) re-arms on every start.
            bool always = streq(g_inject_kind, "segv-always");
            bool inject = (first || always) && g_inject_kind[0] && streq(g_inject_family, family);
            const char* inj_env = streq(g_inject_kind, "hang")  ? "KLD_FAULTINJECT=hang"
                                : streq(g_inject_kind, "nobeat") ? "KLD_FAULTINJECT=nobeat"
                                : streq(g_inject_kind, "exit0") ? "KLD_FAULTINJECT=exit0"
                                                                : "KLD_FAULTINJECT=segv";
            const char* av[] = { path, arg, nullptr };
            // KLD_SUPERVISED=1 starts the shim's heartbeat thread; an unsupervised
            // container never sends the op.
            const char* envp[] = { "PATH=/usr/bin", "KLD_SUPERVISED=1", inject ? inj_env : nullptr, nullptr };
            if (inject) {
                log_fam(family, " fault injection armed: ");
                SerialLogger::Log(g_inject_kind);
                SerialLogger::Log("\r\n");
            }
            first = false;
            uint64_t as = p->address_space;
            pid = (int)p->pid;
            KldBroker::SetDmaBudgetForName(as, path, (int)p->pid);
            // the same pin as without the supervisor: this device and no other. a
            // driver that matches by class or vendor only finds nothing without it.
            if (pin != 0xFFFFFFFFu && !KldBroker::SetPreferredBdf(as, pin)) {
                log_fam(family, " not started: no broker record to pin its device\r\n");
                KldBroker::ReleaseAddressSpace(as);
                Scheduler::DestroyProcess(p);
                if (keep) { Scheduler::SleepMs(30000); continue; }
                for (;;) Scheduler::SleepMs(60000);
            }
            uint32_t inst = KldBroker::ContainerId(as);   // broker slot identity
            int slot = hb_register(as);
            uint64_t t0 = Timer::GetRealMs64();
            uint64_t fr0 = 0, lk0 = 0; int pe0 = 0;
            Scheduler::ReapStats(&fr0, &pe0, &lk0);   // reaps before this run
            bool* rlog = restarts > 0 ? &recovered : nullptr;
            if (rl >= 0) {
                __atomic_store_n(&g_rl[rl].kill_now, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&g_rl[rl].running, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&g_rl[rl].hanging, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&g_rl[rl].gave_up, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&g_rl[rl].stopped, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&g_rl[rl].off, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&g_rl[rl].pid, (uint32_t)p->pid, __ATOMIC_RELEASE);
                __atomic_add_fetch(&g_rl[rl].starts, 1u, __ATOMIC_ACQ_REL);
                rl_reason(rl, "running");
            }
            KSwap::DriverStarted(family, p->pid, as);
            if (g_pid_hook) g_pid_hook(family, (uint32_t)p->pid);
            rc = run_once(p, av, envp, slot, family, &hung, rlog, rl, &reloaded, arg);
            if (g_pid_hook) g_pid_hook(family, 0);
            if (rl >= 0) {
                __atomic_store_n(&g_rl[rl].running, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&g_rl[rl].pid, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&g_rl[rl].last_rc, (uint32_t)rc, __ATOMIC_RELEASE);
            }
            ran = Timer::GetRealMs64() - t0;
            SerialLogger::Log("[kld-auto] ");
            SerialLogger::Log(family);
            SerialLogger::Log(" container exited rc=");
            SerialLogger::LogDec(rc);
            SerialLogger::Log("\r\n");
            // device identity for the crash record, before the grants go.
            // release keyed on this instance: skipped when the broker record is
            // gone or now belongs to a different container.
            uint32_t now_id = KldBroker::ContainerId(as);
            if (now_id == inst && inst != 0) {
                KldBroker::GrantInfoForRelease(as, &bdf, &ven, &dev);
                if (rl >= 0 && bdf) __atomic_store_n(&g_rl[rl].reset_bdf, bdf, __ATOMIC_RELEASE);
                KldBroker::ReleaseInstance(as, inst);
            } else {
                log_fam(family, now_id ? " broker record belongs to another instance, release skipped\r\n"
                                       : " broker record already released\r\n");
            }
            hb_clear(slot);
            wait_old_freed(family, fr0);
        }
        if (p && KSwap::DriverExited(family)) { restarts = 0; continue; }   // a swap, not a crash
        if (__atomic_load_n(&g_hold, __ATOMIC_ACQUIRE) == 2) { restarts = 0; continue; }   // the pc goes down, not a crash
        if (reloaded) {
            // not a failure: no restart budget, no crash record, no delay
            restarts = 0;
            // the last words of the old driver are not the new one's. here nobody writes: the
            // old one is gone, the next is not loaded.
            static const char* const kOld[] = { "wifi_state", "wifi_scan", "wifi_hwrestart", "wifi_ctl" };
            if (IsWifi(family))
                for (const char* f : kOld) {
                    char pa[48]; int k = 0;
                    for (const char* q = "/system/run/kld/"; *q; q++) pa[k++] = *q;
                    for (const char* q = f; *q; q++) pa[k++] = *q;
                    pa[k] = 0;
                    KVFS::Unlink(pa);
                }
            log_fam(family, " loading ");
            SerialLogger::Log(path);
            SerialLogger::Log(" (");
            SerialLogger::LogDec(KVFS::GetFileSize(path));
            SerialLogger::Log(" bytes)\r\n");
            if (rl >= 0) {
                __atomic_fetch_add(&g_rl[rl].done, 1u, __ATOMIC_ACQ_REL);
                __atomic_store_n(&g_rl[rl].restarting, 1u, __ATOMIC_RELEASE);
                if (!__atomic_load_n(&g_rl[rl].reset_req, __ATOMIC_ACQUIRE)) rl_reason(rl, "restarting");
            }
            log_fam(family, " reloading after ");
            SerialLogger::LogDec((int)ran);
            SerialLogger::Log(" ms\r\n");
            continue;
        }
        if (hung && rc == 0) rc = -9;
        if (g_stop_hook && g_stop_hook(family)) {
            if (g_gone_hook) g_gone_hook(family);
            if (rl >= 0) { __atomic_store_n(&g_rl[rl].stopped, 1u, __ATOMIC_RELEASE); rl_reason(rl, "stopped for good"); }
            log_fam(family, " stopped for good\r\n");
            for (;;) Scheduler::SleepMs(60000);
        }
        if (g_no_restart_hook && g_no_restart_hook(family, rc)) {
            if (g_gone_hook) g_gone_hook(family);
            if (rl >= 0) {
                __atomic_store_n(&g_rl[rl].stopped, 1u, __ATOMIC_RELEASE);
                rl_reason_rc(rl, "not restarted, exit code ", rc);
            }
            log_fam(family, " not restarted\r\n");
            for (;;) Scheduler::SleepMs(60000);
        }
        if (g_exit_hook) g_exit_hook(family, !keep && rc != 0 && restarts >= MAX_RESTARTS && !(recovered || ran >= RECOVERED_MS), rc);
        if (rc == 0 && !keep) {
            if (g_gone_hook) g_gone_hook(family);
            if (rl >= 0) {
                __atomic_store_n(&g_rl[rl].stopped, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&g_rl[rl].parked, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&g_rl[rl].hanging, 0u, __ATOMIC_RELEASE);
                rl_reason(rl, "exited cleanly");
            }
            parked = true;
            continue;
        }   // clean exit: no restart
        if (restarts > 0 && (recovered || ran >= RECOVERED_MS)) {
            if (!recovered) log_fam(family, " recovered\r\n");
            restarts = 0;
        }
        if (restarts >= MAX_RESTARTS && !keep) {
            KCrash::Record r;
            fill_record(r, family, bdf, ven, dev, pid, rc, hung, restarts, true,
                        "gave up after 2 restarts");
            KCrash::Report(r);
            KCrash::NoteGiveUp(family);
            if (g_gone_hook) g_gone_hook(family);
            if (rl >= 0) {
                __atomic_store_n(&g_rl[rl].gave_up, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&g_rl[rl].parked, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&g_rl[rl].hanging, 0u, __ATOMIC_RELEASE);
                if (hung) rl_reason(rl, "gave up after 3 stops: hung");
                else if (rc == -2) rl_reason(rl, "gave up after 3 stops: image did not load");
                else rl_reason_rc(rl, "gave up after 3 stopped runs, last exit code ", rc);
            }
            log_fam(family, " FAILED after 2 restarts\r\n");
            parked = true;
            continue;
        }
        restarts++;
        if (rl >= 0) {
            __atomic_store_n(&g_rl[rl].restarting, 1u, __ATOMIC_RELEASE);
            if (!hung) rl_reason_rc(rl, "restarting after rc=", rc);
        }
        int delay_s = restarts == 1 ? 1 : restarts == 2 ? 4 : restarts == 3 ? 10 : restarts == 4 ? 30 : 60;
        if (restarts <= 5 || restarts % 30 == 0) {   // not a record every minute for ever
            // the record goes out BEFORE the retry.
            KCrash::Record r;
            fill_record(r, family, bdf, ven, dev, pid, rc, hung, restarts, false,
                        rc == -2 ? "reload failed, restart" : hung ? "killed (hang), restart" : "restart");
            KCrash::Report(r);
        }
        log_fam(family, " stopped (rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("), restart ");
        SerialLogger::LogDec(restarts);
        SerialLogger::Log(keep ? " (no limit) in " : " of 2 in ");
        SerialLogger::LogDec(delay_s);
        SerialLogger::Log(" s\r\n");
        Scheduler::SleepMs((uint32_t)delay_s * 1000);
    }
}

}  // namespace KldSupervisor

// end of file.
