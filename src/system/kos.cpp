// kos: the whole machine from one command (see kos.h).
#include "../proc/kernel_processes.h"
#include "../hotswap/care.h"
#include "../hotswap/hotswap.h"
#include "../fs/pathbuf.h"
#include "kos.h"
#include "../ui/uitext.h"
#include "../apps/workshop.h"
#include "../security/admin.h"
#include "screenshot.h"
#include "kdriver.h"   // kos driver list|log|restart
#include "ui_config.h"
#include "kernel_slots.h"
#include "../shell/shell.h"
#include "../fs/kvfs.h"
#include "../drivers/disklog.h"
#include "../kernel/pmm.h"
#include "../drivers/serial.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"
#include "../kernel/heap.h"
#include "../proc/scheduler.h"
#include "../ui/window_manager.h"
#include "../ui/desktop.h"
#include "../net/network.h"
#include "../net/tcpip.h"
#include "../linux/linux_syscall.h"
#include "../drivers/keyboard.h"
#include "../drivers/mouse.h"
#include "../security/ksa.h"
#include "../ui/kcast.h"   // no input injection into the sharing picker
#include "../kernel/kcrash.h"   // kos crash
#include "../drivers/hwinfo.h"   // kos hwreport
#include "../kui/kui_kernel.h"     // kos term new
#include "../apps/settings_linux.h"   // kos term linux

extern int g_sctrace_onepid;   // linux_syscall_x64.cpp: `kos trace`
extern char g_ktest_elf[];      // kloop.cpp: the last `vm ktest` kernel, for kos crash guest

