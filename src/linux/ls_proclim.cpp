// per-process limits, prctl state, parent death, cpu timers, flock and queued
// siginfo for the linux syscall layer. all of it sits in side tables keyed by the
// linux process slot; process-wide state lives in the thread group leader's slot.
#include "ls_proclim.h"
#include "../system/limits.h"

extern void hal_pid_cpu_ms(uint32_t pid, uint64_t* user_ms, uint64_t* sys_ms, uint64_t* total_ms);
extern void hal_pid_cpu_forget(uint32_t pid);

using namespace lsx;

namespace plim {
namespace {

constexpr int      NRL = 16;
constexpr uint64_t RINF = ~0ull;
enum { R_CPU = 0, R_FSIZE = 1, R_STACK = 3, R_NPROC = 6, R_NOFILE = 7, R_AS = 9 };

struct Rlim { uint64_t cur, max; };

struct ProcX {
    Rlim     rl[NRL];
    uint8_t  dumpable, keepcaps, nnp, subreaper;
    uint8_t  pdeathsig, reparented, death_noted, wait_restart;
    uint8_t  captured, charged, cpu_armed, vfork;
    uint32_t persona;            // personality(2), kept over fork and exec
    uint64_t robust_head;
    uint64_t dead_u, dead_s;     // exited threads of this group, ms
    uint64_t kid_u, kid_s;       // waited-for children, ms
    uint64_t exit_u, exit_s;     // this process and its children at death
    uint64_t virt_left, virt_int, prof_left, prof_int;   // cpu itimers, ms
    uint64_t cpu_used, cpu_xcpu_at;                      // RLIMIT_CPU, ms
};

ProcX    g_x[LINUX_MAX_PROCS];
Spinlock g_plim_lock;            // leaf: nothing is taken or posted under it
volatile uint32_t g_cpu_armed = 0;
bool     g_has_as = false, g_has_fsize = false, g_has_nproc = false;

bool slot_ok(int s) { return s >= 0 && s < LINUX_MAX_PROCS; }

void set_defaults(ProcX& x) {
    for (int i = 0; i < NRL; i++) { x.rl[i].cur = RINF; x.rl[i].max = RINF; }
    // musl and firefox size the main stack from this; busybox sizes arrays from nofile
    x.rl[R_STACK].cur = x.rl[R_STACK].max = 8ULL * 1024 * 1024;
    x.rl[R_NOFILE].cur = x.rl[R_NOFILE].max = LINUX_MAX_FDS;
    x.dumpable = 1;
}

void apply_nofile(LinuxFd* fds, uint64_t cur) {
    if (!fds) return;
    fdt_hdr(fds)->nofile_plus1 = cur < LINUX_MAX_FDS ? (uint16_t)(cur + 1) : 0;
}

bool same_group(LinuxProcess* a, LinuxProcess* b) {
    return a && b && leader_slot(a) == leader_slot(b);
}

bool is_thread_record(LinuxProcess* q) { return q->task && q->task->is_thread(); }

void task_cpu(uint32_t pid, uint64_t* u, uint64_t* s) {
    *u = 0; *s = 0;
    hal_pid_cpu_ms(pid, u, s, nullptr);
}

// the whole process: live threads plus the ones that exited
void group_cpu(int ls, uint64_t* u, uint64_t* s) {
    *u = 0; *s = 0;
    LinuxProcess* l = LinuxSyscall::GetProcess(ls);
    if (!l) return;
    if (l->task) {
        uint32_t pids[64];
        int n = Scheduler::CollectAddressSpacePids(l->task->pid, pids, 64);
        if (g_x[ls].vfork) n = 0;
        if (n <= 0) task_cpu(l->task->pid, u, s);
        for (int i = 0; i < n; i++) {
            uint64_t a, b; task_cpu(pids[i], &a, &b);
            *u += a; *s += b;
        }
    }
    *u += g_x[ls].dead_u; *s += g_x[ls].dead_s;
}

int put_rusage(uint64_t uptr, uint64_t ums, uint64_t sms) {
    if (!uptr) return 0;
    uint64_t ru[18];   // struct rusage: two timevals, then 14 longs
    memset(ru, 0, sizeof(ru));
    ru[0] = ums / 1000; ru[1] = (ums % 1000) * 1000;
    ru[2] = sms / 1000; ru[3] = (sms % 1000) * 1000;
    return UAccess::CopyToUser(uptr, ru, sizeof(ru)) == 0 ? 0 : -14;
}

LinuxProcess* target_for(LinuxProcess* p, int pid, int64_t* err) {
    *err = 0;
    LinuxProcess* t = (pid == 0) ? p : lp_find_pid(pid);
    if (!t || !t->active || t->exited) { *err = -3; return nullptr; }
    if (!same_group(t, p) && p->euid != 0 && (p->uid != t->uid || p->euid != t->euid)) { *err = -1; return nullptr; }
    return t;
}

int64_t rlimit_apply(LinuxProcess* p, LinuxProcess* t, uint32_t res, const uint64_t* nv, uint64_t* old) {
    int ts = leader_slot(t);
    if (!slot_ok(ts)) return -3;
    LinuxProcess* lead = LinuxSyscall::GetProcess(ts);
    uint64_t used_u = 0, used_s = 0;
    if (nv && res == R_CPU) group_cpu(ts, &used_u, &used_s);
    {
        SpinLockGuard g(g_plim_lock);
        ProcX& x = g_x[ts];
        if (old) { old[0] = x.rl[res].cur; old[1] = x.rl[res].max; }
        if (!nv) return 0;
        if (nv[0] > nv[1]) return -22;
        if (nv[1] > x.rl[res].max && p->euid != 0) return -1;
        // the fd table is a fixed size: more than it holds cannot be granted
        if (res == R_NOFILE && nv[1] > LINUX_MAX_FDS) return -1;
        x.rl[res].cur = nv[0]; x.rl[res].max = nv[1];
        if (res == R_AS && nv[0] != RINF) g_has_as = true;
        if (res == R_FSIZE && nv[0] != RINF) g_has_fsize = true;
        if (res == R_NPROC && nv[0] != RINF) g_has_nproc = true;
        if (res == R_CPU) {
            bool on = nv[0] != RINF || nv[1] != RINF;
            x.cpu_used = used_u + used_s;
            x.cpu_xcpu_at = nv[0] == RINF ? RINF : nv[0] * 1000;
            if (on && !x.cpu_armed) g_cpu_armed++;
            x.cpu_armed = on;
        }
    }
    if (res == R_NOFILE && lead) {
        apply_nofile(lead->fds, nv[0]);
        if (t->fds != lead->fds) apply_nofile(t->fds, nv[0]);
    }
    return 0;
}

uint64_t rlim_cur(LinuxProcess* p, int res) {
    int ls = leader_slot(p);
    return slot_ok(ls) ? g_x[ls].rl[res].cur : RINF;
}

}  // namespace

int leader_slot(LinuxProcess* p) {
    if (!p) return -1;
    int s = LinuxSyscall::SlotOf(p);
    Process* t = p->task;
    // a vfork child shares the parent's memory but is its own process
    if (!t || !t->is_thread() || (slot_ok(s) && g_x[s].vfork)) return s;
    Process* l = region_owner(t);
    int i = l && l != t ? find_process_index_by_task(l) : -1;
    return i >= 0 ? i : s;
}

void slot_init(int slot, int parent_slot, LinuxFd* fds) {
    if (!slot_ok(slot)) return;
    uint64_t nofile;
    {
        SpinLockGuard g(g_plim_lock);
        ProcX& x = g_x[slot];
        if (x.cpu_armed) g_cpu_armed--;
        memset(&x, 0, sizeof(x));
        set_defaults(x);
        if (slot_ok(parent_slot) && parent_slot != slot) {
            const ProcX& up = g_x[parent_slot];
            memcpy(x.rl, up.rl, sizeof(x.rl));
            x.dumpable = up.dumpable; x.keepcaps = up.keepcaps; x.nnp = up.nnp;
            x.persona = up.persona;
            if (x.rl[R_CPU].cur != RINF || x.rl[R_CPU].max != RINF) {
                x.cpu_xcpu_at = x.rl[R_CPU].cur == RINF ? RINF : x.rl[R_CPU].cur * 1000;
                x.cpu_armed = 1; g_cpu_armed++;
            }
        }
        nofile = x.rl[R_NOFILE].cur;
    }
    apply_nofile(fds, nofile);
    SigInfo dummy;
    for (int s = 1; s < 64; s++) siginfo_take(slot, s, &dummy);
}

// the value is kept and given back; the address layout does not follow it. it was a
// constant 0: user mode linux sets ADDR_NO_RANDOMIZE, sees it missing and starts
// itself again, for ever.
int64_t personality(LinuxProcess* p, uint32_t v) {
    int s = leader_slot(p);
    if (!slot_ok(s)) return -1;
    uint32_t old = g_x[s].persona;
    if (v != 0xFFFFFFFFu) g_x[s].persona = v;
    return old;
}

void exec_reset(Process* task) {
    int s = find_process_index_by_task(task);
    if (!slot_ok(s)) return;
    g_x[s].vfork = 0;
    g_x[s].robust_head = 0;
    g_x[s].dumpable = 1;
    g_x[s].keepcaps = 0;
}

void set_vfork(int slot) { if (slot_ok(slot)) g_x[slot].vfork = 1; }

int64_t getrlimit(LinuxProcess* p, uint32_t res, uint64_t uptr) {
    if (!p) return -1;
    if (res >= NRL) return -22;
    uint64_t old[2];
    int64_t r = rlimit_apply(p, p, res, nullptr, old);
    if (r) return r;
    return UAccess::CopyToUser(uptr, old, sizeof(old)) == 0 ? 0 : -14;
}

int64_t setrlimit(LinuxProcess* p, uint32_t res, uint64_t uptr) {
    if (!p) return -1;
    if (res >= NRL) return -22;
    uint64_t nv[2];
    if (UAccess::CopyFromUser(nv, uptr, sizeof(nv)) != 0) return -14;
    return rlimit_apply(p, p, res, nv, nullptr);
}

int64_t prlimit64(LinuxProcess* p, int pid, uint32_t res, uint64_t newp, uint64_t oldp) {
    if (!p) return -1;
    if (res >= NRL) return -22;
    uint64_t nv[2], old[2];
    if (newp && UAccess::CopyFromUser(nv, newp, sizeof(nv)) != 0) return -14;
    int64_t err;
    LinuxProcess* t = target_for(p, pid, &err);
    if (!t) return err;
    int64_t r = rlimit_apply(p, t, res, newp ? nv : nullptr, old);
    if (r) return r;
    if (oldp && UAccess::CopyToUser(oldp, old, sizeof(old)) != 0) return -14;
    return 0;
}

bool nproc_allows(LinuxProcess* p) {
    if (!g_has_nproc || !p || p->euid == 0 || p->uid == 0) return true;
    uint64_t lim = rlim_cur(p, R_NPROC);
    if (lim == RINF) return true;
    uint64_t n = 0;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (q && !q->exited && q->uid == p->uid && q->task && q->task->state != Process_Terminated) n++;
    }
    return n < lim;
}

