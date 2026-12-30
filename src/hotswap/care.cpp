#include "care.h"
#include "hotswap.h"
#include "../fs/kvfs.h"
#include "../fs/datafs.h"              // KuronoDiskIsQemu
#include "../kernel/heap.h"
#include "../kernel/time.h"
#include "../drivers/serial.h"
#include "../drivers/audio_server.h"
#include "../linux/linux_syscall.h"
#include "../proc/scheduler.h"
#include "../packages/pkgmgr.h"
#include "../store/store_vm.h"
#include "../system/claude_host.h"
#include "../system/kbackup.h"
#include "../system/kpkg_daemon.h"
#include "../system/kswap.h"
#include "../system/linux_get.h"
#include "../system/screen_power.h"
#include "../system/ui_config.h"
#include "../ui/kcast.h"
#include "../ui/window_manager.h"
#include "../virt/vm_host.h"

namespace HotCare {
namespace {
const char* const HIST = "/home/user/.kurono/hotswap/history";
const char* const HOLD = "/home/user/.kurono/hotswap/hold";
// on real hardware no kernel swap happens until someone has released it once. The first
// swaps are tried with the user at the machine. A swap may ask nothing (kurono.ken.enforce=0).
const char* const RELEASED = "/home/user/.kurono/hotswap/released";
volatile uint32_t g_changes = 1;

int  slen(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
bool seq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
void scpy(char* d, const char* s, int max) { int i = 0; while (s && s[i] && i < max - 1) { d[i] = s[i]; i++; } d[i] = 0; }
void scat(char* d, const char* s, int max) { int n = slen(d); if (n < max) scpy(d + n, s, max - n); }
void snum(char* d, uint64_t v, int max) { char t[24]; int n = 0, k = 0; char r[24]; do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v); while (n) r[k++] = t[--n]; r[k] = 0; scat(d, r, max); }
void two(char* d, uint32_t v, int max) { if (v < 10) scat(d, "0", max); snum(d, v, max); }
void shex(char* d, uint64_t v, int max) { char r[17]; for (int i = 0; i < 16; i++) { int x = (int)(v >> (60 - i * 4)) & 15; r[i] = (char)(x < 10 ? '0' + x : 'a' + x - 10); } r[16] = 0; scat(d, r, max); }
uint64_t now_s() { return TimeManager::NowUTC().us / 1000000ull; }

// "28 Dec 03:12" on the wall clock
void when(uint64_t utc, char* out, int max) {
    static const char* const mon[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    int64_t t = TimeManager::ToLocal((int64_t)utc);
    int64_t days = t / 86400, rest = t % 86400;
    // civil date from days since 1970
    int64_t z = days + 719468, era = z / 146097, doe = z - era * 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153, d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    snum(out, (uint64_t)d, max); scat(out, " ", max); scat(out, mon[(m - 1) % 12], max); scat(out, " ", max);
    two(out, (uint32_t)(rest / 3600), max); scat(out, ":", max); two(out, (uint32_t)(rest / 60 % 60), max);
}

char* slurp(const char* path, int* len) {
    const int n = KVFS::GetFileSize(path);
    if (n <= 0 || n > 256 * 1024) return nullptr;
    char* b = (char*)KernelHeap::Alloc((size_t)n + 1);
    if (!b) return nullptr;
    const int r = KVFS::ReadFile(path, b, (uint32_t)n);
    if (r <= 0) { KernelHeap::Free(b); return nullptr; }
    b[r] = 0; *len = r;
    return b;
}
// one line of the list: seconds, kind, build, ms, what, why, with tabs between them
struct Line { uint64_t at, build; uint32_t ms; char kind[12], what[120], why[200]; };
const char* field(const char* p, char* d, int max) {
    int n = 0;
    while (*p && *p != '\t' && *p != '\n') { if (n < max - 1) d[n++] = *p; p++; }
    d[n] = 0;
    return *p == '\t' ? p + 1 : p;
}
uint64_t dec(const char* s) { uint64_t v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + (uint64_t)(*s++ - '0'); return v; }
uint64_t hex(const char* s) { uint64_t v = 0; for (; *s; s++) { int x = *s >= '0' && *s <= '9' ? *s - '0' : *s >= 'a' && *s <= 'f' ? *s - 'a' + 10 : -1; if (x < 0) break; v = v << 4 | (uint64_t)x; } return v; }
const char* parse(const char* p, Line* l) {
    char t[24];
    p = field(p, t, sizeof(t)); l->at = dec(t);
    p = field(p, l->kind, sizeof(l->kind));
    p = field(p, t, sizeof(t)); l->build = hex(t);
    p = field(p, t, sizeof(t)); l->ms = (uint32_t)dec(t);
    p = field(p, l->what, sizeof(l->what));
    p = field(p, l->why, sizeof(l->why));
    while (*p && *p != '\n') p++;
    return *p ? p + 1 : p;
}
void clean(char* d, const char* s, int max) { int n = 0; for (; s && *s && n < max - 1; s++) d[n++] = *s < ' ' ? ' ' : *s; d[n] = 0; }

// the call, the file, the job that must not be cut off
bool downloads(char* why, int max) {
    static const char* const dirs[] = { "/home/user/Downloads", "/home/user/Desktop" };
    for (const char* dir : dirs) {
        int n = 0;
        KVFSEntry* e = KVFS::ListCopy(dir, &n);
        bool found = false;
        for (int i = 0; e && i < n && !found; i++) {
            const char* name = e[i].name;
            const int k = slen(name);
            const bool part = (k > 5 && seq(name + k - 5, ".part")) || (k > 11 && seq(name + k - 11, ".crdownload"));
            if (!part) continue;
            char p[400]; scpy(p, dir, sizeof(p)); scat(p, "/", sizeof(p)); scat(p, name, sizeof(p));
            KVFSStatInfo st;
            // one that nothing was added to for ten minutes was given up long ago
            if (KVFS::StatInfo(p, &st) == 0 && st.mtime && now_s() < st.mtime + 600) { scpy(why, "a download is under way: ", max); scat(why, name, max); found = true; }
        }
        if (e) KernelHeap::Free(e);
        if (found) return true;
    }
    return false;
}
}

bool Asks() { return UIConfig::Bool("workshop.swap_ask", true); }

bool FromClaude() {
    LinuxProcess* p = LinuxSyscall::Current();
    for (int k = 0; p && k < 64; k++) {
        if (ClaudeHost::IsClaudeBinary(p->name)) return true;
        const uint32_t up = p->ppid;
        p = nullptr;
        for (int i = 0; up && i < LINUX_MAX_PROCS && !p; i++) { LinuxProcess* q = LinuxSyscall::GetProcess(i); if (q && q->active && q->pid == up) p = q; }
    }
    return false;
}

bool Held(char* why, int max) {
    int n = 0;
    char* b = slurp(HOLD, &n);
    if (!b) {
        if (DataFs::KuronoDiskIsQemu() || KVFS::Exists(RELEASED)) return false;
        scpy(why, "the owner does not want a swap now: first tries together with the owner (until somebody says release)", max);
        return true;
    }
    char t[24], reason[160];
    const char* p = field(b, t, sizeof(t));
    field(p, reason, sizeof(reason));
    KernelHeap::Free(b);
    const uint64_t until = dec(t);
    if (until && now_s() >= until) { KVFS::Unlink(HOLD); g_changes++; return false; }
    scpy(why, "the owner does not want a swap now", max);
    if (reason[0]) { scat(why, ": ", max); scat(why, reason, max); }
    if (until) { scat(why, " (until ", max); when(until, why, max); scat(why, ")", max); }
    else scat(why, " (until somebody says release)", max);
    return true;
}

int Hold(int argc, const char** argv, char* out, int mx) {
    char reason[160]; reason[0] = 0;
    uint64_t secs = 0;
    int end = argc;
    if (end > 0) {
        const char* a = argv[end - 1]; const int k = slen(a);
        bool num = k > 1; for (int i = 0; i < k - 1; i++) if (a[i] < '0' || a[i] > '9') num = false;
        const char u = k ? a[k - 1] : 0;
        if (num && (u == 'h' || u == 'm' || u == 'd')) {
            secs = dec(a) * (u == 'h' ? 3600u : u == 'm' ? 60u : 86400u);
            if (secs > 86400ull * 60) secs = 86400ull * 60;
            end--;
            if (end > 0 && seq(argv[end - 1], "for")) end--;
        }
    }
    for (int i = 0; i < end; i++) { if (reason[0]) scat(reason, " ", sizeof(reason)); scat(reason, argv[i], sizeof(reason)); }
    char c[160], b[220];
    clean(c, reason, sizeof(c));
    b[0] = 0; snum(b, secs ? now_s() + secs : 0, sizeof(b)); scat(b, "\t", sizeof(b)); scat(b, c, sizeof(b)); scat(b, "\n", sizeof(b));
    KVFS::Mkdirs("/home/user/.kurono/hotswap"); KVFS::Chown("/home/user/.kurono/hotswap", 1000, 1000);
    if (KVFS::WriteFile(HOLD, b, (uint32_t)slen(b)) != 0) { scpy(out, "could not be written down\n", mx); return 1; }
    KVFS::Chown(HOLD, 1000, 1000);
    g_changes++;
    char why[240];
    scpy(out, "no kernel swap from now on: ", mx); scat(out, Held(why, sizeof(why)) ? why : "", mx); scat(out, "\n", mx);
    return 0;
}

int Release(char* out, int mx) {
    char why[240];
    const bool held = Held(why, sizeof(why));
    KVFS::Unlink(HOLD);
    KVFS::Mkdirs("/home/user/.kurono/hotswap"); KVFS::Chown("/home/user/.kurono/hotswap", 1000, 1000);
    if (KVFS::WriteFile(RELEASED, "1\n", 2) == 0) KVFS::Chown(RELEASED, 1000, 1000);
    const bool two = FailsInARow() >= 2;
    if (two) Write("release", 0, 0, "", "");          // the count starts again
    g_changes++;
    scpy(out, held ? "kernel swaps are allowed again\n" : two ? "" : "nothing was held\n", mx);
    if (two) scat(out, "two failed swaps in a row are forgiven, the next one may be tried\n", mx);
    return 0;
}

uint32_t Changes() { return g_changes; }

void Write(const char* kind, uint64_t build, uint32_t ms, const char* what, const char* why) {
    char l[520], c[200];
    l[0] = 0;
    snum(l, now_s(), sizeof(l)); scat(l, "\t", sizeof(l)); scat(l, kind, sizeof(l)); scat(l, "\t", sizeof(l)); shex(l, build, sizeof(l)); scat(l, "\t", sizeof(l)); snum(l, ms, sizeof(l));
    clean(c, what, 120); scat(l, "\t", sizeof(l)); scat(l, c, sizeof(l));
    clean(c, why, 200); scat(l, "\t", sizeof(l)); scat(l, c, sizeof(l)); scat(l, "\n", sizeof(l));
    int n = 0;
    char* b = slurp(HIST, &n);
    // the last hundred or so stay
    int from = 0;
    if (b && n > 30000) { from = n - 20000; while (from < n && b[from - 1] != '\n') from++; }
    const int ln = slen(l), keep = b ? n - from : 0;
    char* o = (char*)KernelHeap::Alloc((size_t)(keep + ln + 1));
    if (o) {
        for (int i = 0; i < keep; i++) o[i] = b[from + i];
        for (int i = 0; i < ln; i++) o[keep + i] = l[i];
        KVFS::Mkdirs("/home/user/.kurono/hotswap");
        KVFS::WriteFile(HIST, o, (uint32_t)(keep + ln));
        KVFS::Chown(HIST, 1000, 1000);
        KernelHeap::Free(o);
    }
    if (b) KernelHeap::Free(b);
    g_changes++;
}

bool FailedBefore(uint64_t build, char* why, int max) {
    int n = 0;
    char* b = slurp(HIST, &n);
    if (!b || !build) { if (b) KernelHeap::Free(b); return false; }
    static Line l;
    bool bad = false;
    for (const char* p = b; *p;) {
        p = parse(p, &l);
        if (l.build != build) continue;
        if (seq(l.kind, "back")) { bad = true; scpy(why, "this very kernel failed before (", max); when(l.at, why, max); scat(why, "): ", max); scat(why, l.why, max); scat(why, ". Change it and build it again", max); }
        else if (seq(l.kind, "in")) bad = false;
    }
    KernelHeap::Free(b);
    return bad;
}
int FailsInARow() {
    int n = 0, c = 0;
    char* b = slurp(HIST, &n);
    if (!b) return 0;
    static Line l;
    for (const char* p = b; *p;) { p = parse(p, &l); if (seq(l.kind, "back")) c++; else if (seq(l.kind, "in") || seq(l.kind, "release")) c = 0; }
    KernelHeap::Free(b);
    return c;
}

int List(char* out, int max, int lines) {
    int n = 0, at = 0;
    out[0] = 0;
    char* b = slurp(HIST, &n);
    if (!b) return 0;
    static int start[200];
    int count = 0;
    for (int i = 0; i < n; i++) if ((i == 0 || b[i - 1] == '\n') && count < 200) start[count++] = i;
    static Line l;
    for (int k = count - 1; k >= 0 && at < lines; k--) {
        parse(b + start[k], &l);
        if (seq(l.kind, "release")) continue;
        when(l.at, out, max); scat(out, "  ", max);
        if (seq(l.kind, "in")) { scat(out, "in use after ", max); snum(out, l.ms / 1000, max); scat(out, ".", max); snum(out, l.ms / 100 % 10, max); scat(out, " s: ", max); scat(out, l.what[0] ? l.what : "a new kernel", max); }
        else if (seq(l.kind, "back")) { scat(out, "came back: ", max); scat(out, l.what[0] ? l.what : "a new kernel", max); scat(out, ". ", max); scat(out, l.why, max); }
        else { scat(out, "not done: ", max); scat(out, l.why, max); }
        scat(out, "\n", max);
        at++;
    }
    KernelHeap::Free(b);
    return at;
}

bool Wait(bool alone, char* why, int max) {
    if (AudioServer::CaptureActive()) { scpy(why, "a program is using the microphone, a call or a recording", max); return true; }
    if (KCast::SharingActive()) { scpy(why, "the screen is being shared or recorded", max); return true; }
    Window* w = WindowManager::GetFocusedWindow();
    if (w && w->state == WIN_FULLSCREEN) { scpy(why, "a program fills the whole screen, a game or a film", max); return true; }
    VMHost::Info v;
    VMHost::GetInfo(&v);
    if (v.state != 0 || v.start_pending) { scpy(why, "a guest is running", max); return true; }
    if (KpkgDaemon::IsBusy() || StoreVm::Busy() || LinuxGet::Busy()) { scpy(why, "something is being installed", max); return true; }
    if (KBackup::Busy()) { scpy(why, "a backup is running", max); return true; }
    if (downloads(why, max)) return true;
    if (!alone) return false;
    const uint32_t idle = ScreenPower::IdleMs();
    if (idle < 60000) { scpy(why, "somebody is at the PC, it waits for a minute without typing and mouse", max); return true; }
    return KSwap::ProgramsBusy(idle >= 600000, why, max);
}
}
