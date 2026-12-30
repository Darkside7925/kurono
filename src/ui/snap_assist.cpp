//  window snapping: the panel, the strip, the lift and the offer (see snap_assist.h)
#include "snap_assist.h"
#include "window_manager.h"
#include "wm_motion.h"
#include "modern_draw.h"
#include "theme.h"
#include "theme_shell.h"
#include "theme_window.h"
#include "font.h"
#include "kss.h"
#include "frame_cost.h"
#include "frame_pacer.h"
#include "workspaces.h"
#include "../drivers/mouse.h"
#include "../drivers/timer.h"
#include "../kernel/heap.h"

namespace {

using WMMotion::Spring1;
using SnapAssist::Area;

const int PAD = 8;            // the panel stands this far inside its zone until the window comes
const int RIM = 10;           // how far the glass looks out while the edge is only touched

inline int   iround(float v) { return v >= 0.0f ? (int)(v + 0.5f) : -(int)(0.5f - v); }
inline float clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }
inline float smooth(float a, float b, float v) { v = clamp01((v - a) / (b - a)); return v * v * (3.0f - 2.0f * v); }
inline float mixf(float a, float b, float t) { return a + (b - a) * t; }
inline int   imin(int a, int b) { return a < b ? a : b; }
inline int   imax(int a, int b) { return a > b ? a : b; }

struct Box { int x0, y0, x1, y1; };
inline bool empty(const Box& b) { return b.x1 <= b.x0 || b.y1 <= b.y0; }
inline bool same(const Box& a, const Box& b) { return a.x0 == b.x0 && a.y0 == b.y0 && a.x1 == b.x1 && a.y1 == b.y1; }
inline bool meets(const Box& b, int x0, int y0, int x1, int y1) { return !empty(b) && b.x0 < x1 && b.x1 > x0 && b.y0 < y1 && b.y1 > y0; }
void mark(int x0, int y0, int x1, int y1) { if (x1 > x0 && y1 > y0) WindowManager::MarkRect(x0, y0, x1 - x0, y1 - y0); }
void mark(const Box& b) { mark(b.x0, b.y0, b.x1, b.y1); }

// a rect whose four edges are springs. the edge that leads the way is quicker than the one
// that follows, so the glass stretches toward where it goes and gathers itself there.
struct Glide {
    Spring1 e[4];             // x0 y0 x1 y1
    bool lead[4];
    void set(const Box& b) {
        const int v[4] = { b.x0, b.y0, b.x1, b.y1 };
        for (int i = 0; i < 4; i++) { WMMotion::SpringSet(e[i], (float)v[i]); lead[i] = true; }
    }
    void to(const Box& b) {
        const int v[4] = { b.x0, b.y0, b.x1, b.y1 };
        for (int i = 0; i < 4; i++) {
            if (e[i].t == (float)v[i]) continue;
            e[i].t = (float)v[i];
            lead[i] = i < 2 ? e[i].t <= e[i].x : e[i].t >= e[i].x;
        }
    }
    void step(float fast, float slow, float damp, float dt) {
        for (int i = 0; i < 4; i++) WMMotion::SpringStep(e[i], lead[i] ? fast : slow, damp, dt);
    }
    void settle() { for (int i = 0; i < 4; i++) WMMotion::SpringSet(e[i], e[i].t); }
    bool rest() const { for (int i = 0; i < 4; i++) if (!WMMotion::SpringRest(e[i], 0.4f)) return false; return true; }
    Box box() const { return Box{ iround(e[0].x), iround(e[1].x), iround(e[2].x), iround(e[3].x) }; }
};

// ---- how it looks: the theme's own material, or the shell's
struct Look {
    uint32_t fill, edge, inner, mark;
    int fill_a, edge_a, inner_a;
    int r, border, inset;     // inset: the second line's distance from the edge, 0 = none
};

Look look_of(const Window* win) {
    Look k = {};
    if (!Theme::Active()) {
        const bool dark = MDraw::Pal().dark;
        k.r = WM_CORNER_RADIUS;
        k.fill = dark ? 0xFF5B6478u : 0xFFFFFFFFu;
        k.fill_a = dark ? 84 : 74;
        k.edge = 0xFFFFFFFFu;
        k.edge_a = dark ? 96 : 210;
        k.border = 1;
        return k;
    }
    const Theme::Def& d = Theme::Cur();
    const Theme::Colors& c = Theme::C();
    const bool dark = Theme::Dark();
    k.r = d.r_win;
    k.fill = Theme::Opaque(c.panel);
    k.edge = Theme::Opaque(c.edge);
    k.border = 1;
    switch (d.depth) {
    case Theme::Depth::Soft:          // haze: the panel tone, an inner light, the gold seam
        k.fill = dark ? MDraw::Mix(k.fill, 0xFFA5B0B2u, 70) : k.fill;
        k.fill_a = dark ? 96 : 104;
        k.edge = 0xFFFFFFFFu;
        k.edge_a = dark ? 74 : 200;
        k.mark = Theme::Opaque(c.focus);
        break;
    case Theme::Depth::Hard:
        k.border = 2;
        k.edge_a = 255;
        if (d.icons == Theme::Icons::Stamp) {   // a second ink pass over the paper
            k.fill = Theme::Opaque(c.focus);
            k.fill_a = 78;
        } else {                       // enamel with its raspberry rim
            k.fill_a = 112;
            k.edge = Theme::Opaque(c.focus);
            k.border = 3;
        }
        break;
    case Theme::Depth::Wide:           // nothing around it, only paler sand
        k.fill_a = dark ? 112 : 104;
        if (dark) k.fill = MDraw::Mix(k.fill, 0xFFE9E7DFu, 46);
        k.edge_a = 0;
        k.border = 0;
        k.mark = Theme::Opaque(c.focus);
        break;
    case Theme::Depth::Outline: {      // the line of the app that is moving
        const uint32_t line = win ? ThemeWin::AppColor(win) : Theme::Opaque(c.accent);
        k.fill = line;
        k.fill_a = 84;
        k.edge_a = 255;
        k.border = 3;
        break;
    }
    case Theme::Depth::Hairline:       // two engraved lines
        k.fill_a = dark ? 118 : 110;
        if (dark) k.fill = MDraw::Mix(k.fill, 0xFF72A0C4u, 60);
        k.edge = Theme::Opaque(c.focus);
        k.edge_a = 210;
        k.inner = Theme::Opaque(c.focus);
        k.inner_a = 80;
        k.inset = 5;
        break;
    }
    return k;
}

// how far inside its box the glass draws anything that is not its even fill
int rim_of(const Look& k) { return imax(k.r, k.inset + 2) + 2; }

void paint_glass(const Box& b, const Look& k, int fill_a) {
    const int w = b.x1 - b.x0, h = b.y1 - b.y0;
    if (w < 3 || h < 3) return;
    MDraw::RoundRect(b.x0, b.y0, w, h, k.r, k.fill, fill_a);
    if (k.edge_a > 0)
        for (int i = 0; i < k.border; i++)
            MDraw::RoundOutline(b.x0 + i, b.y0 + i, w - 2 * i, h - 2 * i, imax(k.r - i, 0), k.edge, k.edge_a);
    if (k.inset)
        MDraw::RoundOutline(b.x0 + k.inset, b.y0 + k.inset, w - 2 * k.inset, h - 2 * k.inset, imax(k.r - k.inset, 2), k.inner, k.inner_a);
}