bool fsize_limited() { return g_has_fsize; }

int64_t fsize_allow(LinuxProcess* p, uint64_t offset, uint64_t count) {
    if (!g_has_fsize || !p || !count) return (int64_t)count;
    uint64_t lim = rlim_cur(p, R_FSIZE);
    if (lim == RINF) return (int64_t)count;
    if (offset >= lim) {
        siginfo_set(p, 25, 0x80, 0, 0);
        sig_post(p, 25);   // SIGXFSZ
        return -27;
    }
    return (int64_t)(count < lim - offset ? count : lim - offset);
}

bool as_allows(LinuxProcess* p, uint64_t add_bytes) {
    if (!g_has_as || !p) return true;
    uint64_t lim = rlim_cur(p, R_AS);
    if (lim == RINF) return true;
    uint64_t have = linux_vm_size_kb(p, 0) * 1024;
    return add_bytes <= lim && have <= lim - add_bytes;
}

int64_t prctl(LinuxProcess* p, int op, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, bool* handled) {
    *handled = true;
    int s = p ? LinuxSyscall::SlotOf(p) : -1;
    int ls = leader_slot(p);
    if (!slot_ok(s) || !slot_ok(ls)) { *handled = false; return 0; }
    switch (op) {
        case 1:   // PR_SET_PDEATHSIG
            if (a2 >= 64) return -22;
            g_x[s].pdeathsig = (uint8_t)a2;
            return 0;
        case 2: { // PR_GET_PDEATHSIG
            int32_t v = g_x[s].pdeathsig;
            return UAccess::CopyToUser(a2, &v, sizeof(v)) == 0 ? 0 : -14;
        }
        case 3: return g_x[ls].dumpable;
        case 4:
            if (a2 > 1) return -22;
            g_x[ls].dumpable = (uint8_t)a2;
            return 0;
        case 7: return g_x[s].keepcaps;
        case 8:
            if (a2 > 1) return -22;
            g_x[s].keepcaps = (uint8_t)a2;
            return 0;
        case 36:  // PR_SET_CHILD_SUBREAPER
            g_x[ls].subreaper = a2 ? 1 : 0;
            return 0;
        case 37: {
            int32_t v = g_x[ls].subreaper;
            return UAccess::CopyToUser(a2, &v, sizeof(v)) == 0 ? 0 : -14;
        }
        case 38:  // PR_SET_NO_NEW_PRIVS: one way, per thread
            if (a2 != 1 || a3 || a4 || a5) return -22;
            g_x[s].nnp = 1;
            return 0;
        case 39:
            if (a2 || a3 || a4 || a5) return -22;
            return g_x[s].nnp;
        default:
            *handled = false;
            return 0;
    }
}

