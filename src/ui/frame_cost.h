#pragma once
#include "../kernel/types.h"

// frame-cost switches. kurono.wm.tabdamage=0: alt-tab damages its whole output on every pass.
// kurono.gfx.dirtypair=0: the dirty list keeps duplicate rects and folds an overflow into its cheapest
// slot. kurono.wm.geniebounds=0: the genie reports bounds inside the pass box, so the boxes never
// converge. kurono.wm.tickonce=0: springs step on every pass, not once per frame.
namespace FrameCost {

void Configure(const char* boot_cmdline);

extern bool g_tab_damage;     // alt-tab: damage only what changed
extern bool g_genie_bounds;   // genie: clip-independent damage bounds
extern bool g_tick_once;      // wm springs step once per frame
extern bool g_wp_occlude;     // wallpaper skips opaque window insides
extern bool g_band_cap;       // window captures: own scissor, no marks, morph bands
extern bool g_snap_cache;     // reuse large snapshot buffers
extern bool g_tab_backdrop;   // alt-tab fade-in from a kept scene
extern bool g_tick_early;     // spring step at the top of the first pass
extern bool g_tab_track;      // kept alt-tab scene stays valid while nothing marks
extern bool g_blit_cols;      // scaled blits mix only the columns they read
extern bool g_icon_carry;     // kurono.gfx.iconcarry=1: what the desktop icons draw counts as damage again
extern bool g_icon_occlude;   // desktop icons under opaque window insides are skipped
extern bool g_blit_ident;     // identity-across blits read contiguously
extern bool g_hidden_rest;    // kurono.wl.hidden=1: programs nobody sees draw once a second and damage nothing
extern bool g_wp_yield;       // kurono.wallpaper.yield=1: a new wallpaper picture waits while frames are heavy
uint32_t LastFrameUs();       // drawing and copying of the last presented frame
extern bool g_par_blit;       // kurono.wl.parblit=1: a program's large window is copied by several cpus
extern int  g_par_helpers;    // kurono.gfx.parhelpers=N: helper cpus for ParallelBands (0 = auto)
extern bool g_par_bands;      // kurono.gfx.parbands=1: 64 KB bands, 1 MB share floor, helper cap
extern bool g_body_hole;      // kurono.wm.bodyhole=1: the window body is not filled under a program's solid picture
extern bool g_exact;          // kurono.gfx.exact=0: at most 4 merged boxes, full from 60 % damage, one box for overlapping present rects (old)
extern bool g_fs_occlude;     // kurono.wm.fsocclude=0: a full screen window hides nothing below it (old)
extern bool g_vis_drag;       // kurono.gfx.wpvis=1: a drag over a live wallpaper draws only the visible wallpaper and what it uncovered
extern bool g_onepass;        // kurono.gfx.onepass=0: one pass per damage box instead of the onepass walk
extern bool g_onepass_wl;     // kurono.gfx.onepass.wl=1: one pass with program windows on screen too
extern bool g_ap_help;        // an idle ap draws half of a large blit
extern bool g_shadow_simd;    // soft shadow straight runs four pixels at a time
extern bool g_gui_retake;     // the old lock retake after drawing, counted as frame cost
extern bool g_gui_rest;       // resting toasts and open popups do not redraw every frame
extern bool g_tone_fast;      // dim / night light: sse2 row in ram, then one nt copy
extern bool g_tab_open_full;  // alt-tab open frame starts as one whole-output pass
extern bool g_tab_open_keep;  // alt-tab open frame keeps the scene already in the buffer
extern bool g_morph_dmg;      // mark a morphing window's drawn rect before the pass loop
extern bool g_morph_keep;     // morph old picture copied from the frame buffer
extern bool g_band_cont;      // a started banded capture finishes in bands past a fading old picture
extern bool g_copy_ap;        // large capture/save/restore row copies split with an idle ap
extern int  g_slowmo;         // kurono.wm.slowmo=2..9
extern bool g_snap_anim;      // kurono.wm.snapanim=0 turns the animated snap preview off
extern bool g_tab_weep;       // a window's chrome tween refreshes the alt-tab kept scene instead of tainting it
extern bool g_fx_dmg_once;    // a spring motion marks its bounds once per frame, not once per pass
extern bool g_thumb_map;      // alt-tab thumbnails sample through precomputed column/row maps
extern bool g_thumb_cache;    // alt-tab thumbnails are reused while the window is unchanged
extern bool g_morph_settle;   // the frame that ends a morph draws the captured picture 1:1 and retires
// live wallpaper and frame time (all on by default)
extern bool g_wp_stillfix;    // kurono.wallpaper.stillfix=0: the still cache is rebuilt whenever it is missing, a live picture or not (old)
extern bool g_wp_keepstill;   // kurono.wallpaper.keepstill=0: the still cache is dropped under a live picture to save one screen of ram (old)
extern bool g_par_copy;       // kurono.gfx.parcopy=0: large wallpaper, fade and present copies stay on the gui cpu (old)
extern bool g_hist;           // kurono.framehist=0: no [framehist] lines
extern bool g_meas;           // sections are timed (g_prof or g_hist)
extern bool g_wp_cycle;       // kurono.wallpaper.cycletest=1: pause, resume, off, on and a clip reload on a timer, a test

// kurono.fcprof sections
// S_CAP..S_TABBD are nested inside the first five ("of which").
enum Sec { S_WP = 0, S_DESK, S_WINS, S_BAR, S_OVL, S_CAP, S_FX, S_THUMB, S_TAB, S_TABBD, S_BLIT, S_SHADOW, S_BDCAP, S_N };
extern bool g_prof;
extern bool g_prof_why;     // kurono.fcprof=2: also log why a frame went full
inline uint64_t Tsc() { uint32_t lo, hi; __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }
void Add(int sec, uint64_t cycles);
// a scoped section; nested sections are subtracted by the caller's design
// (S_WP sits inside S_DESK and is reported apart: desk = desktop minus wp).
struct Prof {
    int s; uint64_t t;
    explicit Prof(int sec) : s(sec), t(g_meas ? Tsc() : 0) {}
    ~Prof() { if (g_meas) Add(s, Tsc() - t); }
};
// once per presented frame (gfx_bench's FrameDone). full = the frame was one
// full-screen pass.
void FrameDone(uint64_t render_ns, uint64_t present_ns, bool full);
// wallpaper wait (kurono.wallpaper.yield): smoothed cost of frames with and
// without a new wallpaper picture, and whether the last two frames moved
// something that was not the wallpaper.
void FrameBeginYield();
void FrameWallpaperTook(bool took);
void FrameMoved(bool moved);
void NoteFrameCost(uint64_t render_ns, uint64_t present_ns);
bool WallpaperShouldWait(uint64_t budget_ns);
void NotePasses(int passes, uint64_t area_px);   // for [fcslow]
// ParallelBands work for the [fcost] line: calls, helper bands, caller wait.
void NoteParBands(uint32_t helper_bands, uint64_t wait_cycles);

}  // namespace FrameCost
