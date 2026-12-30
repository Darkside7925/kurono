// kui_launch.cpp: kernel side of ring-3 kui apps: the app registry, /system/apps install, the shared
// assets ring-3 programs read (fonts, icon art, theme), the ring-3 / in-kernel choice, and `kapp`.
#include "../ui/emoji_kernel.h"
#include "../system/key_layouts.h"
#include "kui_internal.h"
#include "kui_kernel.h"
#include "kui_launch_proto.h"
#include "../kernel/heap.h"
#include "../kernel/taskmem.h"
#include "../kernel/userspace.h"
#include "../kernel/elf_loader.h"
#include "../linux/linux_syscall.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"
#include "../proc/kernel_processes.h"
#include "../proc/spinlock.h"
#include "../net/unix_socket.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../drivers/graphics.h"
#include "../ui/window_manager.h"
#include "../ui/wayland_server.h"
#include "../ui/desktop.h"
#include "../ui/frame_pacer.h"
#include "../ui/notification.h"
#include "../system/ui_config.h"
#include "../security/admin.h"
#include "../fs/kvfs.h"
#include "../shell/shell.h"
#include "../apps/calculator.h"
#include "../apps/clock.h"
#include "../apps/text_editor.h"
#include "../apps/file_manager.h"
#include "../apps/media_player.h"
#include "../apps/denji_app.h"
#include "../apps/terminal.h"
#include "../apps/system_settings.h"
#include "../apps/installer_app.h"
#include "../system/settings_service.h"
#include "../system/alarm_service.h"
#include "../system/installer_service.h"
#include "../system/power_saver.h"
#include "../system/kasset.h"
#include "../system/kswap.h"   // app and driver swaps
#include "../system/openwith.h"
#include "../system/png_encode.h"
#include "../system/zipdir.h"
#include "../store/store_inflate.h"
#include "../fs/vfs_walk.h"

// the in-kernel builds of the ported apps (kui_launch_<name>, KUI_APP in each source)
int kui_launch_texteditor();
int kui_launch_files();
int kui_launch_taskmgr();
int kui_launch_mediaplayer();
extern bool g_media_music_first;   // ui/desktop.cpp, kurono.media.library=0
int kui_launch_denji();
int kui_launch_debugmode();   // apps/debug_mode.cpp
int kui_launch_store();   // apps/store.cpp

extern "C" {
    // ring-3 builds of the kui apps (Makefile: build/userprogs/kui_<name>.elf, objcopy)
    extern const uint8_t _binary_kui_calculator_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kui_store_elf_start[]      __attribute__((weak));   // no ring-3 build yet
    extern const uint8_t _binary_kui_store_elf_end[]        __attribute__((weak));
    extern const uint8_t _binary_kui_calculator_elf_end[]   __attribute__((weak));
    extern const uint8_t _binary_kui_clock_elf_start[]      __attribute__((weak));
    extern const uint8_t _binary_kui_clock_elf_end[]        __attribute__((weak));
    extern const uint8_t _binary_kui_texteditor_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kui_texteditor_elf_end[]   __attribute__((weak));
    extern const uint8_t _binary_kui_files_elf_start[]      __attribute__((weak));
    extern const uint8_t _binary_kui_files_elf_end[]        __attribute__((weak));
    extern const uint8_t _binary_kui_taskmgr_elf_start[]    __attribute__((weak));
    extern const uint8_t _binary_kui_taskmgr_elf_end[]      __attribute__((weak));
    extern const uint8_t _binary_kui_mediaplayer_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kui_mediaplayer_elf_end[]   __attribute__((weak));
    extern const uint8_t _binary_kui_denji_elf_start[]      __attribute__((weak));
    extern const uint8_t _binary_kui_denji_elf_end[]        __attribute__((weak));
    extern const uint8_t _binary_kui_terminal_elf_start[]   __attribute__((weak));
    extern const uint8_t _binary_kui_terminal_elf_end[]     __attribute__((weak));
    extern const uint8_t _binary_kui_settings_elf_start[]   __attribute__((weak));
    extern const uint8_t _binary_kui_settings_elf_end[]     __attribute__((weak));
    extern const uint8_t _binary_kui_camera_elf_start[]     __attribute__((weak));
    extern const uint8_t _binary_kui_camera_elf_end[]       __attribute__((weak));
    extern const uint8_t _binary_kui_storetest_elf_start[]  __attribute__((weak));
    extern const uint8_t _binary_kui_storetest_elf_end[]    __attribute__((weak));
    extern const uint8_t _binary_kui_installer_elf_start[]  __attribute__((weak));
    extern const uint8_t _binary_kui_installer_elf_end[]    __attribute__((weak));
    // the ui faces and icon art, embedded for the kernel already
    extern const uint8_t _binary_inter_regular_otf_start[]  __attribute__((weak));
    extern const uint8_t _binary_inter_regular_otf_end[]    __attribute__((weak));
    extern const uint8_t _binary_inter_semibold_otf_start[] __attribute__((weak));
    extern const uint8_t _binary_inter_semibold_otf_end[]   __attribute__((weak));
    extern const uint8_t _binary_rhd_Black_otf_start[]      __attribute__((weak));
    extern const uint8_t _binary_rhd_Black_otf_end[]        __attribute__((weak));
    extern const uint8_t _binary_rhd_Bold_otf_start[]       __attribute__((weak));
    extern const uint8_t _binary_rhd_Bold_otf_end[]         __attribute__((weak));
    extern const uint8_t _binary_dejavu_mono_ttf_start[]    __attribute__((weak));
    extern const uint8_t _binary_dejavu_mono_ttf_end[]      __attribute__((weak));
    extern const uint8_t _binary_modern_icons_bin_start[]   __attribute__((weak));
    extern const uint8_t _binary_modern_icons_bin_end[]     __attribute__((weak));
}

namespace kui {
    void PumpWindows();
    void ThemeChangedAll();
    void KeyToFocused(int key, bool pressed, bool shift, int raw);
}