// the two small signs a theme puts on what has your attention. only on glass that has a place
Box sign_box(const Box& b) {
    if (!Theme::Active()) return Box{ 0, 0, 0, 0 };
    const int h = b.y1 - b.y0;
    if (Theme::Cur().depth == Theme::Depth::Soft && h > 90) return Box{ b.x0, b.y0 + h / 2 - 22, b.x0 + 3, b.y0 + h / 2 + 22 };
    if (Theme::Cur().depth == Theme::Depth::Wide && h > 90) return Box{ (b.x0 + b.x1) / 2 - 5, b.y0 + 18, (b.x0 + b.x1) / 2 + 5, b.y0 + 28 };
    return Box{ 0, 0, 0, 0 };
}

// ---- state
enum Phase : uint8_t { IDLE, HELD, LANDING, LEAVING };
Phase s_ph = IDLE;
int   s_win = -1;             // the window in hand, or the one that lands
int   s_mx = 0, s_my = 0;
int   s_from_x = 0, s_from_y = 0;
int   s_zone = -1;
Area  s_area = { 0, 0, 0, 0 };
int   s_layout = -1;          // which layout the zone belongs to, for the offer
bool  s_att = true;           // the glass hangs on the window: its springs are distances from it
Glide s_g;
Spring1 s_lift = { 0, 0, 0 };
Box   s_drawn = { 0, 0, 0, 0 };      // the glass as last painted
Box   s_sign = { 0, 0, 0, 0 };
Box   s_lift_box = { 0, 0, 0, 0 };
int   s_lift_px = 0;
unsigned long long s_us = 0;

// the strip
Area  s_sa = { 0, 0, 0, 0 };         // the work area it hangs in
Spring1 s_in = { 0, 0, 0 }, s_open = { 0, 0, 0 };   // hidden to handle, handle to strip
Glide s_hl;                          // the lit cell, relative to the open strip
Spring1 s_hl_a = { 0, 0, 0 };
int   s_tile = -1, s_cell = -1;
bool  s_away = false;                // this drag has been below the handle's reach
Box   s_strip = { 0, 0, 0, 0 };
Box   s_strip_was = { 0, 0, 0, 0 }, s_offer_was = { 0, 0, 0, 0 };   // what the last frame left in the buffer
Box   s_ghost = { 0, 0, 0, 0 }, s_ghost_was = { 0, 0, 0, 0 }, s_glass_was = { 0, 0, 0, 0 };   // where the glass shows through the window in hand
bool  s_was_moving = false;

// a layout: its cells in twelfths of the tile, and the zone each stands for
struct Cell { int8_t zone, x0, y0, x1, y1; };
struct Layout { int n; Cell c[4]; };
enum { L_HALVES, L_TWO_ONE, L_ONE_TWO, L_THIRDS, L_HALF_QUARTERS, L_QUARTERS, L_ROWS, L_ROW_QUARTERS };
const Layout LAYOUTS[] = {
    { 2, { { 0, 0, 0, 6, 12 }, { 1, 6, 0, 12, 12 } } },
    { 2, { { 11, 0, 0, 8, 12 }, { 10, 8, 0, 12, 12 } } },
    { 2, { { 8, 0, 0, 4, 12 }, { 12, 4, 0, 12, 12 } } },
    { 3, { { 8, 0, 0, 4, 12 }, { 9, 4, 0, 8, 12 }, { 10, 8, 0, 12, 12 } } },
    { 3, { { 0, 0, 0, 6, 12 }, { 5, 6, 0, 12, 6 }, { 7, 6, 6, 12, 12 } } },
    { 4, { { 4, 0, 0, 6, 6 }, { 5, 6, 0, 12, 6 }, { 6, 0, 6, 6, 12 }, { 7, 6, 6, 12, 12 } } },
    { 2, { { 13, 0, 0, 12, 6 }, { 14, 0, 6, 12, 12 } } },
    { 3, { { 13, 0, 0, 12, 6 }, { 6, 0, 6, 6, 12 }, { 7, 6, 6, 12, 12 } } },
};
const int8_t WIDE[] = { L_HALVES, L_TWO_ONE, L_ONE_TWO, L_THIRDS, L_HALF_QUARTERS, L_QUARTERS };
const int8_t TALL[] = { L_ROWS, L_ROW_QUARTERS, L_QUARTERS };   // a screen that stands upright

struct Strip { const int8_t* id; int n, tw, th, gap, pad, x, y, w, h; };

bool strip_of(const Area& a, Strip& s) {
    const bool tall = a.h > a.w;
    s.id = tall ? TALL : WIDE;
    s.n = tall ? 3 : 6;
    s.tw = a.w >= 1600 ? 92 : a.w >= 1000 ? 76 : 60;
    s.th = tall ? s.tw * 5 / 4 : s.tw * 5 / 8;
    s.gap = 10;
    s.pad = 10;
    s.w = s.n * s.tw + (s.n - 1) * s.gap + 2 * s.pad;
    s.h = s.th + 2 * s.pad;
    s.x = a.x + (a.w - s.w) / 2;
    s.y = a.y + 8;
    return a.w >= s.w + 40 && a.h >= 3 * s.h;
}

Box cell_box(const Strip& s, int i, int c) {   // from the strip's corner
    const Cell& k = LAYOUTS[s.id[i]].c[c];
    const int x = s.pad + i * (s.tw + s.gap), y = s.pad;
    const int g = 1;
    return Box{ x + k.x0 * s.tw / 12 + (k.x0 ? g : 0), y + k.y0 * s.th / 12 + (k.y0 ? g : 0),
                x + k.x1 * s.tw / 12 - (k.x1 < 12 ? g : 0), y + k.y1 * s.th / 12 - (k.y1 < 12 ? g : 0) };
}

// every point of the open strip belongs to the nearest cell, so nothing falls into a gap
int strip_hit(const Strip& s, int mx, int my, int* cell) {
    if (mx < s.x || mx >= s.x + s.w || my < s.y || my >= s.y + s.h) return -1;
    int i = (mx - s.x - s.pad + s.gap / 2) / (s.tw + s.gap);
    if (i < 0) i = 0;
    if (i >= s.n) i = s.n - 1;
    int best = 0, bd = 1 << 30;
    for (int c = 0; c < LAYOUTS[s.id[i]].n; c++) {
        const Box b = cell_box(s, i, c);
        const int px = mx - s.x, py = my - s.y;
        const int dx = px < b.x0 ? b.x0 - px : px > b.x1 ? px - b.x1 : 0;
        const int dy = py < b.y0 ? b.y0 - py : py > b.y1 ? py - b.y1 : 0;
        if (dx * dx + dy * dy < bd) { bd = dx * dx + dy * dy; best = c; }
    }
    *cell = best;
    return i;
}

// ---- the offer: after a drop, the windows that could fill the next empty place
struct Card { int id; uint32_t* px; int w, h; Box b; Spring1 up; };
const int CARDS = 6;
struct Offer {
    bool on, closing;
    bool picked;              // a card became a window: the glass lies under it until it lands
    int  want = -1;           // windows still to be photographed, -1 = nothing pending
    int  layout, zone, host;  // host: the window that was just placed
    Area area;
    Card c[CARDS];
    int  n, hot;
    Glide g;
    Box  drawn, seam;
    Spring1 al;               // the cards come after the glass
    int  hx, hy, hw, hh;      // where the host stood
} s_o = {};

void offer_free() {
    for (int i = 0; i < CARDS; i++) {
        if (s_o.c[i].px) KernelHeap::Free(s_o.c[i].px);
        s_o.c[i] = Card{};
    }
    s_o.n = 0;
    s_o.hot = -1;
}

bool on_screen(const Window* w) {
    return w && w->state != WIN_CLOSED && w->state != WIN_MINIMIZED && w->visible && Workspaces::WindowShown(w->id) &&
           w->fx_mode != WM_FX_CLOSE && w->fx_mode != WM_FX_MIN;
}

