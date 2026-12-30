//  the fluidity benchmark scene driver, see fluid_bench.h.
#include "theme.h"
#include "fluid_bench.h"
#include "window_manager.h"
#include "desktop.h"
#include "boot_anim.h"
#include "frame_pacer.h"
#include "../drivers/graphics.h"
#include "../drivers/mouse.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../apps/terminal.h"
#include "../kui/kui_kernel.h"
#include "../kernel/userspace.h"
#include "../kernel/elf_loader.h"
#include "../fs/kvfs.h"

namespace FluidBench {
namespace {

// scenes
// the first six keep their indices: the idx= field in older logs must stay
// comparable. new scenes are appended.
enum {
    SC_DRAG = 0,
    SC_RESIZE,
    SC_ANIM,
    SC_SCROLL_TERM,
    SC_SCROLL_FILES,
    SC_IDLE,
    SC_WL_DRAG,
    SC_WL_RESIZE,
    SC_MANY,
    SC_TERM_FLOOD,
    SC_ALT_TAB,
    SC_MAXSNAP,
    SC_HOVER,
    SC_VIDEO,
    SC_FULL,
    SC_TABHOLD,
    // for the live wallpaper (add kurono.wallpaper.live=): a large still window over it,
    // moving icons, moving icons with a still and a moving window, a full screen window
    // that draws all the time over three others
    SC_UNDER,
    SC_ICONS,
    SC_MIX,
    SC_FS,
    SC_COUNT
};
const char* const kNames[SC_COUNT] = {
    "drag", "resize", "anim", "scroll-term", "scroll-files", "idle",
    "wl-drag", "wl-resize", "many-windows", "term-flood", "alt-tab",
    "maximize", "menu-hover", "client-video", "full-redraw", "tab-hold",
    "under-win", "icons-move", "mix", "fs-video",
};

bool g_want[SC_COUNT];
int  g_order[SC_COUNT];       // the requested scenes, in canonical order
int  g_nscenes = 0;

uint32_t g_secs = 5;          // per-scene run time
uint32_t g_reps = 10;         // anim open/close cycles
uint32_t g_delay_ms = 3000;   // after the desktop has settled
bool     g_raw = true;        // per-frame [ff] dump

// state machine
enum St { ST_OFF = 0, ST_WAIT, ST_SETUP, ST_SETTLE, ST_RUN, ST_END, ST_DUMP };
St g_st = ST_OFF;
int g_idx = 0;                // index into g_order
uint32_t g_t0 = 0;            // ms the current state was entered
uint32_t g_start_ms = 0, g_end_ms = 0;
uint32_t g_run_t0 = 0;
uint32_t g_warm_ms = 0;       // extra settle the scene setup asks for
uint32_t g_pre_t0 = 0;        // when the settle conditions were first met (prerun clock)

bool g_running = false;       // a scene is inside its start/end markers

// windows
int g_win_back = -1, g_win_main = -1;
int g_ox = 0, g_oy = 0, g_ow = 0, g_oh = 0;

// per-frame records. the frame path only appends them, and the dump runs later.
struct Rec {
    uint32_t t_ms;
    uint32_t work_us;
    uint16_t render_us;
    uint16_t present_us;
    uint32_t gap_us;      // frame delivery interval: end to next end
};
constexpr int RING = 8192;
Rec g_rec[RING];
int g_nrec = 0;
uint16_t g_hist[256];         // 100 us buckets, the last one is >= 25.5 ms
uint32_t g_over = 0;          // frames whose work beat the pacer period
uint32_t g_budget_us = 0;
uint64_t g_last_end_ns = 0;
uint32_t g_gap_max_us = 0;
uint32_t g_work_max_us = 0;
int g_scene_idx = 0;          // index of the scene being recorded

struct Worst { uint32_t t; uint32_t work, gap; uint16_t render, present; };
constexpr int WORST_N = 10;
Worst g_worst[WORST_N];
int g_nworst = 0;

// dump pump: the thousands of [ff] lines are spread over gui iterations so
// one kls section never holds the uart for a whole dump.
int g_dump_pos = 0, g_dump_n = 0;

// scroll scene state
uint32_t g_sub = 0;           // sub phase of the running scene
uint32_t g_sub_t0 = 0;
int g_term_wid = -1, g_files_wid = -1;
int g_resize_x = 0, g_resize_y = 0, g_resize_w0 = 0, g_resize_h0 = 0;
int g_drag_x = 0, g_drag_y = 0;
int g_rep = 0;
uint32_t g_last_wheel_ms = 0;
uint32_t g_wheels = 0;        // wheel notches injected this scene
bool g_drag_ok = false;       // the wm reported a real titlebar drag
int g_geom0[4] = {0, 0, 0, 0};// the measured window's geometry at scene start

// wayland test client (userprogs/wl_shm_test, oracle mode)
// scene setup spawns it detached and drives /system/run/wlo_cmd: mode 1 is
// "full frames", i.e. a client that repaints its whole surface every ~16 ms,
// the way a video or a game would.
DetachedHandle g_wl_h;
bool     g_wl_started = false;
int      g_wl_wid = -1;
uint32_t g_wl_seq = 0;

// batch-2 scene state
int g_many_ids[10]; int g_many_n = 0;
int g_alt_ids[8];   int g_alt_n = 0;
int g_grab_wid = -1, g_grab_x = 0, g_grab_y = 0;
uint32_t g_grab_t0 = 0;
uint32_t g_many_drags = 0, g_flood_cmds = 0, g_alt_cycles = 0, g_alt_steps = 0;
uint32_t g_flood_last = 0;
bool     g_alt_back = false;
uint32_t g_snap_cycles = 0, g_snap_ops = 0, g_hovers = 0;

// tiny helpers
// value of a "prefix<value>" token (up to whitespace). false when absent.
bool sval(const char* p, const char* prefix, char* out, int cap) {
    int pl = 0;
    while (prefix[pl]) pl++;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;
        const char* s = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
        int n = (int)(p - s);
        if (n > pl) {
            int i = 0;
            while (i < pl && s[i] == prefix[i]) i++;
            if (i == pl) {
                int k = 0;
                for (int j = pl; j < n && k < cap - 1; j++) out[k++] = s[j];
                out[k] = 0;
                return true;
            }
        }
    }
    return false;
}

uint32_t sval_u(const char* p, const char* prefix, uint32_t dflt) {
    char b[24];
    if (!sval(p, prefix, b, sizeof(b))) return dflt;
    uint32_t v = 0;
    for (int i = 0; b[i] >= '0' && b[i] <= '9'; i++) v = v * 10 + (uint32_t)(b[i] - '0');
    return v;
}

void slog(const char* s) { SerialLogger::Log(s); }
void slognum(uint32_t v) { SerialLogger::LogDec((int)v); }
void logkv(const char* k, uint32_t v) { slog(k); slognum(v); }

void log_scene_name(int sc) { slog(kNames[sc]); }

bool streq(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

int find_window(const char* title) {
    Window* ws = WindowManager::GetWindows();
    int id = -1;
    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        if (!ws || ws[i].state == WIN_CLOSED) continue;
        if (streq(ws[i].title, title)) id = ws[i].id;
    }
    return id;
}

// the wayland client's title carries a changing sequence number ("wlo N"), so
// match on the prefix.
int find_window_prefix(const char* pfx) {
    int pl = 0;
    while (pfx[pl]) pl++;
    Window* ws = WindowManager::GetWindows();
    int id = -1;
    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        if (!ws || ws[i].state == WIN_CLOSED) continue;
        int j = 0;
        while (j < pl && ws[i].title[j] == pfx[j]) j++;
        if (j == pl) id = ws[i].id;
    }
    return id;
}

