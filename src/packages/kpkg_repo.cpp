// kpkg repository client, format v3: see kpkg_repo.h.

#include "../fs/pathbuf.h"
#include "../security/admin.h"
#include "kpkg_repo.h"
#include "../security/ed25519.h"
#include "../security/kcrypto.h"
#include "../shell/shell.h"
#include "../fs/kvfs.h"
#include "../fs/vfs_walk.h"   // mount-aware stat/removal for /apps installs
#include "../fs/persist.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../kernel/heap.h"
#include "../net/network.h"
#include "../net/tcpip.h"
#include "../kernel/userspace.h"
#include "../kernel/elf_loader.h"
#include "../linux/linux_syscall.h"
#include "../proc/scheduler.h"
#include "../proc/kernel_processes.h"   // yields of the daemon
#include "../system/ui_config.h"
#include "kpkg_builtin.inc"

extern bool ls_boot_flag(const char* token);
namespace KpkgRepo {

// constants

// the repository signing key (ed25519). The matching private key lives only on the build host
// (tools/kpkg/publish.sh signs with it), and nothing in this tree can sign. Rotating the key
// means shipping a kernel with the new key listed.
static const char* const KR_KEYS[] = {
    "7ce21fdcb1e595dc5ea2a00b1becd10e015adc6d6db4c7ca02ce0351e149bdda",
};
static const int KR_KEY_COUNT = (int)(sizeof(KR_KEYS) / sizeof(KR_KEYS[0]));
#define KR_MAX_KEYS 4

// newer ones must not go down from there
static const uint32_t KR_MIN_SERIAL = 1767225600u;

static const char* const KR_HOST      = "kurono.satorut.com";
static const uint32_t    KR_ORIGIN_IP = (38u << 24) | (49u << 16) | (215u << 8) | 151u;
static const char* const KR_ORIGIN_IP_TEXT = "38.49.215.151";
static const char* const KR_INDEX     = "/packages/index.json";
static const char* const KR_INDEX_SIG = "/packages/index.json.sig";

static const uint32_t KR_MAX_CHUNK = 4u << 20;               // chunk size the index may declare
static const uint32_t KR_RX_CAP    = KR_MAX_CHUNK + 16384;   // one chunk + response headers
static const uint32_t KR_INDEX_MAX = 1u << 20;

static const char* const P_DIR       = "/var/lib/kpkg";
static const char* const P_CACHE_IDX = "/var/lib/kpkg/index.v3.json";
static const char* const P_CACHE_SIG = "/var/lib/kpkg/index.v3.json.sig";
static const char* const P_SERIAL    = "/var/lib/kpkg/serial";
static const char* const P_INSTALLED = "/var/lib/kpkg/installed.v3";
static const char* const P_PARTIAL   = "/var/lib/kpkg/partial";

// small helpers

static int  kr_len(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
static bool kr_eq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) { if (*a != *b) return false; a++; b++; }
    return *a == *b;
}
static void kr_cpy(char* d, const char* s, int m) {
    int i = 0;
    if (m <= 0) return;
    while (s && s[i] && i < m - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}
static int kr_pa(char* b, int p, int m, const char* s) {
    while (s && *s && p < m - 1) b[p++] = *s++;
    b[p] = 0;
    return p;
}
static int kr_pc(char* b, int p, int m, char c) {
    if (p < m - 1) b[p++] = c;
    b[p] = 0;
    return p;
}
static int kr_pu(char* b, int p, int m, uint64_t v) {
    char t[24]; int k = 0;
    do { t[k++] = (char)('0' + (int)(v % 10)); v /= 10; } while (v && k < 23);
    while (k) p = kr_pc(b, p, m, t[--k]);
    return p;
}
static bool kr_is_hex64(const char* s) {
    for (int i = 0; i < 64; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return s[64] == 0;
}
static int kr_hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static bool kr_unhex(const char* s, uint8_t* out, int n) {
    for (int i = 0; i < n; i++) {
        int a = kr_hexv(s[2 * i]), b = kr_hexv(s[2 * i + 1]);
        if (a < 0 || b < 0) return false;
        out[i] = (uint8_t)((a << 4) | b);
    }
    return true;
}
static bool kr_starts(const char* s, const char* pfx) {
    while (*pfx) { if (*s++ != *pfx++) return false; }
    return true;
}
static uint64_t kr_atou(const char* s) {
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (uint64_t)(*s - '0'); s++; }
    return v;
}

// a package or path piece we are willing to put in a file name or a command
static bool kr_name_ok(const char* s) {
    int n = kr_len(s);
    if (n == 0 || n >= KR_NAME_LEN) return false;
    for (int i = 0; i < n; i++) {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '_' || c == '.' || c == '+';
        if (!ok) return false;
    }
    return s[0] != '.';
}

// state

static Item       g_items[KR_MAX_ITEMS];
static int        g_nitems = 0;
static bool       g_loaded = false;
static uint32_t   g_serial = 0;

static Installed  g_inst[KR_MAX_ITEMS];
static int        g_ninst = 0;
static bool       g_inst_loaded = false;

static char       g_msg[200] = "Repository not synced yet.";
static Progress   g_prog;
static uint64_t   g_fetched = 0;
static uint32_t   g_retries = 0;
static bool       g_bg = false;
static int        g_kill_after = 0;
static bool       g_post_hook_set = false;

static uint32_t   g_mirror_ip = 0;
static uint16_t   g_mirror_port = 0;
static char       g_extra_keys[KR_MAX_KEYS][65];
static int        g_nextra = 0;

static uint8_t*   g_rx = nullptr;          // one chunk + headers, kept between calls
static const uint8_t* g_body = nullptr;
static uint32_t   g_body_len = 0;
static int        g_ep_pref = 0;
static int        g_fail = 0;          // 0 none, 1 index not reachable, 2 index refused (signature, rollback, format)

// one package operation at a time: the index, the installed records, the download buffer and the kfetch sink are
// shared state, and Settings, the shell and the daemon can all ask. readers (Find, At, Count, ...) do not lock.
static volatile int g_op_busy = 0;
struct OpGuard {
    bool ok;
    OpGuard() : ok(!__atomic_exchange_n(&g_op_busy, 1, __ATOMIC_ACQUIRE)) {}
    ~OpGuard() { if (ok) __atomic_store_n(&g_op_busy, 0, __ATOMIC_RELEASE); }
};
static void set_msg(const char* m);

void SetMirror(uint32_t ip, uint16_t port) { g_mirror_ip = ip; g_mirror_port = port; }
bool HasMirror() { return g_mirror_ip != 0; }
bool SetMirrorText(const char* s) {
    uint32_t ip = 0, port = 80;
    int parts = 0;
    const char* p = s;
    while (parts < 4) {
        uint32_t v = 0; int d = 0;
        while (*p >= '0' && *p <= '9') { v = v * 10 + (uint32_t)(*p - '0'); p++; d++; }
        if (!d || v > 255) return false;
        ip = (ip << 8) | v;
        parts++;
        if (parts < 4) { if (*p != '.') return false; p++; }
    }
    if (*p == ':') {
        p++; port = 0;
        while (*p >= '0' && *p <= '9') { port = port * 10 + (uint32_t)(*p - '0'); p++; }
        if (port == 0 || port > 65535) return false;
    }
    g_mirror_ip = ip;
    g_mirror_port = (uint16_t)port;
    return true;
}
void SetBackground(bool on) { g_bg = on; }
void SetKillAfterChunks(int n) { g_kill_after = n; }
uint64_t BytesFetched() { return g_fetched; }
uint32_t Retries() { return g_retries; }
const char* LastMessage() { return g_msg; }
int LastFailure() { return g_fail; }
uint32_t Serial() { return g_serial; }
bool Loaded() { return g_loaded; }
int Count() { return g_nitems; }
const Item* At(int i) { return (i >= 0 && i < g_nitems) ? &g_items[i] : nullptr; }
const Item* Find(const char* name) {
    for (int i = 0; i < g_nitems; i++) if (kr_eq(g_items[i].name, name)) return &g_items[i];
    return nullptr;
}
void GetProgress(Progress* out) { if (out) *out = g_prog; }

bool AddTrustedKey(const char* hex) {
    if (!hex || !kr_is_hex64(hex) || g_nextra >= KR_MAX_KEYS) return false;
    kr_cpy(g_extra_keys[g_nextra++], hex, 65);
    return true;
}

static void set_msg(const char* m) { kr_cpy(g_msg, m, (int)sizeof(g_msg)); }

static void log2(const char* a, const char* b) {
    SerialLogger::Log("[kpkg] ");
    SerialLogger::Log(a);
    if (b) SerialLogger::Log(b);
    SerialLogger::Log("\r\n");
}

static char g_said[200];
bool LastMessageShown() { return kr_eq(g_said, g_msg); }

// one line to the shell (when a command is running) and the serial log
static void say(const char* s) {
    log2(s, nullptr);
    kr_cpy(g_said, s, (int)sizeof(g_said));
    if (g_bg) return;
    char b[220];
    int n = kr_pa(b, 0, sizeof(b), s);
    n = kr_pc(b, n, sizeof(b), '\n');
    KuronoShell::EmitIncrementalRange(b, 0, n);
}

static void set_prog(const char* name, const char* phase, uint64_t done, uint64_t total) {
    if (name) kr_cpy(g_prog.name, name, (int)sizeof(g_prog.name));
    if (phase) kr_cpy(g_prog.phase, phase, (int)sizeof(g_prog.phase));
    g_prog.done = done;
    g_prog.total = total;
    g_prog.pct = total ? (int)(done * 100 / total) : 0;
}

static uint32_t g_last_pump = 0;
static void pump() {
    uint32_t now = Timer::GetTicks();
    if (now - g_last_pump < 100u) return;
    g_last_pump = now;
    if (!g_bg) KuronoShell::PumpUI();
}

// wait ms with the network and the ui served, sleeping between, so a 700 ms retry
// wait does not hold the gui's cpu.
static void kr_wait(uint32_t ms) {
    const uint32_t t0 = Timer::GetTicks();
    while ((uint32_t)(Timer::GetTicks() - t0) < ms) { TCPStack::Tick(); pump(); KernelProcesses::SvcNap(10); }
}

static void ensure_dirs() {
    KVFS::Mkdirs(P_DIR);
    KVFS::Mkdirs(P_PARTIAL);
}

// json (a strict little reader)

struct J { const char* p; const char* e; };

static void jws(J& j) { while (j.p < j.e && (*j.p == ' ' || *j.p == '\t' || *j.p == '\n' || *j.p == '\r')) j.p++; }

// reads a string at j.p ('"'), writing at most max-1 bytes (the rest is dropped)
static bool jstr(J& j, char* out, int max) {
    if (j.p >= j.e || *j.p != '"') return false;
    j.p++;
    int n = 0;
    while (j.p < j.e) {
        char c = *j.p++;
        if (c == '"') { if (out && max > 0) out[n < max ? n : max - 1] = 0; return true; }
        if (c == '\\') {
            if (j.p >= j.e) return false;
            char d = *j.p++;
            if (d == 'u') {
                if (j.e - j.p < 4) return false;
                j.p += 4;
                c = '?';
            } else if (d == 'n') c = '\n';
            else if (d == 't') c = '\t';
            else c = d;
        } else if ((unsigned char)c < 0x20) {
            return false;
        }
        if (out && n < max - 1) out[n] = c;
        n++;
    }
    return false;
}

static bool jnum(J& j, uint64_t* v) {
    if (j.p >= j.e || *j.p < '0' || *j.p > '9') return false;
    uint64_t x = 0;
    while (j.p < j.e && *j.p >= '0' && *j.p <= '9') { x = x * 10 + (uint64_t)(*j.p - '0'); j.p++; }
    *v = x;
    return true;
}

static bool jskip(J& j, int depth) {
    if (depth > 12) return false;
    jws(j);
    if (j.p >= j.e) return false;
    char c = *j.p;
    if (c == '"') return jstr(j, nullptr, 0);
    if (c == '{' || c == '[') {
        char close = (c == '{') ? '}' : ']';
        j.p++;
        jws(j);
        if (j.p < j.e && *j.p == close) { j.p++; return true; }
        for (;;) {
            jws(j);
            if (c == '{') {
                if (!jstr(j, nullptr, 0)) return false;
                jws(j);
                if (j.p >= j.e || *j.p != ':') return false;
                j.p++;
            }
            if (!jskip(j, depth + 1)) return false;
            jws(j);
            if (j.p >= j.e) return false;
            if (*j.p == ',') { j.p++; continue; }
            if (*j.p == close) { j.p++; return true; }
            return false;
        }
    }
    // number, true, false, null
    int n = 0;
    while (j.p < j.e && *j.p != ',' && *j.p != '}' && *j.p != ']' && *j.p != ' ' && *j.p != '\n' &&
           *j.p != '\r' && *j.p != '\t') { j.p++; n++; }
    return n > 0;
}

// array of strings into out[max][w]; counts every string, stores the first max
static bool jstrarr(J& j, char* out, int w, int max, int* count) {
    jws(j);
    if (j.p >= j.e || *j.p != '[') return false;
    j.p++;
    int n = 0;
    jws(j);
    if (j.p < j.e && *j.p == ']') { j.p++; *count = 0; return true; }
    for (;;) {
        jws(j);
        if (n < max) { if (!jstr(j, out + n * w, w)) return false; }
        else { if (!jstr(j, nullptr, 0)) return false; }
        n++;
        jws(j);
        if (j.p >= j.e) return false;
        if (*j.p == ',') { j.p++; continue; }
        if (*j.p == ']') { j.p++; break; }
        return false;
    }
    *count = n;
    return true;
}

static bool parse_item(J& j, Item* it, char* err) {
    memset(it, 0, sizeof(*it));
    jws(j);
    if (j.p >= j.e || *j.p != '{') return false;
    j.p++;
    jws(j);
    if (j.p < j.e && *j.p == '}') { j.p++; return true; }
    char key[24];
    uint64_t u;
    char (*chunks)[65] = nullptr;
    int declared_chunks = 0;
    for (;;) {
        jws(j);
        if (!jstr(j, key, sizeof(key))) return false;
        jws(j);
        if (j.p >= j.e || *j.p != ':') return false;
        j.p++;
        jws(j);
        if (kr_eq(key, "name"))             { if (!jstr(j, it->name, sizeof(it->name))) return false; }
        else if (kr_eq(key, "version"))     { if (!jstr(j, it->version, sizeof(it->version))) return false; }
        else if (kr_eq(key, "description")) { if (!jstr(j, it->desc, sizeof(it->desc))) return false; }
        else if (kr_eq(key, "category"))    { if (!jstr(j, it->category, sizeof(it->category))) return false; }
        else if (kr_eq(key, "license"))     { if (!jstr(j, it->license, sizeof(it->license))) return false; }
        else if (kr_eq(key, "sha256"))      { if (!jstr(j, it->sha256, sizeof(it->sha256))) return false; }
        else if (kr_eq(key, "url"))         { if (!jstr(j, it->url, sizeof(it->url))) return false; }
        else if (kr_eq(key, "root"))        { if (!jstr(j, it->root, sizeof(it->root))) return false; }
        else if (kr_eq(key, "post"))        { if (!jstr(j, it->post, sizeof(it->post))) return false; }
        else if (kr_eq(key, "source"))      { if (!jstr(j, it->source, sizeof(it->source))) return false; }
        else if (kr_eq(key, "size"))        { if (!jnum(j, &u)) return false; it->size = u; }
        else if (kr_eq(key, "unpacked"))    { if (!jnum(j, &u)) return false; it->unpacked = u; }
        else if (kr_eq(key, "chunk"))       { if (!jnum(j, &u) || u > KR_MAX_CHUNK) return false; it->chunk = (uint32_t)u; }
        else if (kr_eq(key, "min_kurono"))  { if (!jnum(j, &u)) return false; it->min_kurono = (uint32_t)u; }
        else if (kr_eq(key, "strip"))       { if (!jnum(j, &u) || u > 4) return false; it->strip = (int)u; }
        else if (kr_eq(key, "deps")) {
            int c = 0;
            if (!jstrarr(j, &it->deps[0][0], KR_NAME_LEN, KR_MAX_DEPS, &c)) return false;
            if (c > KR_MAX_DEPS) { kr_cpy(err, "too many dependencies", 80); return false; }
            it->ndeps = c;
        } else if (kr_eq(key, "installs")) {
            int c = 0;
            if (!jstrarr(j, &it->installs[0][0], 96, KR_MAX_INSTALLS, &c)) return false;
            if (c > KR_MAX_INSTALLS) { kr_cpy(err, "too many install paths", 80); return false; }
            it->ninstalls = c;
        } else if (kr_eq(key, "chunks")) {
            if (it->chunks) { kr_cpy(err, "duplicate chunks key", 80); return false; }
            chunks = (char (*)[65])KernelHeap::Alloc(KR_MAX_CHUNKS * 65);
            if (!chunks) { kr_cpy(err, "out of memory", 80); return false; }
            it->chunks = chunks;          // owned by the item from here, freed with the array on any failure
            if (!jstrarr(j, &chunks[0][0], 65, KR_MAX_CHUNKS, &declared_chunks)) return false;
            if (declared_chunks > KR_MAX_CHUNKS) { kr_cpy(err, "package has too many chunks", 80); return false; }
        } else {
            if (!jskip(j, 0)) return false;
        }
        jws(j);
        if (j.p >= j.e) return false;
        if (*j.p == ',') { j.p++; continue; }
        if (*j.p == '}') { j.p++; break; }
        return false;
    }
    it->nchunks = declared_chunks;
    return true;
}

static void free_chunks(Item* arr, int n) {
    for (int i = 0; i < n; i++) if (arr[i].chunks) { KernelHeap::Free(arr[i].chunks); arr[i].chunks = nullptr; }
}

// a path the package may own: absolute, no "..", no "//", sane length
static bool path_ok(const char* p) {
    int n = kr_len(p);
    if (n < 2 || n >= 95 || p[0] != '/') return false;
    if (p[n - 1] == '/') return false;
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c < 0x20 || c == 0x7f) return false;
        if (c == '/' && p[i + 1] == '/') return false;
        if (c == '/' && p[i + 1] == '.' && (p[i + 2] == '/' || p[i + 2] == 0 ||
            (p[i + 2] == '.' && (p[i + 3] == '/' || p[i + 3] == 0)))) return false;
    }
    return true;
}