float resp(float r) { return WindowManager::MotionScale(r); }

void motion(float& fast, float& slow, float& damp) {
    float r = 0.18f;
    damp = 1.0f;
    if (Theme::Active()) { r = Theme::Cur().snap.response; damp = Theme::Cur().snap.damping; }
    if (r > 0.22f) r = 0.22f;
    fast = resp(r);
    slow = resp(r * 1.55f);
}

Box win_box(const Window* w) {
    Box b = { w->x, w->y, w->x + w->w, w->y + w->h };
    // the sheet, not the free strip beside its tab
    if (Theme::Active() && w->has_titlebar && Theme::Cur().title == Theme::Title::Tab) b.y0 += ThemeWin::Top();
    return b;
}

// the glass where it is now, on the screen
Box glass_box(const Window* w) {
    Box b = s_g.box();
    if (s_att && w) {
        const Box o = win_box(w);
        b.x0 += o.x0; b.y0 += o.y0; b.x1 += o.x1; b.y1 += o.y1;
    }
    return b;
}

void attach(const Window* w, int out) {
    if (!s_att) {
        const Box o = win_box(w);
        const int v[4] = { o.x0, o.y0, o.x1, o.y1 };
        for (int i = 0; i < 4; i++) { s_g.e[i].x -= (float)v[i]; s_g.e[i].t = 1e9f; }
        s_att = true;
    }
    s_g.to(Box{ -out, -out, out, out });
}

void detach(const Window* w, const Box& to) {
    if (s_att) {
        const Box o = win_box(w);
        const int v[4] = { o.x0, o.y0, o.x1, o.y1 };
        for (int i = 0; i < 4; i++) { s_g.e[i].x += (float)v[i]; s_g.e[i].t = 1e9f; }
        s_att = false;
    }
    s_g.to(to);
}

bool behind(const Window* w) {   // nothing of the glass looks out from under its window
    return s_att && s_g.e[0].x > -0.5f && s_g.e[1].x > -0.5f && s_g.e[2].x < 0.5f && s_g.e[3].x < 0.5f && w;
}

// where the pointer is means: a cell of the strip, an edge, a touched edge, or nothing
void aim(Window* win) {
    Area a;
    WindowManager::SnapArea(s_mx, s_my, &a.x, &a.y, &a.w, &a.h);
    const bool anim = FrameCost::g_snap_anim;
    if (a.x != s_sa.x || a.y != s_sa.y || a.w != s_sa.w || a.h != s_sa.h) {
        mark(s_strip);                 // another screen: its own strip comes down there
        s_strip = Box{ 0, 0, 0, 0 };
        s_sa = a;
        WMMotion::SpringSet(s_in, 0.0f);
        WMMotion::SpringSet(s_open, 0.0f);
        s_tile = -1;
    }
    Strip st;
    int zone = -1, tile = -1, cell = -1;
    if (anim && strip_of(a, st)) {
        const int dx = s_mx - s_from_x, dy = s_my - s_from_y;
        const bool pulled = s_in.t > 0.0f || dx * dx + dy * dy > 24 * 24;
        const int near_y = a.y + a.h * (s_in.t > 0.0f ? 5 : 4) / 10;
        s_in.t = pulled && s_my < near_y ? 1.0f : 0.0f;
        // the strip has to be asked for: the pointer comes up to the handle. a window that is only
        // moved about near the top, or taken by a title bar up there, is left alone.
        const int reach = st.y + st.h * 3 / 5;
        if (s_my > reach + 16) s_away = true;
        const int far = s_open.t > 0.0f ? 64 : 24;
        const int out = s_mx < st.x ? st.x - s_mx : s_mx >= st.x + st.w ? s_mx - st.x - st.w : 0;
        // at the very top the edge itself is meant, unless the strip is already in use
        const bool open = s_in.t > 0.0f && out < far && (s_open.t > 0.0f ? s_my < st.y + st.h + far : s_away && s_my < reach && s_my > a.y);
        s_open.t = open ? 1.0f : 0.0f;
        if (open) tile = strip_hit(st, s_mx, s_my, &cell);
        if (tile >= 0) zone = LAYOUTS[st.id[tile]].c[cell].zone;
    } else {
        s_in.t = s_open.t = 0.0f;
    }
    if (tile >= 0) {
        const Box b = cell_box(st, tile, cell);
        if (s_tile < 0) s_hl.set(b); else s_hl.to(b);
        s_hl_a.t = 1.0f;
        s_layout = st.id[tile];
    } else {
        s_hl_a.t = 0.0f;
    }
    s_tile = tile; s_cell = cell;

    bool touch = false;
    if (zone < 0) {
        zone = WindowManager::SnapEdge(s_mx, s_my, &a.x, &a.y, &a.w, &a.h, &touch);
        s_layout = zone == 0 || zone == 1 ? L_HALVES : zone >= 4 && zone <= 7 ? L_QUARTERS : -1;
    } else {
        WindowManager::SnapEdgeForget();
    }
    s_zone = zone;
    s_area = a;
    if (zone >= 0) {
        int x, y, w, h;
        WindowManager::SnapRect(zone, a.x, a.y, a.w, a.h, &x, &y, &w, &h);
        const int p = anim ? PAD : 0;
        detach(win, Box{ x + p, y + p, x + w - p, y + h - p });
    } else {
        attach(win, touch && anim ? RIM : 0);
    }
    s_lift.t = zone >= 0 || touch ? 1.0f : 0.0f;
    if (s_g.rest() && WMMotion::SpringRest(s_lift, 0.004f) && WMMotion::SpringRest(s_in, 0.002f) &&
        WMMotion::SpringRest(s_open, 0.002f)) return;
    Graphics::MarkUIDirty();
}

// the boxes of one frame's change. an even fill that stays needs no new pixels, and neither does
// an edge that did not move: only the bands the moving edges crossed.
void mark_change(const Box& a, const Box& b, int rim) {
    if (same(a, b)) return;
    if (empty(a)) { mark(b); return; }
    if (empty(b)) { mark(a); return; }
    const Box u = { imin(a.x0, b.x0), imin(a.y0, b.y0), imax(a.x1, b.x1), imax(a.y1, b.y1) };
    const Box in = { imax(a.x0, b.x0) + rim, imax(a.y0, b.y0) + rim, imin(a.x1, b.x1) - rim, imin(a.y1, b.y1) - rim };
    if (empty(in)) { mark(a); mark(b); return; }
    const int top = a.y0 != b.y0 ? in.y0 : u.y0, low = a.y1 != b.y1 ? in.y1 : u.y1;
    mark(u.x0, u.y0, u.x1, top);
    mark(u.x0, low, u.x1, u.y1);
    if (a.x0 != b.x0) mark(u.x0, top, in.x0, low);
    if (a.x1 != b.x1) mark(in.x1, top, u.x1, low);
}

// how far the lift of this look reaches past the window: sides, above, below. every move repaints
// this ring, so it is no wider than what is drawn there.
void mark_lift(const Box& b) {
    if (empty(b)) return;
    int m = 40, up = 36, low = 56;      // half risen it stands higher
    if (Theme::Active()) switch (Theme::Cur().depth) {
        case Theme::Depth::Soft: break;
        case Theme::Depth::Wide: m = 58; up = 44; low = 72; break;
        case Theme::Depth::Hard: m = low = 12; up = 1; break;
        case Theme::Depth::Hairline:
        case Theme::Depth::Outline: m = up = low = 7; break;
    }
    mark(b.x0 - m, b.y0 - up, b.x1 + m, b.y0 + 2);
    mark(b.x0 - m, b.y1 - 2, b.x1 + m, b.y1 + low);
    mark(b.x0 - m, b.y0 + 2, b.x0 + 2, b.y1 - 2);
    mark(b.x1 - 2, b.y0 + 2, b.x1 + m, b.y1 - 2);
}