bool autoreaps(LinuxProcess* parent) {
    if (!parent || !parent->task) return false;
    Process* l = region_owner(parent->task);
    LinuxSigaction a;
    if (!l || !sig_action_get(l, 17, &a)) return false;
    return a.handler == 1 || (a.flags & 2 /* SA_NOCLDWAIT */);
}

void set_reparented(int slot) { if (slot_ok(slot)) g_x[slot].reparented = 1; }
bool reparented(int slot) { return slot_ok(slot) && g_x[slot].reparented; }

void set_wait_restart(int slot, bool on) { if (slot_ok(slot)) g_x[slot].wait_restart = on; }

// a wait4 that parked on its restart frame: let it re-scan now, not at its backstop
void wake_restart_waiters(LinuxProcess* parent) {
    int ps = leader_slot(parent);
    if (!slot_ok(ps)) return;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        if (!g_x[i].wait_restart) continue;
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (!q || q->exited || !q->task || leader_slot(q) != ps) continue;
        // no sleep_ticks store after the wake: the waiter may already have run and
        // parked again, and a zero then would leave it blocked for good
        wake_blocked_to_ready(q->task);
    }
}

void thread_exit_cpu(LinuxProcess* p) {
    if (!p || !p->task) return;
    int ls = leader_slot(p);
    if (!slot_ok(ls) || ls == LinuxSyscall::SlotOf(p)) return;
    uint64_t u, s; task_cpu(p->task->pid, &u, &s);
    SpinLockGuard g(g_plim_lock);
    g_x[ls].dead_u += u; g_x[ls].dead_s += s;
    hal_pid_cpu_forget(p->task->pid);   // counted once, here
}

