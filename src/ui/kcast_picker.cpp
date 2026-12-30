//  see kcast_picker.h. the windows are pulled off the desktop one layer after another, the focused one first and
//  the desktop itself last, each from its real place. the chosen one stands large, the others wait small and dark,
//  all of them float. share: a gold seam runs from the button around the window and turns red. then everything is
//  pulled home in reverse, so the pile lies as it did.
#include "kcast_picker.h"
#include "kcast_proto.h"
#include "modern_draw.h"
#include "wm_motion.h"
#include "kss.h"
#include "theme.h"
#include "theme_shell.h"
#include "theme_window.h"
#include "workspaces.h"
#include "font.h"
#include "../drivers/graphics.h"
#include "../drivers/keyboard.h"
#include "../drivers/timer.h"
#include "../drivers/outputs.h"
#include "../drivers/serial.h"
#include "../system/kos.h"
#include "window_manager.h"
#include "app_icons.h"

namespace {
using namespace KCastPicker;

const uint32_t SEAM_MS = 1250, HOME_MS = 1050, LAYER_MS = 170, BACK_MS = 100, GRACE_MS = 600, TIMEOUT_MS = 120000;

Request   s_rq;
PictureFn s_pic = nullptr;
AnswerFn  s_answer = nullptr;
void*     s_ctx = nullptr;
volatile bool s_open = false, s_closing = false;
bool      s_answered = false, s_cursor = true, s_touched = false, s_down_prev = false;
uint32_t  s_t0 = 0, s_tc = 0, s_last = 0, s_click_ms = 0;
int       s_sel = 0, s_hover = -1, s_press = -1, s_scroll = 0, s_click_on = -1;
int       s_mx = 0, s_my = 0;

// a tile is held by its four edges. the edge that leads is quick, the others follow: it looks pulled
struct Tile { WMMotion::Spring1 e[4], lit, hot; uint32_t go, back; int layer; float dx, dy; bool set, homing; };
Tile s_tile[MAX_SOURCES];
enum Phase { PH_FULL, PH_BARE, PH_LIVE, PH_SEAM, PH_HOME };
Phase s_phase = PH_LIVE;
uint32_t s_ts = 0;                       // when the seam started
int s_layers = 0, s_prep = 0;
WMMotion::Snapshot s_full = { nullptr, 0, 0 }, s_bare = { nullptr, 0, 0 }, s_back = { nullptr, 0, 0 };
// the windows' own pictures, taken one per frame before anything moves, the chosen one kept fresh
struct Own { unsigned int* px; int w, h; unsigned int gen; };
Own s_own[MAX_SOURCES];
int s_own_next = 0; uint32_t s_own_ms = 0;
void drop_own(Own& o) { if (o.px) { WMMotion::Snapshot s; s.px = o.px; s.w = o.w; s.h = o.h; WMMotion::Release(s); } o = { nullptr, 0, 0, 0 }; }
uint32_t* s_small = nullptr; int s_smw = 0, s_smh = 0, s_back_row = 0;
// small things that move too: bar height, switch knob, and hover / press of both buttons
struct Bits { WMMotion::Spring1 bar, knob, no, yes, no_p, yes_p; bool set; };
Bits s_bits;

// every colour, corner and spring comes from the theme in use; the plain values are the look without a theme
struct Look {
    uint32_t back, card, card2, text, text2, text3, line, accent, ink, wash;
    int back_a, r_win, r_ctl, stagger;
    Theme::SpringP glide, pop, snap;
    bool light;
};
Look look() {
    Look k;
    if (Theme::Active()) {
        const Theme::Def& d = Theme::Cur(); const Theme::Colors& c = Theme::C();
        k.light = !Theme::Dark();
        k.back = Theme::Opaque(c.bg); k.card = Theme::Opaque(c.card); k.card2 = Theme::Opaque(c.hover);
        k.text = Theme::Opaque(c.text); k.text2 = Theme::Opaque(c.text2); k.text3 = Theme::Opaque(c.text3);
        k.line = Theme::Opaque(c.line); k.accent = Theme::Opaque(c.accent); k.ink = Theme::Opaque(c.accentInk);
        k.r_win = d.r_win; k.r_ctl = d.r_ctl; k.stagger = d.stagger_ms;
        k.glide = d.glide; k.pop = d.pop; k.snap = d.snap;
    } else {
        k.light = false;
        k.back = 0xFF0B1012; k.card = 0xFF1B2023; k.card2 = 0xFF2A3135; k.text = 0xFFEEF2F2; k.text2 = 0xFFA5B0B2; k.text3 = 0xFF8E999B;
        k.line = 0xFFFFFFFF; k.accent = KSS::Sheet::LiveAccent(); k.ink = 0xFF0B0F10;
        k.r_win = 10; k.r_ctl = 17; k.stagger = 24;
        k.glide = { 0.34f, 0.88f }; k.pop = { 0.28f, 0.72f }; k.snap = { 0.18f, 1.0f };
    }
    k.wash = k.back; k.back_a = k.light ? 190 : 206;
    return k;
}
Look s_look;

const int QMAX = 16;
volatile int s_q[QMAX];
volatile int s_qh = 0, s_qt = 0;

// what the pointer can be on, besides a tile (0..n-1)
enum { ON_NONE = -1, ON_SWITCH = 1000, ON_NO, ON_YES };

struct RectI { int x, y, w, h; bool has(int px, int py) const { return px >= x && px < x + w && py >= y && py < y + h; } };
struct Lay {
    int sw, sh; float u;                 // u: size of one design pixel (the design is 1280 x 800)
    RectI bar, sw_, no, yes;
    int px(float d) const { return (int)(d * u + 0.5f); }
};

void screen_size(int* w, int* h) {
    *w = Graphics::GetWidth(); *h = Graphics::GetHeight();
    if (Outputs::Multi()) {
        const Output* o = Outputs::Get(0);
        if (o && o->connected && o->w > 0 && o->h > 0) { *w = o->w; *h = o->h; }
    }
}

const char* yes_text() { return "Share"; }
const char* sees_text() {
    return s_rq.src[s_sel].kind == KCAST_SCREEN ? "sees everything on this screen" : "sees only this window";
}

void layout(Lay& L) {
    screen_size(&L.sw, &L.sh);
    float a = (float)L.sw / 1280.0f, b = (float)L.sh / 800.0f;
    L.u = a < b ? a : b;
    if (L.u < 0.75f) L.u = 0.75f;
    if (L.u > 2.4f) L.u = 2.4f;
    const int pad = L.px(14), gap = L.px(12), bh = L.px(34);
    int no_w = FontTTF::MeasureText(13.0f * L.u, "Don't share", true) + L.px(36);
    int yes_w = FontTTF::MeasureText(13.0f * L.u, yes_text(), true) + L.px(36);
    int w = pad + L.px(34) + gap + FontTTF::MeasureText(13.0f * L.u, s_rq.app, true) + L.px(8) +
            FontTTF::MeasureText(13.0f * L.u, "sees everything on this screen", false) + gap * 2;
    int sw_x = w;
    if (s_rq.cursor_choice) w += L.px(34) + L.px(9) + FontTTF::MeasureText(13.0f * L.u, "Mouse pointer", false) + gap * 2;
    int no_x = w; w += no_w + gap;
    int yes_x = w; w += yes_w + pad;
    L.bar = { (L.sw - w) / 2, L.sh - L.px(30) - L.px(62), w, L.px(62) };
    int cy = L.bar.y + L.bar.h / 2;
    L.sw_ = { L.bar.x + sw_x, cy - L.px(10), s_rq.cursor_choice ? L.px(34) : 0, L.px(20) };
    L.no  = { L.bar.x + no_x, cy - bh / 2, no_w, bh };
    L.yes = { L.bar.x + yes_x, cy - bh / 2, yes_w, bh };
}

void fit(int sw, int sh, int bw, int bh, int* w, int* h) {
    if (sw < 1) sw = 1;
    if (sh < 1) sh = 1;
    *w = bw; *h = (int)((long long)bw * sh / sw);
    if (*h > bh) { *h = bh; *w = (int)((long long)bh * sw / sh); }
    if (*w < 8) *w = 8;
    if (*h < 8) *h = 8;
}

// where tile i wants to be. the chosen one on the stage, the others in the left column in their own order:
// screens the full width, windows two in a row.
void place(const Lay& L, int i, RectI* out) {
    const int lx = (L.sw - L.px(1280)) / 2 + L.px(92), top = L.px(122), lw = L.px(330), gap = L.px(18), lab = L.px(30);
    const int bottom = L.bar.y - L.px(28);
    if (i == s_sel) {
        int bx = lx + L.px(378), bw = L.px(718), bh = bottom - top - lab, w, h;
        fit(s_rq.src[i].w, s_rq.src[i].h, bw, bh, &w, &h);
        *out = { bx + (bw - w) / 2, top, w, h };
        return;
    }
    int y = top - s_scroll, col = 0, row_h = 0;
    for (int k = 0; k < s_rq.n; k++) {
        if (k == s_sel) continue;
        bool wide = s_rq.src[k].kind == KCAST_SCREEN;
        int bw = wide ? lw : (lw - gap) / 2, w, h;
        fit(s_rq.src[k].w, s_rq.src[k].h, bw, wide ? L.px(206) : L.px(112), &w, &h);
        if (wide && col) { y += row_h + lab + gap / 2; col = 0; row_h = 0; }
        if (k == i) { *out = { lx + col * (bw + gap) + (bw - w) / 2, y, w, h }; return; }
        if (h > row_h) row_h = h;
        if (wide || ++col == 2) { y += row_h + lab + gap / 2; col = 0; row_h = 0; }
    }
    *out = { lx, y, 8, 8 };
}

int column_overflow(const Lay& L) {
    int save = s_scroll, low = 0; s_scroll = 0;
    for (int i = 0; i < s_rq.n; i++) if (i != s_sel) { RectI r; place(L, i, &r); if (r.y + r.h + L.px(30) > low) low = r.y + r.h + L.px(30); }
    s_scroll = save;
    int over = low - (L.bar.y - L.px(28));
    return over > 0 ? over : 0;
}

int hit(const Lay& L, int x, int y) {
    if (L.yes.has(x, y)) return ON_YES;
    if (L.no.has(x, y)) return ON_NO;
    if (s_rq.cursor_choice && x >= L.sw_.x - L.px(6) && x < L.no.x - L.px(24) && y >= L.bar.y && y < L.bar.y + L.bar.h) return ON_SWITCH;
    if (L.bar.has(x, y)) return ON_NONE;
    RectI r; place(L, s_sel, &r);
    if (r.has(x, y)) return s_sel;
    for (int i = 0; i < s_rq.n; i++) if (i != s_sel) { place(L, i, &r); r.h += L.px(26); if (r.has(x, y)) return i; }
    return ON_NONE;
}

// its own place on the desktop, as the tile's first and last position
void home(const Lay& L, int i, RectI* out) {
    const Source& s = s_rq.src[i];
    if (s.kind == KCAST_SCREEN) { *out = { 0, 0, L.sw, L.sh }; return; }
    if (s.on_desk) { *out = { s.x, s.y, s.w, s.h }; return; }
    place(L, i, out);
    int dx = out->w / 14, dy = out->h / 14;
    out->x += dx; out->y += dy; out->w -= 2 * dx; out->h -= 2 * dy;
}

void dirty() {
    Graphics::MarkDirty(0, 0, Graphics::GetWidth(), Graphics::GetHeight());
    Graphics::MarkUIDirty();
}

void go_home(uint32_t now) {
    s_phase = PH_HOME; s_closing = true; s_tc = now;
    if (!Workspaces::AnimationEnabled()) s_tc = now - HOME_MS;
    for (int i = 0; i < s_rq.n; i++) { s_tile[i].homing = true; s_tile[i].back = now + (uint32_t)(s_layers - 1 - s_tile[i].layer) * BACK_MS; }
}
void finish(bool ok, int why) {
    if (s_answered) return;
    s_answered = true;
    if (s_answer) s_answer(s_ctx, ok, why, ok ? s_rq.src[s_sel].kind : 0, ok ? s_rq.src[s_sel].id : 0, s_cursor && s_rq.cursor_choice);
    uint32_t now = Timer::GetRealMs();
    if (ok && Workspaces::AnimationEnabled()) { s_phase = PH_SEAM; s_ts = now; s_closing = true; }
    else go_home(now);
    dirty();
}

void choose(int i) {
    if (i < 0 || i >= s_rq.n || i == s_sel) return;
    s_sel = i; s_touched = true;
    Lay L; layout(L);
    int over = column_overflow(L);
    if (s_scroll > over) s_scroll = over;
    dirty();
}

void act(int on) {
    if (on == ON_YES) finish(true, 0);
    else if (on == ON_NO) finish(false, 1);
    else if (on == ON_SWITCH) { s_cursor = !s_cursor; dirty(); }
    else if (on >= 0 && on < s_rq.n) choose(on);
}

void do_key(int k) {
    if (!s_open || s_closing) return;
    if (k == (int)KEY_ESC) { finish(false, 1); return; }
    if (k == (int)KEY_LEFT || k == (int)KEY_UP || k == 0x1000) { s_touched = true; choose((s_sel + s_rq.n - 1) % s_rq.n); return; }
    if (k == (int)KEY_RIGHT || k == (int)KEY_DOWN || k == (int)KEY_TAB) { s_touched = true; choose((s_sel + 1) % s_rq.n); return; }
    // enter meant for the program that was in front must not share anything: only after a choice was made here
    if (k == (int)KEY_ENTER && s_touched) finish(true, 0);
}

// the words and the bar: in once the first layers are off, out as soon as it ends
float open_t(uint32_t now) {
    if (!Workspaces::AnimationEnabled()) return s_phase == PH_HOME ? 0.0f : 1.0f;
    float in = (float)(int32_t)(now - s_t0) / 1000.0f; in = (in - 0.55f) / 0.45f;
    in = in <= 0 ? 0 : in >= 1 ? 1 : in * in * (3 - 2 * in);
    if (s_phase != PH_HOME) return in;
    float out = 1.0f - (float)(now - s_tc) / 200.0f;
    return in * (out < 0 ? 0 : out);
}

uint32_t fade_col(uint32_t c, int fade) { return MDraw::Mix(s_look.back, c, fade); }

void text(int x, int y, float px, const char* s, uint32_t c, bool bold, int fade) {
    FontTTF::DrawText(x, y, px, s, fade_col(c, fade), bold);
}

int ThemeWin_radius() { return Theme::Active() ? ThemeWin::Radius() : 12; }
float ease(float a) { return a <= 0 ? 0.0f : a >= 1 ? 1.0f : a * a * (3.0f - 2.0f * a); }
struct Box { float x, y, w, h; };
Box box_of(int i) { const Tile& t = s_tile[i]; return { t.e[0].x + t.dx, t.e[1].x + t.dy, t.e[2].x - t.e[0].x, t.e[3].x - t.e[1].x }; }

void dot(float x, float y, float r, uint32_t c, int a) { MDraw::Circle((int)(x + 0.5f), (int)(y + 0.5f), (int)(r + 0.5f) < 1 ? 1 : (int)(r + 0.5f), c, a); }
// one half of the frame, 0 = bottom centre, 1 = top centre. side 1 right, -1 left
void edge_at(const Box& b, float r, float s, int side, float* x, float* y) {
    const float a = b.w / 2 - r, q = 1.5708f * r, v = b.h - 2 * r, all = 2 * a + 2 * q + v;
    float d = s * all, cx = b.x + b.w / 2, px, py;
    if (d < a) { px = d; py = b.h; }
    else if ((d -= a) < q) { float t = d / r; px = a + r * WMMotion::Sin(t); py = b.h - r + r * WMMotion::Cos(t); }
    else if ((d -= q) < v) { px = b.w / 2; py = b.h - r - d; }
    else if ((d -= v) < q) { float t = d / r; px = a + r * WMMotion::Cos(t); py = r - r * WMMotion::Sin(t); }
    else { d -= q; px = a - d; py = 0; }
    *x = cx + (float)side * px; *y = b.y + py;
}
void seam(const Lay& L, const Box& in, float ts, int fade) {
    const uint32_t gold = Theme::Active() ? Theme::Opaque(Theme::C().focus) : 0xFFECBE70, red = Theme::Active() ? Theme::Opaque(Theme::C().danger) : 0xFFFF6052;
    Box b = { in.x - 2 * L.u, in.y - 2 * L.u, in.w + 4 * L.u, in.h + 4 * L.u };
    float r = (float)L.px((float)s_look.r_win * 0.72f) + 2 * L.u;
    float turn = ease((ts - 1.0f) / 0.4f), k = (ts - 0.98f) / 0.11f, flash = WMMotion::Exp(-k * k);
    uint32_t c = MDraw::Mix(MDraw::Mix(gold, red, (int)(turn * 255)), 0xFFFFECC4, (int)(flash * 200));
    float wide = (1.3f + 1.1f * flash) * L.u;
    // from the button up to the window
    float p1 = ease(ts / 0.26f), p0 = ease((ts - 0.22f) / 0.3f);
    if (p0 < 1 && p1 > 0) {
        float bx = (float)(L.yes.x + L.yes.w / 2), by = (float)L.yes.y, tx = b.x + b.w / 2, ty = b.y + b.h;
        for (float u = p0; u < p1; u += 0.006f) {
            float sway = 18.0f * L.u * WMMotion::Sin(u * 9.0f) * (1 - u) * u * 2.0f;
            float x = bx + (tx - bx) * u + sway, y = by + (ty - by) * u;
            dot(x, y, 4.0f * L.u, c, 16 * fade / 255); dot(x, y, wide, c, 230 * fade / 255);
        }
    }
    float p = ease((ts - 0.22f) / 0.72f);
    if (p <= 0) return;
    if (p >= 1) {                                       // closed: plain outlines, cheap enough to stay
        int x = (int)(b.x + 0.5f), y = (int)(b.y + 0.5f), w = (int)(b.w + 0.5f), hh = (int)(b.h + 0.5f), n = L.px(5);
        for (int i = n; i >= 1; i--) MDraw::RoundOutline(x - i, y - i, w + 2 * i, hh + 2 * i, (int)r + i, c, (int)((20.0f + 60.0f * flash) * (float)(n + 1 - i) / n) * fade / 255);
        for (int i = 0; i < L.px(2); i++) MDraw::RoundOutline(x + i, y + i, w - 2 * i, hh - 2 * i, (int)r - i, c, fade);
        return;
    }
    float all = b.w + b.h, st = 1.6f * L.u / all;
    for (int side = -1; side <= 1; side += 2)
        for (float q = 0; q <= p; q += st) {
            float x, y; edge_at(b, r, q, side, &x, &y);
            dot(x, y, 4.0f * L.u, c, 14 * fade / 255); dot(x, y, wide, c, 230 * fade / 255);
        }
}

void draw_tile(const Lay& L, int i, int fade) {
    Tile& t = s_tile[i];
    const Source& s = s_rq.src[i];
    Box b = box_of(i);
    int x = (int)(b.x + 0.5f), y = (int)(b.y + 0.5f), w = (int)(b.w + 0.5f), h = (int)(b.h + 0.5f);
    if (w < 8 || h < 8 || y > L.sh || y + h < 0) return;
    int lit = (int)(t.lit.x * 256.0f); if (lit < 0) lit = 0; if (lit > 256) lit = 256;
    const uint32_t now = s_last;
    const float gone = (float)(int32_t)(now - t.go) / 1000.0f, back = t.homing ? (float)(int32_t)(now - t.back) / 1000.0f : -1.0f;
    const bool still = gone <= 0 || back > 0.95f;           // it lies on the desktop as part of it
    int r = L.px((float)s_look.r_win * 0.72f);
    if (s.kind == KCAST_SCREEN) {
        if (still) r = 0;
        else WMMotion::SoftShadow(b.x, b.y, b.w, b.h, (float)r, 22.0f * L.u, 9.0f * L.u, s_look.light ? 60 : 130, true);
        // the empty desktop turns into the picture of the whole screen on its way, and back
        float q = ease((gone - 0.05f) / 0.3f) * (back > 0 ? 1.0f - ease((back - 0.05f) / 0.25f) : 1.0f);
        if (s_bare.px && q < 1.0f) WMMotion::BlitSmooth(s_bare, b.x, b.y, b.w, b.h, 256);
        const WMMotion::Snapshot* f = &s_full; WMMotion::Snapshot live; const uint32_t* px = nullptr; int pw = 0, ph = 0; uint32_t gen = 0;
        if (s_pic && s_pic(s.kind, s.id, w, &px, &pw, &ph, &gen) && px) { live.px = (uint32_t*)px; live.w = pw; live.h = ph; f = &live; }
        if (f->px && q > 0.0f) WMMotion::BlitSmooth(*f, b.x, b.y, b.w, b.h, (int)(256 * q));
    } else {
        WMMotion::SoftShadow(b.x, b.y, b.w, b.h, (float)r, 22.0f * L.u, 9.0f * L.u, s_look.light ? 60 : 130, true);
        const uint32_t* px = nullptr; int pw = 0, ph = 0; uint32_t gen = 0;
        if (s_own[i].px) { px = s_own[i].px; pw = s_own[i].w; ph = s_own[i].h; r = ThemeWin_radius() * w / (pw > 0 ? pw : 1); }
        else if (s_pic && !s_pic(s.kind, s.id, w, &px, &pw, &ph, &gen)) px = nullptr;
        if (px && pw > 0 && ph > 0) {
            WMMotion::Snapshot sn; sn.px = (uint32_t*)px; sn.w = pw; sn.h = ph;
            WMMotion::BlitSmooth(sn, b.x, b.y, b.w, b.h, 256);
        } else {
            MDraw::RoundRect(x, y, w, h, r, s_look.card, s_look.card, 255);
            int is = (w < h ? w : h) / 3;
            if (s.icon >= 0 && is >= 14) MDraw::AppTile(s.icon, x + (w - is) / 2, y + (h - is) / 2, is);
        }
    }
    float hot = t.hot.x < 0 ? 0 : t.hot.x > 1 ? 1 : t.hot.x;
    float away = ease((gone - 0.35f) / 0.4f) * (back > 0 ? 1.0f - ease(back / 0.3f) : 1.0f);
    int dark = (int)((float)(256 - lit) * (104.0f - 66.0f * hot) * away / 256.0f);
    if (dark > 0) MDraw::RoundRect(x, y, w, h, r, s_look.wash, s_look.wash, dark);
    if (lit > 8 && s_phase == PH_LIVE)
        for (int k = 1; k <= L.px(3); k++) MDraw::RoundOutline(x - k, y - k, w + 2 * k, h + 2 * k, r + k, s_look.accent, lit > 255 ? 255 : lit);
    int la = (int)(255.0f * ease((gone - 0.55f) / 0.3f)) * fade / 255;
    if (la > 0) {
        int tw = FontTTF::MeasureText(12.5f * L.u, s.name, true);
        text(x + (w - tw) / 2, y + h + L.px(10), 12.5f * L.u, s.name, MDraw::Mix(s_look.text3, s_look.text, lit > 255 ? 255 : lit), true, la);
    }
}

int q8(float v) { return v <= 0 ? 0 : v >= 1 ? 255 : (int)(v * 255.0f); }
int ctl_r(const Lay& L, int h) { int r = L.px((float)s_look.r_ctl); return r > h / 2 ? h / 2 : r; }
void button(const Lay& L, RectI r, const char* s, uint32_t bg, uint32_t fg, float hot, float press, int fade) {
    bg = MDraw::Mix(bg, s_look.text, q8(hot) * 30 / 255);
    int in = (int)(press * 2.0f * L.u + 0.5f);          // gives a little under the finger
    r.x += in; r.y += in; r.w -= 2 * in; r.h -= 2 * in;
    MDraw::RoundRect(r.x, r.y, r.w, r.h, ctl_r(L, r.h), bg, bg, fade);
    int tw = FontTTF::MeasureText(13.0f * L.u, s, true);
    text(r.x + (r.w - tw) / 2, r.y + r.h / 2 - L.px(8), 13.0f * L.u, s, fg, true, fade);
}

void draw_bar(Lay L, int fade) {
    int drop = (int)(s_bits.bar.x + 0.5f);              // comes up from below the edge
    L.bar.y += drop; L.sw_.y += drop; L.no.y += drop; L.yes.y += drop;
    const RectI& b = L.bar;
    if (Theme::Active()) ThemeShell::Surface(b.x, b.y, b.w, b.h, fade);
    else {
        WMMotion::SoftShadow((float)b.x, (float)b.y, (float)b.w, (float)b.h, (float)(b.h / 2), 26.0f * L.u, 10.0f * L.u, 140 * fade / 255, true);
        MDraw::RoundRect(b.x, b.y, b.w, b.h, b.h / 2, s_look.card, s_look.card, 244 * fade / 255);
        MDraw::RoundOutline(b.x, b.y, b.w, b.h, b.h / 2, 0xFFFFFFFF, 24 * fade / 255);
    }
    int cy = b.y + b.h / 2, x = b.x + L.px(14), ty = cy - L.px(8);
    if (s_rq.app_icon >= 0) MDraw::AppTile(s_rq.app_icon, x, cy - L.px(17), L.px(34));
    x += L.px(34) + L.px(12);
    text(x, ty, 13.0f * L.u, s_rq.app, s_look.text, true, fade);
    x += FontTTF::MeasureText(13.0f * L.u, s_rq.app, true) + L.px(8);
    text(x, ty, 13.0f * L.u, sees_text(), s_look.text2, false, fade);
    const int la = (s_look.light ? 60 : 34) * fade / 255;
    if (s_rq.cursor_choice) {
        const RectI& t = L.sw_;
        uint32_t c = MDraw::Mix(s_look.card2, s_look.accent, q8(s_bits.knob.x));
        MDraw::RoundRect(t.x, t.y, t.w, t.h, ctl_r(L, t.h), c, c, fade);
        int k = t.h - L.px(4), lo = t.x + L.px(2) + k / 2, hi = t.x + t.w - L.px(2) - k / 2;
        MDraw::Circle(lo + (int)((float)(hi - lo) * s_bits.knob.x + 0.5f), t.y + t.h / 2, k / 2, 0xFFFFFFFF, fade);
        text(t.x + t.w + L.px(9), ty, 13.0f * L.u, "Mouse pointer", s_look.text, false, fade);
        MDraw::RoundRect(t.x - L.px(13), cy - L.px(13), 1, L.px(26), 0, s_look.text, s_look.text, la);
    }
    MDraw::RoundRect(L.no.x - L.px(13), cy - L.px(13), 1, L.px(26), 0, s_look.text, s_look.text, la);
    button(L, L.no, "Don't share", s_look.card2, s_look.text, s_bits.no.x, s_bits.no_p.x, fade);
    button(L, L.yes, yes_text(), s_look.accent, s_look.ink, s_bits.yes.x, s_bits.yes_p.x, fade);
}

bool toward(WMMotion::Spring1& sp, float to, const Theme::SpringP& p, float dt, float eps) {
    sp.t = to;
    if (!Workspaces::AnimationEnabled() || WMMotion::SpringRest(sp, eps)) { WMMotion::SpringSet(sp, to); return false; }
    WMMotion::SpringStep(sp, p.response, p.damping, dt);
    return true;
}

// steps every tile and the small parts towards their place. true while something still moves
bool step(const Lay& L, uint32_t now) {
    float dt = s_last ? (float)(now - s_last) / 1000.0f : 0.0f;
    if (dt > 0.05f) dt = 0.05f;
    s_last = now;
    bool moving = false;
    const bool anim = Workspaces::AnimationEnabled();
    for (int i = 0; i < s_rq.n; i++) {
        Tile& t = s_tile[i];
        RectI r; home(L, i, &r);
        if (!t.set) {
            const float e[4] = { (float)r.x, (float)r.y, (float)(r.x + r.w), (float)(r.y + r.h) };
            for (int k = 0; k < 4; k++) WMMotion::SpringSet(t.e[k], e[k]);
            WMMotion::SpringSet(t.lit, 0.0f); WMMotion::SpringSet(t.hot, 0.0f);
            t.go = s_t0 + (uint32_t)(t.layer * LAYER_MS); t.homing = false; t.dx = t.dy = 0; t.set = true;
        }
        const float gone = (float)(int32_t)(now - t.go) / 1000.0f;
        const bool to_home = t.homing && (int32_t)(now - t.back) >= 0;
        if (gone < 0 && !t.homing && anim) { moving = true; continue; }
        if (!to_home) place(L, i, &r);
        const float to[4] = { (float)r.x, (float)r.y, (float)(r.x + r.w), (float)(r.y + r.h) };
        const float dx = (to[0] + to[2]) - (t.e[0].x + t.e[2].x), dy = (to[1] + to[3]) - (t.e[1].x + t.e[3].x);
        for (int k = 0; k < 4; k++) {
            const float dd = (k & 1) ? dy : dx;
            const bool lead = (dd < 0) == (k < 2);
            // the theme's own glide, quicker in front and slower behind
            Theme::SpringP p = { s_look.glide.response * (lead ? 1.47f : 2.12f), lead ? 0.82f : 0.92f };
            moving |= toward(t.e[k], to[k], p, dt, 0.25f);
        }
        moving |= toward(t.lit, i == s_sel && !t.homing ? 1.0f : 0.0f, s_look.snap, dt, 0.004f);
        moving |= toward(t.hot, i == s_hover ? 1.0f : 0.0f, s_look.snap, dt, 0.004f);
        // floating: slow, each in its own time, never the pointer's target
        float calm = anim ? ease((gone - 0.9f) / 0.9f) : 0.0f, sec = (float)((now - s_t0) % 1000000u) / 1000.0f;
        if (t.homing) calm *= 1.0f - ease((float)(now - s_tc) / 250.0f);
        const float ph = (float)i * 1.9f, tau = 6.2832f;
        t.dy = calm * (i == s_sel ? 4.6f : 3.6f) * L.u * WMMotion::Sin(tau * sec / 3.6f + ph);
        t.dx = calm * 1.7f * L.u * WMMotion::Sin(tau * sec / 5.3f + ph * 1.7f);
    }
    if (!s_bits.set) {
        s_bits.set = true;
        WMMotion::SpringSet(s_bits.bar, (float)L.px(110)); WMMotion::SpringSet(s_bits.knob, s_cursor ? 1.0f : 0.0f);
        WMMotion::SpringSet(s_bits.no, 0); WMMotion::SpringSet(s_bits.yes, 0); WMMotion::SpringSet(s_bits.no_p, 0); WMMotion::SpringSet(s_bits.yes_p, 0);
    }
    moving |= toward(s_bits.bar, s_phase == PH_HOME || now - s_t0 < 620 ? (float)L.px(110) : 0.0f, s_look.pop, dt, 0.3f);
    moving |= toward(s_bits.knob, s_cursor ? 1.0f : 0.0f, s_look.pop, dt, 0.004f);
    moving |= toward(s_bits.no, s_hover == ON_NO ? 1.0f : 0.0f, s_look.snap, dt, 0.004f);
    moving |= toward(s_bits.yes, s_hover == ON_YES ? 1.0f : 0.0f, s_look.snap, dt, 0.004f);
    moving |= toward(s_bits.no_p, s_press == ON_NO ? 1.0f : 0.0f, s_look.snap, dt, 0.004f);
    moving |= toward(s_bits.yes_p, s_press == ON_YES ? 1.0f : 0.0f, s_look.snap, dt, 0.004f);
    return moving;
}
bool s_moving = false;

void free_shots() {
    for (int i = 0; i < MAX_SOURCES; i++) drop_own(s_own[i]);
    WMMotion::Release(s_full); WMMotion::Release(s_bare); WMMotion::Release(s_back);
    if (s_small) { WMMotion::BigFree(s_small); s_small = nullptr; }
}

// a very soft picture of the desktop for behind everything: averaged 16 to 1 here, spread out again a few rows per
// frame in backdrop(), long before the last layer is pulled away and it can be seen
void soften() {
    if (!s_bare.px) return;
    s_smw = s_bare.w / 16; s_smh = s_bare.h / 16;
    if (s_smw < 2 || s_smh < 2) return;
    s_small = (uint32_t*)WMMotion::BigAlloc((size_t)s_smw * s_smh * 4);
    if (!s_small) return;
    for (int y = 0; y < s_smh; y++)
        for (int x = 0; x < s_smw; x++) {
            uint32_t r = 0, g = 0, b = 0;
            for (int j = 0; j < 16; j += 4) for (int i = 0; i < 16; i += 4) {
                uint32_t p = s_bare.px[(size_t)(y * 16 + j) * s_bare.w + x * 16 + i]; r += (p >> 16) & 255; g += (p >> 8) & 255; b += p & 255;
            }
            s_small[(size_t)y * s_smw + x] = MDraw::Mix(0xFF000000u | (r / 16) << 16 | (g / 16) << 8 | (b / 16), s_look.back, s_look.light ? 120 : 138);
        }
    for (int round = 0; round < 3; round++)          // three soft passes each way
        for (int y = 0; y < s_smh; y++) for (int x = 0; x < s_smw; x++) {
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (int j = -1; j <= 1; j++) for (int i = -1; i <= 1; i++) {
                int yy = y + j, xx = x + i; if (yy < 0 || xx < 0 || yy >= s_smh || xx >= s_smw) continue;
                uint32_t p = s_small[(size_t)yy * s_smw + xx]; r += (p >> 16) & 255; g += (p >> 8) & 255; b += p & 255; n++;
            }
            s_small[(size_t)y * s_smw + x] = 0xFF000000u | (r / n) << 16 | (g / n) << 8 | (b / n);
        }
    s_back.px = (uint32_t*)WMMotion::BigAlloc((size_t)s_bare.w * s_bare.h * 4); s_back.w = s_bare.w; s_back.h = s_bare.h;
    s_back_row = 0;
}
void backdrop() {
    if (!s_back.px || !s_small) { Graphics::FillRect(0, 0, Graphics::GetWidth(), Graphics::GetHeight(), s_look.back); return; }
    int upto = s_back_row + s_back.h / 40 + 1; if (upto > s_back.h) upto = s_back.h;
    for (; s_back_row < upto; s_back_row++) {
        int fy = (s_back_row * 256 + 128) / 16 - 128; if (fy < 0) fy = 0;
        int y0 = fy >> 8, y1 = y0 + 1, v = fy & 255; if (y0 >= s_smh) y0 = s_smh - 1; if (y1 >= s_smh) y1 = s_smh - 1;
        const uint32_t* a = s_small + (size_t)y0 * s_smw; const uint32_t* c = s_small + (size_t)y1 * s_smw;
        uint32_t* o = s_back.px + (size_t)s_back_row * s_back.w;
        for (int x = 0; x < s_back.w; x++) {
            int fx = (x * 256 + 128) / 16 - 128; if (fx < 0) fx = 0;
            int x0 = fx >> 8, x1 = x0 + 1, u = fx & 255; if (x0 >= s_smw) x0 = s_smw - 1; if (x1 >= s_smw) x1 = s_smw - 1;
            uint32_t p = 0xFF000000u;
            for (int sh = 0; sh <= 16; sh += 8) {
                int m = ((a[x0] >> sh) & 255) * (256 - u) + ((a[x1] >> sh) & 255) * u, n = ((c[x0] >> sh) & 255) * (256 - u) + ((c[x1] >> sh) & 255) * u;
                int e = (int)((((uint32_t)(x * 7 + s_back_row * 13)) & 7) << 12);       // a grain, so slow gradients show no steps
                p |= (uint32_t)((m * (256 - v) + n * v + e) >> 16) << sh;
            }
            o[x] = p;
        }
    }
    // rows not made yet are still under the desktop, which leaves last
    if (s_back_row > 0) WMMotion::Blit(s_back, 0, 0, s_back.w, s_back_row, 0, 0, s_back.w, s_back_row, 255);
    if (s_back_row < s_back.h) Graphics::FillRect(0, s_back_row, s_back.w, s_back.h - s_back_row, s_look.back);
}

}  // namespace

