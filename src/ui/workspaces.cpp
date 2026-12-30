//  kurono os - virtual workspaces (desktops): the model, the slide animation
//  state, the shell key hook the overview installs, and the boot self test.
//
//  every Window has a workspace index and a sticky flag (ui/window_manager.h).
//  the window manager asks WindowShown()/DrawOffsetPx() while it builds its draw
//  list and hit-tests, so a window on another workspace costs nothing in a
//  frame and takes no input. switching eases a single spring between two
//  workspace indexes; both neighbours are drawn by that one visual position.
//
#include "workspaces.h"
#include "window_manager.h"
#include "wm_motion.h"
#include "../system/ui_config.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"

namespace Workspaces {
namespace {

int  s_count      = 4;       // 1..9
int  s_current    = 0;       // logical workspace
bool s_alt_tab_all = false;
bool s_anim       = true;

// the switch slide: s_slide.x is the visual workspace position (workspace
// units); at rest it equals s_current. while Switching() it eases toward
// s_target and both neighbours are on screen.
bool  s_switching = false;
int   s_from      = 0;
int   s_target    = 0;
WMMotion::Spring1 s_slide;
unsigned int s_last_ms = 0;
bool  s_swiping = false;                 // the touchpad holds the slide
float s_swipe_from = 0.0f;

// the overview installs these; the shell key path calls OverviewKey() for every
// edge before the focused app sees it.
KeyFn s_key_fn = nullptr;
bool (*s_open_fn)() = nullptr;
volatile bool s_ov_req = false;

// the desktop re-inits the window manager on its first frame (hardware geometry
// sync), which closes any window made during boot. seed / the overview request
// therefore run a few frames into the gui loop, on the frame thread.
bool s_seed_pending = false;
bool s_seed_overview = false;
int  s_seed_frames = 0;
int  s_ovw_stage = 0;      // 1 wait to slide, 2 wait to settle, 3 request overview
int  s_ovw_wait = 0;
bool s_moving_focus = false;   // MoveFocused*: the carried window keeps focus (sn R2)

// kurono.wstest=1 second phase: an animated switch run from the gui frame loop, so the slide path
// (Switching, Tick, WindowShown and the hit test mid-slide) is covered too, not only the
// synchronous model at boot.
int  s_stlide_stage = 0;       // 1 wait for the gui, 2 sliding
int  s_stlide_frames = 0;
unsigned int s_stlide_deadline = 0;
int  s_stlide_ids[2] = { -1, -1 };

int ws_clamp(int ws, int n) {
    if (n < 1) n = 1;
    if (ws < 0) return 0;
    if (ws >= n) return n - 1;
    return ws;
}

int scr_w() { return WindowManager::GetScreenWidth(); }
int scr_h() { return WindowManager::GetScreenHeight(); }

void damage_all() {
    Graphics::MarkDirty(0, 0, scr_w(), scr_h());
    Graphics::MarkUIDirty();
}

// the shadow footprint a window's appear/disappear has to clean up.
void damage_window(Window* w) {
    if (!w) return;
    const int m = WM_SHADOW_SIZE + 2;
    Graphics::MarkDirty(w->x - m, w->y - m, w->w + 2 * m, w->h + 2 * m);
    Graphics::MarkUIDirty();
}

// after the logical workspace changed: keep focus on a window the user can see.
// a plain switch leaves the old workspace's focused window hidden, so focus the
// top visible window there (or nothing). focus-on-activate calls Focus() on the
// target after this and wins.
bool s_rehome = false;
void rehome_focus() {
    if (s_rehome) return;
    Window* f = WindowManager::GetFocusedWindow();
    if (f && WindowShown(f->id)) return;
    Window* wins = WindowManager::GetWindows();
    int best = -1, bz = -1;
    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        Window& w = wins[i];
        if (w.state == WIN_CLOSED || w.state == WIN_MINIMIZED || !w.visible) continue;
        if (w.fx_mode == WM_FX_CLOSE || w.fx_mode == WM_FX_MIN) continue;
        if (!WindowShown(w.id)) continue;
        if (w.z_order > bz) { bz = w.z_order; best = w.id; }
    }
    s_rehome = true;
    if (best > 0) WindowManager::Focus(best);
    else          WindowManager::Focus(-1);
    s_rehome = false;
}

void start_slide(int ws, bool animate) {
    s_from   = s_current;
    s_current = ws;
    s_target = ws;
    if (animate && s_anim) {
        if (!s_switching) {
            s_slide.x = (float)s_from;
            s_slide.v = 0.0f;
        }
        s_slide.t = (float)ws;
        s_switching = true;
        s_last_ms = Timer::GetRealMs();
    } else {
        s_slide.x = (float)ws; s_slide.v = 0.0f; s_slide.t = (float)ws;
        s_switching = false;
    }
    rehome_focus();
    damage_all();
}

// boot self test helpers (before the gui process starts: no races)
int g_fails = 0;
void fail(const char* why) {
    g_fails++;
    SerialLogger::Log("[wstest] FAIL ");
    SerialLogger::Log(why);
    SerialLogger::Log("\r\n");
}
void check(bool ok, const char* why) { if (!ok) fail(why); }

void self_test() {
    g_fails = 0;
    int save_count = s_count;
    int save_cur = s_current;
    // a test boot gets enough workspaces whatever the saved config says.
    s_count = 4; s_current = 0; s_switching = false;
    s_slide.x = 0.0f; s_slide.v = 0.0f; s_slide.t = 0.0f;

    check(s_count >= 3, "need at least 3 workspaces for the test");

    // three non-overlapping windows, one per workspace.
    Window* a = WindowManager::CreateWindow("wstest A", 20, 60, 300, 200);
    Window* b = WindowManager::CreateWindow("wstest B", 360, 60, 300, 200);
    Window* c = WindowManager::CreateWindow("wstest C", 20, 300, 300, 200);
    if (!a || !b || !c) { fail("could not create the test windows"); }
    else {
        a->workspace = 0;
        b->workspace = 1;
        c->workspace = 2;

        check(OfWindow(a->id) == 0, "A is not on workspace 0");
        check(OfWindow(b->id) == 1, "B is not on workspace 1");
        check(WindowShown(a->id), "A should be shown on the current workspace");
        check(!WindowShown(b->id), "B on workspace 1 must not be shown while 0 is current");

        // hidden windows take no input: a point only B covers is dead.
        int bx = b->x + b->w / 2, by = b->y + b->h / 2;
        check(WindowManager::TopWindowAt(bx, by) < 0, "a hidden window was hit-tested");

        // switch to B's workspace.
        SwitchTo(1, false);
        check(Current() == 1, "SwitchTo did not change the current workspace");
        check(WindowShown(b->id), "B should be shown after switching to 1");
        check(!WindowShown(a->id), "A on workspace 0 must be hidden now");
        check(WindowManager::TopWindowAt(bx, by) == b->id, "B was not hit-testable on its workspace");
        int ax = a->x + a->w / 2, ay = a->y + a->h / 2;
        check(WindowManager::TopWindowAt(ax, ay) < 0, "A was hit-testable while hidden");

        // move a window onto the current workspace.
        MoveWindow(a->id, 1);
        check(OfWindow(a->id) == 1, "MoveWindow did not change the workspace");
        check(WindowShown(a->id), "a moved window on the current workspace is not shown");

        // sticky: on all workspaces.
        SetSticky(a->id, true);
        check(IsSticky(a->id), "SetSticky(true) did not stick");
        check(OfWindow(a->id) == -1, "a sticky window's OfWindow must be -1");
        SwitchTo(2, false);
        check(WindowShown(a->id), "a sticky window must be shown everywhere");
        check(!WindowShown(b->id), "B on workspace 1 must be hidden on 2");
        SetSticky(a->id, false);
        check(WindowShown(a->id), "an unstuck window must stay on the current workspace");
        check(OfWindow(a->id) == 2, "an unstuck window did not adopt the current workspace");

        // focus-on-activate: focusing a window on another workspace switches.
        SwitchTo(0, false);
        WindowManager::Focus(b->id);
        check(Current() == 1, "focusing a window on another workspace did not switch there");
        check(WindowManager::GetFocusedWindow() == b, "focus did not land on the activated window");

        // count clamp: shrinking the count re-homes the windows beyond it.
        SetCount(2);
        check(Count() == 2, "SetCount did not clamp the count");
        check(OfWindow(c->id) <= 1, "a window beyond the new count was not re-homed");
        check(Current() <= 1, "the current workspace was beyond the new count");
    }

    // leave the machine as it was found.
    if (a) WindowManager::CloseWindow(a->id);
    if (b) WindowManager::CloseWindow(b->id);
    if (c) WindowManager::CloseWindow(c->id);
    s_count = save_count;
    s_current = ws_clamp(save_cur, s_count);
    s_slide.x = (float)s_current; s_slide.v = 0.0f; s_slide.t = (float)s_current;
    s_switching = false;
    UIConfig::SetInt("ws.count", save_count, true);   // undo the SetCount(2) side effect.

    if (g_fails) {
        SerialLogger::Log("[wstest] FAIL ");
        SerialLogger::LogDec(g_fails);
        SerialLogger::Log(" check(s)\r\n");
    } else {
        SerialLogger::Log("[wstest] PASS\r\n");
    }
}

// kurono.wstest=seed / =overview: windows spread over two workspaces so the
// overview / indicator screenshots need no input. `cur` picks the workspace to
// land on.
void seed_windows(int cur) {
    s_count = 4;
    struct Seed { const char* title; int ws; int x, y, w, h; unsigned int bg; };
    static const Seed seeds[] = {
        { "Files",       0,   40,  80, 380, 260, 0xFF20242E },
        { "Text Editor", 0,  460, 120, 420, 280, 0xFF1C2733 },
        { "Terminal",    1,  120, 140, 460, 300, 0xFF101418 },
        { "Calculator",  1,  620, 360, 240, 300, 0xFF232028 },
    };
    const int n = (int)(sizeof(seeds) / sizeof(seeds[0]));
    for (int i = 0; i < n; i++) {
        Window* w = WindowManager::CreateWindow(seeds[i].title, seeds[i].x, seeds[i].y,
                                                seeds[i].w, seeds[i].h);
        if (!w) break;
        w->workspace = seeds[i].ws;
        w->sticky = false;
        w->bg_color = seeds[i].bg;
        w->title_color = 0xFF2A2F3A;
    }
    cur = ws_clamp(cur, s_count);
    s_current = cur;
    s_from = cur; s_target = cur;
    s_slide.x = (float)cur; s_slide.v = 0.0f; s_slide.t = (float)cur;
    s_switching = false;
    rehome_focus();
    damage_all();
}

}  // namespace