void clear_glass() {
    mark(s_drawn);
    mark_lift(s_lift_box);
    s_drawn = s_sign = s_lift_box = Box{ 0, 0, 0, 0 };
    s_lift_px = 0;
    WMMotion::SpringSet(s_lift, 0.0f);
    s_g.set(Box{ 0, 0, 0, 0 });
    s_att = true;
    s_ph = IDLE;
    s_win = -1;
    s_zone = -1;
}

Box strip_box(const Strip& s) {   // the handle and the strip are one thing at two sizes
    const float in = s_in.x, o = clamp01(s_open.x);
    const float hw = 132.0f, hh = 8.0f;
    const float w = mixf(hw, (float)s.w, o), h = mixf(hh, (float)s.h, o);
    const float cx = (float)s.x + (float)s.w * 0.5f;
    const float y = mixf((float)s.y - 28.0f, (float)s.y, in);
    return Box{ iround(cx - w * 0.5f), iround(y), iround(cx + w * 0.5f), iround(y + h) };
}

void step_strip(float dt, bool anim) {
    if (s_ph != HELD) { s_in.t = s_open.t = s_hl_a.t = 0.0f; s_tile = -1; }
    if (s_in.x <= 0.0f && s_in.t <= 0.0f && empty(s_strip)) return;
    const float was_in = s_in.x, was_open = s_open.x, was_a = s_hl_a.x;
    const Box was_hl = s_hl.box();
    if (anim) {
        WMMotion::SpringStep(s_in, resp(0.26f), s_in.t > 0.0f ? 0.82f : 1.0f, dt);
        WMMotion::SpringStep(s_open, resp(s_open.t > 0.0f ? 0.28f : 0.22f), s_open.t > 0.0f ? 0.84f : 1.0f, dt);
        WMMotion::SpringStep(s_hl_a, resp(0.14f), 1.0f, dt);
        s_hl.step(resp(0.14f), resp(0.24f), 1.0f, dt);
    }
    if (!anim || WMMotion::SpringRest(s_in, 0.002f)) { s_in.x = s_in.t; s_in.v = 0.0f; }
    if (!anim || WMMotion::SpringRest(s_open, 0.002f)) { s_open.x = s_open.t; s_open.v = 0.0f; }
    if (!anim || WMMotion::SpringRest(s_hl_a, 0.004f)) { s_hl_a.x = s_hl_a.t; s_hl_a.v = 0.0f; }
    if (!anim || s_hl.rest()) s_hl.settle();
    if (s_in.x == was_in && s_open.x == was_open && s_hl_a.x == was_a && same(was_hl, s_hl.box()) && !empty(s_strip)) return;
    Strip st;
    if (!strip_of(s_sa, st)) return;
    static int s_tile_was = -1;
    static Box s_hl_was = { 0, 0, 0, 0 };     // the light as last painted
    const int tiles[2] = { s_tile_was, s_tile };
    const Box lit = s_hl_was;
    s_tile_was = s_tile;
    s_hl_was = s_hl.box();
    if (s_in.x == 1.0f && was_in == 1.0f && s_open.x == 1.0f && was_open == 1.0f && !empty(s_strip)) {
        // open and at rest: only the light glides from cell to cell
        auto put = [&](const Box& c) { if (!empty(c)) mark(st.x + c.x0 - 1, st.y + c.y0 - 1, st.x + c.x1 + 1, st.y + c.y1 + 1); };
        put(lit);
        put(s_hl.box());
        for (int t : tiles)
            if (t >= 0) { const int x = st.pad + t * (st.tw + st.gap); put(Box{ x, st.pad, x + st.tw, st.pad + st.th }); }
        return;
    }
    Box b = strip_box(st);
    // and the reach of its shadow: sides, above, below
    int m = 21, up = 13, low = 29;
    if (Theme::Active()) switch (Theme::Cur().depth) {
        case Theme::Depth::Soft: m = 23; up = 13; low = 33; break;
        case Theme::Depth::Wide: m = 57; up = 43; low = 71; break;
        case Theme::Depth::Hard: m = 7; up = 7; low = 9; break;
        default: m = up = low = 7; break;
    }
    b = s_in.x > 0.004f ? Box{ b.x0 - m, b.y0 - up, b.x1 + m, b.y1 + low } : Box{ 0, 0, 0, 0 };
    mark(s_strip);
    mark(b);
    s_strip = b;
}

// ---- the offer
bool zone_taken(int zone, const Area& a) {
    int x, y, w, h;
    WindowManager::SnapRect(zone, a.x, a.y, a.w, a.h, &x, &y, &w, &h);
    const Window* ws = WindowManager::GetWindows();
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (on_screen(&ws[i]) && ws[i].x == x && ws[i].y == y && ws[i].w == w && ws[i].h == h) return true;
    return false;
}

bool placed(const Window* w, const Area& a, int layout) {   // already in a cell of this layout
    for (int c = 0; c < LAYOUTS[layout].n; c++) {
        int x, y, ww, h;
        WindowManager::SnapRect(LAYOUTS[layout].c[c].zone, a.x, a.y, a.w, a.h, &x, &y, &ww, &h);
        if (w->x == x && w->y == y && w->w == ww && w->h == h) return true;
    }
    return false;
}

void offer_end() {
    // under a window that landed on it there is nothing to see any more
    if (s_o.on && !(s_o.picked && !(Theme::Active() && Theme::Cur().title == Theme::Title::Tab))) mark(s_o.drawn);
    s_o.drawn = Box{ 0, 0, 0, 0 };
    s_o.on = s_o.picked = s_o.closing = false;
    s_o.want = -1;
    offer_free();
}

void offer_begin(int host, int layout, const Area& a) {
    offer_end();
    if (layout < 0 || !FrameCost::g_snap_anim) return;
    int zone = -1;
    for (int c = 0; c < LAYOUTS[layout].n && zone < 0; c++)
        if (!zone_taken(LAYOUTS[layout].c[c].zone, a)) zone = LAYOUTS[layout].c[c].zone;
    if (zone < 0) return;
    const Window* ws = WindowManager::GetWindows();
    int order[WM_MAX_WINDOWS], n = 0;
    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        const Window* w = &ws[i];
        if (!on_screen(w) || w->id == host || !w->resizable || w->state == WIN_FULLSCREEN || placed(w, a, layout)) continue;
        int ox, oy, ow, oh;            // only what stands on this screen
        WindowManager::SnapArea(w->x + w->w / 2, w->y + w->h / 2, &ox, &oy, &ow, &oh);
        if (ox != a.x || oy != a.y) continue;
        int j = n++;
        for (; j > 0 && ws[order[j - 1]].z_order < w->z_order; j--) order[j] = order[j - 1];
        order[j] = i;
    }
    if (!n) return;
    s_o.n = imin(n, CARDS);
    for (int i = 0; i < s_o.n; i++) s_o.c[i].id = ws[order[i]].id;
    s_o.layout = layout;
    s_o.zone = zone;
    s_o.host = host;
    s_o.area = a;
    s_o.closing = false;
    s_o.want = 0;
    const Window* h = WindowManager::GetWindow(host);
    s_o.hx = h->x; s_o.hy = h->y; s_o.hw = h->w; s_o.hh = h->h;
}

