//  the damage oracle, see gfx_oracle.h.
#include "gfx_oracle.h"
#include "window_manager.h"
#include "live_wallpaper.h"
#include "boot_anim.h"
#include "desktop.h"
#include "control_center.h"
#include "notification.h"
#include "kss.h"
#include "../drivers/graphics.h"
#include "../drivers/intel_accel.h"
#include "../drivers/intel_flip.h"
#include "../drivers/mouse.h"
#include "../drivers/keyboard.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../kernel/pmm.h"
#include "../kernel/types.h"
#include "../kernel/userspace.h"
#include "../kernel/elf_loader.h"
#include "../fs/kvfs.h"
#include "wayland_server.h"
#include "lockscreen.h"
#include "night_light.h"
#include "../apps/system_settings.h"
#include "../apps/terminal.h"
#include "../apps/file_manager.h"
#include "../apps/task_manager.h"
#include "../drivers/display_mgr.h"

namespace GfxOracle {
namespace {

bool g_start_flip = false;
bool g_quick = false;        // kurono.gfx.oracle.quick=1: halved waits, about 60-90 s in all
char g_first_bad[3][112]; int g_first_bad_n = 0;
uint64_t g_max_rects_seen = 0, g_flip_list_max = 0;
inline uint32_t qms(uint32_t v);
bool g_on = false;
bool g_shots = false;        // kurono.gfx.oracle.shots=1: hold the partial and the reference frame on screen for screendumps
bool g_verbose = true;      // maps and samples of every mismatch
bool g_done = false;
int g_sw = 0, g_sh = 0;
int g_win_vid = -1, g_win_app = -1, g_win_cl = -1, g_win_many = -1, g_win_ff = -1;
bool g_ff_mode = false;
bool g_expect_idle = false;                 // the idle client's solid colour must be on screen
uint32_t g_restore_diff = 0, g_restore_cmp = 0; bool g_idle_cmp = false; uint32_t g_idle_saved[3] = {0,0,0}; bool g_idle_saved_ok = false;
uint32_t g_idle_exact_bad = 0, g_kill_ms = 0, g_gone_max = 0, g_gone_n = 0, g_dead_window_stuck = 0, g_idle_checks = 0, g_idle_ref_bad = 0, g_idle_part_bad = 0;
uint32_t g_last_busy_ms = 0, g_q_try = 0, g_q_ok = 0;
uint64_t g_busy_prev = 0;
uint32_t g_many_n = 0;
DetachedHandle g_cl_h;
bool g_cl_started = false;
bool g_cl_failed = false;
uint32_t g_wl_seq = 0;
bool g_wl_test = false;
void bg_freeze(bool on) { if (g_wl_test) KVFS::WriteFile("/system/run/wlo_freeze", on ? "1" : "0", 1); }
bool g_frozen = false;       // the changing window stops changing while a checkpoint settles
uint32_t g_vid_n = 0;
bool g_checking = false;     // waiting for the scene to be still, then compare
uint32_t g_check_retry = 0;
uint32_t g_check_t0 = 0, g_check_frames = 0, g_check_settle = 700;
const char* g_check_name = "";
uint32_t g_frames_total = 0;
uint32_t g_frame_end_ms = 0;   // GetRealMs at the end of the last presented frame
bool g_buf_ready = false;      // the three compare buffers are allocated
bool g_boot_checked = false;   // the first desktop frame after the boot film was checked
int  g_start_w = 0, g_start_h = 0;   // the boot resolution, restored after the res check
int  g_lock_state = -1;        // >=0: the next compare draws the lock screen, not the cmp
int  g_win3[3] = {-1, -1, -1}; // three overlapping windows for the minimise test
uint32_t g_wheel_last_ms = 0, g_wheel_n = 0;   // terminal wheel injection

// pointer click state machine
int g_click_ph = 0; uint32_t g_click_t = 0; int g_click_x = 0, g_click_y = 0;
bool g_click_right = false;
inline uint32_t qms(uint32_t v) { return g_quick ? v / 2 : v; }
void click_start(int x, int y, bool right) { g_click_ph = 1; g_click_x = x; g_click_y = y; g_click_right = right; g_click_t = Timer::GetRealMs(); }
// true once the click is finished
bool click_tick() {
    uint32_t now = Timer::GetRealMs();
    uint32_t el = now - g_click_t;
    Mouse::mx = g_click_x; Mouse::my = g_click_y;
    switch (g_click_ph) {
    case 1:  // aim, button up
        Mouse::BenchButton(true, false, false);
        if (el >= 120) { g_click_ph = 2; g_click_t = now; }
        return false;
    case 2:  // press
        if (g_click_right) Mouse::BenchRightClick();
        else Mouse::BenchButton(true, true, true);
        g_click_ph = 3; g_click_t = now;
        return false;
    case 3:
        if (el < 100) { if (!g_click_right) Mouse::BenchButton(true, true, false); return false; }
        Mouse::BenchButton(true, false, false);
        g_click_ph = 4; g_click_t = now;
        return false;
    case 4:
        if (el < 100) return false;
        Mouse::BenchButton(false, false, false);
        g_click_ph = 0;
        return true;
    }
    return true;
}

// counters per phase
uint64_t g_sc_area = 0, g_sc_full = 0, g_sc_frames = 0;   // scissor passes seen at AfterPresent
struct Snap {
    uint64_t sc_area, sc_full, sc_frames;
    Graphics::PresentStats g;
    IntelAccel::FlipTotals f;
    uint32_t frames;
    uint32_t ms;
};
Snap g_snap;
void snap_take(Snap& s) {
    Graphics::GetPresentStats(&s.g);
    IntelAccel::GetFlipTotals(&s.f);
    s.frames = g_frames_total;
    s.sc_area = g_sc_area; s.sc_full = g_sc_full; s.sc_frames = g_sc_frames;
    s.ms = Timer::GetRealMs();
}
void logu(const char* k, uint64_t v) { SerialLogger::Log(k); SerialLogger::LogDec((int)v); }
struct PhSum { const char* name; uint32_t frames, kbps, full; uint64_t maxr, maxf; };
PhSum g_ph[6]; int g_ph_n = 0;
void phase_report(const char* name) {
    Snap e; snap_take(e);
    uint32_t ms = e.ms - g_snap.ms; if (!ms) ms = 1;
    uint64_t cpu_b = e.g.bytes - g_snap.g.bytes, fl_b = e.f.bytes - g_snap.f.bytes;
    uint64_t tot = cpu_b + fl_b;
    SerialLogger::Log("[oracle] phase "); SerialLogger::Log(name);
    logu(" ms=", ms);
    logu(" frames=", e.frames - g_snap.frames);
    logu(" cpu_present_frames=", e.g.frames - g_snap.g.frames);
    logu(" rects=", e.g.rects - g_snap.g.rects);
    logu(" full_cpu=", e.g.full_frames - g_snap.g.full_frames);
    logu(" flips=", e.f.flips - g_snap.f.flips);
    logu(" full_flips=", e.f.full_flips - g_snap.f.full_flips);
    logu(" flip_defers=", e.f.defers - g_snap.f.defers);
    logu(" flip_merges=", e.f.merges - g_snap.f.merges);
    logu(" dirty_overflows=", e.g.overflows - g_snap.g.overflows);
    logu(" dirty_collapses=", e.g.collapses - g_snap.g.collapses);
    logu(" scissor_full_frames=", e.sc_full - g_snap.sc_full);
    logu(" scissor_kpx_per_frame=", (e.sc_frames - g_snap.sc_frames) ? (e.sc_area - g_snap.sc_area) / (e.sc_frames - g_snap.sc_frames) / 1000u : 0);
    if (g_ph_n < 6) g_ph[g_ph_n++] = PhSum{ name, e.frames - g_snap.frames, (uint32_t)(tot * 1000u / 1024u / ms), (uint32_t)((e.g.full_frames - g_snap.g.full_frames) + (e.f.full_flips - g_snap.f.full_flips) + (e.sc_full - g_snap.sc_full)), e.g.max_rects, e.f.max_list };
    logu(" max_dirty_rects=", e.g.max_rects); logu(" max_flip_list=", e.f.max_list);
    logu(" bytes=", tot);
    logu(" kb_per_s=", tot * 1000u / 1024u / ms);
    SerialLogger::Log("\r\n");
    g_snap = e;
}

// checkpoint
uint8_t* g_back = nullptr; uint8_t* g_front = nullptr; uint8_t* g_front2 = nullptr; size_t g_cap = 0;
uint8_t* g_base = nullptr;   // the compositor frame under a lock-screen test draw
uint32_t g_fb2_cps = 0, g_fb2_bad = 0;
uint32_t g_cursor_bad = 0;
uint32_t g_cp_n = 0, g_cp_bad_front = 0, g_cp_bad_back = 0, g_cp_vis_front = 0, g_cp_vis_back = 0;
uint64_t g_worst_front = 0, g_worst_back = 0, g_worst_vis_front = 0, g_worst_vis_back = 0;

struct Diff { uint64_t n; int x0, y0, x1, y1; uint64_t vis; int maxd; };   // vis: pixels off by 16 or more in a channel
void diff_init(Diff& d, int sw, int sh) { d.vis = 0; d.maxd = 0; d.n = 0; d.x0 = sw; d.y0 = sh; d.x1 = -1; d.y1 = -1; }

void compare(const uint8_t* a, const uint8_t* b, uint32_t pitch, int sw, int sh,
             int cx, int cy, Diff& d) {
    diff_init(d, sw, sh);
    for (int y = 0; y < sh; y++) {
        const uint32_t* pa = (const uint32_t*)(a + (size_t)y * pitch);
        const uint32_t* pb = (const uint32_t*)(b + (size_t)y * pitch);
        bool cy_in = y >= cy - 2 && y < cy + 30;
        for (int x = 0; x < sw; x++) {
            if (pa[x] == pb[x]) continue;
            if (cy_in && x >= cx - 2 && x < cx + 22) continue;   // the resting software arrow
            d.n++;
            {
                int md = 0;
                for (int sft = 0; sft < 24; sft += 8) {
                    int ca = (int)((pa[x] >> sft) & 0xFF), cb = (int)((pb[x] >> sft) & 0xFF);
                    int dd = ca > cb ? ca - cb : cb - ca;
                    if (dd > md) md = dd;
                }
                if (md > d.maxd) d.maxd = md;
                if (md >= 16) d.vis++;
            }
            if (x < d.x0) d.x0 = x;
            if (x > d.x1) d.x1 = x;
            if (y < d.y0) d.y0 = y;
            if (y > d.y1) d.y1 = y;
        }
    }
}

// a coarse map of where the buffers differ: 32 px tiles, '.' none, 1-9 and
// A-Z by how many of the tile's 1024 pixels differ.
void log_map(const uint8_t* a, const uint8_t* b, uint32_t pitch, int sw, int sh, int cx, int cy) {
    const int T = 32;
    for (int ty = 0; ty < (sh + T - 1) / T; ty++) {
        char line[96]; int n = 0;
        for (int tx = 0; tx < (sw + T - 1) / T && n < 90; tx++) {
            int cnt = 0;
            for (int y = ty * T; y < ty * T + T && y < sh; y++) {
                const uint32_t* pa = (const uint32_t*)(a + (size_t)y * pitch);
                const uint32_t* pb = (const uint32_t*)(b + (size_t)y * pitch);
                bool cy_in = y >= cy - 2 && y < cy + 30;
                for (int x = tx * T; x < tx * T + T && x < sw; x++) {
                    if (pa[x] == pb[x]) continue;
                    if (cy_in && x >= cx - 2 && x < cx + 22) continue;
                    cnt++;
                }
            }
            line[n++] = !cnt ? '.' : cnt < 10 ? '1' : cnt < 100 ? '2' : cnt < 500 ? '3' : '4';
        }
        line[n] = 0;
        SerialLogger::Log("[oracle]   map "); SerialLogger::Log(line); SerialLogger::Log("\r\n");
    }
}
void log_samples(const uint8_t* a, const uint8_t* b, const uint8_t* c, uint32_t pitch, int sw, int sh, int cx, int cy) {
    int shown = 0;
    for (int y = 0; y < sh && shown < 6; y += 7) {
        const uint32_t* pa = (const uint32_t*)(a + (size_t)y * pitch);
        const uint32_t* pb = (const uint32_t*)(b + (size_t)y * pitch);
        const uint32_t* pc = (const uint32_t*)(c + (size_t)y * pitch);
        for (int x = 0; x < sw && shown < 6; x++) {
            if (pa[x] == pb[x]) continue;
            if (y >= cy - 2 && y < cy + 30 && x >= cx - 2 && x < cx + 22) continue;
            SerialLogger::Log("[oracle]   px ("); SerialLogger::LogDec(x); SerialLogger::Log(","); SerialLogger::LogDec(y);
            SerialLogger::Log(") partial 0x"); SerialLogger::LogHex(pa[x]);
            SerialLogger::Log(" reference 0x"); SerialLogger::LogHex(pb[x]);
            SerialLogger::Log(" front 0x"); SerialLogger::LogHex(pc[x]);
            SerialLogger::Log("\r\n");
            shown++;
            x += 40;
        }
    }
}

// a narrow difference: the pixels of the middle row around it, both buffers
void log_row(const uint8_t* a, const uint8_t* b, uint32_t pitch, int x0, int x1, int y) {
    const uint32_t* pa = (const uint32_t*)(a + (size_t)y * pitch);
    const uint32_t* pb = (const uint32_t*)(b + (size_t)y * pitch);
    SerialLogger::Log("[oracle]   row y="); SerialLogger::LogDec(y);
    for (int x = x0 - 4; x <= x1 + 4; x++) {
        if (x < 0) continue;
        SerialLogger::Log(" "); SerialLogger::LogDec(x); SerialLogger::Log(":"); SerialLogger::LogHex(pa[x] & 0xFFFFFF);
        SerialLogger::Log("/"); SerialLogger::LogHex(pb[x] & 0xFFFFFF);
    }
    SerialLogger::Log("\r\n");
}

void log_diff(const char* k, const Diff& d) {
    SerialLogger::Log(k);
    SerialLogger::LogDec((int)d.n);
    if (d.n) {
        SerialLogger::Log(" in ("); SerialLogger::LogDec(d.x0); SerialLogger::Log(",");
        SerialLogger::LogDec(d.y0); SerialLogger::Log(")-("); SerialLogger::LogDec(d.x1 + 1);
        SerialLogger::Log(","); SerialLogger::LogDec(d.y1 + 1); SerialLogger::Log(")");
        SerialLogger::Log(" vis="); SerialLogger::LogDec((int)d.vis);
        SerialLogger::Log(" maxd="); SerialLogger::LogDec(d.maxd);
    }
}

bool scene_moving() {
    return LiveWP::Fading() || WindowManager::HasActiveAnimations() || Taskbar::IsAnimating() || Desktop::IsAnimating() ||
           ControlCenter::IsAnimating() || KSS::Anim::Active() ||
           SystemSettings::IsAnimating() || TerminalApp::IsAnimating();
}

inline bool scaled_dummy() { return false; }

// (re)allocate the three whole-frame snapshots. called again after a mode
// change grows the frame (the resolution checkpoint).
void ensure_buffers(size_t need) {
    if (need == 0 || need <= g_cap) return;
    if (g_back)  PMM::FreeBytes(g_back,  g_cap);
    if (g_front) PMM::FreeBytes(g_front, g_cap);
    if (g_front2) PMM::FreeBytes(g_front2, g_cap);
    if (g_base)  PMM::FreeBytes(g_base,  g_cap);
    g_back = (uint8_t*)PMM::AllocBytes(need);
    g_front = (uint8_t*)PMM::AllocBytes(need);
    g_front2 = (uint8_t*)PMM::AllocBytes(need);
    g_base = (uint8_t*)PMM::AllocBytes(need);
    g_cap = (g_back && g_front) ? need : 0;
    g_buf_ready = g_cap != 0;
}

// the cpu present applies brightness and the night-light tint on the way to
// the panel (graphics.cpp apply_tone). the reference frame does not go through
// that pass, so tone it before comparing it with the front buffer.
inline uint32_t present_tone(uint32_t c) {
    int dim = Graphics::GetBrightness();
    int night = Graphics::GetNightLight();
    if (dim >= 100 && night <= 0) return c;
    uint32_t a = (c >> 24) & 0xFF;
    int nr = (c >> 16) & 0xFF, ng = (c >> 8) & 0xFF, nb = c & 0xFF;
    if (dim < 100) { nr = nr * dim / 100; ng = ng * dim / 100; nb = nb * dim / 100; }
    if (night > 0) {
        if (night > 100) night = 100;
        ng = ng * (100 - night / 5) / 100;
        nb = nb * (100 - (night * 2) / 5) / 100;
    }
    if (nr < 0) nr = 0; else if (nr > 255) nr = 255;
    if (ng < 0) ng = 0; else if (ng > 255) ng = 255;
    if (nb < 0) nb = 0; else if (nb > 255) nb = 255;
    return (a << 24) | ((uint32_t)nr << 16) | ((uint32_t)ng << 8) | (uint32_t)nb;
}

// compare the front buffer with the reference after the present tone
void compare_tone(const uint8_t* a, const uint8_t* b, uint32_t pitch, int sw, int sh,
                  int cx, int cy, Diff& d) {
    diff_init(d, sw, sh);
    for (int y = 0; y < sh; y++) {
        const uint32_t* pa = (const uint32_t*)(a + (size_t)y * pitch);
        const uint32_t* pb = (const uint32_t*)(b + (size_t)y * pitch);
        bool cy_in = y >= cy - 2 && y < cy + 30;
        for (int x = 0; x < sw; x++) {
            uint32_t t = present_tone(pb[x]);
            if (pa[x] == t) continue;
            if (cy_in && x >= cx - 2 && x < cx + 22) continue;
            d.n++;
            {
                int md = 0;
                for (int sft = 0; sft < 24; sft += 8) {
                    int ca = (int)((pa[x] >> sft) & 0xFF), cb = (int)((t >> sft) & 0xFF);
                    int dd = ca > cb ? ca - cb : cb - ca;
                    if (dd > md) md = dd;
                }
                if (md > d.maxd) d.maxd = md;
                if (md >= 16) d.vis++;
            }
            if (x < d.x0) d.x0 = x;
            if (x > d.x1) d.x1 = x;
            if (y < d.y0) d.y0 = y;
            if (y > d.y1) d.y1 = y;
        }
    }
}

void do_compare(const char* name, bool unsettled) {
    uint8_t* bb = Graphics::GetBackBuffer();
    uint8_t* fb = Graphics::GetFrontBuffer();
    const int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    const uint32_t pitch = Graphics::GetPitch();
    const size_t need = (size_t)pitch * (size_t)sh;
    const bool scaled = Graphics::GetUIScale() != 100;
    if (!bb || !fb || Graphics::GetBpp() != 32) {
        SerialLogger::Log("[oracle] cp "); SerialLogger::Log(name); SerialLogger::Log(": skipped (no 32 bpp buffers)\r\n");
        return;
    }
    ensure_buffers(need);
    if (!g_back || !g_front || need > g_cap) {
        SerialLogger::Log("[oracle] cp "); SerialLogger::Log(name); SerialLogger::Log(": skipped (no ram for the compare buffers)\r\n");
        return;
    }
    int ax = -1000, ay = -1000;
    if (!Mouse::LastSoftwarePos(ax, ay)) { ax = -1000; ay = -1000; }
    // the lock screen draws straight into the back buffer and presents the whole
    // screen itself. draw its frame here as the partial state, put it on screen,
    // then draw it once more as the reference.
    if (g_lock_state >= 0 && g_base) {
        memcpy(g_base, bb, need);                    // the frame the lock ui covers
        LockScreen::PaintForTest(g_lock_state);
        Graphics::MarkFullScreenDirty();
        Graphics::SwapBuffers();
        IntelFlip::Settle(50);                       // the direct flip: shown, and the back buffer is another one now
        bb = Graphics::GetBackBuffer();
    }
    memcpy(g_back, bb, need);
    if (!scaled) memcpy(g_front, fb, need);
    // the flip buffer the scanout was sent (ordinary ram on hardware: no ggtt readback): copied row by
    // row into g_front2 at the compositor pitch. on the qemu stand-in both this and the real framebuffer
    // are compared; on hardware the real framebuffer is not what is displayed, so only this one.
    bool have_fb2 = false, standin = true;
    {
        const uint8_t* fp = nullptr; uint32_t fpitch = 0; int fw = 0, fh = 0;
        if (!scaled && IntelAccel::FlipFrontBuffer(&fp, &fpitch, &fw, &fh, &standin) && fw == sw && fh == sh && g_front2) {
            for (int y = 0; y < sh; y++) memcpy(g_front2 + (size_t)y * pitch, fp + (size_t)y * fpitch, (size_t)sw * 4u);
            have_fb2 = true;
        }
    }
    if (g_lock_state >= 0 && g_base) {
        memcpy(bb, g_base, need);                    // same base: the lock draw is translucent
        LockScreen::PaintForTest(g_lock_state);      // the truth: the same lock frame
    } else {
        Timer::HoldUiMs(true, g_frame_end_ms);        // animations step by what the checked frame stepped, nothing more
        DesktopEnvironment::RenderReference();       // the truth, in the back buffer
        Timer::HoldUiMs(false, 0);
    }
    if (g_expect_idle && g_lock_state < 0 && g_win_cl > 0 && !scaled_dummy()) {
        // the client committed one solid frame and has been silent since: its colour must be on
        // screen in the default renderer's frame (bb now) and in the partial frames (g_back)
        Window* w = WindowManager::GetWindow(g_win_cl);
        if (w && w->visible && w->state != WIN_MINIMIZED) {
                        const int pts[3][2] = { { 10, w->content_h - 10 }, { w->content_w - 10, 10 }, { w->content_w - 10, w->content_h - 10 } };
            int rb = 0, pb = 0;
            for (int i = 0; i < 3; i++) {
                int px = w->content_x + pts[i][0], py = w->content_y + pts[i][1];
                if (px < 0 || py < 0 || px >= sw || py >= sh) continue;
                // within 8 levels counts as present: a restored window can sit a level or two darker
                auto off = [](uint32_t v) { int m = 0; const uint32_t t = 0xFF3A7BD5u; for (int sft = 0; sft < 24; sft += 8) { int d = (int)((v >> sft) & 0xFF) - (int)((t >> sft) & 0xFF); if (d < 0) d = -d; if (d > m) m = d; } return m > 8; };
                if (off(*(const uint32_t*)(bb + (size_t)py * pitch + (size_t)px * 4u))) rb++;
                if (off(*(const uint32_t*)(g_back + (size_t)py * pitch + (size_t)px * 4u))) pb++;
            }
            // exact: the window's pixels after minimise and restore must equal those before
            {
                const uint32_t v = *(const uint32_t*)(bb + (size_t)(w->content_y + pts[0][1]) * pitch + (size_t)(w->content_x + pts[0][0]) * 4u);
                {   // every check: the three sample pixels and where the other window is
                    SerialLogger::Log("[oracle]   idle samples:");
                    for (int q = 0; q < 3; q++) { SerialLogger::Log(" 0x"); SerialLogger::LogHex(*(const uint32_t*)(bb + (size_t)(w->content_y + pts[q][1]) * pitch + (size_t)(w->content_x + pts[q][0]) * 4u)); }
                    Window* aw = WindowManager::GetWindow(g_win_app);
                    SerialLogger::Log(" client "); SerialLogger::LogDec(w->x); SerialLogger::Log(","); SerialLogger::LogDec(w->y); SerialLogger::Log(" "); SerialLogger::LogDec(w->w); SerialLogger::Log("x"); SerialLogger::LogDec(w->h);
                    if (aw) { SerialLogger::Log(" app "); SerialLogger::LogDec(aw->x); SerialLogger::Log(","); SerialLogger::LogDec(aw->y); SerialLogger::Log(" "); SerialLogger::LogDec(aw->w); SerialLogger::Log("x"); SerialLogger::LogDec(aw->h); SerialLogger::Log(" appfocused="); SerialLogger::LogDec(aw->focused ? 1 : 0); }
                    SerialLogger::Log("\r\n");
                }
                if (v != 0xFF3A7BD5u) {
                    g_idle_exact_bad++;
                    SerialLogger::Log("[oracle]   not exact: px 0x"); SerialLogger::LogHex(v);
                    SerialLogger::Log(" alpha="); SerialLogger::LogDec((int)w->alpha);
                    SerialLogger::Log(" anim_kind="); SerialLogger::LogDec((int)w->anim_kind);
                    SerialLogger::Log(" fx_mode="); SerialLogger::LogDec((int)w->fx_mode);
                    SerialLogger::Log(" focused="); SerialLogger::LogDec(w->focused ? 1 : 0);
                    SerialLogger::Log(" fx_op*1000="); SerialLogger::LogDec((int)(w->fx_op.x * 1000.0f));
                    SerialLogger::Log(" fx_el*1000="); SerialLogger::LogDec((int)(w->fx_el.x * 1000.0f));
                    SerialLogger::Log("\r\n");
                }
            }
            {
                uint32_t cur[3];
                for (int q = 0; q < 3; q++) cur[q] = *(const uint32_t*)(bb + (size_t)(w->content_y + pts[q][1]) * pitch + (size_t)(w->content_x + pts[q][0]) * 4u);
                if (!g_idle_saved_ok) { for (int q = 0; q < 3; q++) g_idle_saved[q] = cur[q]; g_idle_saved_ok = true; }
                else if (g_idle_cmp) {
                    g_restore_cmp++;
                    int dl = 0;
                    for (int q = 0; q < 3; q++) for (int sft = 0; sft < 24; sft += 8) { int d = (int)((cur[q] >> sft) & 0xFF) - (int)((g_idle_saved[q] >> sft) & 0xFF); if (d < 0) d = -d; if (d > dl) dl = d; }
                    if (dl) g_restore_diff++;
                    SerialLogger::Log("[oracle]   restored window vs before minimise: max level difference "); SerialLogger::LogDec(dl); SerialLogger::Log("\r\n");
                }
            }
            g_idle_checks++;
            if (rb) g_idle_ref_bad++;
            if (pb) g_idle_part_bad++;
            SerialLogger::Log("[oracle]   idle client colour: default frame "); SerialLogger::Log(rb ? "LOST" : "present");
            SerialLogger::Log(", partial frame "); SerialLogger::Log(pb ? "LOST" : "present");
            if (rb || pb) {
                SerialLogger::Log(" content rect "); SerialLogger::LogDec(w->content_x); SerialLogger::Log(","); SerialLogger::LogDec(w->content_y);
                SerialLogger::Log(" "); SerialLogger::LogDec(w->content_w); SerialLogger::Log("x"); SerialLogger::LogDec(w->content_h);
                int px = w->content_x + pts[0][0], py = w->content_y + pts[0][1];
                if (px >= 0 && py >= 0 && px < sw && py < sh) { SerialLogger::Log(" default px 0x"); SerialLogger::LogHex(*(const uint32_t*)(bb + (size_t)py * pitch + (size_t)px * 4u)); SerialLogger::Log(" partial px 0x"); SerialLogger::LogHex(*(const uint32_t*)(g_back + (size_t)py * pitch + (size_t)px * 4u)); }
            }
            SerialLogger::Log("\r\n");
        }
    }
    Diff df, db;
    compare(g_back, bb, pitch, sw, sh, ax, ay, db);
    // the cpu front path applies brightness/night light; tone the reference the
    // same way before comparing (the flip buffer got the tone on its copy).
    const bool toned_front = Graphics::GetNightLight() > 0 || Graphics::GetBrightness() < 100;
    if (!scaled) {
        if (have_fb2 && !standin) compare(g_front2, bb, pitch, sw, sh, ax, ay, df);
        else if (toned_front)     compare_tone(g_front, bb, pitch, sw, sh, ax, ay, df);
        else                      compare(g_front, bb, pitch, sw, sh, ax, ay, df);
    } else diff_init(df, sw, sh);
    Diff d2; diff_init(d2, sw, sh);
    if (have_fb2 && standin) { compare(g_front2, bb, pitch, sw, sh, ax, ay, d2); if (d2.n && !df.n) df = d2; }
    if (have_fb2) { g_fb2_cps++; if (d2.n) g_fb2_bad++; }
    if (g_verbose && (db.n || (!scaled && df.n))) {
        log_map(g_back, bb, pitch, sw, sh, ax, ay);
        log_samples(g_back, bb, scaled ? g_back : g_front, pitch, sw, sh, ax, ay);
        if (db.n && db.x1 - db.x0 < 4) log_row(g_back, bb, pitch, db.x0, db.x1, (db.y0 + db.y1) / 2);
    }
    if (g_shots && (db.n || (!scaled && df.n))) {
        // diagnosis only: A = what the partial path left on the screen, B = the reference
        SerialLogger::Log("[oracle] shot A "); SerialLogger::LogDec((int)g_cp_n + 1); SerialLogger::Log("\r\n");
        uint32_t t = Timer::GetRealMs(); while (Timer::GetRealMs() - t < 2500) { }
        Graphics::MarkFullScreenDirty(); Graphics::SwapBuffers();
        SerialLogger::Log("[oracle] shot B "); SerialLogger::LogDec((int)g_cp_n + 1); SerialLogger::Log("\r\n");
        t = Timer::GetRealMs(); while (Timer::GetRealMs() - t < 2500) { }
    }
    memcpy(bb, g_back, need);                        // leave the state as the partial frames made it
    Graphics::ClearDirtyRegions();
    if (g_lock_state >= 0) {
        // the real login marks the whole screen dirty as it leaves the lock ui
        // (kernel_processes), so the next frame must repaint all of it.
        g_lock_state = -1;
        Graphics::MarkFullScreenDirty();
        Graphics::MarkUIDirty();
    }
    g_cp_n++;
    if (db.n) g_cp_bad_back++;
    if (!scaled && df.n) g_cp_bad_front++;
    if (db.vis) g_cp_vis_back++;
    if (!scaled && df.vis) g_cp_vis_front++;
    if (db.vis > g_worst_vis_back) g_worst_vis_back = db.vis;
    if (df.vis > g_worst_vis_front) g_worst_vis_front = df.vis;
    if (db.n > g_worst_back) g_worst_back = db.n;
    if (df.n > g_worst_front) g_worst_front = df.n;
    SerialLogger::Log("[oracle] cp ");
    SerialLogger::LogDec((int)g_cp_n); SerialLogger::Log(" "); SerialLogger::Log(name);
    log_diff(": back_diff=", db);
    if (scaled) SerialLogger::Log(" front_diff=n/a(scaled)"); else log_diff(" front_diff=", df);
    {   // the arrow must be where the pointer is (logical coordinates) at every ui scale
        int px = Mouse::mx, py = Mouse::my, cx2 = -1, cy2 = -1;
        bool have = Mouse::LastSoftwarePos(cx2, cy2);
        bool ok = have && (cx2 - px < 3 && px - cx2 < 3) && (cy2 - py < 3 && py - cy2 < 3);
        SerialLogger::Log(" cursor scale="); SerialLogger::LogDec(Graphics::GetUIScale());
        SerialLogger::Log(" ptr=("); SerialLogger::LogDec(px); SerialLogger::Log(","); SerialLogger::LogDec(py);
        SerialLogger::Log(") arrow=("); SerialLogger::LogDec(cx2); SerialLogger::Log(","); SerialLogger::LogDec(cy2);
        SerialLogger::Log(ok ? ") ok" : ") WRONG");
        if (!ok) g_cursor_bad++;
    }
    SerialLogger::Log(unsettled ? " UNSETTLED" : "");
    SerialLogger::Log("\r\n");
    if ((db.n || df.n) && g_first_bad_n < 3) {   // a short line for the summary block
        char* d = g_first_bad[g_first_bad_n++]; int k = 0;
        auto put = [&](const char* t) { while (*t && k < 100) d[k++] = *t++; };
        auto putn = [&](int v) { char r[12]; int q = 0; if (v < 0) { d[k++] = '-'; v = -v; } if (!v) r[q++] = '0'; while (v) { r[q++] = (char)('0' + v % 10); v /= 10; } while (q && k < 108) d[k++] = r[--q]; };
        putn((int)g_cp_n); put(" "); put(name); put(" back "); putn((int)db.n); put("px ("); putn(db.x0); put(","); putn(db.y0); put(")-("); putn(db.x1 + 1); put(","); putn(db.y1 + 1);
        put(") front "); putn((int)df.n); put("px ("); putn(df.x0); put(","); putn(df.y0); put(")-("); putn(df.x1 + 1); put(","); putn(df.y1 + 1); put(")");
        d[k] = 0;
    }
}

void begin_check(const char* name, uint32_t settle_ms) {
    bg_freeze(true);
    g_checking = true;
    g_frozen = true;
    g_check_t0 = Timer::GetRealMs();
    g_check_frames = 0;
    g_check_retry = 0;
    g_check_name = name;
    g_check_settle = qms(settle_ms);
    SerialLogger::Log("[oracle] check "); SerialLogger::Log(name); SerialLogger::Log("\r\n");
}

// the video-like window: pixels depend on g_vid_n only
void vid_render(Window*, int x, int y, int w, int h) {
    for (int b = 0; b < 12; b++) {
        int by = y + (h * b) / 12, bh = (h * (b + 1)) / 12 - (h * b) / 12;
        uint32_t c = 0xFF000000u | ((((uint32_t)b * 21u + g_vid_n * 7u) & 0xFF) << 16) |
                     ((((uint32_t)b * 9u + g_vid_n * 3u) & 0xFF) << 8) | ((g_vid_n * 11u) & 0xFF);
        Graphics::FillRect(x, by, w, bh, c);
    }
    char t[32] = "video frame ";
    int n = 12; uint32_t v = g_vid_n; char r[12]; int k = 0;
    if (!v) r[k++] = '0';
    while (v && k < 11) { r[k++] = (char)('0' + v % 10); v /= 10; }
    while (k) t[n++] = r[--k];
    t[n] = 0;
    Graphics::DrawString(x + 12, y + 12, t, 0xFFFFFFFFu, 0xFF000000u);
}
// 100 small squares, each changing every frame: the frame's damage is 100 rects, more than the
// dirty list (32) and the flip list (32) hold.
void many_render(Window*, int x, int y, int w, int h) {
    Graphics::FillRect(x, y, w, h, 0xFF101820u);
    for (int i = 0; i < 100; i++) {
        int gx = i % 10, gy = i / 10;
        uint32_t c = 0xFF000000u | (((uint32_t)i * 13u + g_many_n * 9u) & 0xFFu) << 16 | (((uint32_t)i * 7u + g_many_n * 5u) & 0xFFu) << 8 | ((g_many_n * 17u + (uint32_t)i) & 0xFFu);
        Graphics::FillRect(x + 4 + gx * (w / 10), y + 4 + gy * (h / 10), 24, 24, c);
    }
}
void app_render(Window*, int x, int y, int w, int h) {
    Graphics::FillRect(x, y, w, h, 0xFF2A2F3Cu);
    for (int yy = 10; yy + 18 < h; yy += 22)
        Graphics::DrawString(x + 12, y + yy, "an app window dragged over the video", 0xFFE0E4F0u, 0xFF2A2F3Cu);
}
// three overlapping windows with different content, for the minimise/restore
// and focus/shadow checks.
void w3a_render(Window*, int x, int y, int w, int h) {
    Graphics::FillRect(x, y, w, h, 0xFF1D3557u);
    for (int yy = 12; yy + 18 < h; yy += 24) Graphics::DrawString(x + 12, y + yy, "stack a: text under a stacked window", 0xFFE8F1FFu, 0xFF1D3557u);
}
void w3b_render(Window*, int x, int y, int w, int h) {
    Graphics::FillRect(x, y, w, h, 0xFF3A2E4Fu);
    for (int yy = 12; yy + 18 < h; yy += 24) Graphics::DrawString(x + 12, y + yy, "stack b: the middle window", 0xFFF2EAFEu, 0xFF3A2E4Fu);
}
void w3c_render(Window*, int x, int y, int w, int h) {
    Graphics::FillRect(x, y, w, h, 0xFF4A3B1Eu);
    for (int yy = 12; yy + 18 < h; yy += 24) Graphics::DrawString(x + 12, y + yy, "stack c: the top window", 0xFFFFF6DEu, 0xFF4A3B1Eu);
}

float fsin(float x) {
    const float PI = 3.14159265f, TWO_PI = 6.2831853f;
    while (x > PI) x -= TWO_PI;
    while (x < -PI) x += TWO_PI;
    float x2 = x * x;
    return x * (1.0f - x2 / 6.0f * (1.0f - x2 / 20.0f * (1.0f - x2 / 42.0f * (1.0f - x2 / 72.0f))));
}
float fcos(float x) { return fsin(x + 1.5707963f); }

void park() { Mouse::mx = g_sw - 30; Mouse::my = g_sh / 2; }

// the boot/app windows are found by their exact wm title.
bool title_is(const char* a, const char* b) {
    int i = 0;
    for (; a[i] || b[i]; i++) if (a[i] != b[i]) return false;
    return true;
}
int find_win(const char* title) {
    Window* ws = WindowManager::GetWindows();
    for (int i = 0; i < WM_MAX_WINDOWS && ws; i++)
        if (ws[i].state != WIN_CLOSED && title_is(ws[i].title, title)) return ws[i].id;
    return -1;
}
void close_title(const char* title) {
    int id = find_win(title);
    if (id > 0) WindowManager::UserCloseWindow(id);
}

// the script: a list of ops run one after another
enum Kind { K_WAIT_DESKTOP, K_PHASE_BEGIN, K_PHASE_END, K_SLEEP, K_CIRCLE, K_CLICK, K_RCLICK, K_CHECK,
            K_MAKEWIN, K_CC, K_TOAST, K_DRAG_AIM, K_DRAG_MOVE, K_DRAG_REL, K_SCALE, K_END,
            K_HOVER, K_ALTTAB, K_MIN, K_DOWN, K_TO, K_UP,
            K_WL_START, K_WL_CMD, K_WL_CLOSE, K_MANY, K_FF_WAIT, K_QCHECK, K_FF_SCROLL, K_FF_CLOSE, K_WL_REAP, K_WL_EXPECT, K_MINCL, K_WL_GONE, K_WL_EXIT, K_FF_KEY, K_IDLE_CMP, K_FOCUSCL,
            // this test table gives coverage for more ui states.
            K_MAX, K_SNAP, K_THREE, K_MIN3, K_FOCUS, K_TOASTDUR, K_NIGHT, K_WALLPAPER,
            K_SETTINGS, K_TERM, K_TERM_WAIT, K_WHEEL, K_FILES, K_TASKMGR, K_LOCK, K_LOGIN, K_RES,
            K_ICONFILE, K_PLACE, K_FULL, K_ICONRUN,
            K_BG_START, K_BG_PLACE, K_BG_KILL, K_WFOCUS, K_WDOWN, K_WTO };   // wayland states
struct Op {
    Kind k;
    const char* name;          // checkpoint or phase name
    uint32_t ms;               // duration or settle time
    int arg;                   // which point / open or close / scale
};
int g_drag_x0 = 0, g_drag_y0 = 0;
bool g_op_cmd_sent = false;
bool g_op_started_q = false;
bool g_held = false; int g_hold_x = 0, g_hold_y = 0;
enum Pt { P_LOGO, P_FREE, P_FAR, P_APP_TITLE, P_DOCK, P_CLOSE_BTN, P_APPNAME, P_VOL, P_ICON, P_RB0, P_RB1,
          P_ICON_DST, P_RESIZE, P_RESIZE_DST, P_PARK, P_CL_TITLE, P_CL_DST, P_CL_CENTER, P_CL_RESIZE, P_CL_RESIZE_DST, P_FF_MENU, P_FF_PAGE,
          P_TM_PERF, P_FILES_ROW, P_TERM_MID, P_SETTINGS_BODY, P_ICON2 };
void pt(int which, int* x, int* y) {
    switch (which) {
    case P_LOGO:
        if (Taskbar::TopInset() > 0) { *x = 20; *y = Taskbar::TopInset() / 2; }
        else { *x = 24; *y = Taskbar::GetY() + 12; }
        return;
    case P_FREE: *x = g_sw * 8 / 10; *y = g_sh * 35 / 100; return;
    case P_FAR:  *x = g_sw * 9 / 10; *y = g_sh * 15 / 100; return;
    case P_DOCK: *x = g_sw * 336 / 1000; *y = g_sh - 40; return;
    case P_CLOSE_BTN: {
        Window* w = WindowManager::GetWindow(g_win_app);
        if (w) { *x = w->x + 17; *y = w->y + 12; } else { *x = 80; *y = 300; }
        return;
    }
    case P_APPNAME: *x = 100; *y = Taskbar::TopInset() / 2; return;
    case P_VOL: *x = g_sw - 194; *y = Taskbar::TopInset() / 2; return;
    case P_ICON: *x = 52; *y = 78; return;
    // another icon than the one that was just clicked: twice on one opens its program
    case P_ICON2: if (Desktop::BenchIcon(1, x, y, false)) { *x += 28; *y += 28; } return;
    case P_ICON_DST: *x = g_sw * 6 / 10; *y = g_sh * 6 / 10; return;
    case P_RB0: *x = g_sw * 62 / 100; *y = g_sh / 2; return;
    case P_RB1: *x = g_sw * 95 / 100; *y = g_sh * 75 / 100; return;
    case P_RESIZE: {
        Window* w = WindowManager::GetWindow(g_win_app);
        if (w) { *x = w->x + w->w - 2; *y = w->y + w->h - 2; } else { *x = g_sw / 2; *y = g_sh / 2; }
        return;
    }
    case P_RESIZE_DST: *x = g_drag_x0 + 110; *y = g_drag_y0 + 70; return;
    case P_FF_MENU: case P_FF_PAGE: {
        Window* w = WindowManager::GetWindow(g_win_ff);
        int cx = w ? w->x : 0, cy = w ? w->y : 0, cw = w ? w->w : g_sw, ch = w ? w->h : g_sh;
        if (which == P_FF_MENU) { *x = cx + cw - 24; *y = cy + 100; }   // the hamburger button, 100 px under the window top
        else { *x = cx + cw / 2; *y = cy + ch * 2 / 3; }
        return;
    }
    case P_CL_TITLE: case P_CL_DST: case P_CL_CENTER: case P_CL_RESIZE: case P_CL_RESIZE_DST: {
        Window* w = WindowManager::GetWindow(g_win_cl);
        int cx = w ? w->x : g_sw / 3, cy = w ? w->y : g_sh / 3, cw = w ? w->w : 320, ch = w ? w->h : 240;
        if (which == P_CL_TITLE) { *x = cx + cw / 2; *y = cy + 12; }
        else if (which == P_CL_DST) { *x = cx + cw / 2 + 140; *y = cy + 12 + 70; }
        else if (which == P_CL_CENTER) { *x = cx + cw / 2; *y = cy + ch / 2; }
        else if (which == P_CL_RESIZE) { *x = cx + cw - 2; *y = cy + ch - 2; }
        else { *x = g_drag_x0 + 90; *y = g_drag_y0 + 60; }
        return;
    }
    case P_PARK: *x = g_sw - 30; *y = g_sh / 2; return;
    case P_APP_TITLE: {
        Window* w = WindowManager::GetWindow(g_win_app);
        if (w) { *x = w->x + w->w / 2; *y = w->y + 12; } else { *x = g_sw / 2; *y = g_sh / 2; }
        return;
    }
    case P_TM_PERF: {
        // the second tab of the task manager, 36 px tall (apps/task_manager.cpp).
        Window* w = WindowManager::GetWindow(find_win("Task Manager"));
        if (w) { *x = w->content_x + 156; *y = w->content_y + 18; } else { *x = g_sw / 2; *y = g_sh / 2; }
        return;
    }
    case P_FILES_ROW: {
        // a row in the left pane's list, under tab bar + toolbar + path bar.
        Window* w = WindowManager::GetWindow(find_win("Files"));
        if (w) { *x = w->content_x + 152 + 200; *y = w->content_y + 140; } else { *x = g_sw / 2; *y = g_sh / 2; }
        return;
    }
    case P_TERM_MID: {
        Window* w = WindowManager::GetWindow(find_win("Terminal"));
        if (w) { *x = w->content_x + w->content_w / 2; *y = w->content_y + w->content_h / 2; } else { *x = g_sw / 2; *y = g_sh / 2; }
        return;
    }
    case P_SETTINGS_BODY: {
        Window* w = WindowManager::GetWindow(find_win("Settings"));
        if (w) { *x = w->content_x + w->content_w * 3 / 4; *y = w->content_y + w->content_h / 2; } else { *x = g_sw / 2; *y = g_sh / 2; }
        return;
    }
    }
    *x = g_sw / 2; *y = g_sh / 2;
}

const Op SCRIPT[] = {
    { K_WAIT_DESKTOP, "", 0, 0 },
    { K_PHASE_BEGIN, "idle", 0, 0 },     { K_SLEEP, "", 4000, 0 },  { K_PHASE_END, "idle", 0, 0 },
    { K_PHASE_BEGIN, "cursor", 0, 0 },   { K_CIRCLE, "", 4000, 0 }, { K_PHASE_END, "cursor", 0, 0 },
    { K_MAKEWIN, "", 0, 0 },
    { K_CHECK, "base", 1500, 0 },
    { K_CLICK, "", 0, P_LOGO },          { K_CHECK, "menu-open", 700, 0 },
    { K_CLICK, "", 0, P_LOGO },          { K_CHECK, "menu-closed", 700, 0 },
    { K_RCLICK, "", 0, P_FREE },         { K_CHECK, "ctx-open", 700, 0 },
    { K_CLICK, "", 0, P_FAR },           { K_CHECK, "ctx-closed", 700, 0 },
    { K_RCLICK, "", 0, P_APP_TITLE },    { K_CHECK, "wctx-open", 700, 0 },
    { K_CLICK, "", 0, P_FAR },           { K_CHECK, "wctx-closed", 700, 0 },
    { K_CC, "", 0, 1 },                  { K_CHECK, "cc-open", 1200, 0 },
    { K_CC, "", 0, 0 },                  { K_CHECK, "cc-closed", 1200, 0 },
    { K_TOAST, "", 0, 1 },               { K_CHECK, "toast-shown", 1500, 0 },
    { K_TOAST, "", 0, 0 },               { K_CHECK, "toast-gone", 1500, 0 },
    { K_DRAG_AIM, "", 0, 0 },
    { K_PHASE_BEGIN, "drag", 0, 0 },     { K_DRAG_MOVE, "", 3000, 0 }, { K_PHASE_END, "drag", 0, 0 },
    { K_SLEEP, "", 900, 0 },             { K_CHECK, "drag-hold", 300, 0 },
    { K_DRAG_REL, "", 0, 0 },            { K_CHECK, "drag-end", 700, 0 },
    { K_HOVER, "", 900, P_DOCK },        { K_CHECK, "dock-hover", 1500, 0 },
    { K_HOVER, "", 600, P_PARK },        { K_CHECK, "dock-unhover", 1500, 0 },
    { K_HOVER, "", 700, P_CLOSE_BTN },   { K_CHECK, "deco-hover", 1000, 0 },
    { K_HOVER, "", 400, P_PARK },        { K_CHECK, "deco-unhover", 1000, 0 },
    { K_CLICK, "", 0, P_APPNAME },       { K_CHECK, "appmenu-open", 1000, 0 },
    { K_CLICK, "", 0, P_FAR },           { K_CHECK, "appmenu-closed", 1000, 0 },
    { K_CLICK, "", 0, P_VOL },           { K_CHECK, "vol-open", 1000, 0 },
    { K_CLICK, "", 0, P_FAR },           { K_CHECK, "vol-closed", 1000, 0 },
    { K_TOAST, "", 0, 3 },               { K_CHECK, "toast-stack", 1800, 0 },
    { K_TOAST, "", 0, 0 },               { K_CHECK, "toast-stack-gone", 1500, 0 },
    { K_ALTTAB, "", 0, 1 },              { K_CHECK, "tab-open", 1500, 0 },
    { K_ALTTAB, "", 0, 0 },              { K_CHECK, "tab-closed", 1500, 0 },
    { K_MIN, "", 0, 1 },                 { K_CHECK, "minimized", 1800, 0 },
    { K_MIN, "", 0, 0 },                 { K_CHECK, "restored", 1800, 0 },
    { K_DOWN, "", 0, P_ICON },           { K_TO, "", 600, P_ICON_DST },
    { K_SLEEP, "", 500, 0 },             { K_CHECK, "icon-drag-hold", 800, 0 },
    { K_UP, "", 0, 0 },                  { K_CHECK, "icon-dropped", 1000, 0 },
    { K_DOWN, "", 0, P_RB0 },            { K_TO, "", 600, P_RB1 },
    { K_SLEEP, "", 500, 0 },             { K_CHECK, "rubber-hold", 800, 0 },
    { K_UP, "", 0, 0 },                  { K_CHECK, "rubber-end", 1000, 0 },
    { K_DOWN, "", 0, P_RESIZE },         { K_TO, "", 600, P_RESIZE_DST },
    { K_SLEEP, "", 500, 0 },             { K_CHECK, "resize-hold", 800, 0 },
    { K_UP, "", 0, 0 },                  { K_CHECK, "resize-end", 1000, 0 },
    { K_WL_START, "", 0, 0 },            { K_CHECK, "wl-open", 1500, 0 },
    { K_WL_CMD, "", 0, 1 },              { K_SLEEP, "", 1500, 0 },   { K_WL_CMD, "", 0, 0 },  { K_CHECK, "wl-full", 1000, 0 },
    { K_WL_CMD, "", 0, 2 },              { K_SLEEP, "", 1500, 0 },   { K_WL_CMD, "", 0, 0 },  { K_CHECK, "wl-small", 1000, 0 },
    { K_WL_CMD, "", 0, 3 },              { K_SLEEP, "", 1500, 0 },   { K_WL_CMD, "", 0, 0 },  { K_CHECK, "wl-sub", 1000, 0 },
    { K_WL_CMD, "", 0, 4 },              { K_SLEEP, "", 800, 0 },    { K_CHECK, "wl-popup-open", 1000, 0 },
    { K_WL_CMD, "", 0, 5 },              { K_SLEEP, "", 500, 0 },    { K_CHECK, "wl-popup-closed", 1000, 0 },
    { K_WL_CMD, "", 0, 6 },              { K_WL_EXPECT, "", 0, 1 }, { K_SLEEP, "", 600, 0 }, { K_CHECK, "wl-idle", 1000, 0 },
    { K_WL_EXPECT, "", 0, 0 },           { K_MINCL, "", 0, 1 },      { K_CHECK, "wl-idle-minimized-1", 1500, 0 },
    { K_MINCL, "", 0, 0 },               { K_FOCUSCL, "", 0, 0 }, { K_WL_EXPECT, "", 0, 1 },  { K_IDLE_CMP, "", 0, 1 }, { K_CHECK, "wl-idle-restored-same-place", 1800, 0 }, { K_IDLE_CMP, "", 0, 0 },
    { K_DOWN, "", 0, P_APP_TITLE },      { K_TO, "", 700, P_CL_CENTER }, { K_SLEEP, "", 300, 0 }, { K_UP, "", 0, 0 }, { K_CHECK, "wl-idle-after-drag", 1000, 0 },
    { K_SCALE, "", 0, 125 },             { K_CHECK, "wl-idle-scale125", 1000, 0 },
    { K_SCALE, "", 0, 100 },             { K_CHECK, "wl-idle-scale100", 1500, 0 },
    { K_WL_EXPECT, "", 0, 0 },           { K_MINCL, "", 0, 1 },      { K_CHECK, "wl-idle-minimized", 1500, 0 },
    { K_MINCL, "", 0, 0 },               { K_WL_EXPECT, "", 0, 1 },  { K_CHECK, "wl-idle-restored", 1800, 0 }, { K_WL_EXPECT, "", 0, 0 },
    { K_WL_CMD, "", 0, 1 },              { K_DOWN, "", 0, P_CL_TITLE }, { K_TO, "", 700, P_CL_DST },
    { K_SLEEP, "", 300, 0 },             { K_UP, "", 0, 0 },         { K_WL_CMD, "", 0, 0 },  { K_CHECK, "wl-dragged", 1000, 0 },
    { K_DOWN, "", 0, P_APP_TITLE },      { K_TO, "", 700, P_CL_CENTER }, { K_SLEEP, "", 400, 0 }, { K_CHECK, "wl-under-native-drag", 1000, 0 },
    { K_UP, "", 0, 0 },                  { K_CHECK, "wl-under-native-dropped", 1000, 0 },
    { K_DOWN, "", 0, P_CL_RESIZE },      { K_TO, "", 600, P_CL_RESIZE_DST }, { K_SLEEP, "", 500, 0 }, { K_CHECK, "wl-resize-hold", 1000, 0 },
    { K_UP, "", 0, 0 },                  { K_SLEEP, "", 800, 0 },    { K_CHECK, "wl-resize-end", 1500, 0 },
    { K_WL_CMD, "", 0, 1 },              { K_SLEEP, "", 400, 0 },    { K_WL_CLOSE, "", 0, 0 }, { K_WL_REAP, "", 0, 0 }, { K_SLEEP, "", 1000, 0 }, { K_CHECK, "wl-closed", 1000, 0 },
    { K_WL_START, "", 0, 1 },            { K_SLEEP, "", 800, 0 },    { K_WL_EXIT, "", 0, 0 },  { K_SLEEP, "", 400, 0 }, { K_WL_REAP, "", 0, 0 }, { K_WL_GONE, "", 0, 0 },  { K_SLEEP, "", 800, 0 }, { K_CHECK, "wl-dead-client", 1000, 0 },
    { K_PHASE_BEGIN, "many", 0, 0 },     { K_MANY, "", 0, 1 },       { K_SLEEP, "", 1500, 0 },  { K_PHASE_END, "many", 0, 0 },
    { K_CHECK, "many-rects", 1200, 0 },  { K_MANY, "", 0, 0 },       { K_CHECK, "many-gone", 1000, 0 },
    { K_SCALE, "", 0, 125 },             { K_CHECK, "scale125", 1000, 0 },
    { K_CIRCLE, "", 1200, 0 },           { K_CHECK, "scale125-moved", 1000, 0 },
    { K_SCALE, "", 0, 150 },             { K_CHECK, "scale150", 1000, 0 },
    { K_CIRCLE, "", 1200, 0 },           { K_CHECK, "scale150-moved", 1000, 0 },
    { K_SCALE, "", 0, 100 },             { K_CHECK, "scale100", 1500, 0 },
    // this test table covers more ui states.
    { K_MAX, "", 0, 1 },                 { K_CHECK, "maximized", 1400, 0 },
    { K_MAX, "", 0, 0 },                 { K_CHECK, "max-restored", 1400, 0 },
    { K_SNAP, "", 0, 0 },                { K_CHECK, "snap-left", 1400, 0 },
    { K_SNAP, "", 0, 1 },                { K_CHECK, "snap-right", 1400, 0 },
    { K_SNAP, "", 0, 3 },                { K_CHECK, "snap-restored", 1400, 0 },
    { K_SNAP, "", 0, 4 },                { K_CHECK, "snap-quarter", 1400, 0 },
    { K_SNAP, "", 0, 3 },                { K_CHECK, "snap-quarter-restored", 1400, 0 },
    { K_THREE, "", 0, 1 },               { K_CHECK, "three-windows", 1600, 0 },
    { K_MIN3, "", 0, 1 },                { K_CHECK, "three-minimized", 2000, 0 },
    { K_MIN3, "", 0, 0 },                { K_CHECK, "three-restored", 2000, 0 },
    { K_HOVER, "", 600, P_PARK },        { K_CHECK, "three-cursor", 900, 0 },
    { K_FOCUS, "", 0, 1 },               { K_CHECK, "focus-app", 1200, 0 },
    { K_FOCUS, "", 0, 0 },               { K_CHECK, "focus-video", 1200, 0 },
    { K_THREE, "", 0, 0 },               { K_CHECK, "three-closed", 1400, 0 },
    { K_TOASTDUR, "", 3000, 0 },         { K_CHECK, "toast-appear", 800, 0 },
    { K_SLEEP, "", 3600, 0 },            { K_CHECK, "toast-expired", 800, 0 },
    { K_HOVER, "", 1600, P_DOCK },       { K_CHECK, "dock-tooltip", 1200, 0 },
    { K_HOVER, "", 400, P_PARK },        { K_CHECK, "dock-tooltip-gone", 1200, 0 },
    { K_NIGHT, "", 0, 1 },               { K_CHECK, "night-light", 900, 0 },
    { K_NIGHT, "", 0, 0 },               { K_CHECK, "night-light-off", 900, 0 },
    { K_WALLPAPER, "", 0, 1 },           { K_CHECK, "wallpaper-2", 1600, 0 },
    { K_WALLPAPER, "", 0, 0 },           { K_CHECK, "wallpaper-1", 1600, 0 },
    { K_SETTINGS, "", 0, 1 },            { K_CHECK, "settings-open", 1800, 0 },
    { K_SETTINGS, "", 0, 2 },            { K_CHECK, "settings-personalize", 1600, 0 },
    { K_SETTINGS, "", 0, 3 },            { K_CHECK, "settings-storage", 1600, 0 },
    { K_HOVER, "", 500, P_SETTINGS_BODY }, { K_CHECK, "settings-cursor", 900, 0 },
    { K_SETTINGS, "", 0, 0 },            { K_CHECK, "settings-closed", 1600, 0 },
    { K_TERM, "", 0, 1 },                { K_TERM_WAIT, "", 0, 0 }, { K_SLEEP, "", 300, 0 }, { K_CHECK, "term-open", 1000, 0 },
    { K_WHEEL, "", 800, 1 },             { K_CHECK, "term-scrolled", 1000, 0 },
    { K_WHEEL, "", 500, -1 },            { K_CHECK, "term-scrolled-back", 1000, 0 },
    { K_TERM, "", 0, 0 },                { K_CHECK, "term-closed", 1400, 0 },
    { K_FILES, "", 0, 1 },               { K_SLEEP, "", 1800, 0 }, { K_CHECK, "files-open", 1400, 0 },
    { K_CLICK, "", 0, P_FILES_ROW },     { K_CHECK, "files-selection", 1200, 0 },
    { K_FILES, "", 0, 0 },               { K_CHECK, "files-closed", 1400, 0 },
    { K_TASKMGR, "", 0, 1 },             { K_SLEEP, "", 1800, 0 }, { K_CHECK, "taskmgr", 1400, 0 },
    { K_CLICK, "", 0, P_TM_PERF },       { K_CHECK, "taskmgr-graphs", 1800, 0 },
    { K_TASKMGR, "", 0, 0 },             { K_CHECK, "taskmgr-closed", 1400, 0 },
    { K_LOCK, "", 0, 0 },                { K_CHECK, "lock-idle", 300, 0 },
    { K_LOCK, "", 0, 1 },                { K_CHECK, "lock-login", 300, 0 },
    { K_LOGIN, "", 0, 0 },               { K_CHECK, "login-desktop", 1800, 0 },
    { K_RES, "", 0, 0 },                 { K_CHECK, "res-change", 2600, 0 },
    { K_RES, "", 0, 1 },                 { K_CHECK, "res-restore", 2600, 0 },
    { K_END, "", 0, 0 },
};
// kurono.gfx.oracle.draw=1: every state of a desktop icon, windows over the icons and over
// each other, full screen windows. best with a live wallpaper and each theme.
#define ICONS_UNDER(n) { K_PLACE, "", 0, n }, { K_CHECK, "place-" #n, 1200, 0 }, { K_HOVER, "", 500, P_ICON }, { K_CHECK, "place-" #n "-hover", 700, 0 }, \
                       { K_HOVER, "", 300, P_PARK }, { K_CHECK, "place-" #n "-left", 700, 0 },
const Op SCRIPT_DRAW[] = {
    { K_WAIT_DESKTOP, "", 0, 0 },
    { K_CHECK, "desktop", 800, 0 },
    { K_HOVER, "", 500, P_ICON },        { K_CHECK, "icon-hover", 700, 0 },
    { K_CLICK, "", 0, P_ICON },          { K_CHECK, "icon-selected", 700, 0 },
    { K_HOVER, "", 300, P_PARK },        { K_CHECK, "icon-selected-left", 700, 0 },
    { K_CLICK, "", 0, P_FAR },           { K_CHECK, "icon-deselected", 700, 0 },
    { K_RCLICK, "", 0, P_ICON },         { K_CHECK, "icon-menu", 700, 0 },
    { K_CLICK, "", 0, P_FAR },           { K_CHECK, "icon-menu-closed", 700, 0 },
    { K_ICONFILE, "", 0, 0 },            { K_SLEEP, "", 2600, 0 },  { K_CHECK, "icon-new", 700, 0 },
    { K_ICONFILE, "", 0, 1 },            { K_SLEEP, "", 2600, 0 },  { K_CHECK, "icon-renamed", 700, 0 },
    { K_ICONFILE, "", 0, 2 },            { K_SLEEP, "", 2600, 0 },  { K_CHECK, "icon-removed", 700, 0 },
    { K_ICONRUN, "", 1500, 1 },          { K_CHECK, "icons-moved", 500, 0 },
    { K_MAKEWIN, "", 0, 0 },             { K_CHECK, "windows", 1500, 0 },
    { K_ICONRUN, "", 1500, 1 },          { K_CHECK, "icons-moved-under", 500, 0 },
    { K_ICONRUN, "", 0, 0 },             { K_CHECK, "icons-back", 500, 0 },
    ICONS_UNDER(1) ICONS_UNDER(2) ICONS_UNDER(3) ICONS_UNDER(4)
    { K_DOWN, "", 0, P_APP_TITLE },      { K_TO, "", 900, P_ICON },  { K_CHECK, "window-over-icons-held", 500, 0 },
    { K_UP, "", 0, 0 },                  { K_CHECK, "window-over-icons", 900, 0 },
    { K_PLACE, "", 0, 2 },               { K_CHECK, "window-away", 900, 0 },
    { K_DOWN, "", 0, P_ICON2 },          { K_TO, "", 700, P_ICON_DST }, { K_SLEEP, "", 300, 0 }, { K_CHECK, "icon-drag-hold", 700, 0 },
    { K_UP, "", 0, 0 },                  { K_CHECK, "icon-dropped", 900, 0 },
    { K_MAX, "", 0, 1 },                 { K_CHECK, "maximized", 1400, 0 },
    { K_HOVER, "", 500, P_ICON },        { K_CHECK, "maximized-hover", 700, 0 },
    { K_MAX, "", 0, 0 },                 { K_CHECK, "max-restored", 1400, 0 },
    { K_THREE, "", 0, 1 },               { K_CHECK, "stack", 1600, 0 },
    { K_FULL, "", 0, 0 },                { K_CHECK, "full-screen", 1800, 0 },
    { K_HOVER, "", 500, P_ICON },        { K_CHECK, "full-screen-pointer", 700, 0 },
    { K_TOAST, "", 0, 1 },               { K_CHECK, "full-screen-toast", 1500, 0 },
    { K_TOAST, "", 0, 0 },               { K_CHECK, "full-screen-toast-gone", 1500, 0 },
    { K_CC, "", 0, 1 },                  { K_CHECK, "full-screen-cc", 1200, 0 },
    { K_CC, "", 0, 0 },                  { K_CHECK, "full-screen-cc-gone", 1200, 0 },
    { K_ALTTAB, "", 0, 1 },              { K_CHECK, "full-screen-tab", 1500, 0 },
    { K_ALTTAB, "", 0, 0 },              { K_CHECK, "full-screen-tab-closed", 1500, 0 },
    { K_FOCUS, "", 0, 0 },               { K_CHECK, "window-over-full-screen", 1200, 0 },
    { K_FOCUS, "", 0, 1 },               { K_CHECK, "full-screen-again", 1200, 0 },
    { K_FULL, "", 0, 0 },                { K_CHECK, "full-screen-left", 1800, 0 },
    { K_THREE, "", 0, 0 },               { K_CHECK, "stack-closed", 1400, 0 },
    { K_WL_START, "", 0, 0 },            { K_CHECK, "wl-open", 1500, 0 },
    { K_WL_CMD, "", 0, 1 },              { K_SLEEP, "", 1200, 0 },   { K_WL_CMD, "", 0, 0 },  { K_CHECK, "wl-full", 1000, 0 },
    { K_FULL, "", 0, 1 },                { K_CHECK, "wl-full-screen", 1800, 0 },
    { K_WL_CMD, "", 0, 1 },              { K_SLEEP, "", 1200, 0 },   { K_WL_CMD, "", 0, 0 },  { K_CHECK, "wl-full-screen-ran", 1000, 0 },
    { K_FULL, "", 0, 1 },                { K_CHECK, "wl-full-screen-left", 1800, 0 },
    { K_WL_CLOSE, "", 0, 0 },            { K_WL_REAP, "", 0, 0 },    { K_CHECK, "wl-closed", 1000, 0 },
    { K_END, "", 0, 0 },
};
const Op SCRIPT_FF[] = {
    { K_WAIT_DESKTOP, "", 0, 0 },
    { K_FF_WAIT, "", 0, 0 },
    { K_QCHECK, "ff-painted", 0, 0 },     { K_QCHECK, "ff-idle", 0, 0 },
    { K_CLICK, "", 0, P_FF_MENU },        { K_SLEEP, "", 1500, 0 },   { K_QCHECK, "ff-menu-open", 0, 0 },
    { K_FF_KEY, "", 0, 0 },               { K_SLEEP, "", 1000, 0 },   { K_QCHECK, "ff-menu-closed", 0, 0 },
    { K_HOVER, "", 600, P_FF_PAGE },
    { K_FF_SCROLL, "", 10000, 40 },       { K_QCHECK, "ff-scrolled", 0, 0 },
    { K_FF_SCROLL, "", 3000, -40 },       { K_QCHECK, "ff-scrolled-back", 0, 0 },
    { K_FF_CLOSE, "", 0, 0 },             { K_SLEEP, "", 3000, 0 },   { K_QCHECK, "ff-closed", 0, 0 },
    { K_END, "", 0, 0 },
};
// kurono.gfx.oracle.killtest=1: ten clients killed with their window open, then ten that exit
// normally with it open; each line reports how long the window stayed.
#define KILL1 { K_WL_START, "", 0, 1 }, { K_SLEEP, "", 700, 0 }, { K_WL_REAP, "", 0, 0 }, { K_WL_GONE, "", 0, 0 },
#define EXIT1 { K_WL_START, "", 0, 1 }, { K_SLEEP, "", 700, 0 }, { K_WL_EXIT, "", 0, 0 }, { K_WL_GONE, "", 0, 0 }, { K_WL_REAP, "", 0, 0 },
const Op SCRIPT_KILL[] = {
    { K_WAIT_DESKTOP, "", 0, 0 },
    KILL1 KILL1 KILL1 KILL1 KILL1 KILL1 KILL1 KILL1 KILL1 KILL1
    EXIT1 EXIT1 EXIT1 EXIT1 EXIT1 EXIT1 EXIT1 EXIT1 EXIT1 EXIT1
    { K_END, "", 0, 0 },
};
// kurono.gfx.oracle.tone=1: night light on while programs start and end, so the dimmed rows
// land on cpus that just came back to their idle loop
const Op SCRIPT_TONE[] = {
    { K_WAIT_DESKTOP, "", 0, 0 },
    { K_MAKEWIN, "", 0, 0 },             // draws all the time, and its width is no multiple of 4
    { K_NIGHT, "", 0, 1 },               { K_CHECK, "night-light-on", 900, 0 },
    { K_ICONRUN, "", 1500, 1 },
    KILL1 KILL1 KILL1 KILL1 KILL1 { K_ICONRUN, "", 2500, 1 }, { K_CHECK, "after-kills", 700, 0 },
    EXIT1 EXIT1 EXIT1 EXIT1 EXIT1 { K_ICONRUN, "", 2500, 1 }, { K_CHECK, "after-exits", 700, 0 },
    KILL1 KILL1 KILL1 KILL1 KILL1 EXIT1 EXIT1 EXIT1 EXIT1 EXIT1 { K_ICONRUN, "", 2500, 1 }, { K_ICONRUN, "", 0, 0 },
    { K_NIGHT, "", 0, 0 },               { K_CHECK, "night-light-off", 900, 0 },
    { K_END, "", 0, 0 },
};
// kurono.gfx.oracle.wl=1: several wayland windows, still and drawing, under and over the dragged one.
// slots: 0 the native app window, 1 still client, 2 drawing client, 3 small-damage client, 4 the
// command-driven client (subsurface, popup). ms of K_BG_PLACE / K_WTO: (xpercent + 20) * 1000 + ypercent.
#define AT(x, y) ((uint32_t)(((x) + 20) * 1000 + (y)))
#define HOLD(nm) { K_SLEEP, "", 700, 0 }, { K_CHECK, nm, 900, 0 },
#define REL(nm) { K_UP, "", 0, 0 }, { K_SLEEP, "", 400, 0 }, { K_CHECK, nm, 1000, 0 },
const Op SCRIPT_WL[] = {
    { K_WAIT_DESKTOP, "", 0, 0 },
    { K_MAKEWIN, "", 0, 0 },             { K_CHECK, "wlm-native", 1200, 0 },
    { K_WL_START, "", 0, 0 },            { K_CHECK, "wlm-main", 1500, 0 },
    { K_BG_START, "", 0, 1 },            { K_BG_START, "", 0, 2 },   { K_BG_START, "", 0, 3 },
    { K_BG_PLACE, "", AT(8, 18), 1 },    { K_BG_PLACE, "", AT(20, 30), 2 },  { K_BG_PLACE, "", AT(62, 55), 3 },
    { K_BG_PLACE, "", AT(45, 12), 4 },   { K_BG_PLACE, "", AT(36, 45), 0 },  { K_WFOCUS, "", 0, 0 },
    { K_SLEEP, "", 600, 0 },             { K_CHECK, "wlm-mix", 1200, 0 },
    { K_WDOWN, "", 0, 0 },               { K_WTO, "", AT(24, 38), 900 },  HOLD("wlm-native-over-wl-hold")
    { K_WTO, "", AT(10, 22), 900 },      HOLD("wlm-native-over-still-hold")
    { K_WTO, "", AT(72, 62), 900 },      HOLD("wlm-native-over-small-hold")   REL("wlm-native-dropped")
    { K_WDOWN, "", 0, 1 },               { K_WTO, "", AT(40, 40), 900 },  HOLD("wlm-still-drag-hold")
    { K_WTO, "", AT(70, 66), 900 },      HOLD("wlm-still-drag-hold2")     REL("wlm-still-drag-dropped")
    { K_WDOWN, "", 0, 2 },               { K_WTO, "", AT(48, 48), 900 },  HOLD("wlm-drawing-drag-hold")
    { K_WTO, "", AT(20, 24), 900 },      HOLD("wlm-drawing-drag-hold2")   REL("wlm-drawing-drag-dropped")
    { K_WDOWN, "", 0, 3 },               { K_WTO, "", AT(34, 28), 900 },  HOLD("wlm-small-drag-hold")   REL("wlm-small-drag-dropped")
    { K_WL_CMD, "", 0, 1 },
    { K_WDOWN, "", 0, 4 },               { K_WTO, "", AT(30, 42), 900 },  { K_WL_CMD, "", 0, 0 },  HOLD("wlm-main-drawing-drag-hold")
    { K_WL_CMD, "", 0, 3 },              { K_WTO, "", AT(62, 30), 900 },  { K_WL_CMD, "", 0, 0 },  HOLD("wlm-main-sub-drag-hold")   REL("wlm-main-drag-dropped")
    { K_WFOCUS, "", 0, 4 },              { K_WL_CMD, "", 0, 4 },          { K_SLEEP, "", 900, 0 }, { K_CHECK, "wlm-popup", 1000, 0 },
    { K_BG_PLACE, "", AT(30, 55), 0 },   { K_WDOWN, "", 0, 0 },           { K_WTO, "", AT(62, 42), 900 },  HOLD("wlm-popup-under-drag-hold")
    { K_WTO, "", AT(40, 62), 900 },      HOLD("wlm-popup-left-behind-hold")   REL("wlm-popup-drag-dropped")
    { K_WL_CMD, "", 0, 5 },              { K_SLEEP, "", 500, 0 },         { K_CHECK, "wlm-popup-closed", 1000, 0 },
    { K_BG_PLACE, "", AT(-7, 55), 3 },   { K_BG_PLACE, "", AT(90, 40), 2 },   { K_CHECK, "wlm-outside", 1200, 0 },
    { K_BG_PLACE, "", AT(30, 30), 0 },   { K_WDOWN, "", 0, 0 },           { K_WTO, "", AT(8, 58), 900 },   HOLD("wlm-native-over-outside-left-hold")
    { K_WTO, "", AT(92, 42), 900 },      HOLD("wlm-native-over-outside-right-hold")   REL("wlm-native-outside-dropped")
    { K_WDOWN, "", 0, 3 },               { K_WTO, "", AT(25, 62), 900 },  HOLD("wlm-outside-drag-in-hold")
    { K_WTO, "", AT(3, 50), 900 },       HOLD("wlm-outside-drag-out-hold")    REL("wlm-outside-drag-dropped")
    { K_TOAST, "", 0, 1 },               { K_CHECK, "wlm-toast", 1500, 0 },
    { K_BG_PLACE, "", AT(40, 30), 0 },   { K_WDOWN, "", 0, 0 },           { K_WTO, "", AT(86, 9), 900 },   HOLD("wlm-toast-drag-under-hold")
    { K_WTO, "", AT(60, 30), 900 },      HOLD("wlm-toast-drag-away-hold")     REL("wlm-toast-drag-dropped")
    { K_TOAST, "", 0, 3 },               { K_WDOWN, "", 0, 2 },           { K_WTO, "", AT(82, 14), 900 },  HOLD("wlm-toast-stack-wl-drag-hold")
    REL("wlm-toast-stack-wl-drag-dropped")   { K_TOAST, "", 0, 0 },       { K_CHECK, "wlm-toast-gone", 1500, 0 },
    { K_BG_PLACE, "", AT(20, 30), 2 },   { K_BG_PLACE, "", AT(45, 45), 0 },   { K_WDOWN, "", 0, 0 },       { K_WTO, "", AT(30, 40), 900 },
    { K_BG_KILL, "", 0, 2 },             { K_SLEEP, "", 900, 0 },         { K_CHECK, "wlm-killed-under-drag-hold", 900, 0 },
    { K_WTO, "", AT(66, 58), 900 },      HOLD("wlm-killed-under-drag-moved")  REL("wlm-killed-dropped")
    { K_WDOWN, "", 0, 1 },               { K_WTO, "", AT(40, 30), 700 },  { K_BG_KILL, "", 0, 1 },  { K_SLEEP, "", 900, 0 },  { K_CHECK, "wlm-dragged-client-killed", 900, 0 },
    REL("wlm-dragged-client-killed-released")
    { K_WL_CLOSE, "", 0, 0 },            { K_WL_REAP, "", 0, 0 },         { K_CHECK, "wlm-main-closed", 1000, 0 },
    { K_END, "", 0, 0 },
};
#undef AT
#undef HOLD
#undef REL
const Op* g_script = SCRIPT;
int g_nops = (int)(sizeof(SCRIPT) / sizeof(SCRIPT[0]));
#define NOPS g_nops
int g_pc = 0;
bool g_op_started = false;
uint32_t g_op_t0 = 0;

void next() { g_pc++; g_op_started = false; }

// the oracle.wl clients
DetachedHandle g_bg_h[4];
bool g_bg_on[4] = { false, false, false, false };
int g_bg_win[4] = { -1, -1, -1, -1 };
int slot_win(int s) { return s == 0 ? g_win_app : s == 4 ? g_win_cl : (s >= 1 && s <= 3) ? g_bg_win[s] : -1; }

void summary() {
    SerialLogger::Log("[oracle] summary: checkpoints="); SerialLogger::LogDec((int)g_cp_n);
    logu(" front_mismatching=", g_cp_bad_front);
    logu(" back_mismatching=", g_cp_bad_back);
    logu(" worst_front_px=", g_worst_front);
    logu(" worst_back_px=", g_worst_back);
    logu(" visible_front_mismatching=", g_cp_vis_front);
    logu(" visible_back_mismatching=", g_cp_vis_back);
    logu(" worst_visible_front_px=", g_worst_vis_front);
    logu(" worst_visible_back_px=", g_worst_vis_back);
    logu(" cursor_wrong=", g_cursor_bad);
    SerialLogger::Log("\r\n");
    // one short block for a small disk log (well under 4 KB)
    SerialLogger::Log("[oracle] ==== SUMMARY BEGIN ====\r\n");
    SerialLogger::Log("[oracle] mode: "); SerialLogger::Log(Graphics::ScissorEnabled() ? "scissor " : "default ");
    SerialLogger::Log(g_start_flip ? "flip " : "cpu-present "); logu("size=", (uint64_t)Graphics::GetWidth()); logu("x", (uint64_t)Graphics::GetHeight());
    SerialLogger::Log(g_quick ? " quick" : ""); SerialLogger::Log("\r\n");
    if (g_ff_mode) { SerialLogger::Log("[oracle] firefox comparable checkpoints "); SerialLogger::LogDec((int)g_q_ok); SerialLogger::Log("/"); SerialLogger::LogDec((int)g_q_try); SerialLogger::Log("\r\n"); }
    SerialLogger::Log("[oracle] idle client colour checks "); SerialLogger::LogDec((int)g_idle_checks); logu(" default_lost=", g_idle_ref_bad); logu(" partial_lost=", g_idle_part_bad); logu(" restore_compared=", g_restore_cmp); logu(" restore_differ=", g_restore_diff); logu(" dead_window_stuck=", g_dead_window_stuck); logu(" dead_window_removed=", g_gone_n); logu(" slowest_ms=", g_gone_max); SerialLogger::Log("\r\n");
    SerialLogger::Log("[oracle] checkpoints "); SerialLogger::LogDec((int)g_cp_n); logu(" back_bad=", g_cp_bad_back); logu(" front_bad=", g_cp_bad_front);
    logu(" worst_px=", g_worst_back > g_worst_front ? g_worst_back : g_worst_front); logu(" flipbuf_compared=", g_fb2_cps); logu(" flipbuf_bad=", g_fb2_bad); SerialLogger::Log("\r\n");
    for (int i = 0; i < g_ph_n; i++) {
        SerialLogger::Log("[oracle] phase "); SerialLogger::Log(g_ph[i].name); logu(" frames=", g_ph[i].frames); logu(" KB/s=", g_ph[i].kbps);
        logu(" full_frames=", g_ph[i].full); logu(" max_rects=", g_ph[i].maxr); logu(" max_flip_list=", g_ph[i].maxf); SerialLogger::Log("\r\n");
    }
    {
        Graphics::PresentStats g; IntelAccel::FlipTotals f; Graphics::GetPresentStats(&g); IntelAccel::GetFlipTotals(&f);
        SerialLogger::Log("[oracle] totals: dirty_overflows="); SerialLogger::LogDec((int)g.overflows); logu(" collapses=", g.collapses);
        logu(" max_dirty_rects=", g.max_rects); SerialLogger::Log("/32"); logu(" flips=", f.flips); logu(" full_flips=", f.full_flips);
        logu(" flip_merges=", f.merges); logu(" flip_defers=", f.defers); logu(" max_flip_list=", f.max_list); SerialLogger::Log("/32\r\n");
    }
    for (int i = 0; i < g_first_bad_n; i++) { SerialLogger::Log("[oracle] bad: "); SerialLogger::Log(g_first_bad[i]); SerialLogger::Log("\r\n"); }
    SerialLogger::Log(g_cp_bad_back || g_cp_bad_front ? "[oracle] verdict: MISMATCH\r\n" : "[oracle] verdict: PASS\r\n");
    SerialLogger::Log("[oracle] ==== SUMMARY END ====\r\n[oracle] done\r\n");
}

}  // namespace

uint32_t g_soak_ms = 0, g_soak_t0 = 0, g_loops = 0;
uint32_t g_loop_cps = 0, g_loop_bad = 0;
uint64_t g_pmm_start = 0;
void Configure(bool on, bool shots, int soak_secs, bool quick, bool firefox) {
    g_quick = quick;
    if (firefox) { g_ff_mode = true; g_script = SCRIPT_FF; g_nops = (int)(sizeof(SCRIPT_FF) / sizeof(SCRIPT_FF[0])); }
    g_on = on;
    g_shots = shots;
    g_soak_ms = (uint32_t)soak_secs * 1000u;
    if (!on) return;
    SerialLogger::Log("[oracle] armed (kurono.gfx.oracle=1): waits for the desktop, then plays the scenario\r\n");
}

void SetKillTest(bool on) {
    if (on) { g_script = SCRIPT_KILL; g_nops = (int)(sizeof(SCRIPT_KILL) / sizeof(SCRIPT_KILL[0])); }
}

void SetToneTest(bool on) {
    if (on) { g_script = SCRIPT_TONE; g_nops = (int)(sizeof(SCRIPT_TONE) / sizeof(SCRIPT_TONE[0])); }
}
void SetDrawTest(bool on) {
    if (on) { g_script = SCRIPT_DRAW; g_nops = (int)(sizeof(SCRIPT_DRAW) / sizeof(SCRIPT_DRAW[0])); }
}

void SetWlTest(bool on) {   // kurono.gfx.oracle.wl=1
    if (on) { g_wl_test = true; g_script = SCRIPT_WL; g_nops = (int)(sizeof(SCRIPT_WL) / sizeof(SCRIPT_WL[0])); }
}

bool Running() { return g_on && !g_done; }

void Tick() {
    if (!g_on || g_done) return;
    uint32_t now = Timer::GetRealMs();
    if (!g_frozen && g_win_vid > 0) {
        Window* v = WindowManager::GetWindow(g_win_vid);
        if (v) {
            g_vid_n++;
            Graphics::MarkDirty(v->content_x, v->content_y, v->content_w, v->content_h);
            Graphics::MarkUIDirty();
        }
    }
    if (!g_frozen && g_win_many > 0) {
        Window* m = WindowManager::GetWindow(g_win_many);
        if (m) {
            g_many_n++;
            for (int i = 0; i < 100; i++)
                Graphics::MarkDirty(m->content_x + 4 + (i % 10) * (m->content_w / 10), m->content_y + 4 + (i / 10) * (m->content_h / 10), 24, 24);
            Graphics::MarkUIDirty();
        }
    }
    if (g_checking) {                       // the compare runs in AfterPresent
        // an idle scissored desktop presents nothing at all: ask for a frame
        // so the scene is flushed and the compare gets its turn.
        // ask for a frame every 100 ms until the compare ran: a frame per Tick kept the non-scissor
        // flip busy for ever (60 flips a second), and the checked front buffer was always one flip old.
        static uint32_t s_force = 0;
        if (now - g_check_t0 >= g_check_settle && now - s_force >= 100u) { s_force = now; Graphics::MarkUIDirty(); }
        return;
    }
    if (g_pc >= NOPS) return;
    if (g_held) { Mouse::BenchButton(true, true, false); }
    if (g_pc > 0) { g_sw = Graphics::GetWidth(); g_sh = Graphics::GetHeight(); }
    const Op& op = g_script[g_pc];
    if (!g_op_started) { g_op_started = true; g_op_t0 = now; }
    uint32_t el = now - g_op_t0;
    switch (op.k) {
    case K_WAIT_DESKTOP:
        if (g_sw <= 64 || g_sh <= 64) { g_sw = Graphics::GetWidth(); g_sh = Graphics::GetHeight(); }
        if (g_sw > 64 && g_sh > 64 && !g_buf_ready) {
            g_start_w = g_sw; g_start_h = g_sh;
            ensure_buffers((size_t)Graphics::GetPitch() * (size_t)g_sh);
        }
        if (BootAnim::Active() || BootAnim::CoversScreen()) { g_op_t0 = now; return; }
        if (!g_boot_checked && g_buf_ready) {
            // the first desktop frame the boot film reveals: every pixel the film
            // covered must come back from the scene, not from the film.
            g_boot_checked = true;
            begin_check("boot-desktop", 600);
            return;
        }
        if (el < 4000) return;
        g_sw = Graphics::GetWidth(); g_sh = Graphics::GetHeight();
        SerialLogger::Log("[oracle] start "); logu("w=", g_sw); logu(" h=", g_sh);
        SerialLogger::Log(Graphics::ScissorEnabled() ? " scissor=1" : " scissor=0");
        SerialLogger::Log(IntelAccel::FlipActive() ? " flip=1" : " flip=0");
        g_start_flip = IntelAccel::FlipActive();
        logu(" top_inset=", Taskbar::TopInset());
        SerialLogger::Log("\r\n");
        park();
        g_soak_t0 = Timer::GetRealMs();
        g_pmm_start = PMM::GetFreeMemory();
        logu("[oracle] pmm_free_kb_start=", g_pmm_start / 1024u);
        SerialLogger::Log("\r\n");
        next();
        return;
    case K_PHASE_BEGIN: snap_take(g_snap); next(); return;
    case K_PHASE_END: phase_report(op.name); next(); return;
    case K_SLEEP:
        if (el >= qms(op.ms)) next();
        return;
    case K_CIRCLE: {
        float a = 6.2831853f * (float)el / 1000.0f;
        int r = g_sh / 3;
        Mouse::mx = g_sw / 2 + (int)((float)r * fcos(a));
        Mouse::my = g_sh / 2 + (int)((float)r * fsin(a));
        if (el >= qms(op.ms)) { park(); next(); }
        return;
    }
    case K_CLICK: case K_RCLICK: {
        if (g_click_ph == 0) {
            int x, y; pt(op.arg, &x, &y);
            click_start(x, y, op.k == K_RCLICK);
        }
        if (click_tick()) next();
        return;
    }
    case K_CHECK:
        if (g_wl_test) {   // where the five windows are, so a drag that did not move shows
            SerialLogger::Log("[oracle] wlpos");
            for (int i = 0; i < 5; i++) {
                Window* w = slot_win(i) > 0 ? WindowManager::GetWindow(slot_win(i)) : nullptr;
                SerialLogger::Log(" "); if (!w || w->state == WIN_CLOSED) { SerialLogger::Log("-"); continue; }
                SerialLogger::LogDec(w->x); SerialLogger::Log(","); SerialLogger::LogDec(w->y);
            }
            SerialLogger::Log("\r\n");
        }
        begin_check(op.name, op.ms);
        next();
        return;
    case K_MAKEWIN:
        park();
        g_win_vid = WindowManager::CreateWindow("oracle video", g_sw / 16, g_sh / 6, g_sw * 5 / 12, g_sh * 5 / 12, vid_render, nullptr);
        g_win_app = WindowManager::CreateWindow("oracle app", g_sw / 4, g_sh / 3, g_sw / 3, g_sh / 3, app_render, nullptr);
        next();
        return;
    case K_CC:
        if (op.arg) ControlCenter::Open(); else ControlCenter::Close();
        Graphics::MarkUIDirty();
        park();
        next();
        return;
    case K_TOAST:
        if (op.arg) {
            for (int i = 0; i < op.arg; i++) NotificationManager::Post("Oracle", "a toast for the damage oracle", NotificationManager::ICON_INFO, 60000);
        } else NotificationManager::Clear();
        Graphics::MarkUIDirty();
        next();
        return;
    case K_DRAG_AIM:
        // press the titlebar of the app window through the normal input path
        if (g_click_ph == 0 && el < 50) { int x, y; pt(P_APP_TITLE, &x, &y); g_drag_x0 = x; g_drag_y0 = y; }
        Mouse::mx = g_drag_x0; Mouse::my = g_drag_y0;
        if (el < 150) { Mouse::BenchButton(true, false, false); return; }
        if (el < 250) { Mouse::BenchButton(true, true, true); return; }
        Mouse::BenchButton(true, true, false);
        next();
        return;
    case K_DRAG_MOVE: {
        float t = (float)el;
        float f = t / (float)op.ms; if (f > 1.0f) f = 1.0f;
        int dx = (int)(-(float)g_sw * 0.2f * f + (float)g_sw * 0.1f * fsin(6.2831853f * f * 2.0f));
        int dy = (int)((float)g_sh * 0.08f * fsin(6.2831853f * f));
        Mouse::mx = g_drag_x0 + dx; Mouse::my = g_drag_y0 + dy;
        Mouse::BenchButton(true, true, false);
        if (el >= op.ms) next();
        return;
    }
    case K_DRAG_REL:
        Mouse::BenchButton(true, false, false);
        if (el < 150) return;
        Mouse::BenchButton(false, false, false);
        park();
        next();
        return;
    case K_SCALE:
        if (Graphics::GetUIScale() != op.arg) {
            Graphics::RequestUIScale(op.arg);
            if (el < 6000) return;
            SerialLogger::Log("[oracle] note: the ui scale was not applied\r\n");
        }
        park();
        next();
        return;
    case K_HOVER: {
        int x, y; pt(op.arg, &x, &y);
        Mouse::mx = x; Mouse::my = y;
        if (op.arg == P_FF_PAGE && el < 50) { Window* fw = WindowManager::GetWindow(g_win_ff); SerialLogger::Log("[oracle] ff hover point "); SerialLogger::LogDec(x); SerialLogger::Log(","); SerialLogger::LogDec(y); if (fw) { SerialLogger::Log(" window "); SerialLogger::LogDec(fw->x); SerialLogger::Log(","); SerialLogger::LogDec(fw->y); SerialLogger::Log(" "); SerialLogger::LogDec(fw->w); SerialLogger::Log("x"); SerialLogger::LogDec(fw->h); } SerialLogger::Log("\r\n"); }
        if (el >= qms(op.ms)) next();
        return;
    }
    case K_ALTTAB:
        if (op.arg) WindowManager::AltTabStep(false); else WindowManager::AltTabCancel();
        Graphics::MarkUIDirty();
        next();
        return;
    case K_MIN:
        if (op.arg) WindowManager::Minimize(g_win_app); else WindowManager::Restore(g_win_app);
        Graphics::MarkUIDirty();
        next();
        return;
    case K_DOWN:
        if (el < 50) pt(op.arg, &g_drag_x0, &g_drag_y0);
        Mouse::mx = g_drag_x0; Mouse::my = g_drag_y0;
        if (el < 150) { Mouse::BenchButton(true, false, false); return; }
        if (el < 250) { Mouse::BenchButton(true, true, true); return; }
        g_held = true; g_hold_x = g_drag_x0; g_hold_y = g_drag_y0;
        next();
        return;
    case K_TO: {
        int tx, ty; pt(op.arg, &tx, &ty);
        float f = (float)el / (float)qms(op.ms); if (f > 1.0f) f = 1.0f;
        g_hold_x = g_drag_x0 + (int)((float)(tx - g_drag_x0) * f);
        g_hold_y = g_drag_y0 + (int)((float)(ty - g_drag_y0) * f);
        Mouse::mx = g_hold_x; Mouse::my = g_hold_y;
        if (el >= qms(op.ms)) next();
        return;
    }
    case K_BG_START: {
        const int n = op.arg;
        if (!g_bg_on[n]) {
            g_bg_on[n] = true;
            KVFS::Mkdirs("/system/run");
            Process* pr = Userspace::CanSpawnDetached() ? ElfLoader::LoadELF64FromVFS("/usr/bin/wl_shm_test", "wl_bg") : nullptr;
            const char id[2] = { (char)('0' + n), 0 };
            const char* av[] = { "wl_shm_test", "bg", id, n == 1 ? "0" : n == 2 ? "1" : "2", nullptr };
            const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user", "XDG_RUNTIME_DIR=/system/run/user/1000", "WAYLAND_DISPLAY=wayland-0", nullptr };
            const int sr = pr ? Userspace::SpawnDetached(pr, av, envp, 1000, 1000, &g_bg_h[n]) : -1;
            SerialLogger::Log("[oracle] wayland bg client "); SerialLogger::LogDec(n); SerialLogger::Log(sr == 0 ? " spawned\r\n" : " FAILED\r\n");
            if (sr != 0) { g_bg_on[n] = false; next(); return; }
        }
        Window* ws = WindowManager::GetWindows();
        for (int i = 0; i < WM_MAX_WINDOWS && ws; i++) {
            const Window& w = ws[i];
            if (w.state != WIN_CLOSED && w.title[0] == 'w' && w.title[1] == 'l' && w.title[2] == 'b' && w.title[3] == '0' + n && w.w > 0) { g_bg_win[n] = w.id; break; }
        }
        if (g_bg_win[n] > 0 || el > 20000) {
            SerialLogger::Log("[oracle] wayland bg window "); SerialLogger::LogDec(n); SerialLogger::Log(g_bg_win[n] > 0 ? " found\r\n" : " NEVER APPEARED\r\n");
            next();
        }
        return;
    }
    case K_BG_PLACE: {
        const int id = slot_win(op.arg);
        if (id > 0) { WindowManager::Focus(id); WindowManager::MoveWindow(id, g_sw * ((int)(op.ms / 1000u) - 20) / 100, g_sh * (int)(op.ms % 1000u) / 100); }
        else { SerialLogger::Log("[oracle] note: no window in slot "); SerialLogger::LogDec(op.arg); SerialLogger::Log("\r\n"); }
        Graphics::MarkUIDirty();
        next();
        return;
    }
    case K_BG_KILL:
        if (g_bg_on[op.arg] && g_bg_h[op.arg].proc) { Userspace::ReapDetached(g_bg_h[op.arg]); g_bg_h[op.arg] = DetachedHandle(); g_bg_on[op.arg] = false; }
        g_bg_win[op.arg] = -1;
        next();
        return;
    case K_WFOCUS: { const int id = slot_win(op.arg); if (id > 0) WindowManager::Focus(id); Graphics::MarkUIDirty(); next(); return; }
    case K_WDOWN: {   // press the title bar of the window in slot arg
        if (el < 50) {
            const int id = slot_win(op.arg);
            if (id > 0) WindowManager::Focus(id);
            Window* w = id > 0 ? WindowManager::GetWindow(id) : nullptr;
            if (w) { g_drag_x0 = w->x + w->w / 2; g_drag_y0 = w->y + 12; if (g_drag_x0 < 40) g_drag_x0 = 40; if (g_drag_x0 > g_sw - 40) g_drag_x0 = g_sw - 40; }
            else { g_drag_x0 = g_sw / 2; g_drag_y0 = g_sh / 2; SerialLogger::Log("[oracle] note: nothing to drag in slot "); SerialLogger::LogDec(op.arg); SerialLogger::Log("\r\n"); }
        }
        Mouse::mx = g_drag_x0; Mouse::my = g_drag_y0;
        if (el < 150) { Mouse::BenchButton(true, false, false); return; }
        if (el < 250) { Mouse::BenchButton(true, true, true); return; }
        g_held = true; g_hold_x = g_drag_x0; g_hold_y = g_drag_y0;
        next();
        return;
    }
    case K_WTO: {   // ms = the target, arg = how long
        static int fx, fy; static int at_pc = -1;
        if (at_pc != g_pc) { at_pc = g_pc; fx = g_hold_x; fy = g_hold_y; }
        const int tx = g_sw * ((int)(op.ms / 1000u) - 20) / 100, ty = g_sh * (int)(op.ms % 1000u) / 100;
        float f = (float)el / (float)qms((uint32_t)op.arg); if (f > 1.0f) f = 1.0f;
        g_hold_x = fx + (int)((float)(tx - fx) * f); g_hold_y = fy + (int)((float)(ty - fy) * f);
        Mouse::mx = g_hold_x; Mouse::my = g_hold_y;
        if (el >= qms((uint32_t)op.arg)) { at_pc = -1; next(); }
        return;
    }
    case K_UP:
        g_held = false;
        Mouse::BenchButton(true, false, false);
        if (el < 150) return;
        Mouse::BenchButton(false, false, false);
        park();
        next();
        return;
    case K_WL_START: {
        if (!g_cl_started) {
            if (!Userspace::IsReady()) Userspace::Init();
            g_cl_started = true;
            KVFS::Mkdirs("/system/run");
            KVFS::WriteFile("/system/run/wlo_cmd", "0 0", 3);
            Process* pr = Userspace::CanSpawnDetached() ? ElfLoader::LoadELF64FromVFS("/usr/bin/wl_shm_test", "wl_oracle") : nullptr;
            const char* av[] = { "wl_shm_test", "oracle", nullptr };
            const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user", "XDG_RUNTIME_DIR=/system/run/user/1000", "WAYLAND_DISPLAY=wayland-0", nullptr };
            int sr = pr ? Userspace::SpawnDetached(pr, av, envp, 1000, 1000, &g_cl_h) : -1;
            SerialLogger::Log("[oracle] wayland client spawn "); SerialLogger::Log(sr == 0 ? "ok" : "FAILED"); SerialLogger::Log("\r\n");
            if (sr != 0) { g_cl_started = false; g_win_cl = -2; g_cl_failed = true; }
        }
        if (op.arg == 1 && g_cl_started && g_win_cl == -2 && !g_cl_failed) g_win_cl = -1;
        if (g_win_cl == -2) { next(); return; }
        // find the client window by its title; a window is up once its first commit mapped it
        Window* ws = WindowManager::GetWindows();
        for (int i = 0; i < WM_MAX_WINDOWS && ws; i++) {
            const Window& w = ws[i];
            if (w.state != WIN_CLOSED && w.title[0] == 'w' && w.title[1] == 'l' && w.title[2] == 'o' && w.w > 0) { g_win_cl = w.id; break; }
        }
        if (g_win_cl > 0) { SerialLogger::Log("[oracle] wayland client window found\r\n"); next(); return; }
        if (el > 20000) { SerialLogger::Log("[oracle] wayland client window never appeared, wl checkpoints skipped\r\n"); g_win_cl = -2; next(); }
        return;
    }
    case K_WL_CMD: {
        if (g_win_cl <= 0) { next(); return; }
        if (el == 0 || !g_op_cmd_sent) {
            g_wl_seq++;
            char c[16]; int n = 0; char r[12]; int k = 0; uint32_t v = g_wl_seq;
            while (v) { r[k++] = (char)('0' + v % 10); v /= 10; }
            while (k) c[n++] = r[--k];
            c[n++] = ' '; c[n++] = (char)('0' + op.arg);
            KVFS::WriteFile("/system/run/wlo_cmd", c, (uint32_t)n);
            g_op_cmd_sent = true;
        }
        // acknowledged when the client set its title to "wlo <seq>"
        Window* w = WindowManager::GetWindow(g_win_cl);
        char want[16]; int n = 0; want[n++]='w'; want[n++]='l'; want[n++]='o'; want[n++]=' ';
        { char r[12]; int k = 0; uint32_t v = g_wl_seq; while (v) { r[k++] = (char)('0' + v % 10); v /= 10; } while (k) want[n++] = r[--k]; }
        want[n] = 0;
        bool ok = false;
        if (w) { ok = true; for (int q = 0; want[q] || w->title[q]; q++) if (want[q] != w->title[q]) { ok = false; break; } }
        if (ok || el > 4000) { if (!ok) { SerialLogger::Log("[oracle] note: the wayland client did not acknowledge, window title \""); if (w) SerialLogger::Log(w->title); SerialLogger::Log("\" wanted \""); SerialLogger::Log(want); SerialLogger::Log("\"\r\n"); } g_op_cmd_sent = false; next(); }
        return;
    }
    case K_MANY:
        if (op.arg) g_win_many = WindowManager::CreateWindow("oracle many", 20, 40 + Taskbar::TopInset(), g_sw - 40, g_sh - 120 - Taskbar::TopInset(), many_render, nullptr);
        else if (g_win_many > 0) { WindowManager::CloseWindow(g_win_many); g_win_many = -1; }
        Graphics::MarkUIDirty();
        next();
        return;
    case K_FF_WAIT: {
        Window* ws = WindowManager::GetWindows();
        for (int i = 0; i < WM_MAX_WINDOWS && ws && g_win_ff <= 0; i++) {
            const Window& w = ws[i];
            if (w.state == WIN_CLOSED || w.w < 200) continue;
            for (int q = 0; w.title[q] && q < 60; q++)
                if ((w.title[q] == 'F' && w.title[q+1] == 'i' && w.title[q+2] == 'r' && w.title[q+3] == 'e') ||
                    (w.title[q] == 'N' && w.title[q+1] == 'i' && w.title[q+2] == 'g' && w.title[q+3] == 'h') ||
                    (w.title[q] == 'M' && w.title[q+1] == 'o' && w.title[q+2] == 'z' && w.title[q+3] == 'i')) { g_win_ff = w.id; break; }
        }
        if (g_win_ff > 0 && el > 1500) { SerialLogger::Log("[oracle] firefox window found\r\n"); next(); return; }
        if (g_win_ff <= 0) g_op_t0 = now;
        if (now - g_soak_t0 > 600000u) { SerialLogger::Log("[oracle] firefox window never appeared\r\n"); g_pc = NOPS; g_done = true; summary(); }
        return;
    }
    case K_QCHECK: {
        // compare only at a quiet moment: nothing copied to the screen for 800 ms
        if (!g_op_started_q) { g_op_started_q = true; g_q_try++; }
        bool quiet = now - g_last_busy_ms >= 800u;
        if (quiet || el > 15000) {
            g_op_started_q = false;
            if (quiet) { g_q_ok++; begin_check(op.name, 300); }
            else { SerialLogger::Log("[oracle] not comparable (the screen kept changing): "); SerialLogger::Log(op.name); SerialLogger::Log("\r\n"); }
            next();
        }
        return;
    }
    case K_FF_SCROLL: {
        static uint32_t s_last = 0;
        if (now - s_last >= 50u) {
            Window* w = WindowManager::GetWindow(g_win_ff);
            if (w) WaylandServer::ForwardPointerAxis(w->x + w->w / 2, w->y + w->h * 2 / 3, 0, op.arg);
            // the wheel alone did not move the page on the screendump: also page down / up keys, a
            // few a second (the page has the keyboard focus once the menu is gone)
            static uint32_t s_key = 0;
            if (now - s_key >= 700u) {
                s_key = now;
                int k = op.arg > 0 ? KEY_PAGEDOWN : KEY_PAGEUP;
                WaylandServer::ForwardKey(k, true, 0);
                WaylandServer::ForwardKey(k, false, 0);
            }
            s_last = now;
        }
        if (el >= qms(op.ms)) next();
        return;
    }
    case K_FF_KEY:    // escape to the focused wayland window: closes Firefox's menu popup
        WaylandServer::ForwardKey(KEY_ESC, true, 0);
        WaylandServer::ForwardKey(KEY_ESC, false, 0);
        next();
        return;
    case K_FF_CLOSE:
        if (g_win_ff > 0) WindowManager::UserCloseWindow(g_win_ff);
        next();
        return;
    case K_WL_EXIT: {
        if (g_win_cl <= 0) { next(); return; }
        g_kill_ms = now;
        g_wl_seq++;
        char c[16]; int n = 0; char r[12]; int k = 0; uint32_t v = g_wl_seq;
        while (v) { r[k++] = (char)('0' + v % 10); v /= 10; }
        while (k) c[n++] = r[--k];
        c[n++] = ' '; c[n++] = '7';
        KVFS::WriteFile("/system/run/wlo_cmd", c, (uint32_t)n);
        next();
        return;
    }
    case K_WL_GONE: {
        // a client that dies with its window open: how long until the compositor removes the window?
        if (g_win_cl <= 0) { next(); return; }
        Window* w = WindowManager::GetWindow(g_win_cl);
        bool gone = !w || w->state == WIN_CLOSED;
        if (gone || el > 3000) {
            uint32_t since = now - g_kill_ms;
            if (gone) { g_gone_n++; if (since > g_gone_max) g_gone_max = since; }
            g_kill_ms = 0;
            SerialLogger::Log("[oracle] dead client window "); SerialLogger::Log(gone ? "removed after " : "STILL THERE after ");
            SerialLogger::LogDec((int)since); SerialLogger::Log(" ms\r\n");
            if (!gone) { g_dead_window_stuck++; WindowManager::CloseWindow(g_win_cl); }   // cleanup, the zombie is reported, not compared
            g_win_cl = -2;
            next();
        }
        return;
    }
    case K_WL_EXPECT: g_expect_idle = op.arg != 0; next(); return;
    case K_FOCUSCL: if (g_win_cl > 0) WindowManager::Focus(g_win_cl); Graphics::MarkUIDirty(); next(); return;
    case K_IDLE_CMP: g_idle_cmp = op.arg != 0; next(); return;   // compare the idle client's pixels with the ones saved at the first idle check, exactly
    case K_MINCL:
        if (g_win_cl > 0) { if (op.arg) WindowManager::Minimize(g_win_cl); else WindowManager::Restore(g_win_cl); }
        Graphics::MarkUIDirty();
        next();
        return;
    case K_WL_REAP:
        // the client would map a new window with its next commit: end it, the compositor drops its surfaces
        if (!g_kill_ms) g_kill_ms = now;
        if (g_cl_started && g_cl_h.proc) { Userspace::ReapDetached(g_cl_h); g_cl_h = DetachedHandle(); g_cl_started = false; }
        next();
        return;
    case K_WL_CLOSE:
        if (g_win_cl > 0) { WindowManager::CloseWindow(g_win_cl); g_win_cl = -2; }
        next();
        return;
    case K_MAX:
        if (op.arg) WindowManager::Maximize(g_win_app); else WindowManager::Restore(g_win_app);
        Graphics::MarkUIDirty();
        next();
        return;
    case K_SNAP:
        WindowManager::SnapWindow(g_win_app, op.arg);
        Graphics::MarkUIDirty();
        next();
        return;
    case K_THREE:
        if (op.arg) {
            int ww = g_sw / 3, hh = g_sh / 3;
            if (ww < 260) ww = 260;
            if (hh < 200) hh = 200;
            g_win3[0] = WindowManager::CreateWindow("oracle 3a", g_sw / 6, g_sh / 4, ww, hh, w3a_render, nullptr);
            g_win3[1] = WindowManager::CreateWindow("oracle 3b", g_sw / 6 + 70, g_sh / 4 + 60, ww, hh, w3b_render, nullptr);
            g_win3[2] = WindowManager::CreateWindow("oracle 3c", g_sw / 6 + 140, g_sh / 4 + 120, ww, hh, w3c_render, nullptr);
        } else {
            for (int i = 0; i < 3; i++) if (g_win3[i] > 0) { WindowManager::CloseWindow(g_win3[i]); g_win3[i] = -1; }
        }
        Graphics::MarkUIDirty();
        next();
        return;
    case K_ICONFILE: {
        static const char* const N[3] = { "/home/user/Desktop/oracle one.txt", "/home/user/Desktop/oracle two has a long name.txt", "" };
        int r = op.arg == 0 ? KVFS::WriteFile(N[0], "x", 1) : op.arg == 1 ? KVFS::Move(N[0], N[1]) : KVFS::Unlink(N[1]);
        if (r < 0) { SerialLogger::Log("[oracle] note: the icon file step failed "); SerialLogger::LogDec(r); SerialLogger::Log("\r\n"); }
        next();
        return;
    }
    case K_ICONRUN: {   // three icons cross the desktop, a step every frame; 0 = back home
        static int hx[3], hy[3]; static bool have = false;
        if (!have) for (int i = 0; i < 3; i++) Desktop::BenchIcon(i, &hx[i], &hy[i], false);
        have = true;
        for (int i = 0; i < 3; i++) {
            int x = hx[i], y = hy[i];
            if (op.arg) { x = (int)(g_sw * (0.10f + 0.25f * (float)i) + (float)g_sw * 0.2f * (float)el / (float)qms(op.ms)); y = g_sh / 4 + i * g_sh / 6 + (int)((float)g_sh * 0.1f * fsin((float)el / 200.0f)); }
            Desktop::BenchIcon(i, &x, &y, true);
        }
        if (!op.arg) have = false;
        if (!op.arg || el >= qms(op.ms)) next();
        return;
    }
    case K_PLACE: {
        // over the whole icon column, beside it, over half of it, over the dock and the bar
        const int top = Taskbar::TopInset();
        const int at[4][4] = { { -8, top, 420, g_sh * 7 / 10 }, { g_sw * 3 / 10, g_sh * 3 / 10, g_sw * 4 / 10, g_sh * 4 / 10 },
                               { 60, top + 60, g_sw / 2, g_sh / 2 }, { g_sw / 4, g_sh / 2, g_sw / 2, g_sh * 47 / 100 } };
        const int* a = at[(op.arg - 1) & 3];
        if (g_win_app > 0) { WindowManager::Focus(g_win_app); WindowManager::MoveWindow(g_win_app, a[0], a[1]); WindowManager::ResizeWindow(g_win_app, a[2], a[3]); }
        Graphics::MarkUIDirty();
        next();
        return;
    }
    case K_FULL: {
        const int id = op.arg ? g_win_cl : g_win_app;
        if (id > 0) { WindowManager::Focus(id); WindowManager::ToggleFullscreen(id); }
        Graphics::MarkUIDirty();
        next();
        return;
    }
    case K_MIN3:
        for (int i = 0; i < 3; i++) {
            if (g_win3[i] <= 0) continue;
            if (op.arg) WindowManager::Minimize(g_win3[i]); else WindowManager::Unminimize(g_win3[i]);
        }
        Graphics::MarkUIDirty();
        next();
        return;
    case K_FOCUS:
        if (op.arg && g_win_app > 0) WindowManager::Focus(g_win_app);
        else if (!op.arg && g_win_vid > 0) WindowManager::Focus(g_win_vid);
        Graphics::MarkUIDirty();
        next();
        return;
    case K_TOASTDUR:
        NotificationManager::Post("Oracle", "a toast that will expire on its own", NotificationManager::ICON_SUCCESS, qms(op.ms));
        Graphics::MarkUIDirty();
        next();
        return;
    case K_NIGHT:
        NightLight::Set(op.arg != 0);
        Graphics::MarkFullScreenDirty();
        Graphics::MarkUIDirty();
        next();
        return;
    case K_WALLPAPER:
        Desktop::ApplyBuiltinWallpaper(op.arg ? 1 : 0);
        Graphics::MarkUIDirty();
        next();
        return;
    case K_SETTINGS:
        if (op.arg == 0) close_title("Settings");
        else if (op.arg == 1) SystemSettings::OpenPageKernel("display");
        else if (op.arg == 2) SystemSettings::OpenPageKernel("personalize");
        else if (op.arg == 3) SystemSettings::OpenPageKernel("storage");
        Graphics::MarkUIDirty();
        next();
        return;
    case K_TERM:
        if (op.arg) {
            TerminalApp::OpenKernel();
            TerminalApp::EnqueueCommand("help");
        } else close_title("Terminal");
        Graphics::MarkUIDirty();
        next();
        return;
    case K_TERM_WAIT:
        // a command's output keeps trickling through the per-frame pump; a
        // compare while it runs would judge a frame that is still changing.
        if (TerminalApp::IsBusy() && el < 15000u) return;
        if (el >= 15000u) SerialLogger::Log("[oracle] note: the terminal is still busy\r\n");
        next();
        return;
    case K_WHEEL: {
        int x, y; pt(P_TERM_MID, &x, &y);
        Mouse::mx = x; Mouse::my = y;
        if (now - g_wheel_last_ms >= 60u) {
            g_wheel_last_ms = now;
            uint8_t rep[4] = { 0, 0, 0, (uint8_t)(int8_t)(op.arg > 0 ? 1 : -1) };
            Mouse::ProcessInjectedReport(rep, 4);
            g_wheel_n++;
        }
        if (el >= qms(op.ms)) next();
        return;
    }
    case K_FILES:
        if (op.arg) FileManagerApp::OpenAt("/system/bin"); else close_title("Files");
        Graphics::MarkUIDirty();
        next();
        return;
    case K_TASKMGR:
        if (op.arg) TaskManagerApp::Open(); else close_title("Task Manager");
        Graphics::MarkUIDirty();
        next();
        return;
    case K_LOCK:
        g_lock_state = op.arg;   // the next compare paints this lock screen
        next();
        return;
    case K_LOGIN:
        g_lock_state = -1;
        Graphics::MarkFullScreenDirty();   // the login exit repaints everything
        Graphics::MarkUIDirty();
        next();
        return;
    case K_RES: {
        int w = op.arg ? g_start_w : 1920;
        int h = op.arg ? g_start_h : 1080;
        if (w > 0 && h > 0) {
            bool ok = DisplayManager::SetResolution((uint32_t)w, (uint32_t)h, 32);
            SerialLogger::Log("[oracle] resolution "); logu("w=", (uint64_t)w); logu(" h=", (uint64_t)h);
            SerialLogger::Log(ok ? " applied\r\n" : " REFUSED\r\n");
        }
        Graphics::MarkFullScreenDirty();
        Graphics::MarkUIDirty();
        next();
        return;
    }
    case K_END:
        if (g_cl_started && g_cl_h.proc) { Userspace::ReapDetached(g_cl_h); g_cl_h = DetachedHandle(); g_cl_started = false; }
        for (int i = 1; i <= 3; i++) if (g_bg_on[i] && g_bg_h[i].proc) { Userspace::ReapDetached(g_bg_h[i]); g_bg_h[i] = DetachedHandle(); g_bg_on[i] = false; }
        if (g_win_app > 0) WindowManager::CloseWindow(g_win_app);
        if (g_win_vid > 0) WindowManager::CloseWindow(g_win_vid);
        g_win_app = g_win_vid = -1;
        Graphics::MarkFullScreenDirty();
        begin_check("windows-closed", 1500);
        next();
        g_pc = NOPS;     // after this check the script is over
        return;
    }
}

void AfterPresent() {
    if (!g_on || g_done) return;
    g_frames_total++;
    g_frame_end_ms = Timer::GetRealMs();
    {   // the screen counts as busy while anything was copied to it
        Graphics::PresentStats gp; IntelAccel::FlipTotals ft; Graphics::GetPresentStats(&gp); IntelAccel::GetFlipTotals(&ft);
        uint64_t b = gp.bytes + ft.bytes;
        // busy = a frame copied more than 128 KB: a blinking caret or a throbber is not
        if (b - g_busy_prev > 131072u) g_last_busy_ms = g_frame_end_ms;
        g_busy_prev = b;
    }
    if (Graphics::ScissorEnabled()) {
        uint64_t ar = 0; bool fu = false;
        DesktopEnvironment::LastScissorStats(&ar, &fu);
        g_sc_area += ar; g_sc_frames++; if (fu) g_sc_full++;
    }
    if (!g_checking) return;
    g_check_frames++;
    uint32_t el = Timer::GetRealMs() - g_check_t0;
    if (el >= g_check_settle) IntelFlip::Settle(20);   // the direct flip just sent this frame: let the panel take it
    bool flip_busy = IntelAccel::FlipActive() && IntelAccel::FlipBusy();
    bool ready = el >= g_check_settle && g_check_frames >= 2 && !flip_busy && !scene_moving();
    if (!ready && el < (g_quick ? 3000u : 8000u)) return;
    do_compare(g_check_name, !ready);
    g_checking = false;
    g_frozen = false;
    bg_freeze(false);
    if (g_pc >= NOPS) {
        g_loops++;
        uint64_t freeb = PMM::GetFreeMemory();
        uint32_t now = Timer::GetRealMs();
        SerialLogger::Log("[oracle] loop "); SerialLogger::LogDec((int)g_loops);
        logu(" checkpoints=", g_cp_n); logu(" front_mismatching=", g_cp_bad_front); logu(" back_mismatching=", g_cp_bad_back);
        logu(" pmm_free_kb=", freeb / 1024u); logu(" elapsed_s=", (now - g_soak_t0) / 1000u);
        logu(" frames=", g_frames_total);
        SerialLogger::Log("\r\n");
        if (g_soak_ms && now - g_soak_t0 < g_soak_ms) {
            g_pc = 1; g_op_started = false;      // run the scenario again, windows are made again
            if (!g_cl_failed) g_win_cl = -1;      // the next client gets a new window
            g_win_many = -1; g_win_ff = -1;
        } else {
            g_done = true; summary();
        }
    }
}

}  // namespace GfxOracle

// end of file.