namespace {

// in-kernel launches that take the same optional path the ring-3 build gets on argv
int k_editor_arg(const char* path){ return TextEditorApp::OpenFile(path); }
int k_files_arg(const char* path){ return FileManagerApp::OpenAt(path); }
int k_media_arg(const char* path){ MediaPlayerApp::Open(path); return 0; }
int k_denji_arg(const char* path){
    if (DenjiApp::OpenFile(path)) return 0;
    MediaPlayerApp::Open(path);   // no kvid: the audio view
    return 0;
}
int k_kuitest_stub(){ SerialLogger::Log("[kui] kuitest is a ring-3 app only\r\n"); return -1; }   // store toolkit test card
// the camera has no in-kernel build: say why it did not open
int k_camera_stub(){
    SerialLogger::Log("[kui] camera could not start as a ring-3 app\r\n");
    NotificationManager::Post("Camera", SMP::OnlineCount() < 2 ? "The camera needs at least two processor cores."
                              : "The camera app could not start.", NotificationManager::ICON_INFO, 4000);
    return -1;
}
int k_terminal(){ return TerminalApp::OpenKernel(); }   // the in-kernel pty terminal
int k_settings_launch(){ SystemSettings::OpenKernel(); return 0; }

struct KuiApp {
    const char* name;                 // /system/apps/<name>, `kapp <name>`, the launcher command
    const char* title;                // the window title, to find a running instance
    int (*launch_kernel)();           // the in-kernel build of the same source
    int (*launch_kernel_arg)(const char* arg);   // the same with a path, nullptr when it takes none
    const char* pack83;               // 8.3 name of the pack copy (KURONO_PACK_USERPROGS build)
    const uint8_t* elf;               // embedded ring-3 build, may be absent
    const uint8_t* elf_end;
    uint32_t taskmem_app;             // kurono.taskmem=1 bucket for the in-kernel build
};

KuiApp g_apps[] = {
    { "calculator", "Calculator", kui_launch_calculator, nullptr,
      "KUICALC ELF", _binary_kui_calculator_elf_start, _binary_kui_calculator_elf_end, TaskMem::APP_CALC },
    { "store", "Store", kui_launch_store, nullptr,
      "KUISTOREELF", _binary_kui_store_elf_start, _binary_kui_store_elf_end, TaskMem::APP_OTHER },
    { "debugmode", "Debug Mode", kui_launch_debugmode, nullptr,
      "KUIDBGM ELF", nullptr, nullptr, TaskMem::APP_OTHER },   // in the kernel only: it reads the log and the disk itself
    { "clock", "Clock", kui_launch_clock, nullptr,
      "KUICLOCKELF", _binary_kui_clock_elf_start, _binary_kui_clock_elf_end, TaskMem::APP_OTHER },
    { "texteditor", "Text Editor", kui_launch_texteditor, k_editor_arg,
      "KUIEDIT ELF", _binary_kui_texteditor_elf_start, _binary_kui_texteditor_elf_end, TaskMem::APP_EDITOR },
    { "files", "Files", kui_launch_files, k_files_arg,
      "KUIFILE ELF", _binary_kui_files_elf_start, _binary_kui_files_elf_end, TaskMem::APP_FILES },
    { "taskmgr", "Task Manager", kui_launch_taskmgr, nullptr,
      "KUITASK ELF", _binary_kui_taskmgr_elf_start, _binary_kui_taskmgr_elf_end, TaskMem::APP_TASKMGR },
    { "mediaplayer", "Media Player", kui_launch_mediaplayer, k_media_arg,
      "KUIMEDIAELF", _binary_kui_mediaplayer_elf_start, _binary_kui_mediaplayer_elf_end, TaskMem::APP_MEDIA },
    { "denji", "Media", kui_launch_denji, k_denji_arg,
      "KUIDENJIELF", _binary_kui_denji_elf_start, _binary_kui_denji_elf_end, TaskMem::APP_MEDIA },
    { "terminal", "Terminal", k_terminal, nullptr,
      "KUITERM ELF", _binary_kui_terminal_elf_start, _binary_kui_terminal_elf_end, TaskMem::APP_TERMINAL },
    { "settings", "Settings", k_settings_launch, nullptr,
      "KUISETT ELF", _binary_kui_settings_elf_start, _binary_kui_settings_elf_end, TaskMem::APP_SYSSETTINGS },
    { "camera", "Camera", k_camera_stub, nullptr,
      "KUICAM  ELF", _binary_kui_camera_elf_start, _binary_kui_camera_elf_end, TaskMem::APP_MEDIA },
    { "kuitest", "KUI Store Test", k_kuitest_stub, nullptr,
      "KUITEST ELF", _binary_kui_storetest_elf_start, _binary_kui_storetest_elf_end, TaskMem::APP_OTHER },
    { "installer", "Kurono Installer", kui_launch_installer, nullptr,
      "KUIINST ELF", _binary_kui_installer_elf_start, _binary_kui_installer_elf_end, TaskMem::APP_OTHER },
};
const int APP_N = (int)(sizeof(g_apps) / sizeof(g_apps[0]));

char g_boot_list[96];                 // kurono.r3apps=...
bool g_installed = false;
const int KUI_APP_MAX = 16;
volatile int g_running[KUI_APP_MAX];            // per app: live ring-3 instances
volatile int g_armed[KUI_APP_MAX];              // per app: launches queued through the desktop, not started yet
volatile int g_fallback[KUI_APP_MAX];           // per app: the ring-3 start failed, open the kernel one
char g_fallback_arg[KUI_APP_MAX][KUI_LAUNCH_ARG_MAX];   // the path that failed launch, for the kernel fallback
uint32_t g_theme_fp = 0;
char g_test_open[128];                // kurono.kui.open=<name>[,<name>...]: the harness opens them once
uint32_t g_test_at = 0;
uint32_t g_theme_check_ms = 0;

// the argument of a launch that is already queued for a launcher process. the command line carries
// only a token, so a path with spaces or shell punctuation never reaches the shell parser.
struct StagedArg { bool used; bool cmd; uint32_t token; char arg[KUI_LAUNCH_ARG_MAX]; };
StagedArg g_staged[16];
uint32_t g_staged_next = 1;
Spinlock g_staged_lock;

// a command line for a new terminal (`kos term new <cmd>`): printable, one line, short
bool kui_launch_cmd_ok(const char* s) {
    if (!s || !s[0]) return false;
    for (int i = 0; s[i]; i++) {
        unsigned char c = (unsigned char)s[i];
        if (i >= KUI_LAUNCH_ARG_MAX - 1 || (c < 0x20 && c != '\t') || c == 0x7f) return false;
    }
    return true;
}

uint32_t stage_arg(const char* arg, bool is_cmd = false) {
    if (!arg || !arg[0]) return 0;
    if (is_cmd ? !kui_launch_cmd_ok(arg) : !kui_launch_path_ok(arg)) return 0;
    SpinLockGuard g(g_staged_lock);
    int slot = -1;
    for (int i = 0; i < 16; i++) if (!g_staged[i].used) { slot = i; break; }
    if (slot < 0) {
        slot = 0;
        for (int i = 1; i < 16; i++) if (g_staged[i].token < g_staged[slot].token) slot = i;
    }
    uint32_t token = g_staged_next++;
    if (!g_staged_next) g_staged_next = 1;
    g_staged[slot].used = true;
    g_staged[slot].cmd = is_cmd;
    g_staged[slot].token = token;
    int i = 0;
    while (arg[i] && i < KUI_LAUNCH_ARG_MAX - 1) { g_staged[slot].arg[i] = arg[i]; i++; }
    g_staged[slot].arg[i] = 0;
    return token;
}

void unstage_arg(uint32_t token) {
    SpinLockGuard g(g_staged_lock);
    for (int i = 0; i < 16; i++) if (g_staged[i].used && g_staged[i].token == token) g_staged[i].used = false;
}

bool take_staged_arg(uint32_t token, char* out, int max, bool* is_cmd = nullptr) {
    if (!out || max <= 0) return false;
    out[0] = 0;
    if (is_cmd) *is_cmd = false;
    SpinLockGuard g(g_staged_lock);
    for (int i = 0; i < 16; i++) {
        if (!g_staged[i].used || g_staged[i].token != token) continue;
        if (is_cmd) *is_cmd = g_staged[i].cmd;
        int p = 0;
        while (g_staged[i].arg[p] && p < max - 1) { out[p] = g_staged[i].arg[p]; p++; }
        out[p] = 0;
        g_staged[i].used = false;
        return true;
    }
    return false;
}

void KuiLaunchServerInit();
void KuiLaunchPump();

// ring-3 launcher pool for the default scheduler: one detached shell slot
// cannot keep two kui apps alive at once (the slot runs the app until it
// exits), and sched=2 only has six shell launchers, so kui owns a small pool of
// kernel launcher processes for every scheduler mode. each runs one `kapp`
// command and sleeps between jobs.
const int R3L_N = 12;
struct R3LSlot { volatile int state; char cmd[96]; };
R3LSlot g_r3l[R3L_N];
volatile bool g_r3l_spawned = false;

void r3_launcher_loop(int s) {
    SerialLogger::Log("[r3pool] up "); SerialLogger::LogDec(s); SerialLogger::Log("\r\n");
    for (;;) {
        if (__atomic_load_n(&g_r3l[s].state, __ATOMIC_ACQUIRE) == 1) {
            __atomic_store_n(&g_r3l[s].state, 2, __ATOMIC_RELEASE);
            SerialLogger::Log("[r3pool] slot "); SerialLogger::LogDec(s);
            SerialLogger::Log(" "); SerialLogger::Log(g_r3l[s].cmd); SerialLogger::Log("\r\n");
            char out[256];
            out[0] = 0;
            KuronoShell::Execute(g_r3l[s].cmd, out, (int)sizeof(out));
            if (out[0]) {
                SerialLogger::Log("[r3launch] ");
                SerialLogger::Log(out);
                SerialLogger::Log("\r\n");
            }
            __atomic_store_n(&g_r3l[s].state, 0, __ATOMIC_RELEASE);
        }
        Scheduler::SleepMs(25);
    }
}
#define R3L_ENTRY(N) static void r3_launcher_##N() { r3_launcher_loop(N); }
R3L_ENTRY(0)
R3L_ENTRY(1)
R3L_ENTRY(2)
R3L_ENTRY(3)
R3L_ENTRY(4)
R3L_ENTRY(5)
R3L_ENTRY(6)
R3L_ENTRY(7)
R3L_ENTRY(8)
R3L_ENTRY(9)
R3L_ENTRY(10)
R3L_ENTRY(11)
#undef R3L_ENTRY

bool r3_launch_cmd(const char* cmd) {
    if (!cmd || !cmd[0]) return false;
    // the pool serves every scheduler mode: the sched=2 shell launchers are only
    // six and a seventh app fell back into the kernel.
    if (!__atomic_load_n(&g_r3l_spawned, __ATOMIC_ACQUIRE)) {
        static const KernelProcessEntry entries[R3L_N] = {
            r3_launcher_0, r3_launcher_1, r3_launcher_2, r3_launcher_3,
            r3_launcher_4, r3_launcher_5, r3_launcher_6, r3_launcher_7,
            r3_launcher_8, r3_launcher_9, r3_launcher_10, r3_launcher_11
        };
        static const char* names[R3L_N] = {
            "r3launch0", "r3launch1", "r3launch2", "r3launch3",
            "r3launch4", "r3launch5", "r3launch6", "r3launch7",
            "r3launch8", "r3launch9", "r3launch10", "r3launch11"
        };
        // the default scheduler has no ap user dispatch; turn on the thread
        // gate so the launchers' apps (pinned to one ap by SpawnDetached) can
        // run there, time-sliced, while the bsp keeps the desktop.
        if (!Scheduler::DetachedLaunch()) SMP::SetApThreadSched(true);
        bool all = true;
        for (int i = 0; i < R3L_N; i++)
            if (!Scheduler::SpawnKernelProcess(names[i], entries[i], PRIO_NORMAL, 512, 8192)) all = false;
        SerialLogger::Log("[r3pool] spawned "); SerialLogger::LogDec(all ? R3L_N : -1); SerialLogger::Log("\r\n");
        __atomic_store_n(&g_r3l_spawned, all, __ATOMIC_RELEASE);
    }
    for (int s = 0; s < R3L_N; s++) {
        int expected = 0;
        if (!__atomic_compare_exchange_n(&g_r3l[s].state, &expected, 1, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
        int i = 0;
        while (cmd[i] && i < (int)sizeof(g_r3l[s].cmd) - 1) { g_r3l[s].cmd[i] = cmd[i]; i++; }
        g_r3l[s].cmd[i] = 0;
        SerialLogger::Log("[r3pool] arm "); SerialLogger::LogDec(s);
        SerialLogger::Log(" "); SerialLogger::Log(g_r3l[s].cmd); SerialLogger::Log("\r\n");
        return true;
    }
    return false;
}

int app_index(const char* name) {
    if (!name) return -1;
    for (int i = 0; i < APP_N; i++) {
        const char* a = g_apps[i].name;
        int k = 0;
        while (a[k] && a[k] == name[k]) k++;
        if (!a[k] && !name[k]) return i;
    }
    return -1;
}

// "all", "1" or a comma/space separated list containing name
bool list_has(const char* list, const char* name) {
    if (!list || !list[0]) return false;
    for (int i = 0; list[i]; ) {
        while (list[i] == ',' || list[i] == ' ') i++;
        int s = i;
        while (list[i] && list[i] != ',' && list[i] != ' ') i++;
        int n = i - s;
        if (n <= 0) continue;
        if ((n == 3 && list[s] == 'a' && list[s + 1] == 'l' && list[s + 2] == 'l') || (n == 1 && list[s] == '1')) return true;
        int k = 0;
        while (k < n && name[k] && list[s + k] == name[k]) k++;
        if (k == n && !name[k]) return true;
    }
    return false;
}

void puthex(char* b, int& p, uint32_t v) {
    static const char* hx = "0123456789abcdef";
    for (int i = 7; i >= 0; i--) b[p++] = hx[(v >> (i * 4)) & 0xF];
}
void putstr(char* b, int& p, const char* s) { while (*s) b[p++] = *s++; }
void putdec(char* b, int& p, uint32_t v) {
    char t[12]; int n = 0;
    do { t[n++] = (char)('0' + (v % 10)); v /= 10; } while (v && n < 11);
    while (n > 0) b[p++] = t[--n];
}
void putline(char* b, int& p, const char* k, uint32_t v) { putstr(b, p, k); b[p++] = '='; puthex(b, p, v); b[p++] = '\n'; }

// the theme ring-3 kui programs read (they cannot see /etc/kurono/ui.conf: linux /etc is
// /system/etc). one key=hex per line.
uint32_t write_theme_file() {
    const kui::Theme& t = kui::CurrentTheme();
    char b[2048];
    int p = 0;
    putline(b,p,"tile_generation",t.tile_generation);
    putline(b,p,"tile_style",t.tiles.style);
    putline(b,p,"tile_edge",t.tiles.edge);
    putline(b,p,"tile_card",t.tiles.card);
    putline(b,p,"tile_text",t.tiles.text);
    putline(b,p,"tile_focus",t.tiles.focus);
    putline(b,p,"tile_ink",t.tiles.ink);
    for (int i = 0; i < 8; ++i) {
        char app[] = "app0", glyph[] = "ink0";
        app[3] = glyph[3] = '0' + i;
        putline(b,p,app,t.tiles.apps[i]);
        putline(b,p,glyph,t.tiles.glyph[i]);
    }
    static const char* const app[] = { "a_win", "a_win2", "a_card", "a_hover", "a_sel", "a_line", "a_text", "a_text2", "a_accent", "a_accent_ink", "a_focus", "a_ok", "a_danger", "a_term_bg", "a_term_text", "a_term_hi" };
    const uint32_t* c = (const uint32_t*)&t.app;
    static_assert(sizeof(t.app) == 4 * sizeof(app) / sizeof(*app));
    if (kui::Themed(t)) for (unsigned i = 0; i < sizeof(app) / sizeof(*app); ++i) putline(b,p,app[i],c[i]);
    putline(b, p, "dark", t.pal.dark ? 1 : 0);
    putline(b, p, "modern", t.style == kui::Style::Modern ? 1 : 0);
    putline(b, p, "minimal_icons", t.minimal_icons ? 1 : 0);
    putline(b, p, "reduced_motion", t.reduced_motion ? 1 : 0);
    putline(b, p, "high_contrast", t.high_contrast ? 1 : 0);
    putline(b, p, "ui_scale", (uint32_t)t.ui_scale);
    putline(b, p, "kbd", (uint32_t)KeyLayouts::Current());   // ring-3 apps map keys themselves
    putline(b, p, "panel", t.pal.panel);   putline(b, p, "panel2", t.pal.panel2);
    putline(b, p, "line", t.pal.line);     putline(b, p, "text", t.pal.text);
    putline(b, p, "text2", t.pal.text2);   putline(b, p, "hover", t.pal.hover);
    putline(b, p, "danger", t.pal.danger); putline(b, p, "accent", t.pal.accent);
    b[p] = 0;
    uint32_t fp = 2166136261u;
    for (int i = 0; i < p; i++) fp = (fp ^ (uint8_t)b[i]) * 16777619u;
    if (fp != g_theme_fp) {
        KVFS::Mkdirs("/system/run/kui");
        KVFS::WriteFile("/system/run/kui/theme", b, (uint32_t)p);
    }
    return fp;
}

// assets that always stay linked (ui fonts/icons): zero copy from the image.
void publish_linked(const char* path, const uint8_t* a, const uint8_t* b) {
    if (!a || !b || b <= a || KVFS::Exists(path)) return;
    KVFS::WriteFileStatic(path, a, (uint32_t)(b - a));
}

void publish(const char* path, const char* name83, const uint8_t* a, const uint8_t* b) {
    // zero copy: borrowed from the kernel image, or a lazy node over the pack file
    KAsset::EnsureVfsFile(path, name83, a, b);
}

// raise the running ring-3 instance: its bridged wayland window carries the app's title
bool raise_running(const KuiApp& a) {
    Window* ws = WindowManager::GetWindows();
    if (!ws) return false;
    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        Window* w = &ws[i];
        if (w->state == WIN_CLOSED || !WaylandServer::IsWaylandWindow(w->id)) continue;
        int k = 0;
        while (a.title[k] && w->title[k] == a.title[k]) k++;
        if (a.title[k] || w->title[k]) continue;
        if (w->state == WIN_MINIMIZED) WindowManager::Unminimize(w->id);
        WindowManager::Focus(w->id);
        return true;
    }
    return false;
}

}  // namespace

namespace {

int k_slen(const char* s) { int n = 0; if (s) while (s[n]) n++; return n; }
bool k_ieq(const char* a, const char* b) {
    while (*a || *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return false;
        if (!ca) return true;
        a++; b++;
    }
    return true;
}
const char* k_ext(const char* name) {
    int n = k_slen(name);
    const char* dot = nullptr;
    for (int i = n - 1; i >= 0; i--) {
        if (name[i] == '.') { dot = name + i + 1; break; }
        if (name[i] == '/') break;
    }
    return dot ? dot : "";
}
bool k_ext_in(const char* name, const char* const* exts, int n) {
    const char* e = k_ext(name);
    for (int i = 0; i < n; i++) if (k_ieq(e, exts[i])) return true;
    return false;
}

const char* const k_text_ext[] = { "txt","c","h","cpp","cc","hpp","py","kcl","md","sh","cfg","json","ini","log","conf","html","css","js","rs","toml","yml","yaml","xml" };
const char* const k_media_ext[] = { "mp4","wav","mp3","ogg","flac","avi","mkv","webm","m4a","opus" };
const char* const k_image_ext[] = { "png","jpg","jpeg","bmp","gif","ppm","tga","ico","webp" };
const char* const k_kvid_ext[] = { "kvid","kvd" };

// per-app instance bookkeeping. an instance is armed from the desktop and turns running when
// `kapp` has loaded it; the counters are atomic because launchers run on the aps under sched=2.
void launch_started(int ai) {
    if (ai < 0 || ai >= KUI_APP_MAX) return;
    if (__atomic_load_n(&g_armed[ai], __ATOMIC_ACQUIRE) > 0)
        __atomic_sub_fetch(&g_armed[ai], 1, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&g_running[ai], 1, __ATOMIC_ACQ_REL);
}
void launch_failed(int ai, const char* arg = nullptr) {
    if (ai < 0 || ai >= KUI_APP_MAX) return;
    if (__atomic_load_n(&g_armed[ai], __ATOMIC_ACQUIRE) > 0)
        __atomic_sub_fetch(&g_armed[ai], 1, __ATOMIC_ACQ_REL);
    else if (__atomic_load_n(&g_running[ai], __ATOMIC_ACQUIRE) > 0)
        __atomic_sub_fetch(&g_running[ai], 1, __ATOMIC_ACQ_REL);
    int i = 0;
    if (arg) while (arg[i] && i < KUI_LAUNCH_ARG_MAX - 1) { g_fallback_arg[ai][i] = arg[i]; i++; }
    g_fallback_arg[ai][i] = 0;
    g_fallback[ai] = 1;
}
void launch_exited(int ai) {
    if (ai < 0 || ai >= KUI_APP_MAX) return;
    if (__atomic_load_n(&g_running[ai], __ATOMIC_ACQUIRE) > 0)
        __atomic_sub_fetch(&g_running[ai], 1, __ATOMIC_ACQ_REL);
}

}  // namespace

namespace KuiKernel {

static bool g_video_legacy = false;
void SetVideoLegacy(bool on) { g_video_legacy = on; }
// the terminal and text path flags, see kui/kui_flags.h
static char g_flags_env[24] = "KUI_FLAGS=0";
void SetRing3Flags(uint32_t mask) {
    char d[12]; int n = 0, p = 10;
    do { d[n++] = (char)('0' + mask % 10); mask /= 10; } while (mask);
    while (n > 0) g_flags_env[p++] = d[--n];
    g_flags_env[p] = 0;
}

void SetRing3Apps(const char* list) {
    int i = 0;
    if (list) while (list[i] && i < (int)sizeof(g_boot_list) - 1) { g_boot_list[i] = list[i]; i++; }
    g_boot_list[i] = 0;
}

// "0", "off", "none" or "kernel": every kui app stays in the kernel.
bool list_off(const char* list) {
    return list_has(list, "0") || list_has(list, "off") || list_has(list, "none") || list_has(list, "kernel");
}

bool Ring3Wanted(const char* name) {
    // on a one-cpu machine there is no program cpu, so launching an app in ring 3 holds
    // the only ring-3 slot until it exits. in-kernel builds run as part of the desktop
    // instead, so a one-cpu machine opens those. kurono.maxcpus=1 and kurono.r3apps apply.
    if (SMP::OnlineCount() < 2 && !g_boot_list[0]) {
        static bool s_logged = false;
        if (!s_logged) {
            s_logged = true;
            SerialLogger::Log("[kui] one cpu online: kui apps open in-kernel (a ring-3 app would hold the only cpu)\r\n");
        }
        return false;
    }
    // ring 3 only, so apps.ring3 / kurono.r3apps cannot move it into the kernel
    if (name[0] == 'c' && name[1] == 'a' && name[2] == 'm') return true;
    // every app with a working ring-3 build runs there by default. a boot list
    // or ui.conf apps.ring3 narrows it: an explicit list means only those apps,
    // and 0/off/none/kernel is the way back to the in-kernel builds.
    const char* cfg = UIConfig::Str("apps.ring3", "");
    if (cfg[0]) {
        if (list_off(cfg)) return false;
        if (list_has(cfg, "all") || list_has(cfg, "1")) return true;
        return list_has(cfg, name);
    }
    if (g_boot_list[0]) {
        if (list_off(g_boot_list)) return false;
        if (list_has(g_boot_list, "all") || list_has(g_boot_list, "1")) return true;
        return list_has(g_boot_list, name);
    }
    // the ring-3 terminal reaches kernel built-ins (claude, firefox, audio...)
    // only through its --ksh bridge, which needs sched=2. in the default
    // scheduler it stays the in-kernel terminal so those commands keep working.
    if (!Scheduler::SchedV2()) {
        const char* t = "terminal";
        int k = 0;
        while (t[k] && name[k] == t[k]) k++;
        if (!t[k] && !name[k]) return false;
    }
    return true;
}

void SetTestOpen(const char* name) {
    int i = 0;
    if (name) while (name[i] && i < (int)sizeof(g_test_open) - 1) { g_test_open[i] = name[i]; i++; }
    g_test_open[i] = 0;
}

void Open(const char* name) { OpenArg(name, nullptr); }

void OpenArg(const char* name, const char* arg) {
    if (OpenWith::starts(name, "openwith-")) { OpenIn(name + 9, arg ? arg : ""); return; }
    int ai = app_index(name);
    if (ai < 0 || ai >= APP_N) return;
    if (arg && arg[0]) {
        if (LaunchRing3WithArg(name, arg)) return;
        TaskMem::AppScope _tms(g_apps[ai].taskmem_app);
        if (g_apps[ai].launch_kernel_arg) g_apps[ai].launch_kernel_arg(arg);
        else g_apps[ai].launch_kernel();
        return;
    }
    if (LaunchRing3(name)) return;
    TaskMem::AppScope _tms(g_apps[ai].taskmem_app);
    g_apps[ai].launch_kernel();
}

// which program opens which kind: openwith.h is the table, ~/.config/mimeapps.list the choices
namespace {

const char* const k_mimeapps[] = { "/home/user/.config/mimeapps.list", "/etc/xdg/mimeapps.list" };
const char* const k_appdirs[] = { "/home/user/.local/share/applications", "/usr/local/share/applications", "/usr/share/applications" };
#define OW_FF_OPEN "/system/tmp/kurono-ff-open"   // a program sees this as /tmp/kurono-ff-open; the firefox autoconfig opens what is listed here

// a small text file as a heap string, nullptr when there is none
char* ow_slurp(const char* path) {
    char* b = (char*)KernelHeap::Alloc(16384);
    if (!b) return nullptr;
    int n = KVFS::ReadFileAt(path, 0, b, 16383);
    if (n <= 0) { KernelHeap::Free(b); return nullptr; }
    b[n] = 0;
    return b;
}

void ow_note(const char* title, const char* body) {
    SerialLogger::Log("[open] "); SerialLogger::Log(body); SerialLogger::Log("\r\n");
    NotificationManager::Post(title, body, NotificationManager::ICON_INFO, 5000);
}

void ow_browser(const char* url) {
    // a running firefox takes it as a new tab, a new one finds it when it has started
    char* old = ow_slurp(OW_FF_OPEN);
    char* all = (char*)KernelHeap::Alloc(16384 + 1024);
    if (all) {
        int p = 0; all[0] = 0;
        if (old) OpenWith::put(all, p, 16384, old);
        OpenWith::put(all, p, 16384 + 1024, url); OpenWith::put(all, p, 16384 + 1024, "\n");
        KVFS::WriteFile(OW_FF_OPEN, all, (uint32_t)p);
        KernelHeap::Free(all);
    }
    if (old) KernelHeap::Free(old);
    SerialLogger::Log("[open] browser "); SerialLogger::Log(url); SerialLogger::Log("\r\n");
    DesktopEnvironment::LaunchFirefox();
}

// a zip is shown as a folder: unpacked once into a cache that Files then opens
struct OwSrc { const uint8_t* p; uint32_t n; };
struct OwDst { uint8_t* p; uint32_t n, cap; };
int ow_rd(void* c, const uint8_t** buf) { OwSrc* s = (OwSrc*)c; uint32_t n = s->n; *buf = s->p; s->p += n; s->n = 0; return (int)n; }
bool ow_wr(void* c, const uint8_t* b, uint32_t n) {
    OwDst* d = (OwDst*)c;
    if (n > d->cap - d->n) return false;
    memcpy(d->p + d->n, b, n); d->n += n;
    return true;
}

void ow_zip(const char* path) {
    KVFSStatInfo st;
    if (KVFS::StatInfo(path, &st, false) != KVFS_OK || st.size > 64u * 1024 * 1024) { ow_note("Files", "This zip is too large to open as a folder."); return; }
    char dir[256]; int p = 0;
    OpenWith::put(dir, p, sizeof(dir), "/home/user/.cache/archives/");
    const char* base = path;
    for (const char* c = path; *c; c++) if (*c == '/') base = c + 1;
    OpenWith::put(dir, p, 160, base);
    // size and time in the name: a changed zip is unpacked again
    uint64_t tag = st.size * 1000003ull + st.mtime;
    char hx[20]; hx[0] = '-';
    for (int i = 0; i < 16; i++) hx[1 + i] = "0123456789abcdef"[(tag >> (60 - 4 * i)) & 15];
    hx[17] = 0;
    OpenWith::put(dir, p, sizeof(dir), hx);
    if (KVFS::Exists(dir)) { KuiKernel::OpenArg("files", dir); return; }

    uint32_t n = (uint32_t)st.size;
    uint8_t* z = (uint8_t*)KernelHeap::Alloc(n ? n : 1);
    if (!z || KVFS::ReadFileAt(path, 0, z, n) != (int)n) { if (z) KernelHeap::Free(z); ow_note("Files", "The zip could not be read."); return; }
    KVFS::Mkdirs(dir);
    int bad = 0;
    uint64_t total = 0;
    int sk = ZipDir::walk(z, n, [&](const ZipDir::Entry& e) {
        char to[480]; int q = 0;
        OpenWith::put(to, q, sizeof(to), dir); OpenWith::put(to, q, sizeof(to), "/"); OpenWith::put(to, q, sizeof(to), e.name);
        if (e.dir) { KVFS::Mkdirs(to); return; }
        total += e.usize;
        if (e.usize > 64u * 1024 * 1024 || total > 256u * 1024 * 1024) { bad++; return; }
        for (int i = q - 1; i > 0; i--) if (to[i] == '/') { to[i] = 0; KVFS::Mkdirs(to); to[i] = '/'; break; }
        if (e.method == 0) { if (KVFS::WriteFile(to, z + e.data, e.usize) < 0) bad++; return; }
        OwDst d = { (uint8_t*)KernelHeap::Alloc(e.usize ? e.usize : 1), 0, e.usize };
        StoreP::Inflate* in = StoreP::Inflate::Make();
        OwSrc src = { z + e.data, e.csize };
        bool ok = d.p && in;
        if (ok) { in->rd = ow_rd; in->rctx = &src; in->wr = ow_wr; in->wctx = &d; ok = in->Deflate() == StoreP::Inflate::OK && in->flush() == 0 && d.n == e.usize; }
        if (!ok || KVFS::WriteFile(to, d.p, d.n) < 0) bad++;
        StoreP::Inflate::Free(in);
        if (d.p) KernelHeap::Free(d.p);
    });
    KernelHeap::Free(z);
    if (sk < 0) { VfsWalk::RmTree(dir); ow_note("Files", "This zip is damaged."); return; }
    if (sk + bad) ow_note("Files", "Some files in this zip could not be unpacked.");
    KuiKernel::OpenArg("files", dir);
}

// the .desktop file of an installed linux program, found by its id
char* ow_desktop(const char* id) {
    for (const char* dir : k_appdirs) {
        char f[256]; int p = 0;
        OpenWith::put(f, p, sizeof(f), dir); OpenWith::put(f, p, sizeof(f), "/"); OpenWith::put(f, p, sizeof(f), id);
        if (char* t = ow_slurp(f)) return t;
    }
    return nullptr;
}

struct OwFind { const char* mime; char id[96]; };
bool ow_visit(void* ctx, const char* path, const KVFSEntry&, int) {
    OwFind* f = (OwFind*)ctx;
    if (f->id[0]) return false;
    int n = OpenWith::len(path);
    if (n < 8 || !OpenWith::eq(path + n - 8, ".desktop")) return true;
    char* t = ow_slurp(path);
    if (!t) return true;
    char list[1024];
    if (OpenWith::desktop_get(t, "MimeType", list, sizeof(list)) && OpenWith::list_has(list, f->mime)) {
        const char* base = path;
        for (const char* c = path; *c; c++) if (*c == '/') base = c + 1;
        int p = 0;
        OpenWith::put(f->id, p, sizeof(f->id), base);
    }
    KernelHeap::Free(t);
    return true;
}

// run the handler on a path (or a web address). false when the id means nothing here
bool ow_run(const char* id, const char* path) {
    bool url = OpenWith::mime_url(path) != nullptr;
    if (OpenWith::eq(id, OW_BROWSER) || OpenWith::eq(id, "firefox-esr.desktop")) {
        if (url) { ow_browser(path); return true; }
        char u[800];
        if (!OpenWith::file_url(path, u, sizeof(u))) return false;
        ow_browser(u);
        return true;
    }
    if (url) return false;
    if (OpenWith::eq(id, OW_EDITOR)) { KuiKernel::OpenArg("texteditor", path); return true; }
    if (OpenWith::eq(id, OW_MEDIA))  { KuiKernel::OpenArg("mediaplayer", path); return true; }
    if (OpenWith::eq(id, OW_VIDEO)) {
        // the player takes video files; kvid clips (and kurono.media.library=0) stay with the old app
        char e[12]; OpenWith::ext_of(path, e, sizeof(e));
        bool old = !g_media_music_first || OpenWith::eq(e, "kvid") || OpenWith::eq(e, "kvd");
        KuiKernel::OpenArg(old ? "denji" : "mediaplayer", path);
        return true;
    }
    if (OpenWith::eq(id, OW_FILES))  { ow_zip(path); return true; }
    char* t = ow_desktop(id);
    if (!t) return false;
    char exec[384], cmd[700];
    bool ok = OpenWith::desktop_get(t, "Exec", exec, sizeof(exec)) && OpenWith::desktop_command(exec, path, cmd, sizeof(cmd));
    KernelHeap::Free(t);
    if (!ok) return false;
    SerialLogger::Log("[open] exec "); SerialLogger::Log(cmd); SerialLogger::Log("\r\n");
    if (!KernelProcesses::RunShellCommandDetached(cmd)) ow_note("Open", "Another program is still starting. Try again in a moment.");
    return true;
}

// the kind of a file, from its first bytes and then its name
const char* ow_mime(const char* path) {
    uint8_t* head = (uint8_t*)KernelHeap::Alloc(4096);
    if (!head) return nullptr;
    int n = KVFS::ReadFileAt(path, 0, head, 4096);
    const char* m = n < 0 ? nullptr : OpenWith::mime_of(head, (uint32_t)n, path);
    KernelHeap::Free(head);
    return m;
}

bool ow_default(const char* mime, const char* path) {
    char id[96];
    for (const char* f : k_mimeapps) {
        char* t = ow_slurp(f);
        if (!t) continue;
        bool got = OpenWith::mimeapps_get(t, mime, id, sizeof(id));
        KernelHeap::Free(t);
        if (got && ow_run(id, path)) return true;
    }
    const char* b[4];
    int nb = OpenWith::builtins(mime, b, 4);
    for (int i = 0; i < nb; i++) if (ow_run(b[i], path)) return true;
    // no program of our own: an installed one that says it reads this kind
    OwFind fd = { mime, {0} };
    for (const char* dir : k_appdirs) if (KVFS::Exists(dir)) VfsWalk::Walk(dir, 0, ow_visit, &fd);
    return fd.id[0] && ow_run(fd.id, path);
}

}  // namespace

bool OpenFile(const char* path) {
    if (path && OpenWith::url_ok(path)) return ow_default(OpenWith::mime_url(path), path);
    if (!kui_launch_path_ok(path)) return false;
    // a file on a mounted drive (/mnt/<name>) is served to programs, the kernel's own file
    // system does not see it: pick the program by the name
    if (OpenWith::starts(path, "/mnt/") && !KVFS::Exists(path)) {
        const char* by_name = OpenWith::mime_by_name(path);
        return by_name && ow_default(by_name, path);
    }
    if (!KVFS::Exists(path)) return false;
    KVFSStatInfo st;
    if (KVFS::StatInfo(path, &st, false) == KVFS_OK && (st.type == KVFS_DIR || st.type == KVFS_MOUNTPOINT)) {
        OpenArg("files", path);
        return true;
    }
    const char* mime = ow_mime(path);
    if (!mime) return false;
    SerialLogger::Log("[open] "); SerialLogger::Log(path); SerialLogger::Log(" is "); SerialLogger::Log(mime); SerialLogger::Log("\r\n");
    if (ow_default(mime, path)) return true;
    if (OpenWith::is_office(mime)) ow_note("Open", "No program for office documents yet. LibreOffice is in the Store.");
    else ow_note("Open", "No program opens this kind of file. Open With in Files can force one.");
    return true;
}

// "open with": one program, this time only
bool OpenIn(const char* short_name, const char* path) {
    if (!kui_launch_path_ok(path) || !KVFS::Exists(path)) return false;
    const char* id = OpenWith::eq(short_name, "editor") ? OW_EDITOR : OpenWith::eq(short_name, "media") ? OW_MEDIA :
                     OpenWith::eq(short_name, "video") ? OW_VIDEO : OpenWith::eq(short_name, "browser") ? OW_BROWSER :
                     OpenWith::eq(short_name, "files") ? OW_FILES : nullptr;
    return id && ow_run(id, path);
}

bool run_script_now(const char* path) {
    if (!kui_launch_script_ok(path) || !KVFS::Exists(path)) return false;
    char cmd[KUI_LAUNCH_ARG_MAX + 8];
    int p = 0;
    putstr(cmd, p, "kcl ");
    putstr(cmd, p, path);
    cmd[p] = 0;
    TerminalApp::OpenKernel();   // a .kcl script runs in the in-kernel terminal, ring 3 or not
    TerminalApp::EnqueueCommand(cmd);
    return true;
}

bool RunScript(const char* path) {
    if (!kui_launch_script_ok(path) || !KVFS::Exists(path)) return false;
    // Files in-kernel reaches this directly (no ring-3 launch request to gate
    // it), so the consent prompt belongs here too; no and closing mean no.
    if (!AdminGate::AuthorizeUser("run script", path)) return false;
    return run_script_now(path);
}

void RefreshDesktop() { Desktop::RefreshFiles(); }

const char* AppName(int i) { return i >= 0 && i < APP_N ? g_apps[i].name : nullptr; }
bool AppInfo(const char* name, const char** pack83, bool* linked) {
    int ai = app_index(name);
    if (ai < 0) return false;
    *pack83 = g_apps[ai].pack83;
    *linked = KAsset::Linked(g_apps[ai].elf, g_apps[ai].elf_end);
    return true;
}

void InstallApps() {
    if (g_installed) return;
    g_installed = true;
    KVFS::Mkdirs("/system/apps");
    char path[64];
    for (int i = 0; i < APP_N; i++) {
        int p = 0;
        putstr(path, p, "/system/apps/"); putstr(path, p, g_apps[i].name); path[p] = 0;
        if (!KAsset::Linked(g_apps[i].elf, g_apps[i].elf_end)) KSwap::AppBootRecover(g_apps[i].pack83);
        KAsset::Deliver(g_apps[i].pack83, g_apps[i].elf, g_apps[i].elf_end);
        publish(path, g_apps[i].pack83, g_apps[i].elf, g_apps[i].elf_end);
    }
    KVFS::Mkdirs("/system/share/fonts/kurono");
    publish_linked("/system/share/fonts/kurono/Inter-Regular.otf", _binary_inter_regular_otf_start, _binary_inter_regular_otf_end);
    publish_linked("/system/share/fonts/kurono/Inter-SemiBold.otf", _binary_inter_semibold_otf_start, _binary_inter_semibold_otf_end);
    publish_linked("/system/share/fonts/kurono/DejaVuSansMono.ttf", _binary_dejavu_mono_ttf_start, _binary_dejavu_mono_ttf_end);
    publish_linked("/system/share/fonts/kurono/RedHatDisplay-Black.otf", _binary_rhd_Black_otf_start, _binary_rhd_Black_otf_end);
    publish_linked("/system/share/fonts/kurono/RedHatDisplay-Bold.otf", _binary_rhd_Bold_otf_start, _binary_rhd_Bold_otf_end);
    EmojiKernel::PublishForRing3();
    KVFS::Mkdirs("/system/share/kurono");
    publish_linked("/system/share/kurono/modern_icons.bin", _binary_modern_icons_bin_start, _binary_modern_icons_bin_end);
    g_theme_fp = write_theme_file();
    SerialLogger::Log("[kui] ring-3 apps published under /system/apps\r\n");
}

// kurono.kui.open=owtest: sample files of several kinds on the desktop, then each opened by kind
static void ow_selftest() {
    static const uint8_t zip[] = { 80,75,3,4,20,0,0,0,8,0,144,186,152,93,58,2,207,145,33,0,0,0,224,0,0,0,10,0,0,0,114,101,97,100,109,101,46,116,120,116,43,201,200,44,86,72,203,204,73,85,72,78,204,77,85,200,47,45,81,200,79,83,72,84,168,202,44,224,42,25,6,114,0,80,75,3,4,20,0,0,0,8,0,144,186,152,93,55,143,194,5,18,0,0,0,16,0,0,0,15,0,0,0,112,104,111,116,111,115,47,110,111,116,101,46,116,120,116,203,204,43,206,76,73,85,72,84,72,203,207,73,73,45,226,2,0,80,75,1,2,20,3,20,0,0,0,8,0,144,186,152,93,58,2,207,145,33,0,0,0,224,0,0,0,10,0,0,0,0,0,0,0,0,0,0,0,128,1,0,0,0,0,114,101,97,100,109,101,46,116,120,116,80,75,1,2,20,3,20,0,0,0,8,0,144,186,152,93,55,143,194,5,18,0,0,0,16,0,0,0,15,0,0,0,0,0,0,0,0,0,0,0,128,1,73,0,0,0,112,104,111,116,111,115,47,110,111,116,101,46,116,120,116,80,75,5,6,0,0,0,0,2,0,2,0,117,0,0,0,136,0,0,0,0,0 };
    static const char pdf[] = "%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj\n2 0 obj<</Type/Pages/Kids[]/Count 0>>endobj\ntrailer<</Root 1 0 R>>\n%%EOF\n";
    static const char txt[] = "plain text with a picture's name\n";
    static uint32_t pix[64 * 64];
    for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) pix[y * 64 + x] = ((x / 8 + y / 8) & 1) ? 0xFFE0602Au : 0xFF2A70E0u;
    uint32_t cap = PngEncode::MaxSize(64, 64);
    uint8_t* png = (uint8_t*)KernelHeap::Alloc(cap);
    uint8_t* raw = (uint8_t*)KernelHeap::Alloc(PngEncode::RawSize(64, 64));
    uint32_t pn = (png && raw) ? PngEncode::Encode((const uint8_t*)pix, 64, 64, 64 * 4, 32, raw, png, cap) : 0;
    if (raw) KernelHeap::Free(raw);
    KVFS::Mkdirs("/home/user/Desktop");
    KVFS::WriteFile("/home/user/Desktop/paper.pdf", pdf, sizeof(pdf) - 1);
    KVFS::WriteFile("/home/user/Desktop/bundle.zip", zip, sizeof(zip));
    KVFS::WriteFile("/home/user/Desktop/notes.png.txt", txt, sizeof(txt) - 1);
    if (pn) KVFS::WriteFile("/home/user/Desktop/squares", png, pn);
    KVFS::WriteFile("/home/user/Desktop/blob.bin", "\0\1\2\3", 4);
    if (png) KernelHeap::Free(png);
    Desktop::RefreshFiles();
    const char* open[] = { "/home/user/Desktop/notes.png.txt", "/home/user/Desktop/squares", "/home/user/Desktop/bundle.zip",
                           "/home/user/Desktop/blob.bin" };
    for (const char* f : open) KuiKernel::OpenFile(f);
}

void Pump() {
    if (!g_installed) InstallApps();
    KSwap::GuiPump();   // window work a swap asks for
    SettingsService::Pump();
    PowerSaver::GuiTick();   // battery saver: frame cap + wallpaper pause, gui thread
    AlarmService::Tick();   // clock service: due alarms and timers, tones, the panel
    InstallerService::Pump();
    KuiLaunchServerInit();
    kui::PumpWindows();
    KuiLaunchPump();
    uint32_t now = Timer::GetRealMs();
    if (g_test_open[0]) {
        if (!g_test_at) g_test_at = now + 4000;
        else if ((int32_t)(now - g_test_at) >= 0) {
            // a comma list opens several apps from one boot, for the ui tests.
            char list[128];
            int n = 0;
            while (g_test_open[n] && n < (int)sizeof(list) - 1) { list[n] = g_test_open[n]; n++; }
            list[n] = 0;
            for (int i = 0; i < n; ) {
                while (list[i] == ',' || list[i] == ' ') i++;
                int s = i;
                while (list[i] && list[i] != ',' && list[i] != ' ') i++;
                if (i == s) { i++; continue; }
                if (OpenWith::starts(list + s, "owtest")) { ow_selftest(); continue; }
                char name[48];
                int k = 0;
                while (s + k < i && k < (int)sizeof(name) - 1) { name[k] = list[s + k]; k++; }
                name[k] = 0;
                SerialLogger::Log("[kui] test open "); SerialLogger::Log(name); SerialLogger::Log("\r\n");
                Open(name);
            }
            g_test_open[0] = 0;
        }
    }
    if (now - g_theme_check_ms >= 250u) {
        g_theme_check_ms = now;
        uint32_t fp = write_theme_file();
        if (fp != g_theme_fp) { g_theme_fp = fp; kui::ThemeChangedAll(); WaylandServer::NudgeApps(); }
    }
    for (int i = 0; i < APP_N && i < KUI_APP_MAX; i++) {
        if (!g_fallback[i]) continue;
        g_fallback[i] = 0;
        SerialLogger::Log("[kui] ring-3 start failed, opening the in-kernel ");
        SerialLogger::Log(g_apps[i].name); SerialLogger::Log("\r\n");
        char farg[KUI_LAUNCH_ARG_MAX];
        int fp = 0;
        while (g_fallback_arg[i][fp] && fp < KUI_LAUNCH_ARG_MAX - 1) { farg[fp] = g_fallback_arg[i][fp]; fp++; }
        farg[fp] = 0;
        g_fallback_arg[i][0] = 0;
        TaskMem::AppScope _tms(g_apps[i].taskmem_app);
        if (farg[0] && g_apps[i].launch_kernel_arg) g_apps[i].launch_kernel_arg(farg);
        else g_apps[i].launch_kernel();
    }
}

void KeyEvent(int key, bool pressed, bool shift, bool ctrl, bool alt) {
    (void)ctrl; (void)alt;
    kui::KeyToFocused(key, pressed, shift, key);
}

// force_new: start another instance even when one runs (ctrl+shift+n, the dock's "New Window",
// `kos term new`). cmd: a command line the new terminal runs first, staged like a path.
static bool launch_ring3_impl(const char* name, const char* arg, bool force_new = false, const char* first_cmd = nullptr) {
    int ai = app_index(name);
    if (ai < 0 || ai >= KUI_APP_MAX || !Ring3Wanted(name)) return false;
    if (!g_installed) InstallApps();
    if (ai == app_index("terminal"))
        TerminalApp::InstallCommandStubs();   // kurono's built-ins for its busybox shell
    char path[64];
    int p = 0;
    putstr(path, p, "/system/apps/"); putstr(path, p, name); path[p] = 0;
    if (!KVFS::Exists(path)) return false;
    bool has_arg = arg && arg[0];
    bool has_cmd = !has_arg && first_cmd && first_cmd[0];
    if (has_arg && !kui_launch_path_ok(arg)) return false;
    if (has_cmd && !kui_launch_cmd_ok(first_cmd)) return false;
    if (!has_arg && !force_new && !has_cmd) {
        // no argument: a second launch raises the running instance instead of starting another
        if (__atomic_load_n(&g_running[ai], __ATOMIC_ACQUIRE) > 0) { raise_running(g_apps[ai]); return true; }
        if (__atomic_load_n(&g_armed[ai], __ATOMIC_ACQUIRE) > 0) return true;
    }
    char cmd[96];
    p = 0;
    putstr(cmd, p, "kapp "); putstr(cmd, p, name);
    uint32_t token = 0;
    if (has_arg || has_cmd) {
        token = has_arg ? stage_arg(arg) : stage_arg(first_cmd, true);
        if (!token) return false;
        cmd[p++] = ' '; cmd[p++] = '@';
        putdec(cmd, p, token);
    }
    cmd[p] = 0;
    if (!r3_launch_cmd(cmd)) {   // every launcher busy: in-kernel
        if (token) unstage_arg(token);
        return false;
    }
    __atomic_add_fetch(&g_armed[ai], 1, __ATOMIC_ACQ_REL);
    return true;
}

bool LaunchRing3(const char* name) { return launch_ring3_impl(name, nullptr); }
bool LaunchRing3WithArg(const char* name, const char* arg) { return launch_ring3_impl(name, arg); }
bool LaunchRing3New(const char* name, const char* cmd) { return launch_ring3_impl(name, nullptr, true, cmd); }

// apps that may run several windows on request. each new terminal is its own process with its own
// pty and shell, so a crash or `exit` in one never takes the others along.
bool MultiInstance(const char* name) {
    int ai = app_index(name);
    return ai >= 0 && ai == app_index("terminal");
}

bool OpenNew(const char* name, const char* cmd) {
    int ai = app_index(name);
    if (ai < 0 || ai >= APP_N || !MultiInstance(name)) return false;
    if (cmd && cmd[0] && !kui_launch_cmd_ok(cmd)) return false;
    SerialLogger::Log("[kui] new instance "); SerialLogger::Log(name);
    if (cmd && cmd[0]) { SerialLogger::Log(" -e "); SerialLogger::Log(cmd); }
    SerialLogger::Log("\r\n");
    if (LaunchRing3New(name, cmd)) return true;
    // in-kernel fallback (sched=1, one cpu, every launcher busy): the kernel terminal opens a
    // fresh window per call already; its shell is the kernel's, so the command goes to that.
    TaskMem::AppScope _tms(g_apps[ai].taskmem_app);
    if (g_apps[ai].launch_kernel() < 0) return false;
    if (cmd && cmd[0]) TerminalApp::EnqueueCommand(cmd);
    return true;
}

}  // namespace KuiKernel

