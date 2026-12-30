#include "frame_cost.h"
#include "drag_log.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../drivers/graphics.h"
#include "live_wallpaper.h"

// see frame_cost.h.
namespace FrameCost {

bool g_tab_damage = true;
bool g_genie_bounds = true;
bool g_tick_once = true;
bool g_wp_occlude = true;
bool g_band_cap = true;
bool g_snap_cache = true;
bool g_tab_backdrop = true;
bool g_tick_early = true;
bool g_tab_track = true;
bool g_blit_cols = true;
bool g_icon_occlude = true;
bool g_icon_carry = false;
bool g_blit_ident = true;
bool g_hidden_rest = false;
bool g_wp_yield = false;
bool g_par_blit = false;
int  g_par_helpers = 0;
bool g_par_bands = false;
static uint32_t g_par_calls_s = 0, g_par_help_s = 0;
static uint64_t g_par_wait_cyc = 0;
void NoteParBands(uint32_t helper_bands, uint64_t wait_cycles) {
    g_par_calls_s++; g_par_help_s += helper_bands; g_par_wait_cyc += wait_cycles;
}
static uint32_t g_last_us = 0;
uint32_t LastFrameUs() { return g_last_us; }
static uint32_t g_cost_wp_us = 0, g_cost_plain_us = 0;   // smoothed, us
static bool g_f_took = false, g_f_moved = false, g_last_moved = false, g_prev_moved = false;
void FrameBeginYield() { g_f_took = false; g_f_moved = false; }
void FrameWallpaperTook(bool took) { g_f_took = took; }
void FrameMoved(bool moved) { if (moved) g_f_moved = true; }
void NoteFrameCost(uint64_t render_ns, uint64_t present_ns) {
    uint64_t ns = render_ns + present_ns;
    uint32_t us = (uint32_t)(ns / 1000u);
    if (us > 100000u) us = 100000u;
    if (g_f_took) g_cost_wp_us = g_cost_wp_us ? (g_cost_wp_us * 7u + us) / 8u : us;
    else g_cost_plain_us = g_cost_plain_us ? (g_cost_plain_us * 7u + us) / 8u : us;
    g_prev_moved = g_last_moved;
    g_last_moved = g_f_moved;
    g_f_moved = false; g_f_took = false;
}
bool WallpaperShouldWait(uint64_t budget_ns) {
    return g_last_moved && g_prev_moved &&
           (uint64_t)g_cost_wp_us * 1000ull * 10ull >= budget_ns * 9ull;
}
bool g_body_hole = false;
bool g_exact = true;
bool g_fs_occlude = true;
bool g_vis_drag = false;
bool g_onepass = true;
bool g_onepass_wl = false;
bool g_ap_help = true;
bool g_tone_fast = true;
bool g_gui_rest = true;
bool g_gui_retake = false;
bool g_shadow_simd = true;
bool g_tab_open_full = true;
bool g_tab_open_keep = true;
bool g_morph_dmg = true;
bool g_morph_keep = true;
bool g_band_cont = false;   // off by default, it changes the look in the middle of a morph.
bool g_copy_ap = true;      // a large capture/save/restore row copy splits with an idle ap
bool g_snap_anim = true;   // kurono.wm.snapanim=0: the old drag preview
int  g_slowmo = 1;         // kurono.wm.slowmo=N: window motion N times slower, to look at its frames; 0 is reduced motion
bool g_tab_weep = true;     // a window's chrome tween refreshes the kept alt-tab scene
bool g_fx_dmg_once = true;  // a spring motion marks its bounds once per frame
bool g_thumb_map = true;    // alt-tab thumbnails sample through precomputed maps
bool g_thumb_cache = true;  // alt-tab thumbnails are reused while the window is unchanged
bool g_morph_settle = true; // the frame that ends a morph draws the captured picture 1:1 and retires
bool g_wp_stillfix = true;
bool g_wp_keepstill = true;
bool g_par_copy = true;
bool g_hist = true;
bool g_meas = true;
bool g_wp_cycle = false;
bool g_prof = false;
bool g_prof_why = false;

// kurono.fcprof
static uint64_t g_cur[S_N];                 // this frame, cycles
struct Acc { uint32_t n; uint64_t sec[S_N]; uint64_t render_ns, present_ns, max_ns, passes, area, copied; };
static Acc g_full, g_part;
static uint32_t g_t0_ms = 0;
static uint64_t g_t0_tsc = 0;
static uint64_t g_cyc_per_us = 0;

void Add(int sec, uint64_t cycles) {
    if ((unsigned)sec < (unsigned)S_N) g_cur[sec] += cycles;
}

static void log_acc(const char* tag, const Acc& a) {
    SerialLogger::Log(tag);
    SerialLogger::Log(" n="); SerialLogger::LogDec((int)a.n);
    if (!a.n) return;
    static const char* const kNm[S_N] = { " wp=", " desk=", " wins=", " bar=", " ovl=",
                                          " cap=", " fx=", " thumb=", " tab=", " tabbd=",
                                          " blit=", " shadow=", " bdcap=" };
    uint64_t cpu = g_cyc_per_us ? g_cyc_per_us : 1;
    for (int k = 0; k < S_N; k++) {
        uint64_t v = a.sec[k];
        if (k == S_DESK) v = v > a.sec[S_WP] ? v - a.sec[S_WP] : 0;   // desk minus wallpaper
        SerialLogger::Log(kNm[k]); SerialLogger::LogDec((int)(v / cpu / a.n));
    }
    SerialLogger::Log(" render="); SerialLogger::LogDec((int)(a.render_ns / 1000u / a.n));
    SerialLogger::Log(" present="); SerialLogger::LogDec((int)(a.present_ns / 1000u / a.n));
    SerialLogger::Log(" max="); SerialLogger::LogDec((int)(a.max_ns / 1000u));
    // the work itself, the same on a busy machine: passes over the scene (tenths), pixels they
    // covered, bytes copied to the screen, each per frame.
    SerialLogger::Log(" passes10="); SerialLogger::LogDec((int)(a.passes * 10u / a.n));
    SerialLogger::Log(" kpx="); SerialLogger::LogDec((int)(a.area / 1000u / a.n));
    SerialLogger::Log(" copykb="); SerialLogger::LogDec((int)(a.copied / 1024u / a.n));
}

static uint32_t g_fh[256];
static uint32_t g_fh_n = 0, g_fh_over = 0;
static int g_passes = 0;
static uint64_t g_area = 0;
void NotePasses(int passes, uint64_t area_px) { g_passes = passes; g_area = area_px; }

// kurono.framehist: every presented frame counted by its whole cost, apart for
// frames with a live wallpaper playing and without one, and the slowest one of
// each with its sections. a normal log carries it every 10 s.
struct Hist { uint32_t n, full, b[5]; uint64_t sum_us, max_render, max_present; uint64_t sec[S_N]; bool max_full; };
static Hist g_h[2];
static uint32_t g_h_ms = 0;
static uint64_t g_h_tsc = 0;

static void hist_frame(uint64_t render_ns, uint64_t present_ns, bool full) {
    uint32_t now = Timer::GetRealMs();
    uint64_t tsc = Tsc();
    if (!g_h_ms) { g_h_ms = now; g_h_tsc = tsc; }
    Hist& h = g_h[LiveWP::Playing() ? 1 : 0];
    uint64_t ns = render_ns + present_ns;
    h.n++;
    if (full) h.full++;
    h.b[ns <= 2000000u ? 0 : ns <= 4166667u ? 1 : ns <= 6900000u ? 2 : ns <= 10000000u ? 3 : 4]++;
    h.sum_us += ns / 1000u;
    if (ns > h.max_render + h.max_present) {
        h.max_render = render_ns; h.max_present = present_ns; h.max_full = full;
        for (int k = 0; k < S_N; k++) h.sec[k] = g_cur[k];
    }
    uint32_t span = now - g_h_ms;
    if (span < 10000u) return;
    uint64_t cpu = (tsc - g_h_tsc) / ((uint64_t)span * 1000u);
    if (!cpu) cpu = 1;
    static const char* const kNm[S_N] = { " wp=", " desk=", " wins=", " bar=", " ovl=",
                                          " cap=", " fx=", " thumb=", " tab=", " tabbd=",
                                          " blit=", " shadow=", " bdcap=" };
    for (int w = 1; w >= 0; w--) {
        const Hist& q = g_h[w];
        if (!q.n) continue;
        static const char* const kB[5] = { " le2=", " le4.17=", " le6.9=", " le10=", " gt10=" };
        SerialLogger::Log("[framehist] wp="); SerialLogger::Log(w ? "on" : "off");
        SerialLogger::Log(" n="); SerialLogger::LogDec((int)q.n);
        for (int k = 0; k < 5; k++) { SerialLogger::Log(kB[k]); SerialLogger::LogDec((int)q.b[k]); }
        SerialLogger::Log(" avg_us="); SerialLogger::LogDec((int)(q.sum_us / q.n));
        SerialLogger::Log(" full="); SerialLogger::LogDec((int)q.full);
        SerialLogger::Log(" | max_us="); SerialLogger::LogDec((int)((q.max_render + q.max_present) / 1000u));
        SerialLogger::Log(" render="); SerialLogger::LogDec((int)(q.max_render / 1000u));
        SerialLogger::Log(" present="); SerialLogger::LogDec((int)(q.max_present / 1000u));
        SerialLogger::Log(q.max_full ? " full" : " part");
        for (int k = 0; k < S_N; k++) {
            uint64_t v = q.sec[k];
            if (k == S_DESK) v = v > q.sec[S_WP] ? v - q.sec[S_WP] : 0;
            v /= cpu;
            if (v < 50u) continue;   // nothing to say
            SerialLogger::Log(kNm[k]); SerialLogger::LogDec((int)v);
        }
        SerialLogger::Log("\r\n");
    }
    // what this cpu's own log lines cost it in the same time
    uint64_t lt = 0, lw = 0; uint32_t ln = 0;
    SerialLogger::TakeDesktopCost(&lt, &lw, &ln);
    if (ln) {
        SerialLogger::Log("[framehist] log lines="); SerialLogger::LogDec((int)ln);
        SerialLogger::Log(" us="); SerialLogger::LogDec((int)(lt / cpu)); SerialLogger::Log(" worst="); SerialLogger::LogDec((int)(lw / cpu));
        SerialLogger::Log("\r\n");
    }
    g_h[0] = Hist{}; g_h[1] = Hist{};
    g_h_ms = now; g_h_tsc = tsc;
}

void FrameDone(uint64_t render_ns, uint64_t present_ns, bool full) {
    g_last_us = (uint32_t)((render_ns + present_ns) / 1000u);
    if (g_hist) hist_frame(render_ns, present_ns, full);
    DragLog::Frame(render_ns, present_ns, full, g_passes, g_area, g_cur);   // before the sections are cleared
    if (!g_prof) {
        for (int k = 0; k < S_N; k++) g_cur[k] = 0;
        return;
    }
    uint32_t now = Timer::GetRealMs();
    uint64_t tsc = Tsc();
    if (!g_t0_ms) { g_t0_ms = now; g_t0_tsc = tsc; }
    // kurono.fcprof=2: a frame over the 240 hz budget, its own sections.
    static uint32_t s_slow_n = 0;
    if (g_prof_why && g_cyc_per_us && render_ns + present_ns > 4166000ull && s_slow_n < 600) {
        s_slow_n++;
        static const char* const kNm[S_N] = { " wp=", " desk=", " wins=", " bar=", " ovl=",
                                              " cap=", " fx=", " thumb=", " tab=", " tabbd=",
                                          " blit=", " shadow=", " bdcap=" };
        SerialLogger::Log("[fcslow] t="); SerialLogger::LogDec((int)now);
        SerialLogger::Log(full ? " full" : " part");
        for (int k = 0; k < S_N; k++) {
            uint64_t v = g_cur[k];
            if (k == S_DESK) v = v > g_cur[S_WP] ? v - g_cur[S_WP] : 0;
            SerialLogger::Log(kNm[k]); SerialLogger::LogDec((int)(v / g_cyc_per_us));
        }
        SerialLogger::Log(" render="); SerialLogger::LogDec((int)(render_ns / 1000u));
        SerialLogger::Log(" present="); SerialLogger::LogDec((int)(present_ns / 1000u));
        SerialLogger::Log(" passes="); SerialLogger::LogDec(g_passes);
        SerialLogger::Log(" area_kpx="); SerialLogger::LogDec((int)(g_area / 1000u));
        SerialLogger::Log("\r\n");
    }
    {
        uint32_t us = (uint32_t)((render_ns + present_ns) / 1000u);
        uint32_t bi = us / 100u; if (bi > 255u) bi = 255u;
        g_fh[bi]++; g_fh_n++;
        if (render_ns + present_ns > 4166666ull) g_fh_over++;
    }
    Acc& a = full ? g_full : g_part;
    a.n++;
    for (int k = 0; k < S_N; k++) { a.sec[k] += g_cur[k]; g_cur[k] = 0; }
    a.passes += (uint64_t)g_passes; a.area += g_area;
    static uint64_t s_bytes = 0;
    Graphics::PresentStats ps; Graphics::GetPresentStats(&ps);
    a.copied += ps.bytes - s_bytes; s_bytes = ps.bytes;
    a.render_ns += render_ns;
    a.present_ns += present_ns;
    if (render_ns + present_ns > a.max_ns) a.max_ns = render_ns + present_ns;
    uint32_t span = now - g_t0_ms;
    if (span < 1000u) return;
    g_cyc_per_us = (tsc - g_t0_tsc) / ((uint64_t)span * 1000u);
    SerialLogger::Log("[fcost] t="); SerialLogger::LogDec((int)now);
    log_acc(" | full", g_full);
    log_acc(" | part", g_part);
    SerialLogger::Log(" bands="); SerialLogger::LogDec((int)g_par_calls_s);
    SerialLogger::Log(" help="); SerialLogger::LogDec((int)g_par_help_s);
    SerialLogger::Log(" wait_us="); SerialLogger::LogDec((int)(g_par_wait_cyc / (g_cyc_per_us ? g_cyc_per_us : 1)));
    uint32_t p50 = 0;
    if (g_fh_n) {
        uint32_t half = (g_fh_n + 1u) / 2u, acc = 0;
        for (uint32_t i = 0; i < 256u; i++) { acc += g_fh[i]; if (acc >= half) { p50 = i * 100u; break; } }
    }
    SerialLogger::Log(" p50_us="); SerialLogger::LogDec((int)p50);
    SerialLogger::Log(" over4170="); SerialLogger::LogDec((int)g_fh_over);
    SerialLogger::Log(" us/frame\r\n");
    for (int i = 0; i < 256; i++) g_fh[i] = 0;
    g_fh_n = g_fh_over = 0;
    g_par_calls_s = g_par_help_s = 0; g_par_wait_cyc = 0;
    g_full = Acc{}; g_part = Acc{};
    g_t0_ms = now; g_t0_tsc = tsc;
}

// true when `tok` appears in the cmdline as a whole word.
static bool has_token(const char* s, const char* tok) {
    if (!s || !tok) return false;
    int n = 0;
    while (tok[n]) n++;
    for (const char* p = s; *p; p++) {
        if (p != s && p[-1] != ' ') continue;
        int i = 0;
        while (i < n && p[i] == tok[i]) i++;
        if (i == n && (p[n] == 0 || p[n] == ' ')) return true;
    }
    return false;
}

void Configure(const char* cmd) {
    if (has_token(cmd, "kurono.wm.tabdamage=0")) g_tab_damage = false;
    if (has_token(cmd, "kurono.wm.geniebounds=0")) g_genie_bounds = false;
    if (has_token(cmd, "kurono.wm.tickonce=0")) g_tick_once = false;
    if (has_token(cmd, "kurono.gfx.wpocclude=0")) g_wp_occlude = false;
    if (has_token(cmd, "kurono.wm.bandcap=0")) g_band_cap = false;
    if (has_token(cmd, "kurono.wm.snapcache=0")) g_snap_cache = false;
    if (has_token(cmd, "kurono.wm.tabbackdrop=0")) g_tab_backdrop = false;
    if (has_token(cmd, "kurono.wm.tickearly=0")) g_tick_early = false;
    if (has_token(cmd, "kurono.wm.tabtrack=0")) g_tab_track = false;
    if (has_token(cmd, "kurono.wm.blitcols=0")) g_blit_cols = false;
    if (has_token(cmd, "kurono.gfx.iconocclude=0")) g_icon_occlude = false;
    if (has_token(cmd, "kurono.gfx.iconcarry=1")) g_icon_carry = true;
    if (has_token(cmd, "kurono.wm.blitident=0")) g_blit_ident = false;
    if (has_token(cmd, "kurono.wl.hidden=1")) g_hidden_rest = true;
    if (has_token(cmd, "kurono.wallpaper.yield=1")) g_wp_yield = true;
    if (has_token(cmd, "kurono.wl.parblit=1")) g_par_blit = true;
    for (int n = 0; n <= 8; n++) {
        char t[40] = "kurono.gfx.parhelpers=";
        int k = 0; while (t[k]) k++;
        t[k++] = (char)('0' + n); t[k] = 0;
        if (has_token(cmd, t)) g_par_helpers = n;
    }
    if (has_token(cmd, "kurono.wm.bodyhole=1")) g_body_hole = true;
    if (has_token(cmd, "kurono.gfx.exact=0")) g_exact = false;
    if (has_token(cmd, "kurono.wm.fsocclude=0")) g_fs_occlude = false;
    if (has_token(cmd, "kurono.gfx.wpvis=1")) g_vis_drag = true;
    if (has_token(cmd, "kurono.gfx.onepass=0")) g_onepass = false;
    if (has_token(cmd, "kurono.gfx.onepass.wl=1")) g_onepass_wl = true;
    if (has_token(cmd, "kurono.draglog=0")) DragLog::SetOn(false);
    if (has_token(cmd, "kurono.gfx.parbands=1")) g_par_bands = true;
    if (has_token(cmd, "kurono.gfx.aphelp=0")) g_ap_help = false;
    if (has_token(cmd, "kurono.gfx.tonefast=0")) g_tone_fast = false;
    if (has_token(cmd, "kurono.gui.rest=0")) g_gui_rest = false;
    if (has_token(cmd, "kurono.gui.retake=1")) g_gui_retake = true;
    if (has_token(cmd, "kurono.wm.shadowsimd=0")) g_shadow_simd = false;
    if (has_token(cmd, "kurono.wm.tabopenfull=0")) g_tab_open_full = false;
    if (has_token(cmd, "kurono.wm.tabopenkeep=0")) g_tab_open_keep = false;
    if (has_token(cmd, "kurono.wm.morphdmg=0")) g_morph_dmg = false;
    if (has_token(cmd, "kurono.wm.morphkeep=0")) g_morph_keep = false;
    if (has_token(cmd, "kurono.wm.bandcont=1")) g_band_cont = true;
    if (has_token(cmd, "kurono.wm.bandcont=0")) g_band_cont = false;
    if (has_token(cmd, "kurono.wm.copyap=0")) g_copy_ap = false;
    if (has_token(cmd, "kurono.wm.tabweep=0")) g_tab_weep = false;
    for (int n = 0; n <= 9; n++) { char t[] = "kurono.wm.slowmo=0"; t[17] = (char)(48 + n); if (has_token(cmd, t)) g_slowmo = n; }
    if (has_token(cmd, "kurono.wm.snapanim=0")) g_snap_anim = false;
    if (has_token(cmd, "kurono.wm.fxdmgonce=0")) g_fx_dmg_once = false;
    if (has_token(cmd, "kurono.wm.thumbmap=0")) g_thumb_map = false;
    if (has_token(cmd, "kurono.wm.thumbcache=0")) g_thumb_cache = false;
    if (has_token(cmd, "kurono.wm.morphsettle=0")) g_morph_settle = false;
    if (has_token(cmd, "kurono.gfx.dirtypair=0")) Graphics::SetDirtyPair(false);
    if (has_token(cmd, "kurono.fcprof=1")) g_prof = true;
    if (has_token(cmd, "kurono.fcprof=2")) { g_prof = true; g_prof_why = true; }
    if (has_token(cmd, "kurono.wallpaper.stillfix=0")) g_wp_stillfix = false;
    if (has_token(cmd, "kurono.wallpaper.keepstill=0")) g_wp_keepstill = false;
    if (has_token(cmd, "kurono.gfx.parcopy=0")) g_par_copy = false;
    if (has_token(cmd, "kurono.framehist=0")) g_hist = false;
    g_meas = g_prof || g_hist;
    if (has_token(cmd, "kurono.wallpaper.cycletest=1")) g_wp_cycle = true;
    SerialLogger::Log("[framecost]");
    SerialLogger::Log(" tabdamage="); SerialLogger::Log(g_tab_damage ? "1" : "0");
    SerialLogger::Log(" dirtypair="); SerialLogger::Log(has_token(cmd, "kurono.gfx.dirtypair=0") ? "0" : "1");
    SerialLogger::Log(" geniebounds="); SerialLogger::Log(g_genie_bounds ? "1" : "0");
    SerialLogger::Log(" tickonce="); SerialLogger::Log(g_tick_once ? "1" : "0");
    SerialLogger::Log(" wpocclude="); SerialLogger::Log(g_wp_occlude ? "1" : "0");
    SerialLogger::Log(" bandcap="); SerialLogger::Log(g_band_cap ? "1" : "0");
    SerialLogger::Log(" snapcache="); SerialLogger::Log(g_snap_cache ? "1" : "0");
    SerialLogger::Log(" tabbackdrop="); SerialLogger::Log(g_tab_backdrop ? "1" : "0");
    SerialLogger::Log(" tickearly="); SerialLogger::Log(g_tick_early ? "1" : "0");
    SerialLogger::Log(" tabtrack="); SerialLogger::Log(g_tab_track ? "1" : "0");
    SerialLogger::Log(" blitcols="); SerialLogger::Log(g_blit_cols ? "1" : "0");
    SerialLogger::Log(" iconocclude="); SerialLogger::Log(g_icon_occlude ? "1" : "0");
    SerialLogger::Log(" blitident="); SerialLogger::Log(g_blit_ident ? "1" : "0");
    SerialLogger::Log(" aphelp="); SerialLogger::Log(g_ap_help ? "1" : "0");
    SerialLogger::Log(" morphdmg="); SerialLogger::Log(g_morph_dmg ? "1" : "0");
    SerialLogger::Log(" morphkeep="); SerialLogger::Log(g_morph_keep ? "1" : "0");
    SerialLogger::Log(" bandcont="); SerialLogger::Log(g_band_cont ? "1" : "0");
    SerialLogger::Log(" copyap="); SerialLogger::Log(g_copy_ap ? "1" : "0");
    SerialLogger::Log(" tabweep="); SerialLogger::Log(g_tab_weep ? "1" : "0");
    SerialLogger::Log(" fxdmgonce="); SerialLogger::Log(g_fx_dmg_once ? "1" : "0");
    SerialLogger::Log(" thumbmap="); SerialLogger::Log(g_thumb_map ? "1" : "0");
    SerialLogger::Log(" thumbcache="); SerialLogger::Log(g_thumb_cache ? "1" : "0");
    SerialLogger::Log(" morphsettle="); SerialLogger::Log(g_morph_settle ? "1" : "0");
    SerialLogger::Log(" tabopenfull="); SerialLogger::Log(g_tab_open_full ? "1" : "0");
    SerialLogger::Log(" tabopenkeep="); SerialLogger::Log(g_tab_open_keep ? "1" : "0");
    SerialLogger::Log(" stillfix="); SerialLogger::Log(g_wp_stillfix ? "1" : "0");
    SerialLogger::Log(" keepstill="); SerialLogger::Log(g_wp_keepstill ? "1" : "0");
    SerialLogger::Log(" parcopy="); SerialLogger::Log(g_par_copy ? "1" : "0");
    SerialLogger::Log(" framehist="); SerialLogger::Log(g_hist ? "1" : "0");
    SerialLogger::Log(g_prof ? " fcprof=1" : "");
    SerialLogger::Log("\r\n");
}

}  // namespace FrameCost