// "/system/run/wlo_cmd" = "<seq> <mode>": the client acts on a new seq.
void wl_client_cmd(int mode) {
    char c[16]; int n = 0;
    char r[12]; int k = 0;
    uint32_t v = ++g_wl_seq;
    if (!v) v = g_wl_seq = 1;
    while (v) { r[k++] = (char)('0' + v % 10); v /= 10; }
    while (k) c[n++] = r[--k];
    c[n++] = ' ';
    c[n++] = (char)('0' + (mode % 10));
    KVFS::WriteFile("/system/run/wlo_cmd", c, (uint32_t)n);
}

// start the repainting wayland client if it is not up yet, then set its mode.
// mode 1 repaints full frames at ~60 fps.
void wl_client_start(int mode) {
    if (g_wl_started) { wl_client_cmd(mode); return; }
    if (!Userspace::IsReady()) Userspace::Init();
    KVFS::Mkdirs("/system/run");
    g_wl_seq = 0;
    wl_client_cmd(mode);
    Process* pr = Userspace::CanSpawnDetached()
        ? ElfLoader::LoadELF64FromVFS("/usr/bin/wl_shm_test", "wl_fluid") : nullptr;
    const char* av[] = { "wl_shm_test", "oracle", nullptr };
    const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user",
                           "XDG_RUNTIME_DIR=/system/run/user/1000",
                           "WAYLAND_DISPLAY=wayland-0", nullptr };
    int sr = pr ? Userspace::SpawnDetached(pr, av, envp, 1000, 1000, &g_wl_h) : -1;
    g_wl_started = (sr == 0);
    slog("[fluid] wl client spawn ");
    slog(g_wl_started ? "ok" : "FAILED");
    slog("\r\n");
}

// close the client's window and reap the process (sleeps: call it only after
// the scene's measured window).
void wl_client_stop() {
    if (g_wl_wid >= 0) { WindowManager::CloseWindow(g_wl_wid); g_wl_wid = -1; }
    if (g_wl_started && g_wl_h.proc) {
        Userspace::ReapDetached(g_wl_h);
        g_wl_h = DetachedHandle();
        g_wl_started = false;
    }
}

// put the client's window at a useful size; the compositor configures the
// client, which re-creates its buffer at that size.
void place_wl_window(int w, int h) {
    Window* ww = WindowManager::GetWindow(g_wl_wid);
    if (!ww) return;
    WindowManager::MoveWindow(g_wl_wid, g_ox + g_ow / 8, g_oy + g_oh / 10);
    WindowManager::ResizeWindow(g_wl_wid, w, h);
}

void pick_output() {
    g_ox = 0; g_oy = 0;
    g_ow = Graphics::GetWidth();
    g_oh = Graphics::GetHeight();
    if (g_ow < 320) g_ow = 320;
    if (g_oh < 240) g_oh = 240;
}

void set_pointer(int x, int y) {
    if (x < g_ox) x = g_ox;
    if (y < g_oy) y = g_oy;
    if (x >= g_ox + g_ow) x = g_ox + g_ow - 1;
    if (y >= g_oy + g_oh) y = g_oy + g_oh - 1;
    Mouse::mx = x;
    Mouse::my = y;
}

// a steady triangle wave in [-1, 1]: |dx/dt| is constant, so a drag driven by
// it is a constant-speed drag, not a sine (which eases at the ends).
float tri(float t, float period) {
    float ph = t / period;
    ph -= (float)(int)ph;
    if (ph < 0.25f) return ph * 4.0f;
    if (ph < 0.75f) return 2.0f - ph * 4.0f;
    return ph * 4.0f - 4.0f;
}

// press a titlebar centre and start a constant-speed triangle-wave drag. the
// wm follows Mouse::mx/my through the real drag path.
void grab_titlebar(int wid) {
    Window* w = WindowManager::GetWindow(wid);
    if (!w) return;
    g_grab_wid = wid;
    g_grab_x = w->x + w->w / 2;
    g_grab_y = w->y + 12;
    // a tab or a side rail is not under the middle of the top edge
    if (Theme::Active() && Theme::Cur().title == Theme::Title::Tab) g_grab_x = w->x + 24;
    if (Theme::Active() && Theme::Cur().title == Theme::Title::Rail) {
        g_grab_x = w->x + Theme::Cur().title_h / 2;
        g_grab_y = w->y + w->h / 2;
    }
    g_grab_t0 = 0;
    set_pointer(g_grab_x, g_grab_y);
    Mouse::BenchButton(true, true, true);
}

// steady drag of the grabbed window; now = ms since the scene began.
void drag_grabbed(uint32_t now) {
    if (g_grab_wid < 0) return;
    if (!g_grab_t0) g_grab_t0 = now;
    int amp_x = g_ow / 5; if (amp_x > 260) amp_x = 260; if (amp_x < 60) amp_x = 60;
    int amp_y = g_oh / 6; if (amp_y > 120) amp_y = 120; if (amp_y < 40) amp_y = 40;
    float dt = (float)(now - g_grab_t0) + 20.0f;
    set_pointer(g_grab_x + (int)(tri(dt, 1600.0f) * (float)amp_x),
                g_grab_y + (int)(tri(dt, 2300.0f) * (float)amp_y));
    Mouse::BenchButton(true, true, false);
    if (WindowManager::IsDragging()) g_drag_ok = true;
}

void release_grab() {
    Mouse::BenchButton(false, false, false);
    g_grab_wid = -1;
    g_grab_t0 = 0;
}

void wheel_notch(int dz) {
    uint8_t rep[4];
    rep[0] = 0; rep[1] = 0; rep[2] = 0;
    rep[3] = (uint8_t)(int8_t)dz;
    Mouse::ProcessInjectedReport(rep, 4);
    g_wheels++;
}

// a short synthetic left click at the pointer, through the real wm path.
// returns true once the click has been released.
bool click_step(uint32_t el) {
    if (el < 20) { Mouse::BenchButton(true, false, false); return false; }
    if (el < 70) { Mouse::BenchButton(true, true, true); return false; }
    if (el < 140) { Mouse::BenchButton(true, true, false); return false; }
    Mouse::BenchButton(false, false, false);
    return true;
}

// window content
void back_render(Window*, int x, int y, int w, int h) {
    Graphics::FillRect(x, y, w, h, 0xFF1E2230u);
    static const char* LINES[4] = {
        "fluid bench: a static window behind the moving one, drawn with text",
        "the quick brown fox jumps over the lazy dog 0123456789",
        "damage, scissor, present, cursor and the compositor, every frame",
        "each of these lines goes through the normal ttf text path",
    };
    for (int yy = 8, row = 0; yy + 18 < h; yy += 20, row++)
        Graphics::DrawString(x + 12, y + yy, LINES[row & 3], 0xFFD8DCE8u, 0xFF1E2230u);
}

void main_render(Window*, int x, int y, int w, int h) {
    for (int b = 0; b < 8; b++) {
        int by = y + (h * b) / 8, bh = (h * (b + 1)) / 8 - (h * b) / 8;
        Graphics::FillRect(x, by, w, bh, 0xFF203048u + (uint32_t)(b * 0x060304));
    }
    for (int yy = 40; yy + 48 < h; yy += 56)
        for (int xx = 16; xx + 48 < w; xx += 64)
            Graphics::FillRoundedRect(x + xx, y + yy, 44, 44, 8,
                                      ((xx / 64 + yy / 56) & 1) ? 0xFFE8EAF0u : 0xFF4A6090u);
    Graphics::DrawString(x + 16, y + 12, "fluid bench: the moving window", 0xFFFFFFFFu, 0xFF203048u);
    for (int yy = 86; yy + 20 < h; yy += 56)
        Graphics::DrawString(x + 16, y + yy, "text between the tiles, drawn every frame",
                             0xFFC8D0E0u, 0xFF203048u);
}

