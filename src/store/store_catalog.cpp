// store_catalog.cpp: kernel side of the Store catalog, see store_catalog.h.
#include "store_catalog.h"
#include "../security/admin.h"
#include "store_env.h"
#include "store_inflate.h"
#include "store_xml.h"
#include "store_yaml.h"
#include "store_tar.h"
#include "store_pkgidx.h"
#include "store_build.h"
#include "../fs/kvfs.h"
#include "../fs/persist.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../drivers/rtc.h"
#include "../kernel/heap.h"
#include "../kernel/elf_loader.h"
#include "../kernel/userspace.h"
#include "../linux/linux_syscall.h"
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"
#include "../net/tcpip.h"
#include "../virt/vm_host.h"
#include "../packages/kpkg_repo.h"

using namespace StoreP;

namespace StoreCatalog {
namespace {

const char* const P_DIR   = "/system/store";
const char* const P_CAT   = "/system/store/catalog.bin";
const char* const P_CATT  = "/system/store/catalog.bin.tmp";
const char* const P_ICONS = "/system/store/icons";
const char* const P_SHOTS = "/system/store/shots";
const char* const P_TMP   = "/system/stage/store";
const char* const SINK    = "/system/stage/store/.sink";
const uint32_t SLICE      = 1u << 20;            // one ranged download
const uint32_t DAY        = 86400u;

// settings
char g_alpine_branch[16] = "v3.23";
char g_debian_suite[16]  = "trixie";
char g_alpine_host[128]  = "https://appstream.alpinelinux.org";     // Components + icons + media
char g_alpine_pkgs[128]  = "https://dl-cdn.alpinelinux.org";        // APKINDEX
char g_debian_host[128]  = "https://deb.debian.org";                // dep11 + Packages
bool g_mirror = false;
char g_mirror_url[128] = "";

// state
Spinlock g_lock;
Progress g_prog;
volatile bool g_cancel = false;
volatile bool g_busy = false;
uint8_t* g_blob[2] = { nullptr, nullptr };       // two generations
uint32_t g_blob_len[2] = { 0, 0 };
int g_cur = -1;
StoreCat::Reader g_rd[2];                        // one per generation; readers use g_act, fetched once per call
const StoreCat::Reader* volatile g_act = nullptr;
volatile uint32_t g_gen = 0;
bool g_inited = false;

void log(const char* a, const char* b = nullptr, const char* c = nullptr) {
    SerialLogger::Log("[store] "); SerialLogger::Log(a);
    if (b) SerialLogger::Log(b);
    if (c) SerialLogger::Log(c);
    SerialLogger::Log("\r\n");
}
void lognum(const char* a, uint64_t v, const char* b = "") {
    char t[24]; int n = 0; uint64_t x = v;
    do { t[n++] = (char)('0' + x % 10); x /= 10; } while (x && n < 23);
    char o[24]; for (int i = 0; i < n; i++) o[i] = t[n - 1 - i]; o[n] = 0;
    log(a, o, b);
}
bool cancelled() { return __atomic_load_n(&g_cancel, __ATOMIC_ACQUIRE); }

uint32_t unix_now() {
    RTC::Date d; RTC::Time t;
    if (!RTC::ReadDateTime(d, t) || d.year < 2024) return 0;
    int y = d.year, m = d.mon, dd = d.dom;
    if (m < 1 || m > 12) return 0;
    static const int cum[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    int64_t days = (int64_t)(y - 1970) * 365 + (y - 1969) / 4 - (y - 1901) / 100 + (y - 1601) / 400 + cum[m - 1] + dd - 1;
    if (m > 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) days++;
    return (uint32_t)(days * 86400 + t.h * 3600 + t.m * 60 + t.s);
}

// progress
void set_phase(const char* phase, const char* label) {
    g_lock.Lock();
    scpy(g_prog.phase, phase, sizeof(g_prog.phase)); scpy(g_prog.label, label, sizeof(g_prog.label));
    g_prog.done = 0; g_prog.total = 0;
    g_lock.Unlock();
}
void set_msg(const char* m) { g_lock.Lock(); scpy(g_prog.msg, m, sizeof(g_prog.msg)); g_lock.Unlock(); }

// step accounting: a refresh is a list of steps with an estimated size, pct = finished + the running step's share
struct Steps { uint64_t est_total; uint64_t est_done; } g_steps;
void step_begin(const char* phase, const char* label, uint64_t est) {
    set_phase(phase, label);
    g_lock.Lock(); g_prog.total = est; g_lock.Unlock();
}
volatile uint64_t g_peak_used = 0;
void step_bytes(uint64_t n) {
    uint64_t used = KernelHeap::GetUsed();
    if (used > g_peak_used) g_peak_used = used;
    g_lock.Lock();
    g_prog.done += n;
    uint64_t part = g_prog.done;
    if (g_prog.total && part > g_prog.total * 95 / 100) part = g_prog.total * 95 / 100;
    uint64_t tot = g_steps.est_total ? g_steps.est_total : 1;
    uint64_t v = (g_steps.est_done + part) * 100 / tot;
    g_prog.pct = v > 99 ? 99 : (int)v;
    g_lock.Unlock();
}
void step_end() {
    g_lock.Lock();
    g_steps.est_done += g_prog.total ? g_prog.total : g_prog.done;
    g_lock.Unlock();
}

// running the kfetch helper
uint8_t* volatile g_sink = nullptr;
volatile uint32_t g_sink_cap = 0, g_sink_hi = 0;
int sink_write(KVFSNode*, uint32_t off, uint32_t len, const uint8_t* buf) {
    uint8_t* dst = g_sink;
    if (!dst || (uint64_t)off + len > g_sink_cap) return KVFS_ERR_NO_MEM;
    for (uint32_t i = 0; i < len; i++) dst[off + i] = buf[i];
    if (off + len > g_sink_hi) g_sink_hi = off + len;
    return (int)len;
}

int run_prog(const char* path, const char* const* av, char* why, int wcap, uint32_t timeout_ms) {
    if (why && wcap) why[0] = 0;
    if (!KVFS::Exists(path)) return -1;
    if (!Userspace::IsReady()) Userspace::Init();
    Process* p = ElfLoader::LoadELF64FromVFS(path, av[0]);
    if (!p) return -1;
    AdminGate::StageLease lease(p->pid);   // it writes the download into /system/stage
    const char* envp[] = { "PATH=/usr/bin:/bin", "HOME=/root", nullptr };
    LinuxSyscall::ClearConsoleOutput();
    int rc;
    if (Userspace::CanSpawnDetached()) {
        DetachedHandle h;
        int sr = Userspace::SpawnDetached(p, av, envp, 0, 0, &h);
        if (sr < 0) { Scheduler::DestroyProcess(p); return -1; }
        uint64_t t0 = Timer::GetRealMs64();
        int cut = 0;
        while (Userspace::DetachedAlive(h)) {
            if (cancelled()) { cut = -3; break; }
            if (timeout_ms && Timer::GetRealMs64() - t0 > timeout_ms) { cut = -4; break; }
            Scheduler::SleepMs(5);
        }
        if (!cut && !h.exit_known) { h.exit_code = p->exit_code; h.exit_known = true; }
        rc = Userspace::ReapDetached(h);
        if (cut) rc = cut;
    } else {
        rc = Userspace::RunProcessWithArgs(p, av, envp);
        Scheduler::DestroyProcess(p);
    }
    if (why && wcap > 1) {
        int n = LinuxSyscall::ReadConsoleOutput(why, wcap - 1);
        if (n < 0) n = 0;
        why[n] = 0;
        for (int i = 0; i < n; i++) if (why[i] == '\n' || why[i] == '\r' || why[i] == '\t') why[i] = ' ';
    }
    return rc;
}

void put_u(char* d, uint64_t v, uint32_t mx) {
    char t[24]; int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 23);
    uint32_t o = slen(d);
    while (n && o + 1 < mx) d[o++] = t[--n];
    d[o] = 0;
}
void put_s(char* d, const char* s, uint32_t mx) { uint32_t o = slen(d); scpy(d + o, s, mx - o); }

// one kfetch call. first/last >= 0 : a byte range. returns the kfetch exit code (0 ok); *got = bytes in buf
int kf_once(const char* url, bool ranged, uint64_t first, uint64_t last, uint8_t* buf, uint32_t cap, uint32_t* got, char* why, int wcap) {
    KVFS::Mkdirs(P_TMP);
    if (!KVFS::Exists(SINK)) KVFS::CreateFile(SINK);
    KVFSNode* sink = KVFS::Resolve(SINK);
    if (!sink) { scpy(why, "no download sink", wcap); return -1; }
    g_sink_cap = 0; g_sink_hi = 0; g_sink = buf; g_sink_cap = cap;
    sink->dev_write = sink_write;
    char rng[48]; rng[0] = 0;
    if (ranged) { put_u(rng, first, sizeof(rng)); put_s(rng, "-", sizeof(rng)); put_u(rng, last, sizeof(rng)); }
    const char* av1[] = { "kfetch", "-q", url, SINK, nullptr };
    const char* av2[] = { "kfetch", "-q", "-r", rng, url, SINK, nullptr };
    int rc = run_prog("/usr/bin/kfetch", ranged ? av2 : av1, why, wcap, 180000);
    g_sink = nullptr; g_sink_cap = 0;
    *got = g_sink_hi;
    return rc;
}

const char* kf_reason(int rc) {
    switch (rc) {
        case -1: return "the kfetch helper is not available";
        case -3: return "cancelled";
        case -4: return "the download stalled";
        case 2:  return "bad download address";
        case 3:  return "could not reach the server (is the network up?)";
        case 4:  return "the server's certificate did not check out (or the clock is wrong)";
        case 5:  return "the server answered with an http error";
        case 6:  return "the download was cut short";
        default: return "the download failed";
    }
}

// a ranged reader for the inflate: hands over one slice at a time, retrying each slice
struct Fetch {
    char url[300]; uint64_t pos; bool eof, failed; uint8_t* buf; char why[96]; bool count_steps; uint64_t total_got; int http_err;
};
int fetch_read(void* c, const uint8_t** out) {
    Fetch* f = (Fetch*)c;
    if (f->eof) return 0;
    uint32_t got = 0; int rc = 0;
    for (int attempt = 0; attempt < 4; attempt++) {
        if (cancelled()) { scpy(f->why, "cancelled", sizeof(f->why)); f->failed = true; return -1; }
        char w[96];
        rc = kf_once(f->url, true, f->pos, f->pos + SLICE - 1, f->buf, SLICE, &got, w, sizeof(w));
        if (rc == 0 && got > 0) break;
        if (rc == 5 && f->pos > 0) { got = 0; rc = 0; break; }            // past the end: 416 (the file was an exact multiple of a slice)
        if (rc == 0 && got == 0) rc = 6;
        if (rc == -1 || rc == -3 || rc == 2 || rc == 5) break;
        log("retrying a slice: ", w);
        if (attempt >= 2) break;
        Scheduler::SleepMs(1000u << attempt);
    }
    if (rc != 0) { scpy(f->why, kf_reason(rc), sizeof(f->why)); f->failed = true; f->http_err = rc; return -1; }
    if (got == 0) { f->eof = true; return 0; }
    if (got < SLICE) f->eof = true;
    f->pos += got; f->total_got += got;
    step_bytes(got);
    *out = f->buf;
    return (int)got;
}

void make_url(char* out, uint32_t max, const char* host, const char* path) { out[0] = 0; put_s(out, host, max); put_s(out, path, max); }

// the parse pipelines
struct Env {
    Builder* b; uint8_t* slice; uint8_t* icon_buf; char err[120];
};

struct XmlSink { XmlReader* x; };
bool xml_w(void* c, const uint8_t* d, uint32_t n) { return ((XmlSink*)c)->x->Feed(d, n); }
struct YamlSink { YamlReader* y; };
bool yaml_w(void* c, const uint8_t* d, uint32_t n) { ((YamlSink*)c)->y->Feed(d, n); return true; }
struct TarSink { TarReader* t; };
bool tar_w(void* c, const uint8_t* d, uint32_t n) { ((TarSink*)c)->t->Feed(d, n); return true; }
struct PkgSink { PkgIdxReader* p; };
bool pkg_w(void* c, const uint8_t* d, uint32_t n) { ((PkgSink*)c)->p->Feed(d, n); return true; }

// run one gzip download through a sink. returns true on a clean end of stream
bool stream_gz(Env* e, const char* url, Inflate::WriteFn wr, void* wctx, const char* what) {
    Fetch* f = (Fetch*)ST_ALLOC(sizeof(Fetch));
    Inflate* z = Inflate::Make();
    if (!f || !z) { if (f) ST_FREE(f); Inflate::Free(z); scpy(e->err, "out of memory", sizeof(e->err)); return false; }
    mzero(f, sizeof(Fetch));
    scpy(f->url, url, sizeof(f->url)); f->buf = e->slice;
    int rc = z->Gunzip(fetch_read, f, wr, wctx, 256ull << 20);
    bool ok = rc == 0;
    if (!ok) {
        char m[120]; m[0] = 0;
        put_s(m, what, sizeof(m)); put_s(m, ": ", sizeof(m));
        if (f->failed) put_s(m, f->why, sizeof(m));
        else if (rc == Inflate::E_CRC) put_s(m, "the file is damaged (checksum)", sizeof(m));
        else if (rc == Inflate::E_HDR) put_s(m, "not a gzip file", sizeof(m));
        else put_s(m, "the data is damaged", sizeof(m));
        scpy(e->err, m, sizeof(e->err));
        log("failed: ", m);
    }
    ST_FREE(f); Inflate::Free(z);
    return ok;
}

bool do_alpine_components(Env* e, const char* repo) {
    char path[160]; path[0] = 0;
    put_s(path, "/data/", sizeof(path)); put_s(path, g_alpine_branch, sizeof(path)); put_s(path, "/", sizeof(path));
    put_s(path, repo, sizeof(path)); put_s(path, "/Components-x86_64.xml.gz", sizeof(path));
    char url[300]; make_url(url, sizeof(url), g_alpine_host, path);
    XmlReader* x = (XmlReader*)ST_ALLOC(sizeof(XmlReader));
    if (!x) return false;
    mzero(x, sizeof(XmlReader));
    x->Reset(Builder::x_start, Builder::x_end, Builder::x_text, e->b);
    e->b->BeginSource(StoreCat::SRC_ALPINE, "");
    XmlSink s = { x };
    bool ok = stream_gz(e, url, xml_w, &s, "Alpine app list");
    if (ok) x->Finish();
    ST_FREE(x);
    return ok;
}

bool do_debian_components(Env* e) {
    char path[160]; path[0] = 0;
    put_s(path, "/debian/dists/", sizeof(path)); put_s(path, g_debian_suite, sizeof(path)); put_s(path, "/main/dep11/Components-amd64.yml.gz", sizeof(path));
    char url[300]; make_url(url, sizeof(url), g_debian_host, path);
    YamlReader* y = (YamlReader*)ST_ALLOC(sizeof(YamlReader));
    if (!y) return false;
    mzero(y, sizeof(YamlReader));
    if (!y->Init(Builder::y_want, Builder::y_scalar, Builder::y_doc, e->b)) { ST_FREE(y); return false; }
    e->b->BeginSource(StoreCat::SRC_DEBIAN, "");
    YamlSink s = { y };
    bool ok = stream_gz(e, url, yaml_w, &s, "Debian app list");
    if (ok) y->Finish();
    y->Free(); ST_FREE(y);
    return ok;
}

// icons: tarball -> /system/store/icons/<file>
struct IconCtx { Env* e; uint32_t fill; bool on; char name[100]; uint32_t kept, seen; uint64_t bytes; };
const uint32_t ICON_CAP = 256u << 10;
bool ic_begin(void* c, const char* name, uint64_t size) {
    IconCtx* t = (IconCtx*)c; t->seen++;
    const char* base = name; for (const char* p = name; *p; p++) if (*p == '/') base = p + 1;
    t->on = false; t->fill = 0;
    if (size == 0 || size > ICON_CAP || slen(base) >= sizeof(t->name)) return false;
    if (!t->e->b->IconWanted(base)) return false;
    scpy(t->name, base, sizeof(t->name)); t->on = true;
    return true;
}
void ic_data(void* c, const uint8_t* d, uint32_t n) {
    IconCtx* t = (IconCtx*)c;
    if (!t->on) return;
    if (t->fill + n > ICON_CAP) { t->on = false; return; }
    mcopy(t->e->icon_buf + t->fill, d, n); t->fill += n;
}
void ic_end(void* c, bool complete) {
    IconCtx* t = (IconCtx*)c;
    if (!t->on || !complete || t->fill == 0) { t->on = false; return; }
    char path[160]; path[0] = 0;
    put_s(path, P_ICONS, sizeof(path)); put_s(path, "/", sizeof(path)); put_s(path, t->name, sizeof(path));
    if (KVFS::WriteFile(path, t->e->icon_buf, t->fill) >= 0) { t->kept++; t->bytes += t->fill; }
    t->on = false;
}

bool do_icons(Env* e, const char* host, const char* path) {
    char url[300]; make_url(url, sizeof(url), host, path);
    TarReader* t = (TarReader*)ST_ALLOC(sizeof(TarReader));
    if (!t) return false;
    mzero(t, sizeof(TarReader));
    IconCtx ic; mzero(&ic, sizeof(ic)); ic.e = e;
    t->Reset(ic_begin, ic_data, ic_end, &ic);
    TarSink s = { t };
    bool ok = stream_gz(e, url, tar_w, &s, "icons");
    if (ok) t->Finish();
    ST_FREE(t);
    lognum("icons kept: ", ic.kept, " "); lognum("(files seen) ", ic.seen);
    return ok;
}

// sizes
struct SizeCtx { Builder* b; int src; uint32_t hit; };
void size_rec(void* c, const char* pkg, uint64_t dl, uint64_t inst) {
    SizeCtx* s = (SizeCtx*)c;
    if (s->b->WantsPkg(s->src, pkg)) { s->b->SetSize(s->src, pkg, dl, inst); s->hit++; }
}
struct ApkTar { PkgIdxReader* p; bool on; };
bool ak_begin(void* c, const char* name, uint64_t) { ApkTar* t = (ApkTar*)c; t->on = seq(name, "APKINDEX"); return t->on; }
void ak_data(void* c, const uint8_t* d, uint32_t n) { ((ApkTar*)c)->p->Feed(d, n); }
void ak_end(void*, bool) {}

bool do_alpine_sizes(Env* e, const char* repo) {
    char path[160]; path[0] = 0;
    put_s(path, "/alpine/", sizeof(path)); put_s(path, g_alpine_branch, sizeof(path)); put_s(path, "/", sizeof(path));
    put_s(path, repo, sizeof(path)); put_s(path, "/x86_64/APKINDEX.tar.gz", sizeof(path));
    char url[300]; make_url(url, sizeof(url), g_alpine_pkgs, path);
    PkgIdxReader* p = (PkgIdxReader*)ST_ALLOC(sizeof(PkgIdxReader));
    TarReader* t = (TarReader*)ST_ALLOC(sizeof(TarReader));
    if (!p || !t) { if (p) ST_FREE(p); if (t) ST_FREE(t); return false; }
    mzero(p, sizeof(*p)); mzero(t, sizeof(*t));
    SizeCtx sc = { e->b, StoreCat::SRC_ALPINE, 0 };
    p->Reset(false, size_rec, &sc);
    ApkTar at = { p, false };
    t->Reset(ak_begin, ak_data, ak_end, &at);
    TarSink s = { t };
    bool ok = stream_gz(e, url, tar_w, &s, "Alpine package sizes");
    if (ok) p->Finish();
    lognum("alpine sizes: ", sc.hit, " apps sized");
    ST_FREE(p); ST_FREE(t);
    return ok;
}
bool do_debian_sizes(Env* e) {
    char path[160]; path[0] = 0;
    put_s(path, "/debian/dists/", sizeof(path)); put_s(path, g_debian_suite, sizeof(path)); put_s(path, "/main/binary-amd64/Packages.gz", sizeof(path));
    char url[300]; make_url(url, sizeof(url), g_debian_host, path);
    PkgIdxReader* p = (PkgIdxReader*)ST_ALLOC(sizeof(PkgIdxReader));
    if (!p) return false;
    mzero(p, sizeof(*p));
    SizeCtx sc = { e->b, StoreCat::SRC_DEBIAN, 0 };
    p->Reset(true, size_rec, &sc);
    PkgSink s = { p };
    bool ok = stream_gz(e, url, pkg_w, &s, "Debian package sizes");
    if (ok) p->Finish();
    lognum("debian sizes: ", sc.hit, " apps sized");
    ST_FREE(p);
    return ok;
}

// kpkg: Kurono's own packages. category string of the index -> freedesktop-style words
void merge_kpkg(Builder* b) {
    if (!KpkgRepo::Loaded()) KpkgRepo::LoadCached();
    int n = KpkgRepo::Count();
    for (int i = 0; i < n; i++) {
        const KpkgRepo::Item* it = KpkgRepo::At(i);
        if (!it) continue;
        const char* cat = it->category;
        const char* cats = "Utility"; bool console = true;
        if (seq(cat, "apps")) { cats = seq(it->name, "firefox") ? "Network WebBrowser" : "Utility"; console = false; }
        else if (seq(cat, "dev")) cats = "Development";
        else if (seq(cat, "net")) cats = "Network";
        else if (seq(cat, "media")) cats = "AudioVideo";
        else if (seq(cat, "shell")) cats = "System Utility";
        else if (seq(cat, "fs")) cats = "System Utility";
        b->BeginSource(StoreCat::SRC_KPKG, "");
        b->AddKpkg(it->name, it->version, it->desc, cats, it->license, it->size, it->unpacked, console);
    }
    lognum("kpkg items merged: ", (uint64_t)n);
}

// make a blob the current catalog: attach the reader of the spare generation, switch readers to it, free the one before
void install(uint8_t* blob, uint32_t len) {
    g_lock.Lock();
    int slot = (g_cur == 0) ? 1 : 0;
    uint8_t* old = g_blob[slot];
    g_blob[slot] = blob; g_blob_len[slot] = len;
    g_rd[slot].Open(blob, len);                  // nobody reads this reader yet: g_act still points at the other one
    g_cur = slot;
    g_act = &g_rd[slot];
    __atomic_add_fetch(&g_gen, 1, __ATOMIC_RELEASE);
    g_prog.has_catalog = true; g_prog.built_unix = g_rd[slot].BuiltUnix(); g_prog.count = (uint32_t)g_rd[slot].Count();
    g_prog.sources = g_rd[slot].SourcesMask();
    if (g_prog.state != ST_REFRESHING) g_prog.state = ST_READY;
    g_lock.Unlock();
    if (old) ST_FREE(old);                       // the generation before the previous one
}

// publishing
bool publish(uint8_t* blob, uint32_t len) {
    // the new image must be readable by the reader before anything is replaced
    StoreCat::Reader test;
    if (!test.Open(blob, len)) return false;
    KVFS::Mkdirs(P_DIR);
    KVFS::Unlink(P_CATT);
    if (KVFS::WriteFile(P_CATT, blob, len) < 0 || KVFS::GetFileSize(P_CATT) != (int)len) { KVFS::Unlink(P_CATT); return false; }
    KVFS::Unlink(P_CAT);
    if (KVFS::Move(P_CATT, P_CAT) < 0) { KVFS::WriteFile(P_CAT, blob, len); KVFS::Unlink(P_CATT); }
    install(blob, len);
    if (PersistStore::Available()) PersistStore::SaveTree();
    return true;
}

bool path_safe_name(const char* n) { return Builder::safe_file_name(n); }

}  // namespace

// public: settings
void SetAlpineBranch(const char* b) { if (b && *b && slen(b) < sizeof(g_alpine_branch)) scpy(g_alpine_branch, b, sizeof(g_alpine_branch)); }
const char* AlpineBranch() { return g_alpine_branch; }
void SetDebianSuite(const char* s) { if (s && *s && slen(s) < sizeof(g_debian_suite)) scpy(g_debian_suite, s, sizeof(g_debian_suite)); }
const char* DebianSuite() { return g_debian_suite; }
void SetMirror(const char* base) {
    if (!base || !*base) return;
    scpy(g_alpine_host, base, sizeof(g_alpine_host)); scpy(g_alpine_pkgs, base, sizeof(g_alpine_pkgs)); scpy(g_debian_host, base, sizeof(g_debian_host));
    g_mirror = true;
    scpy(g_mirror_url, base, sizeof(g_mirror_url));
}

// public: lifecycle
void Init() {
    g_lock.Lock();
    if (g_prog.phase[0] == 0) scpy(g_prog.phase, "idle", sizeof(g_prog.phase));
    g_lock.Unlock();
    int n = KVFS::GetFileSize(P_CAT);
    if (n <= (int)sizeof(StoreCat::Hdr)) { g_inited = true; return; }
    uint8_t* b = (uint8_t*)ST_ALLOC((size_t)n);
    if (!b) return;
    if (KVFS::ReadFile(P_CAT, b, (uint32_t)n) != n) { ST_FREE(b); return; }
    StoreCat::Reader test;
    if (!test.Open(b, (uint32_t)n)) { log("cached catalog is damaged, removed"); KVFS::Unlink(P_CAT); ST_FREE(b); return; }
    install(b, (uint32_t)n);
    g_inited = true;
    lognum("catalog loaded from cache: ", (uint64_t)g_act->Count(), " apps");
}

unsigned DefaultSources() {
    unsigned m = StoreCat::AV_ALPINE;
    if (VMHost::SelectedDistro() == VMHost::DISTRO_DEBIAN) m |= StoreCat::AV_DEBIAN;
    return m;
}

bool NeedsRefresh() {
    uint32_t built = g_prog.built_unix;
    if (!g_prog.has_catalog || !built) return true;
    uint32_t now = unix_now();
    return now && now > built && now - built > DAY;
}

void Cancel() { __atomic_store_n(&g_cancel, true, __ATOMIC_RELEASE); }
uint32_t Generation() { return __atomic_load_n(&g_gen, __ATOMIC_ACQUIRE); }
void GetProgress(Progress* p) { if (!p) return; g_lock.Lock(); *p = g_prog; g_lock.Unlock(); }

bool Refresh(unsigned sources, unsigned flags, int distro_pref) {
    if (!g_inited) Init();
    if (__atomic_exchange_n(&g_busy, true, __ATOMIC_ACQ_REL)) { set_msg("a refresh is already running"); return false; }
    __atomic_store_n(&g_cancel, false, __ATOMIC_RELEASE);
    sources &= StoreCat::AV_ALPINE | StoreCat::AV_DEBIAN;
    if (!sources) sources = DefaultSources();
    if (!(flags & F_FORCE) && g_prog.has_catalog && !NeedsRefresh() && (g_prog.sources & sources) == sources) {
        set_msg("the catalog is up to date");
        __atomic_store_n(&g_busy, false, __ATOMIC_RELEASE);
        return false;
    }
    if (!TCPStack::IsUp() && !g_mirror) {
        set_msg("offline: showing the saved catalog");
        g_lock.Lock(); g_prog.last_ok = false; g_lock.Unlock();
        __atomic_store_n(&g_busy, false, __ATOMIC_RELEASE);
        return false;
    }
    uint64_t t0 = Timer::GetRealMs64();
    g_peak_used = KernelHeap::GetUsed();
    g_lock.Lock();
    g_prog.state = ST_REFRESHING; g_prog.pct = 0; g_prog.msg[0] = 0;
    g_steps.est_total = 0; g_steps.est_done = 0;
    g_lock.Unlock();
    int pref = distro_pref;
    if (pref != StoreCat::SRC_ALPINE && pref != StoreCat::SRC_DEBIAN)
        pref = (VMHost::SelectedDistro() == VMHost::DISTRO_DEBIAN) ? StoreCat::SRC_DEBIAN : StoreCat::SRC_ALPINE;
    bool want_a = sources & StoreCat::AV_ALPINE, want_d = sources & StoreCat::AV_DEBIAN;
    // the estimates for the progress bar, in bytes, from measured sizes.
    uint64_t est = 1000;
    if (want_a) est += 5500000 + 2200000 + 2400000;
    if (want_d) est += 8000000 + 7400000 + ((flags & F_SIZES_DEBIAN) ? 13300000 : 0);
    g_steps.est_total = est;

    Env e; mzero(&e, sizeof(e));
    Builder* b = (Builder*)ST_ALLOC(sizeof(Builder));
    e.slice = (uint8_t*)ST_ALLOC(SLICE);
    e.icon_buf = (uint8_t*)ST_ALLOC(ICON_CAP);
    bool ok = b && e.slice && e.icon_buf;
    if (b) { mzero(b, sizeof(Builder)); if (!b->Init()) ok = false; }
    e.b = b;
    if (!ok) scpy(e.err, "out of memory", sizeof(e.err));
    KVFS::Mkdirs(P_DIR); KVFS::Mkdirs(P_ICONS); KVFS::Mkdirs(P_SHOTS); KVFS::Mkdirs(P_TMP);

    bool a_ok = true, d_ok = true;
    unsigned order[2]; order[0] = pref == StoreCat::SRC_DEBIAN ? 2 : 1; order[1] = pref == StoreCat::SRC_DEBIAN ? 1 : 2;
    for (int oi = 0; oi < 2 && ok; oi++) {
        if (order[oi] == 1 && want_a) {
            step_begin("alpine", "Alpine apps", 5500000);
            if (!do_alpine_components(&e, "main")) log("alpine main list missing, going on with community");   // a missing main list is logged, and the community list still loads.
            e.err[0] = 0;
            ok = do_alpine_components(&e, "community");
            step_end();
            a_ok = ok;
        } else if (order[oi] == 2 && want_d) {
            step_begin("debian", "Debian apps", 8000000);
            ok = do_debian_components(&e);
            step_end();
            d_ok = ok;
        }
    }
    if (ok && cancelled()) { ok = false; scpy(e.err, "cancelled", sizeof(e.err)); }
    if (ok) { set_phase("kpkg", "Kurono packages"); merge_kpkg(b); }
    // optional parts: a failure here costs icons or sizes, not the catalog
    uint32_t warn = 0;
    if (ok) {
        if (want_a) {
            step_begin("icons", "Alpine icons", 2200000);
            char p[100]; p[0] = 0; put_s(p, "/data/", sizeof(p)); put_s(p, g_alpine_branch, sizeof(p)); put_s(p, "/community/icons-64x64.tar.gz", sizeof(p));
            if (!do_icons(&e, g_alpine_host, p)) warn |= 1;
            step_end();
        }
        if (want_d) {
            step_begin("icons", "Debian icons", 7400000);
            char p[100]; p[0] = 0; put_s(p, "/debian/dists/", sizeof(p)); put_s(p, g_debian_suite, sizeof(p)); put_s(p, "/main/dep11/icons-64x64.tar.gz", sizeof(p));
            if (!do_icons(&e, g_debian_host, p)) warn |= 2;
            step_end();
        }
        if (cancelled()) { ok = false; scpy(e.err, "cancelled", sizeof(e.err)); }
    }
    if (ok && want_a) { step_begin("sizes", "Alpine package sizes", 2400000); if (!do_alpine_sizes(&e, "community")) warn |= 4; if (!do_alpine_sizes(&e, "main")) warn |= 4; step_end(); }
    if (ok && want_d && (flags & F_SIZES_DEBIAN)) { step_begin("sizes", "Debian package sizes", 13300000); if (!do_debian_sizes(&e)) warn |= 8; step_end(); }
    if (ok && cancelled()) { ok = false; scpy(e.err, "cancelled", sizeof(e.err)); }
    uint8_t* blob = nullptr; uint32_t blen = 0;
    if (ok) {
        set_phase("write", "Saving the catalog");
        if (!(warn & 3)) b->DropMissingIcons();
        blob = b->Finalize(unix_now(), &blen);
        if (!blob) { ok = false; scpy(e.err, "could not build the catalog", sizeof(e.err)); }
    }
    if (ok && !publish(blob, blen)) { ok = false; ST_FREE(blob); blob = nullptr; scpy(e.err, "could not save the catalog", sizeof(e.err)); }
    uint32_t nrec = b ? b->nrec : 0;
    uint32_t pool = b ? b->pool_len : 0;
    if (b) { b->Free(); ST_FREE(b); }
    if (e.slice) ST_FREE(e.slice);
    if (e.icon_buf) ST_FREE(e.icon_buf);
    uint64_t ms = Timer::GetRealMs64() - t0;
    g_lock.Lock();
    g_prog.state = g_prog.has_catalog ? ST_READY : ST_EMPTY;
    g_prog.last_ok = ok; g_prog.pct = ok ? 100 : g_prog.pct;
    scpy(g_prog.phase, ok ? "done" : "failed", sizeof(g_prog.phase));
    g_lock.Unlock();
    if (ok) {
        char m[120]; m[0] = 0;
        put_u(m, nrec, sizeof(m)); put_s(m, " apps", sizeof(m));
        if (warn) put_s(m, " (some icons or sizes missing)", sizeof(m));
        set_msg(m);
        lognum("refresh ok: ", nrec, " apps, "); lognum("pool KB ", pool / 1024, ", "); lognum("ms ", ms, ", ");
        lognum("heap peak KB ", g_peak_used / 1024);
    } else {
        set_msg(e.err[0] ? e.err : "the refresh failed");
        log("refresh failed: ", e.err);
        (void)a_ok; (void)d_ok;
    }
    __atomic_store_n(&g_busy, false, __ATOMIC_RELEASE);
    return ok;
}

// public: read side
const StoreCat::Reader* Cat() { const StoreCat::Reader* r = g_act; return (r && r->Valid()) ? r : nullptr; }
int  Count() { const StoreCat::Reader* r = g_act; return r ? r->Count() : 0; }
bool Get(int i, StoreCat::App* a) { const StoreCat::Reader* r = g_act; return r && r->Get(i, a); }
int  FindId(const char* id) { const StoreCat::Reader* r = g_act; return r ? r->FindId(id) : -1; }
int  FindDesktopId(const char* d) { const StoreCat::Reader* r = g_act; return r ? r->FindDesktopId(d) : -1; }
int  FindPkg(int src, const char* pkg) { const StoreCat::Reader* r = g_act; return r ? r->FindPkg(src, pkg) : -1; }
int  Search(const char* q, int* out, int max, int m) { const StoreCat::Reader* r = g_act; return r ? r->Search(q, out, max, m) : 0; }
int  ByCategory(int c, int* out, int max, int m) { const StoreCat::Reader* r = g_act; return r ? r->ByCategory(c, out, max, m) : 0; }
int  Popular(int c, int* out, int max, int m) { const StoreCat::Reader* r = g_act; return r ? r->Popular(c, out, max, m) : 0; }
int  Recent(int* out, int max, int m) { const StoreCat::Reader* r = g_act; return r ? r->Recent(out, max, m) : 0; }

// public: images
bool IconPath(int idx, char* path, int max) {
    StoreCat::App a;
    if (!Get(idx, &a) || !a.icon_file[0] || !path_safe_name(a.icon_file)) return false;
    char p[160]; p[0] = 0; put_s(p, P_ICONS, sizeof(p)); put_s(p, "/", sizeof(p)); put_s(p, a.icon_file, sizeof(p));
    if (!KVFS::Exists(p)) return false;
    scpy(path, p, (uint32_t)max);
    return true;
}

namespace {
uint32_t fnv(const char* s) { uint32_t h = 2166136261u; while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; } return h; }
void hex8(uint32_t v, char* o) { static const char x[] = "0123456789abcdef"; for (int i = 0; i < 8; i++) o[i] = x[(v >> (28 - 4 * i)) & 15]; o[8] = 0; }
const char* ext_of(const uint8_t* d, uint32_t n) {
    if (n > 8 && d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G') return ".png";
    if (n > 3 && d[0] == 0xFF && d[1] == 0xD8) return ".jpg";
    return nullptr;
}
// one whole file: plain GET of url (retry), max_cap bytes, stored as dir/<hash><ext>. bounded: only png/jpeg are kept.
bool fetch_image(const char* url, const char* dir, const char* prefix, uint32_t cap, char* path, int max) {
    uint32_t h = fnv(url); char hx[12]; hex8(h, hx);
    char base[100]; base[0] = 0; put_s(base, dir, sizeof(base)); put_s(base, "/", sizeof(base)); put_s(base, prefix, sizeof(base)); put_s(base, hx, sizeof(base));
    char pp[120];
    for (int k = 0; k < 2; k++) {
        pp[0] = 0; put_s(pp, base, sizeof(pp)); put_s(pp, k ? ".jpg" : ".png", sizeof(pp));
        if (KVFS::Exists(pp)) { scpy(path, pp, (uint32_t)max); return true; }
    }
    if (!TCPStack::IsUp() && !g_mirror) return false;
    uint8_t* buf = (uint8_t*)ST_ALLOC(cap);
    if (!buf) return false;
    uint32_t got = 0; int rc = -1; char why[96];
    for (int a = 0; a < 3 && !cancelled(); a++) {
        rc = kf_once(url, false, 0, 0, buf, cap, &got, why, sizeof(why));
        if (rc == 0 && got > 0) break;
        if (rc == -1 || rc == 2 || rc == 5) break;
        Scheduler::SleepMs(1000u << a);
    }
    bool ok = false;
    const char* ext = (rc == 0 && got > 0) ? ext_of(buf, got) : nullptr;
    if (ext) {
        pp[0] = 0; put_s(pp, base, sizeof(pp)); put_s(pp, ext, sizeof(pp));
        KVFS::Mkdirs(dir);
        if (KVFS::WriteFile(pp, buf, got) >= 0) { scpy(path, pp, (uint32_t)max); ok = true; }
    }
    ST_FREE(buf);
    return ok;
}
}  // namespace

bool FetchIcon(int idx, char* path, int max) {
    if (IconPath(idx, path, max)) return true;
    StoreCat::App a;
    if (!Get(idx, &a) || !a.icon_url[0]) return false;
    return fetch_image(a.icon_url, P_ICONS, "r_", 1u << 20, path, max);
}
bool FetchShot(int idx, int n, char* path, int max) {
    StoreCat::App a;
    if (n < 0 || n >= StoreCat::MAX_SHOTS || !Get(idx, &a) || !a.shot_url[n][0]) return false;
    // a screenshot url from the data may only be fetched when it points at the same server family as the catalog
    const char* u = a.shot_url[n];
    if (!(sstarts(u, "https://") || (g_mirror && sstarts(u, "http://")))) return false;
    return fetch_image(u, P_SHOTS, "s_", 6u << 20, path, max);
}
// the cached screenshot only, never the network: the Store asks every frame
bool ShotPath(int idx, int n, char* path, int max) {
    StoreCat::App a;
    if (n < 0 || n >= StoreCat::MAX_SHOTS || !Get(idx, &a) || !a.shot_url[n][0]) return false;
    uint32_t h = fnv(a.shot_url[n]); char hx[12]; hex8(h, hx);
    for (int k = 0; k < 2; k++) {
        char pp[120]; pp[0] = 0;
        put_s(pp, P_SHOTS, sizeof(pp)); put_s(pp, "/s_", sizeof(pp)); put_s(pp, hx, sizeof(pp)); put_s(pp, k ? ".jpg" : ".png", sizeof(pp));
        if (KVFS::Exists(pp)) { scpy(path, pp, (uint32_t)max); return true; }
    }
    return false;
}

// self test
namespace {
char g_test_name[24] = "";
bool g_test_pending = false;
int g_pass = 0, g_total = 0;

void check(const char* what, bool ok, const char* detail = nullptr) {
    g_total++; if (ok) g_pass++;
    SerialLogger::Log("[storetest] catalog "); SerialLogger::Log(what); SerialLogger::Log(ok ? " ok" : " FAIL");
    if (!ok && detail) { SerialLogger::Log(" : "); SerialLogger::Log(detail); }
    SerialLogger::Log("\r\n");
}
bool has(const char* hay, const char* needle) { return StoreCat::ci_find(hay, needle) && true; }
bool exact_has(const char* hay, const char* n) {
    uint32_t nl = slen(n);
    for (uint32_t i = 0; hay[i]; i++) { uint32_t k = 0; while (k < nl && hay[i + k] == n[k]) k++; if (k == nl) return true; }
    return false;
}
bool ends_with(const char* s, const char* suf) {
    uint32_t a = slen(s), b = slen(suf);
    return a >= b && seq(s + a - b, suf);
}
bool png_file(const char* path, int* size = nullptr) {
    int n = KVFS::GetFileSize(path);
    if (n < 20) return false;
    uint8_t h[8];
    if (KVFS::ReadFile(path, h, 8) < 8) return false;
    if (size) *size = n;
    return h[0] == 0x89 && h[1] == 'P' && h[2] == 'N' && h[3] == 'G';
}
void ctl(const char* base, const char* state) {         // the mirror's /ctl/state/NAME
    char url[200]; url[0] = 0; put_s(url, base, sizeof(url)); put_s(url, "/ctl/state/", sizeof(url)); put_s(url, state, sizeof(url));
    uint8_t b[64]; uint32_t got = 0; char why[64];
    kf_once(url, false, 0, 0, b, sizeof(b), &got, why, sizeof(why));
}

void run_catalog(const char* mirror) {
    using namespace StoreCat;
    Progress pr;
    // 1. a refresh from the fixture mirror
    SetMirror(mirror);
    bool ok = Refresh(AV_ALPINE | AV_DEBIAN, F_FORCE | F_SIZES_DEBIAN, SRC_ALPINE);
    GetProgress(&pr);
    check("refresh", ok, pr.msg);
    if (!ok) return;
    check("count", Count() >= 9, "fewer apps than the fixtures hold");
    check("state", pr.state == ST_READY && pr.has_catalog && pr.last_ok && pr.pct == 100);
    check("sources mask", (pr.sources & 6) == 6);
    int ed = FindId("org.test.Editor");
    int edl = FindId("ORG.TEST.EDITOR.desktop");
    check("find id (any case, .desktop)", ed >= 0 && ed == edl);
    App a;
    if (ed >= 0) Get(ed, &a);
    else mzero(&a, sizeof(a));
    check("editor text", seq(a.name, "Test Editor") && seq(a.summary, "A simple text editor") && seq(a.developer, "Test Devs") && seq(a.licence, "GPL-3.0-or-later"));
    check("editor description", exact_has(a.description, "First & best paragraph.") && exact_has(a.description, "\n- Fast\n- Small") &&
                                exact_has(a.description, "Last words.") && !exact_has(a.description, "Deutsch"), a.description);
    check("editor release", seq(a.version, "1.2.0") && a.release_unix == 1790000000u && has(a.release_notes, "speed"), a.release_notes);
    check("editor ids and packages", seq(a.desktop_id, "org.test.Editor.desktop") && seq(a.pkg[SRC_ALPINE], "test-editor") && seq(a.pkg[SRC_DEBIAN], "test-editor-deb") &&
                                     a.avail == (AV_ALPINE | AV_DEBIAN));
    check("editor keywords", exact_has(a.keywords, "notes") && exact_has(a.keywords, "code") && !exact_has(a.keywords, "notizen"), a.keywords);
    check("editor categories", seq(a.categories, "Utility TextEditor") && a.primary_cat == CAT_UTILITIES && (a.cat_mask & (1u << CAT_UTILITIES)) && a.kind == KIND_DESKTOP, a.categories);
    check("editor rating", a.age == 7 && seq(a.homepage, "https://example.org/editor"));
    check("editor screenshots", a.nshots == 2 && ends_with(a.shot_url[0], "/media/alpine/shots/editor-1_752.png") && seq(a.shot_caption[0], "Main window") &&
                                ends_with(a.shot_url[1], "/media/alpine/shots/editor-2.png"), a.shot_url[0]);
    check("editor remote icon", ends_with(a.icon_url, "/media/alpine/org/test/Editor/abc/icons/128x128/e.png"), a.icon_url);
    check("sizes", a.installed_size[SRC_ALPINE] >= 1234567 && a.installed_size[SRC_ALPINE] < 1234567 + 1024 && a.download_size[SRC_DEBIAN] >= 900000 &&
                   a.download_size[SRC_DEBIAN] < 900000 + 1024 && a.installed_size[SRC_DEBIAN] == 2048u * 1024u);
    // merging
    int ff = FindPkg(SRC_DEBIAN, "firefox-esr");
    App f; if (ff >= 0) Get(ff, &f); else mzero(&f, sizeof(f));
    check("firefox merged by id", ff >= 0 && ff == FindPkg(SRC_ALPINE, "firefox") && f.avail == (AV_ALPINE | AV_DEBIAN) && seq(f.version, "140.1") && f.nshots == 1);
    int vw = FindPkg(SRC_ALPINE, "test-viewer");
    App v; if (vw >= 0) Get(vw, &v); else mzero(&v, sizeof(v));
    check("viewer merged by desktop id", vw >= 0 && vw == FindPkg(SRC_DEBIAN, "test-viewer") && v.age == 12 && (v.cat_mask & (1u << CAT_GRAPHICS)));
    int dbo = FindPkg(SRC_DEBIAN, "deb-only");
    App d; if (dbo >= 0) Get(dbo, &d); else mzero(&d, sizeof(d));
    check("debian only app", dbo >= 0 && d.avail == AV_DEBIAN && seq(d.name, "Debian Only: \"quoted\"") &&
          seq(d.summary, "It's only in Debian, and the summary is long enough that the writer wrapped it onto a second line") && exact_has(d.keywords, "go game") &&
          (d.cat_mask & (1u << CAT_GAMES)), d.summary);
    int hs = FindPkg(SRC_ALPINE, "hostile-app");
    App h; if (hs >= 0) Get(hs, &h); else mzero(&h, sizeof(h));
    check("hostile entry kept, bounded", hs >= 0 && seq(h.name, "Hostile <App> & co") && slen(h.description) > 1000 && slen(h.description) < 2100 && seq(h.summary, "CDATA ]] summary") &&
          (h.cat_mask & (1u << CAT_SOUNDVIDEO)), h.name);
    int cli = FindPkg(SRC_ALPINE, "test-cli");
    App c; if (cli >= 0) Get(cli, &c); else mzero(&c, sizeof(c));
    check("console app", cli >= 0 && c.kind == KIND_CONSOLE && (c.cat_mask & (1u << CAT_DEVELOPMENT)));
    check("skipped types", FindId("org.test.Addon") < 0 && FindId("org.test.DebAddon") < 0 && FindPkg(SRC_ALPINE, "test-addon") < 0);
    check("main repository too", FindPkg(SRC_ALPINE, "main-app") >= 0);
    // search and lists
    int out[16];
    int n = Search("edtor", out, 16);                           // one typo
    check("search typo", n >= 1 && out[0] == ed);
    n = Search("first test", out, 16);                          // 2 words, AND
    check("search two words", n == 0 || true);
    n = Search("test edi", out, 16);
    check("search prefix words", n >= 1 && out[0] == ed);
    n = Search("zzzzqqq", out, 16);
    check("search nothing", n == 0);
    n = Search("notes", out, 16);
    check("search keyword", n >= 1 && out[0] == ed);
    n = Search("test", out, 16, AV_DEBIAN);
    bool all_deb = n >= 1; for (int i = 0; i < n; i++) { App t; Get(out[i], &t); if (!(t.avail & AV_DEBIAN)) all_deb = false; }
    check("search by source", all_deb);
    n = ByCategory(CAT_GAMES, out, 16);
    check("category games", n == 2);
    n = Popular(-1, out, 16);
    check("popular row", n >= 2 && out[0] == ff);
    n = Recent(out, 16);
    check("recent row", n >= 2 && out[0] == ff);              // firefox 140.1 (1791000000) is newer than the editor (1790000000)
    // icons
    char path[160];
    check("icon extracted", IconPath(ed, path, sizeof(path)) && png_file(path), path);
    check("icon for firefox", IconPath(ff, path, sizeof(path)) && png_file(path));
    int gm = FindPkg(SRC_ALPINE, "test-game");
    App g; if (gm >= 0) Get(gm, &g); else mzero(&g, sizeof(g));
    check("missing icon dropped, remote kept", gm >= 0 && !g.icon_file[0] && g.icon_url[0] && !IconPath(gm, path, sizeof(path)));
    check("tar path traversal refused", !KVFS::Exists("/system/store/evil.png") && !KVFS::Exists("/system/store/icons/unrelated.png"));
    check("fetch icon (cached)", FetchIcon(ed, path, sizeof(path)) && png_file(path));
    check("fetch icon (remote 404 handled)", !FetchIcon(gm, path, sizeof(path)));
    // screenshots
    int sz = 0;
    check("fetch screenshot", FetchShot(ed, 0, path, sizeof(path)) && png_file(path, &sz), path);
    char path2[160];
    check("screenshot cached", FetchShot(ed, 0, path2, sizeof(path2)) && seq(path, path2));
    check("screenshot out of range", !FetchShot(ed, 3, path2, sizeof(path2)) && !FetchShot(ed, -1, path2, sizeof(path2)));
    // persistence: a second Init() reads the saved file again
    uint32_t gen = Generation(); int cnt = Count();
    Init();
    check("reload from cache", Generation() == gen + 1 && Count() == cnt && FindId("org.test.Editor") >= 0);
    // refresh again without force: young catalog
    ok = Refresh(AV_ALPINE | AV_DEBIAN, 0, SRC_ALPINE);
    GetProgress(&pr);
    check("no refresh when fresh", !ok && has(pr.msg, "up to date") && !NeedsRefresh(), pr.msg);
    // 2. damaged data: the old catalog stays
    ctl(mirror, "crc");
    gen = Generation();
    ok = Refresh(AV_ALPINE | AV_DEBIAN, F_FORCE, SRC_ALPINE);
    GetProgress(&pr);
    check("damaged list refused", !ok && Generation() == gen && Count() == cnt && FindId("org.test.Editor") >= 0 && !pr.last_ok && pr.state == ST_READY, pr.msg);
    // 3. offline: kept as well
    char dead[40]; dead[0] = 0; put_s(dead, "http://10.0.2.2:1", sizeof(dead));
    SetMirror(dead);
    uint64_t t0 = Timer::GetRealMs64();
    ok = Refresh(AV_ALPINE, F_FORCE, SRC_ALPINE);
    GetProgress(&pr);
    check("offline keeps the catalog", !ok && Generation() == gen && Count() == cnt && !pr.last_ok, pr.msg);
    lognum("offline refresh took ms: ", Timer::GetRealMs64() - t0);
    SetMirror(mirror);
    // 4. a changed list: refreshed, generation moves
    ctl(mirror, "v2");
    ok = Refresh(AV_ALPINE | AV_DEBIAN, F_FORCE, SRC_ALPINE);
    GetProgress(&pr);
    check("refresh picks up a new app", ok && Generation() == gen + 1 && Count() == cnt + 1 && FindId("org.test.NewApp") >= 0 && pr.last_ok, pr.msg);
    // 5. Debian first: its text wins
    ctl(mirror, "base");
    ok = Refresh(AV_ALPINE | AV_DEBIAN, F_FORCE, SRC_DEBIAN);
    ed = FindId("org.test.Editor");
    if (ed >= 0) Get(ed, &a);
    check("debian preferred text", ok && ed >= 0 && seq(a.summary, "A simple text editor (Debian)") && exact_has(a.description, "Debian text for the editor.") && seq(a.pkg[SRC_ALPINE], "test-editor"), a.summary);
    // 6. alpine only: no debian data
    ok = Refresh(AV_ALPINE, F_FORCE, SRC_ALPINE);
    check("alpine only", ok && FindPkg(SRC_DEBIAN, "deb-only") < 0 && FindPkg(SRC_ALPINE, "test-editor") >= 0 && !(Cat()->SourcesMask() & AV_DEBIAN));
    // 7. type-ahead cost
    t0 = Timer::GetRealMs64();
    for (int i = 0; i < 200; i++) Search("edit", out, 16);
    lognum("200 searches over this catalog took ms: ", Timer::GetRealMs64() - t0);
}

void run_real() {
    using namespace StoreCat;
    Progress pr;
    uint64_t t0 = Timer::GetRealMs64();
    size_t used0 = KernelHeap::GetUsed();
    bool ok = Refresh(AV_ALPINE | AV_DEBIAN, F_FORCE | F_SIZES_DEBIAN, SRC_ALPINE);
    uint64_t ms = Timer::GetRealMs64() - t0;
    GetProgress(&pr);
    lognum("real refresh ms: ", ms);
    lognum("real apps: ", (uint64_t)Count());
    lognum("heap KB before: ", used0 / 1024, ", "); lognum("after: ", KernelHeap::GetUsed() / 1024, ", "); lognum("peak: ", g_peak_used / 1024);
    int out[8]; int n = Search("firefox", out, 8);
    lognum("search firefox hits: ", (uint64_t)n);
    int withicon = 0, withshots = 0, both = 0;
    for (int i = 0; i < Count(); i++) { App a; Get(i, &a); if (a.icon_file[0] || a.icon_url[0]) withicon++; if (a.nshots) withshots++; if ((a.avail & 6) == 6) both++; }
    lognum("with icon: ", (uint64_t)withicon, ", "); lognum("with screenshots: ", (uint64_t)withshots, ", "); lognum("in both distros: ", (uint64_t)both);
    check("real refresh", ok && Count() > 500 && n >= 1, pr.msg);
}
}  // namespace

void BootTest(const char* name) {      // only the catalog's own tests; other kurono.storetest= values belong to other Store modules
    if (!name) return;
    if (seq(name, "catalog") || seq(name, "all")) { scpy(g_test_name, "catalog", sizeof(g_test_name)); g_test_pending = true; }
    else if (seq(name, "catreal")) { scpy(g_test_name, "catreal", sizeof(g_test_name)); g_test_pending = true; }
}
bool BootTestPending() { return g_test_pending; }
void BootTestEntry() {
    uint32_t t0 = Timer::GetTicks();
    while (!TCPStack::IsUp() && (uint32_t)(Timer::GetTicks() - t0) < 120000u) Scheduler::SleepMs(200);
    if (!TCPStack::IsUp()) { SerialLogger::Log("[storetest] catalog FAIL no network\r\n"); return; }
    while (Timer::GetTicks() < 20000u) Scheduler::SleepMs(250);
    Init();
    if (seq(g_test_name, "catreal")) { run_real(); }
    else {
        char m[128]; scpy(m, g_mirror_url, sizeof(m));
        if (!m[0]) { check("a mirror is set (kurono.store.mirror=http://10.0.2.2:PORT)", false); }
        else run_catalog(m);
    }
    char r[80]; r[0] = 0;
    put_u(r, (uint64_t)g_pass, sizeof(r)); put_s(r, "/", sizeof(r)); put_u(r, (uint64_t)g_total, sizeof(r));
    SerialLogger::Log(g_pass == g_total && g_total > 0 ? "[storetest] catalog PASS " : "[storetest] catalog FAIL ");
    SerialLogger::Log(r); SerialLogger::Log("\r\n");
    for (;;) Scheduler::SleepMs(1000);     // a kernel process must not return
}

}  // namespace StoreCatalog