void capture_death(int slot) {
    if (!slot_ok(slot)) return;
    uint64_t u, s;
    group_cpu(slot, &u, &s);
    SpinLockGuard g(g_plim_lock);
    ProcX& x = g_x[slot];
    u += x.kid_u; s += x.kid_s;
    if (!x.captured || u + s > x.exit_u + x.exit_s) { x.exit_u = u; x.exit_s = s; }
    x.captured = 1;
}

void charge_parent(int child_slot) {
    if (!slot_ok(child_slot)) return;
    LinuxProcess* c = LinuxSyscall::GetProcess(child_slot);
    if (!c || !g_x[child_slot].captured || g_x[child_slot].charged) return;
    LinuxProcess* par = lp_find_pid((int)c->ppid);
    int ps = par ? leader_slot(par) : -1;
    SpinLockGuard g(g_plim_lock);
    if (g_x[child_slot].charged) return;
    g_x[child_slot].charged = 1;
    if (slot_ok(ps) && ps != child_slot) {
        g_x[ps].kid_u += g_x[child_slot].exit_u;
        g_x[ps].kid_s += g_x[child_slot].exit_s;
    }
}

int copy_child_rusage(int child_slot, uint64_t uptr) {
    if (!slot_ok(child_slot)) return 0;
    return put_rusage(uptr, g_x[child_slot].exit_u, g_x[child_slot].exit_s);
}