// configuration
void ReloadFromConfig() {
    int n = UIConfig::Int("ws.count", 4);
    if (n < 1) n = 1;
    if (n > MAX) n = MAX;
    s_count = n;
    s_alt_tab_all = UIConfig::Bool("ws.alttab_all", false);
    s_anim = UIConfig::Bool("ws.anim", true);
    // windows beyond a shrunk count come home to the last workspace; the current
    // view follows.
    Window* wins = WindowManager::GetWindows();
    if (wins) {
        for (int i = 0; i < WM_MAX_WINDOWS; i++) {
            if (wins[i].state == WIN_CLOSED) continue;
            if (wins[i].workspace >= s_count) {
                wins[i].workspace = s_count - 1;
                wins[i].dirty = true;
                if (WindowShown(wins[i].id)) damage_window(&wins[i]);
            }
        }
    }
    if (s_current >= s_count) {
        s_current = s_count - 1;
        s_slide.x = (float)s_current; s_slide.v = 0.0f; s_slide.t = (float)s_current;
        s_switching = false;
    }
    Graphics::MarkUIDirty();
}

int  Count() { return s_count; }
void SetCount(int n) {
    if (n < 1) n = 1;
    if (n > MAX) n = MAX;
    s_count = n;
    UIConfig::SetInt("ws.count", n, true);
    Window* wins = WindowManager::GetWindows();
    if (wins) {
        for (int i = 0; i < WM_MAX_WINDOWS; i++) {
            if (wins[i].state == WIN_CLOSED) continue;
            if (wins[i].workspace >= s_count) {
                if (WindowShown(wins[i].id)) damage_window(&wins[i]);
                wins[i].workspace = s_count - 1;
                wins[i].dirty = true;
            }
        }
    }
    if (s_current >= s_count) SwitchTo(s_count - 1, false);
    damage_all();
}