namespace {

// small string helpers (freestanding)
int slen(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
bool seq(const char* a, const char* b) { if (!a || !b) return false; while (*a && *a == *b) { a++; b++; } return *a == *b; }
bool starts(const char* s, const char* p) { while (*p) if (*s++ != *p++) return false; return true; }
bool has(const char* s, const char* sub) {
    int n = slen(sub);
    for (; s && *s; s++) { int k = 0; while (k < n && s[k] == sub[k]) k++; if (k == n) return true; }
    return false;
}
struct Out {
    char* b; int p; int mx;
    void s(const char* t) { while (t && *t && p < mx - 1) b[p++] = *t++; b[p] = 0; }
    void c(char ch) { if (p < mx - 1) { b[p++] = ch; b[p] = 0; } }
    void n(int64_t v) {
        if (v < 0) { c('-'); v = -v; }
        char t[24]; int k = 0;
        if (!v) t[k++] = '0';
        while (v && k < 22) { t[k++] = (char)('0' + v % 10); v /= 10; }
        while (k) c(t[--k]);
    }
    void pad(const char* t, int w) { int l = slen(t); s(t); while (l++ < w) c(' '); }
    void npad(int64_t v, int w) { char t[24]; Out o{t, 0, 24}; o.n(v); pad(t, w); }
};
int atoi_(const char* s, bool* ok = nullptr) {
    int v = 0, k = 0; bool neg = false;
    if (s && *s == '-') { neg = true; s++; }
    while (s && s[k] >= '0' && s[k] <= '9') { v = v * 10 + (s[k] - '0'); k++; }
    if (ok) *ok = k > 0 && s[k] == 0;
    return neg ? -v : v;
}

// what the caller sees as a linux path, as a kvfs path: guest /etc and /usr are
// /system/... in the vfs, everything else (/home, /tmp, /kurono) is the same.
void kvfs_path(const char* in, char* out, int cap) {
    int o = 0;
    // a relative path is the calling program's (kcmd runs in its syscall), so
    // resolve it against that cwd: `kos kernel install build/x.efi` was looked
    // up as a KURONO root name
    static char rel[KVFS_MAX_PATH];
    if (in[0] != '/') {
        LinuxProcess* lp = LinuxSyscall::Current();
        const char* cwd = (lp && lp->cwd[0] == '/') ? lp->cwd : KVFS::GetCwd();
        int r = 0;
        for (int i = 0; cwd && cwd[i] && r < KVFS_MAX_PATH - 2; i++) rel[r++] = cwd[i];
        if (r && rel[r - 1] != '/') rel[r++] = '/';
        if (in[0] == '.' && in[1] == '/') in += 2;
        for (int i = 0; in[i] && r < KVFS_MAX_PATH - 1; i++) rel[r++] = in[i];
        rel[r] = 0;
        in = rel;
    }
    if (starts(in, "/etc/") || starts(in, "/usr/") || seq(in, "/etc") || seq(in, "/usr")) {
        if (!KVFS::Exists(in)) { const char* pre = "/system"; while (*pre && o < cap - 1) out[o++] = *pre++; }
    }
    while (*in && o < cap - 1) out[o++] = *in++;
    out[o] = 0;
}

// the boot cmdline copy
char g_cmdline[1024];

// gui-thread requests
enum UiOp { UI_NONE = 0, UI_SHOT, UI_SHOT_WIN, UI_CLOSE, UI_FOCUS, UI_MIN, UI_LAUNCH, UI_RELOAD, UI_TERM_NEW };
struct UiReq {
    volatile int op;
    int arg;
    char path[KVFS_MAX_PATH];
    volatile int done;
    volatile int result;
    Screenshot::Grabbed grab;   // a screenshot the gui copied, for the caller to pack
};
UiReq g_req;
volatile int g_req_busy = 0;

struct Builtin { const char* name; void (*fn)(); const char* what; };
void launch_linux_term() { LinuxSettings::LaunchTerminal(nullptr); }   // foot in the guest
const Builtin kBuiltins[] = {
    { "terminal",    DesktopEnvironment::LaunchTerminal,    "Kurono terminal (kernel shell)" },
    { "files",       DesktopEnvironment::LaunchFileBrowser, "file browser" },
    { "calculator",  DesktopEnvironment::LaunchCalculator,  "calculator" },
    { "debugmode",   DesktopEnvironment::LaunchDebugMode,   "Debug Mode: run the tests in the DEBUG folder" },
    { "camera",      DesktopEnvironment::LaunchCamera,      "camera: photos and video" },
    { "clock",       DesktopEnvironment::LaunchClock,       "clock: alarms, timers, stopwatch, world clock" },
    { "store",       DesktopEnvironment::LaunchStore,       "the Store: get, update and remove apps" },
    { "editor",      DesktopEnvironment::LaunchTextEditor,  "text editor" },
    { "settings",    DesktopEnvironment::LaunchSettings,    "Settings" },
    { "taskmanager", DesktopEnvironment::LaunchTaskManager, "task manager" },
    { "browser",     DesktopEnvironment::LaunchBrowser,     "built-in web browser" },
    { "media",       DesktopEnvironment::LaunchMediaPlayer, "media player" },
    { "firefox",     DesktopEnvironment::LaunchFirefox,     "Firefox (installs on first use)" },
    { "alpine",      DesktopEnvironment::LaunchAlpine,      "Linux VM terminal" },
    { "linuxterm",   launch_linux_term,                     "a new Linux terminal window (foot in the VM)" },
    { "installer",   DesktopEnvironment::LaunchInstaller,   "the installer" },
    { "workshop",    Workshop::Open,                        "what claude builds and tries, with a stop button" },
};
const int kBuiltinCount = (int)(sizeof(kBuiltins) / sizeof(kBuiltins[0]));

Window* find_window(int id) {
    Window* w = WindowManager::GetWindows();
    for (int i = 0; i < WM_MAX_WINDOWS; i++) if (w[i].state != WIN_CLOSED && w[i].id == id) return &w[i];
    return nullptr;
}

// the gui only copies the pixels; the caller packs and writes them on its own cpu,
// so a screenshot does not hold the desktop while the png is packed.
// kurono.shot.async=0 packs in the gui.
static bool g_shot_async = true;

// keep: a gui pass hands the pixels back and leaves the file to the caller
int do_shot(const char* path, int win_id, Screenshot::Grabbed* keep = nullptr) {
    int x = 0, y = 0, w = Graphics::GetWidth(), h = Graphics::GetHeight();
    if (win_id >= 0) {
        Window* wn = find_window(win_id);
        if (!wn) return -2;
        x = wn->x; y = wn->y; w = wn->w; h = wn->h;
    }
    int n = slen(path);
    bool bmp = n > 4 && path[n - 4] == '.' && (path[n - 3] | 32) == 'b' && (path[n - 2] | 32) == 'm' && (path[n - 1] | 32) == 'p';
    if (bmp && win_id < 0) return Screenshot::CaptureToBMP(path) ? 0 : -1;
    if (keep) return Screenshot::GrabRegion(x, y, w, h, keep) ? 0 : -1;
    return Screenshot::CaptureRegionPNG(path, x, y, w, h) ? 0 : -1;
}

// post one request and wait for the gui thread. no gui (cli boot): screenshots
// are taken right here, the rest says so.
int ui_call(int op, int arg, const char* path, uint32_t wait_ms = 5000) {
    uint64_t t0 = Timer::GetRealMs64();
    while (__atomic_exchange_n(&g_req_busy, 1, __ATOMIC_ACQUIRE)) {
        if (Timer::GetRealMs64() - t0 > wait_ms) return -100;
        Scheduler::SleepMs(5);
    }
    g_req.arg = arg;
    int k = 0;
    if (path) while (path[k] && k < KVFS_MAX_PATH - 1) { g_req.path[k] = path[k]; k++; }
    g_req.path[k] = 0;
    g_req.done = 0;
    g_req.result = -1;
    if (g_req.grab.px) { KernelHeap::Free(g_req.grab.px); g_req.grab.px = nullptr; }   // a caller that gave up
    g_req.grab = {};
    if (g_shot_async && (op == UI_SHOT || op == UI_SHOT_WIN)) {
        g_req.grab.cap = (size_t)Graphics::GetWidth() * (size_t)Graphics::GetHeight() * 4;
        g_req.grab.px = (uint8_t*)KernelHeap::Alloc(g_req.grab.cap);
        if (!g_req.grab.px) g_req.grab.cap = 0;
    }
    __atomic_store_n(&g_req.op, op, __ATOMIC_RELEASE);
    Graphics::MarkUIDirty();
    while (!g_req.done && Timer::GetRealMs64() - t0 < wait_ms) Scheduler::SleepMs(5);
    int r;
    if (g_req.done) r = g_req.result;
    else if (__atomic_exchange_n(&g_req.op, 0, __ATOMIC_ACQ_REL) != 0) {
        // the gui never took it (no desktop running)
        r = (op == UI_SHOT || op == UI_SHOT_WIN) ? do_shot(g_req.path, op == UI_SHOT_WIN ? arg : -1) : -101;
    } else {
        while (!g_req.done && Timer::GetRealMs64() - t0 < wait_ms + 5000) Scheduler::SleepMs(5);
        r = g_req.done ? g_req.result : -102;
    }
    // never taken by a gui (cli boot): the ready buffer is not used
    if (g_req.done && g_req.grab.px) {
        if (r == 0) r = Screenshot::SavePNG(g_req.path, &g_req.grab) ? 0 : -1;
        else { KernelHeap::Free(g_req.grab.px); g_req.grab.px = nullptr; }
    } else if (g_req.done == 0 && g_req.grab.px && r != -102) {
        KernelHeap::Free(g_req.grab.px); g_req.grab.px = nullptr;
    }
    __atomic_store_n(&g_req_busy, 0, __ATOMIC_RELEASE);
    return r;
}

// KFLAGS.TXT: extra kernel flags the EFI loader appends
const char kFlags83[12] = "KFLAGS  TXT";
const uint32_t kFlagsBytes = 1024;

bool flags_read(char* buf, int cap) {
    buf[0] = 0;
    uint64_t sz = 0;
    if (DiskLog::StatRootFile(kFlags83, &sz) != 0) return false;
    uint32_t cl = DiskLog::ClusterBytes() ? DiskLog::ClusterBytes() : 4096;
    uint64_t want = ((sz ? sz : 1) + cl - 1) / cl * cl;
    if (want > (1u << 20)) return false;
    uint8_t* tmp = (uint8_t*)KernelHeap::Alloc((size_t)want);
    if (!tmp) return false;
    bool ok = DiskLog::ReadRootFile(kFlags83, tmp, want, nullptr) == 0;
    int o = 0;
    for (uint64_t i = 0; ok && i < sz && o < cap - 1 && tmp[i]; i++) buf[o++] = (char)tmp[i];
    buf[o] = 0;
    KernelHeap::Free(tmp);
    return ok;
}

bool flags_write(const char* text, char* msg, int msgcap) {
    Out m{msg, 0, msgcap}; msg[0] = 0;
    static uint8_t img[kFlagsBytes];
    for (uint32_t i = 0; i < kFlagsBytes; i++) img[i] = 0;
    int n = slen(text);
    if (n > (int)kFlagsBytes - 2) { m.s("too many flags (1 KB)"); return false; }
    for (int i = 0; i < n; i++) img[i] = (uint8_t)text[i];
    img[n] = '\n';
    uint64_t sz = 0;
    if (DiskLog::StatRootFile(kFlags83, &sz) != 0) {
        int rc = DiskLog::WriteRootFile(kFlags83, img, kFlagsBytes);
        if (rc != 0) { m.s("could not create KFLAGS.TXT: "); m.s(DiskLog::RootFileMsg(rc)); return false; }
        return true;
    }
    uint64_t lba = 0, span = 0; uint32_t size = 0;
    const uint32_t gen = DiskLog::VolumeGen();
    if (DiskLog::RootFileExtent(kFlags83, &lba, &span, &size) != 0) { m.s("KFLAGS.TXT is fragmented or unreadable"); return false; }
    uint32_t lb = DiskLog::LbaSize() ? DiskLog::LbaSize() : 512;
    uint32_t len = (kFlagsBytes + lb - 1) / lb * lb;
    if (len > span || size < kFlagsBytes) { m.s("KFLAGS.TXT is smaller than 1 KB: delete it from the KURONO partition"); return false; }
    static uint8_t blk[4096];
    if (len > sizeof(blk)) { m.s("unexpected sector size"); return false; }
    for (uint32_t i = 0; i < len; i++) blk[i] = i < kFlagsBytes ? img[i] : 0;
    if (!DiskLog::WriteRootExtent(lba, blk, len, gen)) { m.s("the disk was busy, try again"); return false; }
    return true;
}

// a flag token: kurono-style key[=value], nothing that could break the loader's
// line or carry a secret into a plain file.
bool flag_ok(const char* t) {
    if (!t[0] || slen(t) > 96) return false;
    if (starts(t, "kurono.claude.env")) return false;
    for (const char* p = t; *p; p++) {
        char c = *p;
        bool good = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '.' || c == '_' || c == '=' || c == ',' || c == ':' || c == '+' || c == '-' || c == '/';
        if (!good) return false;
    }
    return true;
}
// key of a token: up to '='
bool same_key(const char* a, int alen, const char* b) {
    int ka = 0; while (ka < alen && a[ka] != '=') ka++;
    int kb = 0; while (b[kb] && b[kb] != '=') kb++;
    if (ka != kb) return false;
    for (int i = 0; i < ka; i++) if (a[i] != b[i]) return false;
    return true;
}

// print text with kurono.claude.env=... values hidden
void put_redacted(Out& o, const char* s) {
    while (*s) {
        if ((s == g_cmdline || s[-1] == ' ') && starts(s, "kurono.claude.env=")) {
            o.s("kurono.claude.env=<redacted>");
            while (*s && *s != ' ') s++;
            continue;
        }
        o.c(*s++);
    }
}

// sub-commands
int run_shell(Out& o, const char* line) {
    // a builtin's own output; its exit status stays its own
    int room = o.mx - o.p - 1;
    if (room <= 1) return 0;
    int n = KuronoShell::Execute(line, o.b + o.p, room);
    if (n < 0) n = 0;
    if (n > room) n = room;
    o.p += n; o.b[o.p] = 0;
    return n;
}

int cmd_help(Out& o) {
    o.s("kos - control Kurono from a shell. linux: `kos ...` or `kcmd kos ...`. exit status 0 ok, 1 failed, 2 usage.\n"
        "  kos screenshot <file.png|.bmp> [--window <id|title>]   a png of the screen (or one window)\n"
        "  kos app list | launch <name> [args]             built-ins and /system/apps kui apps\n"
        "  kos term new [command] | linux [command] | console   another terminal window: Kurono (its own\n"
        "         pty and shell), or Linux (foot in the VM over the wayland bridge), or the VM console\n"
        "  kos win list | close <id|title> | focus <id|title> | min <id|title>\n"
        "  kos set get <key> | list [prefix] | set <key> <value>   ui.conf settings\n"
        "  kos wifi status | scan [--show-ssid] | connect --file <path> | disconnect\n"
        "         (the file holds two lines, ssid then password; nothing is printed or logged)\n"
        "  kos display [args] | kos audio [args]           status (args go to the display/audio command)\n"
        "  kos ps [--all] | kill <pid> [signal]            linux processes (--all adds kernel tasks)\n"
        "  kos log [lines] [text]                          tail of /kurono/var/log/serial.log, optional filter\n"
        "  kos boot cmdline | flags | flags add <f> | flags rm <key> | flags set <f...> | flags clear\n"
        "         (flags = KFLAGS.TXT: extra kernel flags the boot loader adds; ignored in recovery/safe start)\n"
        "  kos kernel status | install <file.efi> | previous | recovery   (install = try once, falls back by itself)\n"
        "  kos key <combo>... | type <text> | type --file F | mouse move|click|double X Y [btn] | mouse scroll N\n"
        "         (input as the operator would give it; asks first, never while the secure prompt is open)\n"
        "  kos trace <pid> | off                          syscall trace of one linux process into the serial log\n"
        "  kos driver list [--json] | log NAME | restart NAME [--force] [--wait 20]\n"
        "         every driver (containers and native): state, since when, starts, last reason; restart\n"
        "         one now (plain name, family or pci/usb id), no approval for a restart\n"
        "  kos crash [last|list|N] [-e ELF]               the last kernel panic or user fault: reason, cpu, process,\n"
        "         registers, stack symbolized, log lines before it. kos crash guest [LOG]: a ktest guest's crash\n"
        "  kos hwreport [--no-file]                       plain-text hardware report: pci/usb/acpi ids and which driver path claims each.\n"
        "         prints it and saves HWREPnn.TXT in the KURONO partition root (see docs/developers/hwreport.md)\n"
        "  kos swap list | app <name> <file> | driver <family> <file> | apply <list> | keep <name> | back <name>\n"
        "         replace an app or a driver while Kurono runs (kos swap alone lists the rest); asks first\n"
        "  kos swap kernel <kurono_base.elf> [what changed] | back | status | list | cancel | hold [reason] [3h] | release   a new kernel without a restart of the PC; the old one returns if it is bad\n"
        "  kos reboot\n"
        "changing commands (win close, set set, wifi connect/disconnect, kill, boot flags edits, kernel\n"
        "install/previous/recovery, reboot, display/audio changes) ask the desktop operator first.\n");
    return 0;
}

int cmd_screenshot(Out& o, int argc, const char** argv) {
    if (argc < 3) { o.s("usage: kos screenshot <file.png> [--window <id>]\n"); return 2; }
    PathBuf path;
    kvfs_path(argv[2], path, KVFS_MAX_PATH);
    // the kernel writes the picture, so the gate that judges a program's open is asked here
    if (AdminGate::PathNeedsElevation(path) && !AdminGate::IsPrivileged() &&
        !AdminGate::NotAsking("system path write", path.p)) {
        o.s("kos screenshot: that file belongs to the system, not written\n");
        return 1;
    }
    int win = -1;
    if (argc >= 5 && seq(argv[3], "--window")) {
        bool num = false;
        win = atoi_(argv[4], &num);
        if (!num) {   // a title, like kos win close
            win = -1;
            Window* w = WindowManager::GetWindows();
            int hits = 0, tl = slen(argv[4]);
            for (int i = 0; i < WM_MAX_WINDOWS; i++) {
                if (w[i].state == WIN_CLOSED || !w[i].visible) continue;
                bool m = false;
                for (int a = 0; w[i].title[a] && !m; a++) {
                    int k = 0;
                    while (k < tl && w[i].title[a + k] && ((w[i].title[a + k] | 32) == (argv[4][k] | 32))) k++;
                    if (k == tl) m = true;
                }
                if (m) { win = w[i].id; hits++; }
            }
            if (hits != 1) { o.s(hits ? "kos screenshot: more than one window matches " : "kos screenshot: no window matches "); o.s(argv[4]); o.c('\n'); return 1; }
        }
    }
    int r = ui_call(win >= 0 ? UI_SHOT_WIN : UI_SHOT, win, path);
    if (r == -2) { o.s("kos screenshot: no window "); o.n(win); o.c('\n'); return 1; }
    if (r != 0) { o.s("kos screenshot: failed ("); o.n(r); o.s(")\n"); return 1; }
    o.s("saved "); o.s(argv[2]); o.s(" ("); o.n(KVFS::GetFileSize(path)); o.s(" bytes, ");
    if (win >= 0) { Window* w = find_window(win); if (w) { o.n(w->w); o.c('x'); o.n(w->h); } }
    else { o.n(Graphics::GetWidth()); o.c('x'); o.n(Graphics::GetHeight()); }
    o.s(")\n");
    return 0;
}

// kos term: more terminal windows. new = a Kurono terminal process with its own pty and shell,
// linux = foot in the VM (started and waited for when it is off), console = the VM's hvc0 window.
int cmd_term(Out& o, int argc, const char** argv) {
    const char* sub = argc >= 3 ? argv[2] : "";
    char cmd[256]; Out c{cmd, 0, sizeof(cmd)};
    for (int a = 3; a < argc; a++) { if (a > 3) c.c(' '); c.s(argv[a]); }
    if (seq(sub, "new")) {
        int r = ui_call(UI_TERM_NEW, 0, cmd);
        if (r == -101 || r == -102 || r == -100) { o.s("kos term: the desktop is not running\n"); return 1; }
        if (r != 0) { o.s("kos term: the terminal could not be started\n"); return 1; }
        o.s("opening a new terminal window");
        if (cmd[0]) { o.s(" running: "); o.s(cmd); }
        o.s(" (kos win list shows it)\n");
        return 0;
    }
    if (seq(sub, "linux")) {
        if (!LinuxSettings::LaunchTerminal(cmd[0] ? cmd : nullptr)) {
            o.s("kos term: Linux is turned off (Settings > Linux) or too many terminals are waiting\n");
            return 1;
        }
        o.s("opening a Linux terminal (foot in the VM; the VM starts first when it is off)\n");
        return 0;
    }
    if (seq(sub, "console")) {
        for (int i = 0; i < kBuiltinCount; i++) {
            if (!seq(kBuiltins[i].name, "alpine")) continue;
            if (ui_call(UI_LAUNCH, i, nullptr) != 0) { o.s("kos term: the desktop is not running\n"); return 1; }
            o.s("opened the Linux console\n");
            return 0;
        }
    }
    o.s("usage: kos term new [command] | linux [command] | console\n");
    return 2;
}

int cmd_app(Out& o, int argc, const char** argv) {
    const char* sub = argc >= 3 ? argv[2] : "list";
    if (seq(sub, "list")) {
        o.s("built in:\n");
        for (int i = 0; i < kBuiltinCount; i++) { o.s("  "); o.pad(kBuiltins[i].name, 13); o.s(kBuiltins[i].what); o.c('\n'); }
        KVFSNode* d = KVFS::Resolve("/system/apps");
        if (d && d->children && d->child_count) {
            o.s("kui apps (/system/apps):\n");
            for (int i = 0; i < d->child_count; i++) if (d->children[i]) { o.s("  "); o.s(d->children[i]->name); o.c('\n'); }
        }
        o.s("Linux programs (claude, opencode, ...) start from bash.\n");
        return 0;
    }
    if (seq(sub, "launch") && argc >= 5 && seq(argv[3], "terminal") && seq(argv[4], "--new")) {
        // the same as kos term new: another window, never a raise of the running one
        const char* av[24];
        int ac = 0;
        av[ac++] = "kos"; av[ac++] = "term"; av[ac++] = "new";
        for (int a = 5; a < argc && ac < 23; a++) av[ac++] = argv[a];
        av[ac] = nullptr;
        return cmd_term(o, ac, av);
    }
    if (seq(sub, "launch") && argc >= 4) {
        for (int i = 0; i < kBuiltinCount; i++) {
            if (!seq(argv[3], kBuiltins[i].name)) continue;
            int r = ui_call(UI_LAUNCH, i, nullptr);
            if (r != 0) { o.s("kos app: the desktop is not running\n"); return 1; }
            o.s("launched "); o.s(kBuiltins[i].name); o.s(" (kos win list shows its window)\n");
            return 0;
        }
        char line[256]; Out l{line, 0, sizeof(line)};
        l.s("kapp");
        for (int a = 3; a < argc; a++) { l.c(' '); l.s(argv[a]); }
        // run in place keeps this caller until the app closes, and with only a few serving
        // /dev/kshell, later kos commands get no answer.
        char exe[96]; Out e{exe, 0, sizeof(exe)};
        e.s("/system/apps/"); e.s(argv[3]);
        if (KVFS::Resolve(exe)) {
            if (!KernelProcesses::RunShellCommandDetached(line)) { o.s("kos app: it is starting already, or too many others are\n"); return 1; }
            o.s("launched "); o.s(argv[3]); o.s(" (kos win list shows its window)\n");
            return 0;
        }
        run_shell(o, line);
        return 0;
    }
    o.s("usage: kos app list | launch <name> [args]\n");
    return 2;
}

const char* state_name(int st) {
    switch (st) { case WIN_NORMAL: return "normal"; case WIN_MINIMIZED: return "min"; case WIN_MAXIMIZED: return "max";
                  case WIN_FULLSCREEN: return "full"; default: return "?"; }
}

int cmd_win(Out& o, int argc, const char** argv) {
    const char* sub = argc >= 3 ? argv[2] : "list";
    if (seq(sub, "list")) {
        o.s("id   state  focus  x,y         size       title\n");
        Window* w = WindowManager::GetWindows();
        int n = 0;
        for (int i = 0; i < WM_MAX_WINDOWS; i++) {
            if (w[i].state == WIN_CLOSED || !w[i].visible) continue;
            char geo[32]; Out g{geo, 0, 32}; g.n(w[i].x); g.c(','); g.n(w[i].y);
            char sz[32]; Out s2{sz, 0, 32}; s2.n(w[i].w); s2.c('x'); s2.n(w[i].h);
            o.npad(w[i].id, 5); o.pad(state_name(w[i].state), 7); o.pad(w[i].focused ? "yes" : "", 7);
            o.pad(geo, 12); o.pad(sz, 11); o.s(w[i].title); o.c('\n');
            n++;
        }
        if (!n) o.s("(no windows)\n");
        return 0;
    }
    if ((seq(sub, "close") || seq(sub, "focus") || seq(sub, "min")) && argc >= 4) {
        bool ok = false;
        int id = atoi_(argv[3], &ok);
        if (!ok) {   // a title (case-insensitive substring), it must match one window
            const char* t = argv[3];
            if (seq(t, "--title") && argc >= 5) t = argv[4];
            Window* w = WindowManager::GetWindows();
            int hits = 0;
            for (int i = 0; i < WM_MAX_WINDOWS; i++) {
                if (w[i].state == WIN_CLOSED || !w[i].visible) continue;
                bool m = false;
                int tl = slen(t);
                for (int a = 0; w[i].title[a] && !m; a++) {
                    int k = 0;
                    while (k < tl && w[i].title[a + k] && ((w[i].title[a + k] | 32) == (t[k] | 32))) k++;
                    if (k == tl) m = true;
                }
                if (m) { id = w[i].id; hits++; }
            }
            if (hits != 1) { o.s(hits ? "kos win: more than one window matches " : "kos win: no window matches "); o.s(t); o.s(" (kos win list)\n"); return 1; }
            ok = true;
        }
        if (!find_window(id)) { o.s("kos win: no window "); o.s(argv[3]); o.s(" (kos win list)\n"); return 1; }
        int op = seq(sub, "close") ? UI_CLOSE : seq(sub, "focus") ? UI_FOCUS : UI_MIN;
        int r = ui_call(op, id, nullptr);
        if (r != 0) { o.s("kos win: failed\n"); return 1; }
        o.s(sub); o.s(" "); o.n(id); o.s(": done\n");
        return 0;
    }
    o.s("usage: kos win list | close <id|title> | focus <id|title> | min <id|title>\n");
    return 2;
}

bool secret_key(const char* k) {
    return has(k, "pass") || has(k, "psk") || has(k, "secret") || has(k, "token") || has(k, "apikey") || has(k, "api_key");
}

int cmd_set(Out& o, int argc, const char** argv) {
    const char* sub = argc >= 3 ? argv[2] : "list";
    if (seq(sub, "get") && argc >= 4) {
        const char* v = UIConfig::Str(argv[3], nullptr);
        if (!v) { o.s("(not set)\n"); return 1; }
        o.s(secret_key(argv[3]) ? "<hidden>" : v); o.c('\n');
        return 0;
    }
    if (seq(sub, "set") && argc >= 5) {
        if (slen(argv[3]) >= 48 || slen(argv[4]) >= 48)   // UIConfig MAX_KEY_LEN / MAX_VAL_LEN
            { o.s("kos set: key or value too long\n"); return 1; }
        if (starts(argv[3], "security."))   // those switches have their own question
            { o.s("kos set: change this in Settings > Privacy & Security\n"); return 1; }
        char val[64]; Out v{val, 0, sizeof(val)};
        for (int a = 4; a < argc; a++) { if (a > 4) v.c(' '); v.s(argv[a]); }
        UIConfig::Set(argv[3], val, true);
        ui_call(UI_RELOAD, 0, nullptr, 2000);   // colors/sizes the desktop caches
        SerialLogger::Log("[kos] setting changed: "); SerialLogger::Log(argv[3]); SerialLogger::Log("\r\n");
        o.s(argv[3]); o.s(" = "); o.s(secret_key(argv[3]) ? "<hidden>" : val); o.s(" (saved to ui.conf)\n");
        return 0;
    }
    if (seq(sub, "list")) {
        const char* pre = argc >= 4 ? argv[3] : "";
        static char buf[16384];
        int n = KVFS::ReadFile(UIConfig::Path(), buf, sizeof(buf) - 1);
        if (n <= 0) { o.s("kos set: cannot read "); o.s(UIConfig::Path()); o.c('\n'); return 1; }
        buf[n] = 0;
        char* line = buf;
        while (*line) {
            char* e = line; while (*e && *e != '\n') e++;
            char keep = *e; *e = 0;
            if (line[0] && line[0] != '#' && starts(line, pre)) {
                char* eq = line; while (*eq && *eq != '=') eq++;
                char kc = *eq; *eq = 0;
                bool hide = secret_key(line);
                *eq = kc;
                if (hide && kc) { *eq = 0; o.s(line); o.s("=<hidden>\n"); *eq = kc; }
                else { o.s(line); o.c('\n'); }
            }
            *e = keep;
            line = *e ? e + 1 : e;
        }
        return 0;
    }
    o.s("usage: kos set get <key> | list [prefix] | set <key> <value>\n");
    return 2;
}

int cmd_wifi(Out& o, int argc, const char** argv) {
    const char* sub = argc >= 3 ? argv[2] : "status";
    if (seq(sub, "status")) {
        o.s("link: "); o.s(WiFi::LinkKindString());
        o.s(", up: "); o.s(WiFi::IsLinkUp() ? "yes" : "no");
        if (WiFi::DetectedLink() == WiFi::LINK_WIFI || WiFi::KldBridge()) {
            o.s(", wifi: "); o.s(WiFi::StateString());
            o.s(", associated: "); o.s(WiFi::GetConnectedNetwork() ? "yes" : "no");
            o.s(", signal: "); o.n(WiFi::SignalBars()); o.s("/4");
            o.s(", saved networks: "); o.n(WiFi::SavedCount());
            const char* chip = WiFi::WirelessChipName();
            if (chip && chip[0]) { o.s(", chip: "); o.s(chip); }
        }
        uint32_t ip = TCPStack::GetIP();
        o.s(", ip: ");
        if (ip) { o.n(ip >> 24); o.c('.'); o.n((ip >> 16) & 0xFF); o.c('.'); o.n((ip >> 8) & 0xFF); o.c('.'); o.n(ip & 0xFF); }
        else o.s("none");
        o.s("\n(the network name is not printed; Settings > Network shows it)\n");
        return 0;
    }
    if (seq(sub, "scan")) {
        bool show = argc >= 4 && seq(argv[3], "--show-ssid");
        if (!WiFi::Scan()) { o.s("kos wifi: scan failed (no wifi radio, or the driver container is busy)\n"); return 1; }
        WiFiNetwork* nw = WiFi::GetNetworks();
        int n = WiFi::GetNetworkCount();
        o.n(n); o.s(" networks\n");
        for (int i = 0; i < n; i++) {
            o.s("  ");
            if (show) o.pad(nw[i].ssid, 34);
            else { char m[8]; Out mm{m, 0, 8}; mm.c(nw[i].ssid[0] ? nw[i].ssid[0] : '?'); mm.s("***"); o.pad(m, 8); }
            o.s(" ch "); o.npad(nw[i].channel, 4); o.s(nw[i].security == WIFI_OPEN ? "open" : "secured"); o.c('\n');
        }
        return 0;
    }
    if (seq(sub, "connect")) {
        if (argc < 5 || !seq(argv[3], "--file")) {
            o.s("usage: kos wifi connect --file <path>   (two lines: ssid, password; keeps both out of the command line and logs)\n");
            return 2;
        }
        PathBuf path;
        kvfs_path(argv[4], path, KVFS_MAX_PATH);
        static char buf[256];
        int n = KVFS::ReadFile(path, buf, sizeof(buf) - 1);
        if (n <= 0) { o.s("kos wifi: cannot read the file\n"); return 1; }
        buf[n] = 0;
        char* ssid = buf; char* e = buf;
        while (*e && *e != '\n' && *e != '\r') e++;
        char* pw = e;
        if (*pw) { *pw++ = 0; while (*pw == '\n' || *pw == '\r') pw++; }
        char* pe = pw; while (*pe && *pe != '\n' && *pe != '\r') pe++; *pe = 0;
        if (starts(ssid, "ssid=")) ssid += 5;
        if (starts(pw, "psk=")) pw += 4; else if (starts(pw, "password=")) pw += 9;
        bool ok = ssid[0] && WiFi::Connect(ssid, pw);
        for (int i = 0; i < (int)sizeof(buf); i++) buf[i] = 0;
        // the driver only starts the join here: "connected" was said too early
        o.s(ok ? (WiFi::GetState() == WIFI_CONNECTED ? "kos wifi: connected\n" : "kos wifi: joining, see kos wifi status\n") : "kos wifi: could not connect (wrong password, out of range, or no wifi radio)\n");
        return ok ? 0 : 1;
    }
    if (seq(sub, "disconnect")) {
        bool ok = WiFi::Disconnect();
        o.s(ok ? "kos wifi: disconnected\n" : "kos wifi: not connected\n");
        return ok ? 0 : 1;
    }
    o.s("usage: kos wifi status | scan [--show-ssid] | connect --file <path> | disconnect\n");
    return 2;
}

const char* pstate(ProcessState s) {
    switch (s) { case Process_Ready: return "ready"; case Process_Running: return "run"; case Process_Blocked: return "block";
                 case Process_Sleeping: return "sleep"; case Process_Terminated: return "dead"; default: return "?"; }
}

int cmd_ps(Out& o, int argc, const char** argv) {
    bool all = argc >= 3 && seq(argv[2], "--all");
    o.s("  pid   ppid  uid   name\n");
    int n = 0;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* lp = LinuxSyscall::GetProcess(i);
        if (!lp || !lp->active || lp->exited || !lp->task) continue;
        if (lp->task->is_thread()) continue;
        o.s("  "); o.npad(lp->pid, 6); o.npad(lp->ppid, 6); o.npad(lp->uid, 6); o.s(lp->name); o.c('\n');
        n++;
    }
    if (!n) o.s("  (no linux processes)\n");
    if (all) {
        static SchedulerProcessSnapshot snap[160];
        int k = Scheduler::GetProcessSnapshot(snap, 160);
        o.s("kernel tasks (scheduler pid, state, cpu ms, name):\n");
        for (int i = 0; i < k; i++) {
            if (!snap[i].is_kernel_proc) continue;
            o.s("  "); o.npad(snap[i].pid, 6); o.pad(pstate(snap[i].state), 7); o.npad(snap[i].cpu_ms_total, 10); o.s(snap[i].name); o.c('\n');
        }
    }
    return 0;
}

int cmd_kill(Out& o, int argc, const char** argv) {
    if (argc < 3) { o.s("usage: kos kill <pid> [signal number, default 15]\n"); return 2; }
    bool ok = false;
    int pid = atoi_(argv[2], &ok);
    int sig = argc >= 4 ? atoi_(argv[3]) : 15;
    if (!ok || pid <= 1) { o.s("kos kill: not a process id that can be killed\n"); return 1; }
    if (sig <= 0 || sig > 64) { o.s("kos kill: bad signal\n"); return 2; }
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* lp = LinuxSyscall::GetProcess(i);
        if (!lp || !lp->active || lp->exited || lp->pid != (uint32_t)pid) continue;
        if (lp->task && lp->task->is_thread()) continue;
        LinuxSyscall::PostSignalIdx(i, sig);
        SerialLogger::Log("[kos] signal "); SerialLogger::LogDec(sig); SerialLogger::Log(" to pid "); SerialLogger::LogDec(pid); SerialLogger::Log("\r\n");
        o.s("signal "); o.n(sig); o.s(" sent to "); o.n(pid); o.s(" ("); o.s(lp->name); o.s(")\n");
        return 0;
    }
    o.s("kos kill: no linux process "); o.n(pid); o.s(" (kernel tasks cannot be killed)\n");
    return 1;
}