// a grid of cards that keep their windows' shapes
void offer_layout(const Box& z) {
    const int n = s_o.n, w = z.x1 - z.x0, h = z.y1 - z.y0;
    const int gap = 22, lab = 26;
    int cols = 1, best = 0;            // the grid with the largest cards
    for (int c = 1; c <= n; c++) {
        const int rw = (n + c - 1) / c;
        const int a = (w - gap * (c + 1)) / c, b = ((h - 24 - gap * (rw + 1)) / rw - lab) * 8 / 5;
        if (imin(a, b) > best) { best = imin(a, b); cols = c; }
    }
    const int rows = (n + cols - 1) / cols;
    int cw = imin((w - gap * (cols + 1)) / cols, 300);
    int ch = imin((h - 24 - gap * (rows + 1)) / rows - lab, 200);
    if (cw < 60) cw = 60;
    if (ch < 40) ch = 40;
    const int gh = rows * (ch + lab) + (rows - 1) * gap;
    for (int i = 0; i < n; i++) {
        const int r = i / cols, in_row = r == rows - 1 ? n - r * cols : cols;
        const int rw = in_row * cw + (in_row - 1) * gap;
        const int x = z.x0 + (w - rw) / 2 + (i - r * cols) * (cw + gap);
        const int y = z.y0 + (h - gh) / 2 + r * (ch + lab + gap);
        s_o.c[i].b = Box{ x, y, x + cw, y + ch };
    }
}

// one window's picture, made small with every source pixel counted
void photograph(Card& k) {
    Window* w = WindowManager::GetWindow(k.id);
    if (!on_screen(w)) { k.id = -1; return; }
    unsigned int* px = nullptr;
    int pw = 0, ph = 0;
    unsigned int gen = 0;
    if (!WindowManager::Portrait(k.id, &px, &pw, &ph, &gen) || !px) { k.id = -1; return; }
    const int bw = k.b.x1 - k.b.x0, bh = k.b.y1 - k.b.y0;
    int tw = bw, th = (int)((long long)ph * bw / pw);
    if (th > bh) { th = bh; tw = (int)((long long)pw * bh / ph); }
    tw = imax(tw, 8); th = imax(th, 8);
    if (tw > pw || th > ph) { tw = pw; th = ph; }
    k.px = (uint32_t*)KernelHeap::Alloc((size_t)tw * th * 4);
    if (k.px) {
        for (int y = 0; y < th; y++) {
            const int y0 = (int)((long long)y * ph / th), y1 = imax((int)((long long)(y + 1) * ph / th), y0 + 1);
            for (int x = 0; x < tw; x++) {
                const int x0 = (int)((long long)x * pw / tw), x1 = imax((int)((long long)(x + 1) * pw / tw), x0 + 1);
                uint32_t s[4] = { 0, 0, 0, 0 }, n = 0;
                for (int j = y0; j < y1; j++)
                    for (int i = x0; i < x1; i++) {
                        const uint32_t p = px[(size_t)j * pw + i];
                        s[0] += p & 255; s[1] += (p >> 8) & 255; s[2] += (p >> 16) & 255; s[3] += p >> 24;
                        n++;
                    }
                k.px[(size_t)y * tw + x] = (s[3] / n) << 24 | (s[2] / n) << 16 | (s[1] / n) << 8 | (s[0] / n);
            }
        }
        k.w = tw; k.h = th;
        const int cx = (k.b.x0 + k.b.x1) / 2, cy = (k.b.y0 + k.b.y1) / 2;
        k.b = Box{ cx - tw / 2, cy - th / 2, cx - tw / 2 + tw, cy - th / 2 + th };
    } else {
        k.id = -1;
    }
    WMMotion::Snapshot sn = { px, pw, ph };
    WMMotion::Release(sn);
}

void offer_show() {
    int m = 0;
    for (int i = 0; i < s_o.n; i++) {
        if (s_o.c[i].id < 0) { if (s_o.c[i].px) KernelHeap::Free(s_o.c[i].px); continue; }
        if (m != i) s_o.c[m] = s_o.c[i];
        m++;
    }
    for (int i = m; i < s_o.n; i++) s_o.c[i] = Card{};
    s_o.n = m;
    s_o.want = -1;
    if (!m) return;
    int x, y, w, h;
    const Area& a = s_o.area;
    WindowManager::SnapRect(s_o.zone, a.x, a.y, a.w, a.h, &x, &y, &w, &h);
    const Box z = { x + PAD, y + PAD, x + w - PAD, y + h - PAD };
    // it slides out of the side of the window that was just placed
    Box s = z;
    const int hx1 = s_o.hx + s_o.hw, hy1 = s_o.hy + s_o.hh;
    if (hx1 <= x + 2)          s.x1 = z.x0 + 2;
    else if (s_o.hx >= x + w - 2) s.x0 = z.x1 - 2;
    else if (hy1 <= y + 2)     s.y1 = z.y0 + 2;
    else                       s.y0 = z.y1 - 2;
    s_o.seam = s;
    s_o.g.set(s);
    s_o.g.to(z);
    WMMotion::SpringSet(s_o.al, 0.0f);
    s_o.al.t = 1.0f;
    s_o.hot = -1;
    s_o.closing = false;
    s_o.on = true;
}

void offer_close() {
    s_o.want = -1;
    if (!s_o.on) { offer_free(); return; }
    if (s_o.closing || s_o.picked) return;
    s_o.closing = true;
    s_o.al.t = 0.0f;
    s_o.g.to(s_o.seam);
    s_o.hot = -1;
    Graphics::MarkUIDirty();
}

Box card_reach(const Card& k) { return Box{ k.b.x0 - 14, k.b.y0 - 14, k.b.x1 + 14, k.b.y1 + 34 }; }

void step_offer(float dt, bool anim) {
    if (s_o.want >= 0) {
        // one picture a frame, before anything of it moves
        if (s_o.want == 0) {
            int x, y, w, h;
            const Area& a = s_o.area;
            WindowManager::SnapRect(s_o.zone, a.x, a.y, a.w, a.h, &x, &y, &w, &h);
            offer_layout(Box{ x + PAD, y + PAD, x + w - PAD, y + h - PAD });
        }
        if (s_o.want < s_o.n) photograph(s_o.c[s_o.want++]);
        if (s_o.want >= s_o.n) offer_show();
        Graphics::MarkUIDirty();
        if (!s_o.on) return;
    }
    if (!s_o.on) return;
    if (s_o.picked) {
        if (s_ph != LANDING) { s_o.picked = false; offer_end(); return; }
        if (anim) WMMotion::SpringStep(s_o.al, resp(0.16f), 1.0f, dt);
        if (!anim || WMMotion::SpringRest(s_o.al, 0.004f)) WMMotion::SpringSet(s_o.al, s_o.al.t);
        else for (int i = 0; i < s_o.n; i++) mark(card_reach(s_o.c[i]));
        return;
    }
    const Window* h = WindowManager::GetWindow(s_o.host);
    if (!s_o.closing) {
        bool gone = !on_screen(h) || h->x != s_o.hx || h->y != s_o.hy || h->w != s_o.hw || h->h != s_o.hh ||
                    WindowManager::GetFocusedIndex() != s_o.host;
        for (int i = 0; i < s_o.n && !gone; i++) gone = !on_screen(WindowManager::GetWindow(s_o.c[i].id));
        if (gone) offer_close();
    }
    if (anim) {
        float f, s, d;
        motion(f, s, d);
        s_o.g.step(f * 1.25f, s * 1.1f, d, dt);
        WMMotion::SpringStep(s_o.al, resp(s_o.closing ? 0.10f : 0.30f), 1.0f, dt);
    }
    if (!anim || s_o.g.rest()) s_o.g.settle();
    if (!anim || WMMotion::SpringRest(s_o.al, 0.004f)) WMMotion::SpringSet(s_o.al, s_o.al.t);
    const Box b = s_o.g.box();
    if (s_o.closing && s_o.al.x <= 0.0f && same(b, s_o.seam)) {
        offer_end();
        return;
    }
    if (!same(b, s_o.drawn) || s_o.al.x != s_o.al.t) { mark(s_o.drawn); mark(b); }
    s_o.drawn = b;
    for (int i = 0; i < s_o.n; i++) {
        Card& k = s_o.c[i];
        const float was = k.up.x;
        k.up.t = i == s_o.hot ? 1.0f : 0.0f;
        if (anim) WMMotion::SpringStep(k.up, resp(0.20f), 0.82f, dt);
        if (!anim || WMMotion::SpringRest(k.up, 0.004f)) WMMotion::SpringSet(k.up, k.up.t);
        if (k.up.x != was) mark(card_reach(k));
    }
}