bool AltTabAll() { return s_alt_tab_all; }
void SetAltTabAll(bool all) {
    s_alt_tab_all = all;
    UIConfig::Set("ws.alttab_all", all ? "1" : "0", true);
    Graphics::MarkUIDirty();
}

bool AnimationEnabled() { return s_anim; }
void SetAnimationEnabled(bool on) {
    s_anim = on;
    UIConfig::Set("ws.anim", on ? "1" : "0", true);
    if (!on && s_switching) {
        s_slide.x = (float)s_target; s_slide.v = 0.0f;
        s_switching = false;
        rehome_focus();
        damage_all();
    }
    Graphics::MarkUIDirty();
}

// model
int Current() { return s_current; }

void SwitchTo(int ws, bool animate) {
    ws = ws_clamp(ws, s_count);
    if (ws == s_current && !s_switching) return;
    start_slide(ws, animate);
}

void Next() { SwitchTo(s_current + 1); }
void Prev() { SwitchTo(s_current - 1); }

void MoveFocusedNext() {
    Window* f = WindowManager::GetFocusedWindow();
    if (!f || f->sticky || f->workspace + 1 >= s_count) { Next(); return; }
    int id = f->id, tgt = f->workspace + 1;
    s_moving_focus = true;
    MoveWindow(id, tgt);
    s_moving_focus = false;
    SwitchTo(tgt);
    // the carried window stays focused and comes to the front. without this, SwitchTo's re-home would
    // pick the top window of the target by z order.
    WindowManager::Focus(id);
}
void MoveFocusedPrev() {
    Window* f = WindowManager::GetFocusedWindow();
    if (!f || f->sticky || f->workspace <= 0) { Prev(); return; }
    int id = f->id, tgt = f->workspace - 1;
    s_moving_focus = true;
    MoveWindow(id, tgt);
    s_moving_focus = false;
    SwitchTo(tgt);
    WindowManager::Focus(id);
}