// an install path the client will delete on remove: at least two components, never a system directory, never
// kpkg's own state
static bool install_path_ok(const char* p) {
    if (!path_ok(p)) return false;
    int slashes = 0;
    for (int i = 0; p[i]; i++) if (p[i] == '/') slashes++;
    if (slashes < 2) return false;
    static const char* const deny[] = {
        "/system/bin", "/system/lib", "/system/etc", "/system/fonts", "/system/tmp", "/system/run", "/usr/bin",
        "/usr/lib", "/usr/share", "/usr/include", "/usr/local", "/var/lib", "/var/cache", "/var/log", "/var/run",
        "/home/user", "/etc/kurono", "/kurono/system", "/kurono/home", "/apps",
    };
    for (unsigned i = 0; i < sizeof(deny) / sizeof(deny[0]); i++) if (kr_eq(p, deny[i])) return false;
    static const char* const deny_under[] = { "/var/lib/kpkg", "/var/cache/kpkg", "/etc/kpkg", "/kurono/var/lib/kpkg" };
    for (unsigned i = 0; i < sizeof(deny_under) / sizeof(deny_under[0]); i++) {
        int n = kr_len(deny_under[i]);
        bool m = true;
        for (int k = 0; k < n; k++) if (p[k] != deny_under[i][k]) { m = false; break; }
        if (m && (p[n] == 0 || p[n] == '/')) return false;
    }
    return true;
}

// validates one parsed item. false with err set.
static bool item_ok(Item* it, char* err) {
    if (!kr_name_ok(it->name)) { kr_cpy(err, "bad package name in index", 80); return false; }
    if (!it->version[0] || kr_len(it->version) >= 24) { kr_cpy(err, "bad version in index", 80); return false; }
    if (!kr_is_hex64(it->sha256)) { kr_cpy(err, "bad sha256 in index", 80); return false; }
    if (!kr_starts(it->url, "/packages/") || kr_len(it->url) < 12) { kr_cpy(err, "bad url in index", 80); return false; }
    for (int i = 0; it->url[i]; i++) {
        char c = it->url[i];
        if (c == '"' || c == ' ' || c == '\r' || c == '\n' || c == '\\') { kr_cpy(err, "bad url in index", 80); return false; }
    }
    for (int i = 0; it->url[i]; i++) if (it->url[i] == '.' && it->url[i + 1] == '.') { kr_cpy(err, "bad url in index", 80); return false; }
    if (!it->size || it->size > 0x7fffffffffULL) { kr_cpy(err, "bad size in index", 80); return false; }
    if (!it->root[0]) kr_cpy(it->root, "/", sizeof(it->root));
    if (it->root[0] != '/' || (kr_len(it->root) > 1 && !path_ok(it->root))) { kr_cpy(err, "bad root in index", 80); return false; }
    if (it->ninstalls < 1) { kr_cpy(err, "package installs nothing", 80); return false; }
    for (int i = 0; i < it->ninstalls; i++)
        if (!install_path_ok(it->installs[i])) { kr_cpy(err, "bad install path in index", 80); return false; }
    for (int i = 0; i < it->ndeps; i++)
        if (!kr_name_ok(it->deps[i])) { kr_cpy(err, "bad dependency name in index", 80); return false; }
    // chunk layout: one hash for the whole payload, or one per chunk
    if (it->chunk == 0) {
        if (it->size > KR_MAX_CHUNK) { kr_cpy(err, "payload needs chunk hashes", 80); return false; }
        it->nchunks = 1;
    } else {
        uint64_t want = (it->size + it->chunk - 1) / it->chunk;
        if (want == 1) {
            if (it->nchunks > 1) { kr_cpy(err, "chunk count mismatch", 80); return false; }
            it->nchunks = 1;
        } else {
            if ((uint64_t)it->nchunks != want || !it->chunks) { kr_cpy(err, "chunk count mismatch", 80); return false; }
            for (int i = 0; i < it->nchunks; i++)
                if (!kr_is_hex64(it->chunks[i])) { kr_cpy(err, "bad chunk hash in index", 80); return false; }
        }
        if (it->chunk % 512) { kr_cpy(err, "chunk size not a multiple of 512", 80); return false; }
    }
    return true;
}

// signature + index

static bool verify_sig(const uint8_t* idx, uint32_t n, const char* sigtext, int siglen) {
    // "kpkg-sig-1 <keyid> <128 hex>"
    char tmp[256];
    if (siglen <= 0 || siglen >= (int)sizeof(tmp)) return false;
    memcpy(tmp, sigtext, (size_t)siglen);
    tmp[siglen] = 0;
    char* t[3]; int nt = 0;
    char* p = tmp;
    while (*p && nt < 3) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') *p++ = 0;
        if (!*p) break;
        t[nt++] = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    }
    if (*p) *p = 0;       // end of the last token (the newline of the signature file)
    if (nt != 3 || !kr_eq(t[0], "kpkg-sig-1") || kr_len(t[2]) != 128) return false;
    uint8_t sig[64];
    if (!kr_unhex(t[2], sig, 64)) return false;
    for (int k = 0; k < KR_KEY_COUNT + g_nextra; k++) {
        if (k >= KR_KEY_COUNT && !g_mirror_ip) break;      // a boot flag key is only good for a test mirror, never for kurono.satorut.com
        const char* hex = k < KR_KEY_COUNT ? KR_KEYS[k] : g_extra_keys[k - KR_KEY_COUNT];
        uint8_t pub[32];
        if (!kr_unhex(hex, pub, 32)) continue;
        if (Ed25519::Verify(sig, idx, n, pub)) return true;
    }
    return false;
}

static uint32_t read_serial_file() {
    char b[24];
    uint32_t a = 0;
    int n = KVFS::ReadFile(P_SERIAL, b, sizeof(b) - 1);
    if (n > 0) { b[n] = 0; a = (uint32_t)kr_atou(b); }
    uint32_t c = (uint32_t)UIConfig::Int("kpkg.serial", 0);     // survives a reboot without a whole tree save
    return a > c ? a : c;
}

