// kswap: see kswap.h. one worker process does one swap at a time, so the steps below read top to
// bottom. window calls go to the gui thread through gui_call(); the runners of the kld containers
// stay where they are and only ask DriverPath()/DriverExited() which image comes next.
#include "../hotswap/hotswap.h"
#include "kswap.h"
#include "kasset.h"
#include "../kernel/heap.h"
#include "../kernel/elf_loader.h"
#include "../kernel/userspace.h"
#include "../kernel/pmm.h"
#include "../kernel/kld_broker.h"
#include "../kernel/kld_display.h"
#include "../linux/linux_syscall.h"
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"
#include "../fs/kvfs.h"
#include "../drivers/disklog.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../drivers/graphics.h"
#include "../drivers/outputs.h"
#include "../ui/window_manager.h"
#include "../ui/workspaces.h"
#include "../ui/wayland_server.h"
#include "../ui/notification.h"
#include "../kui/kui_kernel.h"

#ifndef KURONO_APP_ABI
#define KURONO_APP_ABI "unset"
#endif
#ifndef KURONO_KLD_ABI
#define KURONO_KLD_ABI "unset"
#endif

namespace KSwap {
namespace {

// small string helpers
int slen(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
bool seq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
void scpy(char* d, const char* s, int max) { int i = 0; while (s && s[i] && i < max - 1) { d[i] = s[i]; i++; } d[i] = 0; }
void scat(char* d, const char* s, int max) { int n = slen(d); scpy(d + n, s, max - n); }
void sdec(char* d, long long v, int max) {
    char t[24]; int n = 0; bool neg = v < 0; unsigned long long u = neg ? (unsigned long long)-v : (unsigned long long)v;
    do { t[n++] = (char)('0' + u % 10); u /= 10; } while (u && n < 22);
    if (neg) t[n++] = '-';
    char r[24]; int k = 0; while (n) r[k++] = t[--n]; r[k] = 0; scat(d, r, max);
}

const char* const APP_DIR = "/system/swap/apps";
const char* const DRV_DIR = "/system/swap/drv";
const char* const STATE_DIR = "/home/user/.cache/kurono/swap";

void say(const char* a, const char* b = nullptr, const char* c = nullptr) {
    SerialLogger::Log("[swap] "); SerialLogger::Log(a);
    if (b) SerialLogger::Log(b);
    if (c) SerialLogger::Log(c);
    SerialLogger::Log("\r\n");
}

// status of the one running job
enum Phase { IDLE = 0, BUSY = 1, WAITING = 2, DONE_OK = 3, DONE_FAIL = 4 };
volatile int g_phase = IDLE;
char g_msg[512];
volatile bool g_cancel, g_confirm;
bool g_trace;
void set_msg(const char* a, const char* b = nullptr, const char* c = nullptr, const char* d = nullptr) {
    g_msg[0] = 0;
    scat(g_msg, a, sizeof(g_msg));
    if (b) scat(g_msg, b, sizeof(g_msg));
    if (c) scat(g_msg, c, sizeof(g_msg));
    if (d) scat(g_msg, d, sizeof(g_msg));
}
void note(const char* a, const char* b = nullptr, const char* c = nullptr, const char* d = nullptr) {
    set_msg(a, b, c, d);
    say(g_msg);
}

// gui thread calls
struct GuiCall { void (*fn)(void*); void* arg; volatile int state; };
GuiCall g_gui;
uint32_t g_gui_pid;
bool gui_call(void (*fn)(void*), void* arg) {
    g_gui.fn = fn; g_gui.arg = arg;
    __atomic_store_n(&g_gui.state, 1, __ATOMIC_RELEASE);
    Graphics::MarkUIDirty();
    uint64_t t0 = Timer::GetRealMs64();
    while (__atomic_load_n(&g_gui.state, __ATOMIC_ACQUIRE) != 0) {
        if (Timer::GetRealMs64() - t0 > 15000) {
            int one = 1;
            if (__atomic_compare_exchange_n(&g_gui.state, &one, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return false;
        }
        Scheduler::SleepMs(5);
    }
    return true;
}

// files
uint8_t* read_file(const char* path, uint32_t* len) {
    int sz = KVFS::GetFileSize(path);
    if (sz <= 0 || sz > (64 << 20)) return nullptr;
    uint8_t* b = (uint8_t*)KernelHeap::Alloc((size_t)sz + 1);
    if (!b) return nullptr;
    int n = KVFS::ReadFile(path, b, (uint32_t)sz);
    if (n != sz) { KernelHeap::Free(b); return nullptr; }
    b[sz] = 0;
    *len = (uint32_t)sz;
    return b;
}
uint8_t* read_root(const char* name83, uint32_t* len) {
    uint64_t sz = 0;
    if (DiskLog::StatRootFile(name83, &sz) != 0 || sz == 0 || sz > (64u << 20)) return nullptr;
    uint32_t cl = DiskLog::ClusterBytes() ? DiskLog::ClusterBytes() : 4096;
    uint64_t want = (sz + cl - 1) / cl * cl;
    uint8_t* b = (uint8_t*)KernelHeap::Alloc((size_t)want);
    if (!b) return nullptr;
    if (DiskLog::ReadRootFile(name83, b, want, nullptr) != 0) { KernelHeap::Free(b); return nullptr; }
    *len = (uint32_t)sz;
    return b;
}
bool write_root_checked(const char* name83, const uint8_t* b, uint32_t len) {
    if (DiskLog::WriteRootFileReplace(name83, b, len) != 0) return false;
    uint32_t got = 0;
    uint8_t* r = read_root(name83, &got);
    if (!r) return false;
    bool same = got == len;
    for (uint32_t i = 0; same && i < len; i++) same = r[i] == b[i];
    KernelHeap::Free(r);
    return same;
}
// KUICALC ELF -> KUICALC OLD
void old_name(const char* name83, char* out) {
    for (int i = 0; i < 8; i++) out[i] = name83[i];
    out[8] = 'O'; out[9] = 'L'; out[10] = 'D'; out[11] = 0;
}

// the interface stamp: "<marker><16 hex>" somewhere in the file. 0 none, 1 matches, 2 differs
int find_stamp(const uint8_t* b, uint32_t len, const char* marker, const char* want, char* got, int max) {
    int m = slen(marker);
    for (uint32_t i = 0; i + (uint32_t)m + 1 < len; i++) {
        if (b[i] != (uint8_t)marker[0]) continue;
        int k = 1;
        while (k < m && b[i + k] == (uint8_t)marker[k]) k++;
        if (k < m) continue;
        int n = 0;
        while (n < max - 1 && i + m + n < len && b[i + m + n] > ' ' && b[i + m + n] < 127) { got[n] = (char)b[i + m + n]; n++; }
        got[n] = 0;
        if (!n) continue;   // the marker string alone (this file, or a tool)
        return seq(got, want) ? 1 : 2;
    }
    return 0;
}

// a static x86_64 executable whose load segments are inside the file
const char* check_elf(const uint8_t* b, uint32_t len) {
    if (len < 512 || b[0] != 0x7f || b[1] != 'E' || b[2] != 'L' || b[3] != 'F') return "not a program (no ELF header)";
    if (b[4] != 2 || b[5] != 1 || b[18] != 62 || b[19] != 0) return "not an x86_64 program";
    if (b[16] != 2 && b[16] != 3) return "not an executable";
    uint64_t phoff = *(const uint64_t*)(b + 32);
    uint16_t phsz = *(const uint16_t*)(b + 54), phn = *(const uint16_t*)(b + 56);
    if (phsz < 56 || !phn || phn > 128 || phoff + (uint64_t)phsz * phn > len) return "cut off or damaged (program headers)";
    for (int i = 0; i < phn; i++) {
        const uint8_t* p = b + phoff + (uint64_t)i * phsz;
        uint32_t type = *(const uint32_t*)p;
        if (type != 1) continue;
        uint64_t off = *(const uint64_t*)(p + 8), fsz = *(const uint64_t*)(p + 32);
        if (off > len || fsz > len - off) return "cut off or damaged (a segment ends past the file)";
    }
    return nullptr;
}

// apps
struct App {
    char name[24];
    char cur[96];        // this session's file, "" = the shipped one
    char prev[96];
    bool swapped;        // cur or prev came from a swap this boot
    bool watching;       // a new file still being tested, so no in-kernel fallback.
    uint32_t gen;
};
App g_apps[16];
struct Inst { bool used; bool exited; int rc; uint32_t pid; uint32_t seq; char name[24]; };
Inst g_inst[24];
uint32_t g_inst_seq;
Spinlock g_lock;

App* app_rec(const char* name, bool create) {
    for (auto& a : g_apps) if (a.name[0] && seq(a.name, name)) return &a;
    if (!create) return nullptr;
    for (auto& a : g_apps) if (!a.name[0]) { scpy(a.name, name, sizeof(a.name)); return &a; }
    return nullptr;
}
int live_instances(const char* name, uint32_t* pids, int max, uint32_t after_seq = 0) {
    SpinLockGuard g(g_lock);
    int n = 0;
    for (auto& i : g_inst) if (i.used && !i.exited && i.seq > after_seq && seq(i.name, name) && n < max) pids[n++] = i.pid;
    return n;
}
// an instance started after after_seq that already ended
bool died_after(const char* name, uint32_t after_seq, int* rc) {
    SpinLockGuard g(g_lock);
    for (auto& i : g_inst) if (i.used && i.exited && i.seq > after_seq && seq(i.name, name)) { *rc = i.rc; return true; }
    return false;
}

struct WinSave { uint32_t pid; int id; int x, y, w, h, sx, sy, sw, sh, state, ws; bool sticky, focused; };
struct WinList { uint32_t pids[8]; int npid; WinSave w[12]; int n; };
void gui_focused(void* a) { Window* w = WindowManager::GetFocusedWindow(); *(int*)a = w ? w->id : -1; }
// the new window takes the focus: give it back to whatever the user was in, unless that was the app itself
void gui_refocus(void* a) {
    int id = *(int*)a;
    Window* w = id >= 0 ? WindowManager::GetWindow(id) : nullptr;
    if (w && w->state != WIN_CLOSED && w->state != WIN_MINIMIZED) WindowManager::Focus(id);
}
void gui_windows(void* a) {
    WinList* l = (WinList*)a;
    l->n = 0;
    Window* ws = WindowManager::GetWindows();
    for (int i = 0; ws && i < WM_MAX_WINDOWS && l->n < 12; i++) {
        Window* w = &ws[i];
        if (w->state == WIN_CLOSED || !WaylandServer::IsWaylandWindow(w->id)) continue;
        uint32_t pid = WaylandServer::PidOfWindow(w->id);
        bool mine = false;
        for (int k = 0; k < l->npid; k++) if (pid && l->pids[k] == pid) mine = true;
        if (!mine) continue;
        WinSave& s = l->w[l->n++];
        s.pid = pid; s.id = w->id; s.x = w->x; s.y = w->y; s.w = w->w; s.h = w->h;
        s.sx = w->saved_x; s.sy = w->saved_y; s.sw = w->saved_w; s.sh = w->saved_h;
        s.state = (int)w->state; s.ws = Workspaces::OfWindow(w->id); s.sticky = Workspaces::IsSticky(w->id);
        s.focused = w->focused;
    }
}
void gui_close(void* a) {
    WinList* l = (WinList*)a;
    for (int i = 0; i < l->n; i++) WaylandServer::RequestClose(l->w[i].id);
}
struct Place { WinSave old; int id; };
void gui_place(void* a) {
    Place* p = (Place*)a;
    const WinSave& s = p->old;
    Window* w = WindowManager::GetWindow(p->id);
    if (!w) return;
    bool big = s.state == WIN_MAXIMIZED || s.state == WIN_FULLSCREEN;
    int x = big ? s.sx : s.x, y = big ? s.sy : s.y, wd = big ? s.sw : s.w, ht = big ? s.sh : s.h;
    if (w->state == WIN_MAXIMIZED) WindowManager::Restore(p->id);
    if (wd > 0 && ht > 0) { WindowManager::MoveWindow(p->id, x, y); WindowManager::ResizeWindow(p->id, wd, ht); }
    if (s.state == WIN_MAXIMIZED) WindowManager::Maximize(p->id);
    else if (s.state == WIN_FULLSCREEN) WindowManager::ToggleFullscreen(p->id);
    if (s.ws >= 0) Workspaces::MoveWindow(p->id, s.ws);
    if (s.sticky) Workspaces::SetSticky(p->id, true);
    if (s.state == WIN_MINIMIZED) WindowManager::Minimize(p->id);
    else if (s.focused) WindowManager::Focus(p->id);
    WindowManager::MarkDirty(p->id);
    if (g_trace) {
        char l[160]; l[0] = 0;
        int v[9] = { p->id, (int)w->state, w->visible ? 1 : 0, w->workspace, w->x, w->y, w->w, w->h, s.state };
        for (int k = 0; k < 9; k++) { scat(l, " ", sizeof(l)); sdec(l, v[k], sizeof(l)); }
        say("placed id state visible ws x y w h was:", l);
    }
}
void gui_launch(void* a) {
    const char* name = (const char*)a;
    if (seq(name, "terminal")) KuiKernel::LaunchRing3New(name, nullptr);
    else KuiKernel::LaunchRing3(name);
}
struct Toast { const char* title; const char* body; int kind; };
void gui_toast(void* a) {
    Toast* t = (Toast*)a;
    NotificationManager::Post(t->title, t->body, t->kind, 8000);
}
void toast(const char* title, const char* body, int kind) {
    Toast t{title, body, kind};
    gui_call(gui_toast, &t);
}

void state_path(const char* name, const char* ext, char* out, int max) {
    scpy(out, STATE_DIR, max); scat(out, "/", max); scat(out, name, max); scat(out, ext, max);
}

// start a candidate with KUI_PROBE: a kui app connects to the compositor, writes its app id to the
// probe file and exits 42 before it opens a window. proves the file starts on this kernel.
const char* probe(const char* path, const char* name, char* app_id, int max) {
    static char env[128];
    char pf[128];
    state_path(name, ".probe", pf, sizeof(pf));
    KVFS::Unlink(pf);
    scpy(env, "KUI_PROBE=", sizeof(env)); scat(env, pf, sizeof(env));
    if (!Userspace::IsReady()) Userspace::Init();
    Process* p = ElfLoader::LoadELF64FromVFS(path, name);
    if (!p) return "the kernel could not load it";
    const char* av[] = { name, nullptr };
    const char* envp[] = { "PATH=/system/bin:/usr/bin", "HOME=/home/user", "XDG_RUNTIME_DIR=/system/run/user/1000",
                           "WAYLAND_DISPLAY=wayland-0", "KUI_THEME=/system/run/kui/theme", env, nullptr };
    int rc = -1;
    if (Userspace::CanSpawnDetached()) {
        DetachedHandle h;
        if (Userspace::SpawnDetached(p, av, envp, 1000, 1000, &h) < 0) { Scheduler::DestroyProcess(p); return "it could not be started"; }
        uint64_t t0 = Timer::GetRealMs64();
        bool hung = false;
        while (Userspace::DetachedAlive(h)) {
            if (!hung && Timer::GetRealMs64() - t0 > 8000) { hung = true; Scheduler::KillProcessGroupAsync(h.kpid, nullptr); }
            Scheduler::SleepMs(5);
        }
        bool known = h.exit_known;
        int code = 0;
        if (!known) {
            LinuxSyscall::LayerLock();
            LinuxProcess* lp = LinuxSyscall::GetProcess(h.slot);
            if (lp && lp->pid == h.lpid && lp->exited) { code = lp->exit_code; known = true; }
            LinuxSyscall::LayerUnlock();
        }
        rc = Userspace::ReapDetached(h);
        if (!h.exit_known && known) rc = code;
        // the leader can be reaped between two polls: the probe file then says it
        if (!known) rc = 42;
        if (hung) { Scheduler::DestroyProcess(p); return "it did not start: no answer in 8 s"; }
    } else {
        rc = Userspace::RunProcessWithArgs(p, av, envp, 1000, 1000);
    }
    Scheduler::DestroyProcess(p);
    char b[64];
    int n = KVFS::ReadFile(pf, b, sizeof(b) - 1);
    KVFS::Unlink(pf);
    if (rc != 42 || n <= 0) {
        static char why[96];
        scpy(why, "it does not start (exit code ", sizeof(why)); sdec(why, rc, sizeof(why)); scat(why, ")", sizeof(why));
        return why;
    }
    b[n] = 0;
    scpy(app_id, b, max);
    return nullptr;
}

// wait for a window of an instance started after `after`, then 2 more seconds alive.
bool verify(const char* name, uint32_t after, WinList* l, char* why, int max) {
    uint64_t t0 = Timer::GetRealMs64(), seen = 0;
    for (;;) {
        int rc = 0;
        if (died_after(name, after, &rc)) {
            scpy(why, "it stopped right after starting (exit code ", max); sdec(why, rc, max); scat(why, ")", max);
            return false;
        }
        l->npid = live_instances(name, l->pids, 8, after);
        if (l->npid) {
            gui_call(gui_windows, l);
            if (l->n && !seen) seen = Timer::GetRealMs64();
            if (l->n && Timer::GetRealMs64() - seen > 2000) return true;
        }
        if (!seen && Timer::GetRealMs64() - t0 > 10000) { scpy(why, "it showed no window in 10 s", max); return false; }
        Scheduler::SleepMs(50);
    }
}

// only those started after `after` (a terminal's older windows hold running work)
void kill_instances(const char* name, uint32_t after = 0) {
    uint32_t pids[8];
    int n = live_instances(name, pids, 8, after);
    for (int i = 0; i < n; i++) Scheduler::KillProcessGroupAsync(pids[i], nullptr);
    uint64_t t0 = Timer::GetRealMs64();
    while (live_instances(name, pids, 8, after) && Timer::GetRealMs64() - t0 < 5000) Scheduler::SleepMs(20);
}

bool (*g_stop)() = nullptr;                    // a kernel swap's button
void (*g_waiting)(const char*) = nullptr;

// close the running copy politely. false: it stays (busy, cancelled, or the user kept it open).
bool close_running(const char* name, WinList* l) {
    char req[128], busy[128], st[128];
    state_path(name, ".req", req, sizeof(req));
    state_path(name, ".busy", busy, sizeof(busy));
    state_path(name, ".state", st, sizeof(st));
    KVFS::Unlink(busy);
    KVFS::Unlink(st);
    KVFS::WriteFile(req, "swap\n", 5);
    KVFS::Chown(req, 1000, 1000);
    gui_call(gui_close, l);
    uint64_t t0 = Timer::GetRealMs64();
    uint32_t pids[8];
    bool said = false;
    g_cancel = false;
    while (live_instances(name, pids, 8)) {
        char why[160];
        int n = KVFS::ReadFile(busy, why, sizeof(why) - 1);
        if (n > 0) {
            why[n] = 0;
            KVFS::Unlink(req); KVFS::Unlink(busy);
            note("not swapped: ", name, " is busy: ", why);
            return false;
        }
        uint64_t el = Timer::GetRealMs64() - t0;
        if (!said && el > 3000) {
            said = true;
            if (g_waiting) g_waiting(name);
            note("waiting for you: ", name, " is still open (unsaved work? answer its question). kos swap cancel stops waiting");
            g_phase = WAITING;
        }
        if (g_cancel || (g_stop && g_stop()) || el > 600000) {
            KVFS::Unlink(req);
            note("not swapped: ", name, g_cancel ? " was left as it is (cancelled)" : " stayed open for 10 minutes");
            return false;
        }
        Scheduler::SleepMs(50);
    }
    KVFS::Unlink(req);
    g_phase = BUSY;
    return true;
}

// "starts at all" and "is this app": run the candidate to its first window call,
// and only while no other copy of the app runs. a second copy beside a running
// editor would stall every ring-3 program on that cpu.
const char* probe_as(const char* path, const char* current, const char* name) {
    static char why[160];
    char id[32] = {0}, want[32] = {0}, cur[96];
    const char* w = probe(path, name, id, sizeof(id));
    if (w) return w;
    if (current[0]) scpy(cur, current, sizeof(cur));
    else { scpy(cur, "/system/apps/", sizeof(cur)); scat(cur, name, sizeof(cur)); }
    if (!probe(cur, name, want, sizeof(want)) && !seq(id, want)) {
        scpy(why, "that file is the app '", sizeof(why)); scat(why, id, sizeof(why)); scat(why, "', not ", sizeof(why)); scat(why, name, sizeof(why));
        return why;
    }
    return nullptr;
}

// put `path` ("" = the shipped file) into use for `name`. the old one returns on failure.
bool switch_app(const char* name, const char* path, bool check) {
    App* a = app_rec(name, true);
    if (!a) { note("not swapped: too many apps swapped"); return false; }
    static WinList before, after;
    int focus = -1;
    gui_call(gui_focused, &focus);
    before.npid = live_instances(name, before.pids, 8);
    before.n = 0;
    // a terminal's windows hold running work (a build, claude itself): they are left alone and the
    // new build is for new windows. every other app is closed and reopened.
    bool multi = KuiKernel::MultiInstance(name);
    int running = multi ? 0 : before.npid;
    int had = before.npid;
    if (running) {
        gui_call(gui_windows, &before);
        if (!close_running(name, &before)) return false;
    }
    char st[128], keep[128];
    state_path(name, ".state", st, sizeof(st));
    state_path(name, ".state.old", keep, sizeof(keep));
    uint32_t stlen = 0;
    uint8_t* saved = read_file(st, &stlen);   // for the fallback: the new one consumes the file
    if (saved) {
        // the paths in it are the user's: only its size unless kurono.swap.trace=1
        char line[300]; int n = 0;
        for (; g_trace && n < (int)stlen && n < (int)sizeof(line) - 1; n++) line[n] = saved[n] == '\n' ? ' ' : (char)saved[n];
        line[n] = 0;
        if (!g_trace) sdec(line, stlen, sizeof(line));
        say(name, " state: ", line);
    } else if (running) say(name, " saved no state");
    char old[96];
    scpy(old, a->cur, sizeof(old));
    scpy(a->cur, path, sizeof(a->cur));
    a->watching = true;
    char why[200];
    uint32_t mark;
    { SpinLockGuard g(g_lock); mark = g_inst_seq; }
    uint32_t first_mark = mark;
    int count = running ? running : 1;
    const char* bad = check && !(multi && had) ? probe_as(path, old, name) : nullptr;
    bool ok = !bad;
    if (bad) scpy(why, bad, sizeof(why));
    else {
        for (int i = 0; i < count; i++) gui_call(gui_launch, (void*)a->name);
        ok = verify(name, mark, &after, why, sizeof(why));
    }
    if (!ok) {
        note("the new ", name, " failed: ", why);
        kill_instances(name, first_mark);
        scpy(a->cur, old, sizeof(a->cur));
        if (saved) { KVFS::WriteFile(st, saved, stlen); KVFS::Chown(st, 1000, 1000); }
        if (running) {
            { SpinLockGuard g(g_lock); mark = g_inst_seq; }
            for (int i = 0; i < count; i++) gui_call(gui_launch, (void*)a->name);
            char why2[128];
            if (verify(name, mark, &after, why2, sizeof(why2))) {
                for (int i = 0; i < before.n && i < after.n; i++) { Place p{before.w[i], after.w[i].id}; gui_call(gui_place, &p); }
            } else say("the old one did not come back either: ", why2);
        }
        char m[256];
        scpy(m, why, sizeof(m)); scat(m, running ? ". The previous version is back." : ". The previous version stays.", sizeof(m));
        toast("Update not applied", m, NotificationManager::ICON_ERROR);
        note("not swapped: the new ", name, ": ", m);
    } else if (running) {
        for (int i = 0; i < before.n && i < after.n; i++) { Place p{before.w[i], after.w[i].id}; gui_call(gui_place, &p); }
    } else if (!had) {
        // it was not running: the window only proved it, close it again
        gui_call(gui_close, &after);
        uint64_t t0 = Timer::GetRealMs64();
        uint32_t pids[8];
        while (live_instances(name, pids, 8) && Timer::GetRealMs64() - t0 < 5000) Scheduler::SleepMs(20);
        kill_instances(name);
    }
    a->watching = false;
    gui_call(gui_refocus, &focus);   // a window that was closed has a new id: nothing happens then
    KVFS::Unlink(st);
    KVFS::Unlink(keep);
    if (saved) KernelHeap::Free(saved);
    if (ok) {
        // only the running file and the one before it stay
        if (a->prev[0] && !seq(a->prev, a->cur) && !seq(a->prev, old)) KVFS::Unlink(a->prev);
        scpy(a->prev, old, sizeof(a->prev));
        a->swapped = true;
    } else if (path[0] && !seq(path, a->prev)) {
        KVFS::Unlink(path);
    }
    return ok;
}

// copy a candidate to the kernel's own folder, so what was checked is what runs
bool stage(const char* file, const char* dir, const char* name, uint32_t gen, char* out, int max, uint8_t** buf, uint32_t* len) {
    uint8_t* b = read_file(file, len);
    if (!b && file[0] == '/' && file[1] == 't' && file[2] == 'm' && file[3] == 'p' && file[4] == '/') {
        char alt[256];
        scpy(alt, "/system", sizeof(alt)); scat(alt, file, sizeof(alt));
        b = read_file(alt, len);
    }
    if (!b) { note("not swapped: cannot read ", file, " (give the full path, at most 64 MB)"); return false; }
    const char* why = check_elf(b, *len);
    if (why) { note("not swapped: ", file, " is ", why); KernelHeap::Free(b); return false; }
    KVFS::Mkdirs(dir);
    scpy(out, dir, max); scat(out, "/", max); scat(out, name, max); scat(out, ".", max); sdec(out, gen, max);
    if (KVFS::WriteFile(out, b, *len) != 0) { note("not swapped: no room to keep a copy of ", file); KernelHeap::Free(b); return false; }
    KVFS::Chmod(out, 0755);
    *buf = b;
    return true;
}

bool app_known(const char* name) {
    char path[64];
    scpy(path, "/system/apps/", sizeof(path)); scat(path, name, sizeof(path));
    const char* n83; bool linked;
    return KuiKernel::AppInfo(name, &n83, &linked) && KVFS::Exists(path);
}

bool do_app(const char* name, const char* file) {
    KuiKernel::InstallApps();
    if (!app_known(name)) { note("not swapped: no app called ", name, " (kos swap list)"); return false; }
    if (seq(name, "installer")) { note("not swapped: the installer may be writing a disk"); return false; }
    if (!KuiKernel::Ring3Wanted(name)) { note("not swapped: ", name, " runs inside the kernel on this machine, so it needs a kernel swap"); return false; }
    App* a = app_rec(name, true);
    if (!a) { note("not swapped: too many apps swapped"); return false; }
    char path[96];
    uint8_t* b; uint32_t len;
    if (!stage(file, APP_DIR, name, ++a->gen, path, sizeof(path), &b, &len)) return false;
    char got[40];
    int st = find_stamp(b, len, "KURONO-APPABI:", KURONO_APP_ABI, got, sizeof(got));
    KernelHeap::Free(b);
    if (st != 1) {
        if (st == 0) note("not swapped: ", file, " is not a Kurono app built from this tree (no interface stamp)");
        else note("not swapped: it was built for app interface ", got, ", this kernel has " KURONO_APP_ABI ": swap the kernel");
        KVFS::Unlink(path);
        return false;
    }
    KVFS::Mkdirs(STATE_DIR);
    KVFS::Chown(STATE_DIR, 1000, 1000);
    if (!switch_app(name, path, true)) return false;
    note("swapped ", name, " for this session (kos swap keep ", name);
    scat(g_msg, " keeps it, kos swap back ", sizeof(g_msg)); scat(g_msg, name, sizeof(g_msg)); scat(g_msg, " undoes it)", sizeof(g_msg));
    return true;
}

bool forget_app_node(const char* name, const char* name83) {
    char path[64];
    scpy(path, "/system/apps/", sizeof(path)); scat(path, name, sizeof(path));
    KVFS::Unlink(path);
    KAsset::Forget(name83);
    return KAsset::EnsureVfsFile(path, name83, nullptr, nullptr);
}

struct Drv;
bool do_driver_keep(const char* name);
bool do_driver_back(const char* name);
Drv* drv_rec(const char* family);

bool do_app_keep(const char* name) {
    const char* n83; bool linked;
    if (!KuiKernel::AppInfo(name, &n83, &linked)) { note("not kept: no app called ", name); return false; }
    App* a = app_rec(name, false);
    if (!a || !a->cur[0]) { note("not kept: ", name, " has no swap of this session to keep"); return false; }
    if (linked) { note("not kept: this kernel carries ", name, " inside itself; keep needs the normal build with the app on the KURONO partition"); return false; }
    uint32_t len = 0, olen = 0;
    uint8_t* nb = read_file(a->cur, &len);
    uint8_t* ob = read_root(n83, &olen);
    char old83[12];
    old_name(n83, old83);
    bool ok = nb && ob && write_root_checked(old83, ob, olen) && write_root_checked(n83, nb, len);
    if (nb) KernelHeap::Free(nb);
    if (ob) KernelHeap::Free(ob);
    if (!ok) { note("not kept: the KURONO partition did not take the file (full, or not there)"); return false; }
    forget_app_node(name, n83);
    KVFS::Unlink(a->cur);
    a->cur[0] = 0;
    if (a->prev[0]) KVFS::Unlink(a->prev);
    a->prev[0] = 0;
    a->swapped = false;
    note("kept: ", name, " now starts the new version after a restart too (kos swap back ");
    scat(g_msg, name, sizeof(g_msg)); scat(g_msg, " returns to the old one)", sizeof(g_msg));
    return true;
}

bool do_app_back(const char* name) {
    const char* n83; bool linked;
    if (!KuiKernel::AppInfo(name, &n83, &linked)) { note("no app called ", name); return false; }
    KuiKernel::InstallApps();
    App* a = app_rec(name, true);
    if (!a) return false;
    if (a->swapped) {
        char to[96];
        scpy(to, a->prev, sizeof(to));
        if (!switch_app(name, to, false)) return false;
        note("back: ", name, " runs the version from before the last swap");
        return true;
    }
    char old83[12];
    old_name(n83, old83);
    uint32_t olen = 0, len = 0;
    uint8_t* ob = linked ? nullptr : read_root(old83, &olen);
    if (!ob) { note("nothing to go back to for ", name); return false; }
    char path[96];
    KVFS::Mkdirs(APP_DIR);
    scpy(path, APP_DIR, sizeof(path)); scat(path, "/", sizeof(path)); scat(path, name, sizeof(path)); scat(path, ".old", sizeof(path));
    KVFS::WriteFile(path, ob, olen);
    KVFS::Chmod(path, 0755);
    if (!switch_app(name, path, false)) { KernelHeap::Free(ob); return false; }
    // it runs, so put it back on the partition; the one it replaces becomes the .OLD
    uint8_t* cb = read_root(n83, &len);
    bool ok = cb && write_root_checked(n83, ob, olen) && write_root_checked(old83, cb, len);
    if (cb) KernelHeap::Free(cb);
    KernelHeap::Free(ob);
    if (!ok) { note("back for this session, but the KURONO partition did not take the old file: ", name); return false; }
    forget_app_node(name, n83);
    a->cur[0] = 0;
    a->prev[0] = 0;
    a->swapped = false;
    KVFS::Unlink(path);
    note("back: ", name, " is the previous version again, also after a restart");
    return true;
}

// drivers
enum DState { D_NORMAL = 0, D_STOPPING = 1, D_CHECKING = 2 };
enum : uint32_t {
    S_BAR = 1, S_IRQ = 2, S_DMA = 4, S_NET = 8, S_AUDIO = 16, S_DISK = 32, S_DISPLAY = 64,
    S_PLAT = 128, S_INPUT = 256, S_ANY = 512
};
const uint32_t S_SERVICE = S_BAR | S_IRQ | S_NET | S_AUDIO | S_DISK | S_DISPLAY | S_PLAT;

struct Drv {
    char family[16];
    char cur[96];        // "" = the runner's own image
    char prev[96];
    char name83[12];
    uint32_t pid;
    uint64_t as;
    volatile bool alive;
    volatile uint32_t seq;      // bumps on every start
    volatile uint32_t mask;     // what this instance has done at the broker
    volatile int state;
    volatile bool failed;       // the candidate died while being checked
    char fallback[96];          // the image to return to
    bool swapped;
    uint32_t gen;
};
Drv g_drv[12];

Drv* drv_rec(const char* family) {
    for (auto& d : g_drv) if (d.family[0] && seq(d.family, family)) return &d;
    return nullptr;
}
bool is_wifi(const char* f) { return seq(f, "hwsim") || seq(f, "iwlwifi") || seq(f, "ath11k") || seq(f, "ath12k") || seq(f, "rtw89") || seq(f, "mt7921e") || seq(f, "mt7925"); }
bool is_input(const char* f) { return seq(f, "i2chid") || seq(f, "usbxhci"); }
bool is_storage(const char* f) { return seq(f, "usb_storage") || seq(f, "ahci") || seq(f, "virtio_blk"); }

const char* refusal(const Drv* d) {
    if (is_storage(d->family) || (d->mask & S_DISK))
        return "it is a storage driver that holds a disk: stopping it would pull the disk out from under mounted files";
    if ((d->mask & S_DISPLAY) && Outputs::Connected() <= 1)
        return "it draws the only screen: there would be no picture while it restarts";
    return nullptr;
}

// one stop + start of the container on the image now in d->cur. true when healthy.
bool restart_and_check(Drv* d, uint32_t want, bool wifi, const char* fallback, char* why, int max) {
    scpy(d->fallback, fallback, sizeof(d->fallback));
    d->failed = false;
    if (wifi) {
        KVFS::Unlink("/system/run/kld/wifi_state");
        KVFS::Unlink("/system/run/kld/wifi_scan");
        KVFS::Unlink("/system/run/kld/wifi_ctl");
    }
    uint32_t s0 = d->seq;
    d->state = D_STOPPING;
    if (d->alive) Scheduler::KillProcessGroupAsync(d->pid, nullptr);
    uint64_t t0 = Timer::GetRealMs64();
    while (d->seq == s0) {
        if (Timer::GetRealMs64() - t0 > 30000) { d->state = D_NORMAL; scpy(why, "the driver did not restart in 30 s", max); return false; }
        Scheduler::SleepMs(20);
    }
    t0 = Timer::GetRealMs64();
    uint64_t good = 0;
    for (;;) {
        if (d->failed) { scpy(why, "it stopped right after starting", max); return false; }
        bool up = d->alive && (d->mask & want) == want && (!wifi || KVFS::Exists("/system/run/kld/wifi_state"));
        if (up && !good) good = Timer::GetRealMs64();
        if (good && Timer::GetRealMs64() - good > 4000) return true;
        if (!good && Timer::GetRealMs64() - t0 > 30000) {
            scpy(why, "it did not take the device up in 30 s", max);
            return false;
        }
        Scheduler::SleepMs(50);
    }
}

bool switch_driver(Drv* d, const char* path) {
    uint32_t want = d->mask & S_SERVICE;
    if (!want) want = d->mask & S_ANY;
    bool wifi = is_wifi(d->family) && KVFS::Exists("/system/run/kld/wifi_state");
    char old[96], why[128];
    scpy(old, d->cur, sizeof(old));
    scpy(d->cur, path, sizeof(d->cur));
    bool ok = restart_and_check(d, want, wifi, old, why, sizeof(why));
    if (ok && is_input(d->family)) {
        // an input driver that looks healthy but sends nothing would leave no pointer or keys:
        // it stays only when input arrives from it, or someone confirms.
        g_confirm = false;
        uint64_t t0 = Timer::GetRealMs64();
        if (!(d->mask & S_INPUT)) {
            note("waiting for you: use the device of ", d->family, " (or kos swap confirm) within 30 s, else the old driver comes back");
            toast("Driver updated", "Use the touchpad or keyboard now, or the old driver comes back in 30 s.", NotificationManager::ICON_WARNING);
            g_phase = WAITING;
        }
        while (!(d->mask & S_INPUT) && !g_confirm && !g_cancel && Timer::GetRealMs64() - t0 < 30000 && d->alive) Scheduler::SleepMs(50);
        g_phase = BUSY;
        if (!(d->mask & S_INPUT) && !g_confirm) { ok = false; scpy(why, "no input came from it and nobody confirmed", sizeof(why)); }
    }
    if (!ok) {
        note("the new ", d->family, " failed: ", why);
        scpy(d->cur, old, sizeof(d->cur));
        char why2[128];
        bool back = true;
        if (d->failed && d->alive) {
            // the runner already loaded the old image when the candidate died
            uint64_t t0 = Timer::GetRealMs64();
            while (((d->mask & want) != want || (wifi && !KVFS::Exists("/system/run/kld/wifi_state"))) &&
                   Timer::GetRealMs64() - t0 < 30000) Scheduler::SleepMs(50);
            back = (d->mask & want) == want;
        } else back = restart_and_check(d, want, wifi, old, why2, sizeof(why2));
        d->state = D_NORMAL;
        if (path[0] && !seq(path, d->prev)) KVFS::Unlink(path);
        char m[256];
        scpy(m, why, sizeof(m)); scat(m, back ? ". The previous driver is back." : ". The previous driver did not come back: restart the computer.", sizeof(m));
        toast("Driver not updated", m, NotificationManager::ICON_ERROR);
        note("not swapped: the new ", d->family, ": ", m);
        return false;
    }
    d->state = D_NORMAL;
    if (d->prev[0] && !seq(d->prev, d->cur) && !seq(d->prev, old)) KVFS::Unlink(d->prev);
    scpy(d->prev, old, sizeof(d->prev));
    d->swapped = true;
    return true;
}

bool do_driver(const char* family, const char* file) {
    Drv* d = drv_rec(family);
    if (!d || !d->alive) { note("not swapped: no ", family, d ? " driver is running: it has stopped, kld reload with its name (and a file) starts it" : " driver is running (kos swap list)"); return false; }
    const char* no = refusal(d);
    if (no) { note("not swapped: ", family, ": ", no); return false; }
    char path[96];
    uint8_t* b; uint32_t len;
    if (!stage(file, DRV_DIR, family, ++d->gen, path, sizeof(path), &b, &len)) return false;
    char got[40];
    int st = find_stamp(b, len, "KURONO-KLDABI:", KURONO_KLD_ABI, got, sizeof(got));
    KernelHeap::Free(b);
    if (st == 2) {
        note("not swapped: it was built for driver interface ", got, ", this kernel has " KURONO_KLD_ABI ": swap the kernel");
        KVFS::Unlink(path);
        return false;
    }
    if (st == 0) say(family, ": the image has no interface stamp, relying on the health check");
    if (!switch_driver(d, path)) return false;
    note("swapped the ", family, " driver for this session");
    scat(g_msg, " (kos swap keep ", sizeof(g_msg)); scat(g_msg, family, sizeof(g_msg));
    scat(g_msg, " keeps it, kos swap back ", sizeof(g_msg)); scat(g_msg, family, sizeof(g_msg)); scat(g_msg, " undoes it)", sizeof(g_msg));
    return true;
}

bool do_driver_keep(const char* family) {
    Drv* d = drv_rec(family);
    if (!d || !d->cur[0]) { note("not kept: ", family, " has no swap of this session to keep"); return false; }
    if (!d->name83[0]) { note("not kept: ", family, " has no file on the KURONO partition"); return false; }
    uint32_t len = 0, olen = 0;
    uint8_t* nb = read_file(d->cur, &len);
    uint8_t* ob = read_root(d->name83, &olen);
    char old83[12];
    old_name(d->name83, old83);
    bool ok = nb && (!ob || write_root_checked(old83, ob, olen)) && write_root_checked(d->name83, nb, len);
    if (nb) KernelHeap::Free(nb);
    if (ob) KernelHeap::Free(ob);
    if (!ok) { note("not kept: the KURONO partition did not take the file (full, or not there)"); return false; }
    KAsset::Forget(d->name83);
    d->swapped = false;   // cur stays in use; the partition now holds the same
    if (d->prev[0]) KVFS::Unlink(d->prev);
    d->prev[0] = 0;
    note("kept: ", family, " starts from the new image after a restart too (kos swap back ");
    scat(g_msg, family, sizeof(g_msg)); scat(g_msg, " returns to the old one)", sizeof(g_msg));
    return true;
}

bool do_driver_back(const char* family) {
    Drv* d = drv_rec(family);
    if (!d || !d->alive) { note("no ", family, " driver is running"); return false; }
    if (d->swapped) {
        char to[96];
        scpy(to, d->prev, sizeof(to));
        if (!switch_driver(d, to)) return false;
        note("back: ", family, " runs the driver from before the last swap");
        return true;
    }
    char old83[12];
    uint32_t olen = 0, len = 0;
    if (!d->name83[0]) { note("nothing to go back to for ", family); return false; }
    old_name(d->name83, old83);
    uint8_t* ob = read_root(old83, &olen);
    if (!ob) { note("nothing to go back to for ", family); return false; }
    char path[96];
    KVFS::Mkdirs(DRV_DIR);
    scpy(path, DRV_DIR, sizeof(path)); scat(path, "/", sizeof(path)); scat(path, family, sizeof(path)); scat(path, ".old", sizeof(path));
    KVFS::WriteFile(path, ob, olen);
    KVFS::Chmod(path, 0755);
    if (!switch_driver(d, path)) { KernelHeap::Free(ob); return false; }
    uint8_t* cb = read_root(d->name83, &len);
    bool ok = cb && write_root_checked(d->name83, ob, olen) && write_root_checked(old83, cb, len);
    if (cb) KernelHeap::Free(cb);
    KernelHeap::Free(ob);
    KAsset::Forget(d->name83);
    d->swapped = false;
    if (!ok) { note("back for this session, but the KURONO partition did not take the old file: ", family); return false; }
    note("back: ", family, " is the previous driver again, also after a restart");
    return true;
}

// `kos swap apply <list>`: the lines the workshop's build leaves in <tree>/build/kwork.changed
// ("app|driver NAME PATH", "kernel - PATH", "program NAME PATH", "driver-source FILE"; a relative PATH
// is from the tree). apps and drivers are swapped; what is left is named. an app's source is also built
// into the kernel as its fallback, so a kernel line alone does not stop the app: tools/swap/touches.sh
// says whether the change is really the kernel's.
bool do_apply(const char* list) {
    uint32_t len = 0;
    uint8_t* b = read_file(list, &len);
    if (!b) { note("not swapped: cannot read ", list); return false; }
    char tree[256];
    scpy(tree, list, sizeof(tree));
    for (int cuts = 0, i = slen(tree) - 1; i > 0 && cuts < 2; i--) if (tree[i] == '/') { tree[i] = 0; cuts++; }
    static char all[256], left[160];
    all[0] = 0; left[0] = 0;
    bool ok = true;
    int done = 0;
    for (uint32_t i = 0; i < len && ok;) {
        char w[3][160];
        for (int k = 0; k < 3; k++) {
            int n = 0;
            while (i < len && b[i] == ' ') i++;
            while (i < len && b[i] != ' ' && b[i] != '\n' && b[i] != '\r' && n < 159) w[k][n++] = (char)b[i++];
            w[k][n] = 0;
        }
        while (i < len && b[i] != '\n') i++;
        if (i < len) i++;
        if (!w[0][0]) continue;
        bool app = seq(w[0], "app"), drv = seq(w[0], "driver");
        if (!app && !drv) {
            const char* what = seq(w[0], "kernel") ? " kernel" : seq(w[0], "driver-source") ? " driver sources (build them first)" : " programs";
            bool have = false;
            for (int a = 0; left[a] && !have; a++) {
                int c = 0;
                while (what[c] && left[a + c] == what[c]) c++;
                have = !what[c];
            }
            if (!have) scat(left, what, sizeof(left));
            continue;
        }
        char path[400];
        if (w[2][0] == '/') scpy(path, w[2], sizeof(path));
        else { scpy(path, tree, sizeof(path)); scat(path, "/", sizeof(path)); scat(path, w[2], sizeof(path)); }
        ok = app ? do_app(w[1], path) : do_driver(w[1], path);
        if (ok) { done++; scat(all, " ", sizeof(all)); scat(all, w[1], sizeof(all)); }
    }
    KernelHeap::Free(b);
    if (!ok) {
        if (done) { char m[512]; scpy(m, g_msg, sizeof(m)); note(m, ". Already swapped:", all); }
        return false;
    }
    note(done ? "swapped for this session:" : "nothing to swap", all, left[0] ? ". Not swapped live:" : "", left);
    return true;
}

// the worker
enum { J_APP = 1, J_DRIVER = 2, J_KEEP = 3, J_BACK = 4, J_APPLY = 5 };
struct JobReq { volatile int kind; char name[24]; char file[256]; };
JobReq g_job;
bool g_worker;

void worker() {
    for (;;) {
        int k = __atomic_load_n(&g_job.kind, __ATOMIC_ACQUIRE);
        if (!k) { Scheduler::SleepMs(30); continue; }
        bool ok = false;
        bool drv = drv_rec(g_job.name) != nullptr;
        if (k == J_APPLY) ok = do_apply(g_job.file);
        else if (k == J_APP) ok = do_app(g_job.name, g_job.file);
        else if (k == J_DRIVER) ok = do_driver(g_job.name, g_job.file);
        else if (k == J_KEEP) ok = drv ? do_driver_keep(g_job.name) : do_app_keep(g_job.name);
        else if (k == J_BACK) ok = drv ? do_driver_back(g_job.name) : do_app_back(g_job.name);
        g_job.kind = 0;
        __atomic_store_n(&g_phase, ok ? DONE_OK : DONE_FAIL, __ATOMIC_RELEASE);
    }
}

// what a leak would show in: windows, wayland clients, app processes, used memory
void census(char* out, int max) {
    int wins = 0;
    Window* ws = WindowManager::GetWindows();
    for (int i = 0; ws && i < WM_MAX_WINDOWS; i++) if (ws[i].state != WIN_CLOSED) wins++;
    int inst = 0;
    { SpinLockGuard g(g_lock); for (auto& i : g_inst) if (i.used && !i.exited) inst++; }
    scat(out, "census: windows=", max); sdec(out, wins, max);
    scat(out, " wl_clients=", max); sdec(out, WaylandServer::ClientCount(), max);
    scat(out, " surfaces=", max); sdec(out, WaylandServer::SurfaceCount(), max);
    scat(out, " apps=", max); sdec(out, inst, max);
    scat(out, " used_kb=", max); sdec(out, (long long)(PMM::GetUsedFrames() * 4), max);
    scat(out, "\n", max);
}

void list(char* out, int max) {
    scat(out, "apps (name: running, what is in use)\n", max);
    KuiKernel::InstallApps();
    for (int i = 0;; i++) {
        const char* n = KuiKernel::AppName(i);
        if (!n) break;
        if (!app_known(n)) continue;
        uint32_t pids[8];
        int c = live_instances(n, pids, 8);
        App* a = app_rec(n, false);
        scat(out, "  ", max); scat(out, n, max); scat(out, c ? ": running, " : ": ", max);
        scat(out, a && a->cur[0] ? "swapped for this session" : "as installed", max);
        scat(out, "\n", max);
    }
    scat(out, "drivers\n", max);
    for (auto& d : g_drv) {
        if (!d.family[0]) continue;
        scat(out, "  ", max); scat(out, d.family, max); scat(out, d.alive ? ": running" : ": stopped", max);
        if (d.cur[0]) scat(out, ", swapped", max);
        const char* no = refusal(&d);
        if (no) { scat(out, " (cannot be swapped: ", max); scat(out, no, max); scat(out, ")", max); }
        scat(out, "\n", max);
    }
}

}  // namespace

// hooks

bool AppPath(const char* name, char* out, int max) {
    App* a = app_rec(name, false);
    if (!a || !a->cur[0]) return false;
    scpy(out, a->cur, max);
    return true;
}

void AppStarted(const char* name, uint32_t pid) {
    SpinLockGuard g(g_lock);
    Inst* f = nullptr;
    for (auto& i : g_inst) if (!i.used) { f = &i; break; }
    if (!f) for (auto& i : g_inst) if (i.exited && (!f || i.seq < f->seq)) f = &i;
    if (!f) return;
    f->used = true; f->exited = false; f->rc = 0; f->pid = pid; f->seq = ++g_inst_seq;
    scpy(f->name, name, sizeof(f->name));
}

void AppExited(uint32_t pid, int rc) {
    SpinLockGuard g(g_lock);
    for (auto& i : g_inst) if (i.used && !i.exited && i.pid == pid) { i.exited = true; i.rc = rc; }
}

bool AppLaunchFailed(const char* name) {
    App* a = app_rec(name, false);
    if (!a || !a->watching) return false;
    AppStarted(name, 0);   // a load that failed counts as a start that died
    AppExited(0, -1);
    return true;
}

bool AppStatePath(const char* name, char* out, int max) {
    state_path(name, ".state", out, max);
    return KVFS::Exists(out);
}

void AppBootRecover(const char* name83) {
    uint64_t sz = 0;
    if (DiskLog::StatRootFile(name83, &sz) == 0 && sz) return;
    char old83[12];
    old_name(name83, old83);
    uint32_t len = 0;
    uint8_t* b = read_root(old83, &len);
    if (!b) return;
    bool ok = write_root_checked(name83, b, len);
    KernelHeap::Free(b);
    say("a keep was cut short, the previous file is back: ", ok ? "yes" : "no");
}

const char* DriverPath(const char* family, const char* fallback) {
    Drv* d = drv_rec(family);
    return d && d->cur[0] ? d->cur : fallback;
}

Drv* drv_add_locked(const char* family) {
    SpinLockGuard g(g_lock);
    Drv* d = drv_rec(family);
    if (d) return d;
    for (auto& e : g_drv) if (!e.family[0]) { scpy(e.family, family, sizeof(e.family)); return &e; }
    return nullptr;
}

void DriverNamed(const char* family, const char* name83) {
    Drv* d = drv_add_locked(family);
    if (d && name83) scpy(d->name83, name83, sizeof(d->name83));
}

void DriverStarted(const char* family, uint32_t pid, uint64_t as) {
    Drv* d = drv_add_locked(family);
    if (!d) return;
    d->pid = pid;
    d->mask = 0;
    d->as = as;
    d->alive = true;
    if (d->state == D_STOPPING) d->state = D_CHECKING;
    __atomic_add_fetch(&d->seq, 1, __ATOMIC_ACQ_REL);
}

bool DriverExited(const char* family) {
    Drv* d = drv_rec(family);
    if (!d) return false;
    d->alive = false;
    d->as = 0;
    if (d->state == D_STOPPING) return true;
    if (d->state == D_CHECKING) {
        // the candidate died on its own: the runner loads the previous image at once
        d->failed = true;
        scpy(d->cur, d->fallback, sizeof(d->cur));
        d->state = D_NORMAL;
        return true;
    }
    return false;
}

bool DriverLoadFailed(const char* family) {
    if (!DriverSwapping(family)) return false;
    DriverStarted(family, 0, 0);
    return DriverExited(family);
}

void DriverOp(uint64_t as, uint32_t op) {
    for (auto& d : g_drv) {
        if (d.as != as || !d.alive) continue;
        uint32_t m = S_ANY;
        if (op == KldBroker::KLD_OP_MAP_BAR) m |= S_BAR;
        else if (op >= KldBroker::KLD_OP_MSI_ALLOC && op <= KldBroker::KLD_OP_IRQ_LINE_UNMASK && op != KldBroker::KLD_OP_MSI_FREE && op != KldBroker::KLD_OP_MSIX_FREE) m |= S_IRQ;
        else if (op == KldBroker::KLD_OP_DMA_ALLOC) m |= S_DMA;
        else if (op == KldBroker::KLD_OP_NET_ATTACH) m |= S_NET;
        else if (op == KldBroker::KLD_OP_AUDIO_ATTACH) m |= S_AUDIO;
        else if (op == KldBroker::KLD_OP_DISK_ATTACH) m |= S_DISK;
        else if (op == KldBroker::KLD_OP_DISPLAY_ATTACH) m |= S_DISPLAY;
        else if (op == KldBroker::KLD_OP_PLAT_MAP) m |= S_PLAT;
        else if (op == KldBroker::KLD_OP_INPUT_POINTER || op == KldBroker::KLD_OP_INPUT_KEY || op == KldBroker::KLD_OP_INPUT_ABS || op == KldBroker::KLD_OP_INPUT_TOUCH) m |= S_INPUT;
        if ((d.mask & m) != m) __atomic_or_fetch(&d.mask, m, __ATOMIC_RELAXED);
        return;
    }
}

bool DriverSwapping(const char* family) {
    Drv* d = drv_rec(family);
    return d && d->state != D_NORMAL;
}

// the session over a kernel swap
namespace {
const char* const SESSION_DIR = "/home/user/.kurono/hotswap";
void session_path(const char* name, char* out, int max) { scpy(out, SESSION_DIR, max); scat(out, "/", max); scat(out, name, max); }
bool move_file(const char* from, const char* to) {
    uint32_t n = 0;
    uint8_t* b = read_file(from, &n);
    if (!b) return false;
    const bool ok = KVFS::WriteFile(to, b, n) == 0;
    KernelHeap::Free(b);
    KVFS::Chown(to, 1000, 1000);
    KVFS::Unlink(from);
    return ok;
}
void add_line(char* o, int max, const char* app, int nr, const WinSave& s) {
    const int v[13] = { nr, s.x, s.y, s.w, s.h, s.sx, s.sy, s.sw, s.sh, s.state, s.ws, s.sticky ? 1 : 0, s.focused ? 1 : 0 };
    scat(o, app, max);
    for (int i = 0; i < 13; i++) { scat(o, " ", max); sdec(o, v[i], max); }
    scat(o, "\n", max);
}
bool wait_window(uint32_t mark, const char* name, WinList* l) {
    const uint64_t t0 = Timer::GetRealMs64();
    for (;;) {
        int rc;
        l->n = 0;
        l->npid = live_instances(name, l->pids, 8, mark);
        if (l->npid) gui_call(gui_windows, l);
        if (l->n) return true;
        if (died_after(name, mark, &rc) || Timer::GetRealMs64() - t0 > 12000) return false;
        Scheduler::SleepMs(20);
    }
}
}

// asked one window at a time, the answer is <app>.ok or <app>.busy
bool ProgramsBusy(bool nobody, char* why, int max) {
    static WinList l;
    KVFS::Mkdirs(STATE_DIR); KVFS::Chown(STATE_DIR, 1000, 1000);
    for (int i = 0;; i++) {
        const char* name = KuiKernel::AppName(i);
        if (!name) break;
        uint32_t pids[8];
        const int n = live_instances(name, pids, 8);
        char req[128], ok[128], busy[128];
        state_path(name, ".req", req, sizeof(req)); state_path(name, ".ok", ok, sizeof(ok)); state_path(name, ".busy", busy, sizeof(busy));
        for (int k = 0; k < n; k++) {
            l.npid = 1; l.pids[0] = pids[k]; l.n = 0;
            gui_call(gui_windows, &l);
            for (int q = 0; q < l.n; q++) {
                static WinList one;
                one.npid = 1; one.pids[0] = pids[k]; one.n = 1; one.w[0] = l.w[q];
                KVFS::Unlink(ok); KVFS::Unlink(busy);
                KVFS::WriteFile(req, "ask\n", 4); KVFS::Chown(req, 1000, 1000);
                gui_call(gui_close, &one);
                const uint64_t t0 = Timer::GetRealMs64();
                char b[160]; int got = 0; bool yes = false;
                while (!yes && Timer::GetRealMs64() - t0 < 3000) {
                    if (KVFS::Exists(ok)) { yes = true; break; }
                    got = KVFS::ReadFile(busy, b, sizeof(b) - 1);
                    if (got > 0) break;
                    Scheduler::SleepMs(10);
                }
                KVFS::Unlink(req); KVFS::Unlink(ok); KVFS::Unlink(busy);
                if (yes) continue;
                b[got > 0 ? got : 0] = 0;
                if (got > 0) scpy(why, b, max);
                else { scpy(why, name, max); scat(why, " does not answer", max); }
                return true;
            }
        }
    }
    // programs from outside: nobody can ask them. firefox keeps its tabs itself
    struct Other { char name[48]; };
    static Other o;
    o.name[0] = 0;
    gui_call([](void* a) {
        Other* r = (Other*)a;
        Window* ws = WindowManager::GetWindows();
        for (int i = 0; ws && i < WM_MAX_WINDOWS && !r->name[0]; i++) {
            if (ws[i].state == WIN_CLOSED || !WaylandServer::IsWaylandWindow(ws[i].id)) continue;
            const uint32_t pid = WaylandServer::PidOfWindow(ws[i].id);
            bool ours = false;
            { SpinLockGuard g(g_lock); for (auto& k : g_inst) if (k.used && !k.exited && k.pid == pid) ours = true; }
            if (!ours) scpy(r->name, ws[i].title, sizeof(r->name));
        }
    }, &o);
    if (!o.name[0]) return false;
    bool fox = false;
    for (const char* p = o.name; *p; p++) { const char* f = "Firefox"; int i = 0; while (f[i] && p[i] == f[i]) i++; if (!f[i]) fox = true; }
    if (fox && nobody) return false;
    scpy(why, o.name[0] ? o.name : "a program", max); scat(why, fox ? " is open and the PC was used in the last ten minutes" : " is open, and nobody can tell whether its work is saved", max);
    return true;
}
bool Busy() { return __atomic_load_n(&g_job.kind, __ATOMIC_ACQUIRE) != 0; }
void SessionForget() { char p[96]; session_path("session", p, sizeof(p)); KVFS::Unlink(p); }

bool SessionSave(bool (*stop)(), void (*waiting)(const char* app), char* why, int max) {
    static char all[4096];
    all[0] = 0;
    KVFS::Mkdirs(SESSION_DIR); KVFS::Chown(SESSION_DIR, 1000, 1000);
    KVFS::Mkdirs(STATE_DIR); KVFS::Chown(STATE_DIR, 1000, 1000);
    char file[96], req[128], from[128], to[128];
    session_path("session", file, sizeof(file));
    auto put = [&]() { KVFS::WriteFile(file, all, (uint32_t)slen(all)); };
    static WinList l;
    int front = -1;                                 // closing one window gives the focus to another
    gui_call(gui_focused, &front);
    g_stop = stop; g_waiting = waiting;
    bool ok = true;
    for (int i = 0; ok; i++) {
        const char* name = KuiKernel::AppName(i);
        if (!name) break;
        if (KuiKernel::MultiInstance(name) || seq(name, "installer")) continue;
        l.npid = live_instances(name, l.pids, 8); l.n = 0;
        if (!l.npid) continue;
        gui_call(gui_windows, &l);
        if (!l.n) continue;
        const int n0 = slen(all);
        l.w[0].focused = l.w[0].id == front;
        add_line(all, sizeof(all), name, 0, l.w[0]);
        if (!close_running(name, &l)) { ok = false; all[n0] = 0; scpy(why, g_msg, max); break; }
        state_path(name, ".state", from, sizeof(from));
        session_path(name, to, sizeof(to)); scat(to, ".state", sizeof(to));
        KVFS::Unlink(to);
        if (KVFS::Exists(from)) move_file(from, to);
        put();
    }
    g_stop = nullptr; g_waiting = nullptr;
    // the terminals last, a program started from one ends with it. one at a time: each gets a number for its text
    uint32_t pids[8];
    const int nt = live_instances("terminal", pids, 8);
    state_path("terminal", ".req", req, sizeof(req));
    for (int i = 0; ok && i < nt; i++) {
        l.npid = 1; l.pids[0] = pids[i]; l.n = 0;
        gui_call(gui_windows, &l);
        if (!l.n) continue;
        char nr[16]; nr[0] = 0; sdec(nr, i, sizeof(nr));
        KVFS::WriteFile(req, nr, (uint32_t)slen(nr)); KVFS::Chown(req, 1000, 1000);
        l.w[0].focused = l.w[0].id == front;
        add_line(all, sizeof(all), "terminal", i, l.w[0]);
        put();
        gui_call(gui_close, &l);
        const uint64_t t0 = Timer::GetRealMs64();
        for (;;) {
            uint32_t now[8];
            const int n = live_instances("terminal", now, 8);
            bool there = false;
            for (int k = 0; k < n; k++) if (now[k] == pids[i]) there = true;
            if (!there) break;
            if (Timer::GetRealMs64() - t0 > 5000) { say("a terminal does not close by itself"); break; }
            Scheduler::SleepMs(20);
        }
        KVFS::Unlink(req);
        if (stop && stop()) { scpy(why, "stopped", max); ok = false; }
    }
    g_phase = IDLE;
    if (all[0]) say("session written down"); else SessionForget();
    return ok;
}

int SessionRestore() {
    char file[96], from[128], to[128];
    session_path("session", file, sizeof(file));
    uint32_t len = 0;
    uint8_t* b = read_file(file, &len);
    if (!b) return 0;
    KuiKernel::InstallApps();
    static WinList l;
    int back = 0, focus = -1;
    for (uint32_t i = 0; i < len;) {
        static char app[24];
        int n = 0, v[13] = { 0 };
        while (i < len && b[i] != ' ' && b[i] != '\n' && n < 23) app[n++] = (char)b[i++];
        app[n] = 0;
        for (int k = 0; k < 13; k++) {
            while (i < len && b[i] == ' ') i++;
            bool neg = i < len && b[i] == '-'; if (neg) i++;
            while (i < len && b[i] >= '0' && b[i] <= '9') v[k] = v[k] * 10 + (b[i++] - '0');
            if (neg) v[k] = -v[k];
        }
        while (i < len && b[i] != '\n') i++;
        i++;
        if (!app_known(app)) continue;
        const bool term = KuiKernel::MultiInstance(app);
        uint32_t pids[8];
        if (!term && live_instances(app, pids, 8)) continue;      // it is open already
        state_path(app, ".state", to, sizeof(to));
        if (term) {
            char t[128]; session_path("term.", t, sizeof(t)); sdec(t, v[0], sizeof(t));
            KVFS::WriteFile(to, t, (uint32_t)slen(t)); KVFS::Chown(to, 1000, 1000);
        } else {
            session_path(app, from, sizeof(from)); scat(from, ".state", sizeof(from));
            uint32_t sl = 0;
            if (uint8_t* st = read_file(from, &sl)) { KVFS::WriteFile(to, st, sl); KVFS::Chown(to, 1000, 1000); KernelHeap::Free(st); }
        }
        uint32_t mark;
        { SpinLockGuard g(g_lock); mark = g_inst_seq; }
        gui_call(gui_launch, (void*)app);
        if (!wait_window(mark, app, &l)) { say("did not come back: ", app); KVFS::Unlink(to); continue; }
        Place p;
        p.old.pid = 0; p.old.id = 0; p.old.x = v[1]; p.old.y = v[2]; p.old.w = v[3]; p.old.h = v[4];
        p.old.sx = v[5]; p.old.sy = v[6]; p.old.sw = v[7]; p.old.sh = v[8]; p.old.state = v[9]; p.old.ws = v[10];
        p.old.sticky = v[11] != 0; p.old.focused = v[12] != 0;
        p.id = l.w[0].id;
        gui_call(gui_place, &p);
        if (p.old.focused) focus = p.id;
        back++;
        // the state is read when the program sets up its first window
        for (int k = 0; k < 100 && KVFS::Exists(to); k++) Scheduler::SleepMs(20);
        KVFS::Unlink(to);
    }
    KernelHeap::Free(b);
    if (focus >= 0) gui_call(gui_refocus, &focus);
    say("the session is back");
    return back;
}

void SetTrace(bool on) { g_trace = on; }

void GuiPump() {
    if (!g_gui_pid) { Process* p = Scheduler::GetCurrentProcess(); g_gui_pid = p ? p->pid : 0; }
    if (__atomic_load_n(&g_gui.state, __ATOMIC_ACQUIRE) != 1) return;
    g_gui.fn(g_gui.arg);
    __atomic_store_n(&g_gui.state, 0, __ATOMIC_RELEASE);
}

int Command(int argc, const char** argv, char* out, int mx) {
    out[0] = 0;
    const char* sub = argc >= 3 ? argv[2] : "help";
    if (seq(sub, "list")) { list(out, mx); return 0; }
    if (seq(sub, "kernel")) return HotSwap::Command(argc - 3, argv + 3, out, mx);
    if (seq(sub, "status")) {
        int p = g_phase;
        scat(out, p == IDLE ? "nothing swapped yet" : g_msg, mx);
        scat(out, "\n", mx);
        census(out, mx);
        return p == DONE_FAIL ? 1 : (p == BUSY || p == WAITING) ? 3 : 0;
    }
    if (seq(sub, "confirm")) { g_confirm = true; scat(out, "confirmed\n", mx); return 0; }
    if (seq(sub, "cancel")) { g_cancel = true; scat(out, "cancelling\n", mx); return 0; }
    int kind = 0;
    if (seq(sub, "app") && argc >= 5) kind = J_APP;
    else if (seq(sub, "driver") && argc >= 5) kind = J_DRIVER;
    else if (seq(sub, "keep") && argc >= 4) kind = J_KEEP;
    else if (seq(sub, "back") && argc >= 4) kind = J_BACK;
    else if (seq(sub, "apply") && argc >= 4) kind = J_APPLY;
    if (!kind) {
        scat(out, "kos swap list | app <name> <file> | driver <family> <file> | keep <name> | back <name>\n"
                  "         apply <list> | status | confirm | cancel\n", mx);
        return 2;
    }
    if (__atomic_load_n(&g_job.kind, __ATOMIC_ACQUIRE)) { scat(out, "another swap is running (kos swap status)\n", mx); return 1; }
    if (!g_worker) {
        g_worker = Scheduler::SpawnKernelProcess("kswap", worker, PRIO_NORMAL, 64, 64 * 1024) != 0;
        if (!g_worker) { scat(out, "no worker process\n", mx); return 1; }
    }
    scpy(g_job.name, argv[3], sizeof(g_job.name));
    scpy(g_job.file, kind == J_APPLY ? argv[3] : argc >= 5 ? argv[4] : "", sizeof(g_job.file));
    set_msg("working");
    g_phase = BUSY;
    __atomic_store_n(&g_job.kind, kind, __ATOMIC_RELEASE);
    // the gui thread cannot wait for its own window work
    Process* me = Scheduler::GetCurrentProcess();
    if (me && g_gui_pid && me->pid == g_gui_pid) { scat(out, "started (kos swap status)\n", mx); return 0; }
    uint64_t t0 = Timer::GetRealMs64();
    while (g_phase == BUSY && Timer::GetRealMs64() - t0 < 120000) Scheduler::SleepMs(20);
    int p = g_phase;
    scat(out, g_msg, mx);
    scat(out, "\n", mx);
    return p == DONE_OK ? 0 : p == DONE_FAIL ? 1 : 3;
}

}  // namespace KSwap

// end of file.