// a many-windows body: a distinct colour per window plus a few bands, so the
// overlapping stack exercises the normal opaque-body + text path.
void many_render(Window* win, int x, int y, int w, int h) {
    static const uint32_t BASE[5] = {
        0xFF23324A, 0xFF3A2A3E, 0xFF243A2E, 0xFF3C3424, 0xFF2C2C38,
    };
    uint32_t c = BASE[(unsigned)win->id % 5u];
    Graphics::FillRect(x, y, w, h, c);
    for (int yy = 0; yy + 28 < h; yy += 56) {
        int bh = 28;
        Graphics::FillRectAlpha(x, y + yy, w, bh, 26, 0xFFFFFFFFu);
    }
    Graphics::DrawString(x + 12, y + 10, win->title, 0xFFE8EAF2u, c);
    Graphics::DrawString(x + 12, y + 34, "ten overlapping windows: drag the stack",
                         0xFFB8C0D0u, c);
}

// recording
void rec_reset(uint32_t budget_us) {
    g_nrec = 0;
    for (int i = 0; i < 256; i++) g_hist[i] = 0;
    g_over = 0;
    g_budget_us = budget_us;
    g_last_end_ns = 0;
    g_gap_max_us = 0;
    g_work_max_us = 0;
    g_nworst = 0;
}

void worst_add(const Worst& r) {
    int i = g_nworst;
    if (i < WORST_N) g_nworst++;
    else {
        if (r.work <= g_worst[WORST_N - 1].work) return;
        i = WORST_N - 1;
    }
    while (i > 0 && g_worst[i - 1].work < r.work) {
        g_worst[i] = g_worst[i - 1];
        i--;
    }
    g_worst[i] = r;
}

void rec_add(uint32_t t_ms, uint32_t work_us, uint32_t render_us, uint32_t present_us,
             uint64_t now_ns) {
    uint32_t gap = 0;
    if (g_last_end_ns && now_ns > g_last_end_ns) {
        uint64_t g = (now_ns - g_last_end_ns) / 1000u;
        gap = g > 4000000000ull ? 4000000000u : (uint32_t)g;
    }
    g_last_end_ns = now_ns;
    if (g_nrec < RING) {
        Rec& r = g_rec[g_nrec++];
        r.t_ms = t_ms;
        r.work_us = work_us;
        r.render_us = (uint16_t)(render_us > 65535u ? 65535u : render_us);
        r.present_us = (uint16_t)(present_us > 65535u ? 65535u : present_us);
        r.gap_us = gap;
    }
    int b = (int)(work_us / 100u);
    if (b > 255) b = 255;
    g_hist[b]++;
    if (g_budget_us && work_us > g_budget_us) g_over++;
    if (work_us > g_work_max_us) g_work_max_us = work_us;
    if (gap > g_gap_max_us) g_gap_max_us = gap;
    Worst w;
    w.t = t_ms;
    w.work = work_us;
    w.render = (uint16_t)(render_us > 65535u ? 65535u : render_us);
    w.present = (uint16_t)(present_us > 65535u ? 65535u : present_us);
    w.gap = gap;
    worst_add(w);
}

uint32_t hist_pct(uint32_t pct, int n) {
    if (!n) return 0;
    uint64_t want = ((uint64_t)n * pct + 99) / 100;
    uint64_t run = 0;
    for (int i = 0; i < 256; i++) {
        run += g_hist[i];
        if (run >= want) return (uint32_t)(i + 1) * 100u;
    }
    return 256u * 100u;
}

// scene setup / run / teardown
void close_bench_windows() {
    if (g_win_main >= 0) { WindowManager::CloseWindow(g_win_main); g_win_main = -1; }
    if (g_win_back >= 0) { WindowManager::CloseWindow(g_win_back); g_win_back = -1; }
    Mouse::BenchButton(false, false, false);
}

// three desktop icons on their way up and down the right side
constexpr int BENCH_ICONS = 3;
int g_icon_x[BENCH_ICONS], g_icon_y[BENCH_ICONS];
bool g_icons_moved = false;
void icons_move(uint32_t el) {
    for (int i = 0; i < BENCH_ICONS; i++) {
        if (!g_icons_moved && !Desktop::BenchIcon(i, &g_icon_x[i], &g_icon_y[i], false)) return;
        int x = g_ox + g_ow * 78 / 100 + i * 150;
        int y = g_oy + g_oh * 4 / 10 + (int)(tri((float)el + (float)i * 330.0f, 1900.0f) * (float)(g_oh / 5));
        Desktop::BenchIcon(i, &x, &y, true);
    }
    g_icons_moved = true;
}
void icons_back() {
    if (g_icons_moved) for (int i = 0; i < BENCH_ICONS; i++) Desktop::BenchIcon(i, &g_icon_x[i], &g_icon_y[i], true);
    g_icons_moved = false;
}

void setup_bench_windows(bool with_back, int wf, int hf) {
    int bw = g_ow * 6 / 10, bh = g_oh * 6 / 10;
    int dw = g_ow * wf / 100, dh = g_oh * hf / 100;
    if (dw > 1100) dw = 1100;
    if (dh > 720) dh = 720;
    if (with_back)
        g_win_back = WindowManager::CreateWindow("fluid back",
                                                 g_ox + g_ow / 16, g_oy + g_oh / 10,
                                                 bw, bh, back_render, nullptr);
    g_win_main = WindowManager::CreateWindow("fluid main",
                                             g_ox + (g_ow - dw) / 2, g_oy + (g_oh - dh) / 2,
                                             dw, dh, main_render, nullptr);
}

// the files app may still be starting: find its window and give it a small
// viewport (the listing needs rows beyond the edge to scroll at all).
void place_files_window() {
    if (g_files_wid < 0) return;
    WindowManager::MoveWindow(g_files_wid, g_ox + g_ow / 8, g_oy + g_oh / 6);
    WindowManager::ResizeWindow(g_files_wid, g_ow / 4, g_oh / 3);
}

// the aim/press/focus click belongs to the setup, not to the measured scene:
// otherwise the pointer sits still for the first frames of the window and the
// idle fallback adds a fake gap at the start. returns true when the scene can
// start measuring.
bool prerun(int sc, uint32_t now) {
    if (!g_pre_t0) g_pre_t0 = now;
    uint32_t e = now - g_pre_t0;
    switch (sc) {
    case SC_DRAG:
    case SC_RESIZE:
    case SC_WL_DRAG:
    case SC_WL_RESIZE: {
        int wid = (sc == SC_WL_DRAG || sc == SC_WL_RESIZE) ? g_wl_wid : g_win_main;
        bool is_drag = (sc == SC_DRAG || sc == SC_WL_DRAG);
        Window* w = WindowManager::GetWindow(wid);
        if (!w) return e >= 60;
        if (is_drag) {
            g_drag_x = w->x + w->w / 2;
            g_drag_y = w->y + 12;
        } else {
            g_resize_x = w->x + w->w - 3;
            g_resize_y = w->y + w->h - 3;
            g_resize_w0 = w->w;
            g_resize_h0 = w->h;
        }
        int px = is_drag ? g_drag_x : g_resize_x;
        int py = is_drag ? g_drag_y : g_resize_y;
        set_pointer(px, py);
        if (e < 40) { Mouse::BenchButton(true, false, false); return false; }
        if (e < 120) { Mouse::BenchButton(true, true, true); return false; }
        Mouse::BenchButton(true, true, false);
        return e >= 180;
    }
    case SC_SCROLL_TERM:
    case SC_SCROLL_FILES: {
        int wid = (sc == SC_SCROLL_TERM) ? g_term_wid : g_files_wid;
        Window* w = WindowManager::GetWindow(wid);
        if (!w) return e >= 60;
        set_pointer(w->x + w->w / 2, w->y + w->h / 2);
        if (e < 30) { Mouse::BenchButton(true, false, false); return false; }
        if (e < 80) { Mouse::BenchButton(true, true, true); return false; }
        if (e < 150) { Mouse::BenchButton(true, true, false); return false; }
        Mouse::BenchButton(false, false, false);
        return e >= 200;
    }
    default:
        return true;
    }
}