int cmd_log(Out& o, int argc, const char** argv) {
    int lines = 50;
    const char* filt = nullptr;
    for (int a = 2; a < argc; a++) {
        bool ok = false; int v = atoi_(argv[a], &ok);
        if (ok && v > 0) lines = v > 2000 ? 2000 : v; else filt = argv[a];
    }
    const char* path = "/kurono/var/log/serial.log";
    int sz = KVFS::GetFileSize(path);
    if (sz <= 0) { o.s("kos log: "); o.s(path); o.s(" is empty or missing\n"); return 1; }
    // read a window big enough for the asked lines, scanning more when filtered. give
    // each call its own buffer, so two callers at once do not share one.
    const uint32_t BUF = 262144;
    uint32_t want = filt ? BUF - 1 : (uint32_t)(lines * 220 + 1024);
    if (want > BUF - 1) want = BUF - 1;
    struct Tmp { char* p; ~Tmp() { if (p) KernelHeap::Free(p); } } tmp{ (char*)KernelHeap::Alloc(want + 1) };
    char* buf = tmp.p;
    if (!buf) { o.s("kos log: not enough memory\n"); return 1; }
    uint32_t off = (uint32_t)sz > want ? (uint32_t)sz - want : 0;
    int got = KVFS::ReadFileAt(path, off, buf, want);
    if (got <= 0) { o.s("kos log: read failed\n"); return 1; }
    buf[got] = 0;
    // walk back over `lines` matching lines
    int start = got, found = 0;
    for (int i = got - 1; i >= 0 && found < lines; i--) {
        if (i == 0 || buf[i - 1] == '\n') {
            int e = i; while (e < got && buf[e] != '\n') e++;
            char keep = buf[e]; buf[e] = 0;
            bool m = !filt || has(buf + i, filt);
            buf[e] = keep;
            if (m) { found++; start = i; }
        }
    }
    for (int i = start; i < got; ) {
        int e = i; while (e < got && buf[e] != '\n') e++;
        char keep = buf[e]; buf[e] = 0;
        if (!filt || has(buf + i, filt)) { for (char* q = buf + i; *q; q++) if (*q != '\r') o.c(*q); o.c('\n'); }
        buf[e] = keep;
        i = e + 1;
    }
    return 0;
}