int OfWindow(int win_id) {
    Window* w = WindowManager::GetWindow(win_id);
    if (!w || w->sticky) return -1;
    return w->workspace;
}

bool IsSticky(int win_id) {
    Window* w = WindowManager::GetWindow(win_id);
    return w && w->sticky;
}

void SetSticky(int win_id, bool on) {
    Window* w = WindowManager::GetWindow(win_id);
    if (!w || w->sticky == on) return;
    bool shown_before = WindowShown(win_id);
    if (shown_before) damage_window(w);
    // un-sticking adopts the workspace the user is looking at. the window they just took off "all
    // workspaces" stays where it is, and does not go back to its old home workspace.
    if (!on) w->workspace = s_current;
    w->sticky = on;
    w->dirty = true;
    if (WindowShown(win_id)) damage_window(w);
    else if (shown_before) rehome_focus();
    Graphics::MarkUIDirty();
}

bool MoveWindow(int win_id, int ws) {
    Window* w = WindowManager::GetWindow(win_id);
    if (!w) return false;
    ws = ws_clamp(ws, s_count);
    bool was_sticky = w->sticky;
    bool was_shown = WindowShown(win_id);
    if (!was_sticky && w->workspace == ws) return true;
    if (was_shown) damage_window(w);
    w->sticky = false;
    w->workspace = ws;
    w->dirty = true;
    if (WindowShown(win_id)) damage_window(w);
    Graphics::MarkUIDirty();
    // a drag-drop may move the focused window away; the overview owns the keys
    // while it is open, but once it is closed a hidden focus would keep taking
    // input, so re-home then (the overview also calls RehomeFocus on close).
    Window* f = WindowManager::GetFocusedWindow();
    if (!s_moving_focus && f == w && !WindowShown(w->id) && !OverviewOpen()) rehome_focus();
    return true;
}

bool WindowShown(int win_id) {
    Window* w = WindowManager::GetWindow(win_id);
    if (!w) return false;
    if (w->sticky) return true;
    if (!s_switching) return w->workspace == s_current;
    // during the slide both neighbours are drawn; a farther workspace is off
    // screen and costs nothing.
    int W = scr_w();
    float off = ((float)w->workspace - s_slide.x) * (float)W;
    return off > -(float)w->w && off < (float)W;
}

bool WindowOnOther(int win_id) {
    Window* w = WindowManager::GetWindow(win_id);
    return w && !w->sticky && w->workspace != s_current;
}

int CountOn(int ws) {
    ws = ws_clamp(ws, s_count);
    Window* wins = WindowManager::GetWindows();
    if (!wins) return 0;
    int n = 0;
    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        if (wins[i].state == WIN_CLOSED) continue;
        if (wins[i].sticky || wins[i].workspace == ws) n++;
    }
    return n;
}

int WindowsOn(int ws, int* ids, int max) {
    if (!ids || max <= 0) return 0;
    ws = ws_clamp(ws, s_count);
    Window* wins = WindowManager::GetWindows();
    if (!wins) return 0;
    int n = 0;
    for (int i = 0; i < WM_MAX_WINDOWS && n < max; i++) {
        Window& w = wins[i];
        if (w.state == WIN_CLOSED) continue;
        if (!w.sticky && w.workspace != ws) continue;
        // insertion sort by z (bottom -> top).
        int j = n - 1;
        while (j >= 0) {
            Window* o = WindowManager::GetWindow(ids[j]);
            if (!o || o->z_order <= w.z_order) break;
            ids[j + 1] = ids[j];
            j--;
        }
        ids[j + 1] = w.id;
        n++;
    }
    return n;
}