// parses a verified index into items. returns false with err.
static bool parse_index(const char* s, uint32_t n, Item* out, int* count, uint32_t* serial, char* err) {
    J j = { s, s + n };
    jws(j);
    if (j.p >= j.e || *j.p != '{') { kr_cpy(err, "index is not a json object", 80); return false; }
    j.p++;
    uint64_t version = 0, ser = 0;
    int cnt = 0;
    bool have_pk = false;
    char key[24];
    jws(j);
    for (;;) {
        jws(j);
        if (!jstr(j, key, sizeof(key))) { kr_cpy(err, "index json is malformed", 80); return false; }
        jws(j);
        if (j.p >= j.e || *j.p != ':') { kr_cpy(err, "index json is malformed", 80); return false; }
        j.p++;
        jws(j);
        if (kr_eq(key, "version")) { if (!jnum(j, &version)) { kr_cpy(err, "bad index version", 80); return false; } }
        else if (kr_eq(key, "serial")) { if (!jnum(j, &ser)) { kr_cpy(err, "bad index serial", 80); return false; } }
        else if (kr_eq(key, "packages")) {
            have_pk = true;
            if (j.p >= j.e || *j.p != '[') { kr_cpy(err, "bad packages array", 80); return false; }
            j.p++;
            jws(j);
            if (j.p < j.e && *j.p == ']') { j.p++; }
            else for (;;) {
                if (cnt >= KR_MAX_ITEMS) { kr_cpy(err, "index lists too many packages", 80); return false; }
                if (!parse_item(j, &out[cnt], err)) {
                    if (!err[0]) kr_cpy(err, "index package entry is malformed", 80);
                    return false;
                }
                if (!item_ok(&out[cnt], err)) { cnt++; return false; }
                for (int i = 0; i < cnt; i++)
                    if (kr_eq(out[i].name, out[cnt].name)) { kr_cpy(err, "duplicate package in index", 80); cnt++; return false; }
                cnt++;
                jws(j);
                if (j.p >= j.e) { kr_cpy(err, "index json is truncated", 80); return false; }
                if (*j.p == ',') { j.p++; jws(j); continue; }
                if (*j.p == ']') { j.p++; break; }
                kr_cpy(err, "index json is malformed", 80);
                return false;
            }
        } else {
            if (!jskip(j, 0)) { kr_cpy(err, "index json is malformed", 80); return false; }
        }
        jws(j);
        if (j.p >= j.e) { kr_cpy(err, "index json is truncated", 80); return false; }
        if (*j.p == ',') { j.p++; continue; }
        if (*j.p == '}') break;
        kr_cpy(err, "index json is malformed", 80);
        return false;
    }
    if (version != 3) { kr_cpy(err, "index is not format v3", 80); return false; }
    if (!have_pk) { kr_cpy(err, "index has no packages", 80); return false; }
    // dependencies must resolve inside the index
    for (int i = 0; i < cnt; i++)
        for (int d = 0; d < out[i].ndeps; d++) {
            bool f = false;
            for (int k = 0; k < cnt; k++) if (kr_eq(out[k].name, out[i].deps[d])) f = true;
            if (!f) { kr_cpy(err, "a dependency is missing from the index", 80); return false; }
        }
    *count = cnt;
    *serial = (uint32_t)ser;
    return true;
}

// verifies + parses + commits. msg set on failure. nothing changes on failure.
static bool accept_index(const uint8_t* idx, uint32_t n, const char* sig, int siglen, bool write_cache) {
    if (!verify_sig(idx, n, sig, siglen)) {
        set_msg("The repository index signature is invalid: refusing the index (nothing was changed).");
        log2("index signature INVALID", nullptr);
        return false;
    }
    Item* tmp = (Item*)KernelHeap::Alloc(sizeof(Item) * KR_MAX_ITEMS);
    if (!tmp) { set_msg("Not enough memory to read the index."); return false; }
    memset(tmp, 0, sizeof(Item) * KR_MAX_ITEMS);
    char err[96]; err[0] = 0;
    int cnt = 0; uint32_t serial = 0;
    if (!parse_index((const char*)idx, n, tmp, &cnt, &serial, err)) {
        free_chunks(tmp, KR_MAX_ITEMS);
        KernelHeap::Free(tmp);
        char m[160]; int p = kr_pa(m, 0, sizeof(m), "The repository index is unusable: ");
        kr_pa(m, p, sizeof(m), err[0] ? err : "parse error");
        set_msg(m);
        return false;
    }
    uint32_t have = g_serial > read_serial_file() ? g_serial : read_serial_file();
    if (!g_mirror_ip && have < KR_MIN_SERIAL) have = KR_MIN_SERIAL;
    if (serial < have) {
        free_chunks(tmp, KR_MAX_ITEMS);
        KernelHeap::Free(tmp);
        char m[160]; int p = kr_pa(m, 0, sizeof(m), "The repository index is older than one already accepted (serial ");
        p = kr_pu(m, p, sizeof(m), serial);
        p = kr_pa(m, p, sizeof(m), " < ");
        p = kr_pu(m, p, sizeof(m), have);
        kr_pa(m, p, sizeof(m), "): refusing a rollback.");
        set_msg(m);
        return false;
    }
    // commit
    free_chunks(g_items, g_nitems);
    memcpy(g_items, tmp, sizeof(Item) * (size_t)cnt);
    g_nitems = cnt;
    KernelHeap::Free(tmp);          // the chunk arrays now belong to g_items
    g_serial = serial;
    g_loaded = true;
    if (write_cache) {
        ensure_dirs();
        KVFS::WriteFile(P_CACHE_IDX, idx, n);
        KVFS::WriteFile(P_CACHE_SIG, sig, (uint32_t)siglen);
        char b[16]; int p = kr_pu(b, 0, sizeof(b), serial);
        KVFS::WriteFile(P_SERIAL, b, (uint32_t)p);
        UIConfig::SetInt("kpkg.serial", (int)serial, true);
        UIConfig::Save();
    }
    return true;
}

static bool load_cached_locked() {
    int sn = KVFS::GetFileSize(P_CACHE_IDX);
    int gn = KVFS::GetFileSize(P_CACHE_SIG);
    if (sn <= 0 || gn <= 0 || sn > (int)KR_INDEX_MAX || gn > 255) return false;
    uint8_t* idx = (uint8_t*)KernelHeap::Alloc((size_t)sn);
    if (!idx) return false;
    char sig[256];
    bool ok = false;
    if (KVFS::ReadFile(P_CACHE_IDX, idx, (uint32_t)sn) == sn && KVFS::ReadFile(P_CACHE_SIG, sig, 255) == gn)
        ok = accept_index(idx, (uint32_t)sn, sig, gn, false);
    KernelHeap::Free(idx);
    return ok;
}

bool LoadCached() {
    OpGuard g;
    if (!g.ok) return g_loaded;        // an operation is running: the index it uses is already here
    return load_cached_locked();
}

// transport

// kfetch sink: a vfs node whose write hook copies into g_rx
static uint32_t g_sink_hi = 0;
static int kr_sink_write(KVFSNode*, uint32_t off, uint32_t len, const uint8_t* buf) {
    if (!g_rx || off + len > KR_RX_CAP) return KVFS_ERR_NO_MEM;
    memcpy(g_rx + off, buf, len);
    if (off + len > g_sink_hi) g_sink_hi = off + len;
    return (int)len;
}

static bool ensure_rx() {
    if (g_rx) return true;
    g_rx = (uint8_t*)KernelHeap::Alloc(KR_RX_CAP);
    return g_rx != nullptr;
}

static bool header_has(const char* h, int hn, const char* name, char* val, int vmax) {
    int nl = kr_len(name);
    for (int i = 0; i + nl < hn; i++) {
        if (i > 0 && h[i - 1] != '\n') continue;
        bool m = true;
        for (int k = 0; k < nl; k++) {
            char a = h[i + k], b = name[k];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) { m = false; break; }
        }
        if (!m || h[i + nl] != ':') continue;
        int q = i + nl + 1;
        while (q < hn && (h[q] == ' ' || h[q] == '\t')) q++;
        int o = 0;
        while (q < hn && h[q] != '\r' && h[q] != '\n' && o < vmax - 1) val[o++] = h[q++];
        val[o] = 0;
        return true;
    }
    return false;
}

// plain http through the kernel tcp stack. ranged: Range: bytes=first-(first+want-1) and a 206 (or a
// 200 when first is 0) with exactly `want` bytes; not ranged: the whole body, up to the buffer.
static bool tcp_get(uint32_t ip, uint16_t port, const char* host, const char* path, uint64_t first,
                    uint32_t want, bool ranged, char* why, int whymax) {
    if (!TCPStack::IsUp()) { kr_cpy(why, "the network is not up", whymax); return false; }
    int sock = TCPStack::Socket(SOCK_STREAM);
    if (sock < 0) { kr_cpy(why, "no free tcp socket", whymax); return false; }
    if (!TCPStack::Connect(sock, ip, port)) {
        TCPStack::Close(sock);
        kr_cpy(why, "tcp connect failed", whymax);
        return false;
    }
    char req[420];
    int rp = kr_pa(req, 0, sizeof(req), "GET ");
    rp = kr_pa(req, rp, sizeof(req), path);
    rp = kr_pa(req, rp, sizeof(req), " HTTP/1.1\r\nHost: ");
    rp = kr_pa(req, rp, sizeof(req), host);
    if (ranged) {
        rp = kr_pa(req, rp, sizeof(req), "\r\nRange: bytes=");
        rp = kr_pu(req, rp, sizeof(req), first);
        rp = kr_pc(req, rp, sizeof(req), '-');
        rp = kr_pu(req, rp, sizeof(req), first + want - 1);
    }
    rp = kr_pa(req, rp, sizeof(req), "\r\nUser-Agent: Kurono-kpkg/3\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n");
    if (TCPStack::Send(sock, req, rp) != rp) {
        TCPStack::Close(sock);
        kr_cpy(why, "tcp send failed", whymax);
        return false;
    }
    uint32_t total = 0;
    int hdr_end = -1;
    int status = 0;
    int64_t clen = -1;
    uint32_t last_progress = Timer::GetTicks();
    bool ok = false;
    kr_cpy(why, "download stalled", whymax);
    for (;;) {
        if (KuronoShell::IsCommandCancelRequested()) { kr_cpy(why, "interrupted", whymax); break; }
        if ((uint32_t)(Timer::GetTicks() - last_progress) > 12000u) break;
        TCPStack::Tick();
        pump();
        if (total >= KR_RX_CAP) { kr_cpy(why, "response too large", whymax); break; }
        int got = TCPStack::Recv(sock, g_rx + total, (int)(KR_RX_CAP - total));
        if (got < 0) { kr_cpy(why, "tcp receive failed", whymax); break; }
        if (got == 0) {
            if (TCPStack::IsPeerClosed(sock)) {
                // closed: fine when we have everything, else a short read
                if (hdr_end >= 0 && clen >= 0 && (int64_t)(total - hdr_end) >= clen) { ok = true; }
                else kr_cpy(why, "connection closed early", whymax);
                break;
            }
            // kpkg-daemon shares the gui's cpu: sleep the millisecond
            KernelProcesses::SvcNap(1);
            continue;
        }
        total += (uint32_t)got;
        last_progress = Timer::GetTicks();
        if (hdr_end < 0) {
            for (uint32_t i = 0; i + 3 < total && i < 8192; i++) {
                if (g_rx[i] == '\r' && g_rx[i + 1] == '\n' && g_rx[i + 2] == '\r' && g_rx[i + 3] == '\n') { hdr_end = (int)i + 4; break; }
            }
            if (hdr_end >= 0) {
                const char* h = (const char*)g_rx;
                if (hdr_end < 12 || !kr_starts(h, "HTTP/1.")) { kr_cpy(why, "not an http response", whymax); break; }
                int q = 8; while (h[q] == ' ') q++;
                status = (int)kr_atou(h + q);
                char v[64];
                if (header_has(h, hdr_end, "transfer-encoding", v, sizeof(v)) && v[0] == 'c') { kr_cpy(why, "chunked responses are not supported", whymax); break; }
                if (header_has(h, hdr_end, "content-length", v, sizeof(v))) clen = (int64_t)kr_atou(v);
                bool good = ranged ? (status == 206 || (status == 200 && first == 0)) : (status == 200);
                if (!good) {
                    char m[64]; int p = kr_pa(m, 0, sizeof(m), "http ");
                    p = kr_pu(m, p, sizeof(m), (uint64_t)status);
                    kr_cpy(why, m, whymax);
                    break;
                }
                if (clen < 0) { kr_cpy(why, "no content-length", whymax); break; }
                if (ranged && status == 206 && (uint64_t)clen != want) { kr_cpy(why, "short or long range answer", whymax); break; }
                if (ranged && status == 200 && (uint64_t)clen < want) { kr_cpy(why, "short answer", whymax); break; }
                if (!ranged && clen > (int64_t)(KR_RX_CAP - hdr_end)) { kr_cpy(why, "answer too large", whymax); break; }
            }
        }
        if (hdr_end >= 0) {
            uint32_t need = ranged ? want : (uint32_t)clen;
            if (total - (uint32_t)hdr_end >= need) { ok = true; break; }
        }
    }
    TCPStack::Close(sock);
    if (!ok) return false;
    g_body = g_rx + hdr_end;
    g_body_len = ranged ? want : (uint32_t)clen;
    return true;
}