int cmd_boot(Out& o, int argc, const char** argv) {
    const char* sub = argc >= 3 ? argv[2] : "cmdline";
    if (seq(sub, "cmdline")) { put_redacted(o, g_cmdline[0] ? g_cmdline : "(not recorded)"); o.c('\n'); return 0; }
    if (!seq(sub, "flags")) { o.s("usage: kos boot cmdline | flags [add <f> | rm <key> | set <f...> | clear]\n"); return 2; }
    static char cur[kFlagsBytes + 1];
    bool have = flags_read(cur, sizeof(cur));
    const char* act = argc >= 4 ? argv[3] : "show";
    if (seq(act, "show")) {
        if (!have) { o.s("(no KFLAGS.TXT: the loader adds nothing)\n"); return 0; }
        o.s(cur[0] ? cur : "(empty)\n");
        if (cur[0] && cur[slen(cur) - 1] != '\n') o.c('\n');
        return 0;
    }
    static char next[kFlagsBytes];
    Out nx{next, 0, (int)sizeof(next)};
    if (seq(act, "clear")) {
        // nothing
    } else if (seq(act, "set")) {
        for (int a = 4; a < argc; a++) {
            if (!flag_ok(argv[a])) { o.s("kos boot: refused flag "); o.s(argv[a]); o.c('\n'); return 2; }
            if (nx.p) nx.c(' ');
            nx.s(argv[a]);
        }
    } else if ((seq(act, "add") || seq(act, "rm")) && argc >= 5) {
        bool add = seq(act, "add");
        for (int a = 4; a < argc; a++) if (add && !flag_ok(argv[a])) { o.s("kos boot: refused flag "); o.s(argv[a]); o.c('\n'); return 2; }
        // keep every current token whose key is not being added/removed
        const char* p = have ? cur : "";
        while (*p) {
            while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++;
            if (!*p) break;
            if (*p == '#') { while (*p && *p != '\n') p++; continue; }
            const char* t = p; while (*p && *p != ' ' && *p != '\n' && *p != '\r' && *p != '\t') p++;
            int tl = (int)(p - t);
            bool drop = false;
            for (int a = 4; a < argc; a++) if (same_key(t, tl, argv[a])) drop = true;
            if (drop) continue;
            if (nx.p) nx.c(' ');
            for (int k = 0; k < tl; k++) nx.c(t[k]);
        }
        if (add) for (int a = 4; a < argc; a++) { if (nx.p) nx.c(' '); nx.s(argv[a]); }
    } else {
        o.s("usage: kos boot flags [show | add <f...> | rm <key...> | set <f...> | clear]\n");
        return 2;
    }
    char msg[160];
    if (!flags_write(next, msg, sizeof(msg))) { o.s("kos boot: "); o.s(msg); o.c('\n'); return 1; }
    SerialLogger::Log("[kos] KFLAGS.TXT now: "); SerialLogger::Log(next); SerialLogger::Log("\r\n");
    o.s("KFLAGS.TXT: "); o.s(next[0] ? next : "(empty)");
    o.s("\nthe boot loader adds these on the next start (needs a loader from 2026-11-14 or later)\n");
    return 0;
}

int cmd_kernel(Out& o, int argc, const char** argv) {
    const char* sub = argc >= 3 ? argv[2] : "status";
    static char msg[512];
    msg[0] = 0;
    if (seq(sub, "status")) {
        {   // the slot this boot came from: the loader passes kurono.boot.slot
            const char* c = g_cmdline; const char* v = nullptr;
            for (const char* q = c; *q; q++)
                if ((q == c || q[-1] == ' ') && starts(q, "kurono.boot.slot=")) v = q + 17;
            o.s("running: ");
            if (!v) o.s("a kernel not started by the Kurono EFI loader (GRUB/ISO or another loader); "
                        "an installed slot is tried only when the machine boots through the Kurono EFI loader");
            else { while (*v && *v != ' ') o.c(*v++); o.s(" (EMBEDDED = the kernel inside BOOTX64.EFI)"); }
            o.c('\n');
        }
        KernelSlots::Describe(msg, sizeof(msg)); o.s(msg); o.c('\n');
        static char note[KVFS_MAX_PATH + 64];
        int n = KVFS::ReadFile("/home/user/.kurono/kslot.note", note, sizeof(note) - 1);
        if (n > 0) { note[n] = 0; o.s("last install: "); o.s(note); }
        return 0;
    }
    if (seq(sub, "install") && argc >= 4) {
        PathBuf path;
        // a path (has a '/', or names an existing file in the cwd) or a bare
        // 8.3 name already in the KURONO root
        bool is_path = false;
        for (const char* q = argv[3]; *q; q++) if (*q == '/') is_path = true;
        if (!is_path) { kvfs_path(argv[3], path, KVFS_MAX_PATH); is_path = KVFS::Exists(path); }
        if (is_path) kvfs_path(argv[3], path, KVFS_MAX_PATH);
        else { int k = 0; while (argv[3][k] && k < KVFS_MAX_PATH - 1) { path[k] = argv[3][k]; k++; } path[k] = 0; }
        if (is_path && !KVFS::Exists(path)) { o.s("kos kernel: no such file: "); o.s(path); o.c('\n'); return 1; }
        bool ok = KernelSlots::Stage(path, msg, sizeof(msg));
        o.s(msg); o.c('\n');
        if (ok) {   // where the staged slot came from, for `kos kernel status`
            PathBuf note; Out nn{note, 0, KVFS_MAX_PATH};
            nn.s("staged from "); nn.s(argv[3]); nn.s(" ("); nn.n(KVFS::GetFileSize(path) >> 20); nn.s(" MB) at uptime ");
            nn.n((int64_t)(Timer::GetRealMs64() / 1000)); nn.s(" s\n");
            KVFS::Mkdirs("/home/user/.kurono");
            KVFS::WriteFile("/home/user/.kurono/kslot.note", note, (uint32_t)nn.p);
        }
        if (ok) o.s("ask the owner to restart (kos reboot); the new kernel becomes the default after 60 s on the desktop. kos kernel status shows it.\n");
        return ok ? 0 : 1;
    }
    if (seq(sub, "log")) {   // what the last kernel on trial wrote, the reason it failed is in there
        const uint32_t cap = 17u << 20;
        char* t = (char*)PMM::AllocBytes(cap);
        const int n = t ? DiskLog::TrialLog(t, cap) : -1;
        if (n < 0) { if (t) PMM::FreeBytes(t, cap); o.s("no kernel was on trial yet (no KTRIAL.LOG)\n"); return 1; }
        KVFS::Mkdirs("/home/user/.kurono");
        const bool wr = KVFS::WriteFile("/home/user/.kurono/ktrial.log", t, (uint32_t)n) == 0;
        if (wr) KVFS::Chown("/home/user/.kurono/ktrial.log", 1000, 1000);
        int from = n, lines = 0;
        while (from > 0 && lines <= 40 && n - from < 6000) if (t[--from] == '\n') lines++;
        if (from > 0) from++;
        o.s("the last lines of the kernel on trial"); if (wr) o.s(" (all of it: /home/user/.kurono/ktrial.log)"); o.s(":\n");
        o.s(t + from);
        PMM::FreeBytes(t, cap);
        return 0;
    }
    if (seq(sub, "previous") || seq(sub, "recovery")) {
        const char* av[2] = { "kslot", sub };
        KernelSlots::Command(2, av, msg, sizeof(msg));
        o.s(msg);
        return 0;
    }
    o.s("usage: kos kernel status | install <file.efi> | log | previous | recovery\n");
    return 2;
}

