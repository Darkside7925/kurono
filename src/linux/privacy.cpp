// see privacy.h.
#include "privacy.h"
#include "linux_syscall.h"
#include "ls_internal.h"
#include "../security/admin.h"
#include "../drivers/graphics.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../fs/kvfs.h"
#include "../kernel/heap.h"
#include "../proc/scheduler.h"

namespace Privacy {

static const uint32_t AGAIN_MS = 3000;     // a program started anew right after a no is not asked about again
static const uint32_t CONF_MAX = 8192;     // more than a full table of the longest paths

static bool eq(const char* a, const char* b) { while (*a && *a == *b) a++, b++; return *a == *b; }
static bool starts(const char* s, const char* p) { while (*p) if (*s++ != *p++) return false; return true; }
static void copy(char* d, const char* s) { int i = 0; for (; i < PATH - 1 && s[i]; i++) d[i] = s[i]; d[i] = 0; }
static bool ctl(char c) { return (unsigned char)c < 0x20 || c == 0x7f; }
static const char* base_of(const char* s) { const char* b = s; for (; *s; s++) if (*s == '/') b = s + 1; return b; }


// anyone can point a link in their own folder somewhere else at any moment, so
// such a link never stands for the protected file behind it: the answer is then
// kept under the link's own path.
void RealFile(const char* spelled, char* out) {
    if (!AdminGate::CanonicalPath(spelled, out, PATH) ||
        (AdminGate::PathIsProtected(out) && !AdminGate::PathIsProtected(spelled)))
        copy(out, spelled);
    for (char* c = out; *c; c++) if (ctl(*c)) *c = '_';      // never a control byte in the conf or the question
}

static LinuxProcess* by_pid(uint32_t pid) {
    for (int i = 0; pid && i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (q && q->active && q->pid == pid) return q;
    }
    return nullptr;
}
static Id id_of(LinuxProcess* p) {
    int s = LinuxSyscall::SlotOf(p);
    return { p->pid, s >= 0 ? lsx::proc_gen_of(s) : 0, p->task ? p->task->pid : 0 };
}
static bool same(const Id& a, const Id& b) { return a.pid == b.pid && a.gen == b.gen; }
static LinuxProcess* parent_of(LinuxProcess* p) {
    LinuxProcess* par = p->ppid != p->pid ? by_pid(p->ppid) : nullptr;
    // the thread that made this one may have ended first (firefox 153's pulse thread).
    // go on with the leader of the same address space, never another program in the group.
    if (!par && p->task) {
        Process* ldr = region_owner(p->task);
        if (ldr && ldr != p->task) {
            for (int i = 0; i < LINUX_MAX_PROCS; i++) {
                LinuxProcess* q = LinuxSyscall::GetProcess(i);
                if (q && q->active && q->task == ldr) { par = q; break; }
            }
        }
    }
    return par != p ? par : nullptr;
}

// the file a process runs; a record without one takes its parent's
static const char* exe_of(LinuxProcess* p) {
    for (int d = 0; p && d < 8; d++, p = parent_of(p))
        if (p->task && p->task->exe_path[0]) return p->task->exe_path;
    return "unknown";
}

// shells and launchers: what they start is a program of its own
static bool is_shell(LinuxProcess* p) {
    static const char* names[] = {
        "bash", "sh", "dash", "ash", "zsh", "fish", "busybox", "terminal", "alpine_term", "kapp", "klauncher",
        "launcher", "init", "systemd", "desktop", "shell", "kshell", "login", "kgui", nullptr };
    const char* b = base_of(exe_of(p));
    for (int k = 0; names[k]; k++) if (eq(b, names[k])) return true;
    return false;
}

// these run whatever file they are given, so "always" for one of them would be
// "always" for everything
static bool runs_scripts(const char* exe) {
    static const char* names[] = { "python", "perl", "ruby", "node", "bun", "lua", "php", "ld-", nullptr };
    const char* b = base_of(exe);
    for (int k = 0; names[k]; k++) if (starts(b, names[k])) return true;
    return false;
}

bool Describe(LinuxProcess* p, Who* w) {
    memset(w, 0, sizeof(*w));
    if (!p || !p->active || p->exited) return false;
    LinuxProcess* root = p;
    for (int d = 0; d < 16; d++) {
        LinuxProcess* par = parent_of(root);
        if (!par || !p->pgid || par->pgid != p->pgid || is_shell(par)) break;
        root = par;
    }
    w->self = id_of(p);
    w->tree = id_of(root);
    const char* pe = exe_of(p); const char* re = exe_of(root);
    RealFile(pe, w->prog);
    RealFile(re, w->root);
    w->can_always = AdminGate::PathIsProtected(pe) && AdminGate::PathIsProtected(re) &&
                    !is_shell(p) && !is_shell(root) && !runs_scripts(w->prog) && !runs_scripts(w->root);
    return true;
}

bool DescribeCurrent(Who* w) { return Describe(LinuxSyscall::Current(), w); }

bool DescribeTask(uint32_t kernel_pid, Who* w) {
    Process* task = kernel_pid ? Scheduler::FindProcessByPid(kernel_pid) : nullptr;
    LinuxProcess* p = nullptr;
    for (int i = 0; task && !p && i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (q && q->task == task) p = q;
    }
    return Describe(p, w);
}

// a killed task leaves its linux record behind until the reaper comes, so the
// scheduler is asked too.
bool Alive(const Id& id) {
    LinuxProcess* p = by_pid(id.pid);
    int state = 0;
    return p && !p->exited && same(id_of(p), id) &&
           Scheduler::TaskStateByPid(id.task, nullptr, &state, nullptr) && state != (int)Process_Terminated;
}

bool SameProgram(const Who& a, const Who& b) { return same(a.tree, b.tree) && eq(a.prog, b.prog) && eq(a.root, b.root); }
bool SameCaller(const Who& a, const Who& b) {
    return a.self.pid && eq(a.prog, b.prog) && (same(a.tree, b.tree) || same(a.self, b.self));
}

// ---- answers ----

static uint32_t g_ids;      // questions of both devices, never used twice: an old answer hits nothing

static void screen_changed() { Graphics::MarkFullScreenDirty(); Graphics::MarkUIDirty(); }

void Store::add_app(const char* prog, const char* root, int verdict) {
    if (napp == APPS) {      // make room: the oldest yes first, only then the oldest no
        int k = 0;
        for (int i = 0; i < napp; i++) if (app[i].verdict > 0) { k = i; break; }
        for (; k + 1 < napp; k++) app[k] = app[k + 1];
        napp--;
    }
    copy(app[napp].prog, prog); copy(app[napp].root, root);
    app[napp++].verdict = (int8_t)verdict;
}

void Store::drop_app(const char* prog) {
    int n = 0;
    for (int i = 0; i < napp; i++) {
        if (eq(app[i].prog, prog)) continue;
        if (n != i) app[n] = app[i];
        n++;
    }
    napp = n;
}

void Store::add_mark(const Who& w, bool yes) {
    Mark* m = &mark[0];
    for (int i = 0; i < MARKS; i++) {
        if (!mark[i].used) { m = &mark[i]; break; }
        if ((int32_t)(mark[i].ms - m->ms) < 0) m = &mark[i];
    }
    m->used = true; m->yes = yes;
    m->tree = w.tree; m->ms = Timer::GetRealMs();
    copy(m->prog, w.prog); copy(m->root, w.root);
}

// a saved no and a no to this very run come before every yes. a no to another
// copy a moment ago only stops new questions, not a run that has its own yes.
Verdict Store::check(const Who& w) {
    if (off) return DENY;
    for (int i = 0; i < napp; i++)
        if (app[i].verdict < 0 && (eq(app[i].prog, w.prog) || eq(app[i].prog, w.root))) return DENY;
    const uint32_t now = Timer::GetRealMs();
    bool yes = false, just_no = false;
    for (int i = 0; i < MARKS; i++) {
        const Mark& m = mark[i];
        if (!m.used) continue;
        const bool tree = same(m.tree, w.tree);
        if (!m.yes && tree) return DENY;
        if (!m.yes && eq(m.prog, w.prog) && now - m.ms < AGAIN_MS) just_no = true;
        if (m.yes && tree && eq(m.prog, w.prog) && eq(m.root, w.root)) yes = true;
    }
    if (yes) return ALLOW;
    if (just_no) return DENY;
    for (int i = 0; i < napp && w.can_always; i++)
        if (app[i].verdict > 0 && eq(app[i].prog, w.prog) && eq(app[i].root, w.root)) return ALLOW;
    return ASK;
}

Verdict Store::Check(const Who& w) {
    if (!load()) return DENY;
    Verdict v;
    { SpinLockGuard g(lock); v = check(w); }
    // kurono.ken.enforce=0: no question; a saved no and the off switch stay
    if (v == ASK && AdminGate::NotAskingFlag(w.self.pid, name, w.prog)) return ALLOW;
    return v;
}

Verdict Store::Ask(const Who& w, uint32_t* id) {
    *id = 0;
    if (!load()) return DENY;
    {
        Verdict c = Check(w);
        if (c != ASK) return c;
    }
    {
        SpinLockGuard g(lock);
        Verdict v = check(w);
        if (v != ASK) return v;
        if (q.id) { if (SameProgram(q.who, w)) *id = q.id; return ASK; }
        while (!*id) *id = __atomic_add_fetch(&g_ids, 1u, __ATOMIC_SEQ_CST);
        q.who = w; q.since_ms = Timer::GetRealMs();
        __atomic_store_n(&q.id, *id, __ATOMIC_RELEASE);
    }
    SerialLogger::Log("["); SerialLogger::Log(name); SerialLogger::Log("] asking the user for ");
    SerialLogger::Log(w.prog); SerialLogger::Log("\r\n");
    screen_changed();
    return ASK;
}

bool Store::Asking() { return __atomic_load_n(&q.id, __ATOMIC_ACQUIRE) != 0; }
bool Store::Get(Question* out) { SpinLockGuard g(lock); *out = q; return q.id != 0; }

void Store::Cancel(uint32_t id) {
    {
        SpinLockGuard g(lock);
        if (!q.id || (id && q.id != id)) return;
        __atomic_store_n(&q.id, 0u, __ATOMIC_RELEASE);
    }
    screen_changed();
}

bool Store::Answer(uint32_t id, int choice) {
    bool keep = false;
    {
        SpinLockGuard g(lock);
        if (!id || q.id != id) return false;
        const Who& w = q.who;
        if (choice == ALWAYS && !w.can_always) choice = ONCE;
        if (choice == ALWAYS) { add_app(w.prog, w.root, 1); keep = true; }
        else if (choice == ONCE) add_mark(w, true);
        else {
            add_mark(w, false);
            if (choice == NEVER) { drop_app(w.prog); add_app(w.prog, "", -1); keep = true; }
        }
        __atomic_store_n(&q.id, 0u, __ATOMIC_RELEASE);
    }
    if (keep) save();
    screen_changed();
    return true;
}

void Store::Sweep(bool asker_waits) {
    if (!__atomic_load_n(&loaded, __ATOMIC_ACQUIRE)) return;
    for (int i = 0; i < MARKS; i++) {
        Id id;
        { SpinLockGuard g(lock); if (!mark[i].used) continue; id = mark[i].tree; }
        if (Alive(id)) continue;
        SpinLockGuard g(lock);
        Mark& m = mark[i];
        if (m.used && same(m.tree, id) && (m.yes || Timer::GetRealMs() - m.ms >= AGAIN_MS)) m.used = false;
    }
    Question now;
    if (Get(&now) && ((asker_waits && !Alive(now.who.self)) || !Alive(now.who.tree))) Cancel(now.id);
}

bool Store::Enabled() { return load() && !__atomic_load_n(&off, __ATOMIC_ACQUIRE); }
uint32_t Store::OffCount() { return __atomic_load_n(&offs, __ATOMIC_ACQUIRE); }

bool Store::SetEnabled(bool on) {
    load();
    bool was;
    {
        SpinLockGuard g(lock);
        was = !off;
        __atomic_store_n(&off, !on, __ATOMIC_RELEASE);
        if (!on) __atomic_add_fetch(&offs, 1u, __ATOMIC_SEQ_CST);
    }
    if (!on) Cancel(0);
    if (was != on) save();
    SerialLogger::Log("["); SerialLogger::Log(name);
    SerialLogger::Log(on ? "] privacy switch on\r\n" : "] privacy switch off\r\n");
    return was;
}

int Store::Count() { load(); SpinLockGuard g(lock); return napp; }
bool Store::At(int i, char* path, int cap, int* verdict) {
    SpinLockGuard g(lock);
    if (i < 0 || i >= napp || cap <= 0) return false;
    int n = 0;
    for (; n < cap - 1 && app[i].prog[n]; n++) path[n] = app[i].prog[n];
    path[n] = 0;
    if (verdict) *verdict = app[i].verdict;
    return true;
}

int Store::SetApp(const char* spelled, int verdict, bool authorized) {
    if (!load() || !spelled || !spelled[0]) return -22;
    char path[PATH];
    RealFile(spelled, path);
    if (verdict > 0 && (!AdminGate::PathIsProtected(spelled) || runs_scripts(path))) return -22;
    {
        SpinLockGuard g(lock);
        bool denied = false;
        for (int i = 0; i < napp; i++) denied |= app[i].verdict < 0 && eq(app[i].prog, path);
        for (int i = 0; i < MARKS; i++) denied |= mark[i].used && !mark[i].yes && eq(mark[i].prog, path);
        // giving, and forgetting a no, are for the person or an administrator only
        if (!authorized && (verdict > 0 || (verdict == 0 && denied))) return -1;
        drop_app(path);
        for (int i = 0; i < MARKS; i++)
            if (mark[i].used && eq(mark[i].prog, path) && (verdict >= 0 || mark[i].yes)) mark[i].used = false;
        if (verdict) add_app(path, verdict > 0 ? path : "", verdict > 0 ? 1 : -1);
        if (verdict < 0 && q.id && eq(q.who.prog, path)) __atomic_store_n(&q.id, 0u, __ATOMIC_RELEASE);
    }
    save();
    screen_changed();
    return 0;
}

// ---- the file ----

// one writer at a time. a change made while it writes is picked up by its next
// round, so the last state always lands and nobody waits.
void Store::save() {
    __atomic_add_fetch(&dirty, 1u, __ATOMIC_SEQ_CST);
    while (!__atomic_exchange_n(&saving, 1u, __ATOMIC_SEQ_CST)) {
        uint32_t seen = __atomic_load_n(&dirty, __ATOMIC_SEQ_CST);
        char* b = (char*)KernelHeap::Alloc(CONF_MAX);
        if (b) {
            uint32_t n = 0;
            auto put = [&](const char* s) { while (*s && n < CONF_MAX) b[n++] = *s++; };
            {
                SpinLockGuard g(lock);
                put(off ? "enabled=0\n" : "enabled=1\n");
                for (int i = 0; i < napp; i++) {
                    put(app[i].verdict > 0 ? "allow " : "deny "); put(app[i].prog);
                    if (app[i].verdict > 0) { put("\t"); put(app[i].root); }
                    put("\n");
                }
            }
            KVFS::Mkdirs("/system/etc/kurono", 0755);
            if (KVFS::WriteFile(conf, b, n) < 0) SerialLogger::Log("[privacy] conf not written\r\n");
            KVFS::Chmod(conf, 0600);
            KVFS::Chown(conf, 0, 0);
            KernelHeap::Free(b);
        } else SerialLogger::Log("[privacy] no memory, conf not written\r\n");
        __atomic_store_n(&saving, 0u, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&dirty, __ATOMIC_SEQ_CST) == seen) return;
    }
}