void child_times(int child_slot, uint64_t* utime_100, uint64_t* stime_100) {
    *utime_100 = slot_ok(child_slot) ? g_x[child_slot].exit_u / 10 : 0;
    *stime_100 = slot_ok(child_slot) ? g_x[child_slot].exit_s / 10 : 0;
}

int64_t getrusage(LinuxProcess* p, int who, uint64_t uptr) {
    if (!p || !uptr) return -14;
    int ls = leader_slot(p);
    uint64_t u = 0, s = 0;
    if (who == 0) { if (slot_ok(ls)) group_cpu(ls, &u, &s); }
    else if (who == 1) { if (p->task) task_cpu(p->task->pid, &u, &s); }
    else if (who == -1) { if (slot_ok(ls)) { u = g_x[ls].kid_u; s = g_x[ls].kid_s; } }
    else return -22;
    return put_rusage(uptr, u, s);
}

void times(LinuxProcess* p, uint64_t out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0;
    int ls = leader_slot(p);
    if (!slot_ok(ls)) return;
    uint64_t u, s; group_cpu(ls, &u, &s);
    out[0] = u / 10; out[1] = s / 10;
    out[2] = g_x[ls].kid_u / 10; out[3] = g_x[ls].kid_s / 10;
}

// cpu itimers
namespace {
struct Itimerval { int64_t isec, iusec, vsec, vusec; };

bool tv_to_ms(int64_t sec, int64_t usec, uint64_t* ms) {
    if (sec < 0 || usec < 0 || usec >= 1000000) return false;
    if (sec > 0x7FFFFFFFFLL) sec = 0x7FFFFFFFFLL;
    *ms = (uint64_t)sec * 1000 + ((uint64_t)usec + 999) / 1000;
    return true;
}
void fill_itimer(Itimerval* v, uint64_t left, uint64_t interval) {
    v->isec = (int64_t)(interval / 1000); v->iusec = (int64_t)((interval % 1000) * 1000);
    v->vsec = (int64_t)(left / 1000);     v->vusec = (int64_t)((left % 1000) * 1000);
}
void rearm(ProcX& x) {
    bool on = x.virt_left || x.prof_left || x.rl[R_CPU].cur != RINF || x.rl[R_CPU].max != RINF;
    if (on && !x.cpu_armed) g_cpu_armed++;
    else if (!on && x.cpu_armed) g_cpu_armed--;
    x.cpu_armed = on;
}
}  // namespace

int64_t setitimer_cpu(LinuxProcess* p, int which, uint64_t newp, uint64_t oldp) {
    int ls = leader_slot(p);
    if (!slot_ok(ls)) return -1;
    Itimerval nv; memset(&nv, 0, sizeof(nv));
    if (newp && UAccess::CopyFromUser(&nv, newp, sizeof(nv)) != 0) return -14;
    uint64_t left = 0, interval = 0;
    if (!tv_to_ms(nv.vsec, nv.vusec, &left) || !tv_to_ms(nv.isec, nv.iusec, &interval)) return -22;
    Itimerval ov;
    {
        SpinLockGuard g(g_plim_lock);
        ProcX& x = g_x[ls];
        uint64_t& l = which == 1 ? x.virt_left : x.prof_left;
        uint64_t& i = which == 1 ? x.virt_int : x.prof_int;
        fill_itimer(&ov, l, i);
        l = left; i = left ? interval : 0;
        rearm(x);
    }
    if (oldp && UAccess::CopyToUser(oldp, &ov, sizeof(ov)) != 0) return -14;
    return 0;
}

int64_t getitimer_cpu(LinuxProcess* p, int which, uint64_t curp) {
    int ls = leader_slot(p);
    if (!slot_ok(ls)) return -1;
    Itimerval ov;
    {
        SpinLockGuard g(g_plim_lock);
        ProcX& x = g_x[ls];
        fill_itimer(&ov, which == 1 ? x.virt_left : x.prof_left, which == 1 ? x.virt_int : x.prof_int);
    }
    return UAccess::CopyToUser(curp, &ov, sizeof(ov)) == 0 ? 0 : -14;
}