static int run_kfetch(const char* range, const char* url, const char* hostip, char* why, int whymax) {
    static const char* sink = "/system/stage/kpkg3-sink";
    why[0] = 0;
    if (!KVFS::Exists("/usr/bin/kfetch")) return -1;
    if (!Userspace::IsReady()) Userspace::Init();
    KVFS::Mkdirs("/system/stage");
    KVFS::Unlink(sink);
    KVFS::CreateFile(sink);
    KVFSNode* node = KVFS::Resolve(sink);
    if (!node) return -1;
    node->dev_write = kr_sink_write;
    g_sink_hi = 0;
    Process* proc = ElfLoader::LoadELF64FromVFS("/usr/bin/kfetch", "kfetch");
    if (!proc) { node->dev_write = nullptr; KVFS::Unlink(sink); return -1; }
    const char* av[8]; int ac = 0;
    av[ac++] = "kfetch"; av[ac++] = "-q";
    if (range) { av[ac++] = "-r"; av[ac++] = range; }
    av[ac++] = url; av[ac++] = sink; av[ac] = nullptr;
    char hip[40];
    const char* envp[4]; int ne = 0;
    envp[ne++] = "PATH=/usr/bin"; envp[ne++] = "HOME=/root";
    if (hostip) {
        int p = kr_pa(hip, 0, sizeof(hip), "KFETCH_HOST_IP=");
        kr_pa(hip, p, sizeof(hip), hostip);
        envp[ne++] = hip;
    }
    envp[ne] = nullptr;
    LinuxSyscall::ClearConsoleOutput();
    AdminGate::StageLease lease(proc->pid);
    int rc = Userspace::RunProcessWithArgs(proc, av, envp);
    int n = LinuxSyscall::ReadConsoleOutput(why, whymax - 1);
    if (n < 0) n = 0;
    why[n] = 0;
    for (int i = 0; i < n; i++) if (why[i] == '\n' || why[i] == '\r') why[i] = ' ';
    Scheduler::DestroyProcess(proc);
    node->dev_write = nullptr;
    KVFS::Unlink(sink);
    return rc;
}

static bool kf_get(const char* hostip, const char* path, uint64_t first, uint32_t want, bool ranged,
                   char* why, int whymax) {
    char url[300];
    int u = kr_pa(url, 0, sizeof(url), "https://");
    u = kr_pa(url, u, sizeof(url), KR_HOST);
    u = kr_pa(url, u, sizeof(url), path);
    char rng[48];
    const char* r = nullptr;
    if (ranged) {
        int p = kr_pu(rng, 0, sizeof(rng), first);
        p = kr_pc(rng, p, sizeof(rng), '-');
        kr_pu(rng, p, sizeof(rng), first + want - 1);
        r = rng;
    }
    int rc = run_kfetch(r, url, hostip, why, whymax);
    if (rc == -1) { kr_cpy(why, "no kfetch helper", whymax); return false; }
    if (rc != 0) {
        if (!why[0]) kr_cpy(why, "https download failed", whymax);
        return false;
    }
    if (ranged && g_sink_hi != want) { kr_cpy(why, "https range came back short", whymax); return false; }
    if (!ranged && g_sink_hi == 0) { kr_cpy(why, "empty answer", whymax); return false; }
    g_body = g_rx;
    g_body_len = g_sink_hi;
    return true;
}

// tries each endpoint once, the one that worked last first. true: g_body/g_body_len hold the bytes.
static bool net_get(const char* path, uint64_t first, uint32_t want, bool ranged, char* why, int whymax) {
    if (!ensure_rx()) { kr_cpy(why, "out of memory", whymax); return false; }
    char lastwhy[120]; lastwhy[0] = 0;
    if (g_mirror_ip) {
        char hostport[40];
        kr_cpy(hostport, "kpkg-mirror", sizeof(hostport));
        return tcp_get(g_mirror_ip, g_mirror_port, hostport, path, first, want, ranged, why, whymax);
    }
    // 0: https via dns, 1: https to the origin address (certificate still checked for the host name),
    // 2: plain http (integrity comes from the signature, not from the transport)
    for (int t = 0; t < 3; t++) {
        int ep = (g_ep_pref + t) % 3;
        bool ok = false;
        if (ep == 0) ok = kf_get(nullptr, path, first, want, ranged, why, whymax);
        else if (ep == 1) ok = kf_get(KR_ORIGIN_IP_TEXT, path, first, want, ranged, why, whymax);
        else {
            IPv4Address r;
            if (Network::Resolve(KR_HOST, &r)) {
                uint32_t ip = TCPStack::MakeIP(r.bytes[0], r.bytes[1], r.bytes[2], r.bytes[3]);
                ok = tcp_get(ip, 80, KR_HOST, path, first, want, ranged, why, whymax);
            }
            if (!ok) ok = tcp_get(KR_ORIGIN_IP, 80, KR_HOST, path, first, want, ranged, why, whymax);
        }
        if (ok) { g_ep_pref = ep; return true; }
        kr_cpy(lastwhy, why, sizeof(lastwhy));
        if (KuronoShell::IsCommandCancelRequested()) break;
    }
    kr_cpy(why, lastwhy, whymax);
    return false;
}

// test rig: a plain GET on the mirror (switches what the mirror serves). only with kurono.kpkg.repo set.
bool MirrorControl(const char* path) {
    if (!g_mirror_ip || !ensure_rx()) return false;
    char why[80];
    return tcp_get(g_mirror_ip, g_mirror_port, "kpkg-mirror", path, 0, 0, false, why, sizeof(why));
}

static bool fetch_locked(const char* path, uint64_t first, uint32_t want, bool ranged, uint8_t* dst,
                         uint32_t cap, uint32_t* len, char* why, int whymax) {
    OpGuard g;
    if (!g.ok) { kr_cpy(why, "another download is running", whymax); return false; }
    if (!net_get(path, first, want, ranged, why, whymax)) return false;
    if (g_body_len > cap) { kr_cpy(why, "answer too large", whymax); return false; }
    memcpy(dst, g_body, g_body_len);
    if (len) *len = g_body_len;
    return true;
}
bool Fetch(const char* path, uint8_t* dst, uint32_t cap, uint32_t* len, char* why, int whymax) {
    return fetch_locked(path, 0, 0, false, dst, cap, len, why, whymax);
}
bool FetchRange(const char* path, uint64_t first, uint32_t want, uint8_t* dst, char* why, int whymax) {
    uint32_t got = 0;
    if (want > KR_MAX_CHUNK) return false;
    if (!fetch_locked(path, first, want, true, dst, want, &got, why, whymax)) return false;
    return got == want;
}
bool VerifyDetached(const uint8_t* data, uint32_t n, const char* sigtext, int siglen) {
    return verify_sig(data, n, sigtext, siglen);
}

// sync

// with no network, a download fails at once instead of trying every endpoint three
// times and leaving a half-made install. with a link but no address yet it waits up to
// 15 s for dhcp. kurono.kpkg.netcheck=0 turns it off.
static bool net_ready(char* why, int whymax) {
    if (ls_boot_flag("kurono.kpkg.netcheck=0")) return true;
    if (!TCPStack::IsUp()) { kr_cpy(why, "no network connection; connect to Wi-Fi or a cable and try again", whymax); return false; }
    uint32_t t0 = Timer::GetTicks();
    while (TCPStack::GetIP() == 0) {
        if ((uint32_t)(Timer::GetTicks() - t0) >= 15000u || KuronoShell::IsCommandCancelRequested()) {
            kr_cpy(why, "the network gave no address yet; try again in a moment", whymax);
            return false;
        }
        TCPStack::Tick();
        Scheduler::SleepMs(100);
    }
    return true;
}

static bool sync_locked() {
    g_fail = 0;
    ensure_dirs();
    {
        char nw[120];
        if (!net_ready(nw, sizeof(nw))) {
            char m[200]; int p = kr_pa(m, 0, sizeof(m), "Could not fetch the signed package index: ");
            p = kr_pa(m, p, sizeof(m), nw);
            kr_pa(m, p, sizeof(m), ".");
            set_msg(m);
            g_fail = 1;
            set_prog(nullptr, "failed", 0, 0);
            return false;
        }
    }
    set_prog("repository", "index", 0, 0);
    char why[160];
    why[0] = 0;
    char sig[260];
    bool fetched_once = false, good = false;
    for (int attempt = 0; attempt < 3 && !good; attempt++) {
        if (attempt) kr_wait(500u);
        if (!net_get(KR_INDEX, 0, 0, false, why, sizeof(why))) continue;
        if (g_body_len == 0 || g_body_len > KR_INDEX_MAX) { kr_cpy(why, "index size is wrong", sizeof(why)); continue; }
        uint8_t* idx = (uint8_t*)KernelHeap::Alloc(g_body_len);
        if (!idx) { set_msg("Not enough memory for the index."); set_prog(nullptr, "failed", 0, 0); return false; }
        memcpy(idx, g_body, g_body_len);
        uint32_t idx_n = g_body_len;
        if (!net_get(KR_INDEX_SIG, 0, 0, false, why, sizeof(why))) { KernelHeap::Free(idx); continue; }
        if (g_body_len == 0 || g_body_len > 255) { kr_cpy(why, "signature size is wrong", sizeof(why)); KernelHeap::Free(idx); continue; }
        memcpy(sig, g_body, g_body_len);
        int sig_n = (int)g_body_len;
        sig[sig_n] = 0;
        fetched_once = true;
        // verified here, inside the retry: a byte flipped on the wire looks exactly like a forged index, and a
        // second fetch tells the two apart (a forgery fails the same way three times)
        good = accept_index(idx, idx_n, sig, sig_n, true);
        KernelHeap::Free(idx);
    }
    if (!good) {
        if (!fetched_once) {
            char m[200]; int p = kr_pa(m, 0, sizeof(m), "Could not fetch the signed package index (");
            p = kr_pa(m, p, sizeof(m), why);
            kr_pa(m, p, sizeof(m), "). A repository without index.json.sig is the old unsigned format and is not trusted for installs.");
            set_msg(m);
            g_fail = 1;
        } else {
            g_fail = 2;                 // accept_index left its reason in the message
        }
        set_prog(nullptr, "failed", 0, 0);
        return false;
    }
    char m[160]; int p = kr_pa(m, 0, sizeof(m), "Synced ");
    p = kr_pu(m, p, sizeof(m), (uint64_t)g_nitems);
    p = kr_pa(m, p, sizeof(m), " packages (signed index, serial ");
    p = kr_pu(m, p, sizeof(m), g_serial);
    kr_pa(m, p, sizeof(m), ").");
    set_msg(m);
    set_prog(nullptr, "idle", 0, 0);
    return true;
}

bool Sync(bool force_net) {
    (void)force_net;
    OpGuard g;
    if (!g.ok) { set_msg("Another package operation is running; try again when it finishes."); return false; }
    return sync_locked();
}

// installed records

