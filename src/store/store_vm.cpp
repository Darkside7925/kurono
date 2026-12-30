// kurono os - the Store: install, remove and update apps inside the Linux guest (see store_vm.h)
#include "store_vm.h"
#include "store_installed.h"
#include "../virt/vm_host.h"
#include "../apps/settings_linux.h"
#include "../kernel/heap.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../proc/spinlock.h"
#include "../proc/scheduler.h"

namespace StoreVm {

namespace {

int  s_len(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
bool s_eq(const char* a, const char* b) { if (!a || !b) return false; while (*a && *a == *b) { a++; b++; } return *a == *b; }
bool s_pre(const char* s, const char* p) { while (*p) if (*s++ != *p++) return false; return true; }
void cp(char* d, const char* s, int cap) { int i = 0; while (s && s[i] && i < cap - 1) { d[i] = s[i]; i++; } if (cap > 0) d[i] = 0; }
void cpn(char* d, const char* s, int n, int cap) { int i = 0; while (s && i < n && s[i] && i < cap - 1) { d[i] = s[i]; i++; } if (cap > 0) d[i] = 0; }
void ct(char* d, const char* s, int cap) { int n = s_len(d); while (s && *s && n < cap - 1) d[n++] = *s++; if (cap > 0) d[n] = 0; }
const char* has(const char* h, const char* n) { for (; *h; h++) if (*h == n[0] && s_pre(h, n)) return h; return nullptr; }
void log(const char* a, const char* b = nullptr, int n = -1) {
    SerialLogger::Log("[storevm] "); SerialLogger::Log(a);
    if (b) SerialLogger::Log(b);
    if (n >= 0) SerialLogger::LogDec(n);
    SerialLogger::Log("\r\n");
}

Spinlock g_plock;
Progress g_prog;
volatile int g_busy = 0;

void pset(const Progress& p) { SpinLockGuard g(g_plock); g_prog = p; g_prog.seq++; }
Progress pget() { SpinLockGuard g(g_plock); return g_prog; }

// the guest we install into: 1 alpine, 2 debian, 0 none usable
int running_distro() {
    if (VMHost::GetState() != VMHost::VMH_RUNNING) return 0;
    VMHost::Info inf; VMHost::GetInfo(&inf);
    if (inf.distro == VMHost::DISTRO_ALPINE) return StoreInstalled::D_ALPINE;
    if (inf.distro == VMHost::DISTRO_DEBIAN) return StoreInstalled::D_DEBIAN;
    return 0;
}

const char* fail_sentence(int f) {
    switch (f) {
        case E_NO_LINUX:  return "Linux is not available";
        case E_VM_START:  return "The Linux guest did not start";
        case E_NETWORK:   return "Could not reach the package mirror. Check the network connection";
        case E_NOT_FOUND: return "The package was not found in the repositories";
        case E_DISK_FULL: return "Not enough free space in the Linux disk";
        case E_CONFLICT:  return "The package conflicts with what is installed or needs something that is missing";
        case E_TIMEOUT:   return "It took too long and was stopped";
        case E_BAD_NAME:  return "That is not a valid package name";
        case E_BUSY:      return "Another install is running";
        default:          return "The install failed";
    }
}

// a failed state with a one sentence reason (+ the guest's own error line when there is one)
void set_failed(Progress* p, int fail, const char* detail) {
    p->state = S_FAILED; p->fail = fail;
    cp(p->reason, fail_sentence(fail), (int)sizeof(p->reason));
    if (detail && detail[0]) { ct(p->reason, ": ", (int)sizeof(p->reason)); ct(p->reason, detail, (int)sizeof(p->reason)); }
}

// last non-empty line of a text
void last_line(const char* t, char* out, int cap) {
    out[0] = 0;
    int n = s_len(t);
    while (n > 0 && (t[n - 1] == '\n' || t[n - 1] == '\r' || t[n - 1] == ' ')) n--;
    int s = n; while (s > 0 && t[s - 1] != '\n') s--;
    // carriage returns inside a line (apk redraws): keep the last segment
    for (int i = s; i < n; i++) if (t[i] == '\r') s = i + 1;
    cpn(out, t + s, n - s, cap);
}
// the first error line ("ERROR: ..." / "E: ...")
void error_line(const char* t, char* out, int cap) {
    out[0] = 0;
    for (const char* p = t; *p; ) {
        const char* e = p; while (*e && *e != '\n') e++;
        if (s_pre(p, "ERROR:") || s_pre(p, "E: ") || s_pre(p, "error:")) {
            const char* q = p; while (*q != ':') q++; q++; while (*q == ' ') q++;
            cpn(out, q, (int)(e - q), cap);
            return;
        }
        p = *e ? e + 1 : e;
    }
}

bool run(const char* cmd, char* out, int max, uint32_t ms, int* rc) { return VMHost::Exec(cmd, out, max, ms, rc) >= 0; }

}  // namespace

bool NameOk(const char* p) {
    if (!p || !p[0]) return false;
    int n = s_len(p);
    if (n > 63) return false;
    for (int i = 0; i < n; i++) {
        char c = p[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (i > 0 && (c == '.' || c == '_' || c == '+' || c == '-'));
        if (!ok) return false;
    }
    return true;
}

int ClassifyFailure(const char* log_text) {
    if (!log_text) return E_OTHER;
    if (has(log_text, "temporary error") || has(log_text, "Could not resolve") || has(log_text, "Temporary failure resolving") ||
        has(log_text, "Failed to fetch") || has(log_text, "Connection timed out") || has(log_text, "unable to connect") ||
        has(log_text, "Could not connect") || has(log_text, "Network is unreachable") || has(log_text, "Unable to fetch") ||
        has(log_text, "Connection refused") || has(log_text, "bad address") || has(log_text, "Name or service not known"))
        return E_NETWORK;
    if (has(log_text, "No space left") || has(log_text, "not enough space") || has(log_text, "Disk full") || has(log_text, "out of disk"))
        return E_DISK_FULL;
    if (has(log_text, "unmet dependencies") || has(log_text, "held broken packages") || has(log_text, "conflicts with") ||
        has(log_text, "satisfiable") || has(log_text, "breaks:") || has(log_text, "unsatisfiable"))
        return E_CONFLICT;
    if (has(log_text, "no such package") || has(log_text, "Unable to locate package") || has(log_text, "has no installation candidate") ||
        has(log_text, "unable to select packages") || has(log_text, "is not installed"))
        return E_NOT_FOUND;
    return E_OTHER;
}

// one output line of apk / apt-get -> state + percent (-1 pct: unchanged)
void ParseProgressLine(const char* line, int* state, int* pct) {
    *pct = -1;
    if (!line || !line[0]) return;
    if (line[0] == '(') {            // apk: "(3/9) Installing foo (1.0)"
        int a = 0, b = 0; const char* p = line + 1;
        while (*p >= '0' && *p <= '9') a = a * 10 + (*p++ - '0');
        if (*p == '/') { p++; while (*p >= '0' && *p <= '9') b = b * 10 + (*p++ - '0'); }
        if (b > 0) *pct = 20 + (a * 80) / b;
        *state = S_INSTALLING;
        return;
    }
    if (s_pre(line, "fetch ")) {
        if (has(line, "APKINDEX")) { *state = S_PREPARING; *pct = 5; }
        else { *state = S_DOWNLOADING; *pct = 12; }
        return;
    }
    if (s_pre(line, "OK:")) { *pct = 100; return; }
    if (s_pre(line, "Reading package lists") || s_pre(line, "Building dependency") || s_pre(line, "Hit:") || s_pre(line, "Ign:")) { *state = S_PREPARING; *pct = 5; return; }
    if (s_pre(line, "Get:")) { *state = S_DOWNLOADING; *pct = 15; return; }
    if (s_pre(line, "Fetched")) { *state = S_DOWNLOADING; *pct = 40; return; }
    if (s_pre(line, "Selecting") || s_pre(line, "Preparing to unpack") || s_pre(line, "Unpacking") || s_pre(line, "Removing")) { *state = S_INSTALLING; *pct = 60; return; }
    if (s_pre(line, "Setting up") || s_pre(line, "Processing triggers")) { *state = S_INSTALLING; *pct = 85; return; }
}

void GetProgress(Progress* out) { if (out) *out = pget(); }
bool Busy() { return g_busy != 0; }

void GetStatus(Status* s) {
    s->distro = 0; s->enabled = VMHost::Enabled(); s->installed = false; s->running = false; s->agent = false;
    s->disk_free_bytes = 0; s->why[0] = 0;
    if (!s->enabled) { cp(s->why, "Linux is off in Settings", sizeof(s->why)); return; }
    int sel = VMHost::SelectedDistro();
    if (sel == VMHost::DISTRO_OWN) { cp(s->why, "My Linux is selected: the Store installs into the Alpine or Debian guest only", sizeof(s->why)); }
    int d = running_distro();
    if (d) { s->distro = d; s->running = true; s->agent = VMHost::AgentReady(); s->installed = true; }
    else if (sel == VMHost::DISTRO_ALPINE || sel == VMHost::DISTRO_DEBIAN) {
        s->distro = sel == VMHost::DISTRO_DEBIAN ? StoreInstalled::D_DEBIAN : StoreInstalled::D_ALPINE;
        int r = VMHost::DistroInstalled(sel);
        s->installed = (r == 0);
        if (r != 0) { cp(s->why, "The Linux image is not installed or not complete (Settings > Linux)", sizeof(s->why)); s->distro = 0; }
    }
    s->running = VMHost::GetState() == VMHost::VMH_RUNNING;
    s->agent = VMHost::AgentReady();
    if (s->running && s->agent && s->distro) {
        char out[200]; int rc = -1;
        if (run("df -kP / | tail -n 1", out, sizeof(out), 30000, &rc) && rc == 0) {
            // "overlay 3000000 1200000 1700000 42% /": the 4th field is free kb
            const char* p = out; int f = 0;
            while (*p && f < 3) { while (*p == ' ') p++; while (*p && *p != ' ') p++; f++; }
            while (*p == ' ') p++;
            uint64_t v = 0; while (*p >= '0' && *p <= '9') v = v * 10 + (uint64_t)(*p++ - '0');
            s->disk_free_bytes = v * 1024;
        }
    }
}

bool EnsureRunning(uint32_t timeout_s, char* why, int cap) {
    if (why && cap > 0) why[0] = 0;
    auto fail = [&](const char* m) { if (why) cp(why, m, cap); return false; };
    if (!VMHost::Enabled()) return fail("Linux is off in Settings");
    VMHost::State st = VMHost::GetState();
    bool started_here = false;
    if (st == VMHost::VMH_RUNNING || st == VMHost::VMH_STARTING) {
        VMHost::Info inf; VMHost::GetInfo(&inf);
        if (inf.distro != VMHost::DISTRO_ALPINE && inf.distro != VMHost::DISTRO_DEBIAN) return fail("The running guest is not the Alpine or Debian guest");
    } else {
        started_here = true;
        int sel = VMHost::SelectedDistro();
        if (sel != VMHost::DISTRO_ALPINE && sel != VMHost::DISTRO_DEBIAN) return fail("My Linux is the selected Linux: the Store never installs into it. Pick Alpine or Debian in Settings > Linux");
        if (VMHost::DistroInstalled(sel) != 0) return fail("The Linux image is not installed or not complete (Settings > Linux)");
        if (!VMHost::Start(sel, 0)) { const char* e = VMHost::LastError(); return fail(e && e[0] ? e : "The Linux guest could not be started"); }
    }
    uint32_t t0 = Timer::GetRealMs();      // for the whole wait
    uint32_t ts = t0;                      // for this start attempt
    int tries = 1;
    for (;;) {
        if (VMHost::AgentReady()) return true;
        VMHost::State s2 = VMHost::GetState();
        uint32_t el = Timer::GetRealMs() - t0;
        if (s2 == VMHost::VMH_FAILED && el > 3000) return fail("The Linux guest failed to start");
        if (s2 == VMHost::VMH_OFF && el > 8000) return fail("The Linux guest did not start");
        if (el > timeout_s * 1000u) return fail("The Linux guest took too long to start");
        // a guest that boots normally has its agent up in well under a minute; one that is still silent after
        // 100 s is stuck early in its boot (seen on a loaded nested host): start it again, twice at most
        if (started_here && tries < 3 && Timer::GetRealMs() - ts > 100000u) {
            log("guest silent for 100 s, starting it again");
            VMHost::Kill();
            uint32_t k0 = Timer::GetRealMs();
            while (VMHost::GetState() != VMHost::VMH_OFF && Timer::GetRealMs() - k0 < 20000u) Scheduler::SleepMs(100);
            int sel2 = VMHost::SelectedDistro();
            if (!VMHost::Start(sel2, 0)) return fail("The Linux guest could not be started again");
            tries++; ts = Timer::GetRealMs();
        }
        Scheduler::SleepMs(100);
    }
}

namespace {

// build the guest command for op/pkg ("" pkg = every package)
void job_cmd(int op, bool deb, const char* pkg, char* out, int cap) {
    out[0] = 0;
    if (deb) {
        ct(out, "export DEBIAN_FRONTEND=noninteractive; ", cap);
        if (op == OP_REMOVE) { ct(out, "apt-get remove -y -q --autoremove ", cap); ct(out, pkg, cap); return; }
        ct(out, "apt-get update -q; ", cap);
        if (op == OP_INSTALL) { ct(out, "apt-get install -y -q --no-install-recommends ", cap); ct(out, pkg, cap); }
        else if (pkg[0]) { ct(out, "apt-get install -y -q --only-upgrade ", cap); ct(out, pkg, cap); }
        else ct(out, "apt-get upgrade -y -q", cap);
    } else {
        if (op == OP_REMOVE) { ct(out, "apk del ", cap); ct(out, pkg, cap); }
        else if (op == OP_INSTALL) { ct(out, "apk add --no-cache ", cap); ct(out, pkg, cap); }
        else if (pkg[0]) { ct(out, "apk add --no-cache -u ", cap); ct(out, pkg, cap); }
        else ct(out, "apk upgrade --no-cache", cap);
    }
}

// the whole job: start the guest, run detached, poll, classify. true on success
bool run_job(int op, const char* pkg, Progress* live, bool dock) {
    if (__atomic_exchange_n(&g_busy, 1, __ATOMIC_ACQUIRE)) {
        Progress p = pget();
        if (live) { *live = p; set_failed(live, E_BUSY, nullptr); }
        return false;                    // the running job's progress stays as it is
    }
    Progress p;
    { char* c = (char*)&p; for (uint32_t i = 0; i < sizeof(p); i++) c[i] = 0; }
    p.op = op; p.rc = -1; cp(p.pkg, pkg, sizeof(p.pkg));
    uint32_t t0 = Timer::GetRealMs();
    auto publish = [&]() { p.elapsed_ms = Timer::GetRealMs() - t0; pset(p); if (live) { *live = pget(); } };
    auto finish = [&](bool ok) { publish(); __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE); return ok; };

    if (pkg[0] && !NameOk(pkg)) { set_failed(&p, E_BAD_NAME, nullptr); return finish(false); }
    p.state = S_STARTING_VM; cp(p.line, "Starting Linux", sizeof(p.line)); publish();
    char why[160];
    if (!EnsureRunning(240, why, sizeof(why))) {
        bool noimg = s_pre(why, "Linux is off") || s_pre(why, "My Linux") || s_pre(why, "The Linux image") || s_pre(why, "The running guest");
        set_failed(&p, noimg ? E_NO_LINUX : E_VM_START, why);
        return finish(false);
    }
    int distro = running_distro();
    bool deb = distro == StoreInstalled::D_DEBIAN;
    if (!distro) { set_failed(&p, E_NO_LINUX, "no usable guest"); return finish(false); }

    char core[300]; job_cmd(op, deb, pkg, core, sizeof(core));
    char* cmd = (char*)KernelHeap::Alloc(1000);
    char* out = (char*)KernelHeap::Alloc(4096);
    if (!cmd || !out) { if (cmd) KernelHeap::Free(cmd); if (out) KernelHeap::Free(out); set_failed(&p, E_OTHER, "out of memory"); return finish(false); }
    // the guest's package database may be locked for a while after boot (its own first-boot work): retry on a
    // lock error, emptying the log each time so the poll only sees the current attempt (append mode keeps it clean)
    cp(cmd, "rm -f /tmp/ks-job.rc /tmp/ks-job.log; ( { n=0; while :; do ", 1000);
    ct(cmd, core, 1000);
    ct(cmd, "; rc=$?; if [ $rc -ne 0 ] && [ $n -lt 40 ] && grep -qiE 'unable to lock|could not get lock|temporarily unavailable|is held by process' /tmp/ks-job.log; then n=$((n+1)); sleep 3; : > /tmp/ks-job.log; continue; fi; break; done; echo $rc > /tmp/ks-job.rc; } >> /tmp/ks-job.log 2>&1 < /dev/null & ); echo started", 1000);
    p.state = S_PREPARING; p.pct = 2; cp(p.line, op == OP_REMOVE ? "Removing" : "Starting", sizeof(p.line)); publish();
    log("job: ", core);
    int rc = -1;
    bool started = run(cmd, out, 4096, 30000, &rc) && has(out, "started");
    bool done = false, timeout = false;
    int bad_polls = 0;
    int guest_rc = -1;
    if (started) {
        uint32_t limit_ms = 40u * 60u * 1000u;
        while (!done) {
            Scheduler::SleepMs(3000);
            if (Timer::GetRealMs() - t0 > limit_ms) { timeout = true; break; }
            if (VMHost::GetState() != VMHost::VMH_RUNNING) { bad_polls = 99; break; }
            bool ok = run("if [ -f /tmp/ks-job.rc ]; then echo \"RC $(cat /tmp/ks-job.rc)\"; fi; tail -c 900 /tmp/ks-job.log", out, 4096, 30000, &rc);
            if (!ok) { if (++bad_polls >= 6) break; continue; }
            bad_polls = 0;
            const char* body = out;
            if (s_pre(out, "RC ")) {
                guest_rc = 0; const char* q = out + 3; bool neg = false;
                if (*q == '-') { neg = true; q++; }
                while (*q >= '0' && *q <= '9') guest_rc = guest_rc * 10 + (*q++ - '0');
                if (neg) guest_rc = -guest_rc;
                done = true;
                while (*body && *body != '\n') body++;
                if (*body) body++;
            }
            char ll[120]; last_line(body, ll, sizeof(ll));
            if (ll[0]) {
                cp(p.line, ll, sizeof(p.line));
                int st = p.state, pc = -1;
                ParseProgressLine(ll, &st, &pc);
                if (!done) { if (st == S_PREPARING || st == S_DOWNLOADING || st == S_INSTALLING) p.state = st; if (pc > p.pct) p.pct = pc; }
            }
            publish();
        }
    }
    p.rc = guest_rc;
    bool ok = false;
    if (!started) set_failed(&p, E_VM_START, "the guest did not accept the command");
    else if (timeout) set_failed(&p, E_TIMEOUT, nullptr);
    else if (!done) set_failed(&p, E_VM_START, "lost contact with the guest");
    else if (guest_rc != 0) {
        char err[160]; err[0] = 0;
        // the whole tail of the log for the reason
        if (run("tail -c 1800 /tmp/ks-job.log", out, 4096, 15000, &rc)) {
            int f = ClassifyFailure(out);
            error_line(out, err, sizeof(err));
            if (!err[0]) last_line(out, err, sizeof(err));
            set_failed(&p, f, err);
        } else set_failed(&p, E_OTHER, nullptr);
    } else {
        p.state = S_DONE; p.pct = 100; p.fail = E_NONE; cp(p.line, "Done", sizeof(p.line)); ok = true;
    }
    KernelHeap::Free(cmd); KernelHeap::Free(out);
    log(ok ? "job ok: " : "job FAILED: ", pkg);
    if (!ok) return finish(false);
    // refresh the installed list, and the dock
    if (op == OP_INSTALL || op == OP_REMOVE) {
        if (op == OP_REMOVE) {   // off the dock first: their entries are still in the list
            for (int i = 0; i < StoreInstalled::Count(); i++) {
                StoreInstalled::Entry e; StoreInstalled::Get(i, &e);
                if (e.where == StoreInstalled::W_LINUX && e.distro == distro && s_eq(e.pkg, pkg) && e.exec[0]) ShowInDock(e.name, e.exec + 3, false);
            }
        }
        StoreInstalled::Rescan(StoreInstalled::R_VM);
        if (op == OP_INSTALL && dock) {
            // pin the package's main app: the one called like the package, else the first with a launcher
            int pick = -1, first = -1;
            for (int i = 0; i < StoreInstalled::Count(); i++) {
                StoreInstalled::Entry e; StoreInstalled::Get(i, &e);
                if (!(e.where == StoreInstalled::W_LINUX && e.distro == distro && s_eq(e.pkg, pkg) && e.exec[0] && (e.flags & StoreInstalled::F_HAS_DESKTOP))) continue;
                if (first < 0) first = i;
                if (s_eq(e.desktop_id, pkg)) { pick = i; break; }
            }
            if (pick < 0) pick = first;
            if (pick >= 0) { StoreInstalled::Entry e; StoreInstalled::Get(pick, &e); ShowInDock(e.name, e.exec + 3, true); }
        }
        StoreInstalled::RefreshPinned();
    } else {
        StoreInstalled::Rescan(StoreInstalled::R_VM);
    }
    return finish(true);
}

}  // namespace

bool Install(const char* pkg, Progress* live, bool add_to_dock) { return run_job(OP_INSTALL, pkg ? pkg : "", live, add_to_dock); }
bool Remove(const char* pkg, Progress* live) { return run_job(OP_REMOVE, pkg ? pkg : "", live, false); }
bool Update(const char* pkg, Progress* live) { return run_job(OP_UPDATE, pkg ? pkg : "", live, false); }
bool UpdateAll(Progress* live) { return run_job(OP_UPDATE, "", live, false); }

int CheckUpdates(Upgradable* out, int max) {
    if (VMHost::GetState() != VMHost::VMH_RUNNING || !VMHost::AgentReady()) return -1;
    int distro = running_distro();
    if (!distro) return -1;
    bool deb = distro == StoreInstalled::D_DEBIAN;
    char* buf = (char*)KernelHeap::Alloc(32 * 1024);
    if (!buf) return -1;
    int rc = -1;
    const char* cmd = deb ? "export DEBIAN_FRONTEND=noninteractive; apt-get update -q >/dev/null 2>&1; apt list --upgradable 2>/dev/null | grep upgradable"
                          : "apk update -q >/dev/null 2>&1; apk version -l '<' 2>/dev/null | grep ' < '";
    bool ok = VMHost::Exec(cmd, buf, 32 * 1024, 180000, &rc) >= 0;
    if (!ok) { KernelHeap::Free(buf); return -1; }
    StoreInstalled::ClearUpdates(distro);
    int n = 0;
    for (const char* p = buf; *p; ) {
        const char* e = p; while (*e && *e != '\n') e++;
        Upgradable u; u.pkg[0] = u.from[0] = u.to[0] = 0;
        char line[200]; cpn(line, p, (int)(e - p), sizeof(line));
        if (deb) {   // "foo/stable 1.2 amd64 [upgradable from: 1.1]"
            const char* sl = line; while (*sl && *sl != '/') sl++;
            if (*sl == '/') {
                cpn(u.pkg, line, (int)(sl - line), sizeof(u.pkg));
                const char* sp = sl; while (*sp && *sp != ' ') sp++;
                while (*sp == ' ') sp++;
                const char* se = sp; while (*se && *se != ' ') se++;
                cpn(u.to, sp, (int)(se - sp), sizeof(u.to));
                const char* fr = has(line, "from: ");
                if (fr) { fr += 6; const char* fe = fr; while (*fe && *fe != ']') fe++; cpn(u.from, fr, (int)(fe - fr), sizeof(u.from)); }
            }
        } else {     // "foot-1.20.1-r0      < 1.20.2-r0 ": apk pads both columns
            const char* lt = has(line, " < ");
            if (lt) {
                const char* fe = line; while (*fe && *fe != ' ') fe++;
                char first[100]; cpn(first, line, (int)(fe - line), sizeof(first));
                StoreInstalled::ApkSplit(first, u.pkg, sizeof(u.pkg), u.from, sizeof(u.from));
                const char* t = lt + 3; while (*t == ' ') t++;
                const char* te = t; while (*te && *te != ' ') te++;
                cpn(u.to, t, (int)(te - t), sizeof(u.to));
            }
        }
        if (u.pkg[0]) {
            if (out && n < max) out[n] = u;
            n++;
            StoreInstalled::MarkUpdate(distro, u.pkg, u.to);
        }
        p = *e ? e + 1 : e;
    }
    KernelHeap::Free(buf);
    log("updates available: ", "n=", n);
    return n;
}

void ShowInDock(const char* name, const char* exec, bool on) { LinuxSettings::DockSet(name, exec, on); }
bool InDock(const char* exec) { return LinuxSettings::DockHas(exec); }

}  // namespace StoreVm
