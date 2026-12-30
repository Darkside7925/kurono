// store_native.cpp: alpine apps on Kurono itself, and the trial that decides.
// see store_native.h for the layout and the rules.
#include "store_native.h"
#include "app_sandbox.h"
#include "../fs/kvfs.h"
#include "../fs/vfs_walk.h"   // mount-aware walks/removal for /apps
#include "../fs/kfs.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../kernel/time.h"
#include "../kernel/elf_loader.h"
#include "../kernel/userspace.h"
#include "../proc/scheduler.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../linux/linux_syscall.h"
#include "../linux/gpu_env.h"   // hardware or software gl
#include "../packages/pkgmgr.h"
#include "../system/linux_get.h"
#include "../system/kasset.h"
#include "../apps/settings_mod_storage.h"   // data volume free space
#include "../system/kos.h"

extern "C" {
    extern const unsigned char _binary_kurono_fonts_start[] __attribute__((weak));
    extern const unsigned char _binary_kurono_fonts_end[]   __attribute__((weak));
}

namespace {

// strings
int  sl(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
void sc(char* d, const char* s, int cap) { int i = 0; if (s) for (; s[i] && i < cap - 1; i++) d[i] = s[i]; if (cap > 0) d[i] = 0; }
void sa(char* d, const char* s, int cap) { int n = sl(d); sc(d + n, s, cap - n); }
void sau(char* d, uint64_t v, int cap) {
    char t[24]; int k = 0;
    if (!v) t[k++] = '0';
    while (v && k < 23) { t[k++] = (char)('0' + v % 10); v /= 10; }
    char r[24]; int j = 0; while (k) r[j++] = t[--k]; r[j] = 0;
    sa(d, r, cap);
}
bool seq(const char* a, const char* b) { if (!a || !b) return false; while (*a && *a == *b) { a++; b++; } return *a == *b; }
bool sstarts(const char* s, const char* p) { while (*p) if (*s++ != *p++) return false; return true; }
uint64_t sparse(const char* s) { uint64_t v = 0; while (s && *s >= '0' && *s <= '9') v = v * 10 + (uint64_t)(*s++ - '0'); return v; }
// a boot flag's value, copied out; false when it is not on the command line.
bool cmd_value(const char* key, char* out, int cap) {
    int kl = sl(key);
    for (const char* p = Kos::Cmdline(); p && *p; ) {
        while (*p == ' ' || *p == '\t') p++;
        const char* q = p;
        while (*q && *q != ' ' && *q != '\t') q++;
        if (q - p > kl) {
            int i = 0; while (i < kl && p[i] == key[i]) i++;
            if (i == kl) {
                int n = 0; for (const char* v = p + kl; v < q && n < cap - 1; v++) out[n++] = *v;
                out[n] = 0;
                return true;
            }
        }
        p = q;
    }
    return false;
}
// debug flag kurono.storetest.killms=N: shorten the 10 s post-window delay
// before the trial is killed (race repro; default unchanged).
bool g_fail_trial = false;          // test rig: fail the next trial

uint32_t trial_kill_ms() {
    char v[16];
    uint64_t n = cmd_value("kurono.storetest.killms=", v, sizeof(v)) ? sparse(v) : 0;
    return (n > 0 && n < 10000) ? (uint32_t)n : 10000;
}
void log(const char* a, const char* b = nullptr) {
    SerialLogger::Log("[store] "); SerialLogger::Log(a);
    if (b) SerialLogger::Log(b);
    SerialLogger::Log("\r\n");
}
void logu(const char* a, uint64_t v, const char* b = nullptr) {
    SerialLogger::Log("[store] "); SerialLogger::Log(a); SerialLogger::LogDec((int)v);
    if (b) SerialLogger::Log(b);
    SerialLogger::Log("\r\n");
}
uint32_t unix_now() { return (uint32_t)(TimeManager::RealtimeBaseSeconds() + Timer::GetRealMs64() / 1000); }

// kapk's list lines are "d path", "l path" and "f path size": cut the size off the
// last space, a file name may hold spaces
void cut_size(char* rel) {
    int n = sl(rel);
    while (n > 0 && rel[n - 1] != ' ') n--;
    if (n > 0) rel[n - 1] = 0;
}

// a key for file names: [a-z0-9.-_] only
void keyof(const char* id, char* out, int cap) {
    int j = 0;
    for (int i = 0; id[i] && j < cap - 1; i++) {
        char c = id[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
        out[j++] = ok ? c : '_';
    }
    out[j] = 0;
}

// read a whole kvfs file into a fresh heap buffer (nul-terminated). caller frees.
char* slurp(const char* path, uint32_t* len_out) {
    int sz = KVFS::GetFileSize(path);
    if (sz < 0) return nullptr;
    char* b = (char*)KernelHeap::Alloc((uint32_t)sz + 1);
    if (!b) return nullptr;
    int got = sz ? KVFS::ReadFile(path, b, (uint32_t)sz) : 0;
    if (got < 0) { KernelHeap::Free(b); return nullptr; }
    b[got] = 0;
    if (len_out) *len_out = (uint32_t)got;
    return b;
}

// paths
const char* ROOT   = "/apps/alpine";
const char* LAYER  = "/apps/alpine/root";
const char* DB     = "/apps/alpine/db/installed";
const char* LISTS  = "/apps/alpine/db/lists";
const char* APPS   = "/apps/alpine/apps";
const char* PACKS  = "/apps/alpine/packs";
const char* VERD   = "/apps/alpine/verdicts";
const char* CACHE  = "/apps/alpine/cache";
const char* TRIALS = "/apps/alpine/trial";
const char* BRANCH = "v3.23";
// kurono.store.mirror=URL: another copy of alpine's tree. packages are checked against
// alpine's signature whatever served them.
const char* MIRROR = "https://dl-cdn.alpinelinux.org/alpine";
char g_mirror[128];

// what Kurono itself provides: never installed into the alpine layer
const char* const kSkip[] = {
    "musl", "musl-utils", "busybox", "busybox-binsh", "alpine-baselayout", "alpine-baselayout-data",
    "alpine-keys", "apk-tools", "ca-certificates-bundle", "alpine-release",
    "so:libc.musl-x86_64.so.1", "/bin/sh", "cmd:sh", nullptr
};

// package db
struct DbEnt { char name[64]; char ver[40]; };
DbEnt* g_db = nullptr;
int g_ndb = 0, g_capdb = 0;
int g_native_profile = 0;    // the shared open profile installed apps run in
bool g_index_fresh = false;  // fetched this boot

int db_find(const char* n) { for (int i = 0; i < g_ndb; i++) if (seq(g_db[i].name, n)) return i; return -1; }
void db_set(const char* n, const char* v) {
    int i = db_find(n);
    if (i < 0) {
        if (g_ndb == g_capdb) {
            int nc = g_capdb ? g_capdb * 2 : 512;
            DbEnt* nd = (DbEnt*)KernelHeap::Alloc((uint32_t)(nc * sizeof(DbEnt)));
            if (!nd) return;
            for (int k = 0; k < g_ndb; k++) nd[k] = g_db[k];
            if (g_db) KernelHeap::Free(g_db);
            g_db = nd; g_capdb = nc;
        }
        i = g_ndb++;
    }
    sc(g_db[i].name, n, sizeof(g_db[i].name));
    sc(g_db[i].ver, v, sizeof(g_db[i].ver));
}
void db_del(const char* n) { int i = db_find(n); if (i >= 0) g_db[i] = g_db[--g_ndb]; }
void db_load() {
    g_ndb = 0;
    char* t = slurp(DB, nullptr);
    if (!t) return;
    for (char* l = t; *l; ) {
        char* nl = l; while (*nl && *nl != '\n') nl++;
        char c = *nl; *nl = 0;
        char* sp = l; while (*sp && *sp != ' ') sp++;
        if (*sp) { *sp = 0; db_set(l, sp + 1); }
        if (!c) break;
        l = nl + 1;
    }
    KernelHeap::Free(t);
}
void db_save() {
    uint32_t cap = (uint32_t)g_ndb * 110 + 16;
    char* b = (char*)KernelHeap::Alloc(cap);
    if (!b) return;
    b[0] = 0;
    for (int i = 0; i < g_ndb; i++) { sa(b, g_db[i].name, (int)cap); sa(b, " ", (int)cap); sa(b, g_db[i].ver, (int)cap); sa(b, "\n", (int)cap); }
    KVFS::WriteFile(DB, b, (uint32_t)sl(b));
    KernelHeap::Free(b);
}

// ring-3 helpers
// run a static helper (kapk, kfetch, busybox) to its end, optionally inside an app
// profile. rc: exit code, -1 not startable, -3 cancelled, -4 timed out.
int run(const char* path, const char* const* av, const char* const* envp, int profile,
        uint32_t timeout_ms, volatile bool* cancel, char* why, int wcap) {
    if (why && wcap) why[0] = 0;
    if (!KVFS::Exists(path)) return -1;
    if (!Userspace::IsReady()) Userspace::Init();
    if (!Userspace::CanSpawnDetached()) return -1;
    Process* p = ElfLoader::LoadELF64FromVFS(path, av[0]);
    if (!p) return -1;
    static const char* const kEnv[] = { "PATH=/usr/bin:/bin", "HOME=/root", nullptr };
    if (profile > 0) AppSandbox::Bind(p, profile);
    LinuxSyscall::ClearConsoleOutput();
    DetachedHandle h;
    if (Userspace::SpawnDetached(p, av, envp ? envp : kEnv, 0, 0, &h) < 0) {
        if (profile > 0) AppSandbox::TakeSpawn(p);
        Scheduler::DestroyProcess(p);
        return -1;
    }
    uint64_t t0 = Timer::GetRealMs64();
    int cut = 0;
    while (Userspace::DetachedAlive(h)) {
        if (cancel && *cancel) { cut = -3; break; }
        if (timeout_ms && Timer::GetRealMs64() - t0 > timeout_ms) { cut = -4; break; }
        Scheduler::SleepMs(5);
    }
    if (!cut && !h.exit_known) { h.exit_code = p->exit_code; h.exit_known = true; }
    int rc = Userspace::ReapDetached(h);
    if (cut) rc = cut;
    if (why && wcap > 1) {
        int n = LinuxSyscall::ReadConsoleOutput(why, wcap - 1);
        if (n < 0) n = 0;
        why[n] = 0;
        for (int i = 0; i < n; i++) if (why[i] == '\n' || why[i] == '\r' || why[i] == '\t') why[i] = ' ';
    }
    return rc;
}

// every process still carrying the profile gets SIGKILL (a trial's children too)
void kill_profile(int id) {
    if (id <= 0) return;
    for (int i = 0; i < 256; i++) {
        LinuxProcess* lp = LinuxSyscall::GetProcess(i);
        if (!lp || !lp->active || lp->exited) continue;
        // leaders only, like SignalGroup: SIGKILL to a leader ends its whole group;
        // killing the threads one by one let a sibling run on with half its state
        // gone (foot's render thread read a null work item: cr2=8 at every kill)
        if (lp->task && lp->task->is_thread()) continue;
        if (AppSandboxSlotProfile(i) == id) LinuxSyscall::PostSignalIdx(i, 9);
    }
}
int profile_alive(int id) {
    int n = 0;
    for (int i = 0; i < 256; i++) {
        LinuxProcess* lp = LinuxSyscall::GetProcess(i);
        if (lp && lp->active && !lp->exited && AppSandboxSlotProfile(i) == id) n++;
    }
    return n;
}

int fetch(const char* url, const char* out, volatile bool* cancel, char* why, int wcap) {
    int rc = -1;
    for (int attempt = 0; attempt < 3; attempt++) {
        const char* av[] = { "kfetch", "-q", url, out, nullptr };
        rc = run("/usr/bin/kfetch", av, nullptr, 0, 300000, cancel, why, wcap);
        if (rc == 0 || rc == -1 || rc == -3 || rc == 2) break;
        Scheduler::SleepMs(1000u << attempt);
    }
    return rc;
}

// one package into its cache file, 4 MiB ranged slices appended with kfetch -a so
// a cut connection (or a reboot) keeps the bytes already here and resumes.
int fetch_pkg(const char* url, const char* out, uint64_t total, uint64_t dl_base, uint64_t dl_total,
              StoreNative::Progress* prog, volatile bool* cancel, char* why, int wcap) {
    const uint64_t RANGE = 4ull << 20;
    int sz = KVFS::GetFileSize(out);
    uint64_t have = 0;
    if (sz >= 0 && (uint64_t)sz == total) {
        if (prog) { prog->dl_done = dl_base + total; prog->pct = (uint8_t)(dl_total ? (dl_base + total) * 100 / dl_total : 100); }
        return 0;
    }
    if (sz > 0 && (uint64_t)sz < total) have = (uint64_t)sz;
    else { if (KVFS::Exists(out)) KVFS::Unlink(out); have = 0; }
    if (prog) { prog->dl_done = dl_base + have; prog->pct = (uint8_t)(dl_total ? (dl_base + have) * 100 / dl_total : 100); }
    int rc = 0, fails = 0;
    while (have < total) {
        if (cancel && *cancel) { rc = -3; break; }
        uint64_t last = have + RANGE - 1;
        if (last >= total) last = total - 1;
        char rng[48]; rng[0] = 0;
        sau(rng, have, sizeof(rng)); sa(rng, "-", sizeof(rng)); sau(rng, last, sizeof(rng));
        const char* av[] = { "kfetch", "-q", "-a", "-r", rng, url, out, nullptr };
        int r = run("/usr/bin/kfetch", av, nullptr, 0, 180000, cancel, why, wcap);
        int now = KVFS::GetFileSize(out);
        uint64_t got = now > 0 ? (uint64_t)now : 0;
        if (r == 0 && got > have && got <= total) {
            have = got; fails = 0;
            if (prog) { prog->dl_done = dl_base + have; prog->pct = (uint8_t)(dl_total ? (dl_base + have) * 100 / dl_total : 100); }
            continue;
        }
        if (got > have && got <= total) {   // a cut slice still delivered its first bytes
            have = got;
            if (prog) { prog->dl_done = dl_base + have; prog->pct = (uint8_t)(dl_total ? (dl_base + have) * 100 / dl_total : 100); }
        }
        if (r == -1 || r == -3 || r == 2) { rc = r; break; }
        if (++fails >= 4) { rc = r ? r : 6; break; }
        Scheduler::SleepMs(1000u << (fails - 1));
    }
    if (rc == 0 && have != total) rc = 6;
    return rc;
}

void set_line(StoreNative::Progress* p, const char* a, const char* b = nullptr) {
    if (!p) return;
    sc(p->line, a, sizeof(p->line));
    if (b) sa(p->line, b, sizeof(p->line));
}

// plan
struct PlanPkg { char name[64]; char ver[40]; char q1[32]; uint64_t size, isize; uint8_t repo, fresh; };
struct Plan { PlanPkg* p; int n; };

void plan_free(Plan& pl) { if (pl.p) KernelHeap::Free(pl.p); pl.p = nullptr; pl.n = 0; }

bool plan_load(const char* path, Plan& pl) {
    char* t = slurp(path, nullptr);
    if (!t) return false;
    int lines = 0;
    for (char* c = t; *c; c++) if (*c == '\n') lines++;
    pl.p = (PlanPkg*)KernelHeap::Alloc((uint32_t)((lines + 1) * sizeof(PlanPkg)));
    pl.n = 0;
    if (!pl.p) { KernelHeap::Free(t); return false; }
    for (char* l = t; *l; ) {
        char* f[6]; int nf = 0;
        char* c = l;
        while (*c && *c != '\n' && nf < 6) {
            f[nf++] = c;
            while (*c && *c != ' ' && *c != '\n') c++;
            if (*c == ' ') *c++ = 0;
        }
        while (*c && *c != '\n') c++;
        bool end = !*c; *c = 0;
        if (nf == 6) {
            PlanPkg& q = pl.p[pl.n++];
            sc(q.name, f[0], sizeof(q.name)); sc(q.ver, f[1], sizeof(q.ver)); sc(q.q1, f[3], sizeof(q.q1));
            q.size = sparse(f[2]); q.isize = sparse(f[4]); q.repo = (uint8_t)sparse(f[5]);
            int i = db_find(q.name);
            q.fresh = !(i >= 0 && seq(g_db[i].ver, q.ver));
        }
        if (end) break;
        l = c + 1;
    }
    KernelHeap::Free(t);
    return pl.n > 0;
}

void index_path(char* out, int cap, int repo) {
    sc(out, CACHE, cap); sa(out, repo ? "/APKINDEX-community.tar.gz" : "/APKINDEX-main.tar.gz", cap);
}
void apk_url(char* out, int cap, const PlanPkg& q) {
    sc(out, MIRROR, cap); sa(out, "/", cap); sa(out, BRANCH, cap);
    sa(out, q.repo ? "/community/x86_64/" : "/main/x86_64/", cap);
    sa(out, q.name, cap); sa(out, "-", cap); sa(out, q.ver, cap); sa(out, ".apk", cap);
}
void apk_cache(char* out, int cap, const PlanPkg& q) {
    sc(out, CACHE, cap); sa(out, "/", cap); sa(out, q.name, cap); sa(out, "-", cap); sa(out, q.ver, cap); sa(out, ".apk", cap);
}

int refresh_index(StoreNative::Progress* prog, volatile bool* cancel, char* why, int wcap) {
    for (int r = 0; r < 2; r++) {
        char path[128], url[160];
        index_path(path, sizeof(path), r);
        if (g_index_fresh && KVFS::Exists(path)) continue;
        sc(url, MIRROR, sizeof(url)); sa(url, "/", sizeof(url)); sa(url, BRANCH, sizeof(url));
        sa(url, r ? "/community/x86_64/APKINDEX.tar.gz" : "/main/x86_64/APKINDEX.tar.gz", sizeof(url));
        set_line(prog, "Getting the list of Alpine packages");
        char tmp[140]; sc(tmp, path, sizeof(tmp)); sa(tmp, ".new", sizeof(tmp));
        int rc = fetch(url, tmp, cancel, why, wcap);
        if (rc == 0) { KVFS::Unlink(path); KVFS::Move(tmp, path); }
        else {
            KVFS::Unlink(tmp);
            if (!KVFS::Exists(path)) return rc == -3 ? -3 : -2;   // offline and nothing cached
            log("index fetch failed, using the cached one");
        }
    }
    g_index_fresh = true;
    return 0;
}

int resolve_many(const char* const* pkgs, int npk, Plan& pl, char* why, int wcap) {
    char planp[128]; sc(planp, TRIALS, sizeof(planp)); sa(planp, "/plan.txt", sizeof(planp));
    char i0[128], i1[128]; index_path(i0, sizeof(i0), 0); index_path(i1, sizeof(i1), 1);
    const char* av[140]; int n = 0;
    av[n++] = "kapk"; av[n++] = "resolve"; av[n++] = planp;
    for (int i = 0; kSkip[i] && n < 56; i++) { av[n++] = "-x"; av[n++] = kSkip[i]; }
    av[n++] = i0; av[n++] = i1; av[n++] = "--";
    for (int i = 0; i < npk && n < 138; i++) av[n++] = pkgs[i];
    av[n] = nullptr;
    KVFS::Unlink(planp);
    int rc = run("/usr/bin/kapk", av, nullptr, 0, 120000, nullptr, why, wcap);
    if (rc != 0) return rc;
    return plan_load(planp, pl) ? 0 : -1;
}
int resolve(const char* pkg, Plan& pl, char* why, int wcap) { const char* one[1] = { pkg }; return resolve_many(one, 1, pl, why, wcap); }

// updates found by CheckUpdates: app id -> the index's version of its package
struct Upd { char id[96]; char to[40]; };
Upd g_upd[64];
int g_nupd = 0;

// staging
// trial layer: the fresh packages unpacked, every already-installed package of the
// closure linked in from the root layer, so the trial layer alone is the app's whole
// view (its directories list everything, so caches and schemas compile complete).
void mkparents(const char* path) {
    char d[256]; sc(d, path, sizeof(d));
    int n = sl(d);
    while (n > 0 && d[n - 1] != '/') n--;
    if (n > 1) { d[n - 1] = 0; KVFS::Mkdirs(d); }
}

int link_installed(const char* trial, const char* pkg) {
    char lp[160]; sc(lp, LISTS, sizeof(lp)); sa(lp, "/", sizeof(lp)); sa(lp, pkg, sizeof(lp));
    char* t = slurp(lp, nullptr);
    if (!t) return -1;
    int n = 0, bad = 0;
    for (char* l = t; *l; ) {
        char* nl = l; while (*nl && *nl != '\n') nl++;
        bool end = !*nl; *nl = 0;
        if ((l[0] == 'f' || l[0] == 'l' || l[0] == 'd') && l[1] == ' ') {
            char* rel = l + 2;
            if (l[0] == 'f') cut_size(rel);
            char dst[560], src[560];
            sc(dst, trial, sizeof(dst)); sa(dst, "/", sizeof(dst)); sa(dst, rel, sizeof(dst));
            if (l[0] == 'd') KVFS::Mkdirs(dst);
            else {
                // the trial gets the same tree the first install had: files as a second
                // name of the installed one, links as the same links
                sc(src, LAYER, sizeof(src)); sa(src, "/", sizeof(src)); sa(src, rel, sizeof(src));
                mkparents(dst);
                KVFSStatInfo si;
                if (KVFS::StatInfo(src, &si, true) == KVFS_OK) {
                    int r = si.type == KVFS_SYMLINK ? KVFS::Symlink(dst, si.LinkTarget())
                                                    : KVFS::Link(src, dst, false);
                    if (r == KVFS_OK) n++;
                    else if (r != KVFS_ERR_EXISTS) bad++;
                }
            }
        }
        if (end) break;
        l = nl + 1;
    }
    KernelHeap::Free(t);
    if (bad) { log("could not link every file of ", pkg); logu("  files missing in the trial: ", (uint64_t)bad); }
    return n;
}

// babl loads its avx2/x86-64-v3 extensions when cpuid reports avx2, but the
// kernel does not save ymm state; drop those files from the layer
void strip_babl_avx(const char* trial, const char* lists, const char* pkg) {
    if (!seq(pkg, "babl")) return;
    char lp[220]; sc(lp, lists, sizeof(lp)); sa(lp, "/", sizeof(lp)); sa(lp, pkg, sizeof(lp));
    char* t = slurp(lp, nullptr);
    if (!t) return;
    const int kcap = sl(t) + 2;   // the list only gets shorter
    char* keep = (char*)KernelHeap::Alloc((uint32_t)kcap); int k = 0;
    if (!keep) { KernelHeap::Free(t); return; }
    for (char* l = t; *l; ) {
        char* nl = l; while (*nl && *nl != '\n') nl++;
        bool end = !*nl; char save = *nl; *nl = 0;
        bool drop = false;
        if (l[0] == 'f' && l[1] == ' ') {
            const char* rel = l + 2;
            if (sstarts(rel, "usr/lib/babl-0.1/avx2") || sstarts(rel, "usr/lib/babl-0.1/x86-64-v3")) {
                char fp[300]; sc(fp, trial, sizeof(fp)); sa(fp, "/", sizeof(fp));
                char rf[220]; sc(rf, rel, sizeof(rf)); cut_size(rf);
                sa(fp, rf, sizeof(fp));
                KVFS::Unlink(fp);
                drop = true;
            }
        }
        if (!drop && k + sl(l) + 1 < kcap) {
            for (int j = 0; l[j]; j++) keep[k++] = l[j];
            keep[k++] = '\n';
        }
        *nl = save;
        if (end) break;
        l = nl + 1;
    }
    keep[k] = 0;
    KVFS::WriteFile(lp, keep, (uint32_t)k);
    KernelHeap::Free(keep);
    KernelHeap::Free(t);
}

// fonts: Kurono's own DejaVu faces as an alpine font package would put them, once.
void ensure_fonts() {
    if (KVFS::Exists("/apps/alpine/root/usr/share/fonts/kurono/DejaVuSans.ttf")) return;
    // linked into the kernel, or the FONTS.TAR pack file on the KURONO partition (like firefox)
    const uint8_t* s = _binary_kurono_fonts_start;
    const uint8_t* e = _binary_kurono_fonts_end;
    const uint8_t* d = nullptr; uint32_t len = 0;
    if (KAsset::Linked(s, e)) { d = s; len = (uint32_t)(e - s); }
    else { d = KAsset::Data("FONTS   TAR", s, e); len = d ? KAsset::Size("FONTS   TAR", s, e) : 0; }
    if (!d || !len) { log("no fonts to give the alpine layer"); return; }
    KVFS::Mkdirs("/apps/alpine/root/usr/share/fonts/kurono");
    bool ok = PackageManager::ExtractTar((const char*)d, (int)len, "/apps/alpine/root/usr/share/fonts/kurono");
    KAsset::Release("FONTS   TAR");
    log(ok ? "fonts: DejaVu in the alpine layer" : "fonts: extract failed");
    // the font package list, so the trial layers link the fonts in too
    char* b = (char*)KernelHeap::Alloc(256);
    if (!b) return;
    sc(b, "d usr/share/fonts/kurono\nf usr/share/fonts/kurono/DejaVuSans.ttf 0\nf usr/share/fonts/kurono/DejaVuSerif.ttf 0\nf usr/share/fonts/kurono/DejaVuSansMono.ttf 0\n", 256);
    char lp[160]; sc(lp, LISTS, sizeof(lp)); sa(lp, "/kurono-fonts", sizeof(lp));
    KVFS::WriteFile(lp, b, (uint32_t)sl(b));
    KernelHeap::Free(b);
    db_set("kurono-fonts", "1");
    db_save();
}

// the environment native apps get. L = the layer the process sees as /.
int make_env(const char** env, char bufs[][200], int nb, const char* layer, const char* home, const char* app = nullptr) {
    int n = 0, b = 0;
    auto put = [&](const char* k, const char* v1, const char* v2 = nullptr, const char* v3 = nullptr) {
        if (b >= nb) return;
        sc(bufs[b], k, 200); sa(bufs[b], v1, 200);
        if (v2) sa(bufs[b], v2, 200);
        if (v3) sa(bufs[b], v3, 200);
        env[n++] = bufs[b++];
    };
    put("HOME=", home);
    put("XDG_CONFIG_HOME=", home, "/.config");
    put("XDG_CACHE_HOME=", home, "/.cache");
    put("XDG_DATA_HOME=", home, "/.local/share");
    put("LD_LIBRARY_PATH=", layer, "/usr/lib:", layer);
    sa(bufs[b - 1], "/lib", 200);
    static const char* const fixed[] = {
        "USER=user", "LOGNAME=user", "PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin", "SHELL=/bin/sh",
        "LANG=C.UTF-8", "TERM=xterm-256color",
        "XDG_RUNTIME_DIR=/system/run/user/1000", "WAYLAND_DISPLAY=wayland-0", "XDG_SESSION_TYPE=wayland",
        "XDG_DATA_DIRS=/usr/local/share:/usr/share", "XDG_CONFIG_DIRS=/etc/xdg",
        "DBUS_SESSION_BUS_ADDRESS=unix:path=/system/run/user/1000/bus",
        "GDK_BACKEND=wayland", "QT_QPA_PLATFORM=wayland", "SDL_VIDEODRIVER=wayland", "CLUTTER_BACKEND=wayland",
        "QT_PLUGIN_PATH=/usr/lib/qt5/plugins:/usr/lib/qt6/plugins",
        "MOZ_ENABLE_WAYLAND=1", "ELECTRON_OZONE_PLATFORM_HINT=wayland",
        "NO_AT_BRIDGE=1", "GTK_A11Y=none",
        "XCURSOR_SIZE=24", "XCURSOR_PATH=/usr/share/icons", "XCURSOR_THEME=Adwaita", nullptr
    };
    for (int i = 0; fixed[i]; i++) env[n++] = fixed[i];
    n = GpuEnv::Put(env, n, 47, app);   // the software gl set, or nothing when a gpu serves
    env[n] = nullptr;
    return n;
}

// post-install steps alpine runs as triggers, run here inside the layer's view.
void run_triggers(const char* layer, int profile) {
    static const char* const trig[][4] = {
        { "/usr/bin/glib-compile-schemas", "/usr/share/glib-2.0/schemas", nullptr, nullptr },
        { "/usr/bin/gdk-pixbuf-query-loaders", "--update-cache", nullptr, nullptr },
        { "/usr/bin/gtk-query-immodules-3.0", "--update-cache", nullptr, nullptr },
        { "/usr/bin/update-mime-database", "/usr/share/mime", nullptr, nullptr },
        { "/usr/bin/fc-cache", "-s", nullptr, nullptr },
        { nullptr, nullptr, nullptr, nullptr }
    };
    const char* env[48]; char bufs[8][200];
    make_env(env, bufs, 8, layer, "/system/tmp");
    for (int t = 0; trig[t][0]; t++) {
        char probe[256]; sc(probe, layer, sizeof(probe)); sa(probe, trig[t][0], sizeof(probe));
        if (!KVFS::Exists(probe)) continue;
        if (trig[t][1] && trig[t][1][0] == '/') {   // no schemas or mime types: nothing to compile
            sc(probe, layer, sizeof(probe)); sa(probe, trig[t][1], sizeof(probe));
            if (!KVFS::Exists(probe)) continue;
        }
        // busybox sh execs the alpine program: execve goes through the profile's view
        char cmd[200]; sc(cmd, "exec ", sizeof(cmd)); sa(cmd, trig[t][0], sizeof(cmd));
        for (int a = 1; a < 4 && trig[t][a]; a++) { sa(cmd, " ", sizeof(cmd)); sa(cmd, trig[t][a], sizeof(cmd)); }
        const char* av[] = { "sh", "-c", cmd, nullptr };
        char why[200];
        int rc = run("/usr/bin/busybox", av, env, profile, 60000, nullptr, why, sizeof(why));
        SerialLogger::Log("[store] trigger "); SerialLogger::Log(trig[t][0]);
        SerialLogger::Log(" rc="); SerialLogger::LogDec(rc); SerialLogger::Log("\r\n");
    }
}

// Exec= of a desktop file, field codes removed. false when there is none.
bool desktop_exec(const char* path, char* out, int cap) {
    char* t = slurp(path, nullptr);
    if (!t) return false;
    bool in_entry = false, got = false;
    for (char* l = t; *l && !got; ) {
        char* nl = l; while (*nl && *nl != '\n') nl++;
        bool end = !*nl; *nl = 0;
        if (l[0] == '[') in_entry = sstarts(l, "[Desktop Entry]");
        else if (in_entry && sstarts(l, "Exec=")) {
            int j = 0;
            for (const char* c = l + 5; *c && j < cap - 1; c++) {
                if (*c == '%' && c[1]) { c++; continue; }   // %f %U %i ...
                // no x11 server here: a desktop entry that forces gdk x11 gets wayland
                if (sstarts(c, "GDK_BACKEND=x11") && (c == l + 5 || c[-1] == ' ') && (c[15] == ' ' || c[15] == 0)) {
                    if (j + 19 >= cap) break;   // no room for the longer name
                    sc(out + j, "GDK_BACKEND=wayland", cap - j);
                    j += 19;
                    c += 14;
                    continue;
                }
                out[j++] = *c;
            }
            while (j > 0 && out[j - 1] == ' ') j--;
            out[j] = 0;
            got = j > 0;
        }
        if (end) break;
        l = nl + 1;
    }
    KernelHeap::Free(t);
    return got;
}

// NoDisplay=true / Hidden=true entries are helpers (foot-server), not the app
bool desktop_hidden(const char* path) {
    char* t = slurp(path, nullptr);
    if (!t) return false;
    bool h = false;
    for (char* c = t; *c; c++)
        if ((c == t || c[-1] == '\n') && (sstarts(c, "NoDisplay=true") || sstarts(c, "Hidden=true"))) h = true;
    KernelHeap::Free(t);
    return h;
}

// find the app's desktop file and command in a staged/installed layer. console apps:
// the first program the package installs under usr/bin.
bool find_exec(const char* layer, const char* pkg, const char* desktop_id, bool console,
               char* exec, int ecap, char* desk, int dcap) {
    exec[0] = 0; desk[0] = 0;
    char p[256];
    if (!console && desktop_id && desktop_id[0]) {
        sc(p, layer, sizeof(p)); sa(p, "/usr/share/applications/", sizeof(p)); sa(p, desktop_id, sizeof(p));
        int n = sl(desktop_id);
        if (n < 8 || !seq(desktop_id + n - 8, ".desktop")) sa(p, ".desktop", sizeof(p));
        if (desktop_exec(p, exec, ecap)) { sc(desk, desktop_id, dcap); return true; }
    }
    // the package's own list (staged packages keep theirs under the trial's .lists)
    char lp[200];
    sc(lp, layer, sizeof(lp)); sa(lp, "/.lists/", sizeof(lp)); sa(lp, pkg, sizeof(lp));
    if (!KVFS::Exists(lp)) { sc(lp, LISTS, sizeof(lp)); sa(lp, "/", sizeof(lp)); sa(lp, pkg, sizeof(lp)); }
    char* t = slurp(lp, nullptr);
    if (!t) return false;
    char firstbin[160]; firstbin[0] = 0;
    char cand[200]; cand[0] = 0; char cdesk[96]; cdesk[0] = 0;
    for (char* l = t; *l && !exec[0]; ) {
        char* nl = l; while (*nl && *nl != '\n') nl++;
        bool end = !*nl; *nl = 0;
        if ((l[0] == 'f' || l[0] == 'l') && l[1] == ' ') {
            char* rel = l + 2;
            if (l[0] == 'f') cut_size(rel);
            int n = sl(rel);
            if (!console && sstarts(rel, "usr/share/applications/") && n > 8 && seq(rel + n - 8, ".desktop")) {
                sc(p, layer, sizeof(p)); sa(p, "/", sizeof(p)); sa(p, rel, sizeof(p));
                // the package's own name wins (foot.desktop over foot-server.desktop,
                // org.xfce.mousepad.desktop over its -settings entry), any case
                char own[96]; sc(own, pkg, sizeof(own)); sa(own, ".desktop", sizeof(own));
                int at = sl(rel + 23) - sl(own);
                bool mine = at == 0 || (at > 0 && rel[23 + at - 1] == '.');
                for (int c = 0; mine && own[c]; c++) mine = (rel[23 + at + c] | 32) == (own[c] | 32);
                char ex[200];
                if ((mine || !cand[0]) && desktop_exec(p, ex, sizeof(ex)) && !desktop_hidden(p)) {
                    sc(cand, ex, sizeof(cand)); sc(cdesk, rel + 23, sizeof(cdesk));
                    if (mine) sc(exec, ex, ecap);
                }
            } else if (!firstbin[0] && sstarts(rel, "usr/bin/") && !sstarts(rel + 8, ".")) {
                sc(firstbin, "/", sizeof(firstbin)); sa(firstbin, rel, sizeof(firstbin));
            }
        }
        if (end) break;
        l = nl + 1;
    }
    KernelHeap::Free(t);
    if (!exec[0] && cand[0]) sc(exec, cand, ecap);
    if (cdesk[0]) sc(desk, cdesk, dcap);
    if (!exec[0] && firstbin[0]) {
        sc(exec, firstbin, ecap);
        if (console) sa(exec, " --version", ecap);
    }
    return exec[0] != 0;
}


// This runs for every fresh package before any of them moves in, because a file may move between packages.
void drop_stale(const char* trial, const PlanPkg& q) {
    char old[200]; sc(old, LISTS, sizeof(old)); sa(old, "/", sizeof(old)); sa(old, q.name, sizeof(old));
    char* was = slurp(old, nullptr);
    for (char* l = was; l && *l; ) {
        char* nl = l; while (*nl && *nl != '\n') nl++;
        bool end = !*nl; *nl = 0;
        if ((l[0] == 'f' || l[0] == 'l') && l[1] == ' ') {
            char rel[512]; sc(rel, l + 2, sizeof(rel));
            if (l[0] == 'f') cut_size(rel);
            char src[560]; sc(src, trial, sizeof(src)); sa(src, "/", sizeof(src)); sa(src, rel, sizeof(src));
            KVFSStatInfo si;
            if (KVFS::StatInfo(src, &si, true) != KVFS_OK) {
                char dst[560]; sc(dst, LAYER, sizeof(dst)); sa(dst, "/", sizeof(dst)); sa(dst, rel, sizeof(dst));
                KVFS::Unlink(dst);
            }
        }
        if (end) break;
        l = nl + 1;
    }
    if (was) KernelHeap::Free(was);
}

// move the fresh packages' files from the trial into the root layer
int commit_pkg(const char* trial, const PlanPkg& q) {
    char lp[200]; sc(lp, trial, sizeof(lp)); sa(lp, "/.lists/", sizeof(lp)); sa(lp, q.name, sizeof(lp));
    char* t = slurp(lp, nullptr);
    if (!t) return -1;
    int moved = 0, lost = 0;
    for (char* l = t; *l; ) {
        char* nl = l; while (*nl && *nl != '\n') nl++;
        bool end = !*nl; char save = *nl; *nl = 0;
        if ((l[0] == 'f' || l[0] == 'l' || l[0] == 'd') && l[1] == ' ') {
            char rel[512]; sc(rel, l + 2, sizeof(rel));
            if (l[0] == 'f') cut_size(rel);
            char src[560], dst[560];
            sc(src, trial, sizeof(src)); sa(src, "/", sizeof(src)); sa(src, rel, sizeof(src));
            sc(dst, LAYER, sizeof(dst)); sa(dst, "/", sizeof(dst)); sa(dst, rel, sizeof(dst));
            if (l[0] == 'd') KVFS::Mkdirs(dst);
            else { mkparents(dst); if (KVFS::Move(src, dst) == 0) moved++; else lost++; }
        }
        *nl = save;
        if (end) break;
        l = nl + 1;
    }
    char dl[200]; sc(dl, LISTS, sizeof(dl)); sa(dl, "/", sizeof(dl)); sa(dl, q.name, sizeof(dl));
    KVFS::Unlink(dl);
    KVFS::Move(lp, dl);
    db_set(q.name, q.ver);
    KernelHeap::Free(t);
    if (lost) { logu("commit: files not moved: ", (uint64_t)lost, q.name); return -1; }
    return moved;
}

// every fresh package of a plan into the root layer: stale files first, then the moves.
// <0: a package did not land whole, it leaves the db so the next try fetches it again
int commit_fresh(const char* trial, const PlanPkg* p, int n, StoreNative::Progress* prog = nullptr, int fresh = 0) {
    for (int i = 0; i < n; i++) if (p[i].fresh) drop_stale(trial, p[i]);
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (!p[i].fresh) continue;
        if (commit_pkg(trial, p[i]) < 0) { db_del(p[i].name); db_save(); return -1; }
        k++;
        if (prog) prog->pct = (uint8_t)(fresh ? k * 90 / fresh : 90);
    }
    return 0;
}

// app records
int g_napps = 0;
StoreNative::AppRec g_apps[64];

void app_path(char* out, int cap, const char* id) {
    char k[96]; keyof(id, k, sizeof(k));
    sc(out, APPS, cap); sa(out, "/", cap); sa(out, k, cap); sa(out, ".app", cap);
}
void app_save(const StoreNative::AppRec& a) {
    char b[1024]; b[0] = 0;
    auto kv = [&](const char* k, const char* v) { sa(b, k, sizeof(b)); sa(b, "=", sizeof(b)); sa(b, v, sizeof(b)); sa(b, "\n", sizeof(b)); };
    auto ku = [&](const char* k, uint64_t v) { sa(b, k, sizeof(b)); sa(b, "=", sizeof(b)); sau(b, v, sizeof(b)); sa(b, "\n", sizeof(b)); };
    kv("id", a.id); kv("name", a.name); kv("pkg", a.pkg); kv("version", a.version);
    kv("exec", a.exec); kv("desktop", a.desktop);
    ku("bytes", a.bytes); ku("window_ms", a.window_ms); ku("tried", a.tried_unix);
    ku("verdict", a.verdict); ku("pinned", a.pinned); ku("console", a.console);
    char p[160]; app_path(p, sizeof(p), a.id);
    KVFS::WriteFile(p, b, (uint32_t)sl(b));
}
bool app_parse(const char* path, StoreNative::AppRec& a) {
    char* t = slurp(path, nullptr);
    if (!t) return false;
    for (uint32_t i = 0; i < sizeof(a); i++) ((char*)&a)[i] = 0;
    for (char* l = t; *l; ) {
        char* nl = l; while (*nl && *nl != '\n') nl++;
        bool end = !*nl; *nl = 0;
        char* eq = l; while (*eq && *eq != '=') eq++;
        if (*eq) {
            *eq = 0; const char* v = eq + 1;
            if (seq(l, "id")) sc(a.id, v, sizeof(a.id));
            else if (seq(l, "name")) sc(a.name, v, sizeof(a.name));
            else if (seq(l, "pkg")) sc(a.pkg, v, sizeof(a.pkg));
            else if (seq(l, "version")) sc(a.version, v, sizeof(a.version));
            else if (seq(l, "exec")) sc(a.exec, v, sizeof(a.exec));
            else if (seq(l, "desktop")) sc(a.desktop, v, sizeof(a.desktop));
            else if (seq(l, "bytes")) a.bytes = sparse(v);
            else if (seq(l, "window_ms")) a.window_ms = (uint32_t)sparse(v);
            else if (seq(l, "tried")) a.tried_unix = (uint32_t)sparse(v);
            else if (seq(l, "verdict")) a.verdict = (uint8_t)sparse(v);
            else if (seq(l, "pinned")) a.pinned = (uint8_t)sparse(v);
            else if (seq(l, "console")) a.console = (uint8_t)sparse(v);
        }
        if (end) break;
        l = nl + 1;
    }
    KernelHeap::Free(t);
    return a.id[0] != 0;
}
void apps_load() {
    g_napps = 0;
    KVFSEntry* kids = (KVFSEntry*)KernelHeap::Alloc(sizeof(KVFSEntry) * 192);
    if (!kids) return;
    int n = KVFS::ListNode(APPS, 0, kids, 192, nullptr, nullptr, nullptr);
    for (int i = 0; i < n && g_napps < 64; i++) {
        char p[200]; sc(p, APPS, sizeof(p)); sa(p, "/", sizeof(p)); sa(p, kids[i].name, sizeof(p));
        if (app_parse(p, g_apps[g_napps])) g_napps++;
    }
    KernelHeap::Free(kids);
}

// the closure each installed app needs: kept next to its record for removal
void closure_path(char* out, int cap, const char* id) {
    app_path(out, cap, id); sa(out, ".pkgs", cap);
}

// the store's worker and the graphics pack's worker share one layer, package list and cache:
// one change at a time, or the pack removes a file the app beside it just started to need.
// the same task may come back in (an install that removes, the boot tests).
volatile uint64_t g_op_owner;       // the task itself: kernel processes share one pid
int g_op_depth;
struct OpGate {
    bool ok = false;
    OpGate(StoreNative::Progress* prog, volatile bool* cancel) {
        const uint64_t me = (uint64_t)(uintptr_t)Scheduler::GetCurrentProcess() | 1u;
        if (__atomic_load_n(&g_op_owner, __ATOMIC_ACQUIRE) == me) { g_op_depth++; ok = true; return; }
        for (;;) {
            uint64_t none = 0;
            if (__atomic_compare_exchange_n(&g_op_owner, &none, me, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) break;
            set_line(prog, "Waiting for another install to finish");
            if (cancel && *cancel) return;
            Scheduler::SleepMs(100);
        }
        g_op_depth = 1; ok = true;
    }
    ~OpGate() { if (ok && --g_op_depth == 0) __atomic_store_n(&g_op_owner, 0ull, __ATOMIC_RELEASE); }
    OpGate(const OpGate&) = delete;
    OpGate& operator=(const OpGate&) = delete;
};

// packs: a named package set in the same layer (gfx_pack)
void pack_path(char* out, int cap, const char* id, const char* suffix) {
    char k[64]; keyof(id, k, sizeof(k));
    sc(out, PACKS, cap); sa(out, "/", cap); sa(out, k, cap); sa(out, suffix, cap);
}
bool closure_has(const char* text, const char* pkg) {
    if (!text || !pkg) return false;
    int n = sl(pkg);
    for (const char* c = text; *c; ) {
        if ((c == text || c[-1] == '\n') && sstarts(c, pkg) && (c[n] == '\n' || c[n] == 0)) return true;
        while (*c && *c != '\n') c++;
        if (*c) c++;
    }
    return false;
}
bool needed_elsewhere(const char* pkg, const char* except_app, const char* except_pack) {
    for (int i = 0; i < g_napps; i++) {
        if (except_app && seq(g_apps[i].id, except_app)) continue;
        char op[200]; closure_path(op, sizeof(op), g_apps[i].id);
        char* t = slurp(op, nullptr);
        bool hit = closure_has(t, pkg);
        if (t) KernelHeap::Free(t);
        if (hit) return true;
    }
    KVFSEntry* kids = (KVFSEntry*)KernelHeap::Alloc(sizeof(KVFSEntry) * 16);
    if (!kids) return false;
    int n = KVFS::ListNode(PACKS, 0, kids, 16, nullptr, nullptr, nullptr);
    for (int i = 0; i < n; i++) {
        const char* nm = kids[i].name;
        int nl = sl(nm);
        if (nl < 6 || !seq(nm + nl - 5, ".pkgs")) continue;
        char id[72]; int k = 0;
        for (; k < nl - 5 && k < (int)sizeof(id) - 1; k++) id[k] = nm[k];
        id[k] = 0;
        if (except_pack && seq(id, except_pack)) continue;
        char pp[200]; sc(pp, PACKS, sizeof(pp)); sa(pp, "/", sizeof(pp)); sa(pp, nm, sizeof(pp));
        char* t = slurp(pp, nullptr);
        bool hit = closure_has(t, pkg);
        if (t) KernelHeap::Free(t);
        if (hit) { KernelHeap::Free(kids); return true; }
    }
    KernelHeap::Free(kids);
    return false;
}
void remove_pkg_files(const char* pkg) {
    char lp[200]; sc(lp, LISTS, sizeof(lp)); sa(lp, "/", sizeof(lp)); sa(lp, pkg, sizeof(lp));
    char* t = slurp(lp, nullptr);
    for (char* f = t; f && *f; ) {
        char* fn = f; while (*fn && *fn != '\n') fn++;
        bool fe = !*fn; *fn = 0;
        if ((f[0] == 'f' || f[0] == 'l') && f[1] == ' ') {
            char* rel = f + 2;
            if (f[0] == 'f') cut_size(rel);
            char p[560]; sc(p, LAYER, sizeof(p)); sa(p, "/", sizeof(p)); sa(p, rel, sizeof(p));
            KVFS::Unlink(p);
        }
        if (fe) break;
        f = fn + 1;
    }
    if (t) KernelHeap::Free(t);
    KVFS::Unlink(lp);
    db_del(pkg);
}

}  // namespace

// StoreStorage
namespace StoreStorage {
const char* Root() { return ROOT; }
uint64_t DiskFreeBytes() {
    uint64_t f = KFS::FreeBytes();
    return f;
}
uint64_t RamFreeBytes() {
    uint64_t f = PMM::GetFreeMemory();
    const uint64_t keep = 256ull << 20;   // what the desktop needs to stay usable
    return f > keep ? f - keep : 0;
}
uint64_t FreeBytes() {
    uint64_t r = RamFreeBytes();
    uint64_t total = 0, free = 0; bool journal = false, ro = false;
    if (storage_info_data(&total, &free, &journal, &ro) && total > 0)
        return free < r ? free : r;
    uint64_t d = DiskFreeBytes();
    if (!KFS::IsMounted()) return r;
    return d < r ? d : r;
}
// what the installed Alpine apps take: the installed size of the packages each brought (KVFS::DiskUsage
// read 0 for the layer: it counts only a directory's own blocks)
uint64_t AppsBytes() {
    uint64_t t = 0;
    for (int i = 0; i < g_napps; i++) t += g_apps[i].bytes;   // each app counts the packages it brought
    return t;
}
const char* Backing() { return KFS::IsMounted() ? "kfs" : "ram"; }
}

// StoreNative
namespace StoreNative {

const char* Branch() { return BRANCH; }
const char* Mirror() { return MIRROR; }

const char* WhyText(uint8_t why) {
    switch (why) {
        case W_OK:        return "It worked on Kurono.";
        case W_NO_WINDOW: return "No window came up in 20 seconds.";
        case W_CRASHED:   return "It crashed during its trial.";
        case W_EXITED:    return "It closed before a window came up.";
        case W_ENOSYS:    return "It needs a part of the system Kurono doesn't have yet.";
        case W_NO_START:  return "It didn't start on Kurono.";
        case W_HUNG:      return "It stopped responding during its trial.";
        case W_SIGNATURE: return "A package did not match Alpine's signature. Nothing was installed.";
        case W_NETWORK:   return "Kurono couldn't reach Alpine's servers.";
        case W_NO_SPACE:  return "There isn't enough free space on Kurono.";
        case W_NOT_FOUND: return "Alpine doesn't have this package.";
        case W_UNSUPPORTED: return "This app needs Qt WebEngine, which Kurono doesn't support yet.";
        case W_CANCELLED: return "Cancelled.";
        default:          return "Something went wrong while installing.";
    }
}

void Init() {
    static volatile int done = 0;       // 1 while the first caller loads the lists: the second waits for them
    int none = 0;
    if (!__atomic_compare_exchange_n(&done, &none, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&done, __ATOMIC_ACQUIRE) != 2) Scheduler::SleepMs(5);
        return;
    }
    if (cmd_value("kurono.store.mirror=", g_mirror, sizeof(g_mirror))) { MIRROR = g_mirror; log("mirror: ", MIRROR); }
    KVFS::Mkdirs(LAYER); KVFS::Mkdirs(LISTS); KVFS::Mkdirs(APPS); KVFS::Mkdirs(PACKS); KVFS::Mkdirs(CACHE); KVFS::Mkdirs(TRIALS);
    db_load();
    apps_load();
    const char* layers[] = { LAYER, nullptr };
    g_native_profile = AppSandbox::Create(layers, nullptr, false);
    logu("native: packages in the alpine layer ", (uint64_t)g_ndb);
    __atomic_store_n(&done, 2, __ATOMIC_RELEASE);
}

int Count() { return g_napps; }
bool Get(int i, AppRec* out) { if (i < 0 || i >= g_napps) return false; *out = g_apps[i]; return true; }
bool Find(const char* id, AppRec* out) {
    for (int i = 0; i < g_napps; i++) if (seq(g_apps[i].id, id)) { if (out) *out = g_apps[i]; return true; }
    return false;
}

uint8_t Remembered(const char* id, const char* version, char* reason, int rcap) {
    if (reason && rcap) reason[0] = 0;
    char* t = slurp(VERD, nullptr);
    if (!t) return V_NONE;
    uint8_t v = V_NONE;
    for (char* l = t; *l; ) {
        char* nl = l; while (*nl && *nl != '\n') nl++;
        bool end = !*nl; *nl = 0;
        char* f[5]; int nf = 0; char* c = l;
        while (*c && nf < 5) { f[nf++] = c; if (nf == 5) break; while (*c && *c != ' ') c++; if (*c) *c++ = 0; }
        if (nf >= 3 && seq(f[0], id) && (!version || seq(f[1], version))) {
            v = (uint8_t)sparse(f[2]);
            if (reason && nf == 5) sc(reason, f[4], rcap);
        }
        if (end) break;
        l = nl + 1;
    }
    KernelHeap::Free(t);
    return v;
}

void Remember(const char* id, const char* version, uint8_t verdict, uint32_t window_ms, const char* reason) {
    char line[300]; line[0] = 0;
    sa(line, id, sizeof(line)); sa(line, " ", sizeof(line)); sa(line, version && version[0] ? version : "-", sizeof(line));
    sa(line, " ", sizeof(line)); sau(line, verdict, sizeof(line)); sa(line, " ", sizeof(line)); sau(line, window_ms, sizeof(line));
    sa(line, " ", sizeof(line)); sa(line, reason ? reason : "", sizeof(line)); sa(line, "\n", sizeof(line));
    for (char* c = line; *c && c[1]; c++) if (*c == '\n') *c = ' ';
    KVFS::AppendFile(VERD, line, (uint32_t)sl(line));
}

bool UpdateFor(const char* id, char* to, int cap) {
    if (to && cap) to[0] = 0;
    for (int i = 0; i < g_nupd; i++) if (seq(g_upd[i].id, id)) { if (to) sc(to, g_upd[i].to, cap); return true; }
    return false;
}

int CheckUpdates(volatile bool* cancel) {
    Init();
    OpGate gate(nullptr, cancel);
    if (!gate.ok) return -1;
    if (!g_napps) { g_nupd = 0; return 0; }
    Progress dummy; for (uint32_t k = 0; k < sizeof(dummy); k++) ((char*)&dummy)[k] = 0;
    char why[200];
    g_index_fresh = false;              // the newest index (the cached one when offline)
    if (refresh_index(&dummy, cancel, why, sizeof(why))) return -1;
    const char* pk[64] = {}; int n = 0;
    for (int i = 0; i < g_napps && n < 64; i++) pk[n++] = g_apps[i].pkg;
    int nu = 0;
    auto take = [&](const Plan& pl, int i) {
        for (int k = 0; k < pl.n; k++) {
            if (!seq(pl.p[k].name, g_apps[i].pkg)) continue;
            if (!seq(pl.p[k].ver, g_apps[i].version) && nu < 64) {
                sc(g_upd[nu].id, g_apps[i].id, sizeof(g_upd[nu].id));
                sc(g_upd[nu].to, pl.p[k].ver, sizeof(g_upd[nu].to));
                nu++;
            }
            break;
        }
    };
    Plan pl = { nullptr, 0 };
    if (resolve_many(pk, n, pl, why, sizeof(why)) == 0) {
        for (int i = 0; i < n; i++) take(pl, i);
        plan_free(pl);
    } else {   // alpine dropped one package: ask app by app, the others still count
        log("update check, app by app: ", why);
        int asked = 0;
        for (int i = 0; i < n; i++) {
            if (cancel && *cancel) return -1;
            if (resolve(pk[i], pl, why, sizeof(why)) != 0) continue;
            asked++;
            take(pl, i);
            plan_free(pl);
        }
        if (n && !asked) return -1;
    }
    g_nupd = nu;
    char m[16]; m[0] = 0; sau(m, (uint64_t)nu, sizeof(m));
    log("update check: native apps with a newer version ", m);
    return nu;
}

// a new directory of the user's under /tmp, or false
static bool make_trial_home(char* out, int cap) {
    for (int go = 0; go < 4; go++) {
        uint8_t r[16];
        if (LinuxSyscall::GetRandomBytes(r, sizeof(r)) != (int64_t)sizeof(r)) return false;
        char hex[33];
        for (int i = 0; i < 16; i++) { hex[i * 2] = "0123456789abcdef"[r[i] >> 4]; hex[i * 2 + 1] = "0123456789abcdef"[r[i] & 15]; }
        hex[32] = 0;
        sc(out, "/tmp/.trial-", cap); sa(out, hex, cap);
        KVFSStatInfo si;
        if (KVFS::StatInfo(out, &si, true) == KVFS_OK || KVFS::Mkdir(out, 0700) != KVFS_OK) continue;
        if (KVFS::StatInfo(out, &si, true) == KVFS_OK && si.type == KVFS_DIR && KVFS::Chown(out, 1000, 1000) == KVFS_OK) return true;
        KVFS::Rmdir(out);
    }
    return false;
}

int Install(const Options& o, Progress* prog, TrialResult* res, volatile bool* cancel) {
    Init();
    Progress dummy; if (!prog) prog = &dummy;
    TrialResult rdummy; if (!res) res = &rdummy;
    for (uint32_t i = 0; i < sizeof(*res); i++) ((char*)res)[i] = 0;
    for (int i = 0; i < 4; i++) res->enosys[i] = -1;
    res->exit_code = -1;
    prog->why = W_OK; prog->pct = 0; prog->dl_done = prog->dl_total = 0; prog->window_ms = 0; prog->exit_code = -1;
    char why[240];
    auto failw = [&](uint8_t w, const char* d) { prog->step = S_FAILED; prog->why = w; set_line(prog, WhyText(w)); if (d) sc(prog->detail, d, sizeof(prog->detail)); log("install failed: ", d ? d : WhyText(w)); return -(int)w; };

    // 1. the index
    OpGate gate(prog, cancel);
    if (!gate.ok) return failw(W_CANCELLED, nullptr);
    prog->step = S_INDEX;
    int rc = refresh_index(prog, cancel, why, sizeof(why));
    if (rc == -3) return failw(W_CANCELLED, nullptr);
    if (rc) return failw(W_NETWORK, why);

    // 2. what to fetch
    prog->step = S_RESOLVE; set_line(prog, "Working out what it needs");
    Plan pl = { nullptr, 0 };
    rc = resolve(o.pkg, pl, why, sizeof(why));
    if (!rc) {
        // qt apps need their wayland platform plugin, not a package dependency
        bool q5 = false, q6 = false, h5 = false, h6 = false;
        for (int i = 0; i < pl.n; i++) {
            if (sstarts(pl.p[i].name, "qt5-qtbase")) q5 = true;
            if (sstarts(pl.p[i].name, "qt6-qtbase")) q6 = true;
            if (seq(pl.p[i].name, "qt5-qtwayland")) h5 = true;
            if (seq(pl.p[i].name, "qt6-qtwayland")) h6 = true;
        }
        if ((q5 && !h5) || (q6 && !h6)) {
            const char* req[3]; int nr = 0;
            req[nr++] = o.pkg;
            if (q5 && !h5) req[nr++] = "qt5-qtwayland";
            if (q6 && !h6) req[nr++] = "qt6-qtwayland";
            plan_free(pl);
            rc = resolve_many(req, nr, pl, why, sizeof(why));
        }
    }
    if (rc) { plan_free(pl); return failw(rc == 1 ? W_NOT_FOUND : W_INTERNAL, why); }
    // Qt WebEngine needs its sandbox, which Kurono does not support: say so instead of trying
    for (int i = 0; i < pl.n; i++) {
        if (sstarts(pl.p[i].name, "qt5-qtwebengine") || sstarts(pl.p[i].name, "qt6-qtwebengine")) {
            plan_free(pl);
            return failw(W_UNSUPPORTED, nullptr);
        }
    }
    uint64_t need = 0, dl = 0; int fresh = 0;
    char version[40]; version[0] = 0;
    for (int i = 0; i < pl.n; i++) {
        if (seq(pl.p[i].name, o.pkg)) sc(version, pl.p[i].ver, sizeof(version));
        if (pl.p[i].fresh) { fresh++; need += pl.p[i].isize; dl += pl.p[i].size; }
    }
    prog->npkgs = (uint32_t)pl.n; prog->npkgs_new = (uint32_t)fresh;
    prog->need_bytes = need; prog->dl_total = dl;
    // 2x: the trial layer holds it once, the move into root is a rename, the apk cache adds dl
    if (need + dl > StoreStorage::FreeBytes()) { plan_free(pl); return failw(W_NO_SPACE, nullptr); }

    // the trial layer
    char trial[96]; sc(trial, TRIALS, sizeof(trial)); sa(trial, "/t", sizeof(trial)); sau(trial, Timer::GetRealMs64() % 100000, sizeof(trial));
    VfsWalk::RmTree(trial);
    char lists[128]; sc(lists, trial, sizeof(lists)); sa(lists, "/.lists", sizeof(lists));
    KVFS::Mkdirs(lists);
    char thome[64]; thome[0] = 0;   // the trial's home once it is made
    auto cleanup = [&](bool keep_cache) {
        VfsWalk::RmTree(trial);
        if (thome[0]) VfsWalk::RmTree(thome);
        if (!keep_cache)
            for (int i = 0; i < pl.n; i++) if (pl.p[i].fresh) { char c[200]; apk_cache(c, sizeof(c), pl.p[i]); KVFS::Unlink(c); }
        plan_free(pl);
    };

    // 3. download (cached packages are kept on failure so a retry resumes)
    prog->step = S_DOWNLOAD;
    uint64_t got = 0;
    for (int i = 0; i < pl.n; i++) {
        if (!pl.p[i].fresh) continue;
        if (cancel && *cancel) { cleanup(true); return failw(W_CANCELLED, nullptr); }
        char url[300], out[200];
        apk_url(url, sizeof(url), pl.p[i]); apk_cache(out, sizeof(out), pl.p[i]);
        char ln[120]; sc(ln, "Downloading ", sizeof(ln)); sa(ln, pl.p[i].name, sizeof(ln));
        set_line(prog, ln);
        rc = fetch_pkg(url, out, pl.p[i].size, got, dl, prog, cancel, why, sizeof(why));
        if (rc) { cleanup(true); return failw(rc == -3 ? W_CANCELLED : W_NETWORK, why); }
        got += pl.p[i].size;
        prog->dl_done = got;
        prog->pct = (uint8_t)(dl ? got * 100 / dl : 100);
    }

    // 4. check + unpack (kapk verifies each package against the signed index first)
    prog->step = S_CHECK; prog->pct = 0;
    int k = 0;
    for (int i = 0; i < pl.n; i++) {
        if (cancel && *cancel) { cleanup(false); return failw(W_CANCELLED, nullptr); }
        if (!pl.p[i].fresh) { link_installed(trial, pl.p[i].name); continue; }
        char in[200], lst[200];
        apk_cache(in, sizeof(in), pl.p[i]);
        sc(lst, lists, sizeof(lst)); sa(lst, "/", sizeof(lst)); sa(lst, pl.p[i].name, sizeof(lst));
        char ln[120]; sc(ln, "Checking ", sizeof(ln)); sa(ln, pl.p[i].name, sizeof(ln)); set_line(prog, ln);
        const char* av[] = { "kapk", "unpack", in, pl.p[i].q1, trial, lst, nullptr };
        rc = run("/usr/bin/kapk", av, nullptr, 0, 300000, cancel, why, sizeof(why));
        if (rc == 1) { cleanup(false); return failw(W_SIGNATURE, why); }
        if (rc) {
            cleanup(false);
            bool full = false;          // the files of installed apps live in ram
            for (int c = 0; why[c]; c++) if (sstarts(why + c, "No space left")) full = true;
            return failw(rc == -3 ? W_CANCELLED : full ? W_NO_SPACE : W_INTERNAL, why);
        }
        KVFS::Unlink(in);
        strip_babl_avx(trial, lists, pl.p[i].name);
        k++;
        prog->pct = (uint8_t)(fresh ? k * 100 / fresh : 100);
    }
    ensure_fonts();
    link_installed(trial, "kurono-fonts");

    // the app's command
    char exec[200], desk[96];
    if (!find_exec(trial, o.pkg, o.desktop_id, o.console, exec, sizeof(exec), desk, sizeof(desk))) {
        cleanup(false);
        return failw(W_NO_START, "the package has no program or desktop entry");
    }

    // 5. the trial
    uint8_t verdict = V_KURONO;
    if (!o.skip_trial) {
        prog->step = S_TRY; prog->pct = 0; prog->trial_s = 0;
        set_line(prog, "Trying it on Kurono");
        // the home lies in /tmp: the app runs as the user, like an installed launch, and a
        // write below /apps asks for an administrator (gtk makes ~/.config before it opens
        // a window). a new random name each time; one that is there already is not used
        char home[64];
        if (!make_trial_home(home, sizeof(home))) { cleanup(false); return failw(W_INTERNAL, "no home for the trial"); }
        sc(thome, home, sizeof(thome));
        const char* layers[] = { trial, nullptr };
        // the triggers (schemas, loader caches) in their own sealed profile, so the
        // trial's evidence is the app's alone
        int tprof = AppSandbox::Create(layers, home, true);
        if (tprof > 0) { run_triggers(trial, tprof); kill_profile(tprof); AppSandbox::Release(tprof); }
        int prof = AppSandbox::Create(layers, home, true);
        if (prof < 0) { cleanup(false); return failw(W_INTERNAL, "no free app profile"); }
        const char* env[48]; char bufs[8][200];
        make_env(env, bufs, 8, trial, home);
        char cmd[260]; sc(cmd, "exec ", sizeof(cmd)); sa(cmd, exec, sizeof(cmd));
        const char* av[] = { "sh", "-c", cmd, nullptr };
        Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/busybox", "sh");
        uint32_t limit = o.trial_ms ? o.trial_ms : 20000;
        if (o.console) limit = 5000;
        DetachedHandle h;
        bool started = false;
        if (p) {
            AppSandbox::Bind(p, prof);
            LinuxSyscall::ClearConsoleOutput();
            started = Userspace::SpawnDetached(p, av, env, 1000, 1000, &h) == 0;
            if (!started) { AppSandbox::TakeSpawn(p); Scheduler::DestroyProcess(p); }
        }
        log("trial: ", exec);
        uint64_t t0 = Timer::GetRealMs64();
        const uint32_t kill_ms = trial_kill_ms();
        bool leader_dead = false, cut = false;
        const AppSandbox::Profile* pf = AppSandbox::Get(prof);
        while (started) {
            uint64_t el = Timer::GetRealMs64() - t0;
            prog->trial_s = (uint8_t)(el / 1000);
            prog->pct = (uint8_t)(el * 100 / limit > 100 ? 100 : el * 100 / limit);
            if (pf->window_ms && !prog->window_ms) prog->window_ms = (uint32_t)(pf->window_ms - t0);
            prog->faults = pf->faults;
            if (cancel && *cancel) { cut = true; break; }
            if (pf->faults) break;
            if (!Userspace::DetachedAlive(h)) { leader_dead = true; break; }
            if (el >= limit) break;
            // a window that has stayed up for 10 s is enough (or killms for the repro)
            if (pf->window_ms && Timer::GetRealMs64() - pf->window_ms >= kill_ms) break;
            Scheduler::SleepMs(100);
        }
        if (started && leader_dead && !h.exit_known) { h.exit_code = p->exit_code; h.exit_known = true; }
        int code = started ? (h.exit_known ? h.exit_code : -1) : -1;
        // the evidence, then end everything the trial started
        res->window_ms = pf->window_ms ? (uint32_t)(pf->window_ms > t0 ? pf->window_ms - t0 : 1) : 0;
        res->faults = pf->faults;
        for (int i = 0; i < 4; i++) res->enosys[i] = pf->enosys_nr[i];
        char out[160]; int on = LinuxSyscall::ReadConsoleOutput(out, sizeof(out) - 1); out[on > 0 ? on : 0] = 0;
        if (started) {
            kill_profile(prof);
            int rc2 = Userspace::ReapDetached(h);
            if (leader_dead) code = rc2;
            for (int w = 0; w < 30 && profile_alive(prof); w++) { kill_profile(prof); Scheduler::SleepMs(100); }
        }
        AppSandbox::Release(prof);
        res->exit_code = leader_dead ? code : -1;
        prog->exit_code = res->exit_code;
        if (cut) { cleanup(false); return failw(W_CANCELLED, nullptr); }
        uint8_t w = W_OK;
        if (!started) w = W_NO_START;
        else if (res->faults) w = W_CRASHED;
        else if (o.console) w = (leader_dead && (code == 0 || out[0])) ? W_OK : (leader_dead ? W_EXITED : W_HUNG);
        else if (!res->window_ms) w = leader_dead ? (res->enosys[0] >= 0 ? W_ENOSYS : W_EXITED)
                                                  : (res->enosys[0] >= 0 ? W_ENOSYS : W_NO_WINDOW);
        else if (leader_dead && code != 0) w = W_EXITED;
        res->why = w;
        res->verdict = (w == W_OK) ? V_KURONO : V_LINUX;
        sc(res->reason, WhyText(w), sizeof(res->reason));
        char det[160]; det[0] = 0;
        sa(det, "window_ms=", sizeof(det)); sau(det, res->window_ms, sizeof(det));
        sa(det, " faults=", sizeof(det)); sau(det, res->faults, sizeof(det));
        sa(det, " exit=", sizeof(det)); if (res->exit_code < 0) sa(det, "-", sizeof(det)); else sau(det, (uint64_t)res->exit_code, sizeof(det));
        sa(det, " enosys=", sizeof(det));
        for (int i = 0; i < 4 && res->enosys[i] >= 0; i++) { sau(det, (uint64_t)res->enosys[i], sizeof(det)); sa(det, ",", sizeof(det)); }
        sc(prog->detail, det, sizeof(prog->detail));
        log("trial verdict ", det);
        if (g_fail_trial) { res->verdict = V_LINUX; sc(res->reason, "failed on purpose by the test", sizeof(res->reason)); }
        Remember(o.id, version, res->verdict, res->window_ms, res->reason);
        prog->why = w;
        verdict = res->verdict;
        if (verdict != V_KURONO && !o.force_kurono) { cleanup(false); prog->step = S_DONE; return 1; }
    }

    // 6. install: the fresh packages move into the root layer
    prog->step = S_INSTALL; prog->pct = 0; set_line(prog, "Installing on Kurono");
    if (commit_fresh(trial, pl.p, pl.n, prog, fresh) < 0) {   // half a package is not installed
        cleanup(false);
        return failw(W_NO_SPACE, "some files could not be saved");
    }
    db_save();
    run_triggers(LAYER, g_native_profile);
    // the closure, for removal later
    {
        uint32_t cap = (uint32_t)pl.n * 66 + 8;
        char* b = (char*)KernelHeap::Alloc(cap);
        if (b) {
            b[0] = 0;
            for (int i = 0; i < pl.n; i++) { sa(b, pl.p[i].name, (int)cap); sa(b, "\n", (int)cap); }
            char cp[200]; closure_path(cp, sizeof(cp), o.id);
            KVFS::WriteFile(cp, b, (uint32_t)sl(b));
            KernelHeap::Free(b);
        }
    }
    AppRec a; for (uint32_t i = 0; i < sizeof(a); i++) ((char*)&a)[i] = 0;
    sc(a.id, o.id, sizeof(a.id)); sc(a.name, o.name ? o.name : o.pkg, sizeof(a.name)); sc(a.pkg, o.pkg, sizeof(a.pkg));
    sc(a.version, version, sizeof(a.version)); sc(a.exec, exec, sizeof(a.exec)); sc(a.desktop, desk, sizeof(a.desktop));
    a.bytes = need; a.window_ms = res->window_ms; a.tried_unix = unix_now();
    for (int i = 0; i < g_napps; i++)   // an update that brought no new package keeps the old numbers
        if (seq(g_apps[i].id, o.id)) { if (!a.bytes) a.bytes = g_apps[i].bytes; if (!a.window_ms) a.window_ms = g_apps[i].window_ms; }
    for (int i = 0; i < g_nupd; i++)    // it is on the newest version now
        if (seq(g_upd[i].id, o.id)) { g_upd[i] = g_upd[--g_nupd]; break; }
    a.verdict = V_KURONO; a.pinned = o.force_kurono ? 1 : 0; a.console = o.console ? 1 : 0;
    app_save(a);
    cleanup(false);
    apps_load();
    prog->pct = 100; prog->step = S_DONE;
    set_line(prog, "Installed on Kurono");
    log("installed natively: ", o.pkg);
    return 0;
}

int Remove(const char* id, Progress* prog) {
    Init();
    OpGate gate(prog, nullptr);
    AppRec a;
    if (!Find(id, &a)) return -1;
    if (prog) { prog->step = S_INSTALL; set_line(prog, "Removing"); }
    // packages no other native app and no pack needs
    char cp[200]; closure_path(cp, sizeof(cp), id);
    char* mine = slurp(cp, nullptr);
    int removed = 0;
    for (char* l = mine; l && *l; ) {
        char* nl = l; while (*nl && *nl != '\n') nl++;
        bool end = !*nl; *nl = 0;
        if (*l && !needed_elsewhere(l, id, nullptr)) { remove_pkg_files(l); removed++; }
        if (end) break;
        l = nl + 1;
    }
    if (mine) KernelHeap::Free(mine);
    db_save();
    char ap[160]; app_path(ap, sizeof(ap), id);
    KVFS::Unlink(ap); KVFS::Unlink(cp);
    apps_load();
    if (prog) { prog->step = S_DONE; prog->pct = 100; set_line(prog, "Removed"); }
    logu("removed packages: ", (uint64_t)removed);
    return 0;
}

int PackInstall(const char* id, const char* const* roots, int nroots, Progress* prog, volatile bool* cancel) {
    Init();
    Progress dummy; if (!prog) prog = &dummy;
    prog->why = W_OK; prog->step = S_INDEX; prog->pct = 0;
    prog->dl_done = prog->dl_total = 0; prog->need_bytes = 0;
    prog->npkgs = prog->npkgs_new = 0; prog->line[0] = 0; prog->detail[0] = 0;
    char why[240];
    auto failw = [&](uint8_t w, const char* d) {
        prog->step = S_FAILED; prog->why = w; set_line(prog, WhyText(w));
        if (d) sc(prog->detail, d, sizeof(prog->detail));
        log("pack failed: ", d ? d : WhyText(w));
        return -(int)w;
    };
    OpGate gate(prog, cancel);
    if (!gate.ok) return failw(W_CANCELLED, nullptr);
    int rc = refresh_index(prog, cancel, why, sizeof(why));
    if (rc == -3) return failw(W_CANCELLED, nullptr);
    if (rc) return failw(W_NETWORK, why);
    prog->step = S_RESOLVE; set_line(prog, "Working out what it needs");
    Plan pl = { nullptr, 0 };
    rc = resolve_many(roots, nroots, pl, why, sizeof(why));
    if (rc) { plan_free(pl); return failw(rc == 1 ? W_NOT_FOUND : W_INTERNAL, why); }
    uint64_t need = 0, dl = 0, total_installed = 0; int fresh = 0;
    char version[40]; version[0] = 0;
    for (int i = 0; i < pl.n; i++) {
        total_installed += pl.p[i].isize;
        if (seq(pl.p[i].name, "mesa")) sc(version, pl.p[i].ver, sizeof(version));
        if (pl.p[i].fresh) { fresh++; need += pl.p[i].isize; dl += pl.p[i].size; }
    }
    if (!version[0]) for (int i = 0; i < pl.n && nroots > 0; i++) if (seq(pl.p[i].name, roots[0])) sc(version, pl.p[i].ver, sizeof(version));
    if (!version[0] && pl.n) sc(version, pl.p[0].ver, sizeof(version));
    prog->npkgs = (uint32_t)pl.n; prog->npkgs_new = (uint32_t)fresh;
    prog->need_bytes = need; prog->dl_total = dl;
    if (need + dl > StoreStorage::FreeBytes()) { plan_free(pl); return failw(W_NO_SPACE, nullptr); }
    char stage[96]; sc(stage, TRIALS, sizeof(stage)); sa(stage, "/p", sizeof(stage)); sau(stage, Timer::GetRealMs64() % 100000, sizeof(stage));
    VfsWalk::RmTree(stage);
    char lists[128]; sc(lists, stage, sizeof(lists)); sa(lists, "/.lists", sizeof(lists));
    KVFS::Mkdirs(lists);
    auto cleanup = [&](bool keep_cache) {
        VfsWalk::RmTree(stage);
        if (!keep_cache)
            for (int i = 0; i < pl.n; i++) if (pl.p[i].fresh) { char c[200]; apk_cache(c, sizeof(c), pl.p[i]); KVFS::Unlink(c); }
        plan_free(pl);
    };
    prog->step = S_DOWNLOAD;
    uint64_t got = 0;
    for (int i = 0; i < pl.n; i++) {
        if (!pl.p[i].fresh) continue;
        if (cancel && *cancel) { cleanup(true); return failw(W_CANCELLED, nullptr); }
        char url[300], out[200];
        apk_url(url, sizeof(url), pl.p[i]); apk_cache(out, sizeof(out), pl.p[i]);
        char ln[120]; sc(ln, "Downloading ", sizeof(ln)); sa(ln, pl.p[i].name, sizeof(ln));
        set_line(prog, ln);
        rc = fetch_pkg(url, out, pl.p[i].size, got, dl, prog, cancel, why, sizeof(why));
        if (rc) { cleanup(true); return failw(rc == -3 ? W_CANCELLED : W_NETWORK, why); }
        got += pl.p[i].size; prog->dl_done = got;
        prog->pct = (uint8_t)(dl ? got * 100 / dl : 100);
    }
    prog->step = S_CHECK; prog->pct = 0;
    int k = 0;
    for (int i = 0; i < pl.n; i++) {
        if (cancel && *cancel) { cleanup(true); return failw(W_CANCELLED, nullptr); }
        if (!pl.p[i].fresh) continue;
        char in[200], lst[200];
        apk_cache(in, sizeof(in), pl.p[i]);
        sc(lst, lists, sizeof(lst)); sa(lst, "/", sizeof(lst)); sa(lst, pl.p[i].name, sizeof(lst));
        char ln[120]; sc(ln, "Checking ", sizeof(ln)); sa(ln, pl.p[i].name, sizeof(ln)); set_line(prog, ln);
        const char* av[] = { "kapk", "unpack", in, pl.p[i].q1, stage, lst, nullptr };
        rc = run("/usr/bin/kapk", av, nullptr, 0, 300000, cancel, why, sizeof(why));
        if (rc == 1) { cleanup(false); return failw(W_SIGNATURE, why); }
        if (rc) {
            cleanup(true);
            bool full = false;
            for (int c = 0; why[c]; c++) if (sstarts(why + c, "No space left")) full = true;
            return failw(rc == -3 ? W_CANCELLED : full ? W_NO_SPACE : W_INTERNAL, why);
        }
        KVFS::Unlink(in);
        k++;
        prog->pct = (uint8_t)(fresh ? k * 100 / fresh : 100);
    }
    prog->step = S_INSTALL; prog->pct = 0; set_line(prog, "Installing graphics support");
    if (commit_fresh(stage, pl.p, pl.n, prog, fresh) < 0) {   // half a package is not installed
        cleanup(false);
        return failw(W_NO_SPACE, "some files could not be saved");
    }
    db_save();
    {
        uint32_t cap = (uint32_t)pl.n * 66 + 8;
        char* b = (char*)KernelHeap::Alloc(cap);
        if (b) {
            b[0] = 0;
            for (int i = 0; i < pl.n; i++) { sa(b, pl.p[i].name, (int)cap); sa(b, "\n", (int)cap); }
            char cp[200]; pack_path(cp, sizeof(cp), id, ".pkgs");
            KVFS::WriteFile(cp, b, (uint32_t)sl(b));
            KernelHeap::Free(b);
        }
    }
    {
        char b[160]; b[0] = 0;
        sa(b, "version=", sizeof(b)); sa(b, version, sizeof(b));
        sa(b, "\nbytes=", sizeof(b)); sau(b, total_installed, sizeof(b));
        sa(b, "\n", sizeof(b));
        char sp[200], tmp[210]; pack_path(sp, sizeof(sp), id, ".state");
        sc(tmp, sp, sizeof(tmp)); sa(tmp, ".new", sizeof(tmp));
        KVFS::WriteFile(tmp, b, (uint32_t)sl(b));
        KVFS::Unlink(sp);
        KVFS::Move(tmp, sp);
    }
    cleanup(false);
    prog->pct = 100; prog->step = S_DONE; set_line(prog, "Installed");
    log("pack installed: ", id);
    return 0;
}

int PackRemove(const char* id, Progress* prog) {
    Init();
    OpGate gate(prog, nullptr);
    if (prog) { prog->step = S_INSTALL; set_line(prog, "Removing"); }
    char sp[200]; pack_path(sp, sizeof(sp), id, ".state");
    if (!KVFS::Exists(sp)) {
        if (prog) { prog->step = S_FAILED; prog->why = W_NOT_FOUND; set_line(prog, "Not installed"); }
        return -1;
    }
    KVFS::Unlink(sp);   // switch the pack off before its files go
    char cp[200]; pack_path(cp, sizeof(cp), id, ".pkgs");
    char* mine = slurp(cp, nullptr);
    int removed = 0;
    for (char* l = mine; l && *l; ) {
        char* nl = l; while (*nl && *nl != '\n') nl++;
        bool end = !*nl; *nl = 0;
        if (*l && !needed_elsewhere(l, nullptr, id)) { remove_pkg_files(l); removed++; }
        if (end) break;
        l = nl + 1;
    }
    if (mine) KernelHeap::Free(mine);
    db_save();
    KVFS::Unlink(cp);
    if (prog) { prog->step = S_DONE; prog->pct = 100; set_line(prog, "Removed"); }
    logu("pack removed packages: ", (uint64_t)removed);
    return 0;
}

bool PackState(const char* id, char* version, int vcap, uint64_t* bytes) {
    if (version && vcap) version[0] = 0;
    if (bytes) *bytes = 0;
    char sp[200]; pack_path(sp, sizeof(sp), id, ".state");
    char* t = slurp(sp, nullptr);
    if (!t) return false;
    for (char* l = t; *l; ) {
        char* nl = l; while (*nl && *nl != '\n') nl++;
        bool end = !*nl; *nl = 0;
        if (sstarts(l, "version=")) { if (version && vcap) sc(version, l + 8, vcap); }
        else if (sstarts(l, "bytes=")) { if (bytes) *bytes = sparse(l + 6); }
        if (end) break;
        l = nl + 1;
    }
    bool ok = version ? version[0] != 0 : true;
    KernelHeap::Free(t);
    return ok;
}

int Launch(const char* id) {
    Init();
    AppRec a;
    if (!Find(id, &a)) return -1;
    if (g_native_profile <= 0) return -2;
    const char* env[48]; char bufs[8][200];
    make_env(env, bufs, 8, LAYER, "/home/user", id);
    char cmd[260]; sc(cmd, "exec ", sizeof(cmd)); sa(cmd, a.exec, sizeof(cmd));
    if (a.console) {   // a command-line program opens in Kurono's terminal: just run it here
        int n = sl(cmd); if (n > 10 && seq(cmd + n - 10, " --version")) cmd[n - 10] = 0;
    }
    const char* av[] = { "sh", "-c", cmd, nullptr };
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/busybox", "sh");
    if (!p) return -3;
    AppSandbox::Bind(p, g_native_profile);
    DetachedHandle h;
    if (Userspace::SpawnDetached(p, av, env, 1000, 1000, &h) < 0) { AppSandbox::TakeSpawn(p); Scheduler::DestroyProcess(p); return -4; }
    log("launched ", a.exec);
    return (int)h.lpid;
}

// kurono.storetest=native-keep:PKG installs and leaves it installed; native-open:PKG starts
// an installed one, after a restart. both: open, close, open again.
static void open_twice(const char* pkg) {
    bool ok = true;
    for (int n = 0; n < 2; n++) {
        int pid = Launch(pkg);
        Scheduler::SleepMs(20000);
        bool alive = pid > 0 && profile_alive(g_native_profile);
        SerialLogger::Log("[storetest] native open "); SerialLogger::LogDec(n + 1);
        SerialLogger::Log(alive ? " running\r\n" : " not running\r\n");
        ok = ok && alive;
        if (n == 0 || !alive) { kill_profile(g_native_profile); Scheduler::SleepMs(3000); }
    }
    SerialLogger::Log(ok ? "[storetest] native PASS\r\n" : "[storetest] native FAIL it did not stay open\r\n");
}

void BootTest(const char* pkg, bool console) {
    if (!pkg || !pkg[0]) pkg = "foot";
    Init();
    log("native test: ", pkg);
    Options o = {};
    o.id = pkg; o.name = pkg; o.pkg = pkg; o.desktop_id = nullptr; o.console = console;
    static Progress pr; TrialResult tr;
    int rc = Install(o, &pr, &tr, nullptr);
    SerialLogger::Log("[storetest] native install rc="); SerialLogger::LogDec(rc);
    SerialLogger::Log(" step="); SerialLogger::LogDec(pr.step);
    SerialLogger::Log(" why="); SerialLogger::LogDec(pr.why);
    SerialLogger::Log(" "); SerialLogger::Log(pr.detail);
    SerialLogger::Log("\r\n");
    bool inst = Find(pkg, nullptr);
    if (rc == 0 && inst) {
        int pid = console ? 1 : Launch(pkg);   // a console app opens in the Terminal: nothing to launch here
        SerialLogger::Log("[storetest] native launch pid="); SerialLogger::LogDec(pid); SerialLogger::Log("\r\n");
        // kurono.storetest.keep=N: leave the window up N seconds for the rig's pictures and
        // input, then open the app again for half as long
        char kv[16];
        uint32_t keep = cmd_value("kurono.storetest.keep=", kv, sizeof(kv)) ? (uint32_t)sparse(kv) : 0;
        if (keep && !console) {
            logu("test: keep s=", keep);
            Scheduler::SleepMs(keep * 1000u);
            logu("test: left running after keep ", (uint64_t)profile_alive(g_native_profile));
            kill_profile(g_native_profile);
            Scheduler::SleepMs(2000);
            logu("test: reopen pid=", (uint64_t)Launch(pkg));
            Scheduler::SleepMs(keep * 500u);
            logu("test: reopened, running ", (uint64_t)profile_alive(g_native_profile));
        } else Scheduler::SleepMs(8000);
        kill_profile(g_native_profile);
        Scheduler::SleepMs(1000);
        // updates: none right after the install; then pretend the installed version is
        // old, the check must find the index's one, and the update (trial again) restores it
        int u0 = CheckUpdates(nullptr);
        char real[40]; real[0] = 0;
        for (int i = 0; i < g_napps; i++) if (seq(g_apps[i].id, pkg)) { sc(real, g_apps[i].version, sizeof(real)); sc(g_apps[i].version, "0-r0", sizeof(g_apps[i].version)); }
        int u1 = CheckUpdates(nullptr);
        char to[40]; bool has = UpdateFor(pkg, to, sizeof(to));
        char fb[8];
        g_fail_trial = cmd_value("kurono.storetest.failupdate=", fb, sizeof(fb)) && fb[0] == '1';
        const bool forced = g_fail_trial;
        int urc = Install(o, &pr, &tr, nullptr);
        g_fail_trial = false;
        if (forced) {
            for (int i = 0; i < g_napps; i++) if (seq(g_apps[i].id, pkg)) sc(g_apps[i].version, real, sizeof(g_apps[i].version));
            AppRec kept; bool have = Find(pkg, &kept);
            int again = have ? Launch(pkg) : -1;
            Scheduler::SleepMs(8000);
            bool alive = again > 0 && profile_alive(g_native_profile);
            SerialLogger::Log("[storetest] failed update rc="); SerialLogger::LogDec(urc);
            SerialLogger::Log(" kept="); SerialLogger::LogDec(have);
            SerialLogger::Log(" runs="); SerialLogger::LogDec(alive);
            kill_profile(g_native_profile);
            Remove(pkg, nullptr);
            SerialLogger::Log(urc != 0 && alive ? "\r\n[storetest] native PASS\r\n" : "\r\n[storetest] native FAIL failed update\r\n");
            return;
        }
        AppRec after; bool f2 = Find(pkg, &after);
        bool upd_ok = u0 == 0 && u1 == 1 && has && seq(to, real) && urc == 0 && f2 && seq(after.version, real);
        SerialLogger::Log("[storetest] native update u0="); SerialLogger::LogDec(u0);
        SerialLogger::Log(" u1="); SerialLogger::LogDec(u1);
        SerialLogger::Log(" to="); SerialLogger::Log(to);
        SerialLogger::Log(" rc="); SerialLogger::LogDec(urc);
        SerialLogger::Log(" now="); SerialLogger::Log(f2 ? after.version : "-");
        SerialLogger::Log(upd_ok ? " ok\r\n" : " BAD\r\n");
        Remove(pkg, nullptr);
        bool gone = !Find(pkg, nullptr);
        SerialLogger::Log(gone && pid > 0 && upd_ok ? "[storetest] native PASS\r\n" : "[storetest] native FAIL remove/launch/update\r\n");
    } else if (rc == 1) {
        // the app never showed its window: a clean refusal, but the app does not work
        SerialLogger::Log("[storetest] native FAIL (the trial failed: ");
        SerialLogger::Log(tr.reason); SerialLogger::Log(")\r\n");
    } else {
        SerialLogger::Log("[storetest] native FAIL\r\n");
    }
}

char g_test[64];
void SetBootTest(const char* spec) { sc(g_test, spec, sizeof(g_test)); }
bool BootTestPending() { return sstarts(g_test, "native") || seq(g_test, "all"); }
void BootTestEntry() {
    char line[96];
    uint64_t t0 = Timer::GetRealMs64();
    while (!LinuxGet::Online(line, sizeof(line))) {
        if (Timer::GetRealMs64() - t0 > 180000) { SerialLogger::Log("[storetest] native FAIL no network\r\n"); for (;;) Scheduler::SleepMs(60000); }
        Scheduler::SleepMs(500);
    }
    Scheduler::SleepMs(3000);
    bool cli = sstarts(g_test, "nativecli");          // kurono.storetest=nativecli:jq: the console rule
    const char* colon = g_test; while (*colon && *colon != ':') colon++;
    const char* pkg = *colon ? colon + 1 : (cli ? "jq" : "foot");
    if (sstarts(g_test, "native-open:")) {
        Init();
        if (Find(pkg, nullptr)) open_twice(pkg);
        else SerialLogger::Log("[storetest] native FAIL it is not installed any more\r\n");
    } else if (sstarts(g_test, "native-keep:")) {
        Init();
        Options o = {};
        o.id = pkg; o.name = pkg; o.pkg = pkg;
        static Progress pr; static TrialResult tr;
        int rc = Install(o, &pr, &tr, nullptr);
        SerialLogger::Log("[storetest] native install rc="); SerialLogger::LogDec(rc); SerialLogger::Log("\r\n");
        if (rc == 0 && Find(pkg, nullptr)) open_twice(pkg);
        else { SerialLogger::Log("[storetest] native FAIL (the trial failed: "); SerialLogger::Log(tr.reason); SerialLogger::Log(")\r\n"); }
    } else BootTest(pkg, cli);
    for (;;) Scheduler::SleepMs(60000);
}

}  // namespace StoreNative