int ShownCount() {
    Window* wins = WindowManager::GetWindows();
    if (!wins) return 0;
    int n = 0;
    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        if (wins[i].state == WIN_CLOSED) continue;
        if (WindowShown(wins[i].id)) n++;
    }
    return n;
}

// animation / render support
bool Switching() { return s_switching; }

bool SwipeBegin() {
    if (s_count < 2) return false;
    if (!s_switching) { s_slide.x = (float)s_current; s_slide.v = 0.0f; }
    s_swipe_from = s_slide.x;
    s_from = s_current;
    s_swiping = true;
    s_switching = true;
    damage_all();
    return true;
}

void SwipeTo(float offset) {
    if (!s_swiping) return;
    float x = s_swipe_from + offset;
    // past the first or the last it gives, and springs back
    const float last = (float)(s_count - 1);
    if (x < 0.0f) x = x * 0.25f;
    if (x > last) x = last + (x - last) * 0.25f;
    s_slide.x = x; s_slide.v = 0.0f; s_slide.t = x;
    damage_all();
}

int SwipeEnd(float velocity, bool cancel) {
    if (!s_swiping) return s_current;
    s_swiping = false;
    int ws = s_current;
    if (!cancel) {
        // where it would be a moment later: a quick flick is enough
        float x = s_slide.x + velocity * 0.15f;
        ws = (int)(x + 0.5f);
        // never more than one past where the fingers are
        if (ws > (int)s_slide.x + 1) ws = (int)s_slide.x + 1;
    }
    ws = ws_clamp(ws, s_count);
    s_from = s_current;
    s_current = ws;
    s_target = ws;
    if (s_anim) {
        s_slide.t = (float)ws;
        s_slide.v = cancel ? 0.0f : velocity;
        s_switching = true;
        s_last_ms = Timer::GetRealMs();
    } else {
        s_slide.x = (float)ws; s_slide.v = 0.0f; s_slide.t = (float)ws;
        s_switching = false;
    }
    rehome_focus();
    damage_all();
    return ws;
}

float SlideProgress() {
    if (!s_switching || s_target == s_from) return 1.0f;
    float p = (s_slide.x - (float)s_from) / (float)(s_target - s_from);
    if (p < 0.0f) p = 0.0f;
    if (p > 1.0f) p = 1.0f;
    return p;
}