// bad lines are skipped, a no wins over a yes wherever it stands, and a last
// line cut off before its newline is believed only when it says no. until the
// file could be read everything is refused.
bool Store::load() {
    if (__atomic_load_n(&loaded, __ATOMIC_ACQUIRE)) return true;
    Store* t = (Store*)KernelHeap::Alloc(sizeof(Store));
    char* b = (char*)KernelHeap::Alloc(CONF_MAX + 1);
    if (!t || !b) { if (t) KernelHeap::Free(t); if (b) KernelHeap::Free(b); return false; }
    memset((void*)t, 0, sizeof(*t));
    int n = 0;
    if (KVFS::Exists(conf)) {
        KVFS::Chmod(conf, 0600); KVFS::Chown(conf, 0, 0);
        n = KVFS::ReadFile(conf, b, CONF_MAX);
    }
    for (int pass = 0; pass < 2; pass++)          // the denials first
        for (int i = 0; i < n;) {
            int e = i;
            bool bad = false;
            while (e < n && b[e] != '\n') { if (ctl(b[e]) && b[e] != '\t') bad = true; e++; }
            const bool whole = e < n;
            char line[2 * PATH + 16];
            int len = e - i;
            if (len >= (int)sizeof(line)) bad = true;
            else { memcpy(line, b + i, (size_t)len); line[len] = 0; }
            i = e + 1;
            if (bad) continue;
            char* tab = line; while (*tab && *tab != '\t') tab++;
            char prog[PATH], root[PATH];
            if (pass == 0 && starts(line, "enabled=0")) t->off = true;
            else if (pass == 0 && starts(line, "deny /")) {
                *tab = 0;
                RealFile(line + 5, prog);
                t->drop_app(prog);
                t->add_app(prog, "", -1);
            } else if (pass == 1 && whole && starts(line, "allow /") && t->napp < APPS) {
                const char* r = *tab ? tab + 1 : line + 6;
                *tab = 0;
                RealFile(line + 6, prog); RealFile(r, root);
                bool ok = AdminGate::PathIsProtected(line + 6) && AdminGate::PathIsProtected(r) &&
                          !runs_scripts(prog) && !runs_scripts(root);
                for (int k = 0; k < t->napp; k++)      // denied, or here already
                    if (eq(t->app[k].prog, prog) && (t->app[k].verdict < 0 || eq(t->app[k].root, root))) ok = false;
                if (ok) t->add_app(prog, root, 1);
            }
        }
    {
        SpinLockGuard g(lock);
        if (!loaded) {
            off = t->off; napp = t->napp;
            for (int i = 0; i < napp; i++) app[i] = t->app[i];
            __atomic_store_n(&loaded, true, __ATOMIC_RELEASE);
        }
    }
    KernelHeap::Free(b); KernelHeap::Free(t);
    return true;
}

}  // namespace Privacy

// ---- the microphone's side; the pulse server does the rest ----

#include "mic_privacy.h"
#include "../drivers/audio_server.h"

namespace MicPrivacy {
static Privacy::Store g_answers("/etc/kurono/microphone.conf", "microphone");
Privacy::Store& Answers() { return g_answers; }
bool Enabled() { return g_answers.Enabled(); }
void SetEnabled(bool on) { g_answers.SetEnabled(on); }
bool InUse() { return AudioServer::CaptureActive(); }
int  AppCount() { return g_answers.Count(); }
bool AppAt(int i, char* path, int cap, int* verdict) { return g_answers.At(i, path, cap, verdict); }
bool SetAppVerdict(const char* path, int verdict) { return g_answers.SetApp(path, verdict, true) == 0; }
}  // namespace MicPrivacy
