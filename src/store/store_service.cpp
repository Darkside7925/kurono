// store_service.cpp: the Store's worker and StoreApi.
//
// one kernel process ("store") owns every blocking step: catalog refresh, image fetches,
// installs (kpkg, the native trial, the Linux VM), removals and updates. the app calls
// StoreApi from the gui thread; those calls only copy state under a spinlock or queue a
// request. see store_api.h.
#include "store_api.h"
#include "store_catalog.h"
#include "store_installed.h"
#include "store_vm.h"
#include "store_native.h"
#include "../packages/kpkg_repo.h"
#include "../system/kpkg_daemon.h"
#include "../system/linux_get.h"
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"

// a running native install reports into this; CurrentJob reads it live
StoreNative::Progress* volatile g_native_mirror = nullptr;

namespace {

int  sl(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
void sc(char* d, const char* s, int cap) { int i = 0; if (s) for (; s[i] && i < cap - 1; i++) d[i] = s[i]; if (cap > 0) d[i] = 0; }
bool seq(const char* a, const char* b) { if (!a || !b) return false; while (*a && *a == *b) { a++; b++; } return *a == *b; }
bool sstarts(const char* s, const char* p) { while (*p) if (*s++ != *p++) return false; return true; }
void log(const char* a, const char* b = nullptr) {
    SerialLogger::Log("[store] "); SerialLogger::Log(a); if (b) SerialLogger::Log(b); SerialLogger::Log("\r\n");
}

Spinlock g_lock;
bool g_up = false;

struct Req { uint8_t kind; char id[96]; };
const int QMAX = 16;
Req g_q[QMAX];
int g_qn = 0;

StoreApi::Job g_job;          // the running or last job
StoreApi::Job g_hist[16];     // finished jobs, newest per app
int g_nhist = 0;
volatile bool g_cancel = false;

// image fetch requests: catalog index * 8 + (0 icon, 1..4 shot n-1)
const int FMAX = 64;
int g_fq[FMAX];
int g_fn = 0;
uint32_t g_fq_gen = 0;
// images the worker could not get this boot
const int IMGMAX = 65536;   // idx * 8 + n: 8192 apps
uint32_t g_img_failed[IMGMAX / 32];
volatile bool g_refresh_req = false, g_refresh_force = false;
volatile int g_updates = 0;
volatile bool g_check_req = false;

void job_set(void (*fn)(StoreApi::Job&, const void*), const void* arg) {
    SpinLockGuard g(g_lock);
    fn(g_job, arg);
    g_job.seq++;
}

void job_line(const char* line, uint8_t step, uint8_t pct) {
    SpinLockGuard g(g_lock);
    if (line) sc(g_job.line, line, sizeof(g_job.line));
    g_job.step = step; g_job.pct = pct; g_job.seq++;
}

void job_finish(uint8_t step, uint8_t place, const char* reason) {
    SpinLockGuard g(g_lock);
    g_job.step = step; g_job.place = place; g_job.active = 0; g_job.pct = 100;
    if (reason && step == StoreApi::JS_FAILED && g_job.fell_back && g_job.reason[0] && !seq(g_job.reason, reason)) {
        // keep what the trial found in front of why Linux could not take it
        int n = sl(g_job.reason);
        if (n + 2 < (int)sizeof(g_job.reason)) { g_job.reason[n] = ' '; sc(g_job.reason + n + 1, reason, (int)sizeof(g_job.reason) - n - 1); }
    } else if (reason) sc(g_job.reason, reason, sizeof(g_job.reason));
    g_job.seq++;
    int slot = -1;
    for (int i = 0; i < g_nhist; i++) if (seq(g_hist[i].id, g_job.id)) slot = i;
    if (slot < 0) { if (g_nhist < 16) slot = g_nhist++; else { for (int i = 1; i < 16; i++) g_hist[i - 1] = g_hist[i]; slot = 15; } }
    g_hist[slot] = g_job;
}

// the vm distro's package name for an app, "" when it has none there
const char* vm_pkg(const StoreCat::App& a, int distro) {
    const char* p = distro == StoreInstalled::D_DEBIAN ? a.pkg[StoreCat::SRC_DEBIAN] : a.pkg[StoreCat::SRC_ALPINE];
    return p ? p : "";
}

int native_lister(StoreInstalled::Entry* out, int max) {
    int n = 0;
    for (int i = 0; i < StoreNative::Count() && n < max; i++) {
        StoreNative::AppRec r;
        if (!StoreNative::Get(i, &r)) continue;
        StoreInstalled::Entry& e = out[n++];
        for (uint32_t k = 0; k < sizeof(e); k++) ((char*)&e)[k] = 0;
        sc(e.id, r.id, sizeof(e.id)); sc(e.name, r.name, sizeof(e.name)); sc(e.pkg, r.pkg, sizeof(e.pkg));
        sc(e.version, r.version, sizeof(e.version));
        e.where = StoreInstalled::W_NATIVE; e.distro = StoreInstalled::D_ALPINE;
        e.flags = StoreInstalled::F_REMOVABLE | (r.console ? 0 : StoreInstalled::F_HAS_DESKTOP) | (r.pinned ? StoreInstalled::F_PINNED : 0);
        e.size_bytes = r.bytes;
        if (StoreNative::UpdateFor(r.id, e.update_to, sizeof(e.update_to))) e.flags |= StoreInstalled::F_UPDATE;
        sc(e.exec, "native:", sizeof(e.exec)); sc(e.exec + 7, r.id, sizeof(e.exec) - 7);
        char d[96]; sc(d, r.desktop, sizeof(d));
        int dl = sl(d); if (dl > 8 && seq(d + dl - 8, ".desktop")) d[dl - 8] = 0;
        sc(e.desktop_id, d, sizeof(e.desktop_id));
    }
    return n;
}

// the install paths
struct Ctx { StoreCat::App a; int idx; char id[96]; };

bool linux_install(const Ctx& c, bool* started_linux) {
    StoreVm::Status st; StoreVm::GetStatus(&st);
    const char* pkg = vm_pkg(c.a, st.distro);
    if (!st.distro || !pkg[0]) {
        job_finish(StoreApi::JS_FAILED, StoreApi::PL_NONE,
                   !st.distro ? "Linux isn't set up on this computer, so it couldn't go there." : "Kurono's Linux doesn't have this app.");
        return false;
    }
    if (!st.running) {
        job_line("Starting Linux", StoreApi::JS_LINUX_START, 0);
        char why[120];
        if (!StoreVm::EnsureRunning(180, why, sizeof(why))) { job_finish(StoreApi::JS_FAILED, StoreApi::PL_NONE, "Linux didn't start, so nothing was installed."); return false; }
        if (started_linux) *started_linux = true;
    }
    job_line("Installing in Linux", StoreApi::JS_LINUX_INSTALL, 0);
    StoreVm::Progress p; for (uint32_t k = 0; k < sizeof(p); k++) ((char*)&p)[k] = 0;
    bool ok = StoreVm::Install(pkg, &p, true);
    if (!ok) { job_finish(StoreApi::JS_FAILED, StoreApi::PL_NONE, p.reason[0] ? p.reason : "Installing in Linux failed."); return false; }
    StoreInstalled::Rescan(StoreInstalled::R_VM);
    return true;
}

void do_install(const Ctx& c, uint8_t kind) {
    const StoreCat::App& a = c.a;
    // a Kurono package: the kpkg daemon, no trial
    if ((a.avail & StoreCat::AV_KPKG) && a.pkg[StoreCat::SRC_KPKG] && a.pkg[StoreCat::SRC_KPKG][0] && kind == StoreApi::J_INSTALL) {
        job_line("Installing the Kurono package", StoreApi::JS_DOWNLOAD, 0);
        bool r = KpkgDaemon::RequestOp(KpkgDaemon::OP_INSTALL, a.pkg[StoreCat::SRC_KPKG], false);
        if (!r) { job_finish(StoreApi::JS_FAILED, StoreApi::PL_NONE, "The Kurono package couldn't be installed."); return; }
        uint64_t t0 = Timer::GetRealMs64();
        Scheduler::SleepMs(500);
        while (KpkgDaemon::IsBusy() && Timer::GetRealMs64() - t0 < 30 * 60 * 1000) {
            KpkgDaemon::JobStatus js; KpkgDaemon::GetStatus(&js);
            job_line(js.message[0] ? js.message : "Installing the Kurono package", StoreApi::JS_INSTALL, (uint8_t)js.percent);
            Scheduler::SleepMs(300);
        }
        StoreInstalled::Rescan(StoreInstalled::R_KPKG);
        bool ok = StoreInstalled::PkgInstalled(StoreInstalled::W_KPKG, 0, a.pkg[StoreCat::SRC_KPKG]);
        job_finish(ok ? StoreApi::JS_DONE : StoreApi::JS_FAILED, ok ? StoreApi::PL_KPKG : StoreApi::PL_NONE,
                   ok ? "Installed. It's a Kurono package, made for Kurono." : "The Kurono package couldn't be installed.");
        return;
    }
    bool has_alpine = a.pkg[StoreCat::SRC_ALPINE] && a.pkg[StoreCat::SRC_ALPINE][0];
    if (kind == StoreApi::J_INSTALL_LINUX || !has_alpine) {
        if (linux_install(c, nullptr)) job_finish(StoreApi::JS_DONE, StoreApi::PL_LINUX, "Installed in Linux.");
        return;
    }
    // remembered verdict for this version: skip the trial or go straight to Linux
    char reason[120];
    uint8_t rem = StoreNative::Remembered(c.id, a.version, reason, sizeof(reason));
    if (kind == StoreApi::J_TRY_KURONO) rem = StoreNative::V_NONE;
    if (rem == StoreNative::V_LINUX && kind == StoreApi::J_INSTALL) {
        { SpinLockGuard g(g_lock); g_job.fell_back = 1; sc(g_job.reason, reason, sizeof(g_job.reason)); }
        if (linux_install(c, nullptr)) job_finish(StoreApi::JS_DONE, StoreApi::PL_LINUX, reason[0] ? reason : "It didn't work on Kurono before, so it runs in Linux.");
        return;
    }
    StoreNative::Options o = {};
    o.id = c.id; o.name = a.name; o.pkg = a.pkg[StoreCat::SRC_ALPINE]; o.desktop_id = a.desktop_id;
    o.console = a.kind == 1; o.force_kurono = kind == StoreApi::J_INSTALL_KURONO;
    o.skip_trial = rem == StoreNative::V_KURONO && kind == StoreApi::J_INSTALL;
    static StoreNative::Progress np;
    static StoreNative::TrialResult tr;
    for (uint32_t k = 0; k < sizeof(np); k++) ((char*)&np)[k] = 0;
    // mirror the native progress into the job while Install runs on this thread: it
    // updates np itself; the job copy is refreshed from the worker's own polls (below).
    struct Mirror { static void copy(const StoreNative::Progress& p) {
        SpinLockGuard g(g_lock);
        uint8_t st = StoreApi::JS_DOWNLOAD;
        switch (p.step) {
            case StoreNative::S_INDEX: case StoreNative::S_RESOLVE: case StoreNative::S_DOWNLOAD: st = StoreApi::JS_DOWNLOAD; break;
            case StoreNative::S_CHECK: st = StoreApi::JS_CHECK; break;
            case StoreNative::S_TRY: st = StoreApi::JS_TRY; break;
            case StoreNative::S_INSTALL: st = StoreApi::JS_INSTALL; break;
            default: st = g_job.step; break;
        }
        g_job.step = st; g_job.pct = p.pct; g_job.trial_s = p.trial_s; g_job.window_ms = p.window_ms;
        g_job.dl_done = p.dl_done; g_job.dl_total = p.dl_total;
        sc(g_job.line, p.line, sizeof(g_job.line)); sc(g_job.detail, p.detail, sizeof(g_job.detail));
        g_job.seq++;
    } };
    g_native_mirror = &np;
    int r = StoreNative::Install(o, &np, &tr, &g_cancel);
    g_native_mirror = nullptr;
    Mirror::copy(np);
    { SpinLockGuard g(g_lock); g_job.why = tr.why; g_job.window_ms = tr.window_ms; }
    if (r == 0) {
        StoreInstalled::Rescan(StoreInstalled::R_NATIVE);
        job_finish(StoreApi::JS_DONE, StoreApi::PL_KURONO, o.skip_trial ? "It worked on this PC before, so it's on Kurono." : "It works on Kurono, so it's installed right here.");
        return;
    }
    if (r == 1 && kind == StoreApi::J_TRY_KURONO) {
        job_finish(StoreApi::JS_DONE, StoreApi::PL_LINUX, "It still doesn't start on Kurono, so it stays in Linux.");
        { SpinLockGuard g(g_lock); g_job.fell_back = 1; }
        return;
    }
    if (r == 1) {   // the trial failed: Linux takes it
        { SpinLockGuard g(g_lock); g_job.fell_back = 1; sc(g_job.reason, tr.reason, sizeof(g_job.reason)); g_job.seq++; }
        if (linux_install(c, nullptr)) job_finish(StoreApi::JS_DONE, StoreApi::PL_LINUX, tr.reason);
        return;
    }
    job_finish(g_cancel ? StoreApi::JS_CANCELLED : StoreApi::JS_FAILED, StoreApi::PL_NONE, StoreNative::WhyText(np.why));
}

void do_remove(const Ctx& c) {
    job_line("Removing", StoreApi::JS_REMOVE, 0);
    StoreInstalled::Entry e;
    if (StoreInstalled::FindById(c.id, &e) < 0) { job_finish(StoreApi::JS_FAILED, StoreApi::PL_NONE, "It isn't installed."); return; }
    bool ok = false;
    if (e.where == StoreInstalled::W_NATIVE) ok = StoreNative::Remove(c.id, nullptr) == 0;
    else if (e.where == StoreInstalled::W_LINUX) ok = StoreVm::Remove(e.pkg, nullptr);
    else if (e.where == StoreInstalled::W_KPKG) {
        ok = KpkgDaemon::RequestOp(KpkgDaemon::OP_REMOVE, e.pkg, false);
        Scheduler::SleepMs(500);
        while (KpkgDaemon::IsBusy()) Scheduler::SleepMs(300);
    }
    StoreInstalled::Rescan(StoreInstalled::R_ALL & ~StoreInstalled::R_OWN);
    job_finish(ok ? StoreApi::JS_DONE : StoreApi::JS_FAILED, StoreApi::PL_NONE, ok ? "Removed." : "It couldn't be removed.");
}

void run_job(const Req& rq) {
    Ctx c; c.idx = StoreCatalog::FindId(rq.id);
    sc(c.id, rq.id, sizeof(c.id));
    {
        SpinLockGuard g(g_lock);
        for (uint32_t k = 0; k < sizeof(g_job); k++) ((char*)&g_job)[k] = 0;
        sc(g_job.id, rq.id, sizeof(g_job.id));
        g_job.kind = rq.kind; g_job.active = 1; g_job.step = StoreApi::JS_QUEUED;
        g_job.started_ms = (uint32_t)Timer::GetRealMs64();
        g_job.seq = 1;
    }
    g_cancel = false;
    bool have = c.idx >= 0 && StoreCatalog::Get(c.idx, &c.a);
    if (have) { SpinLockGuard g(g_lock); sc(g_job.name, c.a.name, sizeof(g_job.name)); }
    log("job ", rq.id);
    switch (rq.kind) {
        case StoreApi::J_INSTALL: case StoreApi::J_INSTALL_LINUX: case StoreApi::J_INSTALL_KURONO:
        case StoreApi::J_TRY_KURONO: case StoreApi::J_UPDATE:
            if (!have) { job_finish(StoreApi::JS_FAILED, StoreApi::PL_NONE, "This app isn't in the catalog any more."); break; }
            if (rq.kind == StoreApi::J_TRY_KURONO) {
                // an app in Linux: try it on Kurono; when it works, take it out of Linux
                StoreInstalled::Entry e;
                bool in_linux = StoreInstalled::FindById(c.id, &e) >= 0 && e.where == StoreInstalled::W_LINUX;
                do_install(c, StoreApi::J_TRY_KURONO);
                StoreApi::Job j; { SpinLockGuard g(g_lock); j = g_job; }
                if (in_linux && j.place == StoreApi::PL_KURONO) StoreVm::Remove(e.pkg, nullptr);
                break;
            }
            do_install(c, rq.kind == StoreApi::J_UPDATE ? StoreApi::J_INSTALL : rq.kind);
            break;
        case StoreApi::J_MOVE_LINUX:
            if (!have) { job_finish(StoreApi::JS_FAILED, StoreApi::PL_NONE, "This app isn't in the catalog any more."); break; }
            if (linux_install(c, nullptr)) {
                StoreNative::Remove(c.id, nullptr);
                StoreNative::Remember(c.id, c.a.version, StoreNative::V_LINUX, 0, "You chose Linux for it.");
                StoreInstalled::Rescan(StoreInstalled::R_NATIVE);
                job_finish(StoreApi::JS_DONE, StoreApi::PL_LINUX, "Moved to Linux.");
            }
            break;
        case StoreApi::J_REMOVE:
            do_remove(c);
            break;
        default: job_finish(StoreApi::JS_FAILED, StoreApi::PL_NONE, "Unknown request."); break;
    }
    StoreInstalled::Save("/system/run/store/installed.bin");
}

void worker() {
    StoreNative::Init();
    StoreCatalog::Init();
    StoreInstalled::SetNativeLister(native_lister);
    StoreInstalled::Rescan(StoreInstalled::R_ALL);
    StoreInstalled::Save("/system/run/store/installed.bin");
    log("worker up");
    uint64_t last_refresh_try = 0, last_upd = 0;
    for (;;) {
        // mirror a running native install (StoreNative::Install fills np on this thread,
        // so this loop only runs between jobs; the live copy is pushed by the poll hook)
        Req rq; bool have = false;
        {
            SpinLockGuard g(g_lock);
            if (g_qn > 0) { rq = g_q[0]; for (int i = 1; i < g_qn; i++) g_q[i - 1] = g_q[i]; g_qn--; have = true; }
        }
        if (have) { run_job(rq); continue; }
        // catalog
        bool want = g_refresh_req;
        if (!want && StoreCatalog::NeedsRefresh() && (last_refresh_try == 0 || Timer::GetRealMs64() - last_refresh_try > 10 * 60 * 1000)) {
            char line[96];
            if (LinuxGet::Online(line, sizeof(line))) want = true;
        }
        if (want) {
            last_refresh_try = Timer::GetRealMs64();
            bool force = g_refresh_force;
            g_refresh_req = false; g_refresh_force = false;
            StoreCatalog::Refresh(StoreCatalog::DefaultSources(), force ? StoreCatalog::F_FORCE : 0);
            continue;
        }
        // updates: native apps against the newest index, Linux apps when the guest runs
        // (never started for this); first a minute after boot, then every 6 hours
        uint64_t now = Timer::GetRealMs64();
        if ((last_upd == 0 && now > 60000) || (last_upd && now - last_upd > 6ull * 3600 * 1000) || g_check_req) {
            char line[96];
            g_check_req = false;
            last_upd = now ? now : 1;
            if (LinuxGet::Online(line, sizeof(line))) {
                StoreNative::CheckUpdates(nullptr);
                StoreVm::Status st; StoreVm::GetStatus(&st);
                if (st.running && st.agent) {
                    static StoreVm::Upgradable up[64];
                    int nu = StoreVm::CheckUpdates(up, 64);
                    if (nu >= 0) {
                        StoreInstalled::ClearUpdates(st.distro);
                        for (int i = 0; i < nu; i++) StoreInstalled::MarkUpdate(st.distro, up[i].pkg, up[i].to);
                    }
                }
                StoreInstalled::Rescan(StoreInstalled::R_NATIVE);
                StoreInstalled::Save("/system/run/store/installed.bin");
            }
            continue;
        }
        Scheduler::SleepMs(150);
    }
}

// icons and screenshots on their own process: a 90 MB install must not leave the page
// it is shown on without pictures. paused while the catalog is being replaced.
void image_worker() {
    for (;;) {
        StoreCatalog::Progress cp; StoreCatalog::GetProgress(&cp);
        int f = -1;
        if (cp.state != 2) { SpinLockGuard g(g_lock); if (g_fn > 0) { f = g_fq[--g_fn]; } }
        if (f >= 0 && StoreCatalog::Cat()) {
            char p[160];
            bool ok = (f & 7) == 0 ? StoreCatalog::FetchIcon(f >> 3, p, sizeof(p))
                                   : StoreCatalog::FetchShot(f >> 3, (f & 7) - 1, p, sizeof(p));
            if (!ok) { int k = f; __atomic_fetch_or(&g_img_failed[k / 32], 1u << (k & 31), __ATOMIC_RELAXED); }
            continue;
        }
        Scheduler::SleepMs(150);
    }
}

}  // namespace

namespace StoreApi {

void Init() {
    {
        SpinLockGuard g(g_lock);
        if (g_up) return;
        g_up = true;
    }
    Scheduler::SpawnKernelProcess("store", worker, PRIO_NORMAL, 64, 256);
    Scheduler::SpawnKernelProcess("store-img", image_worker, PRIO_NORMAL, 64, 256);
}

const StoreCat::Reader* Catalog() { return StoreCatalog::Cat(); }
uint32_t CatalogGen() { return StoreCatalog::Generation(); }
int CatalogState(char* msg, int cap) {
    StoreCatalog::Progress p; StoreCatalog::GetProgress(&p);
    if (msg) sc(msg, p.msg, cap);
    return p.state;
}
void RefreshCatalog(bool force) { g_refresh_force = force; g_refresh_req = true; }

bool State(const char* id, AppState* out) {
    for (uint32_t k = 0; k < sizeof(*out); k++) ((char*)out)[k] = 0;
    bool known = false;
    StoreInstalled::Entry e;
    if (StoreInstalled::FindById(id, &e) >= 0) {
        known = true;
        switch (e.where) {
            case StoreInstalled::W_BUILTIN: out->place = PL_BUILTIN; break;
            case StoreInstalled::W_KPKG:    out->place = PL_KPKG; break;
            case StoreInstalled::W_NATIVE:  out->place = PL_KURONO; break;
            case StoreInstalled::W_LINUX:   out->place = PL_LINUX; break;
            case StoreInstalled::W_MYLINUX: out->place = PL_MYLINUX; out->readonly = 1; break;
        }
        sc(out->version, e.version, sizeof(out->version));
        out->size = e.size_bytes;
        if (e.flags & StoreInstalled::F_UPDATE) { out->update = 1; sc(out->update_to, e.update_to, sizeof(out->update_to)); }
        out->pinned = (e.flags & StoreInstalled::F_PINNED) ? 1 : 0;
    }
    StoreNative::AppRec r;
    if (StoreNative::Find(id, &r)) { out->window_ms = r.window_ms; out->tried_unix = r.tried_unix; out->console = r.console; }
    char reason[120];
    out->remembered = StoreNative::Remembered(id, nullptr, reason, sizeof(reason));
    if (out->remembered) { known = true; sc(out->reason, reason, sizeof(out->reason)); }
    {
        SpinLockGuard g(g_lock);
        if (g_job.active && seq(g_job.id, id)) out->busy = 1;
        for (int i = 0; i < g_qn; i++) if (seq(g_q[i].id, id)) out->busy = 1;
    }
    return known || out->busy;
}

// images the worker could not get this boot: never asked for again (a missing icon
// would otherwise be fetched again every frame)
static bool img_failed(int code) { return (g_img_failed[code / 32] >> (code & 31)) & 1; }
static void want_image(int code) {
    if (code < 0 || code >= IMGMAX || img_failed(code)) return;
    SpinLockGuard g(g_lock);
    for (int i = 0; i < g_fn; i++) if (g_fq[i] == code) return;
    if (g_fn == FMAX) { for (int i = 1; i < FMAX; i++) g_fq[i - 1] = g_fq[i]; g_fn--; }
    g_fq[g_fn++] = code;   // newest first (stack): what is on screen now
}

bool IconPath(int idx, char* path, int max) {
    if (StoreCatalog::IconPath(idx, path, max)) return true;
    want_image(idx * 8);
    return false;
}

bool ShotPath(int idx, int n, char* path, int max) {
    // the cached file, else the worker fetches it and the app asks again on a later frame
    if (StoreCatalog::ShotPath(idx, n & 3, path, max)) return true;
    want_image(idx * 8 + 1 + (n & 3));
    return false;
}

int Request(uint8_t kind, const char* id) {
    if (!id || !id[0]) return -1;
    Init();
    SpinLockGuard g(g_lock);
    if (g_job.active && seq(g_job.id, id)) return -2;
    for (int i = 0; i < g_qn; i++) if (seq(g_q[i].id, id)) return -2;
    if (g_qn == QMAX) return -3;
    g_q[g_qn].kind = kind; sc(g_q[g_qn].id, id, sizeof(g_q[g_qn].id));
    g_qn++;
    return 0;
}

void Cancel() { g_cancel = true; }
void CheckForUpdates() { Init(); g_check_req = true; }

bool CurrentJob(Job* out) {
    StoreNative::Progress* np = g_native_mirror;
    SpinLockGuard g(g_lock);
    if (np && g_job.active) {
        uint8_t st = g_job.step;
        switch (np->step) {
            case StoreNative::S_INDEX: case StoreNative::S_RESOLVE: case StoreNative::S_DOWNLOAD: st = JS_DOWNLOAD; break;
            case StoreNative::S_CHECK: st = JS_CHECK; break;
            case StoreNative::S_TRY: st = JS_TRY; break;
            case StoreNative::S_INSTALL: st = JS_INSTALL; break;
        }
        g_job.step = st; g_job.pct = np->pct; g_job.trial_s = np->trial_s; g_job.window_ms = np->window_ms;
        g_job.dl_done = np->dl_done; g_job.dl_total = np->dl_total;
        sc(g_job.line, np->line, sizeof(g_job.line));
    }
    *out = g_job;
    return g_job.id[0] != 0;
}

bool JobFor(const char* id, Job* out) {
    Job cur;
    if (CurrentJob(&cur) && seq(cur.id, id)) { *out = cur; return true; }
    SpinLockGuard g(g_lock);
    for (int i = 0; i < g_nhist; i++) if (seq(g_hist[i].id, id)) { *out = g_hist[i]; return true; }
    return false;
}

int QueueLength() { SpinLockGuard g(g_lock); return g_qn + (g_job.active ? 1 : 0); }

int  InstalledCount() { return StoreInstalled::Count(); }
bool InstalledGet(int i, StoreInstalled::Entry* out) { return StoreInstalled::Get(i, out); }

bool Open(const char* id, char* why, int cap) {
    StoreInstalled::Entry e;
    if (StoreInstalled::FindById(id, &e) < 0) { sc(why, "It isn't installed.", cap); return false; }
    if (sstarts(e.exec, "native:")) {
        int r = StoreNative::Launch(e.exec + 7);
        if (r < 0) sc(why, "It didn't start.", cap);
        return r >= 0;
    }
    return StoreInstalled::Open(e, why, cap);
}

int UpdatesCount() {
    int n = 0;
    for (int i = 0; i < StoreInstalled::Count(); i++) {
        StoreInstalled::Entry e;
        if (StoreInstalled::Get(i, &e) && (e.flags & StoreInstalled::F_UPDATE)) n++;
    }
    return n;
}

void GetSpace(Space* out) {
    for (uint32_t k = 0; k < sizeof(*out); k++) ((char*)out)[k] = 0;
    out->kurono_free = StoreStorage::FreeBytes();
    out->apps_bytes = StoreStorage::AppsBytes();
    sc(out->backing, StoreStorage::Backing(), sizeof(out->backing));
    StoreVm::Status st; StoreVm::GetStatus(&st);
    out->linux_distro = (uint8_t)st.distro;
    out->linux_running = st.running;
    out->linux_installed = st.installed;
    out->linux_free = st.disk_free_bytes;
}

}  // namespace StoreApi