void Tick() {
    // kurono.wstest=1: an animated switch on the frame loop.
    if (s_stlide_stage == 1) {
        if (++s_stlide_frames < 40) {
            Graphics::MarkUIDirty();          // keep frames coming past the re-init
            if (!s_switching) return;
        } else {
            Window* a = WindowManager::CreateWindow("wstest S1", 60, 80, 360, 240);
            Window* b = WindowManager::CreateWindow("wstest S2", 460, 80, 360, 240);
            s_stlide_ids[0] = a ? a->id : -1;
            s_stlide_ids[1] = b ? b->id : -1;
            if (!a || !b) {
                fail("slide test could not create its windows");
                s_stlide_stage = 0;
            } else {
                a->workspace = 0; b->workspace = 1;   // b on the target: slider re-homes to it
                SwitchTo(0, false);
                WindowManager::Focus(a->id);
                SwitchTo(1, true);
                s_stlide_deadline = Timer::GetRealMs() + 2000;
                s_stlide_stage = 2;
            }
        }
    } else if (s_stlide_stage == 2) {
        bool late = (int)(Timer::GetRealMs() - s_stlide_deadline) >= 0;
        if (!s_switching || late) {
            bool ok = !s_switching && Current() == 1;
            Window* f = WindowManager::GetFocusedWindow();
            if (f && !WindowShown(f->id)) ok = false;
            Window* a = s_stlide_ids[0] > 0 ? WindowManager::GetWindow(s_stlide_ids[0]) : nullptr;
            if (a && WindowManager::TopWindowAt(a->x + a->w / 2, a->y + a->h / 2) >= 0) ok = false;
            for (int i = 0; i < 2; i++)
                if (s_stlide_ids[i] > 0) WindowManager::CloseWindow(s_stlide_ids[i]);
            s_stlide_ids[0] = s_stlide_ids[1] = -1;
            SwitchTo(0, false);
            s_stlide_stage = 0;
            if (ok) {
                SerialLogger::Log("[wstest] slide PASS\r\n");
            } else {
                SerialLogger::Log("[wstest] FAIL slide: ");
                if (late) SerialLogger::Log("did not settle within 2 s");
                else if (Current() != 1) SerialLogger::Log("landed on the wrong workspace");
                else SerialLogger::Log("focus or hit-test state after the slide");
                SerialLogger::Log("\r\n");
            }
            if (!s_switching) return;
        } else {
            Graphics::MarkUIDirty();
        }
    }

    if (s_seed_pending) {
        if (++s_seed_frames >= 40) {
            s_seed_pending = false;
            if (s_seed_overview) {
                // start on workspace 0 so its windows render once, then slide to
                // 1: the slide force-grabs workspace 0's thumbnails, and the
                // overview opens on workspace 1 with live miniatures on both.
                seed_windows(0);
                // wait for the seeded windows' open animation to settle (the
                // thumb grab skips a window that is mid-motion), then slide to 1
                // so the slide captures workspace 0's live miniatures.
                s_ovw_stage = 1; s_ovw_wait = 55;
            } else {
                seed_windows(1);   // indicator screenshot: on workspace 2
            }
        } else {
            Graphics::MarkUIDirty();   // keep frames coming while we wait
        }
        if (!s_switching) return;
    }
    if (s_ovw_stage == 1) {
        Graphics::MarkUIDirty();
        if (--s_ovw_wait <= 0) { s_ovw_stage = 2; s_ovw_wait = 8; SwitchTo(1, true); }
    } else if (s_ovw_stage == 2) {
        if (!s_switching) {
            if (--s_ovw_wait <= 0) { s_ovw_stage = 3; RequestOverviewToggle(); }
            else Graphics::MarkUIDirty();
        }
    }
    if (!s_switching || s_swiping) return;
    unsigned int now = Timer::GetRealMs();
    float dt = (float)(now - s_last_ms) / 1000.0f;
    if (dt <= 0.0f) dt = 0.0005f;
    if (dt > 0.05f) dt = 0.05f;
    s_last_ms = now;
    WMMotion::SpringStep(s_slide, 0.34f, 0.86f, dt);
    damage_all();
    float d = s_slide.x - s_slide.t;
    if (WMMotion::SpringRest(s_slide, 0.0015f) || (d > -0.001f && d < 0.001f)) {
        s_slide.x = s_slide.t;
        s_slide.v = 0.0f;
        s_switching = false;
        s_current = s_target;
        rehome_focus();
        damage_all();
    }
}

int DrawOffsetPx(int win_id) {
    Window* w = WindowManager::GetWindow(win_id);
    if (!w || w->sticky) return 0;
    float off = ((float)w->workspace - s_slide.x) * (float)scr_w();
    return (int)(off < 0.0f ? off - 0.5f : off + 0.5f);
}

void EnsureVisibleFor(int win_id) {
    Window* w = WindowManager::GetWindow(win_id);
    if (!w) return;
    if (!WindowShown(win_id)) SwitchTo(w->workspace);
}

void RehomeFocus() { rehome_focus(); }

// overview integration
void SetOverviewKeyHandler(KeyFn fn) { s_key_fn = fn; }
void SetOverviewOpenFn(bool (*fn)()) { s_open_fn = fn; }
bool OverviewOpen() { return s_open_fn ? s_open_fn() : false; }
bool OverviewKey(int key, bool pressed, bool shift, bool ctrl, bool alt, bool super) {
    if (!s_key_fn) return false;
    return s_key_fn(key, pressed, shift, ctrl, alt, super);
}
void RequestOverviewToggle() {
    __atomic_store_n(&s_ov_req, true, __ATOMIC_RELEASE);
    Graphics::MarkUIDirty();
}
bool TakeOverviewToggle() {
    return __atomic_exchange_n(&s_ov_req, false, __ATOMIC_ACQ_REL);
}

// boot
void BootInit(bool selftest, bool seed, bool overview) {
    if (selftest) {
        self_test();                 // synchronous model checks + [wstest] PASS
        s_stlide_stage = 1;          // then an animated switch on the frame loop
        s_stlide_frames = 0;
        Graphics::MarkUIDirty();
    }
    if (seed || overview) {
        s_seed_pending = true;
        s_seed_overview = overview;
        s_seed_frames = 0;
        Graphics::MarkUIDirty();
    }
}

}  // namespace Workspaces
