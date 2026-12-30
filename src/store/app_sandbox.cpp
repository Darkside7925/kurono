// app_sandbox.cpp: per-process app profiles (see app_sandbox.h).
#include "app_sandbox.h"
#include "../fs/kvfs.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"

namespace {

AppSandbox::Profile g_prof[AppSandbox::MAX];
bool g_overlay = true;

struct SpawnBind { Process* proc; int id; };
SpawnBind g_bind[8];

int sb_len(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
void sb_cpy(char* d, const char* s, int max) {
    int i = 0;
    if (s) for (; s[i] && i < max - 1; i++) d[i] = s[i];
    d[i] = 0;
}
bool sb_starts(const char* s, const char* p) {
    while (*p) { if (*s++ != *p++) return false; }
    return true;
}
// p is a whole-component prefix of s: "/usr" matches "/usr" and "/usr/x", not "/usrx".
bool sb_under(const char* s, const char* p) {
    int n = sb_len(p);
    for (int i = 0; i < n; i++) if (s[i] != p[i]) return false;
    return s[n] == 0 || s[n] == '/';
}
bool sb_join(char* out, int max, const char* a, const char* b) {
    int la = sb_len(a), lb = sb_len(b);
    if (la + lb + 1 > max) return false;
    for (int i = 0; i < la; i++) out[i] = a[i];
    for (int i = 0; i <= lb; i++) out[la + i] = b[i];
    return true;
}

// the alpine system directories a layer can supply. /etc and /var/lib are included so
// packages find their own config (fonts.conf, gtk settings, mime) before the system's.
const char* const kLayered[] = { "/usr", "/lib", "/lib64", "/etc", "/bin", "/sbin", "/opt", "/var/lib", nullptr };

const char* const kSealedAway = "/system/proc/__sealed__";

}  // namespace

namespace AppSandbox {

int Create(const char* const* layers, const char* home, bool sealed) {
    for (int id = 1; id < MAX; id++) {
        Profile& p = g_prof[id];
        if (p.used) continue;
        if (__atomic_exchange_n(&p.used, (uint8_t)1, __ATOMIC_ACQ_REL)) continue;
        p.sealed = sealed ? 1 : 0;
        p.nlayers = 0;
        for (int i = 0; layers && layers[i] && i < LAYERS; i++) {
            sb_cpy(p.layer[i], layers[i], PATH);
            int n = sb_len(p.layer[i]);
            while (n > 1 && p.layer[i][n - 1] == '/') p.layer[i][--n] = 0;
            p.nlayers++;
        }
        sb_cpy(p.home, home ? home : "", PATH);
        p.created_ms = Timer::GetRealMs64();
        p.window_ms = 0; p.windows = 0; p.faults = 0; p.fault_rip = 0;
        p.enosys = 0; p.processes = 0;
        for (int i = 0; i < 4; i++) p.enosys_nr[i] = -1;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        SerialLogger::Log("[appsb] profile "); SerialLogger::LogDec(id);
        SerialLogger::Log(sealed ? " sealed" : " open");
        for (int i = 0; i < p.nlayers; i++) { SerialLogger::Log(" "); SerialLogger::Log(p.layer[i]); }
        SerialLogger::Log("\r\n");
        return id;
    }
    return -1;
}

void Release(int id) {
    if (id <= 0 || id >= MAX) return;
    Profile& p = g_prof[id];
    p.nlayers = 0;          // stops resolving first
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&p.used, (uint8_t)0, __ATOMIC_RELEASE);
}

const Profile* Get(int id) {
    if (id <= 0 || id >= MAX) return nullptr;
    return &g_prof[id];
}

void Bind(Process* proc, int id) {
    for (int i = 0; i < 8; i++) {
        if (!g_bind[i].proc) { g_bind[i].id = id; __atomic_store_n(&g_bind[i].proc, proc, __ATOMIC_RELEASE); return; }
    }
}

int TakeSpawn(Process* proc) {
    if (!proc) return 0;
    for (int i = 0; i < 8; i++) {
        if (__atomic_load_n(&g_bind[i].proc, __ATOMIC_ACQUIRE) == proc) {
            int id = g_bind[i].id;
            __atomic_store_n(&g_bind[i].proc, (Process*)nullptr, __ATOMIC_RELEASE);
            NoteProcess(id);
            return id;
        }
    }
    return 0;
}

bool Resolve(int id, const char* abs, char* out, int max, SysPath sysmap) {
    if (id <= 0 || id >= MAX || !abs || abs[0] != '/') return false;
    const Profile& p = g_prof[id];
    if (p.sealed) {
        if (sb_under(abs, "/home/user")) {
            if (!p.home[0]) { sb_cpy(out, kSealedAway, max); return true; }
            return sb_join(out, max, p.home, abs + 10) || (sb_cpy(out, kSealedAway, max), true);
        }
        if (p.home[0] && sb_under(abs, p.home)) return false;   // its own home, as is
        bool own = false;
        for (int i = 0; i < p.nlayers; i++) if (sb_under(abs, p.layer[i])) own = true;
        if (!own && (sb_under(abs, "/home") || sb_under(abs, "/apps") ||
                     sb_under(abs, "/linux") || sb_under(abs, "/boot"))) {
            sb_cpy(out, kSealedAway, max);
            return true;
        }
    }
    if (!g_overlay || p.nlayers == 0) return false;
    bool layered = false;
    for (int i = 0; kLayered[i]; i++) if (sb_under(abs, kLayered[i])) { layered = true; break; }
    if (!layered) return false;
    char cand[256];
    for (int i = 0; i < p.nlayers && i < LAYERS; i++) {
        if (!sb_join(cand, sizeof(cand), p.layer[i], abs)) continue;
        if (KVFS::Exists(cand)) { sb_cpy(out, cand, max); return true; }
    }
    // a name no layer has: when the system view has no such file either and its
    // directory comes from the top layer (a cache a trigger writes, a config the app
    // saves next to its package files), it is made in the top layer, not in /system.
    if (!sysmap) return false;
    char sys[256];
    sysmap(abs, sys, sizeof(sys));   // the plain table, no process
    if (KVFS::Exists(sys)) return false;
    if (!sb_join(cand, sizeof(cand), p.layer[0], abs)) return false;
    int n = 0; while (cand[n]) n++;
    while (n > 0 && cand[n - 1] == '/') n--;
    while (n > 0 && cand[n - 1] != '/') n--;
    if (n <= 1) return false;
    char par[256];
    for (int i = 0; i < n - 1 && i < 255; i++) par[i] = cand[i];
    par[n - 1 < 255 ? n - 1 : 255] = 0;
    if (!KVFS::Exists(par)) return false;
    sb_cpy(out, cand, max);
    return true;
}

void NoteWindow(int id) {
    if (id <= 0 || id >= MAX || !g_prof[id].used) return;
    Profile& p = g_prof[id];
    uint64_t now = Timer::GetRealMs64();
    uint64_t zero = 0;
    __atomic_compare_exchange_n(&p.window_ms, &zero, now ? now : 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    __atomic_add_fetch(&p.windows, 1u, __ATOMIC_ACQ_REL);
    SerialLogger::Log("[appsb] profile "); SerialLogger::LogDec(id);
    SerialLogger::Log(" window after_ms="); SerialLogger::LogDec((int)(now - p.created_ms));
    SerialLogger::Log("\r\n");
}

void NoteFault(int id, uint64_t rip) {
    if (id <= 0 || id >= MAX || !g_prof[id].used) return;
    Profile& p = g_prof[id];
    if (__atomic_add_fetch(&p.faults, 1u, __ATOMIC_ACQ_REL) == 1) p.fault_rip = rip;
}

void NoteEnosys(int id, int nr) {
    if (id <= 0 || id >= MAX || !g_prof[id].used) return;
    Profile& p = g_prof[id];
    __atomic_add_fetch(&p.enosys, 1u, __ATOMIC_ACQ_REL);
    for (int i = 0; i < 4; i++) {
        int cur = p.enosys_nr[i];
        if (cur == nr) return;
        if (cur == -1) {
            int expect = -1;
            if (__atomic_compare_exchange_n(&p.enosys_nr[i], &expect, nr, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
            if (expect == nr) return;
        }
    }
}

void NoteProcess(int id) {
    if (id <= 0 || id >= MAX || !g_prof[id].used) return;
    __atomic_add_fetch(&g_prof[id].processes, 1u, __ATOMIC_ACQ_REL);
}

void SetOverlay(bool on) { g_overlay = on; }
bool Overlay() { return g_overlay; }

}  // namespace AppSandbox