// flock
namespace {
constexpr int FLOCK_SLOTS = 128;
struct FlockEnt { bool used, ex; uint64_t file, ofd; };
FlockEnt g_flocks[FLOCK_SLOTS];
Spinlock g_flk_lock;             // leaf
volatile uint32_t g_ofd_seq = 0;

uint64_t ofd_key(const LinuxFd* f) {
    return ((uint64_t)f->type << 56) | ((uint64_t)(uint32_t)(f->backend_fd + 1) << 32) | f->bgen;
}
// what the lock is on: the file by path, or the object itself when there is none
uint64_t file_key(const LinuxFd* f) {
    const char* fp = fd_path(f);
    return fp[0] ? flock_path_hash(fp) : ofd_key(f);
}
// a description is open while some live process has an fd that names it
bool ofd_open(uint64_t key) {
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (!q || q->exited || !q->fds) continue;
        Process* t = q->task;
        if (t && (t->state == Process_Terminated || t->reaped)) continue;
        for (int fd = 0; fd < LINUX_MAX_FDS; fd++)
            if (q->fds[fd].open && ofd_key(&q->fds[fd]) == key) return true;
    }
    return false;
}
}  // namespace

uint32_t ofd_new() {
    uint32_t v = __atomic_add_fetch(&g_ofd_seq, 1, __ATOMIC_RELAXED);
    return v | 0x80000000u;
}

int flock_try(LinuxFd* f, bool exclusive) {
    const uint64_t file = file_key(f), me = ofd_key(f);
    SpinLockGuard g(g_flk_lock);
    int mine = -1, spare = -1;
    for (int i = 0; i < FLOCK_SLOTS; i++) {
        FlockEnt& e = g_flocks[i];
        if (!e.used) { if (spare < 0) spare = i; continue; }
        if (e.file != file) continue;
        if (e.ofd == me) { mine = i; continue; }
        if (!exclusive && !e.ex) continue;
        if (ofd_open(e.ofd)) return -11;
        e.used = false;
        if (spare < 0) spare = i;
    }
    if (mine < 0 && spare < 0)
        for (int i = 0; i < FLOCK_SLOTS; i++)
            if (!ofd_open(g_flocks[i].ofd)) { g_flocks[i].used = false; spare = i; break; }
    int at = mine >= 0 ? mine : spare;
    if (at < 0) { Limits::Full(Limits::FLOCK); return -37; }   // ENOLCK
    g_flocks[at].used = true; g_flocks[at].ex = exclusive; g_flocks[at].file = file; g_flocks[at].ofd = me;
    return 0;
}

void flock_unlock(LinuxFd* f) {
    const uint64_t file = file_key(f), me = ofd_key(f);
    SpinLockGuard g(g_flk_lock);
    for (int i = 0; i < FLOCK_SLOTS; i++)
        if (g_flocks[i].used && g_flocks[i].file == file && g_flocks[i].ofd == me) g_flocks[i].used = false;
}

// the walk itself is in linux_syscall.cpp, next to the futex code.
int64_t set_robust_list(LinuxProcess* p, uint64_t head, uint64_t len) {
    int s = p ? LinuxSyscall::SlotOf(p) : -1;
    if (!slot_ok(s)) return -1;
    if (len != 24) return -22;
    g_x[s].robust_head = head;
    return 0;
}

int64_t get_robust_list(LinuxProcess* p, int pid, uint64_t headp, uint64_t lenp) {
    if (!p) return -1;
    int64_t err;
    LinuxProcess* t = target_for(p, pid, &err);
    if (!t) return err;
    int s = LinuxSyscall::SlotOf(t);
    uint64_t head = slot_ok(s) ? g_x[s].robust_head : 0, len = 24;
    if (UAccess::CopyToUser(lenp, &len, sizeof(len)) != 0) return -14;
    if (UAccess::CopyToUser(headp, &head, sizeof(head)) != 0) return -14;
    return 0;
}

uint64_t robust_take(int slot) {
    if (!slot_ok(slot)) return 0;
    return __atomic_exchange_n(&g_x[slot].robust_head, 0ull, __ATOMIC_ACQ_REL);
}

