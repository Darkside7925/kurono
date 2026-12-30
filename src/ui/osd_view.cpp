// on-screen indicator view: the pill for volume, brightness, lock keys, layout, wi-fi.
// The system side (src/system/osd.*) records what happened; this file draws it in the
// overlay pass. Modern style: a glass pill with a vector glyph, a level bar and a
// number, springing in and out and updating in place; classic style: a flat bordered
// box with block level bar and the 8x16 font. Light/dark and the accent colour come
// from the shared palette. It never takes focus or input.
#include "osd_view.h"
#include "style.h"
#include "modern_draw.h"
#include "font.h"
#include "wm_motion.h"
#include "desktop.h"
#include "../drivers/graphics.h"
#include "../drivers/outputs.h"
#include "../drivers/mouse.h"
#include "../drivers/timer.h"
#include "../system/osd.h"
#include "../system/ui_config.h"

namespace {

// state of the view (gui thread only)
bool     g_visible   = false;   // drew something last frame (or is still animating)
uint32_t g_born      = 0;       // episode the view is showing
int      g_kind      = 0;
float    g_pres      = 0.0f;    // presence 0..1 (springs past 1 a little)
float    g_vel       = 0.0f;
float    g_dv        = 0.0f;    // the level the bar shows (eases to the real one)
uint32_t g_last_ms   = 0;
uint32_t g_rm_ms     = 0;       // last reduced-motion read
bool     g_reduced   = false;
int      g_dx = 0, g_dy = 0, g_dw = 0, g_dh = 0;   // last damage rect (to erase it)

const int PILL_H = 60;
const int BAR_W  = 132;

// primitives that draw in both styles
inline bool modern() { return UIStyle::Modern(); }

void rr(int x, int y, int w, int h, int r, uint32_t c, int a) {
    if (a <= 0 || w <= 0 || h <= 0) return;
    if (a > 255) a = 255;
    if (modern()) { MDraw::RoundRect(x, y, w, h, r, c, a); return; }
    if (a >= 200) Graphics::FillRect(x, y, w, h, c);
    else Graphics::FillRectAlpha(x, y, w, h, (uint8_t)a, c);
}

void dot(int cx, int cy, int r, uint32_t c, int a) {
    if (modern()) { MDraw::Circle(cx, cy, r, c, a); return; }
    rr(cx - r, cy - r, 2 * r + 1, 2 * r + 1, 0, c, a);
}

// a thick line as a run of dots; t is the thickness in px.
void line(int x0, int y0, int x1, int y1, int t, uint32_t c, int a) {
    int dx = x1 - x0, dy = y1 - y0;
    int n = (dx < 0 ? -dx : dx);
    int m = (dy < 0 ? -dy : dy);
    if (m > n) n = m;
    if (n < 1) n = 1;
    int r = t / 2; if (r < 1) r = 1;
    for (int i = 0; i <= n; i++) {
        int x = x0 + dx * i / n, y = y0 + dy * i / n;
        if (modern()) MDraw::RoundRect(x - r, y - r, 2 * r, 2 * r, r, c, a);
        else Graphics::FillRect(x - r, y - r, 2 * r, 2 * r, c);
    }
}

void outline(int x, int y, int w, int h, int r, uint32_t c, int a) {
    if (modern()) { MDraw::RoundOutline(x, y, w, h, r, c, a); return; }
    Graphics::FillRect(x, y, w, 1, c);
    Graphics::FillRect(x, y + h - 1, w, 1, c);
    Graphics::FillRect(x, y, 1, h, c);
    Graphics::FillRect(x + w - 1, y, 1, h, c);
}

uint32_t mixc(uint32_t a, uint32_t b, int t) { return MDraw::Mix(a, b, t); }

// unit circle samples every 22.5 degrees, x1000 (k = 0..8 is 0..180 degrees).
const int COS8[9] = { 1000, 924, 707, 383, 0, -383, -707, -924, -1000 };
const int SIN8[9] = { 0, 383, 707, 924, 1000, 924, 707, 383, 0 };

// glyphs, centred at (cx, cy), about 28 px square
void g_speaker(int cx, int cy, int level, bool muted, uint32_t c, uint32_t bad, int a) {
    rr(cx - 12, cy - 4, 5, 8, 1, c, a);
    for (int i = 0; i < 8; i++) {
        int half = 4 + (i * 6) / 7;
        rr(cx - 7 + i, cy - half, 1, 2 * half, 0, c, a);
    }
    if (muted) {
        line(cx + 3, cy - 5, cx + 12, cy + 4, 2, bad, a);
        line(cx + 3, cy + 4, cx + 12, cy - 5, 2, bad, a);
        return;
    }
    int waves = level <= 0 ? 0 : level < 34 ? 1 : level < 67 ? 2 : 3;
    static const int cs[5] = { 707, 924, 1000, 924, 707 };
    static const int sn[5] = { -707, -383, 0, 383, 707 };
    for (int w = 0; w < waves; w++) {
        int rad = 7 + w * 4;
        int px = 0, py = 0;
        for (int j = 0; j < 5; j++) {
            int x = cx + 1 + rad * cs[j] / 1000, y = cy + rad * sn[j] / 1000;
            if (j) line(px, py, x, y, 2, c, a);
            px = x; py = y;
        }
    }
}

void g_mic(int cx, int cy, bool muted, uint32_t c, uint32_t bad, int a) {
    rr(cx - 4, cy - 12, 8, 14, 4, c, a);
    int px = 0, py = 0;
    for (int k = 0; k <= 8; k++) {
        int x = cx + 8 * COS8[k] / 1000, y = cy + 1 + 8 * SIN8[k] / 1000;
        if (k) line(px, py, x, y, 2, c, a);
        px = x; py = y;
    }
    rr(cx - 1, cy + 9, 2, 3, 0, c, a);
    rr(cx - 5, cy + 12, 10, 2, 1, c, a);
    if (muted) line(cx - 11, cy - 11, cx + 11, cy + 12, 3, bad, a);
}

void g_sun(int cx, int cy, uint32_t c, int a) {
    dot(cx, cy, 5, c, a);
    static const int dx[8] = { 1000, 707, 0, -707, -1000, -707, 0, 707 };
    static const int dy[8] = { 0, 707, 1000, 707, 0, -707, -1000, -707 };
    for (int i = 0; i < 8; i++)
        line(cx + 8 * dx[i] / 1000, cy + 8 * dy[i] / 1000, cx + 12 * dx[i] / 1000, cy + 12 * dy[i] / 1000, 2, c, a);
}

void g_keyboard(int cx, int cy, bool rays, uint32_t c, int a) {
    int oy = rays ? 3 : 0;
    outline(cx - 13, cy - 7 + oy, 26, 16, 3, c, a);
    for (int i = 0; i < 4; i++) dot(cx - 7 + i * 5, cy - 3 + oy, 1, c, a);
    for (int i = 0; i < 3; i++) dot(cx - 5 + i * 5, cy + oy, 1, c, a);
    rr(cx - 6, cy + 4 + oy, 12, 2, 1, c, a);
    if (rays) {
        line(cx - 8, cy - 7, cx - 10, cy - 11, 2, c, a);
        line(cx, cy - 8, cx, cy - 12, 2, c, a);
        line(cx + 8, cy - 7, cx + 10, cy - 11, 2, c, a);
    }
}

void g_caps(int cx, int cy, uint32_t c, int a) {
    for (int i = 0; i < 10; i++) rr(cx - i, cy - 12 + i, 2 * i + 1, 1, 0, c, a);
    rr(cx - 4, cy - 3, 9, 8, 0, c, a);
    rr(cx - 6, cy + 8, 13, 3, 1, c, a);
}

void g_boxed(int cx, int cy, const char* t, uint32_t c, uint32_t panel, int a) {
    outline(cx - 12, cy - 12, 24, 24, 5, c, a);
    if (modern()) {
        int w = FontTTF::MeasureText(17.0f, t, true);
        FontTTF::DrawText(cx - w / 2, cy - 10, 17.0f, t, c, true);
    } else {
        Graphics::DrawString(cx - 4, cy - 8, t, c, panel);
    }
}

void g_wifi(int cx, int cy, bool on, uint32_t c, uint32_t bad, int a) {
    int oy = cy + 9;
    static const int cs[5] = { 707, 383, 0, -383, -707 };
    static const int sn[5] = { 707, 924, 1000, 924, 707 };
    for (int w = 0; w < 3; w++) {
        int rad = 8 + w * 5;
        int px = 0, py = 0;
        for (int j = 0; j < 5; j++) {
            int x = cx + rad * cs[j] / 1000, y = oy - rad * sn[j] / 1000;
            if (j) line(px, py, x, y, 2, c, a);
            px = x; py = y;
        }
    }
    dot(cx, oy - 1, 2, c, a);
    if (!on) line(cx - 12, cy - 12, cx + 12, cy + 12, 3, bad, a);
}

void g_plane(int cx, int cy, uint32_t c, int a) {
    rr(cx - 2, cy - 12, 4, 24, 2, c, a);
    line(cx, cy - 1, cx - 12, cy + 7, 3, c, a);
    line(cx, cy - 1, cx + 12, cy + 7, 3, c, a);
    line(cx, cy + 9, cx - 6, cy + 13, 2, c, a);
    line(cx, cy + 9, cx + 6, cy + 13, 2, c, a);
}

// what to say for a state
struct Face {
    bool        level;      // a bar and a number, else a line of text
    const char* text;       // text mode (or the layout name)
    char        small[12];  // number text
    bool        status;     // draw the on/off dot after the text
    bool        on;
};

void put_int(char* d, int cap, int v) {
    if (v < 0) v = 0;
    char t[12]; int n = 0;
    if (v == 0) t[n++] = '0';
    while (v > 0 && n < 11) { t[n++] = (char)('0' + v % 10); v /= 10; }
    int i = 0;
    while (n > 0 && i < cap - 1) d[i++] = t[--n];
    d[i] = 0;
}

Face face_for(const Osd::State& s, int shown_value) {
    Face f; f.level = false; f.text = ""; f.small[0] = 0; f.status = false; f.on = s.on;
    switch (s.kind) {
    case Osd::KIND_VOLUME:
        f.level = true;
        if (!s.on) { f.small[0] = 'M'; f.small[1] = 'u'; f.small[2] = 't'; f.small[3] = 'e'; f.small[4] = 0; }
        else put_int(f.small, sizeof f.small, shown_value);
        break;
    case Osd::KIND_BRIGHTNESS:
    case Osd::KIND_KBD_BACKLIGHT:
        f.level = true;
        if (s.kind == Osd::KIND_KBD_BACKLIGHT && shown_value <= 0) {
            f.small[0] = 'O'; f.small[1] = 'f'; f.small[2] = 'f'; f.small[3] = 0;
        } else put_int(f.small, sizeof f.small, shown_value);
        break;
    case Osd::KIND_MUTE:     f.text = s.on ? "Sound muted" : "Sound on"; break;
    case Osd::KIND_MIC:      f.text = s.on ? "Microphone muted" : "Microphone on"; break;
    case Osd::KIND_CAPS:     f.text = "Caps Lock"; f.status = true; break;
    case Osd::KIND_NUM:      f.text = "Num Lock"; f.status = true; break;
    case Osd::KIND_SCROLL:   f.text = "Scroll Lock"; f.status = true; break;
    case Osd::KIND_LAYOUT:   f.text = s.label[0] ? s.label : "Keyboard layout"; break;
    case Osd::KIND_WIFI:     f.text = "Wi-Fi"; f.status = true; break;
    case Osd::KIND_AIRPLANE: f.text = "Airplane mode"; f.status = true; break;
    default: break;
    }
    return f;
}

int text_w(const char* t) {
    if (modern()) return FontTTF::MeasureText(16.0f, t, true);
    int n = 0; while (t[n]) n++;
    return n * 8;
}

// the output the pointer is on: its rect in virtual desktop coordinates, and
// whether it is the one with the menu bar and dock.
void pointer_output(int* ox, int* oy, int* ow, int* oh, bool* primary) {
    *ox = 0; *oy = 0; *ow = Graphics::GetWidth(); *oh = Graphics::GetHeight(); *primary = true;
    if (!Outputs::Multi()) return;
    int best = -1;
    for (int i = 0; i < Outputs::Total(); i++) {
        const Output* o = Outputs::Get(i);
        if (!o || !Outputs::IsLive(i) || o->w <= 0 || o->h <= 0) continue;
        if (Mouse::mx >= o->x && Mouse::mx < o->x + o->w && Mouse::my >= o->y && Mouse::my < o->y + o->h) { best = i; break; }
    }
    if (best < 0) best = 0;
    const Output* o = Outputs::Get(best);
    if (!o || o->w <= 0 || o->h <= 0) return;
    *ox = o->x; *oy = o->y; *ow = o->w; *oh = o->h; *primary = (best == 0);
}

void read_reduced(uint32_t now) {
    if (now - g_rm_ms > 500u || g_rm_ms == 0) {
        g_rm_ms = now;
        g_reduced = UIConfig::Int("compositor.reduced_motion", 0) != 0;
    }
}

// presence spring: in with a small overshoot, out without. fixed 4 ms substeps so the
// result does not depend on the frame rate.
void step_spring(float target, uint32_t dt) {
    const float K = 620.0f, C = 30.0f;
    uint32_t left = dt > 64 ? 64 : dt;
    while (left > 0) {
        uint32_t h = left > 4 ? 4 : left;
        float sec = (float)h * 0.001f;
        float acc = K * (target - g_pres) - C * g_vel;
        g_vel += acc * sec;
        g_pres += g_vel * sec;
        left -= h;
    }
}

}  // namespace