void scene_setup(int sc) {
    g_warm_ms = 0;
    g_sub = 0;
    g_sub_t0 = 0;
    g_rep = 0;
    g_last_wheel_ms = 0;
    pick_output();
    switch (sc) {
    case SC_DRAG:
        setup_bench_windows(true, 36, 36);
        g_warm_ms = 900;
        break;
    case SC_RESIZE:
        setup_bench_windows(false, 34, 40);
        g_warm_ms = 900;
        break;
    case SC_ANIM:
        // the anim scene makes its own windows, one per rep.
        g_warm_ms = 300;
        break;
    case SC_SCROLL_TERM: {
        g_term_wid = TerminalApp::OpenKernel();
        TerminalApp::EnqueueCommand("help");   // ~100 lines of scrollback
        Window* tw = WindowManager::GetWindow(g_term_wid);
        if (tw) WindowManager::MoveWindow(g_term_wid, g_ox + g_ow / 20, g_oy + g_oh / 8);
        g_warm_ms = 1600;
        break;
    }
    case SC_SCROLL_FILES: {
        // /system/bin has enough entries that the list really scrolls even in
        // a tall window; the default home dir may be empty. the ring-3 build
        // creates its window asynchronously, so ST_SETTLE keeps looking.
        KuiKernel::OpenArg("files", "/system/bin");
        g_files_wid = find_window("Files");
        g_warm_ms = 1500;
        break;
    }
    case SC_WL_DRAG:
    case SC_WL_RESIZE:
    case SC_VIDEO:
        // the wayland client's window is created asynchronously by its first
        // commit; ST_SETTLE waits for it. mode 1 = a full repaint every ~16 ms,
        // i.e. a video-like producer that never goes idle.
        wl_client_start(1);
        g_warm_ms = 900;
        break;
    case SC_MANY: {
        static const char* const NAMES[10] = {
            "fluid many 1", "fluid many 2", "fluid many 3", "fluid many 4",
            "fluid many 5", "fluid many 6", "fluid many 7", "fluid many 8",
            "fluid many 9", "fluid many 10",
        };
        int w = g_ow * 42 / 100; if (w > 1000) w = 1000; if (w < 360) w = 360;
        int h = g_oh * 42 / 100; if (h > 640) h = 640; if (h < 240) h = 240;
        int stepx = (g_ow - w - 80) / 9; if (stepx < 24) stepx = 24;
        int stepy = (g_oh - h - 260) / 9; if (stepy < 16) stepy = 16;
        g_many_n = 0;
        for (int i = 0; i < 10; i++) {
            int id = WindowManager::CreateWindow(NAMES[i], g_ox + 40 + i * stepx,
                                                 g_oy + 60 + i * stepy, w, h,
                                                 many_render, nullptr);
            if (id > 0) g_many_ids[g_many_n++] = id;
        }
        g_warm_ms = 1600;
        break;
    }
    case SC_TERM_FLOOD: {
        // a terminal under continuous output with a window dragged over it:
        // the flood is real shell output, the drag is a real titlebar drag.
        g_term_wid = TerminalApp::OpenKernel();
        TerminalApp::EnqueueCommand("help");
        Window* tw = WindowManager::GetWindow(g_term_wid);
        if (tw) {
            WindowManager::MoveWindow(g_term_wid, g_ox + g_ow / 24, g_oy + g_oh / 8);
            WindowManager::ResizeWindow(g_term_wid, g_ow / 3, g_oh / 2);
        }
        setup_bench_windows(false, 30, 34);
        if (g_win_main >= 0)
            WindowManager::MoveWindow(g_win_main, g_ox + g_ow / 2, g_oy + g_oh / 5);
        g_warm_ms = 1400;
        break;
    }
    case SC_ALT_TAB:
    case SC_FULL:
    case SC_TABHOLD: {
        int w = g_ow * 34 / 100, h = g_oh * 38 / 100;
        if (w > 820) w = 820;
        if (w < 320) w = 320;
        if (h > 560) h = 560;
        if (h < 220) h = 220;
        static const char* const NAMES[4] = {
            "fluid alt 1", "fluid alt 2", "fluid alt 3", "fluid alt 4",
        };
        g_alt_n = 0;
        for (int i = 0; i < 4; i++) {
            int x = g_ox + (i & 1 ? g_ow / 2 : g_ow / 10);
            int y = g_oy + (i >> 1 ? g_oh / 2 : g_oh / 8);
            int id = WindowManager::CreateWindow(NAMES[i], x, y, w, h,
                                                 many_render, nullptr);
            if (id > 0) g_alt_ids[g_alt_n++] = id;
        }
        g_warm_ms = 1200;
        break;
    }
    case SC_MAXSNAP:
        setup_bench_windows(false, 34, 38);
        g_warm_ms = 800;
        break;
    case SC_UNDER:
        g_win_back = WindowManager::CreateWindow("fluid back", g_ox + g_ow / 8, g_oy + g_oh / 8,
                                                 g_ow * 62 / 100, g_oh * 66 / 100, back_render, nullptr);
        g_warm_ms = 900;
        break;
    case SC_MIX:
        setup_bench_windows(true, 30, 34);
        g_warm_ms = 900;
        break;
    case SC_FS:
        setup_bench_windows(true, 36, 36);
        for (g_alt_n = 0; g_alt_n < 2; ) {
            int id = WindowManager::CreateWindow("fluid alt", g_ox + g_ow * (3 + 3 * g_alt_n) / 10, g_oy + g_oh / 5,
                                                 g_ow * 3 / 10, g_oh * 4 / 10, many_render, nullptr);
            if (id <= 0) break;
            g_alt_ids[g_alt_n++] = id;
        }
        if (g_win_main >= 0) { WindowManager::Focus(g_win_main); WindowManager::BringToFront(g_win_main); WindowManager::ToggleFullscreen(g_win_main); }
        g_warm_ms = 1500;
        break;
    case SC_HOVER:
        g_warm_ms = 300;
        break;
    case SC_IDLE:
    default:
        g_warm_ms = 200;
        break;
    }
    {
        int wid = (sc == SC_SCROLL_FILES) ? g_files_wid
                : (sc == SC_SCROLL_TERM || sc == SC_TERM_FLOOD) ? g_term_wid
                : (sc == SC_WL_DRAG || sc == SC_WL_RESIZE) ? g_wl_wid
                : g_win_main;
        Window* w = WindowManager::GetWindow(wid);
        slog("[fluid] setup scene=");
        log_scene_name(sc);
        logkv(" win=", (uint32_t)wid);
        logkv(" wins=", (uint32_t)WindowManager::GetWindowCount());
        if (w) {
            logkv(" at=", (uint32_t)w->x);
            slog(",");
            slognum((uint32_t)w->y);
            logkv(" size=", (uint32_t)w->w);
            slog("x");
            slognum((uint32_t)w->h);
            slog(" title=");
            slog(w->title);
        } else {
            slog(" (no window)");
        }
        slog("\r\n");
    }
}

void scene_teardown(int sc) {
    switch (sc) {
    case SC_DRAG:
    case SC_RESIZE:
        close_bench_windows();
        break;
    case SC_SCROLL_TERM:
        if (g_term_wid >= 0) { WindowManager::CloseWindow(g_term_wid); g_term_wid = -1; }
        break;
    case SC_SCROLL_FILES:
        if (g_files_wid >= 0) { WindowManager::CloseWindow(g_files_wid); g_files_wid = -1; }
        break;
    case SC_ANIM:
        if (g_win_main >= 0) { WindowManager::CloseWindow(g_win_main); g_win_main = -1; }
        break;
    case SC_WL_DRAG:
    case SC_WL_RESIZE:
        wl_client_stop();
        break;
    case SC_VIDEO:
        if (g_win_main >= 0) { WindowManager::CloseWindow(g_win_main); g_win_main = -1; }
        wl_client_stop();
        break;
    case SC_MANY:
        for (int i = 0; i < g_many_n; i++) WindowManager::CloseWindow(g_many_ids[i]);
        g_many_n = 0;
        break;
    case SC_ALT_TAB:
    case SC_FULL:
    case SC_TABHOLD:
        WindowManager::AltTabCancel();
        for (int i = 0; i < g_alt_n; i++) WindowManager::CloseWindow(g_alt_ids[i]);
        g_alt_n = 0;
        break;
    case SC_TERM_FLOOD:
        close_bench_windows();
        if (g_term_wid >= 0) { WindowManager::CloseWindow(g_term_wid); g_term_wid = -1; }
        break;
    case SC_MAXSNAP:
    case SC_UNDER:
        close_bench_windows();
        break;
    case SC_ICONS:
        icons_back();
        break;
    case SC_MIX:
        icons_back();
        close_bench_windows();
        break;
    case SC_FS:
        for (int i = 0; i < g_alt_n; i++) WindowManager::CloseWindow(g_alt_ids[i]);
        g_alt_n = 0;
        close_bench_windows();
        break;
    default:
        break;
    }
    release_grab();
    Mouse::BenchButton(false, false, false);
}