namespace KCastPicker {

bool Open(const Request& r, PictureFn pic, AnswerFn answer, void* ctx) {
    if (s_open || r.n <= 0) return false;
    s_rq = r;
    if (s_rq.n > MAX_SOURCES) s_rq.n = MAX_SOURCES;
    s_pic = pic; s_answer = answer; s_ctx = ctx;
    s_sel = 0;
    for (int i = 0; i < s_rq.n; i++) if (s_rq.src[i].kind == KCAST_WINDOW) { s_sel = i; break; }   // less is shown by default
    s_answered = false; s_cursor = true; s_touched = false; s_closing = false;
    s_hover = ON_NONE; s_press = ON_NONE; s_click_on = ON_NONE; s_scroll = 0;
    s_down_prev = true;                    // a button that is still held is not ours
    s_qh = s_qt = 0; s_last = 0; s_ts = 0;
    for (int i = 0; i < MAX_SOURCES; i++) s_tile[i].set = false;
    s_bits.set = false; s_look = look();
    // layers: the windows in the order they lie on each other, then what is not on the desktop, the screens last
    s_layers = 0;
    for (int pass = 0; pass < 3; pass++)
        for (int i = 0; i < s_rq.n; i++) {
            const Source& c = s_rq.src[i];
            int p = c.kind == KCAST_SCREEN ? 2 : c.on_desk ? 0 : 1;
            if (p == pass) s_tile[i].layer = s_layers < 9 ? s_layers++ : 9;
        }
    if (s_layers < 1) s_layers = 1;
    s_own_next = 0; s_own_ms = 0;
    s_phase = PH_FULL; s_prep = 0; s_back_row = 0;
    s_t0 = Timer::GetRealMs();
    s_open = true;
    dirty();
    return true;
}

void SourceGone(int kind, int id) {
    if (!s_open) return;
    for (int i = 0; i < s_rq.n; i++) {
        if (s_rq.src[i].kind != kind || s_rq.src[i].id != id) continue;
        for (int k = i; k + 1 < s_rq.n; k++) { s_rq.src[k] = s_rq.src[k + 1]; s_tile[k] = s_tile[k + 1]; Own o = s_own[k]; s_own[k] = s_own[k + 1]; s_own[k + 1] = o; }
        s_rq.n--; drop_own(s_own[s_rq.n]);
        if (s_rq.n <= 0) { finish(false, 2); return; }
        if (s_sel > i) s_sel--;
        else if (s_sel == i) { s_sel = 0; s_touched = false; }   // what was chosen is gone: choose again
        s_hover = ON_NONE; s_press = ON_NONE;
        dirty();
        return;
    }
}

void Cancel() {
    if (!s_open || s_closing) return;
    s_answered = true; go_home(Timer::GetRealMs());
    dirty();
}

bool IsOpen() { return s_open; }
int Stage() { return !s_open ? 0 : s_phase == PH_FULL ? 1 : s_phase == PH_BARE ? 2 : 3; }

void SceneDone() {
    if (!s_open || s_phase > PH_BARE) return;
    int gx, gy, gw, gh, sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    bool whole = !Graphics::GetScissor(gx, gy, gw, gh) || (gx <= 0 && gy <= 0 && gx + gw >= sw && gy + gh >= sh);
    if (!whole) { dirty(); if (++s_prep > 20) { free_shots(); s_phase = PH_LIVE; s_t0 = Timer::GetRealMs(); } return; }
    if (s_phase == PH_FULL) {
        while (s_own_next < s_rq.n && s_rq.src[s_own_next].kind != KCAST_WINDOW) s_own_next++;
        if (s_own_next < s_rq.n && s_own_next < 24) {      // the scene on the screen is the usual one meanwhile
            Own& o = s_own[s_own_next]; WindowManager::Portrait(s_rq.src[s_own_next].id, &o.px, &o.w, &o.h, &o.gen);
            s_own_next++; dirty();
            return;
        }
        WMMotion::Capture(s_full, 0, 0, sw, sh, 0);
        s_phase = PH_BARE;
    } else {
        WMMotion::Capture(s_bare, 0, 0, sw, sh, 0);
        if (s_full.px) WMMotion::Blit(s_full, 0, 0, sw, sh, 0, 0, sw, sh, 255);   // nobody sees the empty desktop flash by
        soften();
        s_phase = PH_LIVE; s_t0 = Timer::GetRealMs(); s_last = 0;
    }
    dirty();
}
bool Animating() { return s_open && (s_closing || s_moving || s_phase < PH_LIVE || Timer::GetRealMs() - s_t0 < 1500); }

bool Key(int key, bool pressed, bool shift, bool ctrl, bool alt) {
    if (!s_open) return false;
    if (!pressed || ctrl || alt) return true;
    int nt = (s_qt + 1) % QMAX;
    if (nt != s_qh) { s_q[s_qt] = key == (int)KEY_TAB && shift ? 0x1000 : key; s_qt = nt; }
    Graphics::MarkUIDirty();
    return true;
}

bool HandleInput(int mx, int my, bool down, bool clicked) {
    if (!s_open) return false;
    uint32_t now = Timer::GetRealMs();
    if (!s_closing && now - s_t0 > TIMEOUT_MS) finish(false, 2);
    bool ready = now - s_t0 >= GRACE_MS;   // a click or key on its way to a program lands nowhere
    while (s_qh != s_qt) { int k = s_q[s_qh]; s_qh = (s_qh + 1) % QMAX; if (ready) do_key(k); }
    if (s_closing) { s_down_prev = down; return true; }
    Lay L; layout(L);
    int on = hit(L, mx, my);
    if (on != s_hover) { s_hover = on; dirty(); }
    s_mx = mx; s_my = my;
    if (clicked && !s_down_prev) s_press = ready ? on : ON_NONE;
    if (s_down_prev && !down) {
        if (ready && on != ON_NONE && on == s_press) {
            bool twice = on >= 0 && on < MAX_SOURCES && on == s_click_on && now - s_click_ms < 400;
            s_click_on = on; s_click_ms = now;
            act(on);
            if (twice && on == s_sel) finish(true, 0);
        }
        s_press = ON_NONE;
    }
    s_down_prev = down;
    return true;
}

void Render() {
    if (!s_open || s_phase < PH_LIVE) return;
    uint32_t now = Timer::GetRealMs();
    if (s_phase == PH_SEAM && now - s_ts >= SEAM_MS) go_home(now);
    if (s_phase == PH_HOME && now - s_tc >= HOME_MS + (uint32_t)(s_layers - 1) * BACK_MS) {
        if (s_full.px) WMMotion::Blit(s_full, 0, 0, s_full.w, s_full.h, 0, 0, s_full.w, s_full.h, 255);
        s_open = false; s_closing = false; s_moving = false; free_shots(); dirty();
        return;
    }
    s_look = look();                       // the theme can change while this is open
    Lay L; layout(L);
    s_moving = step(L, now);
    int fade = (int)(255.0f * open_t(now));
    if (s_rq.src[s_sel].kind == KCAST_WINDOW && !s_moving && s_phase == PH_LIVE && now - s_own_ms > 100) {
        Own& o = s_own[s_sel]; s_own_ms = now;             // it is alive: ten times a second is enough here
        WindowManager::Portrait(s_rq.src[s_sel].id, &o.px, &o.w, &o.h, &o.gen);
    }
    backdrop();
    for (int k = s_layers; k >= 0; k--)    // back to front, the chosen one over all of them
        for (int i = s_rq.n - 1; i >= 0; i--) if (i != s_sel && (s_tile[i].layer == k || (k == s_layers && s_tile[i].layer > k))) draw_tile(L, i, fade);
    draw_tile(L, s_sel, fade);
    if (s_phase == PH_SEAM || (s_phase == PH_HOME && s_ts)) seam(L, box_of(s_sel), (float)(now - s_ts) / 1000.0f, 255);
    if (fade > 0) {
        text((L.sw - L.px(1280)) / 2 + L.px(92), L.px(58) - (255 - fade) * L.px(16) / 255, 26.0f * L.u, "What should the others see?", s_look.text, true, fade);
        draw_bar(L, fade);
    }
    dirty();
    // floating is slow: half the refreshes are plenty for it
    Graphics::RequestFrameAt(now + (Animating() ? 1 : Workspaces::AnimationEnabled() ? 8 : 200));
}

bool LiveFrame(int x, int y, int w, int h, int stopped_ms) {
    const float stopped = stopped_ms < 0 ? -1.0f : (float)stopped_ms / 1000.0f;
    if (!s_open) s_look = look();
    Lay L; screen_size(&L.sw, &L.sh); L.u = 1.0f;
    const uint32_t red = Theme::Active() ? Theme::Opaque(Theme::C().danger) : 0xFFFF6052;
    const int r = ThemeWin_radius() + 2;
    if (stopped < 0) {
        for (int i = 6; i >= 1; i--) MDraw::RoundOutline(x - 2 - i, y - 2 - i, w + 4 + 2 * i, h + 4 + 2 * i, r + i, red, 9 * (7 - i));
        MDraw::RoundOutline(x - 2, y - 2, w + 4, h + 4, r, red, 255);
        MDraw::RoundOutline(x - 1, y - 1, w + 2, h + 2, r - 1, red, 255);
        return true;
    }
    if (stopped > 0.55f || !Workspaces::AnimationEnabled()) return false;
    // it cracks: thirteen pieces a side drift apart, fall and fade
    const Box b = { (float)x - 2, (float)y - 2, (float)w + 4, (float)h + 4 };
    const float left = 1.0f - ease(stopped / 0.5f), all = b.w + b.h, st = 2.0f / all;
    for (int side = -1; side <= 1; side += 2)
        for (int k = 0; k < 13; k++) {
            const float fx = WMMotion::Sin((float)k * 12.9f) * 26.0f * stopped, fy = (60.0f + 44.0f * WMMotion::Sin((float)k * 7.7f)) * stopped * stopped * 3.0f;
            for (float q = (float)k / 13.0f + 0.012f; q < (float)(k + 1) / 13.0f - 0.012f - 0.02f * stopped; q += st) {
                float px, py; edge_at(b, (float)r, q, side, &px, &py);
                dot(px + fx, py + fy, 1.0f, red, (int)(235.0f * left));
            }
        }
    return true;
}

void LiveMark(const char* app, int more, uint32_t ms, bool hot, int box[4], int stop[4]) {
    const uint32_t secs = ms / 1000; const float in = Workspaces::AnimationEnabled() ? ease((float)ms / 320.0f) : 1.0f;
    if (!s_open) s_look = look();
    const uint32_t red = Theme::Active() ? Theme::Opaque(Theme::C().danger) : 0xFFD93B2E;
    char t[96]; int p = 0;
    auto put = [&](const char* c) { while (c && *c && p < 90) t[p++] = *c++; };
    auto num = [&](uint32_t v, bool two) { char d[12]; int n = 0; do { d[n++] = (char)('0' + v % 10); v /= 10; } while (v); if (two && n < 2) d[n++] = '0'; while (n) { if (p < 90) t[p++] = d[--n]; else n--; } };
    put(app && *app ? app : "Program"); if (more > 0) { put(" +"); num((uint32_t)more, false); } put("  ");
    if (secs >= 3600) { num(secs / 3600, false); put(":"); num(secs / 60 % 60, true); } else num(secs / 60, false);
    put(":"); num(secs % 60, true); t[p] = 0;
    const int h = 24, tw = FontTTF::MeasureText(12.5f, t, true), bw = FontTTF::MeasureText(12.0f, "Stop", true) + 20, w = 12 + 8 + 9 + tw + 12 + bw + 3;
    int W, H; screen_size(&W, &H); (void)H;
    const int x = W - w - W * 23 / 100 < 8 ? 8 : W - w - W * 23 / 100;
    const int y = 4 - (int)((1.0f - in) * 34.0f);
    MDraw::RoundRect(x, y, w, h, h / 2, red, red, 255);
    // the status dot pulses slowly.
    float beat = 0.72f + 0.28f * WMMotion::Sin((float)(Timer::GetRealMs() % 2000u) / 2000.0f * 6.2832f);
    MDraw::Circle(x + 16, y + h / 2, 4, 0xFFFFFFFF, Workspaces::AnimationEnabled() ? (int)(255.0f * beat) : 255);
    FontTTF::DrawText(x + 29, y + 4, 12.5f, t, 0xFFFFFFFF, true);
    box[0] = x; box[1] = y; box[2] = w; box[3] = h;
    stop[0] = x + w - bw - 3; stop[1] = y + 3; stop[2] = bw; stop[3] = h - 6;
    MDraw::RoundRect(stop[0], stop[1], bw, h - 6, (h - 6) / 2, 0xFFFFFFFF, 0xFFFFFFFF, hot ? 120 : 62);
    FontTTF::DrawText(stop[0] + 10, y + 5, 12.0f, "Stop", 0xFFFFFFFF, true);
}

// ---- the boot test with the windows that are there
static void test_answer(void*, bool ok, int why, int kind, int id, bool cursor) {
    SerialLogger::Log("[kcastpick] answer ok="); SerialLogger::LogDec(ok); SerialLogger::Log(" why="); SerialLogger::LogDec(why);
    SerialLogger::Log(" kind="); SerialLogger::LogDec(kind); SerialLogger::Log(" id="); SerialLogger::LogDec(id);
    SerialLogger::Log(" cursor="); SerialLogger::LogDec(cursor); SerialLogger::Log("\r\n");
}
void TestTick() {
    static int at = -1; static bool done = false;
    if (done) return;
    if (at < 0) {
        at = 0;
        for (const char* q = Kos::Cmdline(); q && *q; q++) {
            const char* k = "kurono.kcastpick="; int i = 0;
            while (k[i] && q[i] == k[i]) i++;
            if (!k[i]) { for (q += i; *q >= '0' && *q <= '9'; q++) at = at * 10 + (*q - '0'); break; }
        }
        if (!at) done = true;
        return;
    }
    if (Timer::GetRealMs() < (uint32_t)at * 1000u) return;
    done = true;
    static Request rq; rq.n = 0; const char* nm = "Firefox"; int i = 0; for (; nm[i]; i++) rq.app[i] = nm[i]; rq.app[i] = 0;
    rq.app_icon = AppIcons::IdForName("Firefox"); rq.cursor_choice = true;
    int ids[WM_MAX_WINDOWS], n = Workspaces::WindowsOn(Workspaces::Current(), ids, WM_MAX_WINDOWS);
    for (int k = n - 1; k >= 0 && rq.n < MAX_SOURCES - 1; k--) {      // WindowsOn is bottom to top
        Window* w = WindowManager::GetWindow(ids[k]);
        if (!w || w->state == WIN_CLOSED || !w->visible) continue;
        Source& s = rq.src[rq.n++]; s.kind = KCAST_WINDOW; s.id = ids[k]; s.icon = w->app_icon >= 0 ? w->app_icon : AppIcons::IdForName(w->title);
        s.x = w->x; s.y = w->y; s.w = w->w; s.h = w->h; s.on_desk = w->state != WIN_MINIMIZED;
        int j = 0; for (; w->title[j] && j < 47; j++) s.name[j] = w->title[j]; s.name[j] = 0;
    }
    Source& s = rq.src[rq.n++]; s.kind = KCAST_SCREEN; s.id = 0; s.icon = -1; s.x = s.y = 0; s.w = Graphics::GetWidth(); s.h = Graphics::GetHeight(); s.on_desk = true;
    const char* wn = "Whole screen"; for (i = 0; wn[i]; i++) s.name[i] = wn[i]; s.name[i] = 0;
    SerialLogger::Log("[kcastpick] open sources="); SerialLogger::LogDec(rq.n); SerialLogger::Log("\r\n");
    Open(rq, nullptr, test_answer, nullptr);
}

}  // namespace KCastPicker