static void inst_save() {
    ensure_dirs();
    char* b = (char*)KernelHeap::Alloc(48 * 1024);
    if (!b) return;
    int p = 0, m = 48 * 1024;
    for (int i = 0; i < g_ninst; i++) {
        p = kr_pa(b, p, m, g_inst[i].name); p = kr_pc(b, p, m, '\t');
        p = kr_pa(b, p, m, g_inst[i].version); p = kr_pc(b, p, m, '\t');
        for (int k = 0; k < g_inst[i].ninstalls; k++) { if (k) p = kr_pc(b, p, m, ';'); p = kr_pa(b, p, m, g_inst[i].installs[k]); }
        p = kr_pc(b, p, m, '\t');
        for (int k = 0; k < g_inst[i].ndeps; k++) { if (k) p = kr_pc(b, p, m, ','); p = kr_pa(b, p, m, g_inst[i].deps[k]); }
        p = kr_pc(b, p, m, '\n');
    }
    KVFS::WriteFile(P_INSTALLED, b, (uint32_t)p);
    KernelHeap::Free(b);
}

static volatile int g_inst_state = 0;     // 0 not loaded, 1 loading, 2 loaded

static void inst_load_file() {
    g_inst_loaded = true;
    g_ninst = 0;
    int n = KVFS::GetFileSize(P_INSTALLED);
    if (n <= 0 || n > 48 * 1024) return;
    char* b = (char*)KernelHeap::Alloc((size_t)n + 1);
    if (!b) return;
    int got = KVFS::ReadFile(P_INSTALLED, b, (uint32_t)n);
    if (got < 0) got = 0;
    b[got] = 0;
    int i = 0;
    while (i < got && g_ninst < KR_MAX_ITEMS) {
        // one line: name TAB version TAB path;path TAB dep,dep
        int ls = i;
        while (i < got && b[i] != '\n') i++;
        int le = i;
        if (i < got) i++;
        if (le <= ls) continue;
        Installed* r = &g_inst[g_ninst];
        memset(r, 0, sizeof(*r));
        int f = 0, tokstart = ls;
        for (int k = ls; k <= le; k++) {
            bool at_end = (k == le);
            char c = at_end ? '\t' : b[k];
            bool sep = (f == 2 && c == ';') || (f == 3 && c == ',');
            if (c != '\t' && !sep) continue;
            int tl = k - tokstart;
            char tok[96];
            if (tl > 95) tl = 95;
            for (int q = 0; q < tl; q++) tok[q] = b[tokstart + q];
            tok[tl] = 0;
            if (f == 0) kr_cpy(r->name, tok, KR_NAME_LEN);
            else if (f == 1) kr_cpy(r->version, tok, 24);
            else if (f == 2 && tl && r->ninstalls < KR_MAX_INSTALLS) kr_cpy(r->installs[r->ninstalls++], tok, 96);
            else if (f == 3 && tl && r->ndeps < KR_MAX_DEPS) kr_cpy(r->deps[r->ndeps++], tok, KR_NAME_LEN);
            tokstart = k + 1;
            if (c == '\t') f++;
        }
        bool paths_ok = true;
        for (int q = 0; q < r->ninstalls; q++) if (!install_path_ok(r->installs[q])) paths_ok = false;
        if (kr_name_ok(r->name) && r->version[0] && paths_ok && r->ninstalls > 0) g_ninst++;
    }
    KernelHeap::Free(b);
}

static void inst_load() {
    if (__atomic_load_n(&g_inst_state, __ATOMIC_ACQUIRE) == 2) return;
    if (__atomic_exchange_n(&g_inst_state, 1, __ATOMIC_ACQUIRE) == 1) {
        while (__atomic_load_n(&g_inst_state, __ATOMIC_ACQUIRE) == 1) { __asm__ __volatile__("pause"); }   // another cpu is reading the file
        return;
    }
    inst_load_file();
    __atomic_store_n(&g_inst_state, 2, __ATOMIC_RELEASE);
}

void g_inst_reload_for_test() { g_inst_state = 0; inst_load(); }

const Installed* InstalledFind(const char* name) {
    inst_load();
    for (int i = 0; i < g_ninst; i++) if (kr_eq(g_inst[i].name, name)) return &g_inst[i];
    return nullptr;
}
int InstalledCount() { inst_load(); return g_ninst; }
const Installed* InstalledAt(int i) { inst_load(); return (i >= 0 && i < g_ninst) ? &g_inst[i] : nullptr; }

static void inst_set(const Item* it) {
    inst_load();
    Installed* r = nullptr;
    for (int i = 0; i < g_ninst; i++) if (kr_eq(g_inst[i].name, it->name)) r = &g_inst[i];
    if (!r) {
        if (g_ninst >= KR_MAX_ITEMS) return;
        r = &g_inst[g_ninst++];
    }
    memset(r, 0, sizeof(*r));
    kr_cpy(r->name, it->name, KR_NAME_LEN);
    kr_cpy(r->version, it->version, 24);
    for (int i = 0; i < it->ninstalls; i++) kr_cpy(r->installs[i], it->installs[i], 96);
    r->ninstalls = it->ninstalls;
    for (int i = 0; i < it->ndeps; i++) kr_cpy(r->deps[i], it->deps[i], KR_NAME_LEN);
    r->ndeps = it->ndeps;
    inst_save();
}

static void inst_drop(const char* name) {
    inst_load();
    for (int i = 0; i < g_ninst; i++) {
        if (!kr_eq(g_inst[i].name, name)) continue;
        for (int k = i; k + 1 < g_ninst; k++) g_inst[k] = g_inst[k + 1];
        g_ninst--;
        break;
    }
    inst_save();
}

int VersionCompare(const char* a, const char* b) {
    while (*a || *b) {
        if ((*a >= '0' && *a <= '9') && (*b >= '0' && *b <= '9')) {
            uint64_t x = 0, y = 0;
            while (*a >= '0' && *a <= '9') { x = x * 10 + (uint64_t)(*a - '0'); a++; }
            while (*b >= '0' && *b <= '9') { y = y * 10 + (uint64_t)(*b - '0'); b++; }
            if (x != y) return x < y ? -1 : 1;
        } else {
            if (*a != *b) return (unsigned char)*a < (unsigned char)*b ? -1 : 1;
            if (!*a) break;
            a++; b++;
        }
    }
    return 0;
}

static bool journal_exists(const Item* it);

// a journal of any version, or a tree with no file in it, is not considered built in,
// so a failed or cancelled install can be retried. kurono.kpkg.oldbuiltin=1 uses the
// plain path check.
static bool old_builtin() {
    static int on = -1;
    if (on < 0) on = ls_boot_flag("kurono.kpkg.oldbuiltin=1") ? 1 : 0;
    return on == 1;
}

static bool any_file_cb(void* ctx, const char*, const KVFSEntry& e, int) {
    if (e.type == KVFS_DIR || e.type == KVFS_MOUNTPOINT) return true;
    *(bool*)ctx = true;
    return false;
}

static bool has_a_file(const char* path) {
    KVFSStatInfo si;
    if (KVFS::StatInfo(path, &si, true) != KVFS_OK) return false;
    if (si.type != KVFS_DIR && si.type != KVFS_MOUNTPOINT) return true;
    bool found = false;
    VfsWalk::Walk(path, 0, any_file_cb, &found);
    return found;
}

static void journal_path(const char* name, char* out, int m);

bool HalfInstalled(const char* name) {
    if (old_builtin() || !name || !kr_name_ok(name)) return false;
    char jp[96]; journal_path(name, jp, sizeof(jp));
    return KVFS::Exists(jp);
}

void DropHalf(const char* name) {
    if (!name || !kr_name_ok(name)) return;
    char jp[96]; journal_path(name, jp, sizeof(jp));
    KVFS::Unlink(jp);
}

bool IsBuiltIn(const Item* it) {
    if (!it || InstalledFind(it->name)) return false;
    if (journal_exists(it) || HalfInstalled(it->name)) return false;       // half installed, not built in
    for (int i = 0; i < it->ninstalls; i++)
        if (old_builtin() ? !KVFS::Exists(it->installs[i]) : !has_a_file(it->installs[i])) return false;
    return it->ninstalls > 0;
}

int PendingUpdates() {
    inst_load();
    int n = 0;
    for (int i = 0; i < g_ninst; i++) {
        const Item* it = Find(g_inst[i].name);
        if (it && VersionCompare(it->version, g_inst[i].version) > 0) n++;
    }
    return n;
}

// tar unpacker

static PostHook g_post_hook = nullptr;
void SetPostHook(PostHook h) { g_post_hook = h; g_post_hook_set = true; }

struct Ex {
    const Item* it;
    uint8_t  hdr[512];
    int      hdr_fill;
    bool     in_body;
    uint64_t body_size, body_got;
    uint32_t pad;
    char     path[KVFS_MAX_PATH];
    bool     skip;
    bool     is_file;
    uint32_t mode;
    bool     eof;
    bool     err;
    char     errmsg[100];
    int      files;
    char     list[96];      // file that receives the path of every file and link unpacked ("" = none)
    uint64_t clean_at;      // offset (in the whole payload) of the last point where no entry was open
    int      last_clean_in_buf;   // offset inside the last fed buffer of that point (-1 none)
};

static uint64_t oct(const uint8_t* s, int n) {
    uint64_t v = 0;
    int i = 0;
    while (i < n && (s[i] == ' ')) i++;
    for (; i < n && s[i] >= '0' && s[i] <= '7'; i++) v = v * 8 + (uint64_t)(s[i] - '0');
    return v;
}

static void ex_fail(Ex* x, const char* m) { if (!x->err) { x->err = true; kr_cpy(x->errmsg, m, sizeof(x->errmsg)); } }

// the length of the declared install path that holds `path` (equal or a parent), -1 when none does
static int under_install(const Item* it, const char* path) {
    for (int i = 0; i < it->ninstalls; i++) {
        const char* ip = it->installs[i];
        int il = kr_len(ip);
        bool under = true;
        for (int k = 0; k < il; k++) if (path[k] != ip[k]) { under = false; break; }
        if (under && (path[il] == 0 || path[il] == '/')) return il;
    }
    return -1;
}

// no component below the install path may be a symlink: a link in the archive (or one already there) could
// otherwise carry later entries out of the install paths
static bool no_link_below(const char* path, int il) {
    PathBuf pre;
    if (!pre.ok()) return false;
    for (int q = il + 1; path[q]; q++) {
        if (path[q] != '/') continue;
        memcpy(pre, path, (size_t)q);
        pre[q] = 0;
        KVFSStatInfo si;
        if (KVFS::StatInfo(pre, &si, true) == KVFS_OK && si.type == KVFS_SYMLINK) return false;
    }
    return true;
}

// maps a raw archive name onto its destination. false: skip the entry; sets x->err on a bad name.
static bool ex_map(Ex* x, const char* raw, char* out) {
    const char* n = raw;
    while (n[0] == '.' && n[1] == '/') n += 2;
    if (n[0] == '/') { ex_fail(x, "absolute path in archive"); return false; }
    // components
    int strip = x->it->strip;
    const char* q = n;
    while (strip > 0) {
        const char* s = q;
        while (*s && *s != '/') s++;
        if (!*s) return false;             // the stripped top level directory itself
        q = s + 1;
        while (*q == '/') q++;
        strip--;
    }
    if (!*q) return false;
    // validate the rest
    for (const char* c = q; *c; ) {
        const char* s = c;
        while (*s && *s != '/') s++;
        int cl = (int)(s - c);
        if (cl == 0 && *s) { c = s + 1; continue; }     // "a//b" folds
        if (cl == 1 && c[0] == '.') { ex_fail(x, "dot component in archive path"); return false; }
        if (cl == 2 && c[0] == '.' && c[1] == '.') { ex_fail(x, "dotdot in archive path"); return false; }
        c = *s ? s + 1 : s;
    }
    int p = kr_pa(out, 0, KVFS_MAX_PATH, x->it->root);
    if (p > 0 && out[p - 1] != '/') p = kr_pc(out, p, KVFS_MAX_PATH, '/');
    int pre = p;
    for (const char* c = q; *c; c++) {
        if (*c == '/' && (c[1] == '/' || c[1] == 0)) continue;
        if (p >= KVFS_MAX_PATH - 2) { ex_fail(x, "archive path too long"); return false; }
        out[p++] = *c;
    }
    out[p] = 0;
    if (p == pre) return false;
    // must sit at or under a declared install path, with no symlink in between
    int il = under_install(x->it, out);
    if (il < 0) { ex_fail(x, "archive entry outside the package's install paths"); return false; }
    if (!no_link_below(out, il)) { ex_fail(x, "archive entry goes through a symbolic link"); return false; }
    return true;
}