// the window the current scene moves/resizes: the wayland client for the wl
// scenes, the bench window otherwise.
int run_window_id() {
    return (g_scene_idx == SC_WL_DRAG || g_scene_idx == SC_WL_RESIZE) ? g_wl_wid : g_win_main;
}

void run_drag(uint32_t el) {
    Window* w = WindowManager::GetWindow(run_window_id());
    if (!w) return;
    if (g_sub == 0) {   // aim at the titlebar
        g_drag_x = w->x + w->w / 2;
        g_drag_y = w->y + 12;
        set_pointer(g_drag_x, g_drag_y);
        Mouse::BenchButton(false, false, false);
        if (el >= 150) { g_sub = 1; g_sub_t0 = el; }
        return;
    }
    if (g_sub == 1) {   // press
        set_pointer(g_drag_x, g_drag_y);
        Mouse::BenchButton(true, true, true);
        if (el - g_sub_t0 >= 60) g_sub = 2;
        return;
    }
    // steady drag: constant-speed triangle waves in both axes.
    int amp_x = g_ow / 4; if (amp_x > 320) amp_x = 320; if (amp_x < 60) amp_x = 60;
    int amp_y = g_oh / 5; if (amp_y > 160) amp_y = 160; if (amp_y < 40) amp_y = 40;
    float dt = (float)(el - g_sub_t0) + 20.0f;
    set_pointer(g_drag_x + (int)(tri(dt, 1600.0f) * (float)amp_x),
                g_drag_y + (int)(tri(dt, 2300.0f) * (float)amp_y));
    Mouse::BenchButton(true, true, false);
    if (WindowManager::IsDragging()) g_drag_ok = true;
}

void run_resize(uint32_t el) {
    Window* w = WindowManager::GetWindow(run_window_id());
    if (!w) return;
    if (g_sub == 0) {   // aim at the bottom-right resize edge
        g_resize_x = w->x + w->w - 3;
        g_resize_y = w->y + w->h - 3;
        g_resize_w0 = w->w;
        g_resize_h0 = w->h;
        set_pointer(g_resize_x, g_resize_y);
        Mouse::BenchButton(false, false, false);
        if (el >= 150) { g_sub = 1; g_sub_t0 = el; }
        return;
    }
    if (g_sub == 1) {   // press on the edge
        set_pointer(g_resize_x, g_resize_y);
        Mouse::BenchButton(true, true, true);
        if (el - g_sub_t0 >= 60) g_sub = 2;
        return;
    }
    // grow and shrink in both axes at a constant speed (the triangle wave
    // mapped to 0..amp), so a resize that stalls shows up as a flat stretch.
    int amp_w = g_ow / 3; if (amp_w > 640) amp_w = 640; if (amp_w < 80) amp_w = 80;
    int amp_h = g_oh / 4; if (amp_h > 300) amp_h = 300; if (amp_h < 60) amp_h = 60;
    float dt = (float)(el - g_sub_t0) + 20.0f;
    int dw = (int)((tri(dt, 2000.0f) + 1.0f) * 0.5f * (float)amp_w);
    int dh = (int)((tri(dt, 1600.0f) + 1.0f) * 0.5f * (float)amp_h);
    set_pointer(g_resize_x + dw, g_resize_y + dh);
    Mouse::BenchButton(true, true, false);
}

void anim_open(uint32_t) {
    if (g_win_main < 0) {
        int dw = g_ow / 5, dh = g_oh / 4;
        if (dw < 260) dw = 260;
        if (dw > 620) dw = 620;
        if (dh < 200) dh = 200;
        if (dh > 460) dh = 460;
        g_win_main = WindowManager::CreateWindow("fluid anim",
                                                 g_ox + (g_ow - dw) / 2, g_oy + (g_oh - dh) / 2,
                                                 dw, dh, main_render, nullptr);
    }
}

void log_anim_sub(const char* what) {
    slog("[fluid] anim rep=");
    slognum((uint32_t)g_rep);
    slog(" sub=");
    slog(what);
    slog(" t=");
    slognum(Timer::GetRealMs());
    slog("\r\n");
}

void run_anim(uint32_t el) {
    // one rep is open, minimize, restore, close; each step waits for the wm
    // spring to finish (with a cap so a missing animation cannot wedge it).
    static const uint32_t MIN_MS = 140, MAX_MS = 800;
    switch (g_sub) {
    case 0:
        anim_open(el);
        log_anim_sub("open");
        g_sub = 1; g_sub_t0 = el;
        return;
    case 1:
        if (g_win_main < 0) { g_sub = 0; return; }
        if (el - g_sub_t0 < MIN_MS || (WindowManager::HasActiveAnimations() && el - g_sub_t0 < MAX_MS)) return;
        log_anim_sub("minimize");
        WindowManager::Minimize(g_win_main);
        g_sub = 2; g_sub_t0 = el;
        return;
    case 2:
        if (el - g_sub_t0 < MIN_MS || (WindowManager::HasActiveAnimations() && el - g_sub_t0 < MAX_MS)) return;
        {
            Window* w = WindowManager::GetWindow(g_win_main);
            if (w && w->state != WIN_MINIMIZED) g_win_main = -1;   // gone; reopen next rep
            else { log_anim_sub("unminimize"); WindowManager::Unminimize(g_win_main); }
        }
        g_sub = 3; g_sub_t0 = el;
        return;
    case 3:
        if (el - g_sub_t0 < MIN_MS || (WindowManager::HasActiveAnimations() && el - g_sub_t0 < MAX_MS)) return;
        log_anim_sub("close");
        if (g_win_main >= 0) WindowManager::CloseWindow(g_win_main);
        g_win_main = -1;
        g_sub = 4; g_sub_t0 = el;
        return;
    case 4:
        if (el - g_sub_t0 < MIN_MS || (WindowManager::HasActiveAnimations() && el - g_sub_t0 < MAX_MS)) return;
        g_rep++;
        g_sub_t0 = el;
        // all reps done: idle out the rest of the scene window.
        g_sub = ((uint32_t)g_rep >= g_reps) ? 5 : 0;
        return;
    case 5:
        return;   // the scene timer retires us
    default:
        g_sub = 0;
        return;
    }
}

void run_scroll(uint32_t el, bool files) {
    int wid = files ? g_files_wid : g_term_wid;
    Window* w = WindowManager::GetWindow(wid);
    if (!w) return;
    int cx = w->x + w->w / 2;
    int cy = w->y + w->h / 2;
    if (g_sub == 0) {   // click into the app so the wheel goes to it
        set_pointer(cx, cy);
        if (click_step(el)) { g_sub = 1; g_sub_t0 = el; }
        return;
    }
    set_pointer(cx, cy);
    // one notch every 60 ms, direction reversing every 800 ms: enough to keep
    // the list/scrollback easing without flooding the usb injection rate cap.
    uint32_t since = el - g_last_wheel_ms;
    if (g_last_wheel_ms == 0 || since >= 60) {
        g_last_wheel_ms = el ? el : 1;
        uint32_t dir = ((el / 800u) & 1u) ? -1u : 1u;
        wheel_notch(dir == 1u ? 1 : -1);
    }
}

