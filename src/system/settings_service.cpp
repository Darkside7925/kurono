// settings_service.cpp: the kernel side of the ring-3 Settings app. one unix socket,
// a validated key/value store over ui.conf, read-only system info for the pages, and
// queued live actions applied on the gui thread. privileged actions call AdminGate.
#include "sysupdate.h"
#include "key_layouts.h"   // KEY_LAYOUT_IDS
#include "settings_service.h"
#include "../ui/theme.h"
#include "display_change.h"      // screens: apply, keep, go back
#include "../net/ipv6.h"
#include "../net/sntp.h"   // the Date & time switch
#include "../drivers/diskguard.h"   // Settings > Storage: the disk write guard
#include "../ui/live_wallpaper.h"   // live wallpaper actions + info
#include "settings_proto.h"
#include "ui_config.h"
#include "../net/unix_socket.h"
#include "../net/network.h"
#include "../net/dhcp.h"
#include "../drivers/e1000.h"
#include "../fs/kvfs.h"
#include "../fs/persist.h"
#include "../security/admin.h"
#include "../security/ken.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../kernel/kmemx.h"
#include "../kernel/time.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "kos.h"                  // cmdline: log the info table size on fill boots
#include "../drivers/graphics.h"
#include "../drivers/display_mgr.h"
#include "../drivers/outputs.h"
#include "../drivers/cpu_detect.h"
#include "../drivers/gpu_probe.h"
#include "../drivers/intel_gpu.h"
#include "../drivers/nvidia_gpu.h"
#include "../drivers/amd_gpu.h"
#include "../drivers/audio.h"
#include "audio_devices.h"
#include "kernel_slots.h"
#include "battery.h"
#include "battery_history.h"   // bat.hist.*
#include "power_saver.h"       // bat.saver*/bat.crit*
#include "recovery_restart.h"
#include "../drivers/audio_server.h"
#include "../drivers/audio_mixer.h"
#include "../drivers/audio_apps.h"
#include "../drivers/hda.h"
#include "../drivers/blockdev.h"
#include "../drivers/usb.h"
#include "../drivers/disklog.h"
#include "linux_get.h"               // settings > linux download
#include "gfx_pack.h"                // settings > system graphics pack
#include "../drivers/keyboard.h"
#include "../drivers/intel_modeset.h"
#include "../hal/cpufreq.h"
#include "../ui/desktop.h"
#include "../ui/window_manager.h"
#include "../ui/style.h"
#include "../ui/frame_pacer.h"
#include "../ui/ui_elements.h"
#include "../system/user_mgmt.h"
#include "../system/system_update.h"
#include "../linux/kls.h"
#include "../linux/linux_kernel.h"
#include "../linux/linux_syscall.h"   // preload/trace identity for the Settings check
#include "../linux/linux_drivers.h"
#include "../packages/pkgmgr.h"
#include "kpkg_daemon.h"          // settings > apps: every package job goes to the worker
#include "../virt/vm_host.h"
#include "../virt/ownlinux.h"   // my linux
#include "../system/kbackup.h"   // bk.* actions and info
#include "../linux/video_dev.h"   // camera privacy master switch
#include "../linux/mic_privacy.h"   // microphone privacy master switch
#include "../linux/privacy.h"
#include "../apps/settings_mod_storage.h"   // data volume, boot partition, guest disks
#include "grub_entry.h"          // grub.write: add Kurono to a Linux GRUB
#include "hw_trial.h"             // hardware start guard
#include "../kernel/kld_bt.h"      // Settings > Bluetooth
#include "kdriver.h"   // kos driver / Settings > Devices restart
#include "../virt/vmm.h"
#include "../virt/hypervisor.h"
#include "../apps/alpine_term.h"
#include "../proc/spinlock.h"
#include "../proc/scheduler.h"
#include "../ui/night_light.h"   // nightlight.* actions
#include "../ui/magnifier.h"      // mag.* screen zoom
#include "../ui/notification.h"   // nt.* do not disturb + history
#include "search_index.h"         // search.* info/actions
#include "osd.h"                  // osd.enabled/osd.position + osd.show
#include "../ui/workspaces.h"   // ws.* virtual desktops
#include "alarm_service.h"        // clock.* actions, applied synchronously (clock-ds)