bool offer_moving() {
    if (s_o.want >= 0) return true;
    if (!s_o.on) return false;
    if (!s_o.g.rest() || s_o.al.x != s_o.al.t || s_o.closing) return true;
    for (int i = 0; i < s_o.n; i++) if (s_o.c[i].up.x != (i == s_o.hot ? 1.0f : 0.0f)) return true;
    return false;
}

bool line_theme() {   // themes that draw their things with a line around them
    return Theme::Active() && (Theme::Cur().depth == Theme::Depth::Hard || Theme::Cur().depth == Theme::Depth::Outline ||
                               Theme::Cur().depth == Theme::Depth::Hairline);
}

void surface(const Box& b, int r, int alpha) {   // the material of the menus
    const int w = b.x1 - b.x0, h = b.y1 - b.y0;
    if (Theme::Active() && h > 24) { ThemeShell::Surface(b.x0, b.y0, w, h, alpha); return; }
    const MDraw::Palette& p = MDraw::Pal();
    WMMotion::SoftShadow((float)b.x0, (float)b.y0, (float)w, (float)h, (float)r, h > 24 ? 20.0f : 6.0f, h > 24 ? 8.0f : 2.0f,
                         (p.dark ? 120 : 64) * alpha / 255, false);
    MDraw::RoundRect(b.x0, b.y0, w, h, r, p.panel, p.panel2, (h > 24 ? 240 : 225) * alpha / 255);
    MDraw::RoundOutline(b.x0, b.y0, w, h, r, p.line, (line_theme() ? 220 : p.dark ? 40 : 26) * alpha / 255);
}

void paint_strip() {
    if (s_in.x <= 0.004f || empty(s_strip)) return;
    Strip st;
    if (!strip_of(s_sa, st)) return;
    const Box b = strip_box(st);
    const int h = b.y1 - b.y0;
    const float o = clamp01(s_open.x);
    const int alpha = (int)(255.0f * clamp01(s_in.x));
    const bool th = Theme::Active();
    const int rmax = th ? Theme::Cur().r_pop : 14;
    surface(b, imin(h / 2, rmax), alpha);
    const uint32_t ink = MDraw::Pal().text, acc = KSS::Sheet::LiveAccent();
    if (o < 0.5f) {   // the grip line on the handle
        const int a = (int)((1.0f - o * 2.0f) * 110.0f) * alpha / 255;
        const int cx = (b.x0 + b.x1) / 2;
        MDraw::RoundRect(cx - 18, b.y0 + h / 2 - 1, 36, 2, 1, ink, a);
    }
    const float t = smooth(0.45f, 1.0f, o);
    if (t <= 0.0f) return;
    const int ta = (int)(t * (float)alpha);
    const float kx = (float)(b.x1 - b.x0) / (float)st.w, ky = (float)(b.y1 - b.y0) / (float)st.h;   // the tiles open with it
    const float cx = (float)(b.x0 + b.x1) * 0.5f, cy = (float)b.y0 + (float)(b.y1 - b.y0) * 0.5f;
    const float ox = (float)st.w * 0.5f, oy = (float)st.h * 0.5f;
    auto put = [&](const Box& c) {
        return Box{ iround(cx + ((float)c.x0 - ox) * kx), iround(cy + ((float)c.y0 - oy) * ky),
                    iround(cx + ((float)c.x1 - ox) * kx), iround(cy + ((float)c.y1 - oy) * ky) };
    };
    const int cr = th ? imin(Theme::Cur().r_ctl, 6) : 5;
    const bool lined = line_theme();
    for (int i = 0; i < st.n; i++)
        for (int c = 0; c < LAYOUTS[st.id[i]].n; c++) {
            const Box q = put(cell_box(st, i, c));
            const int a = i == s_tile ? 58 : 34;
            MDraw::RoundRect(q.x0, q.y0, q.x1 - q.x0, q.y1 - q.y0, cr, ink, a * ta / 255);
            if (lined) MDraw::RoundOutline(q.x0, q.y0, q.x1 - q.x0, q.y1 - q.y0, cr, ink, 130 * ta / 255);
        }
    if (s_hl_a.x > 0.004f) {
        const Box q = put(s_hl.box());
        MDraw::RoundRect(q.x0, q.y0, q.x1 - q.x0, q.y1 - q.y0, cr, acc, (int)(clamp01(s_hl_a.x) * (float)ta));
    }
}

void fit_text(const char* s, float px, int maxw, char* out, int cap) {
    int n = 0;
    while (s[n] && n < cap - 4) { out[n] = s[n]; n++; }
    out[n] = 0;
    while (n > 1 && FontTTF::MeasureText(px, out, false) > maxw) {
        n--;
        out[n] = '.'; out[n + 1] = '.'; out[n + 2] = 0;
    }
}

void paint_offer() {
    if (!s_o.on) return;
    const Window* host = WindowManager::GetWindow(s_o.host);
    Look k = look_of(host);
    const Box b = s_o.g.box();
    // the cards are read on it, so it is denser than the glass of a drag
    if (!Theme::Active()) k.fill = MDraw::Pal().panel;
    else if (Theme::Cur().depth != Theme::Depth::Outline && Theme::Cur().icons != Theme::Icons::Stamp) k.fill = Theme::Opaque(Theme::C().panel);
    else k.fill = Theme::Opaque(Theme::C().bg);
    paint_glass(b, k, 220);
    const uint32_t ink = MDraw::Pal().text;
    for (int i = 0; i < s_o.n; i++) {
        const Card& c = s_o.c[i];
        if (!c.px || b.x0 > c.b.x0 - 6 || b.x1 < c.b.x1 + 6 || b.y0 > c.b.y0 - 6 || b.y1 < c.b.y1 + 6) continue;
        const float t = smooth(0.15f + 0.07f * (float)i, 0.62f + 0.07f * (float)i, s_o.al.x);
        if (t <= 0.0f) continue;
        const float sc = 0.94f + 0.06f * t + 0.035f * c.up.x;
        const float w = (float)c.w * sc, h = (float)c.h * sc;
        const float x = (float)(c.b.x0 + c.b.x1) * 0.5f - w * 0.5f, y = (float)(c.b.y0 + c.b.y1) * 0.5f - h * 0.5f;
        if (!Theme::Active() || Theme::Cur().depth == Theme::Depth::Soft || Theme::Cur().depth == Theme::Depth::Wide)
            WMMotion::SoftShadow(x, y, w, h, 6.0f, 10.0f + 3.0f * c.up.x, 3.0f, (int)((60.0f + 50.0f * clamp01(c.up.x)) * t), true);
        const WMMotion::Snapshot sn = { c.px, c.w, c.h };
        WMMotion::BlitSmooth(sn, x, y, w, h, (int)(t * 256.0f));
        if (c.up.x > 0.02f)
            for (int q = 0; q < 2; q++)
                MDraw::RoundOutline(iround(x) - 3 + q, iround(y) - 3 + q, iround(w) + 6 - 2 * q, iround(h) + 6 - 2 * q, 7 - q,
                                    KSS::Sheet::LiveAccent(), (int)(230.0f * clamp01(c.up.x) * t));
        const Window* cwn = WindowManager::GetWindow(c.id);
        if (cwn) {
            char s[64];
            fit_text(cwn->title, 13.0f, imax(c.b.x1 - c.b.x0, 80), s, 64);
            const int tw = FontTTF::MeasureText(13.0f, s, false);
            FontTTF::DrawText((c.b.x0 + c.b.x1 - tw) / 2, c.b.y1 + 11, 13.0f, s, MDraw::Mix(k.fill, ink, (int)(t * 255.0f)));
        }
    }
}