static void ex_mkparent(const char* full) {
    PathBuf dir;
    if (!dir.ok()) return;
    int last = -1;
    for (int i = 0; full[i]; i++) if (full[i] == '/') last = i;
    if (last > 0) { for (int i = 0; i < last; i++) dir[i] = full[i]; dir[last] = 0; KVFS::Mkdirs(dir); }
}

static void ex_listed(Ex* x, const char* path) {
    if (!x->list[0]) return;
    int n = kr_len(path);
    PathBuf line(KVFS_MAX_PATH + 2);
    if (!line.ok()) return;
    memcpy(line, path, (size_t)n);
    line[n] = '\n';
    KVFS::AppendFile(x->list, line, (uint32_t)n + 1);
}

// consumes len bytes. x->last_clean_in_buf is left at the last offset in this buffer where the unpacker held no
// open entry (== len when it ends clean).
static void ex_feed(Ex* x, const uint8_t* d, uint32_t len) {
    uint32_t off = 0;
    x->last_clean_in_buf = -1;
    if (!x->in_body && x->hdr_fill == 0) x->last_clean_in_buf = 0;
    uint32_t next_yield = 262144u;
    while (off < len && !x->err) {
        if (x->eof) { off = len; break; }
        if (off >= next_yield) { KernelProcesses::SvcResched(); next_yield = off + 262144u; }
        if (!x->in_body) {
            uint32_t need = 512 - (uint32_t)x->hdr_fill;
            uint32_t take = len - off < need ? len - off : need;
            memcpy(x->hdr + x->hdr_fill, d + off, take);
            x->hdr_fill += (int)take;
            off += take;
            if (x->hdr_fill < 512) break;
            x->hdr_fill = 0;
            bool zero = true;
            for (int i = 0; i < 512; i++) if (x->hdr[i]) { zero = false; break; }
            if (zero) { x->eof = true; x->last_clean_in_buf = (int)off; continue; }
            // ustar checksum
            uint32_t sum = 0;
            for (int i = 0; i < 512; i++) sum += (i >= 148 && i < 156) ? 32u : x->hdr[i];
            if ((uint64_t)sum != oct(x->hdr + 148, 8)) { ex_fail(x, "archive header checksum is wrong"); break; }
            char name[260];
            int nl = 0;
            if (x->hdr[345]) {                 // ustar prefix
                for (int i = 0; i < 155 && x->hdr[345 + i]; i++) name[nl++] = (char)x->hdr[345 + i];
                name[nl++] = '/';
            }
            for (int i = 0; i < 100 && x->hdr[i]; i++) name[nl++] = (char)x->hdr[i];
            name[nl] = 0;
            char typ = (char)x->hdr[156];
            uint64_t fsize = oct(x->hdr + 124, 12);
            x->mode = (uint32_t)oct(x->hdr + 100, 8) & 07777;
            x->body_size = fsize; x->body_got = 0;
            x->pad = (uint32_t)((512 - (fsize & 511)) & 511);
            x->skip = false; x->is_file = false;
            if (typ == 'L' || typ == 'K') { ex_fail(x, "gnu long names are not supported"); break; }
            if (typ == '1') { ex_fail(x, "hard links are not supported"); break; }
            if (typ == 'x' || typ == 'g' || typ == 'X') x->skip = true;
            else if (typ == '5') {
                if (ex_map(x, name, x->path)) KVFS::Mkdirs(x->path);
                else if (x->err) break;
                x->skip = true; fsize = 0; x->body_size = 0; x->pad = 0;
            } else if (typ == '2') {
                if (ex_map(x, name, x->path)) {
                    char target[104];
                    int tl = 0;
                    while (tl < 100 && x->hdr[157 + tl]) { target[tl] = (char)x->hdr[157 + tl]; tl++; }
                    target[tl] = 0;
                    ex_mkparent(x->path);
                    KVFS::Unlink(x->path);
                    KVFS::Symlink(x->path, target);
                    ex_listed(x, x->path);
                    x->files++;
                } else if (x->err) break;
                x->skip = true; x->body_size = 0; x->pad = 0;
            } else if (typ == '0' || typ == 0 || typ == '7') {
                if (!ex_map(x, name, x->path)) { if (x->err) break; x->skip = true; }
                else {
                    if (fsize > 0x7fffffffULL) { ex_fail(x, "a file in the archive is too large"); break; }
                    ex_mkparent(x->path);
                    KVFS::Unlink(x->path);
                    if (KVFS::CreateFile(x->path, (uint16_t)(x->mode ? x->mode : 0644)) != KVFS_OK) { ex_fail(x, "out of space: could not create a file"); break; }
                    x->is_file = true;
                    ex_listed(x, x->path);
                }
            } else {
                x->skip = true;                // devices, fifos: drop
            }
            if (x->body_size > 0 || x->pad > 0) x->in_body = true;
            else {
                if (x->is_file) { KVFS::Chmod(x->path, (uint16_t)x->mode); x->files++; x->is_file = false; }
                x->last_clean_in_buf = (int)off;
            }
            continue;
        }
        if (x->body_got < x->body_size) {
            uint64_t remain = x->body_size - x->body_got;
            uint32_t take = (uint64_t)(len - off) < remain ? len - off : (uint32_t)remain;
            if (x->is_file && !x->skip) {
                if (KVFS::AppendFile(x->path, d + off, take) != KVFS_OK) { ex_fail(x, "out of memory writing a file"); break; }
            }
            x->body_got += take;
            off += take;
            if (x->body_got == x->body_size && x->is_file && !x->skip) {
                KVFS::Chmod(x->path, (uint16_t)x->mode);
                x->files++;
                x->is_file = false;
            }
        } else if (x->pad) {
            uint32_t take = len - off < x->pad ? len - off : x->pad;
            x->pad -= take;
            off += take;
        }
        if (x->body_got >= x->body_size && x->pad == 0) {
            x->in_body = false;
            x->last_clean_in_buf = (int)off;
        }
    }
    if (!x->in_body && x->hdr_fill == 0 && !x->err) x->last_clean_in_buf = (int)len;
}

// install / remove

static void journal_path(const char* name, char* out, int m) {
    int p = kr_pa(out, 0, m, P_PARTIAL);
    p = kr_pc(out, p, m, '/');
    kr_pa(out, p, m, name);
}

// the checkpoint of an interrupted install. clean: the last offset where no archive entry was open.
// mid: when a regular file was part way through at a chunk end, the offset of that chunk end plus the state
// to carry on writing the same file (the bytes already written are still in the file tree).
struct Ckpt {
    uint64_t clean = 0;
    uint64_t mid = 0;      // 0: none
    uint32_t mode = 0;
    uint64_t body_size = 0, body_got = 0;
    uint32_t pad = 0;
    PathBuf  path;
};

static bool journal_read(const Item* it, Ckpt* c) {
    c->clean = 0; c->mid = 0; c->mode = 0; c->body_size = c->body_got = 0; c->pad = 0; c->path[0] = 0;
    char jp[96]; journal_path(it->name, jp, sizeof(jp));
    PathBuf b(KVFS_MAX_PATH + 200);
    if (!b.ok() || !c->path.ok()) return false;
    int n = KVFS::ReadFile(jp, b, (uint32_t)b.cap - 1);
    if (n <= 0) return false;
    b[n] = 0;
    // "<version> <sha256> <clean> <mid> <mode> <size> <got> <pad> <path>"
    char* f[9]; int nf = 0;
    char* p = b;
    while (nf < 8) {
        f[nf++] = p;
        while (*p && *p != ' ') p++;
        if (!*p) return false;
        *p++ = 0;
    }
    f[8] = p;      // the rest of the line is the path
    if (!kr_eq(f[0], it->version) || !kr_eq(f[1], it->sha256)) return false;
    c->clean = kr_atou(f[2]);
    c->mid = kr_atou(f[3]);
    c->mode = (uint32_t)kr_atou(f[4]);
    c->body_size = kr_atou(f[5]);
    c->body_got = kr_atou(f[6]);
    c->pad = (uint32_t)kr_atou(f[7]);
    kr_cpy(c->path, f[8], KVFS_MAX_PATH);
    if (c->clean >= it->size || (c->clean & 511)) return false;
    if (c->mid && (c->mid >= it->size || !c->path[0])) c->mid = 0;
    return true;
}

static bool journal_exists(const Item* it) {
    Ckpt c;
    return journal_read(it, &c);
}

static void journal_write(const Item* it, const Ckpt* c) {
    char jp[96]; journal_path(it->name, jp, sizeof(jp));
    PathBuf b(KVFS_MAX_PATH + 200);
    if (!b.ok()) return;
    int m = b.cap;
    int p = kr_pa(b, 0, m, it->version);
    p = kr_pc(b, p, m, ' ');
    p = kr_pa(b, p, m, it->sha256);
    p = kr_pc(b, p, m, ' '); p = kr_pu(b, p, m, c->clean);
    p = kr_pc(b, p, m, ' '); p = kr_pu(b, p, m, c->mid);
    p = kr_pc(b, p, m, ' '); p = kr_pu(b, p, m, c->mode);
    p = kr_pc(b, p, m, ' '); p = kr_pu(b, p, m, c->body_size);
    p = kr_pc(b, p, m, ' '); p = kr_pu(b, p, m, c->body_got);
    p = kr_pc(b, p, m, ' '); p = kr_pu(b, p, m, c->pad);
    p = kr_pc(b, p, m, ' '); p = kr_pa(b, p, m, c->path);
    KVFS::WriteFile(jp, b, (uint32_t)p);
}

static void journal_drop(const char* name) {
    char path[96]; journal_path(name, path, sizeof(path));
    KVFS::Unlink(path);
}

static void remove_paths(const char (*paths)[96], int n) {
    for (int i = 0; i < n; i++) {
        KVFSStatInfo si;
        if (KVFS::StatInfo(paths[i], &si, true) != KVFS_OK) continue;
        if (si.type == KVFS_DIR || si.type == KVFS_MOUNTPOINT) VfsWalk::RmTree(paths[i]);
        else KVFS::Unlink(paths[i]);
    }
}

static bool path_in(const char* p, const char (*list)[96], int n) {
    for (int i = 0; i < n; i++) if (kr_eq(p, list[i])) return true;
    return false;
}

// deletes the files a (failed) run unpacked, from its path list; never an install root as a whole
static void remove_listed(const char* list) {
    int n = KVFS::GetFileSize(list);
    if (n <= 0) return;
    char* b = (char*)KernelHeap::Alloc((size_t)n + 1);
    if (!b) return;
    if (KVFS::ReadFile(list, b, (uint32_t)n) == n) {
        int a = 0;
        for (int i = 0; i < n; i++) {
            if (b[i] != '\n') continue;
            int len = i - a;
            if (len > 0 && len < KVFS_MAX_PATH) {
                PathBuf path;
                if (!path.ok()) { a = i + 1; continue; }
                memcpy(path, b + a, (size_t)len);
                path[len] = 0;
                KVFSStatInfo si;
                if (KVFS::StatInfo(path, &si, true) == KVFS_OK &&
                    si.type != KVFS_DIR && si.type != KVFS_MOUNTPOINT) KVFS::Unlink(path);
            }
            a = i + 1;
        }
    }
    KernelHeap::Free(b);
    KVFS::Unlink(list);
}

static void list_paths(const char* name, char* cur, char* fin, int m) {
    int p = kr_pa(cur, 0, m, "/var/lib/kpkg/files/");
    p = kr_pa(cur, p, m, name);
    kr_pa(fin, 0, m, cur);
    kr_pa(cur, p, m, ".new");
}

static uint64_t fnv64(const char* s, int n) {
    uint64_t h = 1469598103934665603ULL;
    for (int i = 0; i < n; i++) { h ^= (uint8_t)s[i]; h *= 1099511628211ULL; }
    return h ? h : 1;
}