namespace {

// small string helpers
int s_len(const char* s) { int n = 0; if (s) while (s[n]) n++; return n; }
bool s_eq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
bool s_prefix(const char* s, const char* p) {
    if (!s || !p) return false;
    while (*p) { if (*s != *p) return false; s++; p++; }
    return true;
}
bool s_contains(const char* s, const char* p) {
    if (!s || !p || !*p) return false;
    for (; *s; s++) {
        const char* a = s; const char* b = p;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return true;
    }
    return false;
}
void s_copy(char* d, const char* s, int mx) {
    int i = 0;
    if (s) while (s[i] && i < mx - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}
void s_append(char* d, const char* s, int mx) {
    int i = 0;
    while (i < mx - 1 && d[i]) i++;
    if (s) while (*s && i < mx - 1) d[i++] = *s++;
    d[i] = 0;
}
void s_num(char* d, int mx, long long v) {
    char t[24]; int n = 0;
    bool neg = v < 0;
    unsigned long long u = neg ? (unsigned long long)(-v) : (unsigned long long)v;
    if (!u) t[n++] = '0';
    while (u && n < 23) { t[n++] = (char)('0' + (u % 10)); u /= 10; }
    int i = 0;
    if (neg && i < mx - 1) d[i++] = '-';
    while (n > 0 && i < mx - 1) d[i++] = t[--n];
    d[i] = 0;
}

// the two tables sent to ring 3
struct Table { uint32_t count; KssEntry entries[KSS_INFO_MAX]; };
Table g_cfg_all;
Table g_info_all;
Table g_mixer_all;   // fresh audio.app.* rows for the ~20 Hz ring-3 meters (mixer)
char g_bk_why[160];                  // why the last backup job could not start
static char g_grub_why[200];         // the GRUB entry action's reason
static char g_own_action_msg[160];    // the last My Linux action's answer
static volatile int g_grub_result = -1;   // -1 not tried, 0 failed, 1 written
uint32_t g_bk_planopt = KBackup::F_RESTORE_DEFAULT;   // the restore options the plan is built for
KssTable g_wire;

void tbl_clear(Table* t) { t->count = 0; }
void tbl_add(Table* t, const char* k, const char* v) {
    if (t->count >= KSS_INFO_MAX) {
        // never silently lose a page's keys again: say it once per boot.
        static bool warned = false;
        if (!warned) {
            warned = true;
            SerialLogger::Log("[settings] info table full (KSS_INFO_MAX=");
            SerialLogger::LogDec(KSS_INFO_MAX);
            SerialLogger::Log("), dropping key ");
            SerialLogger::Log(k ? k : "?");
            SerialLogger::Log("\r\n");
        }
        return;
    }
    KssEntry* e = &t->entries[t->count++];
    s_copy(e->key, k, KSS_KEY_MAX);
    s_copy(e->val, v, KSS_VAL_MAX);
}
void tbl_int(Table* t, const char* k, long long v) {
    char b[KSS_VAL_MAX]; s_num(b, sizeof(b), v); tbl_add(t, k, b);
}
void tbl_key_int(Table* t, const char* prefix, int i, const char* suffix, long long v) {
    char k[KSS_KEY_MAX];
    s_copy(k, prefix, KSS_KEY_MAX);
    char nb[8]; s_num(nb, sizeof(nb), i);
    s_append(k, nb, KSS_KEY_MAX);
    s_append(k, suffix, KSS_KEY_MAX);
    tbl_int(t, k, v);
}
void tbl_key_str(Table* t, const char* prefix, int i, const char* suffix, const char* v) {
    char k[KSS_KEY_MAX];
    s_copy(k, prefix, KSS_KEY_MAX);
    char nb[8]; s_num(nb, sizeof(nb), i);
    s_append(k, nb, KSS_KEY_MAX);
    s_append(k, suffix, KSS_KEY_MAX);
    tbl_add(t, k, v ? v : "");
}

// one nt.h.N field: '|' and control characters inside a text become '/'. The
// row is app|icon|time|seen|held|title|body and must fit KSS_VAL_MAX (128).
void hist_field(char* d, int cap, const char* s) {
    int i = 0;
    if (s) {
        for (; s[i] && i < cap - 1; i++) {
            unsigned char c = (unsigned char)s[i];
            d[i] = (c == '|' || c < 0x20 || c == 0x7f) ? '/' : (char)c;
        }
    }
    d[i] = 0;
}

// fresh per-app mixer rows for KSS_GET_MIXER: never cached, so the ring-3
// meters can poll ~20 Hz. Capped at 25 rows (1 + 5*25 = 126 <= KSS_ENTRY_MAX,
// one wire chunk). (mixer)
void build_mixer() {
    tbl_clear(&g_mixer_all);
    int n = AudioApps::Count();
    if (n > 24) n = 24;   // one row is the microphone's level
    tbl_int(&g_mixer_all, "audio.app.count", n);
    for (int i = 0; i < n; i++) {
        char nm[32]; int vol = 100, peak = 0; bool muted = false, playing = false;
        if (!AudioApps::Info(i, nm, (int)sizeof(nm), &vol, &muted, &peak, &playing)) continue;
        tbl_key_str(&g_mixer_all, "audio.app.", i, ".name", nm);
        tbl_key_int(&g_mixer_all, "audio.app.", i, ".vol", vol);
        tbl_key_int(&g_mixer_all, "audio.app.", i, ".muted", muted ? 1 : 0);
        tbl_key_int(&g_mixer_all, "audio.app.", i, ".peak", peak);
        tbl_key_int(&g_mixer_all, "audio.app.", i, ".playing", playing ? 1 : 0);
    }
}
void build_cfg() {
    tbl_clear(&g_cfg_all);
    static char buf[8192];
    int n = KVFS::ReadFile(UIConfig::Path(), buf, (int)sizeof(buf) - 1);
    if (n <= 0) return;
    buf[n] = 0;
    int i = 0;
    while (i < n) {
        int e = i;
        while (e < n && buf[e] != '\n') e++;
        char line[136];
        int ln = 0;
        while (i < e && ln < (int)sizeof(line) - 1) line[ln++] = buf[i++];
        line[ln] = 0;
        i = e + 1;
        int p = 0;
        while (line[p] == ' ' || line[p] == '\t' || line[p] == '\r') p++;
        if (!line[p] || line[p] == '#') continue;
        char key[KSS_KEY_MAX];
        int ki = 0;
        while (line[p] && line[p] != '=' && line[p] != ' ' && line[p] != '\t' && ki < KSS_KEY_MAX - 1)
            key[ki++] = line[p++];
        key[ki] = 0;
        while (line[p] == ' ' || line[p] == '\t') p++;
        if (!ki || line[p] != '=') continue;
        p++;
        while (line[p] == ' ' || line[p] == '\t') p++;
        char val[KSS_VAL_MAX];
        int vi = 0;
        while (line[p] && line[p] != '#' && vi < KSS_VAL_MAX - 1) val[vi++] = line[p++];
        while (vi > 0 && (val[vi - 1] == ' ' || val[vi - 1] == '\t' || val[vi - 1] == '\r')) vi--;
        val[vi] = 0;
        if (vi) tbl_add(&g_cfg_all, key, val);
    }
}

// validation
enum ValType { V_INT, V_BOOL, V_COLOR, V_ENUM, V_TEXT };

struct KeyRule { const char* key; ValType type; int lo, hi; const char* allowed; };

const KeyRule kRules[] = {
    { "display.night_from",       V_INT,   0, 1439, nullptr },
    { "display.night_to",         V_INT,   0, 1439, nullptr },
    { "ui.appearance",            V_ENUM,  0, 0, "light,dark,auto" },
    { "ui.theme",                 V_ENUM,  0, 0, "kurono,ink,press,still,signal,sorbet,observatory" },
    { "theme.accent_custom",      V_INT,   0, 1, nullptr },
    { "ui.style",                 V_ENUM,  0, 0, "modern,classic" },
    { "ui.icons",                 V_ENUM,  0, 0, "colorful,minimal" },
    { "theme.accent",             V_COLOR, 0, 0, nullptr },
    { "display.ui_scale",         V_INT, 100, 200, nullptr },
    { "display.brightness",       V_INT,   0, 100, nullptr },
    { "display.vsync",            V_BOOL,  0, 1, nullptr },
    { "display.refresh_mode",     V_INT,   0, 360, nullptr },
    { "display.refresh_hz",       V_INT,  24, 360, nullptr },
    { "display.adaptive_sync",    V_BOOL,  0, 1, nullptr },
    { "desktop.wallpaper_index",  V_INT,   0, 255, nullptr },
    { "desktop.bg",               V_COLOR, 0, 0, nullptr },
    { "desktop.icon_size",        V_INT,  32, 96, nullptr },
    { "ws.count",                 V_INT,   1, 9, nullptr },   // virtual desktops
    { "ws.alttab_all",            V_BOOL,  0, 1, nullptr },
    { "ws.anim",                  V_BOOL,  0, 1, nullptr },
    { "compositor.window_animations",  V_BOOL, 0, 1, nullptr },
    { "compositor.animation_speed_ms", V_INT, 60, 400, nullptr },
    { "compositor.shadow_enabled",     V_BOOL, 0, 1, nullptr },
    { "compositor.shadow_during_drag", V_BOOL, 0, 1, nullptr },
    { "compositor.reduced_motion",     V_BOOL, 0, 1, nullptr },
    { "taskbar.position",         V_ENUM,  0, 0, "bottom,top" },
    { "taskbar.height",           V_INT,  32, 72, nullptr },
    { "taskbar.bg",               V_COLOR, 0, 0, nullptr },
    { "taskbar.start_btn_bg",     V_COLOR, 0, 0, nullptr },
    { "taskbar.start_btn_hover",  V_COLOR, 0, 0, nullptr },
    { "search.index_files",       V_BOOL,  0, 1, nullptr },   // Settings > Search
    { "search.exclude",           V_TEXT,  0, 0, nullptr },
    { "search.max_files",         V_INT, 1000, 50000, nullptr },
    { "a11y.high_contrast",       V_BOOL,  0, 1, nullptr },
    { "a11y.sticky_keys",         V_BOOL,  0, 1, nullptr },
    { "a11y.slow_keys",           V_BOOL,  0, 1, nullptr },
    { "a11y.bounce_keys",         V_BOOL,  0, 1, nullptr },
    { "a11y.screen_reader",       V_BOOL,  0, 1, nullptr },
    { "a11y.color_filter",        V_INT,   0, 4, nullptr },
    // the touchpad driver switch and tap to click
    { "input.touchpad_driver",    V_BOOL,  0, 1, nullptr },
    { "input.tap_click",          V_BOOL,  0, 1, nullptr },
    { "input.tap_guard",          V_BOOL,  0, 1, nullptr },
    // the touchpad (kld_touch.cpp), applied at once
    { "input.tap_drag",           V_BOOL,  0, 1, nullptr },
    { "input.drag_lock",          V_BOOL,  0, 1, nullptr },
    { "input.tap_timeout_ms",     V_INT, 100, 400, nullptr },
    { "input.pointer_speed",      V_INT, -100, 100, nullptr },
    { "input.accel_profile",      V_ENUM,  0, 0, "adaptive,flat" },
    { "input.click_method",       V_ENUM,  0, 0, "fingers,corner,areas" },
    { "input.natural_scroll",     V_BOOL,  0, 1, nullptr },
    { "input.scroll_speed",       V_INT,  25, 300, nullptr },
    { "input.scroll_lock",        V_BOOL,  0, 1, nullptr },
    { "input.kinetic_scroll",     V_BOOL,  0, 1, nullptr },
    { "input.gestures",           V_BOOL,  0, 1, nullptr },
    { "input.app_gestures",       V_BOOL,  0, 1, nullptr },
    { "input.disable_while_typing", V_BOOL, 0, 1, nullptr },
    { "input.palm_edge_mm",       V_INT,   0, 20, nullptr },
    { "input.palm_size_mm",       V_INT,   8, 60, nullptr },
    { "input.jitter_filter",      V_INT,   0, 50, nullptr },
    { "input.pad_off_with_mouse", V_BOOL,  0, 1, nullptr },
    { "mag.on",                   V_BOOL,  0, 1, nullptr },   // magnifier
    { "mag.zoom",                 V_INT, 100, 1600, nullptr },
    { "mag.mode",                 V_INT,   0, 2, nullptr },
    { "mag.lens",                 V_BOOL,  0, 1, nullptr },
    { "mag.lens_size",            V_INT,  20, 90, nullptr },
    { "mag.smooth",               V_BOOL,  0, 1, nullptr },
    { "mag.invert",               V_BOOL,  0, 1, nullptr },
    { "kbd.layout",               V_ENUM,  0, 0, KEY_LAYOUT_IDS },
    { "osd.enabled",              V_BOOL,  0, 1, nullptr },
    { "osd.position",             V_ENUM,  0, 0, "bottom,top" },
    { "locale.region",            V_ENUM,  0, 0, "us,gb,de,fr,es,it,jp,ca,au" },
    { "clock.24h",                V_BOOL,  0, 1, nullptr },
    // the real zone the clock follows. an old ui.conf only has clock.tz_minutes
    // + clock.dst; both stay and still work as a manual offset.
    { "clock.tz",                 V_TEXT,  0, 0, nullptr },
    { "locale.datefmt",           V_INT,   0, 2, nullptr },
    { "locale.weekstart",         V_INT,   0, 1, nullptr },
    { "audio.master_volume",      V_INT,   0, 100, nullptr },
    { "audio.muted",              V_BOOL,  0, 1, nullptr },
    { "clipboard.history",        V_BOOL,  0, 1, nullptr },
    { "power.plan",               V_INT,   0, 2, nullptr },
    { "power.off_ac",             V_INT,   0, 240, nullptr },   // screen_power
    { "power.off_battery",        V_INT,   0, 240, nullptr },
    { "power.off_lock",           V_BOOL,  0, 1, nullptr },
    { "power.lid",                V_INT,   0, 3, nullptr },
    { "power.button",             V_INT,   0, 2, nullptr },
    { "net.wifi_enabled",         V_BOOL,  0, 1, nullptr },
    { "system.linux_enabled",     V_BOOL,  0, 1, nullptr },
    { "kmemx.pool_pct",           V_INT,  10, 40, nullptr },
    { "kmemx.threshold",          V_INT,   4, 16, nullptr },
    { "linux.enabled",            V_BOOL,  0, 1, nullptr },
    { "linux.autostart",          V_BOOL,  0, 1, nullptr },
    { "linux.distro",             V_ENUM,  0, 0, "alpine,debian,mylinux" },
    { "linux.own.write",          V_BOOL,  0, 1, nullptr },   // my linux write-through
    { "linux.ram_mb",             V_INT,   0, 49152, nullptr },   // 0 = as much as needed
    { "linux.cpus",               V_INT,   0, 32, nullptr },      // the same
};

const KeyRule* rule_for(const char* key) {
    for (unsigned i = 0; i < sizeof(kRules) / sizeof(kRules[0]); i++)
        if (s_eq(kRules[i].key, key)) return &kRules[i];
    if (s_prefix(key, "display.out") && key[11] >= '0' && key[11] <= '9') {
        static KeyRule out = { "", V_TEXT, 0, 0, nullptr };
        out.key = key;
        return &out;
    }
    if (s_prefix(key, "linux.dock") && key[10] >= '0' && key[10] <= '7') {
        static KeyRule dock = { "", V_TEXT, 0, 0, nullptr };
        dock.key = key;
        return &dock;
    }
    return nullptr;
}

int parse_int(const char* s, bool* ok) {
    int i = 0, sign = 1, v = 0;
    if (!s || !s[0]) { *ok = false; return 0; }
    if (s[0] == '-') { sign = -1; i = 1; }
    if (!s[i]) { *ok = false; return 0; }
    while (s[i] >= '0' && s[i] <= '9') v = v * 10 + (s[i++] - '0');
    *ok = s[i] == 0;
    return v * sign;
}

bool validate(const KeyRule* r, const char* val) {
    if (!r || !val) return false;
    if (s_len(val) >= KSS_VAL_MAX) return false;
    switch (r->type) {
    case V_INT: {
        bool ok = false;
        int v = parse_int(val, &ok);
        return ok && v >= r->lo && v <= r->hi;
    }
    case V_BOOL:
        return s_eq(val, "0") || s_eq(val, "1") || s_eq(val, "true") || s_eq(val, "false");
    case V_COLOR: {
        if (!(val[0] == '0' && (val[1] == 'x' || val[1] == 'X'))) return false;
        int n = 0;
        for (int i = 2; val[i]; i++) {
            char c = val[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
            n++;
        }
        return n >= 1 && n <= 8;
    }
    case V_ENUM: {
        const char* a = r->allowed;
        while (a && *a) {
            const char* e = a;
            while (*e && *e != ',') e++;
            int n = (int)(e - a);
            int k = 0;
            while (k < n && val[k] && val[k] == a[k]) k++;
            if (k == n && !val[k]) return true;
            a = *e ? e + 1 : e;
        }
        return false;
    }
    case V_TEXT:
    default:
        for (int i = 0; val[i]; i++) {
            unsigned char c = (unsigned char)val[i];
            if (c < 0x20 || c == 0x7f) return false;
        }
        return true;
    }
}

// action queue, applied on the gui thread
const int ACT_N = 12;
KssReq g_act[ACT_N];
volatile int g_act_head = 0, g_act_tail = 0;
Spinlock g_lock;

void queue_action(const KssReq& r) {
    SpinLockGuard g(g_lock);
    int next = (g_act_head + 1) % ACT_N;
    if (next == g_act_tail) return;   // full: drop, the service is best effort
    g_act[g_act_head] = r;
    __atomic_store_n(&g_act_head, next, __ATOMIC_RELEASE);
}

// results of the last audio recovery action, exposed as info keys
static volatile int g_audio_restart_ok = 0;
static volatile int g_audio_stopped = 0;

// an action or a SET changed something the info table reports: rebuild it on the
// next GET_INFO instead of waiting out the 500 ms cache.
static volatile bool g_info_dirty = true;
static bool g_info_worker = false;   // the table has its own kernel process

void apply_action(const KssReq& r) {
    const char* a = r.action;
    if (s_eq(a, "ui.style")) {
        UIStyle::Set(r.uval != 0);
    } else if (s_eq(a, "ui.icons")) {
        UIStyle::SetMinimalIcons(r.uval != 0);
    } else if (s_eq(a, "ui.scale")) {
        Graphics::RequestUIScale(r.ival);
    } else if (s_eq(a, "wm.reload")) {
        WindowManager::ReloadFromConfig();
    } else if (s_eq(a, "desktop.reload")) {
        Desktop::ReloadFromConfig();
    } else if (s_eq(a, "deskenv.reload")) {
        DesktopEnvironment::ReloadFromConfig();
    } else if (s_eq(a, "taskbar.reload")) {
        Taskbar::ReloadFromConfig();
    } else if (s_eq(a, "wallpaper.builtin")) {
        Desktop::WallpaperPicked();
        Desktop::ApplyBuiltinWallpaper(r.ival);
    } else if (s_eq(a, "wallpaper.color")) {
        Desktop::WallpaperPicked();
        Desktop::SetWallpaper(r.uval);
    } else if (s_eq(a, "livewp.src")) {           // live wallpaper source of one output
        LiveWP::SetSource(r.ival, r.arg);
    } else if (s_eq(a, "livewp.opt")) {
        LiveWP::SetOption(r.ival, (int)r.uval);
    } else if (s_eq(a, "livewp.scan")) {
        LiveWP::RequestScan();
    } else if (s_eq(a, "a11y.contrast")) {
        Graphics::SetHighContrast(r.uval != 0);
        Widget::high_contrast_mode = r.uval != 0;
    } else if (s_eq(a, "a11y.filter")) {
        Graphics::SetColorFilter(r.ival);
    } else if (s_eq(a, "kbd.sticky")) {
        Keyboard::SetStickyKeys(r.uval != 0);
    } else if (s_eq(a, "kbd.slow")) {
        Keyboard::SetSlowKeys(r.ival > 0 ? 250u : 0u);
    } else if (s_eq(a, "kbd.bounce")) {
        Keyboard::SetBounceKeys(r.ival > 0 ? 200u : 0u);
    } else if (s_eq(a, "kbd.reader")) {
        Keyboard::SetScreenReader(r.uval != 0);
    } else if (s_eq(a, "audio.volume")) {
        AudioMixer::SetMasterVolume(r.ival);
        if (Audio::IsAvailable()) Audio::SetMasterVolume(r.ival);
        if (r.uval) AudioDevices::RememberVolume(r.ival);   // uval=1: the drag ended
    } else if (s_eq(a, "audio.mic.volume")) {
        AudioDevices::SetInputVolume(r.ival, r.uval != 0);
    } else if (s_eq(a, "audio.output")) {
        AudioDevices::SelectOutput(r.key);
    } else if (s_eq(a, "audio.mute")) {
        AudioMixer::SetMasterMute(r.uval != 0);
        if (Audio::IsAvailable()) Audio::SetMuted(r.uval != 0);
    } else if (s_eq(a, "audio.test")) {
        AudioDevices::TestOutput(r.key);
    } else if (s_eq(a, "audio.tone")) {
        AudioServer::PlayTone(660, 140, 70);
    } else if (s_eq(a, "audio.restart")) {
        g_audio_restart_ok = AudioServer::RestartActive() ? 1 : 0;
    } else if (s_eq(a, "audio.stop")) {
        g_audio_stopped = AudioServer::StopAllStreams();
    } else if (s_eq(a, "kdrv.restart")) {
        KDriver::RequestRestart(r.arg, r.uval != 0);
    } else if (s_eq(a, "audio.app.vol")) {
        // per-app mixer: key=name, ival=0..100, uval=1 when the drag ended (mixer)
        AudioApps::SetVolume(r.key, r.ival, r.uval != 0);
    } else if (s_eq(a, "audio.app.mute")) {
        AudioApps::SetMute(r.key, r.uval != 0);
    } else if (s_eq(a, "cpufreq.plan")) {
        int n = CPUFreq::CPUCount();
        CPUFreq::Governor g = r.ival == 0 ? CPUFreq::GOV_PERFORMANCE
                            : (r.ival == 2 ? CPUFreq::GOV_POWERSAVE : CPUFreq::GOV_ONDEMAND);
        for (int i = 0; i < n; i++) CPUFreq::SetGovernor((uint32_t)i, g);
    } else if (s_eq(a, "kls.start")) {
        if (KLS::GetState() == KLS_STOPPED) KLS::Start();
    } else if (s_eq(a, "kls.stop")) {
        if (KLS::GetState() == KLS_RUNNING) KLS::Stop();
    } else if (s_eq(a, "ntp.enable")) {
        Sntp::SetEnabled(r.ival != 0);
    } else if (s_eq(a, "ntp.sync")) {
        Sntp::RequestSync();
    } else if (s_eq(a, "clock.zone")) {
        // r.arg: the IANA zone name, "" for the manual offset
        if (TimeManager::SetZone(r.arg))
            UIConfig::Set("clock.tz", r.arg, true);
        if (TimeManager::Zone()[0] == 0)
            TimeManager::SetTimezoneMinutes(UIConfig::Int("clock.tz_minutes", 0));
    } else if (s_eq(a, "clock.offset")) {
        // the manual offset, in minutes east of utc, plus summer time
        UIConfig::SetInt("clock.tz_minutes", r.ival, true);
        UIConfig::Set("clock.tz", "", true);
        TimeManager::SetTimezoneMinutes(r.ival);
        TimeManager::EnableDST(r.uval != 0);
        UIConfig::Set("clock.dst", r.uval != 0 ? "1" : "0", true);
        TimeManager::SetZone("");
        TimeManager::SyncKlsZone();
    } else if (s_prefix(a, "pkg.")) {
        // settings > apps: queue on the kpkg worker, never run a download here
        using namespace KpkgDaemon;
        JobOp op = OP_SYNC;
        bool known = true;
        if (s_eq(a, "pkg.install")) op = OP_INSTALL;
        else if (s_eq(a, "pkg.remove")) op = OP_REMOVE;
        else if (s_eq(a, "pkg.update")) op = OP_UPDATE;
        else if (s_eq(a, "pkg.updateall")) op = OP_UPDATE_ALL;
        else if (s_eq(a, "pkg.sync")) op = OP_SYNC;
        else known = false;
        if (known) RequestOp(op, r.arg[0] ? r.arg : nullptr, r.uval != 0);
    } else if (s_eq(a, "kmemx.enable")) {
        KMemX::Enable();
    } else if (s_eq(a, "kmemx.disable")) {
        KMemX::Disable();
    } else if (s_eq(a, "kmemx.pool")) {
        KMemX::SetPoolPct(r.ival);
        KMemX::WriteConfFile();
    } else if (s_eq(a, "kmemx.threshold")) {
        KMemX::SetThreshold(r.ival);
        KMemX::WriteConfFile();
    } else if (s_eq(a, "vm.start")) {
        VMHost::Start(VMHost::SelectedDistro(), 0);
    } else if (s_eq(a, "vm.stop")) {
        VMHost::Stop();
    } else if (s_eq(a, "vm.restart")) {
        VMHost::Restart();
    } else if (s_eq(a, "vm.kill")) {
        VMHost::Kill();
    } else if (s_eq(a, "vm.agent")) {
        VMHost::AgentSend(r.arg);
    } else if (s_eq(a, "own.discard")) {   // my linux: drop kurono's overlay
        char m[160];
        OwnLinux::DiscardOverlay(m, sizeof(m));   // the vm host thread does it
    } else if (s_eq(a, "own.rescan")) {
        OwnLinux::RequestRescan();
    } else if (s_eq(a, "own.choose")) {
        OwnLinux::ChoosePart(r.arg);
    } else if (s_eq(a, "own.startwith")) {   // confirm one of the actions and start My Linux
        OwnLinux::SetConfirm(r.ival, true);
        VMHost::Start(VMHost::DISTRO_OWN, 0);
    } else if (s_eq(a, "own.deleteold")) {   // delete the old overlay kept aside
        OwnLinux::DeleteOldOverlay(g_own_action_msg, sizeof(g_own_action_msg));
        g_info_dirty = true;
    } else if (s_eq(a, "lg.start")) {   // the linux download (system/linux_get.cpp)
        char why[160];
        LinuxGet::Start(r.ival, (uint32_t)r.uval, why, sizeof(why));
    } else if (s_eq(a, "lg.cancel")) {
        LinuxGet::Cancel();
    } else if (s_eq(a, "gfx.start")) {   // the optional graphics pack (system/gfx_pack.cpp)
        GfxPack::Start();
    } else if (s_eq(a, "gfx.remove")) {
        GfxPack::Remove();
    } else if (s_eq(a, "gfx.cancel")) {
        GfxPack::Cancel();
    } else if (s_eq(a, "hw.reset")) {
        HwTrial::Reset(r.arg);
        g_info_dirty = true;
    } else if (s_eq(a, "hw.set")) {
        HwTrial::SetEnabled(r.arg, r.uval != 0);
        g_info_dirty = true;
    } else if (s_eq(a, "bt.on")) {
        KldBt::SetOn(r.uval != 0);
        g_info_dirty = true;
    } else if (s_eq(a, "bt.power")) {
        KldBt::Power(r.uval != 0);
        g_info_dirty = true;
    } else if (s_eq(a, "bt.scan")) {
        KldBt::Scan(r.uval != 0);
        g_info_dirty = true;
    } else if (s_eq(a, "bt.pair")) {
        KldBt::Pair(r.arg);
    } else if (s_eq(a, "bt.connect")) {
        KldBt::Connect(r.arg);
    } else if (s_eq(a, "bt.forget")) {
        KldBt::Forget(r.arg);
        g_info_dirty = true;
    } else if (s_eq(a, "bt.confirm")) {
        KldBt::Confirm(r.arg, r.ival != 0);
        g_info_dirty = true;
    } else if (s_eq(a, "bt.passkey")) {
        KldBt::Passkey(r.arg, r.uval);
        g_info_dirty = true;
    } else if (s_eq(a, "bt.pin")) {
        KldBt::Pin(r.arg, r.key);
        g_info_dirty = true;
    } else if (s_eq(a, "up.check")) {   // system updates (system/sysupdate.cpp)
        SysUpdate::Request(SysUpdate::OP_CHECK);
    } else if (s_eq(a, "up.install")) {
        SysUpdate::Request(SysUpdate::OP_INSTALL);
    } else if (s_eq(a, "up.back")) {
        SysUpdate::Request(SysUpdate::OP_BACK);
    } else if (s_eq(a, "up.restart")) {
        SysUpdate::Restart();

    } else if (s_eq(a, "bk.scan")) {   // backup and restore (system/kbackup.cpp)
        KBackup::StartScan(g_bk_why, sizeof(g_bk_why));
    } else if (s_eq(a, "bk.backup")) {
        KBackup::StartBackup(r.ival, r.uval, g_bk_why, sizeof(g_bk_why));
    } else if (s_eq(a, "bk.inspect")) {
        KBackup::StartInspect(r.ival, g_bk_why, sizeof(g_bk_why));
    } else if (s_eq(a, "bk.restore")) {
        KBackup::StartRestore(r.uval, g_bk_why, sizeof(g_bk_why));
    } else if (s_eq(a, "bk.cancel")) {
        KBackup::Cancel();
    } else if (s_eq(a, "bk.planopt")) {
        g_bk_planopt = r.uval;
    } else if (s_eq(a, "bk.restart")) {
        KBackup::RestartNow();
    } else if (s_eq(a, "grub.write")) {   // add Kurono to the installed Linux's GRUB
        char why[sizeof(g_grub_why)]; why[0] = 0;
        bool ok = GrubEntry::Write(why, sizeof(why));
        g_grub_result = ok ? 1 : 0;
        int k = 0; for (; why[k] && k < (int)sizeof(g_grub_why) - 1; k++) g_grub_why[k] = why[k];
        g_grub_why[k] = 0;
    } else if (s_eq(a, "display.brightness")) {
        DisplayChange::SetBrightness((int)(r.uval & 0xFF), r.ival, (r.uval & 0x100) != 0);
    } else if (s_eq(a, "nightlight.on")) {
        NightLight::Set(r.uval != 0);
    } else if (s_eq(a, "nightlight.schedule")) {
        NightLight::SetSchedule(r.uval != 0);
    } else if (s_eq(a, "nightlight.range")) {
        NightLight::SetRange(r.ival, (int)r.uval);
    } else if (s_eq(a, "nightlight.strength")) {
        NightLight::SetStrength(r.ival);
    } else if (s_prefix(a, "mag.")) {   // screen zoom
        // the ring-3 page may carry the value in ival/uval or in a[0].
        int v = r.ival ? r.ival : (int)r.a[0];
        unsigned uv = r.uval ? r.uval : (unsigned)r.a[0];
        if (s_eq(a, "mag.on"))              Magnifier::SetOn(uv != 0);
        else if (s_eq(a, "mag.toggle"))     Magnifier::Toggle();
        else if (s_eq(a, "mag.zoom"))       Magnifier::SetZoomPct(v);
        else if (s_eq(a, "mag.zoomstep"))   Magnifier::ZoomStep(v >= 0 ? 1 : -1);
        else if (s_eq(a, "mag.mode"))       Magnifier::SetMode(v);
        else if (s_eq(a, "mag.lens"))       Magnifier::SetLens(uv != 0);
        else if (s_eq(a, "mag.lens_size"))  Magnifier::SetLensSizePct(v);
        else if (s_eq(a, "mag.smooth"))     Magnifier::SetSmooth(uv != 0);
        else if (s_eq(a, "mag.invert"))     Magnifier::SetInvert(uv != 0);
    } else if (s_eq(a, "display.vsync")) {
        DisplayManager::SetVSync(r.uval ? VSYNC_ON : VSYNC_OFF);
        FramePacer::ReloadConfig();
    } else if (s_eq(a, "display.apply")) {   // every change that could end in a black screen goes back by itself
        DisplayChange::Plan p = {};
        p.primary = r.ival; p.hz = (int)r.uval;
        for (int i = 0; i < OUTPUT_MAX; i++) { p.on[i] = (r.onmask & (1u << i)) != 0; p.ax[i] = r.a[i]; p.ay[i] = r.b[i]; }
        int k = 0;                              // arg: "1920x1080"
        while (r.arg[k] >= '0' && r.arg[k] <= '9' && p.w < 100000) p.w = p.w * 10 + (r.arg[k++] - '0');
        if (r.arg[k] == 'x') k++;
        while (r.arg[k] >= '0' && r.arg[k] <= '9' && p.h < 100000) p.h = p.h * 10 + (r.arg[k++] - '0');
        DisplayChange::Request(p);
    } else if (s_eq(a, "screens.keep")) {
        DisplayChange::Keep();
    } else if (s_eq(a, "screens.undo")) {
        DisplayChange::Undo();
    } else if (s_eq(a, "screens.identify")) {
        DisplayChange::Identify();
    } else if (s_eq(a, "framepacer.mode")) {
        FramePacer::SetMode(r.uval);
    } else if (s_eq(a, "open.alpine")) {
        AlpineTerminal::Open();
    } else if (s_eq(a, "nt.dnd")) {   // do not disturb + history
        // a = 0/1 (the switch alone; quiet hours stay effective).
        NotificationManager::SetDoNotDisturb(r.a[0] != 0);
    } else if (s_eq(a, "nt.sched")) {
        // a = enabled | (allow_errors << 1), b = from | (to << 16).
        uint32_t av = (uint32_t)r.a[0];
        uint32_t bv = (uint32_t)r.b[0];
        NotificationManager::Schedule s;
        s.enabled      = (av & 1u) != 0;
        s.allow_errors = (av & 2u) != 0;
        s.from_min     = (int)(bv & 0xFFFFu);
        s.to_min       = (int)((bv >> 16) & 0xFFFFu);
        NotificationManager::SetSchedule(s);
    } else if (s_eq(a, "nt.clear")) {
        NotificationManager::HistoryClear();
    } else if (s_eq(a, "nt.seen")) {
        NotificationManager::MarkAllSeen();
    } else if (s_eq(a, "search.clear_recents")) {   // Settings > Search
        SearchIndex::ClearRecents();
    } else if (s_eq(a, "osd.show")) {
        // r.arg = kind name, ival = value, uval = on, key = label (layout). the
        // ring-3 Settings build uses this for a Preview button; the kernel paths
        // call the Osd functions directly.
        Osd::Kind k = Osd::KIND_NONE;
        if (s_eq(r.arg, "volume"))       k = Osd::KIND_VOLUME;
        else if (s_eq(r.arg, "mute"))    k = Osd::KIND_MUTE;
        else if (s_eq(r.arg, "mic"))     k = Osd::KIND_MIC;
        else if (s_eq(r.arg, "brightness"))   k = Osd::KIND_BRIGHTNESS;
        else if (s_eq(r.arg, "kbdbacklight")) k = Osd::KIND_KBD_BACKLIGHT;
        else if (s_eq(r.arg, "caps"))    k = Osd::KIND_CAPS;
        else if (s_eq(r.arg, "num"))     k = Osd::KIND_NUM;
        else if (s_eq(r.arg, "scroll"))  k = Osd::KIND_SCROLL;
        else if (s_eq(r.arg, "layout"))  k = Osd::KIND_LAYOUT;
        else if (s_eq(r.arg, "wifi"))    k = Osd::KIND_WIFI;
        else if (s_eq(r.arg, "airplane")) k = Osd::KIND_AIRPLANE;
        if (k != Osd::KIND_NONE)
            Osd::Show(k, (int)r.ival, r.uval != 0,
                      k == Osd::KIND_LAYOUT ? (r.key[0] ? r.key : "German") : nullptr);
    } else if (s_eq(a, "osd.hide")) {
        Osd::Hide();
    } else if (s_eq(a, "bat.saver")) {          // battery saver
        PowerSaver::SetManual(r.a[0] != 0);
    } else if (s_eq(a, "bat.saver.auto")) {
        PowerSaver::SetAuto(r.a[0] != 0);
    } else if (s_eq(a, "bat.saver.threshold")) {
        PowerSaver::SetThreshold((int)r.a[0]);
    } else if (s_eq(a, "bat.crit")) {
        int v = (int)r.a[0];
        PowerSaver::SetCriticalAction(v <= 0 ? PowerSaver::CRIT_NONE
                                    : v == 1 ? PowerSaver::CRIT_SLEEP
                                             : PowerSaver::CRIT_SHUTDOWN);
    } else if (s_eq(a, "bat.crit.cancel")) {
        PowerSaver::CancelCritical();
    } else if (s_eq(a, "bat.hist.clear")) {
        BatteryHistory::Clear();
        BatteryHistory::Save();
    } else if (s_eq(a, "ws.reload")) {   // virtual desktops
        Workspaces::ReloadFromConfig();
    } else if (s_eq(a, "ws.count")) {
        Workspaces::SetCount(r.ival);
    } else if (s_eq(a, "ws.alttab")) {
        Workspaces::SetAltTabAll(r.uval != 0);
    } else if (s_eq(a, "ws.anim")) {
        Workspaces::SetAnimationEnabled(r.uval != 0);
    } else if (s_eq(a, "ws.switch")) {
        Workspaces::SwitchTo(r.ival);
    }
    g_info_dirty = true;   // the page re-reads the info table after an action
}

// read-only info for the pages
// [setinfo]: what each part of the table costs (kurono.settings.stats=1)
struct BuildClock {
    uint64_t t0, last; const char* prev = "start"; char line[600]; int n = 0; bool on;
    static uint64_t us() { uint64_t f = CPUDetect::GetInfo().frequency.tsc_frequency; uint64_t per = f >= 1000000ull ? f / 1000000ull : 1000; return __builtin_ia32_rdtsc() / per; }
    BuildClock() { on = s_contains(Kos::Cmdline(), "kurono.settings.stats="); line[0] = 0; if (on) t0 = last = us(); }
    void mark(const char* name) {
        if (!on) return;
        uint64_t now = us(), d = now - last; last = now;
        if (d >= 500) { char nb[24]; s_append(line, " ", sizeof(line)); s_append(line, prev, sizeof(line)); s_append(line, "=", sizeof(line)); s_num(nb, sizeof(nb), (long long)d); s_append(line, nb, sizeof(line)); }
        prev = name;
    }
    ~BuildClock() {
        if (!on) return;
        mark("end");
        uint64_t tot = us() - t0;
        if (tot < 2000) return;
        SerialLogger::Log("[setinfo] total_us="); SerialLogger::LogDec((int)tot); SerialLogger::Log(line); SerialLogger::Log("\r\n");
    }
};
// the table shares the desktop's cpu, so every mark also lets a waiting frame go first.
// nothing is locked at a mark.
#define MARK(x) do { bc.mark(x); Scheduler::CondResched(); } while (0)

int count_nodes(KVFSNode* n, int depth) {
    if (!n || depth > 64) return 0;
    int t = 1;
    for (int i = 0; i < n->child_count; i++) t += count_nodes(n->children[i], depth + 1);
    return t;
}

void build_info() {
    tbl_clear(&g_info_all);
    BuildClock bc;

    // do not disturb + notification history: the Settings page and the menu bar
    // read these (see PAIR_NOTES.md). nt.h.0 is the newest row.
    {
        NotificationManager::Schedule sc;
        NotificationManager::GetSchedule(&sc);
        tbl_int(&g_info_all, "nt.dnd",    NotificationManager::DoNotDisturb() ? 1 : 0);
        tbl_int(&g_info_all, "nt.dndman", NotificationManager::DoNotDisturbManual() ? 1 : 0);
        tbl_int(&g_info_all, "nt.sched",  sc.enabled ? 1 : 0);
        tbl_int(&g_info_all, "nt.from",   sc.from_min);
        tbl_int(&g_info_all, "nt.to",     sc.to_min);
        tbl_int(&g_info_all, "nt.errors", sc.allow_errors ? 1 : 0);
        tbl_int(&g_info_all, "nt.unseen", NotificationManager::UnseenCount());
        int n = NotificationManager::HistoryCount();
        if (n < 0) n = 0;
        if (n > NotificationManager::HISTORY_MAX) n = NotificationManager::HISTORY_MAX;
        tbl_int(&g_info_all, "nt.count", n);
        for (int i = 0; i < n; i++) {
            NotificationManager::Record r;
            if (!NotificationManager::HistoryGet(i, &r)) break;
            char app[19], ti[33], bo[57];
            hist_field(app, (int)sizeof(app), r.app);
            hist_field(ti,  (int)sizeof(ti),  r.title);
            hist_field(bo,  (int)sizeof(bo),  r.body);
            char v[KSS_VAL_MAX]; v[0] = 0;
            char nb[12];
            s_append(v, app, sizeof(v));
            s_append(v, "|", sizeof(v));
            s_num(nb, sizeof(nb), r.icon); s_append(v, nb, sizeof(v));
            s_append(v, "|", sizeof(v));
            s_num(nb, sizeof(nb), (long long)r.time); s_append(v, nb, sizeof(v));
            s_append(v, r.seen ? "|1|" : "|0|", sizeof(v));
            s_append(v, r.held ? "1|" : "0|", sizeof(v));
            s_append(v, ti, sizeof(v));
            s_append(v, "|", sizeof(v));
            s_append(v, bo, sizeof(v));
            tbl_key_str(&g_info_all, "nt.h.", i, "", v);
        }
    }
    // on-screen indicators: the Accessibility page and a Preview button read
    // these (see PAIR_NOTES.md).
    {
        Osd::State st;
        Osd::Peek(&st);
        tbl_int(&g_info_all, "osd.enabled",  Osd::Enabled() ? 1 : 0);
        tbl_int(&g_info_all, "osd.position", Osd::Position());
        tbl_int(&g_info_all, "osd.have",     st.have ? 1 : 0);
        tbl_int(&g_info_all, "osd.active",   st.active ? 1 : 0);
        tbl_int(&g_info_all, "osd.kind",     st.kind);
        tbl_int(&g_info_all, "osd.value",    st.value);
        tbl_int(&g_info_all, "osd.on",       st.on ? 1 : 0);
        tbl_int(&g_info_all, "osd.seq",      (int)st.seq);
    }

    // virtual desktops: the Multitasking page, the indicators and the overview
    // read these (see PAIR_NOTES.md).
    tbl_int(&g_info_all, "ws.count",   Workspaces::Count());
    tbl_int(&g_info_all, "ws.current", Workspaces::Current());
    tbl_int(&g_info_all, "ws.cur",     Workspaces::Current());
    tbl_int(&g_info_all, "ws.alt_tab_all", Workspaces::AltTabAll() ? 1 : 0);
    tbl_int(&g_info_all, "ws.alttab",  Workspaces::AltTabAll() ? 1 : 0);
    tbl_int(&g_info_all, "ws.anim",    Workspaces::AnimationEnabled() ? 1 : 0);
    tbl_int(&g_info_all, "ws.shown",   Workspaces::ShownCount());
    char b[KSS_VAL_MAX];

    // universal search (Settings > Search page, ring-3 reads these)
    MARK("search");
    tbl_int(&g_info_all, "search.files", SearchIndex::IndexedFileCount());
    tbl_int(&g_info_all, "search.bytes", SearchIndex::IndexBytes());
    tbl_int(&g_info_all, "search.recents", SearchIndex::Recents(nullptr, 0));
    tbl_int(&g_info_all, "search.ready", SearchIndex::Ready() ? 1 : 0);
    tbl_int(&g_info_all, "search.enabled", SearchIndex::Enabled() ? 1 : 0);
    MARK("cam");
    tbl_int(&g_info_all, "cam.enabled", VideoDev::Enabled() ? 1 : 0);
    tbl_int(&g_info_all, "mic.enabled", MicPrivacy::Enabled() ? 1 : 0);
    {
        int cn = VideoDev::AppCount();
        if (cn < 0) cn = 0;
        if (cn > 24) cn = 24;
        tbl_int(&g_info_all, "cam.app.count", cn);
        int mn = MicPrivacy::AppCount();
        tbl_int(&g_info_all, "mic.app.count", mn);
        for (int i = 0; i < mn && i < 24; i++) {
            char mp[128]; int mv = 0;
            if (!MicPrivacy::AppAt(i, mp, sizeof(mp), &mv)) continue;
            tbl_key_str(&g_info_all, "mic.app.", i, ".path", mp);
            tbl_key_int(&g_info_all, "mic.app.", i, ".verdict", mv);
        }
        for (int i = 0; i < cn; i++) {
            char pth[128]; int v = 0;
            if (!VideoDev::AppAt(i, pth, (int)sizeof(pth), &v)) break;
            tbl_key_str(&g_info_all, "cam.app.", i, ".path", pth);
            tbl_key_int(&g_info_all, "cam.app.", i, ".verdict", v);
        }
    }

    // processor
    MARK("cpu");
    tbl_add(&g_info_all, "cpu.brand", CPUDetect::GetBrandString());
    tbl_add(&g_info_all, "cpu.vendor", CPUDetect::GetVendorName());
    tbl_int(&g_info_all, "cpu.cores", CPUDetect::GetCoreCount());
    tbl_int(&g_info_all, "cpu.threads", CPUDetect::GetThreadCount());
    tbl_int(&g_info_all, "cpu.base_mhz", CPUDetect::GetBaseMHz());
    tbl_int(&g_info_all, "cpu.sse2", CPUDetect::HasSSE2() ? 1 : 0);
    tbl_int(&g_info_all, "cpu.avx", CPUDetect::HasAVX() ? 1 : 0);
    tbl_int(&g_info_all, "cpu.avx2", CPUDetect::HasAVX2() ? 1 : 0);
    tbl_int(&g_info_all, "cpu.avx512", CPUDetect::HasAVX512() ? 1 : 0);
    tbl_int(&g_info_all, "cpu.aes", CPUDetect::HasAES() ? 1 : 0);
    tbl_int(&g_info_all, "cpu.rdrand", CPUDetect::HasRDRAND() ? 1 : 0);

    int ncpu = CPUFreq::CPUCount();
    tbl_int(&g_info_all, "cpu.count", ncpu);
    for (int i = 0; i < ncpu && i < 32; i++) {
        const CPUFreq::CPUInfo* ci = CPUFreq::GetCPU((uint32_t)i);
        if (!ci) continue;
        tbl_key_int(&g_info_all, "cpu.", i, ".present", ci->present ? 1 : 0);
        tbl_key_int(&g_info_all, "cpu.", i, ".base", ci->base_mhz);
        tbl_key_int(&g_info_all, "cpu.", i, ".turbo", ci->turbo_mhz);
        tbl_key_int(&g_info_all, "cpu.", i, ".cur", ci->cur_mhz);
        tbl_key_int(&g_info_all, "cpu.", i, ".gov", ci->governor);
        tbl_key_int(&g_info_all, "cpu.", i, ".pstates", ci->pstate_count);
        tbl_key_int(&g_info_all, "cpu.", i, ".load", ci->recent_load_pct);
    }

    MARK("mem");
    tbl_int(&g_info_all, "mem.total", (long long)PMM::GetTotalMemory());
    tbl_int(&g_info_all, "mem.used", (long long)(PMM::GetUsedFrames() * (uint64_t)PAGE_SIZE));

    // screen
    MARK("screen");
    tbl_add(&g_info_all, "theme.id", Theme::Active() ? Theme::Cur().id : "kurono");   // a boot option picks one without ui.conf
    tbl_int(&g_info_all, "screen.w", Graphics::GetWidth());
    tbl_int(&g_info_all, "screen.h", Graphics::GetHeight());
    tbl_int(&g_info_all, "screen.scale", Graphics::GetUIScale());
    tbl_add(&g_info_all, "display.backend", DisplayManager::GetBackendName());
    tbl_int(&g_info_all, "display.w", (long long)DisplayManager::GetWidth());
    tbl_int(&g_info_all, "display.h", (long long)DisplayManager::GetHeight());
    tbl_int(&g_info_all, "display.brightness", DisplayManager::GetBrightness());
    tbl_int(&g_info_all, "display.vsync", DisplayManager::GetVSync() != VSYNC_OFF ? 1 : 0);
    // screen zoom, for the ring-3 a11y page and the menu bar tile
    MARK("mag");
    tbl_int(&g_info_all, "mag.on",        Magnifier::IsOn() ? 1 : 0);
    tbl_int(&g_info_all, "mag.active",    Magnifier::Active() ? 1 : 0);   // the present can zoom here
    tbl_int(&g_info_all, "mag.zoom",      Magnifier::ZoomPct());
    tbl_int(&g_info_all, "mag.cur",       Magnifier::CurrentZoomPct());
    tbl_int(&g_info_all, "mag.mode",      Magnifier::Mode());
    tbl_int(&g_info_all, "mag.lens",      Magnifier::Lens() ? 1 : 0);
    tbl_int(&g_info_all, "mag.lens_size", Magnifier::LensSizePct());
    tbl_int(&g_info_all, "mag.smooth",    Magnifier::Smooth() ? 1 : 0);
    tbl_int(&g_info_all, "mag.invert",    Magnifier::Invert() ? 1 : 0);

    // gpu inventory
    MARK("gpu");
    const GpuProbeResult& g = GpuProbe::GetResult();
    tbl_int(&g_info_all, "gpu.count", g.count);
    tbl_int(&g_info_all, "gpu.primary", g.primary_idx);
    for (int i = 0; i < g.count && i < GPU_PROBE_MAX; i++) {
        tbl_key_int(&g_info_all, "gpu.", i, ".vendor", g.gpus[i].vendor_id);
        tbl_key_int(&g_info_all, "gpu.", i, ".device", g.gpus[i].device_id);
        tbl_key_int(&g_info_all, "gpu.", i, ".igpu", g.gpus[i].is_igpu ? 1 : 0);
        tbl_key_str(&g_info_all, "gpu.", i, ".desc", g.gpus[i].desc);
    }
    tbl_int(&g_info_all, "gpu.intel", IntelGPU::IsDetected() ? 1 : 0);
    tbl_add(&g_info_all, "gpu.intel.gen", IntelGPU::IsDetected() ? IntelGPU::GetGenName() : "");
    tbl_int(&g_info_all, "gpu.nvidia", NvidiaGPU::IsDetected() ? 1 : 0);
    tbl_add(&g_info_all, "gpu.nvidia.arch", NvidiaGPU::IsDetected() ? NvidiaGPU::GetArchName() : "");
    tbl_int(&g_info_all, "gpu.amd", AmdGPU::IsAvailable() ? 1 : 0);
    tbl_add(&g_info_all, "gpu.amd.arch", AmdGPU::IsAvailable() ? AmdGPU::GetArchName() : "");

    // audio
    AudioServer::ServerStatus st = AudioServer::GetStatus();
    tbl_int(&g_info_all, "audio.ready", st.backend_ready ? 1 : 0);
    tbl_int(&g_info_all, "audio.available", Audio::IsAvailable() ? 1 : 0);
    tbl_add(&g_info_all, "audio.backend", st.backend_name ? st.backend_name : "none");
    tbl_int(&g_info_all, "audio.rate", st.backend_rate);
    tbl_int(&g_info_all, "audio.streams", st.active_streams);
    tbl_int(&g_info_all, "audio.volume", AudioMixer::GetMasterVolume());
    tbl_int(&g_info_all, "audio.in.count", AudioDevices::InputCount());
    tbl_int(&g_info_all, "audio.in.volume", AudioDevices::InputVolume());
    tbl_int(&g_info_all, "audio.muted", AudioMixer::GetMasterMute() ? 1 : 0);
    tbl_int(&g_info_all, "audio.restart_ok", g_audio_restart_ok);
    tbl_int(&g_info_all, "audio.stopped", g_audio_stopped);
    tbl_int(&g_info_all, "audio.hda", HDAudio::IsDetected() ? 1 : 0);
    tbl_int(&g_info_all, "audio.codecs", HDAudio::GetCodecCount());
    {
        int on = AudioDevices::OutputCount();
        if (on > 6) on = 6;
        tbl_int(&g_info_all, "audio.out.count", on);
        for (int i = 0; i < on; i++) {
            char nm[24], lb[48]; bool act = false, rdy = false;
            if (!AudioDevices::OutputInfo(i, nm, (int)sizeof(nm), lb, (int)sizeof(lb), &act, &rdy)) continue;
            tbl_key_str(&g_info_all, "audio.out.", i, ".name", nm);
            tbl_key_str(&g_info_all, "audio.out.", i, ".label", lb);
            tbl_key_int(&g_info_all, "audio.out.", i, ".active", act ? 1 : 0);
            tbl_key_int(&g_info_all, "audio.out.", i, ".ready", rdy ? 1 : 0);
        }
    }
    {
        char vend[96] = "";
        int cc = HDAudio::GetCodecCount();
        if (cc > 3) cc = 3;
        for (int i = 0; i < cc; i++) {
            uint32_t vid = (uint32_t)(HDAudio::GetCodecVendor(i) >> 16);
            const char* nm = "HD Audio codec";
            switch (vid) {
                case 0x10EC: nm = "Realtek"; break;
                case 0x8086: nm = "Intel"; break;
                case 0x1AF4: nm = "Red Hat"; break;
                case 0x1002: nm = "AMD"; break;
                case 0x10DE: nm = "NVIDIA"; break;
                case 0x14F1: nm = "Conexant"; break;
                case 0x11D4: nm = "Analog Devices"; break;
                case 0x1106: nm = "VIA"; break;
                case 0x1013: nm = "Cirrus Logic"; break;
                default: break;
            }
            if (i) s_append(vend, ", ", sizeof(vend));
            s_append(vend, nm, sizeof(vend));
        }
        tbl_add(&g_info_all, "audio.codec_vendor", vend);
    }
    // per-app mixer rows (mixer)
    {
        int an = AudioApps::Count();
        if (an > AudioMixer::MAX_APPS) an = AudioMixer::MAX_APPS;
        tbl_int(&g_info_all, "audio.app.count", an);
        for (int i = 0; i < an; i++) {
            char nm[32]; int vol = 100, peak = 0; bool muted = false, playing = false;
            if (!AudioApps::Info(i, nm, (int)sizeof(nm), &vol, &muted, &peak, &playing)) continue;
            tbl_key_str(&g_info_all, "audio.app.", i, ".name", nm);
            tbl_key_int(&g_info_all, "audio.app.", i, ".vol", vol);
            tbl_key_int(&g_info_all, "audio.app.", i, ".muted", muted ? 1 : 0);
            tbl_key_int(&g_info_all, "audio.app.", i, ".peak", peak);
            tbl_key_int(&g_info_all, "audio.app.", i, ".playing", playing ? 1 : 0);
        }
    }

    MARK("power");
    // power source is ac in all current hardware paths
    tbl_int(&g_info_all, "power.plan", UIConfig::Int("power.plan", 1));
    // live wallpaper
    tbl_int(&g_info_all, "livewp.enabled", LiveWP::Enabled() ? 1 : 0);
    tbl_int(&g_info_all, "livewp.scandone", (long long)LiveWP::ScanDone());
    tbl_int(&g_info_all, "livewp.lazyscan", LiveWP::LazyScan() ? 1 : 0);
    for (int i = 0; i < 4; i++) {
        tbl_key_str(&g_info_all, "livewp.src", i, "", LiveWP::Source(i));
        tbl_key_int(&g_info_all, "livewp.fail", i, "", LiveWP::Failed(i) ? 1 : 0);
    }
    for (int k = 0; k < LiveWP::OPT_COUNT; k++) tbl_key_int(&g_info_all, "livewp.opt", k, "", LiveWP::Option(k));

    MARK("kvfswalk");
    // storage
    tbl_int(&g_info_all, "fs.used", (long long)KVFS::DiskUsage("/"));
    MARK("fsnodes");
    tbl_int(&g_info_all, "fs.nodes", g_info_worker ? (int)KVFS::CountNodes() : count_nodes(KVFS::GetRoot(), 0));
    {   // where the files are kept
        uint64_t used = 0, total = 0, can = 0; uint32_t ago = 0; char why[160];
        tbl_int(&g_info_all, "persist", storage_store(&used, &total, &ago, why, sizeof(why), &can) ? 1 : 0);
        tbl_int(&g_info_all, "store.used", (long long)used);
        tbl_int(&g_info_all, "store.total", (long long)total);
        tbl_int(&g_info_all, "store.ago", (long long)ago);
        tbl_int(&g_info_all, "store.can", (long long)can);
        tbl_add(&g_info_all, "store.why", why);
    }
    tbl_int(&g_info_all, "heap.used", (long long)KernelHeap::GetUsed());
    tbl_int(&g_info_all, "heap.total", (long long)(KernelHeap::GetTotal() ? KernelHeap::GetTotal() : KernelHeap::GetUsed() + KernelHeap::GetFree()));
    MARK("disks");
    int nd = BlockDev::Count();
    tbl_int(&g_info_all, "disk.count", nd);
    for (int i = 0; i < nd && i < 16; i++) {
        BlockDevice* d = BlockDev::Get(i);
        if (!d || !d->present) continue;
        tbl_key_str(&g_info_all, "disk.", i, ".name", d->name);
        tbl_key_str(&g_info_all, "disk.", i, ".driver", d->driver);
        tbl_key_str(&g_info_all, "disk.", i, ".model", d->model);
        tbl_key_int(&g_info_all, "disk.", i, ".bytes", (long long)(d->capacity_lba * (uint64_t)(d->sector_size ? d->sector_size : 512)));
        tbl_key_int(&g_info_all, "disk.", i, ".removable", d->removable ? 1 : 0);
    }
    MARK("datafs");
    // the ext4 data volume, the KURONO boot partition and the Linux guest disks
    // for Settings > Storage (ring 3 reads these; the page is the same in both
    // builds).
    {
        uint64_t dt = 0, df = 0; bool dj = false, dro = false;
        bool act = storage_info_data(&dt, &df, &dj, &dro);
        tbl_int(&g_info_all, "datafs.active", act ? 1 : 0);
        tbl_int(&g_info_all, "datafs.total", (long long)dt);
        tbl_int(&g_info_all, "datafs.free", (long long)df);
        tbl_int(&g_info_all, "datafs.journal", dj ? 1 : 0);
        tbl_int(&g_info_all, "datafs.ro", dro ? 1 : 0);
        uint64_t mb = 0;
        tbl_int(&g_info_all, "datafs.move", storage_move_offer(&mb, nullptr) ? (long long)mb : 0);
        uint64_t gnow = 0;
        tbl_int(&g_info_all, "datafs.grow", act && !dro ? (long long)storage_grow_offer(&gnow) : 0);
        tbl_int(&g_info_all, "datafs.growfrom", (long long)gnow);
        uint64_t bt = 0, bf = 0;
        bool bh = act ? storage_info_boot(&bt, &bf) : false;
        tbl_int(&g_info_all, "boot.have", bh ? 1 : 0);
        tbl_int(&g_info_all, "boot.total", (long long)bt);
        tbl_int(&g_info_all, "boot.free", (long long)bf);
        StorageGuestDisk gd[4];
        int gn = act ? storage_info_guest_disks(gd, 4) : 0;
        tbl_int(&g_info_all, "guest.count", gn);
        for (int i = 0; i < gn; i++) {
            tbl_key_str(&g_info_all, "guest.", i, ".name", gd[i].name);
            tbl_key_int(&g_info_all, "guest.", i, ".bytes", (long long)gd[i].bytes);
            tbl_key_int(&g_info_all, "guest.", i, ".part", gd[i].partition ? 1 : 0);
        }
    }

    MARK("net");
    // network
    int ni = Network::GetInterfaceCount();
    if (ni > NET_MAX_INTERFACES) ni = NET_MAX_INTERFACES;
    tbl_int(&g_info_all, "net.count", ni);
    NetworkInterface* ifs = Network::GetInterfaces();
    for (int i = 0; i < ni && ifs; i++) {
        tbl_key_str(&g_info_all, "net.", i, ".name", ifs[i].name);
        tbl_key_int(&g_info_all, "net.", i, ".type", ifs[i].type);
        tbl_key_int(&g_info_all, "net.", i, ".state", ifs[i].state);
        s_num(b, sizeof(b), (ifs[i].mac.bytes[0] << 8) | ifs[i].mac.bytes[1]);
        tbl_key_str(&g_info_all, "net.", i, ".mac0", b);
        char mac[24]; int p = 0;
        static const char* hx = "0123456789ABCDEF";
        for (int k = 0; k < 6; k++) {
            if (k) mac[p++] = ':';
            mac[p++] = hx[(ifs[i].mac.bytes[k] >> 4) & 0xF];
            mac[p++] = hx[ifs[i].mac.bytes[k] & 0xF];
        }
        mac[p] = 0;
        tbl_key_str(&g_info_all, "net.", i, ".mac", mac);
        char ip[16];
        int q = 0;
        for (int k = 0; k < 4; k++) {
            if (k) ip[q++] = '.';
            s_num(ip + q, 4, ifs[i].ip.bytes[k]);
            while (ip[q]) q++;
        }
        ip[q] = 0;
        tbl_key_str(&g_info_all, "net.", i, ".ip", ip);
        q = 0;
        for (int k = 0; k < 4; k++) {
            if (k) ip[q++] = '.';
            s_num(ip + q, 4, ifs[i].gateway.bytes[k]);
            while (ip[q]) q++;
        }
        ip[q] = 0;
        tbl_key_str(&g_info_all, "net.", i, ".gw", ip);
        q = 0;
        for (int k = 0; k < 4; k++) {
            if (k) ip[q++] = '.';
            s_num(ip + q, 4, ifs[i].dns.bytes[k]);
            while (ip[q]) q++;
        }
        ip[q] = 0;
        tbl_key_str(&g_info_all, "net.", i, ".dns", ip);
        tbl_key_int(&g_info_all, "net.", i, ".rx_packets", ifs[i].rx_packets);
        tbl_key_int(&g_info_all, "net.", i, ".tx_packets", ifs[i].tx_packets);
        tbl_key_int(&g_info_all, "net.", i, ".rx_bytes", (long long)ifs[i].rx_bytes);
        tbl_key_int(&g_info_all, "net.", i, ".tx_bytes", (long long)ifs[i].tx_bytes);
    }
    uint32_t dns1 = 0, dns2 = 0;
    Network::GetDNSServers(&dns1, &dns2);
    tbl_int(&g_info_all, "net.dns1", dns1);
    tbl_int(&g_info_all, "net.dns2", dns2);
    {
        char g[40], l[40], r[40];
        IPv6::AddressText(g, l, r);
        tbl_add(&g_info_all, "net.ip6", g);
        tbl_add(&g_info_all, "net.ip6ll", l);
        tbl_add(&g_info_all, "net.router6", r);
    }
    // counters straight from the nic: interface tx bytes were never updated by
    // the kernel tcp path, so the status page reads these.
    tbl_int(&g_info_all, "net.detected", E1000::IsDetected() ? 1 : 0);
    tbl_int(&g_info_all, "net.rx_bytes", E1000::GetRxBytes());
    tbl_int(&g_info_all, "net.tx_bytes", E1000::GetTxBytes());
    tbl_int(&g_info_all, "net.rx_packets", E1000::GetRxCount());
    tbl_int(&g_info_all, "net.tx_packets", E1000::GetTxCount());
    tbl_int(&g_info_all, "dhcp.bound", Dhcp::IsBound() ? 1 : 0);
    tbl_add(&g_info_all, "dhcp.state", Dhcp::StateString());
    tbl_int(&g_info_all, "dhcp.lease_left", Dhcp::LeaseRemainingSeconds());
    tbl_int(&g_info_all, "dhcp.server", Dhcp::GetServer());
    tbl_int(&g_info_all, "dhcp.dns1", Dhcp::GetPrimaryDNS());
    tbl_int(&g_info_all, "dhcp.dns2", Dhcp::GetSecondaryDNS());
    tbl_int(&g_info_all, "wifi.detected", WiFi::DetectedLink() == WiFi::LINK_WIFI ? 1 : 0);
    tbl_int(&g_info_all, "wifi.state", WiFi::GetState());
    tbl_int(&g_info_all, "wifi.signal", WiFi::GetSignalStrength());
    tbl_int(&g_info_all, "wifi.bars", WiFi::SignalBars());
    tbl_int(&g_info_all, "wifi.autoreconnect", WiFi::AutoReconnect() ? 1 : 0);
    tbl_add(&g_info_all, "wifi.chip", WiFi::WirelessChipName());
    int wn = WiFi::GetNetworkCount();
    if (wn > NET_MAX_WIFI_NETS) wn = NET_MAX_WIFI_NETS;
    tbl_int(&g_info_all, "wifi.count", wn);
    WiFiNetwork* wl = WiFi::GetNetworks();
    for (int i = 0; i < wn && wl; i++) {
        tbl_key_str(&g_info_all, "wifi.", i, ".ssid", wl[i].ssid);
        tbl_key_int(&g_info_all, "wifi.", i, ".sig", wl[i].signal_strength);
        tbl_key_int(&g_info_all, "wifi.", i, ".sec", wl[i].security);
        tbl_key_int(&g_info_all, "wifi.", i, ".conn", wl[i].connected ? 1 : 0);
    }

    MARK("battery");
    {
        Battery::Tick();
        tbl_int(&g_info_all, "bat.present", Battery::Present() ? 1 : 0);
        tbl_int(&g_info_all, "bat.pct", Battery::Percent());
        tbl_int(&g_info_all, "bat.state", Battery::GetState());
        tbl_int(&g_info_all, "bat.min", Battery::Minutes());
        static char bd[64];
        Battery::Describe(bd, (int)sizeof(bd));
        tbl_add(&g_info_all, "bat.desc", bd);
        // battery saver + the critical countdown + the graph data.
        tbl_int(&g_info_all, "bat.saver",      PowerSaver::On() ? 1 : 0);
        tbl_int(&g_info_all, "bat.saver.man",  PowerSaver::Manual() ? 1 : 0);
        tbl_int(&g_info_all, "bat.saver.auto", PowerSaver::Auto() ? 1 : 0);
        tbl_int(&g_info_all, "bat.saver.thr",  PowerSaver::Threshold());
        tbl_int(&g_info_all, "bat.saver.dimmed", PowerSaver::Dimmed() ? 1 : 0);
        static char caps[96];
        PowerSaver::Describe(caps, (int)sizeof(caps));
        tbl_add(&g_info_all, "bat.saver.caps", caps);
        tbl_int(&g_info_all, "bat.crit.on",   PowerSaver::CriticalActive() ? 1 : 0);
        tbl_int(&g_info_all, "bat.crit.secs", PowerSaver::CriticalSeconds());
        tbl_int(&g_info_all, "bat.crit.act",  (int)PowerSaver::GetCriticalAction());
        int hn = BatteryHistory::Count();
        if (hn < 0) hn = 0;
        if (hn > BatteryHistory::SAMPLES) hn = BatteryHistory::SAMPLES;
        tbl_int(&g_info_all, "bat.hist.n", hn);
        tbl_int(&g_info_all, "bat.hist.first", (long long)BatteryHistory::FirstUnixMinute());
        int hb = BatteryHistory::BucketCount();
        if (hb < 0) hb = 0;
        if (hb > BatteryHistory::BUCKETS) hb = BatteryHistory::BUCKETS;
        tbl_int(&g_info_all, "bat.hist.b", hb);
        for (int i = 0; i < hb; i++) {
            int avg = -1; bool chg = false;
            if (!BatteryHistory::Bucket(i, &avg, &chg)) continue;
            char v[16], nb[8];
            v[0] = 0;
            s_num(v, (int)sizeof(v), avg);
            s_append(v, "|", (int)sizeof(v));
            s_num(nb, (int)sizeof(nb), chg ? 1 : 0);
            s_append(v, nb, (int)sizeof(v));
            tbl_key_str(&g_info_all, "bat.hist.", i, "", v);
        }
    }
    {
        static char slots[120];
        KernelSlots::Describe(slots, (int)sizeof(slots));
        tbl_add(&g_info_all, "boot.slots", slots);
    }
    // saved networks: names and flags only, never a passphrase.
    tbl_int(&g_info_all, "wifi.kld", WiFi::KldBridge() ? 1 : 0);
    tbl_int(&g_info_all, "wifi.nofw", WiFi::FirmwareMissing() ? 1 : 0);
    tbl_int(&g_info_all, "wifi.restart", WiFi::FirmwareRestartNeeded() ? 1 : 0);
    {
        int sc = WiFi::SavedCount();
        if (sc > 16) sc = 16;
        tbl_int(&g_info_all, "wifi.saved.count", sc);
        for (int i = 0; i < sc; i++) {
            char nm[40]; int sec = 0; bool au = true;
            if (!WiFi::SavedAt(i, nm, (int)sizeof(nm), &sec, &au)) continue;
            tbl_key_str(&g_info_all, "wifi.saved.", i, ".ssid", nm);
            tbl_key_int(&g_info_all, "wifi.saved.", i, ".sec", sec);
            tbl_key_int(&g_info_all, "wifi.saved.", i, ".auto", au ? 1 : 0);
        }
    }

    MARK("users");
    // users and sessions
    int uc = UserManager::GetUserCount();
    if (uc > UserManager::MAX_USERS) uc = UserManager::MAX_USERS;
    tbl_int(&g_info_all, "user.count", uc);
    tbl_int(&g_info_all, "user.cur", UserManager::GetCurrentUserIndex());
    for (int i = 0; i < uc; i++) {
        tbl_key_str(&g_info_all, "user.", i, ".name", UserManager::users[i].username);
        tbl_key_str(&g_info_all, "user.", i, ".display", UserManager::users[i].display_name);
        tbl_key_int(&g_info_all, "user.", i, ".admin", UserManager::users[i].is_admin ? 1 : 0);
        tbl_key_int(&g_info_all, "user.", i, ".avatar", UserManager::users[i].avatar_id);
    }
    int sid = KEN::GetCurrentSession();
    tbl_int(&g_info_all, "ken.level", sid >= 0 ? (int)KEN::GetLevel(sid) : -1);
    int act = 0;
    for (int i = 0; i < KEN_MAX_SESSIONS; i++) {
        KENSession* s = KEN::GetSession(i);
        if (s && s->active) act++;
    }
    tbl_int(&g_info_all, "ken.sessions", act);
    tbl_int(&g_info_all, "ksa.on", KEN::IsKsaEnabled() ? 1 : 0);
    tbl_int(&g_info_all, "askadmin.on", AdminGate::AskingOn() ? 1 : 0);
    tbl_int(&g_info_all, "askadmin.flag", AdminGate::EnforceEnabled() ? 0 : 1);

    MARK("pkg");
    // linux subsystem and packages
    tbl_int(&g_info_all, "kls.state", (int)KLS::GetState());
    tbl_add(&g_info_all, "kls.kernel", KLS::GetKernelVersion());
    tbl_int(&g_info_all, "kls.procs", KLS::LinuxProcessCount());
    KLSConfig* kc = KLS::GetConfig();
    tbl_add(&g_info_all, "hostname", (kc && kc->hostname[0]) ? kc->hostname : "kurono");
    tbl_add(&g_info_all, "linux.version", LinuxKernel::GetVersion());
    tbl_add(&g_info_all, "pkg.sync", PackageManager::GetLastSyncMessage() ? PackageManager::GetLastSyncMessage() : "Never");
    tbl_add(&g_info_all, "pkg.repo", PackageManager::GetRepositoryHost());
    tbl_int(&g_info_all, "pkg.installed", PackageManager::InstalledCount());
    tbl_int(&g_info_all, "pkg.available", PackageManager::AvailableCount());
    tbl_int(&g_info_all, "pkg.pending", PackageManager::GetPendingUpdateCount());
    // settings > apps: the signed index's packages, three rows each (a = name|version|latest|
    // state|builtin|bytes|license, d = description, s = source), and the worker's job
    {
        tbl_int(&g_info_all, "pkg.signed", PackageManager::RepoSigned() ? 1 : 0);
        int pn = PackageManager::GetPackageCount(), k = 0;
        for (int i = 0; i < pn && k < 40; i++) {
            const Package* p = PackageManager::GetPackage(i);
            if (!p || !p->v3 || !p->name[0]) continue;
            char row[KSS_VAL_MAX];
            s_copy(row, p->name, sizeof(row));
            s_append(row, "|", sizeof(row));
            s_append(row, p->version, sizeof(row));
            s_append(row, "|", sizeof(row));
            s_append(row, p->latest_version, sizeof(row));
            s_append(row, "|", sizeof(row));
            char nb[24];
            s_num(nb, sizeof(nb), (long long)p->state);   s_append(row, nb, sizeof(row));
            s_append(row, "|", sizeof(row));
            s_num(nb, sizeof(nb), (long long)p->builtin); s_append(row, nb, sizeof(row));
            s_append(row, "|", sizeof(row));
            s_num(nb, sizeof(nb), (long long)(p->size_bytes ? p->size_bytes : (unsigned long long)p->size * 1024ull));
            s_append(row, nb, sizeof(row));
            s_append(row, "|", sizeof(row));
            s_append(row, p->license, sizeof(row));
            tbl_key_str(&g_info_all, "pkg.", k, ".a", row);
            tbl_key_str(&g_info_all, "pkg.", k, ".d", p->description);
            tbl_key_str(&g_info_all, "pkg.", k, ".s", p->source);
            k++;
        }
        tbl_int(&g_info_all, "pkg.n", k);
        KpkgDaemon::JobStatus js;
        KpkgDaemon::GetStatus(&js);
        tbl_int(&g_info_all, "pkg.job.state", (int)js.state);
        tbl_int(&g_info_all, "pkg.job.op", (int)js.op);
        tbl_int(&g_info_all, "pkg.job.pct", js.percent);
        tbl_int(&g_info_all, "pkg.job.busy", KpkgDaemon::IsBusy() ? 1 : 0);
        tbl_add(&g_info_all, "pkg.job.pkg", js.package);
        tbl_add(&g_info_all, "pkg.job.msg", js.message);
    }
    MARK("clock");
    tbl_int(&g_info_all, "update.pending", SystemUpdate::HasPendingUpdate() ? 1 : 0);
    tbl_int(&g_info_all, "ntp.enabled", Sntp::Enabled() ? 1 : 0);
    tbl_int(&g_info_all, "diskguard.on", DiskGuard::On() ? 1 : 0);
    tbl_int(&g_info_all, "diskguard.lock", DiskGuard::BootLock());
    tbl_int(&g_info_all, "diskguard.refused", (int)DiskGuard::Refused());
    tbl_int(&g_info_all, "diskguard.others", DiskGuard::OtherPartitions());
    tbl_int(&g_info_all, "ntp.ago_s", Sntp::SecondsSinceSync());
    // Date & time: the zone in force ("" = manual) and the clock's own answer
    // now (so Settings can show what the desktop shows). The zone list itself
    // is the table linked into both settings builds (apps/clock_ui.h).
    tbl_add(&g_info_all, "clock.zone", TimeManager::Zone());
    tbl_int(&g_info_all, "clock.tz_minutes", UIConfig::Int("clock.tz_minutes", 0));
    tbl_int(&g_info_all, "clock.dst", UIConfig::Bool("clock.dst", false) ? 1 : 0);
    {
        int32_t off = 0; bool dst = false; const char* ab = "UTC";
        TimeManager::LocalAtUTC(TimeManager::NowUTC(), &off, &dst, &ab);
        tbl_int(&g_info_all, "clock.off_s", off);
        tbl_int(&g_info_all, "clock.dst_now", dst ? 1 : 0);
        tbl_add(&g_info_all, "clock.abbr", ab);
        DateTime lt = TimeManager::NowLocalDateTime();
        char hhmm[8];
        hhmm[0] = (char)('0' + lt.h / 10); hhmm[1] = (char)('0' + lt.h % 10); hhmm[2] = ':';
        hhmm[3] = (char)('0' + lt.m / 10); hhmm[4] = (char)('0' + lt.m % 10); hhmm[5] = 0;
        tbl_add(&g_info_all, "clock.hhmm", hhmm);
    }

    // kmemx
    tbl_int(&g_info_all, "kmemx.enabled", KMemX::IsEnabled() ? 1 : 0);
    tbl_int(&g_info_all, "kmemx.pool_pct", KMemX::PoolPct());
    tbl_int(&g_info_all, "kmemx.threshold", KMemX::Threshold());
    {
        const KMemX::Stats& ks = KMemX::GetStats();
        tbl_int(&g_info_all, "kmemx.pool_used", (long long)ks.pool_used);
        tbl_int(&g_info_all, "kmemx.pool_bytes", (long long)ks.pool_bytes);
        tbl_int(&g_info_all, "kmemx.saved", (long long)ks.bytes_saved);
    }
    tbl_int(&g_info_all, "kmemx.ratio", KMemX::RatioX100());

    // ring-3 settings cannot read the boot line
    tbl_int(&g_info_all, "set.smooth", s_contains(Kos::Cmdline(), "kurono.settings.smooth=0") ? 0 : 1);
    tbl_int(&g_info_all, "set.stats", s_contains(Kos::Cmdline(), "kurono.settings.stats=2") ? 2 : (s_contains(Kos::Cmdline(), "kurono.settings.stats=1") ? 1 : 0));
    MARK("vm");
    // linux vm
    tbl_int(&g_info_all, "vm.enabled", VMHost::Enabled() ? 1 : 0);
    tbl_int(&g_info_all, "vm.state", (int)VMHost::GetState());
    tbl_int(&g_info_all, "vm.distro", VMHost::SelectedDistro());
    tbl_int(&g_info_all, "vm.distro_cmdline", VMHost::DistroFromCmdline() ? 1 : 0);   // kurono.vmdistro= still decides
    tbl_int(&g_info_all, "vm.ram_mb", VMHost::ConfiguredRamMb());
    tbl_int(&g_info_all, "vm.generation", (long long)VMHost::Generation());
    tbl_int(&g_info_all, "vm.agent", VMHost::AgentReady() ? 1 : 0);
    tbl_int(&g_info_all, "vm.hv", (Hypervisor::IsAvailable() || VMM::IsSupported()) ? 1 : 0);
    tbl_int(&g_info_all, "vm.guests", VMM::GuestsAllowed() ? 1 : 0);
    tbl_int(&g_info_all, "vm.ram_cmdline", VMHost::RamFromCmdline() ? 1 : 0);
    {
        VMHost::Info vi; VMHost::GetInfo(&vi);
        tbl_int(&g_info_all, "vm.live_state", vi.state);
        tbl_int(&g_info_all, "vm.live_distro", vi.distro);   // the running (or last) one
        tbl_int(&g_info_all, "vm.uptime", vi.uptime_ms);
        tbl_int(&g_info_all, "vm.live_ram", vi.ram_mb);
        tbl_int(&g_info_all, "vm.agent_live", vi.agent ? 1 : 0);
        tbl_int(&g_info_all, "vm.start_pending", vi.start_pending ? 1 : 0);
        tbl_int(&g_info_all, "vm.stop_waits", VMHost::StopWaitsForBoot() ? 1 : 0);
        tbl_int(&g_info_all, "vm.loop_stopped", vi.loop_stopped ? 1 : 0);
        tbl_add(&g_info_all, "vm.error", vi.error ? vi.error : "");
    MARK("vmimg");
        const VMHost::DistroDesc* dd = VMHost::GetDistro(VMHost::SelectedDistro());
        if (dd) {
            tbl_add(&g_info_all, "vm.distro_name", dd->name);
            tbl_add(&g_info_all, "vm.distro_desc", dd->version);
            tbl_add(&g_info_all, "vm.image_name", dd->image_name);
            uint64_t img = 0;
            int why = DiskLog::GuestImage(dd->image83, nullptr, &img);
            tbl_int(&g_info_all, "vm.img_why", why);
            tbl_int(&g_info_all, "vm.img_bytes", (long long)img);
            // the guest on its own partition (LXSETUP.CFG disk=partition)
            tbl_int(&g_info_all, "vm.img_part", DiskLog::GuestIsPartition(dd->image83) ? 1 : 0);
            {
                char pg[40]; const char* pw = nullptr;
                const char* pd = DiskLog::GuestPartition(pg, sizeof(pg), &pw);
                tbl_add(&g_info_all, "vm.part_distro", pd ? pd : "");
                tbl_add(&g_info_all, "vm.part_guid", pg);
                tbl_add(&g_info_all, "vm.part_why", pw ? pw : "");
            }
        }
        tbl_int(&g_info_all, "vm.distro_count", VMHost::DistroCount());
        for (int i = 0; i < VMHost::DistroCount() && i < 4; i++) {
            const VMHost::DistroDesc* d = VMHost::GetDistro(i);
            if (!d) continue;
            tbl_key_str(&g_info_all, "vmd.", i, ".name", d->name);
            tbl_key_str(&g_info_all, "vmd.", i, ".id", d->id);
            tbl_key_str(&g_info_all, "vmd.", i, ".version", d->version);
            {   // per distro: can it start (image + kernel files)
                char k[24]; int kp = 0; const char* pre = "vmd."; while (*pre) k[kp++] = *pre++;
                k[kp++] = (char)('0' + i); const char* suf = ".inst"; while (*suf) k[kp++] = *suf++; k[kp] = 0;
                tbl_int(&g_info_all, k, VMHost::DistroInstalled(i));
            }
            tbl_key_str(&g_info_all, "vmd.", i, ".note", d->note ? d->note : "");
            tbl_key_int(&g_info_all, "vmd.", i, ".status", d->status);
        }
    MARK("own");
        // my linux: the installs found, the chosen one, its overlay (virt/ownlinux.h)
        tbl_int(&g_info_all, "own.enabled", OwnLinux::Enabled() ? 1 : 0);
        int oc = OwnLinux::Chosen();
        tbl_int(&g_info_all, "own.count", OwnLinux::Count());
        tbl_int(&g_info_all, "own.chosen", oc);
        tbl_int(&g_info_all, "own.write", OwnLinux::WriteThrough() ? 1 : 0);
        tbl_int(&g_info_all, "own.writetest", OwnLinux::WriteTestFlag() ? 1 : 0);
        tbl_int(&g_info_all, "own.running", OwnLinux::Running() ? 1 : 0);
        tbl_add(&g_info_all, "own.note", OwnLinux::Note());
        tbl_add(&g_info_all, "own.discard_msg", OwnLinux::DiscardMsg());
        tbl_add(&g_info_all, "own.action_msg", g_own_action_msg);
        tbl_int(&g_info_all, "own.old_overlay", OwnLinux::HasOldOverlay() ? 1 : 0);
        tbl_int(&g_info_all, "own.efi_in_use", OwnLinux::EfiInUse() ? 1 : 0);
        {
            uint64_t ob = 0; uint32_t och = 0;
            bool have = OwnLinux::OverlayInfo(&ob, &och);
            tbl_int(&g_info_all, "own.ovl_have", have ? 1 : 0);
            tbl_int(&g_info_all, "own.ovl_bytes", (long long)ob);
        }
        for (int i = 0; i < OwnLinux::Count() && i < 8; i++) {
            OwnLinux::Found f;
            if (!OwnLinux::Get(i, &f)) continue;
            tbl_key_str(&g_info_all, "own.", i, ".name", f.name);
            tbl_key_str(&g_info_all, "own.", i, ".partuuid", f.partuuid);
            tbl_key_str(&g_info_all, "own.", i, ".kver", f.kver);
            tbl_key_str(&g_info_all, "own.", i, ".why", f.why);
            tbl_key_int(&g_info_all, "own.", i, ".partno", f.partno);
            tbl_key_int(&g_info_all, "own.", i, ".state", f.state);
            tbl_key_int(&g_info_all, "own.", i, ".size", (long long)f.size_bytes);
            tbl_key_int(&g_info_all, "own.", i, ".dirty", f.dirty ? 1 : 0);
            tbl_key_int(&g_info_all, "own.", i, ".hibernated", f.hibernated ? 1 : 0);
            tbl_key_int(&g_info_all, "own.", i, ".stale", f.stale_overlay ? 1 : 0);
            tbl_key_int(&g_info_all, "own.", i, ".has_efi", f.has_efi ? 1 : 0);
            tbl_key_int(&g_info_all, "own.", i, ".efi_matched", f.efi_matched ? 1 : 0);
            tbl_key_str(&g_info_all, "own.", i, ".efi_dir", f.efi_dir);
            tbl_key_str(&g_info_all, "own.", i, ".efi_why", f.efi_why);
        }
    }

    MARK("backup");
    // backup and restore (system/kbackup.cpp). targets and plan lines are packed into one key
    // each: the table holds 640 entries for everything
    {
        tbl_int(&g_info_all, "grub.enabled", GrubEntry::Enabled() ? 1 : 0);
        tbl_int(&g_info_all, "grub.result", g_grub_result);
        tbl_add(&g_info_all, "grub.why", g_grub_why);
        {   // system updates
            SysUpdate::Status us;
            SysUpdate::GetStatus(&us);
            char uv[48];
            SysUpdate::RunningVersion(uv, sizeof(uv));
            tbl_int(&g_info_all, "up.busy", us.busy ? 1 : 0);
            tbl_int(&g_info_all, "up.restart", us.restart_needed ? 1 : 0);
            tbl_int(&g_info_all, "up.pct", us.pct);
            tbl_int(&g_info_all, "up.back", SysUpdate::CanGoBack() ? 1 : 0);
            tbl_add(&g_info_all, "up.msg", us.msg);
            tbl_add(&g_info_all, "up.ver", uv);
        }
        tbl_int(&g_info_all, "bk.enabled", KBackup::Enabled() ? 1 : 0);
        if (KBackup::Enabled()) {
            KBackup::Status bs; KBackup::GetStatus(&bs);
            tbl_int(&g_info_all, "bk.busy", KBackup::Busy() ? 1 : 0);
            tbl_int(&g_info_all, "bk.op", bs.op);
            tbl_int(&g_info_all, "bk.running", bs.running ? 1 : 0);
            tbl_int(&g_info_all, "bk.result", bs.result);
            tbl_int(&g_info_all, "bk.pct", bs.pct);
            tbl_int(&g_info_all, "bk.done", (long long)bs.done);
            tbl_int(&g_info_all, "bk.total", (long long)bs.total);
            tbl_int(&g_info_all, "bk.fdone", bs.files_done);
            tbl_int(&g_info_all, "bk.ftotal", bs.files_total);
            tbl_int(&g_info_all, "bk.elapsed", bs.elapsed_ms);
            tbl_int(&g_info_all, "bk.restart_needed", bs.restart_needed ? 1 : 0);
            tbl_add(&g_info_all, "bk.label", bs.label);
            tbl_add(&g_info_all, "bk.detail", bs.detail[0] ? bs.detail : g_bk_why);
            KBackup::Source so; KBackup::GetSource(&so);
            tbl_int(&g_info_all, "bk.src.valid", so.valid ? 1 : 0);
            tbl_int(&g_info_all, "bk.src.n", so.n_files);
            tbl_int(&g_info_all, "bk.src.data", (long long)so.data_bytes);
            tbl_int(&g_info_all, "bk.src.config", (long long)so.config_bytes);
            tbl_int(&g_info_all, "bk.src.guest", (long long)so.guest_bytes);
            tbl_int(&g_info_all, "bk.src.media", (long long)so.media_bytes);
            tbl_int(&g_info_all, "bk.src.login", (long long)so.login_bytes);
            tbl_int(&g_info_all, "bk.src.log", (long long)so.log_bytes);
            tbl_int(&g_info_all, "bk.src.pack", (long long)so.pack_bytes);
            tbl_int(&g_info_all, "bk.src.npack", so.n_pack);
            tbl_int(&g_info_all, "bk.src.nguest", so.guest_files);
            tbl_int(&g_info_all, "bk.src.gpa", so.guest_on_partition[0] ? 1 : 0);
            tbl_int(&g_info_all, "bk.src.gpd", so.guest_on_partition[1] ? 1 : 0);
            static KBackup::Target tg[KBackup::MAX_TARGETS];
            int nt = KBackup::Targets(tg, 10);
            tbl_int(&g_info_all, "bk.nt", nt);
            for (int i = 0; i < nt; i++) {
                char v[KSS_VAL_MAX]; v[0] = 0;
                auto addn = [&](long long x) { char t[24]; s_num(t, sizeof(t), x); s_append(v, t, sizeof(v)); s_append(v, "|", sizeof(v)); };
                auto adds = [&](const char* x) { s_append(v, x, sizeof(v)); s_append(v, "|", sizeof(v)); };
                adds(tg[i].dev_name); addn(tg[i].part_no); addn((long long)tg[i].size_bytes); addn((long long)tg[i].free_bytes);
                addn(tg[i].kind); addn(tg[i].removable ? 1 : 0); addn(tg[i].has_backup ? 1 : 0); addn((long long)tg[i].backup_bytes);
                adds(tg[i].fs); adds(tg[i].label);
                tbl_key_str(&g_info_all, "bk.t.", i, ".a", v);
                v[0] = 0;
                adds(tg[i].backup_when); adds(tg[i].model); adds(tg[i].why);
                tbl_key_str(&g_info_all, "bk.t.", i, ".b", v);
            }
            static KBackup::Plan plan;
            KBackup::GetPlan(g_bk_planopt, &plan);
            tbl_int(&g_info_all, "bk.pl.valid", plan.valid ? 1 : 0);
            if (plan.valid) {
                tbl_int(&g_info_all, "bk.pl.can", plan.can_restore ? 1 : 0);
                tbl_int(&g_info_all, "bk.pl.blocked", plan.blocked ? 1 : 0);
                tbl_add(&g_info_all, "bk.pl.created", plan.created);
                tbl_add(&g_info_all, "bk.pl.kernel", plan.kernel);
                tbl_int(&g_info_all, "bk.pl.samek", plan.same_kernel ? 1 : 0);
                tbl_int(&g_info_all, "bk.pl.samep", plan.same_partition ? 1 : 0);
                tbl_int(&g_info_all, "bk.pl.nfiles", plan.n_files);
                tbl_int(&g_info_all, "bk.pl.nok", plan.n_ok);
                tbl_int(&g_info_all, "bk.pl.nbad", plan.n_bad);
                tbl_int(&g_info_all, "bk.pl.new", plan.n_new);
                tbl_int(&g_info_all, "bk.pl.repl", plan.n_replace);
                tbl_int(&g_info_all, "bk.pl.keep", plan.n_keep);
                tbl_int(&g_info_all, "bk.pl.refused", plan.n_refused);
                tbl_int(&g_info_all, "bk.pl.write", (long long)plan.write_bytes);
                tbl_int(&g_info_all, "bk.pl.free", (long long)plan.free_bytes);
                tbl_int(&g_info_all, "bk.pl.short", (long long)plan.short_bytes);
                tbl_int(&g_info_all, "bk.pl.guestb", (long long)plan.guest_bytes);
                tbl_int(&g_info_all, "bk.pl.mediab", (long long)plan.media_bytes);
                tbl_int(&g_info_all, "bk.pl.hasg", plan.has_guests ? 1 : 0);
                tbl_int(&g_info_all, "bk.pl.hasl", plan.has_logins ? 1 : 0);
                tbl_int(&g_info_all, "bk.pl.hasm", plan.has_media ? 1 : 0);
                tbl_int(&g_info_all, "bk.pl.haso", plan.has_logs ? 1 : 0);
                tbl_int(&g_info_all, "bk.pl.newer", plan.n_newer_local);
                tbl_int(&g_info_all, "bk.pl.packmiss", plan.n_pack_missing);
                tbl_int(&g_info_all, "bk.pl.n", plan.n_lines);
                for (int i = 0; i < plan.n_lines; i++) {
                    char v[KSS_VAL_MAX]; v[0] = (char)('0' + plan.lines[i].sev); v[1] = '|'; v[2] = 0;
                    s_append(v, plan.lines[i].text, sizeof(v));
                    tbl_key_str(&g_info_all, "bk.pl.", i, "", v);
                }
            }
        }
    }

    MARK("lg");
    // the linux download job
    {
        LinuxGet::Status ls; LinuxGet::GetStatus(&ls);
        tbl_int(&g_info_all, "lg.enabled", LinuxGet::Enabled() ? 1 : 0);
        tbl_int(&g_info_all, "lg.busy", LinuxGet::Busy() ? 1 : 0);
        tbl_int(&g_info_all, "lg.running", ls.running ? 1 : 0);
        tbl_int(&g_info_all, "lg.phase", ls.phase);
        tbl_int(&g_info_all, "lg.distro", ls.distro);
        tbl_int(&g_info_all, "lg.guest_ok", ls.guest_ok ? 1 : 0);
        tbl_int(&g_info_all, "lg.fw_ok", ls.fw_ok ? 1 : 0);
        tbl_int(&g_info_all, "lg.bytes", (long long)ls.bytes);
        tbl_int(&g_info_all, "lg.rate", (long long)ls.rate);
        tbl_int(&g_info_all, "lg.pct", ls.pct);
        tbl_int(&g_info_all, "lg.step", ls.step);
        tbl_int(&g_info_all, "lg.steps", ls.steps);
        tbl_int(&g_info_all, "lg.fw_files", ls.fw_files);
        tbl_int(&g_info_all, "lg.phase_done", (long long)ls.phase_done);
        tbl_int(&g_info_all, "lg.phase_total", (long long)ls.phase_total);
        tbl_int(&g_info_all, "lg.elapsed", (long long)ls.elapsed_ms);
        tbl_add(&g_info_all, "lg.label", ls.label);
        tbl_add(&g_info_all, "lg.detail", ls.detail);
    }
    // the optional graphics pack (system/gfx_pack.cpp)
    {
        GfxPack::Info gi = GfxPack::State();
        tbl_int(&g_info_all, "gfx.needed", GfxPack::Needed() ? 1 : 0);
        tbl_int(&g_info_all, "gfx.phase", gi.phase);
        tbl_int(&g_info_all, "gfx.kind", gi.kind);
        tbl_int(&g_info_all, "gfx.pct", gi.pct);
        tbl_int(&g_info_all, "gfx.size", (long long)gi.size_bytes);
        tbl_int(&g_info_all, "gfx.dldone", (long long)gi.dl_done);
        tbl_int(&g_info_all, "gfx.dltotal", (long long)gi.dl_total);
        tbl_add(&g_info_all, "gfx.version", gi.version);
        tbl_add(&g_info_all, "gfx.label", gi.label);
        tbl_add(&g_info_all, "gfx.why", gi.why);
        tbl_add(&g_info_all, "gfx.kindname", GfxPack::KindName());
        tbl_int(&g_info_all, "gfx.firstboot", GfxPack::FirstBootDefault() ? 1 : 0);
    }

    MARK("outputs");
    // displays and outputs
    tbl_int(&g_info_all, "out.count", Outputs::Total());
    tbl_int(&g_info_all, "out.multi", Outputs::Multi() ? 1 : 0);
    tbl_int(&g_info_all, "out.active", Graphics::MultiActive() ? 1 : 0);
    for (int i = 0; i < Outputs::Total() && i < OUTPUT_MAX; i++) {
        const Output* o = Outputs::Get(i);
        if (!o) continue;
        tbl_key_str(&g_info_all, "out.", i, ".name", o->name);
        tbl_key_int(&g_info_all, "out.", i, ".present", o->present ? 1 : 0);
        tbl_key_int(&g_info_all, "out.", i, ".connected", o->connected ? 1 : 0);
        tbl_key_int(&g_info_all, "out.", i, ".x", o->x);
        tbl_key_int(&g_info_all, "out.", i, ".y", o->y);
        tbl_key_int(&g_info_all, "out.", i, ".w", o->w);
        tbl_key_int(&g_info_all, "out.", i, ".h", o->h);
        tbl_key_int(&g_info_all, "out.", i, ".pw", o->pw);
        tbl_key_int(&g_info_all, "out.", i, ".ph", o->ph);
        tbl_key_int(&g_info_all, "out.", i, ".ax", o->ax);
        tbl_key_int(&g_info_all, "out.", i, ".ay", o->ay);
        tbl_key_int(&g_info_all, "out.", i, ".mhz", (long long)o->refresh_mhz);
        tbl_key_int(&g_info_all, "out.", i, ".bright", DisplayChange::Brightness(i));
        tbl_key_int(&g_info_all, "out.", i, ".phys", (long long)o->phys);
    }
    tbl_int(&g_info_all, "disp.left", DisplayChange::Left());
    tbl_int(&g_info_all, "disp.seq", DisplayChange::Seq());
    tbl_int(&g_info_all, "disp.ans", (int)DisplayChange::Result());
    tbl_int(&g_info_all, "disp.modes", DisplayManager::GetBackend() == DISPLAY_BACKEND_BGA || DisplayManager::GetBackend() == DISPLAY_BACKEND_VIRTIO_GPU ? 1 : 0);
    {
        DisplayMode modes[DISPLAY_MODE_COUNT];
        int mc = 0;
        if (!DisplayManager::GetSupportedModes(modes, DISPLAY_MODE_COUNT, &mc)) mc = 0;
        tbl_int(&g_info_all, "mode.count", mc);
        for (int i = 0; i < mc && i < DISPLAY_MODE_COUNT; i++) {
            tbl_key_int(&g_info_all, "mode.", i, ".w", (long long)modes[i].width);
            tbl_key_int(&g_info_all, "mode.", i, ".h", (long long)modes[i].height);
            tbl_key_int(&g_info_all, "mode.", i, ".bpp", modes[i].bpp);
            tbl_key_int(&g_info_all, "mode.", i, ".refresh", modes[i].refresh_rate);
        }
    }
    tbl_int(&g_info_all, "fpc.mode", (int)FramePacer::Mode());
    tbl_int(&g_info_all, "fpc.current", (int)FramePacer::CurrentHz());
    tbl_int(&g_info_all, "fpc.cap", (int)FramePacer::CapHz());
    tbl_int(&g_info_all, "fpc.cmdline", (int)FramePacer::CmdlineHz());
    tbl_int(&g_info_all, "fpc.panel", (int)FramePacer::PanelHz());
    tbl_add(&g_info_all, "fpc.source", FramePacer::PanelSource());
    // external pipe b monitor: current hardware rate + the edid rates it
    // offers at the native resolution (comma separated, ascending).
    {
        tbl_int(&g_info_all, "dp.hz", (int)IntelModeset::CurrentHz());
        uint64_t dp_phys = 0; int dp_w = 0, dp_h = 0; uint32_t dp_pitch = 0;
        bool lit = IntelModeset::GetOutput(&dp_phys, &dp_w, &dp_h, &dp_pitch);
        tbl_int(&g_info_all, "dp.lit", lit ? 1 : 0);
        tbl_int(&g_info_all, "dp.phys", lit ? (long long)dp_phys : 0);
        tbl_int(&g_info_all, "dp.w", dp_w);
        tbl_int(&g_info_all, "dp.h", dp_h);
        tbl_int(&g_info_all, "dp.pitch", (long long)dp_pitch);
        uint32_t rates[8];
        int n = IntelModeset::Rates(rates, 8);
        char rb[64]; int pos = 0; rb[0] = 0;
        for (int i = 0; i < n && pos < (int)sizeof(rb) - 8; i++) {
            char nb[12]; int k = 0;
            uint32_t v = rates[i];
            do { nb[k++] = (char)('0' + v % 10); v /= 10; } while (v);
            if (pos && pos < (int)sizeof(rb) - 1) rb[pos++] = ',';
            while (k) rb[pos++] = nb[--k];
        }
        rb[pos] = 0;
        tbl_add(&g_info_all, "dp.rates", rb);
    }

    MARK("usb");
    // usb and drivers
    tbl_int(&g_info_all, "usb.detected", USB::IsDetected() ? 1 : 0);
    tbl_int(&g_info_all, "usb.ports", USB::GetPortCount());
    int dc = USB::GetDeviceCount();
    tbl_int(&g_info_all, "usb.count", dc);
    for (int i = 0; i < dc && i < 16; i++) {
        const USBDeviceInfo* d = USB::GetDevice(i);
        if (!d) continue;
        tbl_key_int(&g_info_all, "usb.", i, ".conn", d->connected ? 1 : 0);
        tbl_key_str(&g_info_all, "usb.", i, ".man", d->manufacturer);
        tbl_key_str(&g_info_all, "usb.", i, ".prod", d->product);
        tbl_key_int(&g_info_all, "usb.", i, ".port", d->port);
        tbl_key_int(&g_info_all, "usb.", i, ".speed", d->speed);
    }
    LinuxDriver* drv = LinuxDriverFramework::GetDrivers();
    int drvn = LinuxDriverFramework::GetDriverCount();
    tbl_int(&g_info_all, "drv.count", drvn);
    for (int i = 0; i < drvn && i < 48 && drv; i++) {
        tbl_key_str(&g_info_all, "drv.", i, ".name", drv[i].name);
        tbl_key_str(&g_info_all, "drv.", i, ".desc", drv[i].description);
        tbl_key_str(&g_info_all, "drv.", i, ".ver", drv[i].version);
        tbl_key_int(&g_info_all, "drv.", i, ".cat", drv[i].category);
        tbl_key_int(&g_info_all, "drv.", i, ".state", drv[i].state);
        tbl_key_int(&g_info_all, "drv.", i, ".bound", drv[i].bound ? 1 : 0);
    }
    MARK("kdrv");
    {   // every driver (kld containers and native) with state and last reason
        int kn = KDriver::InfoCount();
        if (kn > 80) kn = 80;
        tbl_int(&g_info_all, "kdrv.count", kn);
        bool busy = KDriver::Busy();
        int lst = -1; char lmsg[256]; KDriver::LastResult(&lst, lmsg, (int)sizeof(lmsg), nullptr, 0);
        tbl_int(&g_info_all, "kdrv.busy", busy ? 1 : 0);
        tbl_int(&g_info_all, "kdrv.last_status", lst);
        tbl_add(&g_info_all, "kdrv.last_msg", lmsg);
        for (int i = 0; i < kn; i++) {
            char pl[24], fam[24], dev[48], stt[24], rsn[128]; bool can = false;
            if (!KDriver::InfoAt(i, pl, sizeof(pl), fam, sizeof(fam), dev, sizeof(dev),
                                 stt, sizeof(stt), rsn, sizeof(rsn), &can)) continue;
            tbl_key_str(&g_info_all, "kdrv.", i, ".plain", pl);
            tbl_key_str(&g_info_all, "kdrv.", i, ".family", fam);
            tbl_key_str(&g_info_all, "kdrv.", i, ".device", dev);
            tbl_key_str(&g_info_all, "kdrv.", i, ".state", stt);
            tbl_key_str(&g_info_all, "kdrv.", i, ".reason", rsn);
            tbl_key_int(&g_info_all, "kdrv.", i, ".can", can ? 1 : 0);
        }
    }
    MARK("hw");
    {   // hardware start guard
        tbl_int(&g_info_all, "hw.count", HwTrial::Count());
        for (int i = 0; i < HwTrial::Count() && i < 16; i++) {
            HwTrial::St st;
            HwTrial::GetState(HwTrial::NameAt(i), &st);
            tbl_key_str(&g_info_all, "hw.", i, ".name", HwTrial::NameAt(i));
            tbl_key_str(&g_info_all, "hw.", i, ".human", HwTrial::HumanName(i));
            tbl_key_int(&g_info_all, "hw.", i, ".enabled", st.enabled ? 1 : 0);
            tbl_key_int(&g_info_all, "hw.", i, ".marked", st.marked ? 1 : 0);
            tbl_key_int(&g_info_all, "hw.", i, ".retry", st.retry ? 1 : 0);
            tbl_key_int(&g_info_all, "hw.", i, ".running", st.running ? 1 : 0);
            tbl_key_int(&g_info_all, "hw.", i, ".watching", st.watching ? 1 : 0);
            tbl_key_int(&g_info_all, "hw.", i, ".waiting", st.waiting ? 1 : 0);
            tbl_key_int(&g_info_all, "hw.", i, ".ok", st.ok ? 1 : 0);
            tbl_key_int(&g_info_all, "hw.", i, ".failed", st.failed ? 1 : 0);
            tbl_key_int(&g_info_all, "hw.", i, ".flagset", st.flag_set ? 1 : 0);
            tbl_key_int(&g_info_all, "hw.", i, ".flagon", st.flag_on ? 1 : 0);
            tbl_key_int(&g_info_all, "hw.", i, ".guardoff", st.guard_off ? 1 : 0);
            tbl_key_int(&g_info_all, "hw.", i, ".safeboot", st.safe_boot ? 1 : 0);
            tbl_key_int(&g_info_all, "hw.", i, ".storeok", st.store_ok ? 1 : 0);
            tbl_key_str(&g_info_all, "hw.", i, ".reason", st.reason);
        }
    }
    {   // bluetooth adapter and devices for Settings > Bluetooth
        KldBt::BtStatus st;
        KldBt::GetStatus(&st);
        tbl_int(&g_info_all, "bt.enabled", st.enabled ? 1 : 0);
        tbl_int(&g_info_all, "bt.ready", st.ready ? 1 : 0);
        tbl_int(&g_info_all, "bt.powered", st.powered ? 1 : 0);
        tbl_int(&g_info_all, "bt.scanning", st.scanning ? 1 : 0);
        tbl_key_str(&g_info_all, "bt.", 0, ".local", st.local);
        tbl_int(&g_info_all, "bt.count", st.dev_count);
        for (int i = 0; i < st.dev_count && i < 16; i++) {
            const KldBt::BtDevInfo& d = st.devs[i];
            tbl_key_str(&g_info_all, "bt.dev.", i, ".addr", d.addr);
            tbl_key_str(&g_info_all, "bt.dev.", i, ".name", d.name);
            tbl_key_int(&g_info_all, "bt.dev.", i, ".type", d.type);
            tbl_key_int(&g_info_all, "bt.dev.", i, ".rssi", d.rssi);
            tbl_key_int(&g_info_all, "bt.dev.", i, ".paired", d.paired ? 1 : 0);
            tbl_key_int(&g_info_all, "bt.dev.", i, ".connected", d.connected ? 1 : 0);
            tbl_key_int(&g_info_all, "bt.dev.", i, ".battery", d.battery);
        }
        tbl_int(&g_info_all, "bt.prompt", st.prompt);
        tbl_key_str(&g_info_all, "bt.", 0, ".prompt_addr", st.prompt_addr);
        tbl_key_str(&g_info_all, "bt.", 0, ".error", st.error);
        tbl_int(&g_info_all, "bt.prompt_value", (int)st.prompt_value);
    }
    {   // kurono.dndtest=fill: say how big the table really is on this boot.
        static bool once = false;
        if (!once && s_contains(Kos::Cmdline(), "kurono.dndtest=fill")) {
            once = true;
            SerialLogger::Log("[dndtest] info table: ");
            SerialLogger::LogDec((int)g_info_all.count);
            SerialLogger::Log(" keys, history ");
            SerialLogger::LogDec(NotificationManager::HistoryCount());
            SerialLogger::Log(", KSS_INFO_MAX ");
            SerialLogger::LogDec(KSS_INFO_MAX);
            SerialLogger::Log("\r\n");
        }
    }
}

// the info table is built on its own kernel process, without the big lock and with
// interrupts on, so the client's send does not hold other cpus behind disk walks.
// kurono.settings.smooth=0 builds it in the request again.
static Table g_pub[2];
static volatile int g_pub_idx = -1;
static volatile uint32_t g_info_asked = 0;

static void info_worker() {
    uint32_t last = 0;
    for (;;) {
        uint32_t now = Timer::GetRealMs();
        uint32_t asked = __atomic_load_n(&g_info_asked, __ATOMIC_RELAXED);
        bool want = asked && now - asked < 3000u && now - last > 500u;
        if (g_pub_idx < 0 || g_info_dirty || want) {
            g_info_dirty = false;
            build_info();
            int n = g_pub_idx == 0 ? 1 : 0;
            g_pub[n] = g_info_all;
            __atomic_store_n(&g_pub_idx, n, __ATOMIC_RELEASE);
            last = Timer::GetRealMs();
        }
        Scheduler::SleepMs(asked && now - asked < 3000u ? 20 : 200);
    }
}

// socket server
uint8_t g_rx[UnixSocket::UNIX_SVC_SLOTS][sizeof(KssReq)];
int g_rx_len[UnixSocket::UNIX_SVC_SLOTS];
bool g_init = false;

void send_reply(int sd, bool ok, const char* why) {
    KssReply rp;
    rp.magic = KSS_REPLY_MAGIC;
    rp.ok = ok ? 1 : 0;
    s_copy(rp.why, why, sizeof(rp.why));
    UnixSocket::KernelInject(sd, &rp, (int)sizeof(rp));
}

void send_table(int sd, const Table* t, uint32_t start) {
    g_wire.magic = KSS_TABLE_MAGIC;
    uint32_t n = 0;
    for (uint32_t i = start; i < t->count && n < KSS_ENTRY_MAX; i++, n++)
        g_wire.entries[n] = t->entries[i];
    g_wire.count = n;
    UnixSocket::KernelInject(sd, &g_wire, (int)sizeof(KssTable));
}

bool wifi_action_sync(const KssReq& r) {
    if (s_eq(r.action, "wifi.enable")) return WiFi::Enable();
    if (s_eq(r.action, "wifi.disable")) return WiFi::Disable();
    if (s_eq(r.action, "wifi.scan")) return WiFi::Scan();
    if (s_eq(r.action, "wifi.disconnect")) return WiFi::Disconnect();
    if (s_eq(r.action, "wifi.connect")) {
        bool ok = WiFi::Connect(r.key, r.val);
        volatile char* v = (volatile char*)r.val;   // the passphrase is not kept
        for (int i = 0; i < KSS_VAL_MAX; i++) v[i] = 0;
        return ok;
    }
    if (s_eq(r.action, "wifi.forget")) return WiFi::Forget(r.key);
    if (s_eq(r.action, "wifi.autojoin")) return WiFi::SetAutoJoin(r.key, r.uval != 0);
    return false;
}

bool peer_is_settings_app(int sd) {
    UnixSocket::Credentials cr, wr;
    memset(&cr, 0, sizeof(cr));
    memset(&wr, 0, sizeof(wr));
    if (UnixSocket::GetPeerCred(sd, &cr) != 0) return false;
    if (UnixSocket::GetMessageWriter(sd, &wr) != 0) return false;
    if (wr.pid != cr.pid) return false;
    char pex[128];
    memset(pex, 0, sizeof(pex));
    if (UnixSocket::GetPeerExe(sd, pex, (int)sizeof(pex)) != 0) return false;
    if (!s_eq(pex, "/system/apps/settings")) return false;
    Process* proc = Scheduler::FindProcessByPid(wr.pid);
    if (!proc) return false;
    if (LinuxSyscall::PreloadedByTask(proc)) return false;
    if (LinuxSyscall::TracedByTask(proc)) return false;
    return s_eq(proc->exe_path, "/system/apps/settings");
}

// the table decides; the real Settings app counts as the person's own click.
bool settings_action_allowed(int sd, const char* action, const char* detail) {
    UnixSocket::Credentials wr;
    memset(&wr, 0, sizeof(wr));
    if (UnixSocket::GetMessageWriter(sd, &wr) != 0) return false;
    return AdminGate::AuthorizeSettingsAction(wr.pid, wr.uid, peer_is_settings_app(sd), action, detail);
}

void handle(int sd, KssReq& r) {
    if (r.magic != KSS_MAGIC) {
        send_reply(sd, false, "bad magic");
        return;
    }
    if (r.kind == KSS_GET_CFG) {
        SpinLockGuard g(g_lock);
        build_cfg();
        send_reply(sd, true, "ok");
        send_table(sd, &g_cfg_all, 0);
        return;
    }
    if (r.kind == KSS_GET_INFO && g_info_worker) {
        // answer from the last published table: nothing is built under the caller's locks
        __atomic_store_n(&g_info_asked, Timer::GetRealMs() | 1u, __ATOMIC_RELAXED);
        SpinLockGuard g(g_lock);
        int k = __atomic_load_n(&g_pub_idx, __ATOMIC_ACQUIRE);
        send_reply(sd, k >= 0, k >= 0 ? "ok" : "not ready");
        if (k >= 0) send_table(sd, &g_pub[k], r.uval);
        return;
    }
    if (r.kind == KSS_GET_INFO) {
        SpinLockGuard g(g_lock);
        static uint32_t built_ms = 0;
        static bool built = false;
        uint32_t now = Timer::GetRealMs();
        if (!built || g_info_dirty || now - built_ms > 500u) {
            build_info(); built_ms = now; built = true; g_info_dirty = false;
        }
        send_reply(sd, true, "ok");
        send_table(sd, &g_info_all, r.uval);
        return;
    }
    if (r.kind == KSS_GET_MIXER) {
        // fresh every request (no 500 ms cache): the ~20 Hz meter poll. (mixer)
        // ival=1: the sound page shows the microphone's level. only Settings may turn that on
        const int mic = r.ival == 1 && peer_is_settings_app(sd) ? AudioDevices::InputLevel() : -1;
        SpinLockGuard g(g_lock);
        build_mixer();
        if (mic >= 0) tbl_int(&g_mixer_all, "audio.mic.level", mic);
        send_reply(sd, true, "ok");
        send_table(sd, &g_mixer_all, r.uval);
        return;
    }
    if (r.kind == KSS_SET) {
        const KeyRule* rule = rule_for(r.key);
        for (int i = 0; rule && i < KSS_KEY_MAX && r.key[i]; i++)   // one key, one line in ui.conf
            if ((unsigned char)r.key[i] <= ' ' || r.key[i] == '=') rule = nullptr;
        if (!rule) { send_reply(sd, false, "unknown key"); return; }
        char key[KSS_KEY_MAX], val[KSS_VAL_MAX];
        s_copy(key, r.key, sizeof(key));
        s_copy(val, r.val, sizeof(val));
        if (!validate(rule, val)) { send_reply(sd, false, "invalid value"); return; }
        // ui.conf stores values in 48-byte slots (UIConfig::MAX_VAL_LEN). a longer
        // exclude list would be cut mid-folder name and exclude the wrong folder,
        // so refuse it rather than truncate.
        if (s_eq(key, "search.exclude") && s_len(val) >= 48) {
            send_reply(sd, false, "too long (max 47 characters)");
            return;
        }
        // my linux write-through writes to the user's installed system: an administrator only
        if (s_eq(key, "linux.own.write") && (s_eq(val, "1") || s_eq(val, "true")) &&
            !AdminGate::Authorize("system settings", "let My Linux write to the installed Linux")) {
            send_reply(sd, false, "denied");
            return;
        }
        // the distro choice also switches a running guest and drops kurono.vmdistro (vm_host.cpp)
        if (s_eq(key, "linux.distro")) { if (!VMHost::SelectDistro(val)) { send_reply(sd, false, "distribution not available"); return; } }
        else UIConfig::Set(key, val, true);
        g_info_dirty = true;
        // an index setting changed: let the worker refresh now instead of at
        // its next 45 s pass.
        if (s_prefix(key, "search.")) SearchIndex::RequestRescan();
        send_reply(sd, true, "ok");
        return;
    }
    if (r.kind == KSS_ACTION) {
        char a[KSS_KEY_MAX];
        s_copy(a, r.action, sizeof(a));
        const char* detail = s_eq(a, "user.add") ? r.key : a;
        // the approval prompt reads "kpkg install curl" rather than the action key
        char pkg_detail[96];
        if (s_prefix(a, "pkg.")) {
            s_copy(pkg_detail, "kpkg ", sizeof(pkg_detail));
            s_append(pkg_detail, a + 4, sizeof(pkg_detail));
            if (r.arg[0]) { s_append(pkg_detail, " ", sizeof(pkg_detail)); s_append(pkg_detail, r.arg, sizeof(pkg_detail)); }
            detail = pkg_detail;
        }
        if (s_eq(a, "lg.start") && (r.uval & LinuxGet::F_REBUILD))
            detail = "erase and rebuild the Linux guest";
        // security/action_table.h says what asks and what does not; an unknown action asks
        if (!settings_action_allowed(sd, a, detail)) {
            send_reply(sd, false, "denied");
            return;
        }
        if (s_eq(a, "askadmin.set")) {   // turning it off asks, on is free
            bool ok = AdminGate::SetAsking(r.uval != 0);
            g_info_dirty = true;
            send_reply(sd, ok, ok ? "ok" : "denied");
            return;
        }
        // camera and microphone. every program can reach this socket: taking away is free, giving (and forgetting
        // a no) needs an administrator, or an app would answer its own question here. done at once, not queued:
        // an "off" is never lost and an old "on" never lands after it.
        if (s_eq(a, "cam.set") || s_eq(a, "mic.set")) {
            const bool cam = s_eq(a, "cam.set"), on = r.uval != 0;
            Privacy::Store& st = cam ? VideoDev::Answers() : MicPrivacy::Answers();
            const uint32_t offs = st.OffCount();
            if (on && !st.Enabled()) {
                if (!AdminGate::Authorize("system settings", cam ? "turn the camera on" : "turn the microphone on")) {
                    send_reply(sd, false, "denied");
                    return;
                }
                if (st.OffCount() != offs) { send_reply(sd, false, "turned off meanwhile"); return; }
            } else if (on) { send_reply(sd, true, "ok"); return; }
            if (cam) VideoDev::SetEnabled(on); else MicPrivacy::SetEnabled(on);
            g_info_dirty = true;
            send_reply(sd, true, "ok");
            return;
        }
        if (s_eq(a, "cam.app") || s_eq(a, "mic.app")) {
            const bool cam = s_eq(a, "cam.app");
            char path[Privacy::PATH];
            Privacy::RealFile(r.arg, path);            // the administrator is shown the real file
            auto set = [&](bool authorized) {
                return cam ? VideoDev::SetAppVerdict(path, r.ival, authorized)
                           : MicPrivacy::Answers().SetApp(path, r.ival, authorized);
            };
            int rc = set(false);
            if (rc == -1) {
                char d[240];
                s_copy(d, r.ival > 0 ? "let an app use the " : "forget the no for the ", sizeof(d));
                s_append(d, cam ? "camera: " : "microphone: ", sizeof(d));
                s_append(d, path, sizeof(d));
                if (AdminGate::Authorize("system settings", d)) rc = set(true);
            }
            g_info_dirty = true;
            send_reply(sd, rc == 0, rc == 0 ? "ok" : rc == -1 ? "denied" : "refused");
            return;
        }
        // the disk write guard: on is free, off needs an administrator; a boot
        // option locks it either way (drivers/diskguard.h)
        if (s_eq(a, "diskguard.set")) {
            bool on = r.uval != 0;
            if (!on && DiskGuard::On() && !AdminGate::Authorize("system settings", "turn the disk write guard off")) {
                send_reply(sd, false, "denied");
                return;
            }
            bool ok = DiskGuard::SetEnabled(on);
            send_reply(sd, ok, ok ? "ok" : "a boot option locks it");
            return;
        }
        if (s_eq(a, "user.add")) {
            bool ok = UserManager::AddUser(r.key, r.val);
            send_reply(sd, ok, ok ? "ok" : "could not create the account");
            return;
        }
        if (s_eq(a, "user.picture")) {   // the signed-in person's own, nobody else's
            bool ok = UserManager::GetCurrentUserIndex() >= 0 && UserManager::SetPicture(UserManager::GetCurrentUsername(), r.ival, r.arg);
            g_info_dirty = true;
            send_reply(sd, ok, ok ? "ok" : "refused");
            return;
        }
        if (s_eq(a, "user.name")) {   // what the signed-in person is called; the name to sign in with stays
            bool ok = UserManager::GetCurrentUserIndex() >= 0 && UserManager::SetDisplayName(UserManager::GetCurrentUsername(), r.arg);
            g_info_dirty = true;
            send_reply(sd, ok, ok ? "ok" : "refused");
            return;
        }
        if (s_eq(a, "datafs.move")) {   // asks for an administrator itself
            bool ok = storage_move_start();
            send_reply(sd, ok, ok ? "ok" : "refused");
            return;
        }
        if (s_eq(a, "datafs.grow")) {   // asks for an administrator itself
            bool ok = storage_grow_start(r.uval);
            send_reply(sd, ok, ok ? "ok" : "refused");
            return;
        }
        if (s_eq(a, "store.make")) {   // asks for an administrator itself
            bool ok = storage_store_make();
            send_reply(sd, ok, ok ? "ok" : "refused");
            return;
        }
        if (s_eq(a, "boot.recovery")) {
            send_reply(sd, true, "ok");
            RecoveryRestart();
            return;
        }
        if (s_eq(a, "user.setadmin")) {
            bool ok = UserManager::SetAdmin(r.key, r.uval != 0);
            send_reply(sd, ok, ok ? "ok" : "refused");
            return;
        }
        // the old password proves it is the account owner; no gate needed. the
        // request buffer is wiped once it is used.
        if (s_eq(a, "user.passwd")) {
            char v[KSS_VAL_MAX];
            s_copy(v, r.val, sizeof(v));
            int nl = 0;
            while (v[nl] && v[nl] != '\n') nl++;
            bool ok = false;
            if (v[nl] == '\n') {
                v[nl] = 0;
                ok = UserManager::ChangePassword(r.key, v, v + nl + 1);
            }
            volatile char* w = v;
            for (int i = 0; i < KSS_VAL_MAX; i++) w[i] = 0;
            volatile char* rv = (volatile char*)r.val;
            for (int i = 0; i < KSS_VAL_MAX; i++) rv[i] = 0;
            send_reply(sd, ok, ok ? "ok" : "refused");
            return;
        }
        // the KSA switch. it goes through the KEN policy call, which asks for the password
        // to turn KSA off. the admin prompt is never used here, since that prompt is what
        // is being switched. the request buffer is wiped afterwards.
        if (s_eq(a, "ksa.set")) {
            char pw[KSS_VAL_MAX];
            s_copy(pw, r.val, sizeof(pw));
            char why[64]; why[0] = 0;
            bool ok = KEN::SetKsaEnabled(KEN::GetCurrentSession(), r.uval != 0, pw, why, sizeof(why));
            volatile char* w = pw;
            for (int i = 0; i < KSS_VAL_MAX; i++) w[i] = 0;
            volatile char* rv = (volatile char*)r.val;
            for (int i = 0; i < KSS_VAL_MAX; i++) rv[i] = 0;
            send_reply(sd, ok, ok ? "ok" : (why[0] ? why : "refused"));
            return;
        }
        if (s_eq(a, "pkg.sync")) {
            queue_action(r);
            send_reply(sd, true, "queued");
            return;
        }
        if (s_prefix(a, "wifi.")) {
            bool ok = wifi_action_sync(r);
            send_reply(sd, ok, ok ? "ok" : "wifi refused");
            return;
        }
        if (s_eq(a, "audio.volume") || s_eq(a, "audio.mute")) {
            apply_action(r);
            send_reply(sd, true, "ok");
            return;
        }
        // Date & time: the zone and manual offset act on the live clock right here.
        if (s_eq(a, "clock.zone") || s_eq(a, "clock.offset")) {
            apply_action(r);
            send_reply(sd, true, "ok");
            return;
        }
        // clock app: alarms/timers/world clock/ringing. applied right here (the
        // mutators only touch the service's own data and its state file), so the
        // reply reports whether it was accepted; the app re-reads the snapshot. (clock-ds)
        if (s_prefix(a, "clock.")) {
            bool ok = AlarmService::HandleAction(r);
            send_reply(sd, ok, ok ? "ok" : "clock action refused");
            return;
        }
        queue_action(r);
        send_reply(sd, true, "queued");
        return;
    }
    send_reply(sd, false, "bad kind");
}

// connections the service accepted, so Pump can close the ones whose client hung up:
// nothing else ever closed them, one leaked socket (and its 64 kb ring) per request
// connection until new sds passed UNIX_SVC_SLOTS and every request was dropped.
volatile uint8_t g_live[UnixSocket::UNIX_SVC_SLOTS];

void svc_on_connect(int server_sd, int new_sd, void* user) {
    (void)server_sd; (void)user;
    if (new_sd >= 0 && new_sd < UnixSocket::UNIX_SVC_SLOTS) { g_rx_len[new_sd] = 0; g_live[new_sd] = 1; }
}

void svc_on_data(int sd, const uint8_t* data, int len, void* user) {
    (void)user;
    if (sd < 0 || sd >= UnixSocket::UNIX_SVC_SLOTS || !data || len <= 0) return;
    int have = g_rx_len[sd];
    if (have < 0 || have >= (int)sizeof(KssReq)) have = 0;
    for (int i = 0; i < len; i++) {
        g_rx[sd][have++] = data[i];
        if (have < (int)sizeof(KssReq)) continue;
        KssReq r;
        for (int k = 0; k < (int)sizeof(KssReq); k++) ((uint8_t*)&r)[k] = g_rx[sd][k];
        have = 0;
        r.key[KSS_KEY_MAX - 1] = 0;
        r.val[KSS_VAL_MAX - 1] = 0;
        r.action[KSS_KEY_MAX - 1] = 0;
        r.arg[KSS_ARG_MAX - 1] = 0;
        {   // [setreq]: a request that took long inside the sender's call (kurono.settings.stats=1)
            uint64_t t0 = BuildClock::us();
            handle(sd, r);
            uint64_t d = BuildClock::us() - t0;
            if (d > 5000 && s_contains(Kos::Cmdline(), "kurono.settings.stats=")) {
                SerialLogger::Log("[setreq] kind="); SerialLogger::LogDec((int)r.kind); SerialLogger::Log(" us="); SerialLogger::LogDec((int)d); SerialLogger::Log("\r\n");
            }
        }
    }
    g_rx_len[sd] = have;
}

}  // namespace

namespace SettingsService {

void Init() {
    if (g_init) return;
    KVFS::Mkdirs("/system/run/user/1000");
    KVFS::Mkdirs("/system/share/kurono");
    // the appearance page draws real wallpaper thumbnails from these files.
    for (int i = 0; i < 2; i++) {
        int w = 0, h = 0;
        const uint8_t* px = Desktop::BuiltinWallpaperRGBA(i, &w, &h);
        if (!px || w <= 0 || h <= 0) continue;
        char path[64];
        s_copy(path, "/system/share/kurono/wallpaper", sizeof(path));
        char nb[4]; s_num(nb, sizeof(nb), i);
        s_append(path, nb, sizeof(path));
        s_append(path, ".rgba", sizeof(path));
        KVFS::WriteFileStatic(path, px, (uint32_t)(w * h * 4));
    }
    UserManager::PublishPictures();
    int sd = UnixSocket::Create(UnixSocket::UNIX_SOCK_STREAM);
    if (sd < 0) return;
    if (UnixSocket::Bind(sd, KSS_PATH) < 0) { UnixSocket::Close(sd); return; }
    UnixSocket::Listen(sd, 8);
    UnixSocket::RegisterServer(sd, svc_on_connect, svc_on_data, nullptr);
    SerialLogger::Log("[settings] service on " KSS_PATH "\r\n");
    if (!s_contains(Kos::Cmdline(), "kurono.settings.smooth=0"))
        g_info_worker = Scheduler::SpawnKernelProcess("setinfo", info_worker, PRIO_NORMAL, 64, 256) != nullptr;
    g_init = true;
}

void Pump() {
    Init();
    for (int sd = 0; sd < UnixSocket::UNIX_SVC_SLOTS; sd++) {
        if (!g_live[sd] || !UnixSocket::PeerClosed(sd)) continue;
        g_live[sd] = 0;
        g_rx_len[sd] = 0;
        UnixSocket::Close(sd);
    }
    for (;;) {
        KssReq r;
        {
            SpinLockGuard g(g_lock);
            int tail = g_act_tail;
            if (tail == g_act_head) break;
            r = g_act[tail];
            __atomic_store_n(&g_act_tail, (tail + 1) % ACT_N, __ATOMIC_RELEASE);
        }
        apply_action(r);
    }
}

}  // namespace SettingsService

// end of file.