// every thread of a process that is about to be killed as a whole
void robust_group_exit(Process* any_task) {
    if (!any_task || !any_task->address_space || vfork_is_child(any_task)) return;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (!q || q->exited || !q->task || q->task->address_space != any_task->address_space) continue;
        if (g_x[i].vfork) continue;
        robust_task_exit(q);
    }
}

// queued siginfo
namespace {
struct SiSlot { SigInfo si; uint32_t valid; };
SiSlot g_si[LINUX_MAX_PROCS][64];
Spinlock g_si_lock;              // leaf
}  // namespace

void siginfo_set(LinuxProcess* target, int sig, int code, uint32_t pid, uint32_t uid,
                 int status, uint64_t utime, uint64_t stime) {
    int s = target ? LinuxSyscall::SlotOf(target) : -1;
    if (!slot_ok(s) || sig <= 0 || sig >= 64) return;
    // a standard signal already pending keeps the first sender's info
    bool pending = (__atomic_load_n(&target->sig_pending, __ATOMIC_ACQUIRE) >> sig) & 1;
    SpinLockGuard g(g_si_lock);
    if (pending && g_si[s][sig].valid) return;
    g_si[s][sig].si = { code, pid, uid, status, utime, stime };
    g_si[s][sig].valid = 1;
}

bool siginfo_take(int slot, int sig, SigInfo* out) {
    if (!slot_ok(slot) || sig <= 0 || sig >= 64) return false;
    SpinLockGuard g(g_si_lock);
    if (!g_si[slot][sig].valid) return false;
    *out = g_si[slot][sig].si;
    g_si[slot][sig].valid = 0;
    return true;
}

void siginfo_bytes(const SigInfo& si, int sig, uint8_t* info) {
    memset(info, 0, 32);
    *(int32_t*)&info[0] = sig;
    *(int32_t*)&info[8] = si.code;
    *(uint32_t*)&info[16] = si.pid;
    *(uint32_t*)&info[20] = si.uid;
    *(int32_t*)&info[24] = si.status;
}

// parent death
void proc_death(int slot) {
    if (!slot_ok(slot)) return;
    LinuxProcess* p = LinuxSyscall::GetProcess(slot);
    if (!p) return;
    {
        SpinLockGuard g(g_plim_lock);
        if (g_x[slot].death_noted) return;
        g_x[slot].death_noted = 1;
    }
    if (g_x[slot].cpu_armed) {
        SpinLockGuard g(g_plim_lock);
        g_x[slot].virt_left = g_x[slot].prof_left = 0;
        if (g_x[slot].cpu_armed) { g_x[slot].cpu_armed = 0; g_cpu_armed--; }
    }
    capture_death(slot);
    const uint64_t as = p->task ? p->task->address_space : 0ull;
    // the nearest living ancestor that asked for orphans, else init
    uint32_t heir = 1;
    LinuxProcess* reaper = nullptr;
    LinuxProcess* up = lp_find_pid((int)p->ppid);
    for (int hop = 0; up && hop < 64; hop++) {
        int us = leader_slot(up);
        if (slot_ok(us) && g_x[us].subreaper) {
            LinuxProcess* r = LinuxSyscall::GetProcess(us);
            if (r && !r->exited) { heir = r->pid; reaper = r; break; }
        }
        up = lp_find_pid((int)up->ppid);
    }
    bool zombie_moved = false;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (!q || q == p || q->ppid != p->pid) continue;
        if (is_thread_record(q) && as && q->task->address_space == as) continue;
        q->ppid = heir;
        g_x[i].reparented = 1;
        int ds = g_x[i].pdeathsig;
        if (ds && !q->exited) {
            siginfo_set(q, ds, 0, p->pid, p->uid);
            sig_post(q, ds);
        }
        if (q->exited && reaper) zombie_moved = true;
    }
    if (zombie_moved) {
        sig_post(reaper, 17);
        wake_restart_waiters(reaper);
    }
}