// input: keys, text and the pointer, as the operator would (gated)
const uint8_t KOS_KBD_ID = 63;   // a keyboard id of its own in the usb report path
void kbd_send(uint8_t mods, uint8_t usage) {
    uint8_t r[8] = { mods, 0, usage, 0, 0, 0, 0, 0 };
    Keyboard::ProcessUSBReport(KOS_KBD_ID, r, 8);
    Scheduler::SleepMs(12);
    uint8_t z[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    Keyboard::ProcessUSBReport(KOS_KBD_ID, z, 8);
    Scheduler::SleepMs(12);
}
// ascii -> (usage, shift) for a us layout
bool ascii_usage(char c, uint8_t* u, bool* sh) {
    static const char un[] = "1234567890-=[]\\;'`,./";
    static const char sf[] = "!@#$%^&*()_+{}|:\"~<>?";
    static const uint8_t uu[] = { 0x1E,0x1F,0x20,0x21,0x22,0x23,0x24,0x25,0x26,0x27,0x2D,0x2E,0x2F,0x30,0x31,0x33,0x34,0x35,0x36,0x37,0x38 };
    *sh = false;
    if (c >= 'a' && c <= 'z') { *u = (uint8_t)(0x04 + c - 'a'); return true; }
    if (c >= 'A' && c <= 'Z') { *u = (uint8_t)(0x04 + c - 'A'); *sh = true; return true; }
    if (c == ' ') { *u = 0x2C; return true; }
    if (c == '\n') { *u = 0x28; return true; }
    if (c == '\t') { *u = 0x2B; return true; }
    for (int i = 0; un[i]; i++) if (un[i] == c) { *u = uu[i]; return true; }
    for (int i = 0; sf[i]; i++) if (sf[i] == c) { *u = uu[i]; *sh = true; return true; }
    return false;
}
// "ctrl+shift+t", "enter", "f5", "a"
bool key_combo(const char* k, uint8_t* mods, uint8_t* usage) {
    *mods = 0; *usage = 0;
    char part[24];
    while (*k) {
        int n = 0;
        while (*k && *k != '+' && n < 23) { char c = *k++; part[n++] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
        part[n] = 0;
        if (*k == '+') k++;
        if (seq(part, "ctrl")) *mods |= 0x01;
        else if (seq(part, "shift")) *mods |= 0x02;
        else if (seq(part, "alt")) *mods |= 0x04;
        else if (seq(part, "super") || seq(part, "win") || seq(part, "cmd")) *mods |= 0x08;
        else {
            static const struct { const char* n; uint8_t u; } names[] = {
                {"enter",0x28},{"return",0x28},{"esc",0x29},{"escape",0x29},{"backspace",0x2A},{"tab",0x2B},
                {"space",0x2C},{"delete",0x4C},{"del",0x4C},{"home",0x4A},{"end",0x4D},{"pageup",0x4B},
                {"pagedown",0x4E},{"right",0x4F},{"left",0x50},{"down",0x51},{"up",0x52},{"insert",0x49},
                {"f1",0x3A},{"f2",0x3B},{"f3",0x3C},{"f4",0x3D},{"f5",0x3E},{"f6",0x3F},{"f7",0x40},
                {"f8",0x41},{"f9",0x42},{"f10",0x43},{"f11",0x44},{"f12",0x45},{nullptr,0} };
            bool found = false;
            for (int i = 0; names[i].n; i++) if (seq(part, names[i].n)) { *usage = names[i].u; found = true; }
            if (!found && n == 1) { bool sh; if (ascii_usage(part[0], usage, &sh)) { if (sh) *mods |= 0x02; found = true; } }
            if (!found) return false;
        }
    }
    return *usage != 0 || *mods != 0;
}

int cmd_input(Out& o, int argc, const char** argv) {
    // never into the secure prompt: an agent must not answer its own approval
    if (KSA::SecureDesktopActive()) { o.s("kos: the secure approval prompt is open; input is not injected now\n"); return 1; }
    // nor into the screen sharing picker: a program may not answer it.
    if (KCast::PickerActive()) { o.s("kos: the screen sharing picker is open; input is not injected now\n"); return 1; }
    const char* sub = argv[1];
    if (seq(sub, "key")) {
        if (argc < 3) { o.s("usage: kos key <combo>...   (enter, esc, tab, up, f5, ctrl+l, alt+tab, super, a)\n"); return 2; }
        for (int a = 2; a < argc; a++) {
            uint8_t m, u;
            if (!key_combo(argv[a], &m, &u)) { o.s("kos key: unknown key "); o.s(argv[a]); o.c('\n'); return 2; }
            kbd_send(m, u);
        }
        o.s("sent\n");
        return 0;
    }
    if (seq(sub, "type")) {
        static char text[2048]; int n = 0;
        if (argc >= 4 && seq(argv[2], "--file")) {
            PathBuf path; kvfs_path(argv[3], path, KVFS_MAX_PATH);
            n = KVFS::ReadFile(path, text, sizeof(text) - 1);
            if (n <= 0) { o.s("kos type: cannot read the file\n"); return 1; }
        } else {
            for (int a = 2; a < argc && n < (int)sizeof(text) - 2; a++) {
                if (a > 2) text[n++] = ' ';
                for (const char* w = argv[a]; *w && n < (int)sizeof(text) - 2; w++) text[n++] = *w;
            }
        }
        text[n] = 0;
        int skipped = 0;
        for (int i = 0; i < n; i++) {
            uint8_t u; bool sh;
            if (!ascii_usage(text[i], &u, &sh)) { skipped++; continue; }
            kbd_send(sh ? 0x02 : 0, u);
        }
        o.s("typed "); o.n(n - skipped); o.s(" characters");
        if (skipped) { o.s(" ("); o.n(skipped); o.s(" not on a us keyboard skipped)"); }
        o.c('\n');
        return 0;
    }
    if (seq(sub, "mouse")) {
        // kos mouse move X Y | click X Y [left|right|middle] | double X Y | scroll N
        const char* act = argc >= 3 ? argv[2] : "";
        int w = Graphics::GetWidth(), h = Graphics::GetHeight();
        auto send = [&](int x, int y, uint8_t b, int wheel) {
            if (x < 0) x = 0; if (y < 0) y = 0; if (x >= w) x = w - 1; if (y >= h) y = h - 1;
            int ax = w > 1 ? (int)((long long)x * 0x7FFF / (w - 1)) : 0;
            int ay = h > 1 ? (int)((long long)y * 0x7FFF / (h - 1)) : 0;
            uint8_t r[6] = { b, (uint8_t)ax, (uint8_t)(ax >> 8), (uint8_t)ay, (uint8_t)(ay >> 8), (uint8_t)(int8_t)wheel };
            Mouse::ProcessUSBAbsReport(r, 6);
            Scheduler::SleepMs(20);
        };
        if ((seq(act, "move") || seq(act, "click") || seq(act, "double")) && argc >= 5) {
            int x = atoi_(argv[3]), y = atoi_(argv[4]);
            uint8_t b = 0x01;
            if (argc >= 6) b = seq(argv[5], "right") ? 0x02 : seq(argv[5], "middle") ? 0x04 : 0x01;
            send(x, y, 0, 0);
            int clicks = seq(act, "click") ? 1 : seq(act, "double") ? 2 : 0;
            for (int c = 0; c < clicks; c++) { send(x, y, b, 0); send(x, y, 0, 0); }
            o.s(act); o.s(" at "); o.n(x); o.c(','); o.n(y); o.c('\n');
            return 0;
        }
        if (seq(act, "scroll") && argc >= 4) {
            int d = atoi_(argv[3]);
            int x = Graphics::GetWidth() / 2, y = Graphics::GetHeight() / 2;
            if (argc >= 6) { x = atoi_(argv[4]); y = atoi_(argv[5]); }
            while (d) { int st = d > 0 ? 1 : -1; send(x, y, 0, st); d -= st; }
            o.s("scrolled\n");
            return 0;
        }
        o.s("usage: kos mouse move X Y | click X Y [left|right|middle] | double X Y | scroll N [X Y]\n");
        return 2;
    }
    return 2;
}

// the kos crash record names its build by the fnv-1a 64 of the kernel text, and
// the same hash finds the ELF whose symbols name the addresses.
uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
uint64_t rd64(const uint8_t* p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

struct ElfInfo {
    char     path[KVFS_MAX_PATH];
    uint64_t build;
    uint32_t sym_off, sym_size, str_off, str_size;
    uint8_t* sym; char* str;   // loaded on demand
};

// an ELF on disk: KVFS first, then the installed kernel file KURONO.ELF in the
// KURONO root (the loader's own copy), so crash records wrap on the installed
// system without the user putting the ELF somewhere in /home.
const char KELF83[11] = { 'K','U','R','O','N','O',' ',' ','E','L','F' };
bool is_root_kelf(const char* path) {
    return path && seq(path, "/KURONO.ELF") && DiskLog::Ready();
}
int elf_read_at(const char* path, uint32_t off, void* buf, uint32_t len) {
    int r = KVFS::ReadFileAt(path, off, buf, len);
    if (r > 0) return r;
    if (is_root_kelf(path)) {
        int64_t g = DiskLog::ReadRootFileAt(KELF83, off, buf, len);
        if (g > 0) return (int)g;
    }
    return r;
}
// the build id of an ELF file and where its symbol table is; false if it is not a kernel ELF
bool elf_probe(const char* path, ElfInfo& e) {
    for (int i = 0; i < KVFS_MAX_PATH; i++) { e.path[i] = path[i]; if (!path[i]) break; }
    e.path[KVFS_MAX_PATH - 1] = 0;
    e.build = 0; e.sym = nullptr; e.str = nullptr; e.sym_off = e.sym_size = e.str_off = e.str_size = 0;
    uint8_t eh[64];
    if (elf_read_at(path, 0, eh, 64) != 64) return false;
    if (eh[0] != 0x7F || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F' || eh[4] != 2) return false;
    uint64_t shoff = rd64(eh + 0x28);
    uint16_t shes = rd16(eh + 0x3A), shn = rd16(eh + 0x3C), shs = rd16(eh + 0x3E);
    if (shes != 64 || !shn || shn > 128 || shs >= shn || shoff > 0xFFFFFFFFull) return false;
    static uint8_t sh[128 * 64];
    if (elf_read_at(path, (uint32_t)shoff, sh, (uint32_t)shn * 64) != (int)shn * 64) return false;
    static char names[4096];
    const uint8_t* ss = sh + (uint32_t)shs * 64;
    uint32_t nlen = (uint32_t)rd64(ss + 0x20); if (nlen > sizeof(names) - 1) nlen = sizeof(names) - 1;
    int got = elf_read_at(path, (uint32_t)rd64(ss + 0x18), names, nlen);
    if (got <= 0) return false;
    names[got] = 0;
    int text = -1, symtab = -1;
    for (int i = 0; i < shn; i++) {
        const uint8_t* s = sh + i * 64;
        uint32_t nm = rd32(s);
        if (nm < (uint32_t)got && seq(names + nm, ".text")) text = i;
        if (rd32(s + 4) == 2) symtab = i;
    }
    if (text < 0) return false;
    const uint8_t* t = sh + text * 64;
    uint64_t toff = rd64(t + 0x18), tsz = rd64(t + 0x20);
    if (toff + tsz > 0xFFFFFFFFull) return false;
    static uint8_t chunk[65536];
    uint64_t h = KPanicLog::OFFSET;
    for (uint64_t d = 0; d < tsz;) {
        uint32_t n = tsz - d > sizeof(chunk) ? (uint32_t)sizeof(chunk) : (uint32_t)(tsz - d);
        int r = elf_read_at(path, (uint32_t)(toff + d), chunk, n);
        if (r <= 0) return false;
        h = KPanicLog::Hash(chunk, (uint64_t)r, h);
        d += (uint64_t)r;
    }
    e.build = h ? h : 1;
    if (symtab >= 0) {
        const uint8_t* y = sh + symtab * 64;
        uint32_t link = rd32(y + 0x28);
        if (link < shn) {
            const uint8_t* z = sh + link * 64;
            e.sym_off = (uint32_t)rd64(y + 0x18); e.sym_size = (uint32_t)rd64(y + 0x20);
            e.str_off = (uint32_t)rd64(z + 0x18); e.str_size = (uint32_t)rd64(z + 0x20);
        }
    }
    return true;
}

bool elf_load_syms(ElfInfo& e) {
    if (e.sym) return true;
    if (!e.sym_size || !e.str_size || e.sym_size > (32u << 20) || e.str_size > (32u << 20)) return false;
    e.sym = (uint8_t*)KernelHeap::Alloc(e.sym_size);
    e.str = (char*)KernelHeap::Alloc(e.str_size + 1);
    if (!e.sym || !e.str ||
        elf_read_at(e.path, e.sym_off, e.sym, e.sym_size) != (int)e.sym_size ||
        elf_read_at(e.path, e.str_off, e.str, e.str_size) != (int)e.str_size) {
        if (e.sym) KernelHeap::Free(e.sym);
        if (e.str) KernelHeap::Free(e.str);
        e.sym = nullptr; e.str = nullptr;
        return false;
    }
    e.str[e.str_size] = 0;
    return true;
}
void elf_free(ElfInfo& e) {
    if (e.sym) KernelHeap::Free(e.sym);
    if (e.str) KernelHeap::Free(e.str);
    e.sym = nullptr; e.str = nullptr;
}

// enough of the itanium mangling for kernel names: _ZN3SMP10LapicWriteEjj ->
// SMP::LapicWrite, _Z8ap_entryv -> ap_entry
void demangle(const char* m, Out& o) {
    if (m[0] != '_' || m[1] != 'Z') { o.s(m); return; }
    const char* p = m + 2;
    bool local = false;
    if (*p == 'Z') { p++; local = true; }   // _ZZ<function>E<entity>: a lambda or static inside it
    auto ident = [&](bool sep) -> bool {
        int n = 0;
        if (*p < '0' || *p > '9') return false;
        while (*p >= '0' && *p <= '9') n = n * 10 + (*p++ - '0');
        if (sep) o.s("::");
        if (n == 12 && starts(p, "_GLOBAL__N_1")) o.s("(anon)");
        else for (int i = 0; i < n && p[i]; i++) o.c(p[i]);
        for (int i = 0; i < n && *p; i++) p++;
        return true;
    };
    if (*p == 'N') {
        p++;
        while (*p == 'K' || *p == 'V' || *p == 'r') p++;
        bool first = true;
        while (*p && *p != 'E') {
            if (starts(p, "St")) { o.s(first ? "std" : "::std"); p += 2; first = false; continue; }
            if ((p[0] == 'C' || p[0] == 'D') && p[1] >= '0' && p[1] <= '9') { o.s(p[0] == 'D' ? "::~" : "::"); o.s("(ctor/dtor)"); p += 2; first = false; continue; }
            if (!ident(!first)) break;
            first = false;
        }
        if (local) o.s("::(lambda or local)");
        return;
    }
    if (!ident(false)) o.s(m);
    else if (local) o.s("::(lambda or local)");
}

// function+offset of a kernel address; false when no symbol holds it
bool sym_name(const ElfInfo& e, uint64_t a, Out& o) {
    if (!e.sym) return false;
    uint32_t n = e.sym_size / 24, best = 0xFFFFFFFFu; uint64_t bv = 0;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* s = e.sym + i * 24;
        uint8_t type = s[4] & 15;
        if (type != 2 && type != 0) continue;   // FUNC, or an asm label
        uint64_t v = rd64(s + 8), sz = rd64(s + 16);
        if (!v || v > a) continue;
        if (sz && a >= v + sz) continue;
        if (!sz && a - v > 0x10000) continue;
        uint32_t nm = rd32(s);
        if (nm >= e.str_size || !e.str[nm]) continue;
        if (v > bv || (v == bv && type == 2)) { bv = v; best = i; }
    }
    if (best == 0xFFFFFFFFu) return false;
    demangle(e.str + rd32(e.sym + best * 24), o);
    o.s("+0x");
    static const char hx[] = "0123456789abcdef";
    uint64_t off = a - bv; char t[20]; int k = 0;
    if (!off) t[k++] = '0';
    while (off) { t[k++] = hx[off & 15]; off >>= 4; }
    while (k) o.c(t[--k]);
    return true;
}

// the value of a "key ..." line of a record
bool rec_line(const char* rec, const char* key, char* out, int cap) {
    int kl = slen(key);
    for (const char* l = rec; *l;) {
        const char* e = l; while (*e && *e != '\n') e++;
        if (e - l > kl && starts(l, key) && l[kl] == ' ') {
            int n = 0;
            for (const char* q = l + kl + 1; q < e && n < cap - 1; q++) out[n++] = *q;
            out[n] = 0;
            return true;
        }
        if (seq(key, "log") == false && starts(l, "log") && (l[3] == '\n' || !l[3])) break;   // the log tail is not fields
        l = *e ? e + 1 : e;
    }
    out[0] = 0;
    return false;
}
uint64_t hexval(const char* s) {
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    uint64_t v = 0;
    for (; *s; s++) {
        char c = *s;
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) break;
        v = (v << 4) | (uint64_t)d;
    }
    return v;
}

// candidate kernel ELFs: -e, the last ktest's, kbuild's outputs, ELFs in the home
const int MAX_ELF = 16;
ElfInfo g_elf[MAX_ELF];
int g_nelf = 0;
void elf_add(const char* path) {
    if (g_nelf >= MAX_ELF || !path || !path[0]) return;
    if (!is_root_kelf(path) && KVFS::GetFileSize(path) < 65536) return;
    for (int i = 0; i < g_nelf; i++) if (seq(g_elf[i].path, path)) return;
    if (elf_probe(path, g_elf[g_nelf])) g_nelf++;
}
void elf_scan_dir(const char* dir, const char* sub, bool any_elf) {
    int n = 0;
    KVFSEntry* kids = KVFS::ListCopy(dir, &n);   // the home may be a mounted volume
    for (int i = 0; i < n && g_nelf < MAX_ELF; i++) {
        PathBuf p; Out q{p, 0, KVFS_MAX_PATH};
        q.s(dir); q.c('/'); q.s(kids[i].name);
        if (sub) {
            if (kids[i].name[0] == '.') continue;
            q.s(sub);
            elf_add(p);
        } else if (any_elf) {
            int l = slen(kids[i].name);
            if (l > 4 && seq(kids[i].name + l - 4, ".elf")) elf_add(p);
        }
    }
    if (kids) KernelHeap::Free(kids);
}
const ElfInfo* elf_for(uint64_t build, const char* elf_arg) {
    g_nelf = 0;
    if (elf_arg && elf_arg[0]) {
        PathBuf p; kvfs_path(elf_arg, p, KVFS_MAX_PATH);
        elf_add(p);
        return g_nelf && g_elf[0].build == build ? &g_elf[0] : nullptr;
    }
    elf_add(g_ktest_elf);
    elf_add("/KURONO.ELF");
    elf_scan_dir("/work", "/build/kurono_base.elf", false);
    elf_scan_dir("/home/user", nullptr, true);
    elf_scan_dir("/home/user/vmshare", nullptr, true);
    for (int i = 0; i < g_nelf; i++) if (g_elf[i].build == build) return &g_elf[i];
    return nullptr;
}

// one record, one screen
void print_record(Out& o, const char* rec, const char* where, const char* elf_arg) {
    char v[1024];
    bool user = has(rec, "kind=user");
    bool freeze = has(rec, "kind=FREEZE");
    o.s(freeze ? "system freeze" : user ? "user fault" : "kernel panic"); o.s(where); o.c('\n');
    if (rec_line(rec, "reason", v, sizeof(v))) { o.s("  reason   "); o.s(v); o.c('\n'); }
    if (rec_line(rec, "time", v, sizeof(v))) { o.s("  time     "); o.s(v); o.c('\n'); }
    char cpu[16]; rec_line(rec, "cpu", cpu, sizeof(cpu));
    if (rec_line(rec, "process", v, sizeof(v))) { o.s("  process  "); o.s(v); o.s("   cpu "); o.s(cpu); o.c('\n'); }
    char b[40]; rec_line(rec, "build", b, sizeof(b));
    uint64_t build = hexval(b);
    const ElfInfo* e = elf_for(build, elf_arg);
    ElfInfo* em = (ElfInfo*)e;
    bool syms = em && elf_load_syms(*em);
    o.s("  build    "); o.s(b);
    if (build == KPanicLog::BuildId()) o.s(" (the running kernel)");
    if (e) { o.s(", symbols from "); o.s(e->path); }
    else if (elf_arg && elf_arg[0]) { o.s(", NOT the build of "); o.s(elf_arg); o.s(": its addresses stay raw"); }
    else o.s(", no ELF of this build found (kbuild output, /home/user/*.elf, or -e FILE): addresses stay raw");
    o.c('\n');
    if (rec_line(rec, "rip", v, sizeof(v))) {
        o.s("  rip      "); o.s(v);
        uint64_t rip = hexval(v);
        if (!user && syms) { o.s("\n           = "); if (!sym_name(*e, rip, o)) o.s("(no symbol)"); }
        o.c('\n');
    }
    if (rec_line(rec, "cr2", v, sizeof(v))) { o.s("  cr2      "); o.s(v); o.c('\n'); }
    if (rec_line(rec, "regs", v, sizeof(v))) {
        // four registers a line
        o.s("  regs    ");
        int k = 0;
        for (const char* q = v; *q; q++) {
            if (*q == ' ') { if (++k % 4 == 0) o.s("\n          "); else o.c(' '); continue; }
            o.c(*q);
        }
        o.c('\n');
    }
    if (rec_line(rec, "params", v, sizeof(v)) && !seq(v, "0x0 0x0 0x0 0x0")) { o.s("  params   "); o.s(v); o.c('\n'); }
    if (user) {
        if (rec_line(rec, "user", v, sizeof(v))) { o.s("  user     "); o.s(v); o.c('\n'); }
        char st[2048];
        // "user stack ..." is the second "user" line
        const char* us = nullptr;
        for (const char* l = rec; *l; ) { if (starts(l, "user stack")) { us = l + 10; break; } while (*l && *l != '\n') l++; if (*l) l++; }
        if (us) {
            int n = 0; while (us[n] && us[n] != '\n' && n < (int)sizeof(st) - 1) { st[n] = us[n]; n++; } st[n] = 0;
            o.s("  stack   "); o.s(st[0] ? st : " (no module return addresses)"); o.c('\n');
        }
    } else if (rec_line(rec, "stack", v, sizeof(v))) {
        o.s("  kernel stack (text addresses found on it, newest first; stale frames show up too):\n");
        int shown = 0;
        for (const char* q = v; *q && shown < 28;) {
            while (*q == ' ') q++;
            if (!*q) break;
            uint64_t a = hexval(q);
            while (*q && *q != ' ') q++;
            o.s("    "); o.s("0x");
            static const char hx[] = "0123456789ABCDEF";
            for (int i = 15; i >= 0; i--) o.c(hx[(a >> (i * 4)) & 15]);
            if (syms) { o.s("  "); if (!sym_name(*e, a, o)) o.s("?"); }
            o.c('\n');
            shown++;
        }
        if (!shown) o.s("    (none found)\n");
    }
    if (freeze) {
        // per-cpu state and stacks of the other cpus, newest information first
        for (const char* l = rec; *l; ) {
            const char* le = l; while (*le && *le != '\n') le++;
            if (starts(l, "kls ")) { o.s("  "); for (const char* q = l; q < le && o.p < o.mx - 4; q++) o.c(*q); o.c('\n'); }
            else if (starts(l, "cpuinfo ")) {
                o.s("  "); int n = 0; const char* q = l;
                while (q < le && n < 150 && o.p < o.mx - 4) { o.c(*q++); n++; }
                if (q < le) o.s(" ...");
                o.c('\n');
            } else if (starts(l, "cstack ")) {
                o.s("  cpu stack");
                const char* q = l + 7;
                while (q < le && *q == ' ') q++;
                o.c(' '); while (q < le && *q != ' ') o.c(*q++);
                o.c(':');
                while (q < le && o.p < o.mx - 200) {
                    while (q < le && *q == ' ') q++;
                    if (q >= le) break;
                    char a[32]; int an = 0;
                    while (q < le && *q != ' ' && an < 31) a[an++] = *q++;
                    a[an] = 0;
                    uint64_t va = hexval(a);
                    o.s("\n    "); o.s("0x");
                    static const char hx[] = "0123456789ABCDEF";
                    for (int i = 15; i >= 0; i--) o.c(hx[(va >> (i * 4)) & 15]);
                    if (syms) { o.s("  "); if (!sym_name(*e, va, o)) o.s("?"); }
                }
                o.c('\n');
            }
            l = *le ? le + 1 : le;
        }
    }
    if (syms) { o.s("  source lines: ksym -e "); o.s(e->path); o.s(" ADDR...\n"); }
    if (em) elf_free(*em);
    for (int i = 0; i < g_nelf; i++) elf_free(g_elf[i]);
    // the log tail
    const char* lg = nullptr;
    for (const char* l = rec; *l; ) {
        if (starts(l, "log\n")) { lg = l + 4; break; }
        while (*l && *l != '\n') l++;
        if (*l) l++;
    }
    if (lg && *lg) {
        o.s("  last log lines before it:\n");
        for (const char* l = lg; *l && o.p < o.mx - 300; ) {
            o.s("    ");
            int n = 0;
            while (*l && *l != '\n') { if (n++ < 200) o.c(*l); l++; }
            o.c('\n');
            if (*l) l++;
        }
    }
}

// strip "[123] " and "[gs] " prefixes a serial line can carry
const char* strip_prefix(const char* l) {
    for (int r = 0; r < 3; r++) {
        if (l[0] != '[') break;
        int i = 1;
        while (l[i] && l[i] != ']' && i < 12) i++;
        if (l[i] != ']' || l[i + 1] != ' ') break;
        bool num = true; for (int k = 1; k < i; k++) if (l[k] < '0' || l[k] > '9') num = false;
        if (!num && !(i == 3 && l[1] == 'g' && l[2] == 's')) break;
        l += i + 2;
    }
    return l;
}

// the last crash in a guest serial log as a record (head + 40 lines before it)
int find_last(const char* path, const char* pat) {
    static char buf[65536 + 64];
    int sz = KVFS::GetFileSize(path), pl = slen(pat), last = -1;
    for (int off = 0; off < sz; off += 65536 - pl) {
        int got = KVFS::ReadFileAt(path, (uint32_t)off, buf, 65536);
        if (got <= 0) break;
        for (int i = 0; i + pl <= got; i++) {
            int k = 0; while (k < pl && buf[i + k] == pat[k]) k++;
            if (k == pl) last = off + i;
        }
        if (got < 65536) break;
    }
    return last;
}
bool guest_record(const char* path, char* rec, uint32_t cap, bool* raw) {
    *raw = false;
    int at = find_last(path, "=== KCRASH RECORD ===");
    if (at < 0) {
        // an older guest kernel: its panic block itself
        at = find_last(path, "=== KURONO KERNEL PANIC ===");
        int ex = find_last(path, "!!! EXCEPTION");
        if (ex >= 0 && (at < 0 || ex < at) && at - ex < 4096) at = ex;
        if (at < 0) at = ex;
        if (at < 0) return false;
        *raw = true;
    }
    static char win[16384 + 1];
    uint32_t from = at > 12000 ? (uint32_t)at - 12000 : 0;
    int got = KVFS::ReadFileAt(path, from, win, 16384);
    if (got <= 0) return false;
    win[got] = 0;
    int mk = at - (int)from;
    KPanicLog::Buf o{rec, 0, cap};
    if (!*raw) {
        // head lines after the marker line
        const char* l = win + mk;
        while (*l && *l != '\n') l++;
        if (*l) l++;
        bool first = true;
        while (*l) {
            const char* e = l; while (*e && *e != '\n') e++;
            char line[1024]; int n = 0;
            for (const char* q = l; q < e && n < 1023; q++) if (*q != '\r') line[n++] = *q;
            line[n] = 0;
            const char* t = strip_prefix(line);
            if (starts(t, "=== END KCRASH")) break;
            if (first && !starts(t, "KCRASH 1")) o.s("KCRASH 1 seq=0 kind=panic\n");
            first = false;
            o.s(t); o.c('\n');
            l = *e ? e + 1 : e;
        }
    } else {
        o.s("KCRASH 1 seq=0 kind=panic\nreason (an older guest kernel without crash records: its panic text is below)\n");
    }
    o.s("log\n");
    // 40 lines before the marker (raw: before and 30 after)
    // end the tail where this crash's own dump starts (the last "[RAWEXC] " or
    // "KeBugCheckEx: entered" before the marker): its registers are above
    auto last = [&](const char* pat, int before) {
        int pl = slen(pat), at = -1;
        for (int i = 0; i + pl <= before; i++) { int k = 0; while (k < pl && win[i + k] == pat[k]) k++; if (k == pl) at = i; }
        return at;
    };
    int bb = last("KeBugCheckEx: entered", mk);
    int ee = last("!!! EXCEPTION", bb >= 0 ? bb : mk);
    int rr = last("[RAWEXC] ", ee >= 0 ? ee : bb >= 0 ? bb : mk);
    int anchor = bb >= 0 ? bb : mk;
    if (ee >= 0 && (bb < 0 || bb - ee < 12000)) anchor = ee;
    if (rr >= 0 && anchor - rr < 12000) anchor = rr;
    if (*raw) anchor = mk;
    int ls = anchor;
    while (ls > 0 && win[ls - 1] != '\n') ls--;           // that line's start
    int start = ls, n = 0;
    while (start > 0 && n < 40) { start--; while (start > 0 && win[start - 1] != '\n') start--; n++; }
    if (from > 0 && start == 0) { while (win[start] && win[start] != '\n') start++; if (win[start]) start++; }   // cut first line
    int end = ls;
    if (*raw) { int k = 0; end = ls; while (win[end] && k < 30) { if (win[end] == '\n') k++; end++; } }
    for (int i = start; i < end; ) {
        int e = i; while (e < end && win[e] != '\n') e++;
        char line[512]; int m = 0;
        for (int q = i; q < e && m < 511; q++) if (win[q] != '\r') line[m++] = win[q];
        line[m] = 0;
        o.s(strip_prefix(line)); o.c('\n');
        i = e + 1;
    }
    return true;
}

// kos hwreport: the report to stdout and to a new HWREP01..99.TXT in the KURONO root
// (new files only, never overwritten: a tester copies them off and sends them).
int cmd_hwreport(Out& o, int argc, const char** argv) {
    bool save = true;
    for (int a = 2; a < argc; a++) {
        if (seq(argv[a], "--no-file")) save = false;
        else { o.s("usage: kos hwreport [--no-file]\n"); return 2; }
    }
    static char rep[65536];
    int n = HwInfo::Report(rep, sizeof(rep));
    if (n <= 0) { o.s("kos hwreport: another report is running, try again\n"); return 1; }
    o.s(rep);
    if (!save) return 0;
    char name83[12];
    int wr = -1;
    for (int num = 1; num < 100 && wr != 0; num++) {
        const char* b = "HWREP";
        for (int k = 0; k < 5; k++) name83[k] = b[k];
        name83[5] = (char)('0' + num / 10); name83[6] = (char)('0' + num % 10); name83[7] = ' ';
        name83[8] = 'T'; name83[9] = 'X'; name83[10] = 'T'; name83[11] = 0;
        uint64_t sz = 0;
        if (DiskLog::StatRootFile(name83, &sz) == 0) continue;   // taken
        wr = DiskLog::WriteRootFile(name83, rep, (uint32_t)n);
        if (wr != 0 && wr != 7) break;
    }
    if (wr == 0) {
        o.s("saved: "); for (int k = 0; k < 7; k++) o.c(name83[k]);
        o.s(".TXT in the root of the KURONO partition\n");
        SerialLogger::Log("[kos] hwreport saved: ");
        for (int k = 0; k < 7; k++) { char c[2] = { name83[k], 0 }; SerialLogger::Log(c); }
        SerialLogger::Log(".TXT\r\n");
        return 0;
    }
    o.s("not saved to the KURONO partition: "); o.s(DiskLog::RootFileMsg(wr)); o.s("\n");
    SerialLogger::Log("[kos] hwreport not saved rc="); SerialLogger::LogDec(wr); SerialLogger::Log("\r\n");
    return 1;
}

int cmd_crash(Out& o, int argc, const char** argv) {
    const char* elf = nullptr; const char* what = "last"; const char* log = nullptr;
    for (int a = 2; a < argc; a++) {
        if (seq(argv[a], "-e") && a + 1 < argc) { elf = argv[++a]; continue; }
        if (seq(argv[a], "guest")) { what = "guest"; continue; }
        if (seq(what, "guest")) { log = argv[a]; continue; }
        what = argv[a];
    }
    static char rec[KPanicLog::SLOT_BYTES + 8192];
    if (seq(what, "guest")) {
        PathBuf p;
        kvfs_path(log ? log : "/home/user/vmshare/kguest.log", p, KVFS_MAX_PATH);
        if (KVFS::GetFileSize(p) <= 0) { o.s("kos crash guest: no "); o.s(p); o.s(" (ktest writes it)\n"); return 1; }
        bool raw = false;
        if (!guest_record(p, rec, sizeof(rec), &raw)) { o.s("kos crash guest: no crash in "); o.s(p); o.c('\n'); return 1; }
        PathBuf where; Out w{where, 0, KVFS_MAX_PATH};
        w.s(" in the guest log "); w.s(p);
        print_record(o, rec, where, elf);
        return 0;
    }
    int n = KPanicLog::Count();
    if (seq(what, "list")) {
        o.s("crash records: "); o.s(KPanicLog::Status()); o.s(". running build ");
        { KPanicLog::Buf b{rec, 0, 32}; b.x16(KPanicLog::BuildId()); o.s(rec); }
        o.c('\n');
        if (!n) { o.s("  none\n"); return 0; }
        for (int i = 0; i < n; i++) {
            if (!KPanicLog::Get(i, rec, sizeof(rec))) break;
            char v[256], b[40];
            o.s("  "); o.npad(i + 1, 3);
            o.s(has(rec, "kind=user") ? "user  " : has(rec, "kind=FREEZE") ? "freeze" : "panic ");
            // one line each: time, cpu, process (no exe), the reason up to its detail
            auto cut = [](char* t, const char* at, int mx) { for (int k = 0; t[k]; k++) if (k >= mx || starts(t + k, at)) { t[k] = 0; break; } };
            if (rec_line(rec, "time", v, sizeof(v))) { if (starts(v, "uptime ")) { o.s("up "); o.pad(v + 7, 26); } else { cut(v, " uptime", 19); o.pad(v, 29); } }
            if (rec_line(rec, "cpu", v, sizeof(v))) { o.s("cpu "); o.pad(v, 3); }
            if (rec_line(rec, "process", v, sizeof(v))) { cut(v, " exe ", 30); o.pad(v, 32); }
            if (rec_line(rec, "reason", v, sizeof(v))) { cut(v, " (", 60); cut(v, ", the process", 60); o.s(v); }
            rec_line(rec, "build", b, sizeof(b));
            if (hexval(b) == KPanicLog::BuildId()) o.s("  [this build]");
            o.c('\n');
        }
        o.s("kos crash N shows one (1 = newest); kos crash guest reads the last ktest guest's log\n");
        return 0;
    }
    int idx = 0;
    if (!seq(what, "last")) {
        bool ok = false; idx = atoi_(what, &ok) - 1;
        if (!ok || idx < 0) { o.s("usage: kos crash [last|list|N] [-e ELF] | kos crash guest [LOG] [-e ELF]\n"); return 2; }
    }
    if (!n) { o.s("kos crash: no crash records ("); o.s(KPanicLog::Status()); o.s(")\n"); return 1; }
    if (!KPanicLog::Get(idx, rec, sizeof(rec))) { o.s("kos crash: there are "); o.n(n); o.s(" records\n"); return 2; }
    char where[96]; Out w{where, 0, sizeof(where)};
    w.s(" ("); w.n(idx + 1); w.s(" of "); w.n(n); w.s(", newest first)");
    print_record(o, rec, where, elf);
    return 0;
}

}  // namespace

namespace Kos {

void SaveCmdline(const char* c) {
    int i = 0;
    if (c) while (c[i] && i < (int)sizeof(g_cmdline) - 1) { g_cmdline[i] = c[i]; i++; }
    g_cmdline[i] = 0;
}
const char* Cmdline() { return g_cmdline; }
void SetShotAsync(bool on) { g_shot_async = on; }

void ApplyPendingUi() {
    UiText::GuiTurn();
    Workshop::GuiTurn();
    int op = __atomic_exchange_n(&g_req.op, 0, __ATOMIC_ACQ_REL);
    if (!op) return;
    int r = -1;
    const uint64_t t_ui = Timer::GetRealMs64();
    switch (op) {
        case UI_SHOT:     r = do_shot(g_req.path, -1, g_shot_async ? &g_req.grab : nullptr); break;
        case UI_SHOT_WIN: r = do_shot(g_req.path, g_req.arg, g_shot_async ? &g_req.grab : nullptr); break;
        case UI_CLOSE:    if (find_window(g_req.arg)) { WindowManager::UserCloseWindow(g_req.arg); r = 0; } break;
        case UI_FOCUS: {
            Window* w = find_window(g_req.arg);
            if (w) { if (w->state == WIN_MINIMIZED) WindowManager::Unminimize(w->id); WindowManager::Focus(w->id); WindowManager::BringToFront(w->id); r = 0; }
            break;
        }
        case UI_MIN:      if (find_window(g_req.arg)) { WindowManager::Minimize(g_req.arg); r = 0; } break;
        case UI_LAUNCH:   if (g_req.arg >= 0 && g_req.arg < kBuiltinCount) { kBuiltins[g_req.arg].fn(); r = 0; } break;
        case UI_RELOAD:   DesktopEnvironment::ReloadFromConfig(); r = 0; break;
        case UI_TERM_NEW: r = KuiKernel::OpenNew("terminal", g_req.path[0] ? g_req.path : nullptr) ? 0 : -1; break;
        default: break;
    }
    if (op == UI_SHOT || op == UI_SHOT_WIN) {   // what a screenshot took from the desktop
        SerialLogger::Log("[shot] desktop cpu "); SerialLogger::LogDec((int)(Timer::GetRealMs64() - t_ui)); SerialLogger::Log(" ms\r\n");
    }
    g_req.result = r;
    __atomic_store_n(&g_req.done, 1, __ATOMIC_RELEASE);
    Graphics::MarkUIDirty();
}

bool NeedsElevation(const char* a) {
    while (*a == ' ') a++;
    char w1[16], w2[16]; int n1 = 0, n2 = 0;
    while (*a && *a != ' ' && n1 < 15) w1[n1++] = *a++;
    w1[n1] = 0;
    while (*a && *a != ' ') a++;
    while (*a == ' ') a++;
    while (*a && *a != ' ' && n2 < 15) w2[n2++] = *a++;
    w2[n2] = 0;
    while (*a && *a != ' ') a++;
    while (*a == ' ') a++;
    bool more = *a != 0;   // anything after the second word
    if (!w1[0] || seq(w1, "help") || seq(w1, "screenshot") || seq(w1, "ps") || seq(w1, "log")) return false;
    if (seq(w1, "app")) return false;   // like kapp: launching is not privileged
    if (seq(w1, "term")) return false;  // a terminal window is an app launch too
    // replacing a program or a driver changes the system; looking does not
    if (seq(w1, "swap") && seq(w2, "kernel")) {
        static const char* const looks[] = { "status", "list", "cancel", "hold", "release" };
        for (const char* s : looks) { int n = 0; while (s[n] && a[n] == s[n]) n++; if (!s[n] && (!a[n] || a[n] == ' ')) return false; }
        // this question is off by default; HotSwap has the rest.
        return more && !(!HotCare::Asks() && HotCare::FromClaude());
    }
    if (seq(w1, "swap")) return seq(w2, "app") || seq(w2, "driver") || seq(w2, "keep") || seq(w2, "back") || seq(w2, "confirm") || seq(w2, "apply");
    if (seq(w1, "win")) return seq(w2, "close");
    if (seq(w1, "set")) return seq(w2, "set");
    // a driver restart is a simple thing: it asks nobody. a new driver image
    // (kld reload / kos swap) and taking a device from another driver still ask.
    if (seq(w1, "driver")) return false;
    // Wi-Fi networks, screens and sound ask nobody, like their pages
    if (seq(w1, "wifi") || seq(w1, "display") || seq(w1, "audio")) return false;
    if (seq(w1, "crash") || seq(w1, "hwreport")) return false;   // reading
    if (seq(w1, "boot")) return seq(w2, "flags") && more && !(seq(a, "show") || starts(a, "show "));
    if (seq(w1, "kernel")) return w2[0] && !seq(w2, "status");
    if (seq(w1, "kill") || seq(w1, "reboot")) return true;
    // injected input acts as the operator (the kernel terminal, other apps)
    if (seq(w1, "key") || seq(w1, "type") || seq(w1, "mouse")) return true;
    if (seq(w1, "trace")) return !seq(w2, "off");   // watching another process
    return true;    // unknown asks
}

bool OpenByName(const char* name) {
    for (int i = 0; name && i < kBuiltinCount; i++) if (seq(name, kBuiltins[i].name)) { kBuiltins[i].fn(); return true; }
    return false;
}

int Command(int argc, const char** argv, char* out, int mx) {
    Out o{out, 0, mx};
    out[0] = 0;
    const char* sub = argc >= 2 ? argv[1] : "help";
    int st;
    if (seq(sub, "help") || seq(sub, "-h") || seq(sub, "--help")) st = cmd_help(o);
    else if (seq(sub, "screenshot")) st = cmd_screenshot(o, argc, argv);
    else if (seq(sub, "app"))        st = cmd_app(o, argc, argv);
    else if (seq(sub, "term"))       st = cmd_term(o, argc, argv);
    else if (seq(sub, "win"))        st = cmd_win(o, argc, argv);
    else if (seq(sub, "set"))        st = cmd_set(o, argc, argv);
    else if (seq(sub, "ui")) {   // a test guest only: elsewhere the text of every app would lie in a file for all to read
        if (UiText::Enabled()) { o.p += UiText::List(o.b + o.p, o.mx - o.p); st = 0; } else { o.s("kos ui works inside the workshop's test guest (kwork look)\n"); st = 1; }
    }
    else if (seq(sub, "wifi"))       st = cmd_wifi(o, argc, argv);
    else if (seq(sub, "ps"))         st = cmd_ps(o, argc, argv);
    else if (seq(sub, "kill"))       st = cmd_kill(o, argc, argv);
    else if (seq(sub, "log"))        st = cmd_log(o, argc, argv);
    else if (seq(sub, "boot"))       st = cmd_boot(o, argc, argv);
    else if (seq(sub, "kernel"))     st = cmd_kernel(o, argc, argv);
    else if (seq(sub, "key") || seq(sub, "type") || seq(sub, "mouse")) st = cmd_input(o, argc, argv);
    else if (seq(sub, "driver")) { st = KDriver::Command(argc, argv, out, mx); o.p = slen(out); }
    else if (seq(sub, "crash"))      st = cmd_crash(o, argc, argv);
    else if (seq(sub, "hwreport"))   st = cmd_hwreport(o, argc, argv);
    else if (seq(sub, "trace")) {
        // per-pid syscall trace into the serial log: [sa] entries, [sx] failing returns
        if (argc >= 3 && seq(argv[2], "off")) { g_sctrace_onepid = 0; o.s("trace off\n"); st = 0; }
        else if (argc >= 3) {
            bool ok = false; int pid = atoi_(argv[2], &ok);
            if (!ok || pid <= 0) { o.s("usage: kos trace <linux pid> | off\n"); st = 2; }
            else { g_sctrace_onepid = pid; o.s("tracing pid "); o.n(pid); o.s(": kos log 200 \"pid="); o.n(pid); o.s(" \" shows it ([sa] calls, [sx] failures); kos trace off stops\n"); st = 0; }
        } else { o.s("usage: kos trace <linux pid> | off\n"); st = 2; }
    }
    else if (seq(sub, "display") || seq(sub, "audio")) {
        char line[256]; Out l{line, 0, sizeof(line)};
        l.s(sub);
        for (int a = 2; a < argc; a++) { l.c(' '); l.s(argv[a]); }
        if (seq(sub, "audio") && argc < 3) l.s(" status");
        run_shell(o, line);
        st = 0;
    } else if (seq(sub, "reboot")) {
        o.s("restarting\n");
        SerialLogger::Log("[kos] reboot requested\r\n");
        run_shell(o, "reboot");
        st = 0;
    } else { o.s("kos: unknown command "); o.s(sub); o.s(" (kos help)\n"); st = 2; }
    KuronoShell::SetExitStatus(st);
    return o.p;
}

}  // namespace Kos

// end of file.