// a wm spring needs its motion to finish before the next step; capped so a
// missing animation cannot wedge the scene.
bool anim_settled(uint32_t el, uint32_t since, uint32_t min_ms, uint32_t max_ms) {
    if (el - since < min_ms) return false;
    if (WindowManager::HasActiveAnimations() && el - since < max_ms) return false;
    return true;
}

// 10 overlapping windows: drag the top one, then one from the middle of the
// stack (pressing it also raises it, like a user would see).
void run_many(uint32_t el) {
    if (g_many_n <= 0) return;
    switch (g_sub) {
    case 0:
        if (el < 250) return;
        grab_titlebar(g_many_ids[g_many_n - 1]);
        g_sub = 1; g_sub_t0 = el;
        return;
    case 1:
        drag_grabbed(el);
        if (el - g_sub_t0 >= 2200) {
            release_grab(); g_many_drags++;
            g_sub = 2; g_sub_t0 = el;
        }
        return;
    case 2:
        if (el - g_sub_t0 < 60) return;
        if (g_many_n < 3) { g_sub = 5; return; }
        grab_titlebar(g_many_ids[g_many_n / 2]);
        g_sub = 3; g_sub_t0 = el;
        return;
    case 3:
        drag_grabbed(el);
        if (el - g_sub_t0 >= 2200) {
            release_grab(); g_many_drags++;
            g_sub = 4; g_sub_t0 = el;
        }
        return;
    default:
        return;
    }
}

// alt-tab through the stack: the panel opens, steps, and commits; then the
// next cycle goes the other way. each step renders live thumbnails.
void run_alt_tab(uint32_t el) {
    if (g_alt_n < 2) return;
    const uint32_t STEP_MS = 260;
    if (g_sub == 0) {
        if (g_alt_steps == 0 && el < 400) return;
        WindowManager::AltTabStep(g_alt_back);
        g_alt_steps++;
        g_sub = 1; g_sub_t0 = el;
        return;
    }
    if (el - g_sub_t0 < STEP_MS) return;
    if (g_alt_steps < 3) {
        WindowManager::AltTabStep(g_alt_back);
        g_alt_steps++;
        g_sub_t0 = el;
        return;
    }
    WindowManager::AltTabFinish();
    g_alt_cycles++;
    g_alt_steps = 0;
    g_alt_back = !g_alt_back;
    g_sub = 0; g_sub_t0 = el;
}

// maximize / restore / half-snaps / quarter-snap / restore, one spring at a
// time, then repeat while the scene runs.
void run_maxsnap(uint32_t el) {
    if (g_win_main < 0) return;
    const uint32_t MIN_MS = 90, MAX_MS = 900;
    if (g_sub == 0) {
        if (el < 300) return;
        WindowManager::Maximize(g_win_main); g_snap_ops++;
        g_sub = 1; g_sub_t0 = el;
        return;
    }
    if (!anim_settled(el, g_sub_t0, MIN_MS, MAX_MS)) return;
    switch (g_sub) {
    case 1: WindowManager::Restore(g_win_main);            g_snap_ops++; g_sub = 2; break;
    case 2: WindowManager::SnapWindow(g_win_main, 0);      g_snap_ops++; g_sub = 3; break;  // left half
    case 3: WindowManager::SnapWindow(g_win_main, 1);      g_snap_ops++; g_sub = 4; break;  // right half
    case 4: WindowManager::SnapWindow(g_win_main, 4);      g_snap_ops++; g_sub = 5; break;  // top-left
    case 5: WindowManager::SnapWindow(g_win_main, 3);      g_snap_ops++; g_sub = 6; break;  // restore
    case 6: WindowManager::SnapWindow(g_win_main, 7);      g_snap_ops++; g_sub = 7; break;  // bottom-right
    case 7: WindowManager::SnapWindow(g_win_main, 3);      g_snap_ops++; g_sub = 8; break;  // restore
    case 8: WindowManager::Maximize(g_win_main);           g_snap_ops++; g_sub = 9; break;
    case 9: WindowManager::Restore(g_win_main);            g_snap_ops++; g_sub = 10; break;
    case 10:
        g_snap_cycles++;
        g_sub = 11; g_sub_t0 = el;
        return;
    case 11:
        if (el - g_sub_t0 < 100) return;
        g_sub = 0; g_sub_t0 = el;
        return;
    default:
        g_sub = 0;
        return;
    }
    g_sub_t0 = el;
}

// dock magnification sweep, top-bar sweep, open the start menu, hover its
// rows, close it; repeat. one cycle counts as a hover pass.
void run_hover(uint32_t el) {
    int dock_y = Taskbar::GetY();
    uint32_t dt = el - g_sub_t0;
    switch (g_sub) {
    case 0: {   // sweep left to right across the dock icons
        int x = (int)((dt * (uint32_t)g_ow) / 700u);
        set_pointer(x, dock_y + 25);
        if (dt >= 700) { g_sub = 1; g_sub_t0 = el; }
        return;
    }
    case 1: {   // sweep the top menu bar
        int x = (int)((dt * (uint32_t)g_ow) / 300u);
        set_pointer(x, 14);
        if (dt >= 300) { g_sub = 2; g_sub_t0 = el; }
        return;
    }
    case 2:     // click the logo: opens the start menu
        set_pointer(20, 14);
        if (click_step(dt)) { g_sub = 3; g_sub_t0 = el; }
        return;
    case 3: {   // hover down the start menu rows
        int y = 60 + (int)((dt * 400u) / 800u);
        if (y > g_oh - 40) y = g_oh - 40;
        set_pointer(150, y);
        if (dt >= 800) { g_sub = 4; g_sub_t0 = el; }
        return;
    }
    case 4:     // click the logo again: closes it
        set_pointer(20, 14);
        if (click_step(dt)) { g_sub = 5; g_sub_t0 = el; }
        return;
    case 5:
        if (dt < 100) return;
        g_hovers++;
        g_sub = 0; g_sub_t0 = el;
        return;
    default:
        g_sub = 0;
        return;
    }
}

// the terminal keeps printing while a window drags over it: real shell output
// through the normal vt path (one help dump is ~100 lines).
void run_flood(uint32_t el) {
    if (g_win_main < 0) return;
    if (g_sub == 0) {
        if (el < 60) return;
        grab_titlebar(g_win_main);
        g_sub = 1; g_sub_t0 = el;
        return;
    }
    drag_grabbed(el);
    if (!TerminalApp::IsBusy() && (g_flood_last == 0 || el - g_flood_last >= 100)) {
        TerminalApp::EnqueueCommand("help");
        g_flood_last = el ? el : 1;
        g_flood_cmds++;
    }
}

// a 60 fps wayland client keeps repainting its whole surface while another
// window is dragged over it: the video-over-compositor case.
void run_video(uint32_t el) {
    if (g_win_main < 0) return;
    if (g_sub == 0) {
        if (el < 300) return;
        grab_titlebar(g_win_main);
        g_sub = 1; g_sub_t0 = el;
        return;
    }
    drag_grabbed(el);
}