namespace kui {

namespace Launch {

bool App(const char* name, const char* arg) {
    if (!kui_launch_app_ok(name) || app_index(name) < 0) return false;
    if (arg && arg[0] && !kui_launch_path_ok(arg)) return false;
    KuiKernel::OpenArg(name, (arg && arg[0]) ? arg : nullptr);
    return true;
}

bool Open(const char* path) { return KuiKernel::OpenFile(path); }

bool RunScript(const char* path) { return KuiKernel::RunScript(path); }

bool RefreshDesktop() { KuiKernel::RefreshDesktop(); return true; }

bool AppNew(const char* name) {
    if (!kui_launch_app_ok(name) || app_index(name) < 0) return false;
    return KuiKernel::OpenNew(name, nullptr);
}

}  // namespace Launch

}  // namespace kui

// the ring-3 launch request server
// one fixed request per connection, validated here and again at dispatch. only registered app
// names and checked paths get through, so no ring-3 program can ask for a shell command.

namespace {

const int LREQ_N = 16;
struct LReq { uint32_t kind; char name[KUI_LAUNCH_NAME_MAX]; char arg[KUI_LAUNCH_ARG_MAX]; };
LReq g_lq[LREQ_N];
volatile int g_lq_head = 0, g_lq_tail = 0;
Spinlock g_lq_lock;
uint8_t g_lrx[UnixSocket::UNIX_SVC_SLOTS][sizeof(KuiLaunchMsg)];
int g_lrx_len[UnixSocket::UNIX_SVC_SLOTS];
bool g_linit = false;

void launch_reply(int sd, bool ok, const char* why) {
    KuiLaunchReply rp;
    rp.magic = KUI_LAUNCH_REPLY;
    rp.ok = ok ? 1 : 0;
    int i = 0;
    while (why && why[i] && i < (int)sizeof(rp.why) - 1) { rp.why[i] = why[i]; i++; }
    rp.why[i] = 0;
    UnixSocket::KernelInject(sd, &rp, (int)sizeof(rp));
}

void launch_handle(int sd, const KuiLaunchMsg& m) {
    bool ok = false;
    const char* why = "bad request";
    char name[KUI_LAUNCH_NAME_MAX];
    char arg[KUI_LAUNCH_ARG_MAX];
    name[0] = arg[0] = 0;
    int nl = 0;
    while (nl < KUI_LAUNCH_NAME_MAX - 1 && m.name[nl]) { name[nl] = m.name[nl]; nl++; }
    name[nl] = 0;
    int al = 0;
    while (al < KUI_LAUNCH_ARG_MAX - 1 && m.arg[al]) { arg[al] = m.arg[al]; al++; }
    arg[al] = 0;

    if (m.magic != KUI_LAUNCH_MAGIC) {
        why = "bad magic";
    } else if (m.kind == KUI_LAUNCH_APP) {
        if (!kui_launch_app_ok(name) || (app_index(name) < 0 && !OpenWith::starts(name, "openwith-"))) why = "unknown app";
        else if (arg[0] && !kui_launch_path_ok(arg)) why = "bad path";
        else ok = true;
    } else if (m.kind == KUI_LAUNCH_OPEN) {
        if (!kui_launch_path_ok(arg) && !OpenWith::url_ok(arg)) why = "bad path";
        else ok = true;
    } else if (m.kind == KUI_LAUNCH_KCL) {
        if (!kui_launch_script_ok(arg)) why = "bad script path";
        // a script handed to the shell runs code, so the requesting process
        // needs administrator approval like any other privileged action.
        else if (!AdminGate::Authorize("run script", arg)) why = "approval denied";
        else ok = true;
    } else if (m.kind == KUI_LAUNCH_REFRESH) {
        ok = true;
    } else if (m.kind == KUI_LAUNCH_APP_NEW) {
        // a registered app that allows several windows, and nothing else: no path, no command
        if (!kui_launch_app_ok(name) || app_index(name) < 0) why = "unknown app";
        else if (!KuiKernel::MultiInstance(name)) why = "one window only";
        else if (arg[0]) why = "no argument allowed";
        else ok = true;
    } else {
        why = "bad kind";
    }

    if (ok) {
        SpinLockGuard g(g_lq_lock);
        int next = (g_lq_head + 1) % LREQ_N;
        if (next == g_lq_tail) {
            ok = false; why = "busy";
        } else {
            LReq& r = g_lq[g_lq_head];
            r.kind = m.kind;
            int i = 0;
            while (name[i] && i < KUI_LAUNCH_NAME_MAX - 1) { r.name[i] = name[i]; i++; }
            r.name[i] = 0;
            i = 0;
            while (arg[i] && i < KUI_LAUNCH_ARG_MAX - 1) { r.arg[i] = arg[i]; i++; }
            r.arg[i] = 0;
            g_lq_head = next;
        }
    }
    launch_reply(sd, ok, ok ? "queued" : why);
}

// connections the service accepted, so Pump can close the ones whose client hung up:
// nothing else ever closed them, one leaked socket (and its 64 kb ring) per request
// connection until new sds passed UNIX_SVC_SLOTS and every request was dropped.
volatile uint8_t g_llive[UnixSocket::UNIX_SVC_SLOTS];

void launch_on_connect(int server_sd, int new_sd, void* user) {
    (void)server_sd; (void)user;
    if (new_sd >= 0 && new_sd < UnixSocket::UNIX_SVC_SLOTS) { g_lrx_len[new_sd] = 0; g_llive[new_sd] = 1; }
}

void launch_on_data(int sd, const uint8_t* data, int len, void* user) {
    (void)user;
    if (sd < 0 || sd >= UnixSocket::UNIX_SVC_SLOTS || !data || len <= 0) return;
    int have = g_lrx_len[sd];
    if (have < 0 || have > (int)sizeof(KuiLaunchMsg)) have = 0;
    for (int i = 0; i < len && have < (int)sizeof(KuiLaunchMsg); i++) g_lrx[sd][have++] = data[i];
    while (have >= (int)sizeof(KuiLaunchMsg)) {
        KuiLaunchMsg m;
        for (int i = 0; i < (int)sizeof(KuiLaunchMsg); i++) ((uint8_t*)&m)[i] = g_lrx[sd][i];
        launch_handle(sd, m);
        int rem = have - (int)sizeof(KuiLaunchMsg);
        for (int i = 0; i < rem; i++) g_lrx[sd][i] = g_lrx[sd][i + (int)sizeof(KuiLaunchMsg)];
        have = rem;
    }
    g_lrx_len[sd] = have;
}

void KuiLaunchPump() {
    for (int sd = 0; sd < UnixSocket::UNIX_SVC_SLOTS; sd++) {
        if (!g_llive[sd] || !UnixSocket::PeerClosed(sd)) continue;
        g_llive[sd] = 0;
        g_lrx_len[sd] = 0;
        UnixSocket::Close(sd);
    }
    for (;;) {
        LReq r;
        {
            SpinLockGuard g(g_lq_lock);
            if (g_lq_tail == g_lq_head) break;
            r = g_lq[g_lq_tail];
            g_lq_tail = (g_lq_tail + 1) % LREQ_N;
        }
        if (r.kind == KUI_LAUNCH_APP) {
            SerialLogger::Log("[kui] launch request "); SerialLogger::Log(r.name);
            if (r.arg[0]) { SerialLogger::Log(" "); SerialLogger::Log(r.arg); }
            SerialLogger::Log("\r\n");
            KuiKernel::OpenArg(r.name, r.arg[0] ? r.arg : nullptr);
        } else if (r.kind == KUI_LAUNCH_OPEN) {
            SerialLogger::Log("[kui] open request "); SerialLogger::Log(r.arg); SerialLogger::Log("\r\n");
            KuiKernel::OpenFile(r.arg);
        } else if (r.kind == KUI_LAUNCH_KCL) {
            SerialLogger::Log("[kui] run script "); SerialLogger::Log(r.arg); SerialLogger::Log("\r\n");
            KuiKernel::run_script_now(r.arg);
        } else if (r.kind == KUI_LAUNCH_REFRESH) {
            SerialLogger::Log("[kui] desktop refresh request\r\n");
            KuiKernel::RefreshDesktop();
        } else if (r.kind == KUI_LAUNCH_APP_NEW) {
            SerialLogger::Log("[kui] new window request "); SerialLogger::Log(r.name); SerialLogger::Log("\r\n");
            KuiKernel::OpenNew(r.name, nullptr);
        }
    }
}

void KuiLaunchServerInit() {
    if (g_linit) return;
    g_linit = true;
    KVFS::Mkdirs("/system/run/user/1000");
    int sd = UnixSocket::Create(UnixSocket::UNIX_SOCK_STREAM);
    if (sd < 0) return;
    if (UnixSocket::Bind(sd, KUI_LAUNCH_PATH) < 0) { UnixSocket::Close(sd); return; }
    UnixSocket::Listen(sd, 8);
    UnixSocket::RegisterServer(sd, launch_on_connect, launch_on_data, nullptr);
    SerialLogger::Log("[kui] launch requests on " KUI_LAUNCH_PATH "\r\n");
}

}  // namespace