void paint_lift(Window* win) {
    const float k = clamp01(s_lift.x);
    if (k <= 0.004f || s_ph != HELD || win->fx_mode != WM_FX_NONE) return;   // a moving window has its own
    if (Theme::Active()) { ThemeWin::Lift(win, k); return; }
    const float x = (float)win->x, y = (float)win->y, w = (float)win->w, h = (float)win->h;
    WMMotion::SoftShadow(x, y, w, h, (float)WM_CORNER_RADIUS + 6.0f, 38.0f, 4.0f + 12.0f * k, (int)(110.0f * k), true);
    WMMotion::SoftShadow(x, y, w, h, (float)WM_CORNER_RADIUS, 5.0f, 2.0f, (int)(80.0f * k), true);
}

void paint_old() {   // kurono.wm.snapanim=0
    if (s_zone < 0) return;
    const Box b = s_g.box();
    const uint32_t acc = KSS::Sheet::LiveAccent();
    MDraw::RoundRect(b.x0 + 1, b.y0 + 1, b.x1 - b.x0 - 2, b.y1 - b.y0 - 2, 14, acc, acc, 46);
    MDraw::RoundOutline(b.x0 + 1, b.y0 + 1, b.x1 - b.x0 - 2, b.y1 - b.y0 - 2, 14, acc, 165);
}

}  // namespace

// the lines of a glass edge that lie inside clip, and its corners, moved along by (dx, dy)
static void mark_edges(const Box& g, const Box& clip, int r, int dx, int dy) {
    const int t = 4;
    const Box part[8] = { { g.x0, g.y0, g.x1, g.y0 + t }, { g.x0, g.y1 - t, g.x1, g.y1 },
                          { g.x0, g.y0, g.x0 + t, g.y1 }, { g.x1 - t, g.y0, g.x1, g.y1 },
                          { g.x0, g.y0, g.x0 + r, g.y0 + r }, { g.x1 - r, g.y0, g.x1, g.y0 + r },
                          { g.x0, g.y1 - r, g.x0 + r, g.y1 }, { g.x1 - r, g.y1 - r, g.x1, g.y1 } };
    for (const Box& b : part)
        mark(imax(b.x0, clip.x0) + dx, imax(b.y0, clip.y0) + dy, imin(b.x1, clip.x1) + dx, imin(b.y1, clip.y1) + dy);
}