// after an update: old_list/new_list are the per package path lists. only paths under the old record's
// install roots are touched.
static int prune_stale(const char* old_list, const char* new_list, const char (*roots)[96], int nroots) {
    int on = KVFS::GetFileSize(old_list), nn = KVFS::GetFileSize(new_list);
    if (on <= 0 || nn <= 0) return 0;
    char* nb = (char*)KernelHeap::Alloc((size_t)nn + 1);
    char* ob = (char*)KernelHeap::Alloc((size_t)on + 1);
    int lines = 0;
    int cap = 1024;
    uint64_t* tab = nullptr;
    int removed = 0;
    if (nb && ob && KVFS::ReadFile(new_list, nb, (uint32_t)nn) == nn && KVFS::ReadFile(old_list, ob, (uint32_t)on) == on) {
        for (int i = 0; i < nn; i++) if (nb[i] == '\n') lines++;
        while (cap < lines * 2) cap <<= 1;
        tab = (uint64_t*)KernelHeap::Alloc((size_t)cap * 8);
        if (tab) {
            memset(tab, 0, (size_t)cap * 8);
            int a = 0;
            for (int i = 0; i < nn; i++) {
                if (nb[i] != '\n') continue;
                uint64_t h = fnv64(nb + a, i - a);
                int k = (int)(h & (uint64_t)(cap - 1));
                while (tab[k] && tab[k] != h) k = (k + 1) & (cap - 1);
                tab[k] = h;
                a = i + 1;
            }
            a = 0;
            for (int i = 0; i < on; i++) {
                if (ob[i] != '\n') continue;
                int len = i - a;
                uint64_t h = fnv64(ob + a, len);
                int k = (int)(h & (uint64_t)(cap - 1));
                while (tab[k] && tab[k] != h) k = (k + 1) & (cap - 1);
                if (!tab[k] && len > 0 && len < KVFS_MAX_PATH) {
                    PathBuf path;
                    if (!path.ok()) { a = i + 1; continue; }
                    memcpy(path, ob + a, (size_t)len);
                    path[len] = 0;
                    bool under = false;
                    for (int r = 0; r < nroots; r++) {
                        int rl = kr_len(roots[r]);
                        bool m2 = true;
                        for (int q = 0; q < rl; q++) if (path[q] != roots[r][q]) { m2 = false; break; }
                        if (m2 && (path[rl] == 0 || path[rl] == '/')) under = true;
                    }
                    if (under) {
                        KVFSStatInfo si;
                        if (KVFS::StatInfo(path, &si, true) == KVFS_OK &&
                            si.type != KVFS_DIR && si.type != KVFS_MOUNTPOINT) { KVFS::Unlink(path); removed++; }
                    }
                }
                a = i + 1;
            }
        }
    }
    if (nb) KernelHeap::Free(nb);
    if (ob) KernelHeap::Free(ob);
    if (tab) KernelHeap::Free(tab);
    return removed;
}

static const char* human(uint64_t v, char* b, int m) {
    int p = 0;
    if (v >= (1ull << 20)) { p = kr_pu(b, p, m, v >> 20); kr_pa(b, p, m, " MB"); }
    else { p = kr_pu(b, p, m, (v + 1023) >> 10); kr_pa(b, p, m, " KB"); }
    return b;
}

static bool install_one_impl(const Item* it, bool force) {
    char line[200];
    if (it->min_kurono > KR_LEVEL) {
        int p = kr_pa(line, 0, sizeof(line), it->name);
        kr_pa(line, p, sizeof(line), " needs a newer Kurono than this one.");
        set_msg(line); return false;
    }
    const Installed* have = InstalledFind(it->name);
    if (have && !force && VersionCompare(have->version, it->version) == 0) {
        int p = kr_pa(line, 0, sizeof(line), it->name);
        p = kr_pc(line, p, sizeof(line), ' ');
        p = kr_pa(line, p, sizeof(line), it->version);
        kr_pa(line, p, sizeof(line), " is already installed.");
        set_msg(line); return true;
    }
    if (!have && !force && IsBuiltIn(it)) {
        int p = kr_pa(line, 0, sizeof(line), it->name);
        kr_pa(line, p, sizeof(line), " is already part of this system (built in); use --force to replace it with the repository copy.");
        set_msg(line); return true;
    }
    {
        char nw[120];
        if (!net_ready(nw, sizeof(nw))) {
            int p = kr_pa(line, 0, sizeof(line), "Cannot install ");
            p = kr_pa(line, p, sizeof(line), it->name);
            p = kr_pa(line, p, sizeof(line), ": ");
            p = kr_pa(line, p, sizeof(line), nw);
            kr_pa(line, p, sizeof(line), ".");
            set_msg(line);
            say(line);
            set_prog(it->name, "failed", 0, it->size);
            return false;
        }
    }
    if (!ensure_rx()) { set_msg("Not enough memory for the download buffer."); return false; }
    ensure_dirs();

    uint32_t C = it->chunk ? it->chunk : (uint32_t)it->size;
    int nch = it->nchunks;
    Ex* x = (Ex*)KernelHeap::Alloc(sizeof(Ex));
    if (!x) { set_msg("Not enough memory."); return false; }
    memset(x, 0, sizeof(*x));
    x->it = it;
    Ckpt ck;
    uint64_t resume = 0;           // absolute offset the fetch restarts from (a chunk end when mid-file)
    uint32_t skip0 = 0;            // bytes of the first chunk already handled
    if (journal_read(it, &ck)) {
        bool mid_ok = ck.mid && ck.mode <= 07777 && under_install(it, ck.path) >= 0 && KVFS::GetFileSize(ck.path) >= 0 && (uint64_t)KVFS::GetFileSize(ck.path) == ck.body_got &&
                      ck.body_got < ck.body_size && (ck.mid % C == 0 || ck.mid == it->size);
        if (mid_ok) {
            resume = ck.mid;
            x->in_body = true; x->is_file = true; x->skip = false;
            x->body_size = ck.body_size; x->body_got = ck.body_got; x->pad = ck.pad; x->mode = ck.mode;
            kr_cpy(x->path, ck.path, KVFS_MAX_PATH);
        } else {
            resume = ck.clean;
            ck.mid = 0;
        }
    } else {
        ck.clean = 0; ck.mid = 0; ck.mode = 0; ck.body_size = ck.body_got = 0; ck.pad = 0; ck.path[0] = 0;
    }
    int first_k = (int)(resume / C);
    if (resume > (uint64_t)first_k * C && !(x->in_body)) skip0 = (uint32_t)(resume - (uint64_t)first_k * C);
    if (resume && resume == (uint64_t)first_k * C) skip0 = 0;
    {
        char sz[24], b[200];
        int p = kr_pa(b, 0, sizeof(b), (have ? "updating " : "installing "));
        p = kr_pa(b, p, sizeof(b), it->name);
        p = kr_pc(b, p, sizeof(b), ' ');
        p = kr_pa(b, p, sizeof(b), it->version);
        p = kr_pa(b, p, sizeof(b), " (");
        p = kr_pa(b, p, sizeof(b), human(it->size, sz, sizeof(sz)));
        p = kr_pa(b, p, sizeof(b), ", ");
        p = kr_pu(b, p, sizeof(b), (uint64_t)nch);
        p = kr_pa(b, p, sizeof(b), nch == 1 ? " chunk)" : " chunks)");
        say(b);
        if (resume) {
            p = kr_pa(b, 0, sizeof(b), "resuming at chunk ");
            p = kr_pu(b, p, sizeof(b), (uint64_t)first_k + 1);
            p = kr_pa(b, p, sizeof(b), " of ");
            p = kr_pu(b, p, sizeof(b), (uint64_t)nch);
            p = kr_pa(b, p, sizeof(b), x->in_body ? " (inside a file already started)" : " (at the last finished file)");
            say(b);
        }
    }
    // the journal goes down before the first directory, so a run that dies before chunk 0 is
    // still a half install
    if (!old_builtin() && !resume && !journal_exists(it)) journal_write(it, &ck);
    KVFS::Mkdirs(it->root);
    char list_cur[96], list_fin[96];
    list_paths(it->name, list_cur, list_fin, sizeof(list_cur));
    KVFS::Mkdirs("/var/lib/kpkg/files");
    kr_cpy(x->list, list_cur, sizeof(x->list));
    if (!resume) KVFS::Unlink(list_cur);        // a fresh install builds a new list; a resumed one carries on
    bool aborted = false, tampered = false, ok = false;
    char why[160]; why[0] = 0;
    int chunks_done = 0;
    uint64_t done_bytes = (uint64_t)first_k * C;
    set_prog(it->name, "download", done_bytes, it->size);
    for (int k = first_k; k < nch; k++) {
        uint64_t first = (uint64_t)k * C;
        uint32_t want = (uint32_t)(it->size - first < C ? it->size - first : C);
        const char* want_hash = (it->nchunks > 1 && it->chunks) ? it->chunks[k] : it->sha256;
        bool got_ok = false;
        for (int attempt = 0; attempt < 3 && !got_ok; attempt++) {
            if (KuronoShell::IsCommandCancelRequested()) { aborted = true; kr_cpy(why, "interrupted", sizeof(why)); break; }
            if (attempt) {
                kr_wait(700u);
            }
            if (!net_get(it->url, first, want, true, why, sizeof(why))) {
                log2("chunk fetch failed, retrying: ", why);
                g_retries++;
                continue;
            }
            g_fetched += want;
            uint8_t dg[32]; char hex[65];
            {   // 256 KB at a time with a resched between
                KCrypto::Sha256 sh; KCrypto::Sha256Init(&sh);
                for (uint32_t o = 0; o < want; o += 262144u) {
                    KCrypto::Sha256Update(&sh, g_body + o, want - o < 262144u ? want - o : 262144u);
                    KernelProcesses::SvcResched();
                }
                KCrypto::Sha256Final(&sh, dg);
            }
            KCrypto::ToHex(dg, 32, hex);
            if (!kr_eq(hex, want_hash)) {
                log2("chunk checksum MISMATCH, retrying: ", it->name);
                kr_cpy(why, "checksum mismatch", sizeof(why));
                tampered = true;
                continue;
            }
            tampered = false;
            got_ok = true;
        }
        if (!got_ok || aborted) break;
        // authenticated: unpack, skipping what an earlier run already did
        uint32_t skip = (k == first_k) ? skip0 : 0;
        set_prog(it->name, "unpack", first + want, it->size);
        ex_feed(x, g_body + skip, want - skip);
        if (x->err) { kr_cpy(why, x->errmsg, sizeof(why)); break; }
        if (x->last_clean_in_buf >= 0) ck.clean = first + skip + (uint64_t)x->last_clean_in_buf;
        if (x->in_body && x->is_file && !x->skip && first + want < it->size) {
            ck.mid = first + want; ck.mode = x->mode; ck.body_size = x->body_size; ck.body_got = x->body_got;
            ck.pad = x->pad; kr_cpy(ck.path, x->path, KVFS_MAX_PATH);
        } else {
            ck.mid = 0;
        }
        journal_write(it, &ck);
        done_bytes = first + want;
        chunks_done++;
        set_prog(it->name, "download", done_bytes, it->size);
        if (nch > 1 && (k % 4 == 3 || k == nch - 1)) {
            char sz[24], sz2[24], b[160];
            int p = kr_pa(b, 0, sizeof(b), it->name);
            p = kr_pa(b, p, sizeof(b), ": ");
            p = kr_pa(b, p, sizeof(b), human(done_bytes, sz, sizeof(sz)));
            p = kr_pa(b, p, sizeof(b), " / ");
            p = kr_pa(b, p, sizeof(b), human(it->size, sz2, sizeof(sz2)));
            p = kr_pa(b, p, sizeof(b), " (");
            p = kr_pu(b, p, sizeof(b), (uint64_t)(done_bytes * 100 / it->size));
            kr_pa(b, p, sizeof(b), "%)");
            say(b);
        }
        pump();
        Scheduler::CondResched();
        if (g_kill_after > 0 && chunks_done >= g_kill_after && k + 1 < nch) {
            g_kill_after = 0;
            aborted = true;
            kr_cpy(why, "stopped (test kill)", sizeof(why));
            break;
        }
    }
    bool complete = !tampered && !aborted && !x->err && done_bytes == it->size;
    if (complete && (x->in_body || x->hdr_fill != 0)) { kr_cpy(why, "archive ends inside an entry", sizeof(why)); complete = false; }
    int files = x->files;
    // an archive that breaks the rules (path outside the install paths, a link in the way, a bad header) is refused
    // for good; running out of memory is not the archive's fault and stays resumable
    bool refused_archive = x->err && !(x->errmsg[0] == 'o' && x->errmsg[1] == 'u');
    KernelHeap::Free(x);
    if (!complete) {
        if (refused_archive) {
            journal_drop(it->name);
            if (!have) remove_listed(list_cur);
            int p = kr_pa(line, 0, sizeof(line), "Refused ");
            p = kr_pa(line, p, sizeof(line), it->name);
            p = kr_pa(line, p, sizeof(line), ": ");
            p = kr_pa(line, p, sizeof(line), why);
            kr_pa(line, p, sizeof(line), ". Nothing more was unpacked.");
            set_msg(line);
            say(line);
        } else if (tampered) {
            // a chunk that does not match the signed hash: nothing of it was unpacked. drop the partial install.
            journal_drop(it->name);
            if (!have) remove_listed(list_cur);
            int p = kr_pa(line, 0, sizeof(line), "Refused ");
            p = kr_pa(line, p, sizeof(line), it->name);
            kr_pa(line, p, sizeof(line), ": a downloaded chunk does not match the signed checksum. Nothing was installed.");
            set_msg(line);
            say(line);
        } else if (aborted) {
            int p = kr_pa(line, 0, sizeof(line), "Install of ");
            p = kr_pa(line, p, sizeof(line), it->name);
            p = kr_pa(line, p, sizeof(line), " stopped; run it again to resume.");
            set_msg(line);
            say(line);
        } else {
            int p = kr_pa(line, 0, sizeof(line), "Install of ");
            p = kr_pa(line, p, sizeof(line), it->name);
            p = kr_pa(line, p, sizeof(line), " failed: ");
            p = kr_pa(line, p, sizeof(line), why[0] ? why : "download error");
            kr_pa(line, p, sizeof(line), ". Run it again to resume.");
            set_msg(line);
            say(line);
        }
        set_prog(it->name, "failed", done_bytes, it->size);
        return false;
    }
    if (it->post[0]) {
        if (!g_post_hook || !g_post_hook(it->post)) {
            int p = kr_pa(line, 0, sizeof(line), "The post-install step '");
            p = kr_pa(line, p, sizeof(line), it->post);
            kr_pa(line, p, sizeof(line), "' failed.");
            set_msg(line);
            set_prog(it->name, "failed", done_bytes, it->size);
            return false;
        }
    }
    // update:
    if (have) {
        char (*old)[96] = (char (*)[96])KernelHeap::Alloc(sizeof(char[KR_MAX_INSTALLS][96]));
        if (old) {
            int on = 0;
            for (int i = 0; i < have->ninstalls; i++)
                if (!path_in(have->installs[i], it->installs, it->ninstalls)) kr_cpy(old[on++], have->installs[i], 96);
            remove_paths(old, on);
            KernelHeap::Free(old);
        }
    }
    int stale = 0;
    if (have && KVFS::Exists(list_fin)) stale = prune_stale(list_fin, list_cur, have->installs, have->ninstalls);
    if (KVFS::Exists(list_cur)) { KVFS::Unlink(list_fin); KVFS::Move(list_cur, list_fin); }
    if (stale) { char b[100]; int p2 = kr_pu(b, 0, sizeof(b), (uint64_t)stale); kr_pa(b, p2, sizeof(b), " files of the old version removed"); say(b); }
    journal_drop(it->name);
    inst_set(it);
    if (PersistStore::Available()) PersistStore::SaveTree();
    ok = true;
    set_prog(it->name, "done", it->size, it->size);
    {
        int p = kr_pa(line, 0, sizeof(line), (have ? "updated " : "installed "));
        p = kr_pa(line, p, sizeof(line), it->name);
        p = kr_pc(line, p, sizeof(line), ' ');
        p = kr_pa(line, p, sizeof(line), it->version);
        p = kr_pa(line, p, sizeof(line), " (");
        p = kr_pu(line, p, sizeof(line), (uint64_t)files);
        kr_pa(line, p, sizeof(line), " files)");
        set_msg(line);
        say(line);
    }
    return ok;
}