void scene_run(int sc /*, uint32_t el*/) {
    uint32_t el = Timer::GetRealMs() - g_run_t0;
    switch (sc) {
    case SC_DRAG: run_drag(el); break;
    case SC_RESIZE: run_resize(el); break;
    case SC_ANIM: run_anim(el); break;
    case SC_SCROLL_TERM: run_scroll(el, false); break;
    case SC_SCROLL_FILES: run_scroll(el, true); break;
    case SC_WL_DRAG: run_drag(el); break;
    case SC_WL_RESIZE: run_resize(el); break;
    case SC_MANY: run_many(el); break;
    case SC_TERM_FLOOD: run_flood(el); break;
    case SC_ALT_TAB: run_alt_tab(el); break;
    case SC_MAXSNAP: run_maxsnap(el); break;
    case SC_HOVER: run_hover(el); break;
    case SC_VIDEO: run_video(el); break;
    // the whole screen damaged every frame over the alt-tab scene's four
    // windows: what a wallpaper/theme/resolution change or any full repaint
    // costs.
    case SC_FULL: Graphics::MarkFullScreenDirty(); Graphics::MarkUIDirty(); break;
    // the switcher opened once and held at rest: a still frame for screenshots
    // and the cost of a resting switcher (nothing should be drawn).
    case SC_TABHOLD:
        if (el >= 400 && !WindowManager::IsTabSwitcherOpen() && g_alt_steps == 0) { WindowManager::AltTabStep(false); g_alt_steps = 1; }
        break;
    case SC_ICONS: icons_move(el); break;
    case SC_MIX: icons_move(el); run_drag(el); break;
    case SC_FS: {
        Window* w = WindowManager::GetWindow(g_win_main);
        if (w) { Graphics::MarkDirty(w->content_x, w->content_y, w->content_w, w->content_h); Graphics::MarkUIDirty(); }
        break;
    }
    case SC_IDLE:
    default: break;
    }
}

// scene bracketing
void scene_begin(int sc) {
    g_scene_idx = sc;
    g_start_ms = Timer::GetRealMs();
    g_wheels = 0;
    g_drag_ok = false;
    g_many_drags = 0;
    g_flood_cmds = 0;
    g_flood_last = 0;
    g_alt_cycles = 0;
    g_alt_steps = 0;
    g_alt_back = false;
    g_snap_cycles = 0;
    g_snap_ops = 0;
    g_hovers = 0;
    {
        int wid = (sc == SC_SCROLL_FILES) ? g_files_wid
                : (sc == SC_SCROLL_TERM || sc == SC_TERM_FLOOD) ? g_term_wid
                : (sc == SC_WL_DRAG || sc == SC_WL_RESIZE) ? g_wl_wid
                : g_win_main;
        Window* w = WindowManager::GetWindow(wid);
        if (w) { g_geom0[0] = w->x; g_geom0[1] = w->y; g_geom0[2] = w->w; g_geom0[3] = w->h; }
        else { for (int i = 0; i < 4; i++) g_geom0[i] = 0; }
    }
    // the prerun already aimed and pressed (drag/resize) or focused (scroll).
    g_sub = (sc == SC_DRAG || sc == SC_RESIZE || sc == SC_WL_DRAG || sc == SC_WL_RESIZE) ? 2u
          : (sc == SC_SCROLL_TERM || sc == SC_SCROLL_FILES) ? 1u : 0u;
    g_sub_t0 = 0;
    g_last_wheel_ms = 0;
    g_pre_t0 = 0;
    g_running = true;
    uint32_t budget_us = (uint32_t)(FramePacer::PeriodNs() / 1000u);
    rec_reset(budget_us);
    slog("[fluid] scene=");
    log_scene_name(sc);
    logkv(" start t=", g_start_ms);
    logkv(" idx=", (uint32_t)sc);
    logkv(" hz=", FramePacer::CurrentHz());
    logkv(" budget_us=", budget_us);
    logkv(" out=", (uint32_t)g_ow);
    slog("x");
    slognum((uint32_t)g_oh);
    slog("\r\n");
}

void scene_end() {
    g_end_ms = Timer::GetRealMs();
    g_running = false;
    uint32_t span = g_end_ms > g_start_ms ? g_end_ms - g_start_ms : 0;
    uint32_t n = (uint32_t)g_nrec;
    slog("[fluid] scene=");
    log_scene_name(g_scene_idx);
    logkv(" end t=", g_end_ms);
    logkv(" frames=", n);
    logkv(" ms=", span);
    logkv(" fps=", span ? (uint32_t)(((uint64_t)n * 1000u + span / 2) / span) : 0);
    logkv(" work_us p50=", hist_pct(50, (int)n));
    logkv(" p99=", hist_pct(99, (int)n));
    logkv(" max=", g_work_max_us);
    logkv(" over=", g_over);
    logkv(" gap_max_us=", g_gap_max_us);
    logkv(" end_hz=", FramePacer::CurrentHz());
    logkv(" budget_us=", g_budget_us);
    // scene-specific evidence: did the wm really drag/resize/scroll?
    {
        int wid = (g_scene_idx == SC_SCROLL_FILES) ? g_files_wid
                : (g_scene_idx == SC_SCROLL_TERM || g_scene_idx == SC_TERM_FLOOD) ? g_term_wid
                : (g_scene_idx == SC_WL_DRAG || g_scene_idx == SC_WL_RESIZE) ? g_wl_wid
                : g_win_main;
        Window* w = WindowManager::GetWindow(wid);
        bool moved = g_scene_idx == SC_DRAG || g_scene_idx == SC_RESIZE ||
                     g_scene_idx == SC_WL_DRAG || g_scene_idx == SC_WL_RESIZE ||
                     g_scene_idx == SC_MAXSNAP || g_scene_idx == SC_VIDEO ||
                     g_scene_idx == SC_TERM_FLOOD || g_scene_idx == SC_MANY;
        if (moved) {
            logkv(" dragging=", g_drag_ok ? 1u : 0u);
            if (w) {
                logkv(" win_x=", (uint32_t)w->x);
                logkv(" win_y=", (uint32_t)w->y);
                logkv(" win_w=", (uint32_t)w->w);
                logkv(" win_h=", (uint32_t)w->h);
                logkv(" g0_w=", (uint32_t)g_geom0[2]);
                logkv(" g0_h=", (uint32_t)g_geom0[3]);
            }
        }
        if (g_scene_idx == SC_ANIM) logkv(" reps=", (uint32_t)g_rep);
        if (g_scene_idx == SC_SCROLL_TERM || g_scene_idx == SC_SCROLL_FILES) logkv(" wheels=", g_wheels);
        if (g_scene_idx == SC_WL_DRAG || g_scene_idx == SC_WL_RESIZE ||
            g_scene_idx == SC_VIDEO) logkv(" client=", g_wl_started ? 1u : 0u);
        if (g_scene_idx == SC_MANY) {
            logkv(" windows=", (uint32_t)g_many_n);
            logkv(" drags=", g_many_drags);
        }
        if (g_scene_idx == SC_TERM_FLOOD) logkv(" cmds=", g_flood_cmds);
        if (g_scene_idx == SC_ALT_TAB || g_scene_idx == SC_FULL) {
            logkv(" windows=", (uint32_t)g_alt_n);
            logkv(" cycles=", g_alt_cycles);
        }
        if (g_scene_idx == SC_MAXSNAP) {
            logkv(" cycles=", g_snap_cycles);
            logkv(" ops=", g_snap_ops);
        }
        if (g_scene_idx == SC_HOVER) logkv(" cycles=", g_hovers);
    }
    slog("\r\n");

    // histogram, 100 us buckets (the last bucket is everything >= 25.5 ms).
    slog("[fluid] hist scene=");
    log_scene_name(g_scene_idx);
    slog(" bucket_us=100 bins=");
    bool first = true;
    for (int i = 0; i < 256; i++) {
        if (!g_hist[i]) continue;
        if (!first) slog(",");
        first = false;
        slognum((uint32_t)i);
        slog(":");
        slognum(g_hist[i]);
    }
    slog("\r\n");

    for (int i = 0; i < g_nworst; i++) {
        slog("[fluid] worst scene=");
        log_scene_name(g_scene_idx);
        logkv(" rank=", (uint32_t)(i + 1));
        logkv(" t=", g_worst[i].t);
        logkv(" work_us=", g_worst[i].work);
        logkv(" render_us=", g_worst[i].render);
        logkv(" present_us=", g_worst[i].present);
        logkv(" gap_us=", g_worst[i].gap);
        slog("\r\n");
    }

    g_dump_pos = 0;
    g_dump_n = g_raw ? g_nrec : 0;
}