static int k_append(char* out, int p, int mx, const char* s) {
    while (s && *s && p < mx - 1) out[p++] = *s++;
    if (p < mx) out[p] = 0;
    return p;
}

int ShellBuiltins::cmd_kapp(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2 || !argv[1]) return k_append(out, 0, mx, "usage: kapp <name> [args]   (ring-3 kui apps in /system/apps)\n");
    const char* name = argv[1];
    for (int i = 0; name[i]; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') || i > 40)
            return k_append(out, 0, mx, "kapp: bad app name\n");
    }
    // the shell reuses its command buffer for later commands: keep our own copy, or the exit log
    // names whichever app ran last.
    char appname[48];
    int an = 0;
    while (name[an] && an < (int)sizeof(appname) - 1) { appname[an] = name[an]; an++; }
    appname[an] = 0;
    name = appname;

    // an optional "@token" argument carries a staged path from the desktop launcher, so a file
    // name with spaces or quotes is passed as argv[1] and never parsed by the shell.
    uint32_t token = 0;
    bool has_token = false;
    if (argc >= 3 && argv[2] && argv[2][0] == '@') {
        const char* t = argv[2] + 1;
        if (*t) {
            has_token = true;
            while (*t) {
                if (*t < '0' || *t > '9') { has_token = false; break; }
                token = token * 10u + (uint32_t)(*t - '0');
                t++;
            }
        }
    }
    char launch_arg[KUI_LAUNCH_ARG_MAX];
    launch_arg[0] = 0;
    bool arg_is_cmd = false;
    if (has_token) take_staged_arg(token, launch_arg, (int)sizeof(launch_arg), &arg_is_cmd);

    KuiKernel::InstallApps();
    int ai = app_index(name);
    char path[64];
    int p = 0;
    putstr(path, p, "/system/apps/"); putstr(path, p, name); path[p] = 0;
    if (!KVFS::Exists(path)) {
        if (ai >= 0 && ai < KUI_APP_MAX) launch_failed(ai, launch_arg);
        p = k_append(out, 0, mx, "kapp: ");
        p = k_append(out, p, mx, path);
        return k_append(out, p, mx, " is not in this build\n");
    }
    if (!Userspace::IsReady()) Userspace::Init();
    char swapped[96];
    const char* image = KSwap::AppPath(name, swapped, sizeof(swapped)) ? swapped : path;
    Process* proc = ElfLoader::LoadELF64FromVFS(image, name);
    if (!proc) {
        if (ai >= 0 && ai < KUI_APP_MAX) {
            if (KSwap::AppLaunchFailed(name)) {
                if (__atomic_load_n(&g_armed[ai], __ATOMIC_ACQUIRE) > 0) __atomic_sub_fetch(&g_armed[ai], 1, __ATOMIC_ACQ_REL);
            } else launch_failed(ai, launch_arg);
        }
        return k_append(out, 0, mx, "kapp: failed to load the binary\n");
    }
    if (ai >= 0 && ai < KUI_APP_MAX) launch_started(ai);
    // a pending open-with path wins; otherwise extra words after the app name go to the program.
    const char* av[6];
    int ac = 0;
    av[ac++] = name;
    if (launch_arg[0] && arg_is_cmd) { av[ac++] = "-e"; av[ac++] = launch_arg; }   // a new terminal's first command
    else if (launch_arg[0]) av[ac++] = launch_arg;
    else for (int i = 2; i < argc && ac < 5; i++) av[ac++] = argv[i] ? argv[i] : "";
    av[ac] = nullptr;
    // the real rate for the [feel] line: wl_output says 60 to every client
    static char hz_env[16] = "KUI_HZ=";
    int hn = 7; { char t[8]; int k = 0; uint32_t v = FramePacer::CurrentHz(); do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 6); while (k) hz_env[hn++] = t[--k]; hz_env[hn] = 0; }
    // what a swap needs: the app's name for its save/close files, and a saved state to take up
    char swap_env[64], state_env[128], state_file[112];
    int sp = 0;
    putstr(swap_env, sp, "KUI_SWAP="); putstr(swap_env, sp, name); swap_env[sp] = 0;
    const char* state_var = nullptr;
    if (KSwap::AppStatePath(name, state_file, sizeof(state_file))) {
        sp = 0; putstr(state_env, sp, "KUI_STATE="); putstr(state_env, sp, state_file); state_env[sp] = 0;
        state_var = state_env;
    }
    const char* envp[] = { "PATH=/system/bin:/usr/bin", "HOME=/home/user",
                           "XDG_RUNTIME_DIR=/system/run/user/1000", "WAYLAND_DISPLAY=wayland-0",
                           "KUI_THEME=/system/run/kui/theme", KuiKernel::g_video_legacy ? "KUI_VPLAY=0" : "KUI_VPLAY=1",
                           KuiKernel::g_flags_env, hz_env, swap_env, state_var, nullptr };
    KSwap::AppStarted(name, proc->pid);
    uint32_t swap_pid = proc->pid;
    LinuxSyscall::ClearConsoleOutput();
    SerialLogger::Log("[kui] ring-3 "); SerialLogger::Log(name); SerialLogger::Log(" start\r\n");
    // sched=2 uses its detached launchers; the default scheduler has no user
    // dispatch, so pin the app to an ap and let the thread gate run it there.
    int rc;
    if (!Scheduler::DetachedLaunch() && Userspace::CanSpawnDetached()) {
        // default scheduler: start the app on an ap and wait here. the same
        // wait/reap loop RunDetached uses, via the public detached api.
        DetachedHandle h;
        int sr = Userspace::SpawnDetached(proc, av, envp, 1000, 1000, &h);
        if (sr < 0) {
            rc = sr;
        } else {
            while (Userspace::DetachedAlive(h)) Scheduler::SleepMs(5);
            rc = Userspace::ReapDetached(h);
        }
    } else {
        rc = Userspace::RunProcessWithArgs(proc, av, envp, 1000, 1000);   // kui apps run as the user
        // this launcher's cpu still counts a session (seen at the 7th app in a row): the program
        // never started, so start it detached instead of opening the in-kernel app
        DetachedHandle h;
        if (rc == -2 && Userspace::CanSpawnDetached() && Userspace::SpawnDetached(proc, av, envp, 1000, 1000, &h) >= 0) {
            while (Userspace::DetachedAlive(h)) Scheduler::SleepMs(5);
            rc = Userspace::ReapDetached(h);
        }
    }
    Scheduler::DestroyProcess(proc);
    KSwap::AppExited(swap_pid, rc);
    if (ai >= 0 && ai < KUI_APP_MAX) {
        launch_exited(ai);
        // -2: this cpu already runs a ring-3 session (the old scheduler mode while firefox is up)
        if (rc == -2 || rc == -3) {
            int fi = 0;
            while (launch_arg[fi] && fi < KUI_LAUNCH_ARG_MAX - 1) { g_fallback_arg[ai][fi] = launch_arg[fi]; fi++; }
            g_fallback_arg[ai][fi] = 0;
            g_fallback[ai] = 1;
        }
    }
    p = LinuxSyscall::ReadConsoleOutput(out, mx - 1);
    if (p < 0) p = 0;
    out[p] = 0;
    SerialLogger::Log("[kui] ring-3 "); SerialLogger::Log(name); SerialLogger::Log(" exited ");
    SerialLogger::LogDec(rc); SerialLogger::Log("\r\n");
    p = k_append(out, p, mx, "[");
    p = k_append(out, p, mx, name);
    p = k_append(out, p, mx, rc == -2 ? " not started: a ring-3 session is active, opened in-kernel]\n" : " exited]\n");
    return p;
}

// end of file.

// the shell and other kernel processes ask the desktop to open something
bool KuiLaunchQueueOpen(const char* path) {
    if (!kui_launch_path_ok(path) && !OpenWith::url_ok(path)) return false;
    SpinLockGuard g(g_lq_lock);
    int next = (g_lq_head + 1) % LREQ_N;
    if (next == g_lq_tail) return false;
    LReq& r = g_lq[g_lq_head];
    r.kind = KUI_LAUNCH_OPEN;
    r.name[0] = 0;
    int i = 0;
    while (path[i] && i < KUI_LAUNCH_ARG_MAX - 1) { r.arg[i] = path[i]; i++; }
    r.arg[i] = 0;
    g_lq_head = next;
    return true;
}