// works on a private copy: the entry in the index array can change under the UI's feet
static bool install_one(const Item* src, bool force) {
    Item* it = (Item*)KernelHeap::Alloc(sizeof(Item));
    if (!it) { set_msg("Not enough memory."); return false; }
    *it = *src;
    it->chunks = nullptr;
    if (src->chunks && src->nchunks > 1) {
        it->chunks = (char (*)[65])KernelHeap::Alloc(KR_MAX_CHUNKS * 65);
        if (!it->chunks) { KernelHeap::Free(it); set_msg("Not enough memory."); return false; }
        memcpy(it->chunks, src->chunks, (size_t)src->nchunks * 65);
    }
    bool ok = install_one_impl(it, force);
    if (it->chunks) KernelHeap::Free(it->chunks);
    KernelHeap::Free(it);
    return ok;
}

// the Firefox package compiled into the kernel (kpkg_builtin.inc): installs it with per chunk verification and resume
// whether or not a signed index is loaded. an index entry for firefox, when there is one, wins over this.
bool InstallBuiltin(const char* name, bool force) {
    if (!kr_eq(name, KB_FF_NAME)) { set_msg("No such built-in package."); return false; }
    OpGuard g;
    if (!g.ok) { set_msg("Another package operation is running; try again when it finishes."); return false; }
    Item* it = (Item*)KernelHeap::Alloc(sizeof(Item));
    char (*ch)[65] = (char (*)[65])KernelHeap::Alloc(KR_MAX_CHUNKS * 65);
    if (!it || !ch) { if (it) KernelHeap::Free(it); if (ch) KernelHeap::Free(ch); set_msg("Not enough memory."); return false; }
    memset(it, 0, sizeof(*it));
    kr_cpy(it->name, KB_FF_NAME, KR_NAME_LEN);
    kr_cpy(it->version, KB_FF_VERSION, 24);
    kr_cpy(it->desc, KB_FF_DESC, 96);
    kr_cpy(it->license, KB_FF_LICENSE, 32);
    kr_cpy(it->category, "apps", 16);
    kr_cpy(it->sha256, KB_FF_SHA256, 65);
    kr_cpy(it->url, KB_FF_URL, 200);
    kr_cpy(it->root, KB_FF_ROOT, 64);
    kr_cpy(it->post, "firefox", 40);
    kr_cpy(it->installs[0], KB_FF_INSTALL, 96);
    it->ninstalls = 1;
    it->size = KB_FF_SIZE;
    it->chunk = KB_FF_CHUNK;
    it->strip = KB_FF_STRIP;
    it->nchunks = KB_FF_NCHUNKS;
    memcpy(ch, KB_FF_CHUNKS, sizeof(KB_FF_CHUNKS));
    it->chunks = ch;
    bool ok = install_one_impl(it, force);
    KernelHeap::Free(ch);
    KernelHeap::Free(it);
    return ok;
}

static bool installed_or_builtin(const char* name) {
    if (InstalledFind(name)) return true;
    const Item* it = Find(name);
    return it && IsBuiltIn(it);
}

static bool install_rec(const char* name, bool force, int depth, bool top) {
    if (depth > 6) { set_msg("Dependency chain is too deep (a cycle?)."); return false; }
    const Item* it = Find(name);
    if (!it) {
        char m[160]; int p = kr_pa(m, 0, sizeof(m), "No package '");
        p = kr_pa(m, p, sizeof(m), name);
        kr_pa(m, p, sizeof(m), "' in the repository. Try: kpkg sync");
        set_msg(m);
        return false;
    }
    for (int i = 0; i < it->ndeps; i++) {
        if (installed_or_builtin(it->deps[i])) continue;
        char b[120]; int p = kr_pa(b, 0, sizeof(b), it->name);
        p = kr_pa(b, p, sizeof(b), " needs ");
        kr_pa(b, p, sizeof(b), it->deps[i]);
        say(b);
        if (!install_rec(it->deps[i], false, depth + 1, false)) return false;
    }
    (void)top;
    return install_one(it, force);
}

bool Install(const char* name, bool force) {
    if (!name || !kr_name_ok(name)) { set_msg("Bad package name."); return false; }
    OpGuard g;
    if (!g.ok) { set_msg("Another package operation is running; try again when it finishes."); return false; }
    if (!g_loaded && !load_cached_locked()) {
        if (!sync_locked()) return false;
    }
    return install_rec(name, force, 0, true);
}

static bool remove_locked(const char* name, bool force) {
    if (!name || !kr_name_ok(name)) { set_msg("Bad package name."); return false; }
    const Installed* in = InstalledFind(name);
    char m[200];
    if (!in) {
        const Item* it = Find(name);
        int p = kr_pa(m, 0, sizeof(m), name);
        kr_pa(m, p, sizeof(m), (it && IsBuiltIn(it)) ? " is part of this system (built in), not installed by kpkg; not removing it."
                                                     : " is not installed.");
        set_msg(m);
        return false;
    }
    if (!force) {
        for (int i = 0; i < g_ninst; i++) {
            for (int d = 0; d < g_inst[i].ndeps; d++) {
                if (kr_eq(g_inst[i].deps[d], name) && !kr_eq(g_inst[i].name, name)) {
                    int p = kr_pa(m, 0, sizeof(m), "Not removing ");
                    p = kr_pa(m, p, sizeof(m), name);
                    p = kr_pa(m, p, sizeof(m), ": ");
                    p = kr_pa(m, p, sizeof(m), g_inst[i].name);
                    kr_pa(m, p, sizeof(m), " depends on it. Remove that first, or use --force.");
                    set_msg(m);
                    return false;
                }
            }
        }
    }
    Installed copy = *in;
    PersistStore::RestoreApps();   // an app not started this session is still only on the disk
    remove_paths(copy.installs, copy.ninstalls);
    {
        char lc[96], lf[96];
        list_paths(name, lc, lf, sizeof(lc));
        KVFS::Unlink(lf);
        KVFS::Unlink(lc);
    }
    journal_drop(name);
    inst_drop(name);
    if (PersistStore::Available()) PersistStore::SaveTree();
    int p = kr_pa(m, 0, sizeof(m), "removed ");
    p = kr_pa(m, p, sizeof(m), name);
    set_msg(m);
    say(m);
    return true;
}

bool Remove(const char* name, bool force) {
    OpGuard g;
    if (!g.ok) { set_msg("Another package operation is running; try again when it finishes."); return false; }
    return remove_locked(name, force);
}

static bool update_locked(const char* name) {
    const Installed* in = InstalledFind(name);
    if (!in) { set_msg("That package is not installed."); return false; }
    if (!g_loaded && !load_cached_locked() && !sync_locked()) return false;
    const Item* it = Find(name);
    if (!it) { set_msg("That package is no longer in the repository."); return false; }
    if (VersionCompare(it->version, in->version) <= 0) {
        char m[160]; int p = kr_pa(m, 0, sizeof(m), name);
        kr_pa(m, p, sizeof(m), " is up to date.");
        set_msg(m);
        return true;
    }
    return install_rec(name, true, 0, true);
}

bool Update(const char* name) {
    OpGuard g;
    if (!g.ok) { set_msg("Another package operation is running; try again when it finishes."); return false; }
    return update_locked(name);
}

bool UpdateAll(int* updated) {          // the caller synced just before
    if (updated) *updated = 0;
    OpGuard g;
    if (!g.ok) { set_msg("Another package operation is running; try again when it finishes."); return false; }
    bool all = true;
    inst_load();
    char names[KR_MAX_ITEMS][KR_NAME_LEN];
    int n = 0;
    for (int i = 0; i < g_ninst; i++) kr_cpy(names[n++], g_inst[i].name, KR_NAME_LEN);
    for (int i = 0; i < n; i++) {
        const Installed* in = InstalledFind(names[i]);
        const Item* it = Find(names[i]);
        if (!in || !it || VersionCompare(it->version, in->version) <= 0) continue;
        if (update_locked(names[i])) { if (updated) (*updated)++; }
        else all = false;
    }
    if (all) {
        char m[100]; int p = kr_pa(m, 0, sizeof(m), "Everything is up to date");
        if (updated && *updated) { p = kr_pa(m, p, sizeof(m), " ("); p = kr_pu(m, p, sizeof(m), (uint64_t)*updated); kr_pa(m, p, sizeof(m), " updated)"); }
        set_msg(m);
    }
    return all;
}

}  // namespace KpkgRepo