// spread the [ff] dump over gui iterations (see g_dump_pos).
void dump_pump() {
    int left = g_dump_n - g_dump_pos;
    int n = left > 120 ? 120 : left;
    for (int i = 0; i < n; i++) {
        const Rec& r = g_rec[g_dump_pos++];
        slog("[ff] s=");
        slognum((uint32_t)g_scene_idx);
        logkv(" t=", r.t_ms);
        logkv(" total=", r.work_us);
        logkv(" render=", r.render_us);
        logkv(" present=", r.present_us);
        logkv(" gap=", r.gap_us);
        slog("\r\n");
    }
}

void advance() {
    g_idx++;
    if (g_idx >= g_nscenes) {
        slog("[fluid] done t=");
        slognum(Timer::GetRealMs());
        slog("\r\n");
        g_st = ST_OFF;
        return;
    }
    g_st = ST_SETUP;
    g_t0 = Timer::GetRealMs();
}

}  // namespace

// public
void Configure(const char* boot_cmdline) {
    for (int i = 0; i < SC_COUNT; i++) g_want[i] = false;
    if (!boot_cmdline) return;
    char list[128];
    if (!sval(boot_cmdline, "kurono.fluid=", list, sizeof(list))) return;

    g_secs = sval_u(boot_cmdline, "kurono.fluid.secs=", g_secs);
    g_reps = sval_u(boot_cmdline, "kurono.fluid.reps=", g_reps);
    g_delay_ms = sval_u(boot_cmdline, "kurono.fluid.delay=", g_delay_ms);
    g_raw = sval_u(boot_cmdline, "kurono.fluid.raw=", 1) != 0;
    if (g_secs < 1) g_secs = 1;
    if (g_secs > 120) g_secs = 120;
    if (g_reps < 1) g_reps = 1;
    if (g_reps > 100) g_reps = 100;

    // list is comma separated: drag,resize,anim,scroll,idle,wl,wl-drag,wl-resize,
    // many-windows,term-flood,alt-tab,maximize,menu-hover,client-video,all,none.
    char item[24];
    int k = 0;
    auto flush = [&]() {
        item[k] = 0;
        k = 0;
        if (!item[0]) return true;
        if (streq(item, "all") || streq(item, "1") || streq(item, "on")) {
            for (int i = 0; i < SC_COUNT; i++) g_want[i] = true;
            return true;
        }
        if (streq(item, "none") || streq(item, "off") || streq(item, "0")) return true;
        if (streq(item, "scroll")) { g_want[SC_SCROLL_TERM] = true; g_want[SC_SCROLL_FILES] = true; return true; }
        if (streq(item, "wl")) { g_want[SC_WL_DRAG] = true; g_want[SC_WL_RESIZE] = true; return true; }
        for (int i = 0; i < SC_COUNT; i++) {
            if (streq(item, kNames[i])) { g_want[i] = true; return true; }
        }
        SerialLogger::Log("[fluid] unknown scene: ");
        SerialLogger::Log(item);
        SerialLogger::Log("\r\n");
        return true;
    };
    for (int i = 0;; i++) {
        char c = list[i];
        if (c == ',' || c == 0) {
            flush();
            if (c == 0) break;
        } else if (k < (int)sizeof(item) - 1) {
            item[k++] = c;
        }
    }

    g_nscenes = 0;
    for (int i = 0; i < SC_COUNT; i++) if (g_want[i]) g_order[g_nscenes++] = i;
    if (!g_nscenes) return;

    g_st = ST_WAIT;
    g_t0 = Timer::GetRealMs();
    g_idx = 0;
    SerialLogger::Log("[fluid] armed: ");
    slognum((uint32_t)g_nscenes);
    SerialLogger::Log(" scene(s), ");
    slognum(g_secs);
    SerialLogger::Log(" s each, delay ");
    slognum(g_delay_ms);
    SerialLogger::Log(" ms\r\n");
}

bool Running() { return g_st != ST_OFF; }

void Tick() {
    if (g_st == ST_OFF) return;
    uint32_t now = Timer::GetRealMs();
    uint32_t el = now - g_t0;
    switch (g_st) {
    case ST_WAIT:
        // the desktop must be up and the boot film gone, like gfxbench.
        if (BootAnim::Active() || BootAnim::CoversScreen()) { g_t0 = now; return; }
        if (el < g_delay_ms) return;
        g_st = ST_SETUP;
        g_t0 = now;
        return;
    case ST_SETUP:
        scene_setup(g_order[g_idx]);
        g_st = ST_SETTLE;
        g_t0 = now;
        return;
    case ST_SETTLE:
        if (el < g_warm_ms) return;
        if (WindowManager::HasActiveAnimations() && el < g_warm_ms + 1500u) return;
        if (g_order[g_idx] == SC_SCROLL_FILES && g_files_wid < 0) {
            g_files_wid = find_window("Files");
            if (g_files_wid >= 0) { place_files_window(); g_pre_t0 = 0; }
            else if (el < g_warm_ms + 3000u) return;   // give the app time to start
        }
        if (g_order[g_idx] == SC_WL_DRAG || g_order[g_idx] == SC_WL_RESIZE ||
            g_order[g_idx] == SC_VIDEO) {
            if (g_wl_wid < 0) {
                g_wl_wid = find_window_prefix("wlo");
                if (g_wl_wid >= 0) {
                    place_wl_window(g_ow / 3, g_oh / 3);
                    g_pre_t0 = 0;
                    if (g_order[g_idx] == SC_VIDEO && g_win_main < 0) {
                        // created after the client's window so it stacks on
                        // top: this is the window the scene drags.
                        int vw = g_ow / 3, vh = g_oh / 3;
                        if (vw > 760) vw = 760;
                        if (vh > 520) vh = 520;
                        g_win_main = WindowManager::CreateWindow(
                            "fluid video", g_ox + g_ow / 2, g_oy + g_oh / 4,
                            vw, vh, main_render, nullptr);
                    }
                } else if (el < g_warm_ms + 15000u) {
                    return;   // the client needs a moment to connect and map
                }
            }
        }
        if (!prerun(g_order[g_idx], now)) return;
        scene_begin(g_order[g_idx]);
        g_run_t0 = Timer::GetRealMs();
        g_st = ST_RUN;
        return;
    case ST_RUN: {
        int sc = g_order[g_idx];
        scene_run(sc);
        uint32_t run_el = Timer::GetRealMs() - g_run_t0;
        bool done;
        if (sc == SC_ANIM) {
            // the anim scene runs its reps, not a wall-clock slice; the cap is
            // only there so a wedged animation cannot hold the bench forever.
            done = (g_sub == 5) || run_el >= g_reps * 2500u + 2000u;
        } else {
            done = run_el >= g_secs * 1000u;
        }
        if (done) {
            scene_end();
            g_st = ST_END;
            g_t0 = Timer::GetRealMs();
        }
        return;
    }
    case ST_END:
        // give the release a moment before tearing the window down.
        if (el < 200) return;
        if (g_dump_n > g_dump_pos) { g_st = ST_DUMP; return; }
        scene_teardown(g_order[g_idx]);
        advance();
        return;
    case ST_DUMP:
        dump_pump();
        if (g_dump_n <= g_dump_pos) {
            scene_teardown(g_order[g_idx]);
            advance();
        }
        return;
    default:
        g_st = ST_OFF;
        return;
    }
}

void FrameDone(uint64_t render_ns, uint64_t present_ns, int passes) {
    (void)passes;
    if (!g_running) return;
    uint32_t work_us = (uint32_t)((render_ns + present_ns) / 1000u);
    uint32_t render_us = (uint32_t)(render_ns / 1000u);
    uint32_t present_us = (uint32_t)(present_ns / 1000u);
    rec_add(Timer::GetRealMs(), work_us, render_us, present_us, FramePacer::NowNs());
}

}  // namespace FluidBench

// end of file.