// pidfd_getfd(2)
int64_t pidfd_getfd(LinuxProcess* p, int pidfd, int targetfd, uint32_t flags) {
    if (!p) return -9;
    if (flags) return -22;
    if (pidfd < 0 || pidfd >= LINUX_MAX_FDS || !p->fds[pidfd].open || p->fds[pidfd].seals != 0x50494446u) return -9;
    int64_t err;
    LinuxProcess* t = target_for(p, (int)p->fds[pidfd].offset, &err);
    if (!t) return err;
    if (targetfd < 0 || targetfd >= LINUX_MAX_FDS || !t->fds) return -9;
    // a full table is refused before a reference is taken on anything
    {
        const uint16_t lim1 = fdt_hdr(p->fds)->nofile_plus1;
        const int lim = lim1 ? lim1 - 1 : LINUX_MAX_FDS;
        int i = 0;
        while (i < lim && p->fds[i].open) i++;
        if (i >= lim) return -24;
    }
    LinuxFd snap;
    FdPathRef snap_path;
    ofile_reserve(1);
    {
        SpinLockGuard g(fdt_hdr(t->fds)->lock);
        if (!t->fds[targetfd].open) return -9;
        ofile_share(&t->fds[targetfd]);
        snap = t->fds[targetfd];
        snap_path.retain_from(&snap);   // hold the path after the source lock drops
        if (snap.type == LFD_MEMFD) {
            LinuxShmObj* so = shm_slot(snap.backend_fd);
            if (so) __atomic_add_fetch(&so->refcount, 1, __ATOMIC_SEQ_CST);
        } else if (!retain_dup_backend(&snap)) {
            ofile_release(snap.ofile);
            return -24;
        }
    }
    snap.flags |= 0x80000u;   // always close-on-exec
    int n;
    {
        FdTabHdr* h = fdt_hdr(p->fds);
        SpinLockGuard g(h->lock);
        n = fd_alloc_locked(p->fds, h, 0);
    }
    if (n < 0) {   // full table: drop the reference again
        ofile_release(snap.ofile);
        if (snap.type == LFD_KVFS) kvfs_release(snap.backend_fd);
        else if (snap.type == LFD_SOCKET || snap.type == LFD_PIPE) UnixSocket::Close(snap.backend_fd);
        else if (snap.type == LFD_MEMFD) { LinuxShmObj* so = shm_slot(snap.backend_fd); if (so) __atomic_sub_fetch(&so->refcount, 1, __ATOMIC_SEQ_CST); }
        return -24;
    }
    p->fds[n] = snap;
    snap_path.release();   // the installed slot owns the reference
    return n;
}

}  // namespace plim

// called from the timer irq sampler for a busy user task
void linux_cpu_tick(Process* cur, uint64_t dt_ms, bool user) {
    using namespace plim;
    if (!__atomic_load_n(&g_cpu_armed, __ATOMIC_RELAXED)) return;
    if (!cur || !cur->is_user()) return;
    Process* l = region_owner(cur);
    int ls = find_process_index_by_task(l ? l : cur);
    int me = find_process_index_by_task(cur);
    if (!slot_ok(ls) || !slot_ok(me)) return;
    int fire[4]; int nf = 0;
    {
        SpinLockGuard g(g_plim_lock);
        ProcX& x = g_x[ls];
        if (!x.cpu_armed) return;
        if (user && x.virt_left) {
            if (dt_ms >= x.virt_left) { fire[nf++] = 26; x.virt_left = x.virt_int; }
            else x.virt_left -= dt_ms;
        }
        if (x.prof_left) {
            if (dt_ms >= x.prof_left) { fire[nf++] = 27; x.prof_left = x.prof_int; }
            else x.prof_left -= dt_ms;
        }
        if (x.rl[R_CPU].cur != RINF || x.rl[R_CPU].max != RINF) {
            x.cpu_used += dt_ms;
            if (x.rl[R_CPU].max != RINF && x.cpu_used >= x.rl[R_CPU].max * 1000) fire[nf++] = 9;
            else if (x.cpu_xcpu_at != RINF && x.cpu_used >= x.cpu_xcpu_at) { fire[nf++] = 24; x.cpu_xcpu_at += 1000; }
        }
    }
    // the thread burning the cpu takes it, so a spinner dies at its next interrupt
    LinuxProcess* t = LinuxSyscall::GetProcess(me);
    for (int i = 0; t && i < nf; i++) {
        siginfo_set(t, fire[i], 0x80, 0, 0);
        sig_post(t, fire[i]);
    }
}
// end of file.