bool OsdView::Visible() {
    if (g_visible) return true;
    Osd::State s;
    return Osd::Enabled() && Osd::Peek(&s) && s.active;
}

void OsdView::Render() {
    uint32_t now = Timer::GetRealMs();
    Osd::State s;
    bool have = Osd::Peek(&s);
    if (!have && !g_visible) return;
    bool want = have && Osd::Enabled() && s.active;
    if (!have) want = false;
    read_reduced(now);

    bool anim = modern() && !g_reduced;
    if (have && s.born_ms != g_born) {            // a new episode
        bool hidden = !g_visible;
        g_born = s.born_ms;
        if (hidden || s.kind != g_kind) g_dv = (float)s.value;
        g_kind = s.kind;
        if (hidden) { g_pres = 0.0f; g_vel = 0.0f; }
    }
    uint32_t dt = (g_last_ms == 0 || now - g_last_ms > 1000u) ? 0 : now - g_last_ms;
    if (now != g_last_ms) {
        g_last_ms = now;
        if (anim) step_spring(want ? 1.0f : 0.0f, dt);
        else { g_pres = want ? 1.0f : 0.0f; g_vel = 0.0f; }
        if (dt > 0 && have && s.value >= 0) {       // the bar glides to the real level
            float tgt = (float)s.value;
            float k = (float)dt / ((float)dt + 70.0f);
            g_dv += (tgt - g_dv) * k;
            if (g_dv - tgt < 0.4f && tgt - g_dv < 0.4f) g_dv = tgt;
        }
    }

    bool gone = !want && g_pres < 0.01f && g_vel < 0.05f && g_vel > -0.05f;
    if (gone) {
        if (g_visible) {                            // erase the last frame once
            Graphics::MarkDirty(g_dx, g_dy, g_dw, g_dh);
            Graphics::MarkUIDirty();
        }
        g_visible = false;
        g_pres = 0.0f; g_vel = 0.0f;
        return;
    }
    g_visible = true;

    float pv = g_pres < 0.0f ? 0.0f : g_pres;
    int a = (int)(255.0f * (pv > 1.0f ? 1.0f : pv));
    if (a <= 0) { Graphics::RequestFrameAt(now + 8); return; }

    const MDraw::Palette& P = MDraw::Pal();
    int shown = (int)(g_dv + 0.5f);
    if (shown < 0) shown = 0;
    if (shown > 100) shown = 100;
    if (!want) shown = (have && s.value >= 0) ? s.value : shown;
    Face f = face_for(s, shown);

    // geometry
    int W, H = modern() ? PILL_H : 48;
    int gx = modern() ? 34 : 30;                    // glyph centre from the left edge
    if (f.level) {
        W = modern() ? 262 : 250;
    } else {
        int tw = text_w(f.text);
        W = gx + 18 + 12 + tw + 24;
        if (f.status) W += 14 + (modern() ? 22 : 24);
        if (W < 170) W = 170;
    }
    int ox, oy, ow, oh; bool primary;
    pointer_output(&ox, &oy, &ow, &oh, &primary);
    int x = ox + (ow - W) / 2;
    int slide = anim ? (int)(20.0f * (1.0f - pv)) : 0;
    int y;
    if (Osd::Position() == 1) {
        int top = (primary ? Taskbar::TopInset() : 0) + 16;
        y = oy + top - slide;
    } else {
        int bottom = oy + oh - 28;
        if (primary) {
            int by = Taskbar::GetY();
            if (by > oy + oh / 2 && by - 16 < bottom) bottom = by - 16;
        }
        y = bottom - H + slide;
    }
    g_dx = x - 34; g_dy = y - 34; g_dw = W + 68; g_dh = H + 84;
    Graphics::MarkDirty(g_dx, g_dy, g_dw, g_dh);

    uint32_t fg = P.text, dim = P.text2, acc = P.accent, bad = P.danger;
    uint32_t tc = mixc(P.panel, fg, a);
    if (modern()) {
        WMMotion::SoftShadow((float)x, (float)y, (float)W, (float)H, H / 2.0f, 24.0f, 10.0f, (P.dark ? 120 : 70) * a / 255, false);
        MDraw::RoundRect(x, y, W, H, H / 2, P.panel, P.panel2, (P.dark ? 242 : 250) * a / 255);
        MDraw::RoundOutline(x, y, W, H, H / 2, P.line, (P.dark ? 34 : 22) * a / 255);
    } else {
        uint32_t bg = P.dark ? 0xFF1E1F26 : 0xFFF0F0F2;
        Graphics::FillRect(x, y, W, H, bg);
        outline(x, y, W, H, 0, P.dark ? 0xFF8A8C98 : 0xFF404048, 255);
        outline(x + 1, y + 1, W - 2, H - 2, 0, P.dark ? 0xFF3A3B46 : 0xFFB0B0B8, 255);
    }

    int cx = x + gx, cy = y + H / 2;
    uint32_t gcol = fg;
    switch (s.kind) {
    case Osd::KIND_VOLUME:    g_speaker(cx, cy, s.on ? shown : 0, !s.on, gcol, bad, a); break;
    case Osd::KIND_MUTE:      g_speaker(cx, cy, 100, s.on, gcol, bad, a); break;
    case Osd::KIND_MIC:       g_mic(cx, cy, s.on, gcol, bad, a); break;
    case Osd::KIND_BRIGHTNESS: g_sun(cx, cy, gcol, a); break;
    case Osd::KIND_KBD_BACKLIGHT: g_keyboard(cx, cy, true, gcol, a); break;
    case Osd::KIND_CAPS:      g_caps(cx, cy, s.on ? acc : dim, a); break;
    case Osd::KIND_NUM:       g_boxed(cx, cy, "1", s.on ? acc : dim, P.panel, a); break;
    case Osd::KIND_SCROLL:    g_boxed(cx, cy, "S", s.on ? acc : dim, P.panel, a); break;
    case Osd::KIND_LAYOUT:    g_keyboard(cx, cy, false, gcol, a); break;
    case Osd::KIND_WIFI:      g_wifi(cx, cy, s.on, s.on ? gcol : dim, bad, a); break;
    case Osd::KIND_AIRPLANE:  g_plane(cx, cy, s.on ? acc : dim, a); break;
    default: break;
    }

    if (f.level) {
        int bx = x + gx + 24, bw = BAR_W, bh = modern() ? 6 : 10;
        int by = cy - bh / 2;
        bool dead = (s.kind == Osd::KIND_VOLUME && !s.on);
        uint32_t fillc = dead ? dim : acc;
        if (modern()) {
            MDraw::RoundRect(bx, by, bw, bh, bh / 2, fg, (P.dark ? 46 : 36) * a / 255);
            int fw = bw * shown / 100;
            if (shown > 0 && fw < bh) fw = bh;
            if (shown > 0) MDraw::RoundRect(bx, by, fw, bh, bh / 2, fillc, mixc(fillc, 0xFFFFFFFF, 40), a);
        } else {
            const int N = 16;
            for (int i = 0; i < N; i++) {
                bool lit = (shown * N + 99) / 100 > i;
                Graphics::FillRect(bx + i * (bw / N), by, bw / N - 2, bh, lit ? fillc : (P.dark ? 0xFF3A3B46 : 0xFFC4C4CC));
            }
        }
        int nx = bx + bw + 14;
        if (modern()) FontTTF::DrawText(nx, cy - 10, 16.0f, f.small, tc, true);
        else Graphics::DrawString(nx, cy - 8, f.small, P.text, P.dark ? 0xFF1E1F26 : 0xFFF0F0F2);
    } else {
        int tx = x + gx + 30;
        if (modern()) FontTTF::DrawText(tx, cy - 11, 16.0f, f.text, tc, true);
        else Graphics::DrawString(tx, cy - 8, f.text, P.text, P.dark ? 0xFF1E1F26 : 0xFFF0F0F2);
        if (f.status) {
            int sx = tx + text_w(f.text) + 14;
            const char* st = f.on ? "On" : "Off";
            uint32_t sc = f.on ? acc : dim;
            if (modern()) {
                dot(sx + 4, cy, 4, sc, a);
                FontTTF::DrawText(sx + 14, cy - 10, 15.0f, st, mixc(P.panel, sc, a), false);
            } else {
                rr(sx, cy - 4, 8, 8, 0, sc, 255);
                Graphics::DrawString(sx + 14, cy - 8, st, sc, P.dark ? 0xFF1E1F26 : 0xFFF0F0F2);
            }
        }
    }

    // keep frames coming while it moves, and one at the deadline so it can leave.
    bool moving = anim && (g_vel > 0.05f || g_vel < -0.05f || (want ? (1.0f - g_pres) : g_pres) > 0.01f);
    if (g_dv != (float)(have ? s.value : 0) && s.value >= 0) moving = true;
    if (moving || !want) Graphics::RequestFrameAt(now + 8);
    else Graphics::RequestFrameAt(s.update_ms + s.duration_ms);
}

// end