namespace SnapAssist {

// the window in hand was moved as a block of pixels, and what lay over it went along: the strip and
// the faint edge are painted again where they came to and where they belong
void Moved(int ox, int oy, int w, int h, int dx, int dy) {
    if (!FrameCost::g_snap_anim) return;
    const Box o = { ox, oy, ox + w, oy + h };
    if (meets(s_strip_was, o.x0, o.y0, o.x1, o.y1))
        mark(imax(s_strip_was.x0, o.x0) + dx, imax(s_strip_was.y0, o.y0) + dy, imin(s_strip_was.x1, o.x1) + dx, imin(s_strip_was.y1, o.y1) + dy);
    if (meets(s_strip, ox + dx, oy + dy, ox + dx + w, oy + dy + h)) mark(s_strip);
    if (s_ph == IDLE || (empty(s_ghost) && empty(s_ghost_was))) return;
    const Window* win = WindowManager::GetWindow(s_win);
    const int t = win ? imax(look_of(win).r, 3) + 1 : 32;
    if (!empty(s_ghost_was)) mark_edges(s_glass_was, s_ghost_was, t, dx, dy);
    if (!empty(s_ghost)) mark_edges(s_drawn, s_ghost, t, 0, 0);
}

bool HoldsCopy() { return (!FrameCost::g_snap_anim && s_zone >= 0) || s_o.on; }

void Drag(Window* win, int mx, int my) {
    if (!win || !win->resizable) { Cancel(); return; }
    if (s_ph != HELD || s_win != win->id) {
        if (s_ph != IDLE && s_win != win->id) clear_glass();
        DropOffer();
        s_ph = HELD;
        s_win = win->id;
        s_was_moving = false;
        s_from_x = mx; s_from_y = my;
        s_away = false;
        WMMotion::SpringSet(s_lift, 0.0f);
    }
    s_mx = mx; s_my = my;
    aim(win);
}

int Release(Window* win, int mx, int my, Area* area) {
    if (s_ph != HELD || !win || s_win != win->id) return -1;
    s_mx = mx; s_my = my;
    aim(win);
    if (s_zone >= 0) *area = s_area;
    return s_zone;
}

void Land(Window* win) {
    if (s_ph != HELD || !win) return;
    if (!FrameCost::g_snap_anim) { clear_glass(); return; }
    s_ph = LANDING;
    mark_lift(s_lift_box);
    s_lift_box = Box{ 0, 0, 0, 0 };
    WMMotion::SpringSet(s_lift, 0.0f);
    s_g.to(win_box(win));
    Graphics::MarkUIDirty();
}

void Cancel() {
    if (s_ph == IDLE || s_ph == LANDING) return;
    Window* w = WindowManager::GetWindow(s_win);
    if (!w || !FrameCost::g_snap_anim) { clear_glass(); return; }
    if (s_ph == HELD) {
        s_ph = LEAVING;
        s_zone = -1;
        attach(w, 0);
        mark_lift(s_lift_box);
        s_lift_box = Box{ 0, 0, 0, 0 };
        WMMotion::SpringSet(s_lift, 0.0f);
        Graphics::MarkUIDirty();
    }
}

void Frame() {
    s_strip_was = s_strip;
    s_offer_was = s_o.drawn;
    s_ghost_was = s_ghost;
    s_glass_was = s_drawn;
    if (s_ph == IDLE && empty(s_strip) && !s_o.on && s_o.want < 0) return;
    const bool anim = FrameCost::g_snap_anim && WindowManager::MotionOn();
    const unsigned long long now = FramePacer::NowNs() / 1000ull;
    float dt = s_us ? (float)(now - s_us) / 1000000.0f : 0.0f;
    // the first frame of a motion shows it already begun, however long nothing was drawn
    if (!s_was_moving || dt > 0.05f) dt = s_was_moving ? 0.05f : 0.008f;
    s_us = now;

    Window* w = s_ph == IDLE ? nullptr : WindowManager::GetWindow(s_win);
    if (s_ph != IDLE && !w) clear_glass();
    if (s_ph == HELD) aim(w);          // the pointer may rest while its time at the edge runs
    if (s_ph != IDLE) {
        float f, sl, d;
        motion(f, sl, d);
        if (s_ph == LANDING) { f = sl = resp(0.42f); d = 0.86f; }   // the window's own spring
        if (anim) {
            s_g.step(f, sl, d, dt);
            WMMotion::SpringStep(s_lift, resp(0.16f), 1.0f, dt);
        }
        if (!anim || s_g.rest()) s_g.settle();
        if (!anim || WMMotion::SpringRest(s_lift, 0.004f)) WMMotion::SpringSet(s_lift, s_lift.t);
        const int rim = rim_of(look_of(w));
        if (s_ph == LANDING && w->fx_mode == WM_FX_NONE) {
            // the window stands on it: what is left is behind its corners
            const Box wb = win_box(w);
            const bool hid = s_drawn.x0 >= wb.x0 && s_drawn.y0 >= wb.y0 && s_drawn.x1 <= wb.x1 && s_drawn.y1 <= wb.y1;
            if (hid) {
                const int r = rim + 2;
                mark(w->x, w->y, w->x + r, w->y + r); mark(w->x + w->w - r, w->y, w->x + w->w, w->y + r);
                mark(w->x, w->y + w->h - r, w->x + r, w->y + w->h); mark(w->x + w->w - r, w->y + w->h - r, w->x + w->w, w->y + w->h);
                s_drawn = Box{ 0, 0, 0, 0 };
            }
            const int host = s_win;
            clear_glass();
            offer_begin(host, s_layout, s_area);
        } else if (s_ph == LEAVING && s_att && s_g.rest() && behind(w)) {
            clear_glass();
        } else {
            const Box b = behind(w) ? Box{ 0, 0, 0, 0 } : glass_box(w);
            const Box sg = empty(b) || s_att || !FrameCost::g_snap_anim ? Box{ 0, 0, 0, 0 } : sign_box(b);
            mark_change(s_drawn, b, rim);
            if (!same(sg, s_sign)) { mark(s_sign); mark(sg); }
            s_drawn = b;
            s_sign = sg;
            const int lp = (int)(clamp01(s_lift.x) * 255.0f);
            const Box lb = lp && s_ph == HELD ? Box{ w->x, w->y, w->x + w->w, w->y + w->h } : Box{ 0, 0, 0, 0 };
            if (lp != s_lift_px || !same(lb, s_lift_box)) { mark_lift(s_lift_box); mark_lift(lb); }
            s_lift_box = lb;
            s_lift_px = lp;
        }
    }
    // a window that covers more than half of the preview would hide it: only then its rim is
    // drawn over the window, thin
    s_ghost = Box{ 0, 0, 0, 0 };
    if (s_ph == HELD && !s_att && !empty(s_drawn) && FrameCost::g_snap_anim) {
        const Box o = win_box(w);
        const Box in = { imax(o.x0, s_drawn.x0), imax(o.y0, s_drawn.y0), imin(o.x1, s_drawn.x1), imin(o.y1, s_drawn.y1) };
        const long long all = (long long)(s_drawn.x1 - s_drawn.x0) * (s_drawn.y1 - s_drawn.y0);
        if (!empty(in) && 2ll * (in.x1 - in.x0) * (in.y1 - in.y0) > all) s_ghost = in;
    }
    if (!empty(s_ghost) != !empty(s_ghost_was)) mark(empty(s_ghost) ? s_ghost_was : s_ghost);
    step_strip(dt, anim);
    step_offer(dt, anim);
    s_was_moving = Moving();
    if (s_was_moving) Graphics::MarkUIDirty();
}

bool Moving() {
    if (offer_moving()) return true;
    if (s_ph == LANDING || s_ph == LEAVING) return true;
    if (s_ph == HELD && (!s_g.rest() || s_lift.x != s_lift.t)) return true;
    if (empty(s_strip) && s_in.t <= 0.0f) return false;
    return s_in.x != s_in.t || s_open.x != s_open.t || s_hl_a.x != s_hl_a.t || !s_hl.rest();
}

bool Live() { return s_ph != IDLE ? !empty(s_drawn) || !empty(s_strip) || s_lift_px : !empty(s_strip) || s_o.on || s_o.want >= 0; }

bool Over(int x0, int y0, int x1, int y1) {
    if (!FrameCost::g_snap_anim) return s_zone >= 0;
    return meets(s_strip, x0, y0, x1, y1) || meets(s_strip_was, x0, y0, x1, y1) ||
           meets(s_ghost, x0, y0, x1, y1) || meets(s_ghost_was, x0, y0, x1, y1) ||
           meets(s_o.drawn, x0, y0, x1, y1) || meets(s_offer_was, x0, y0, x1, y1);
}

bool Under(int win_id) { return s_ph != IDLE && win_id == s_win && FrameCost::g_snap_anim && (!empty(s_drawn) || s_lift_px || s_o.picked); }

void PaintUnder(Window* win) {
    if (s_o.picked) paint_offer();
    if (!empty(s_drawn)) {
        const Look k = look_of(win);
        paint_glass(s_drawn, k, k.fill_a);
        if (!empty(s_sign)) {
            const int w = s_sign.x1 - s_sign.x0, h = s_sign.y1 - s_sign.y0;
            MDraw::RoundRect(s_sign.x0, s_sign.y0, w, h, imin(w, h) / 2, k.mark, 255);
        }
    }
    paint_lift(win);
}

void PaintOver() {
    if (!FrameCost::g_snap_anim) { if (s_ph == HELD) paint_old(); return; }
    if (!empty(s_ghost)) {
        const Window* w = WindowManager::GetWindow(s_win);
        Look k = look_of(w);
        k.edge_a = k.edge_a * 45 / 100;
        k.inner_a = 0; k.inset = 0;
        k.border = imin(k.border, 2);
        MDraw::Within in(s_ghost.x0, s_ghost.y0, s_ghost.x1 - s_ghost.x0, s_ghost.y1 - s_ghost.y0);
        paint_glass(s_drawn, k, 0);
    }
    if (!s_o.picked) paint_offer();
    paint_strip();
}

void DropOffer() { offer_close(); }

bool Takes(int px, int py) {
    if (!s_o.on || s_o.closing || s_o.picked) return false;
    const Box b = s_o.g.box();
    return px >= b.x0 && px < b.x1 && py >= b.y0 && py < b.y1;
}

bool HandleInput(int mx, int my, bool down, bool clicked, char key) {
    static bool held = false;          // the press that was taken goes on until its release
    if (held) { if (!down) held = false; return true; }
    if (!s_o.on || s_o.closing || s_o.picked) return false;
    if (key == 27) { offer_close(); return true; }
    if (key) { offer_close(); return false; }
    const Box b = s_o.g.box();
    const bool in = mx >= b.x0 && mx < b.x1 && my >= b.y0 && my < b.y1;
    int hot = -1;
    for (int i = 0; i < s_o.n && in; i++) {
        const Box& c = s_o.c[i].b;
        if (mx >= c.x0 - 6 && mx < c.x1 + 6 && my >= c.y0 - 6 && my < c.y1 + 26) hot = i;
    }
    if (hot != s_o.hot) { s_o.hot = hot; Graphics::MarkUIDirty(); }
    if (clicked) {
        if (!in || hot < 0) { offer_close(); if (!in) return false; held = down; return true; }
        const Card& c = s_o.c[hot];
        const Area a = s_o.area;
        held = down;
        // the card itself grows into the window, and the glass it lay on waits below
        if (!WindowManager::SnapInto(c.id, s_o.zone, a.x, a.y, a.w, a.h, c.b.x0, c.b.y0, c.b.x1 - c.b.x0, c.b.y1 - c.b.y0)) {
            offer_close();
            return true;
        }
        clear_glass();
        s_ph = LANDING;
        s_win = c.id;
        s_area = a;
        s_layout = s_o.layout;
        s_o.picked = true;
        s_o.al.t = 0.0f;
        s_o.hot = -1;
        KernelHeap::Free(s_o.c[hot].px);
        s_o.c[hot].px = nullptr;
        Graphics::MarkUIDirty();
        return true;
    }
    return in;
}

}
