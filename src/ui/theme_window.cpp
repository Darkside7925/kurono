//  themed window frames
#include "theme_window.h"
#include "theme.h"
#include "window_manager.h"
#include "modern_draw.h"
#include "wm_motion.h"
#include "theme_art.h"
#include "font.h"
#include "app_icons.h"
#include "../drivers/graphics.h"

namespace ThemeWin {

using Theme::Title;
using Theme::Focus;
using Theme::Glyphs;
using Theme::Depth;

int Top()    { return Theme::Cur().title == Title::Rail ? 0 : Theme::Cur().title_h; }
int Left()   { return Theme::Cur().title == Title::Rail ? Theme::Cur().title_h : 0; }
int Radius() { return Theme::Cur().r_win; }

namespace {

static inline int title_px() { int p = Theme::Cur().title_px; return p ? p : 14; }

uint32_t over(uint32_t c, uint32_t bg) {
    int a = (int)(c >> 24);
    uint32_t r = 0xFF000000u;
    for (int s = 0; s < 24; s += 8)
        r |= (uint32_t)((((c >> s) & 255) * a + ((bg >> s) & 255) * (255 - a)) / 255) << s;
    return r;
}

int app_of(const Window* w) {
    int id = w->app_icon >= 0 ? w->app_icon : AppIcons::IdForName(w->title);
    switch (id) {
        case AppIcons::TERMINAL:   return Theme::APP_TERM;
        case AppIcons::FILES:
        case AppIcons::HOME:
        case AppIcons::EDITOR:     return Theme::APP_FILES;
        case AppIcons::CALCULATOR: return Theme::APP_CALC;
        case AppIcons::BROWSER:
        case AppIcons::FIREFOX:    return Theme::APP_WEB;
        case AppIcons::MEDIA:      return Theme::APP_MEDIA;
        case AppIcons::CLOCK:      return Theme::APP_CLOCK;
        case AppIcons::STORE:      return Theme::APP_STORE;
    }
    return Theme::APP_SET;
}

void title_text(const Window* w, char* out, int cap) {
    bool up = Theme::Cur().title_upper;
    int i = 0;
    for (; w->title[i] && i < cap - 1; i++) {
        char c = w->title[i];
        if (up && c >= 'a' && c <= 'z') c = (char)(c - 32);
        out[i] = c;
    }
    // a full buffer: not in the middle of a utf-8 character
    if (w->title[i]) while (i > 0 && (w->title[i] & 0xC0) == 0x80) i--;
    out[i] = 0;
}

// cut with "..." until it fits maxw
int fit(char* s, int maxw, float px) {
    int w = FontTTF::MeasureText(px, s, true);
    if (w <= maxw) return w;
    int n = 0;
    while (s[n]) n++;
    while (n > 1) {
        n--;
        while (n > 0 && (s[n] & 0xC0) == 0x80) n--;   // whole characters only
        s[n] = 0;
        if (n + 3 < 96) { s[n] = '.'; s[n + 1] = '.'; s[n + 2] = '.'; s[n + 3] = 0; }
        w = FontTTF::MeasureText(px, s, true);
        if (w <= maxw) return w;
        s[n] = 0;
    }
    return 0;
}

struct Cell { int x, y, w, h; };

// button i: 0 close, 1 min, 2 max. close always takes the corner
Cell cell(const Window* win, int i) {
    const Theme::Def& d = Theme::Cur();
    bool dots = d.glyphs == Glyphs::Dots;
    int cw = dots ? 22 : d.ctl_fill[0] ? 28 : 30, ch = 28, gap = dots ? 0 : d.ctl_fill[0] ? 5 : 2;
    if (d.title == Title::Rail) {
        int slot = i == 0 ? 0 : i == 1 ? 1 : 2;
        return {win->x + (d.title_h - 30) / 2, win->y + 8 + slot * (ch + 2), 30, ch};
    }
    int y = win->y + (d.title_h - ch) / 2;
    if (d.controls == Theme::Controls::Left) {
        int slot = i == 0 ? 0 : i == 1 ? 1 : 2;
        return {win->x + 10 + slot * (cw + gap), y, cw, ch};
    }
    int right = win->x + (d.title == Title::Tab ? TabWidth(win) : win->w) - 9;
    int slot = i == 0 ? 0 : i == 2 ? 1 : 2;       // from the right: close, max, min
    return {right - (slot + 1) * cw - slot * gap, y, cw, ch};
}

void stroke(int x0, int y0, int dx, int n, uint32_t c, int alpha) {
    for (int k = 0; k < n; k++) {
        MDraw::RoundRect(x0 + k * dx, y0 + k, 1, 1, 0, c, alpha);
        MDraw::RoundRect(x0 + k * dx + 1, y0 + k, 1, 1, 0, c, alpha * 5 / 8);
    }
}

void controls(Window* win, uint32_t ink, uint32_t ink_hot, uint32_t hover_bg, int alpha) {
    const Theme::Def& d = Theme::Cur();
    const Theme::Colors& C = Theme::C();
    for (int i = 0; i < 3; i++) {
        if (i == 0 && !win->closable) continue;
        Cell c = cell(win, i);
        bool hot = win->tb_hover_btn == i;
        uint32_t col = hot ? ink_hot : ink;
        int a = hot ? 255 : alpha;
        int cx = c.x + c.w / 2, cy = c.y + c.h / 2;
        if (d.ctl_fill[i]) {
            // candy buttons: a filled disc ringed in ink, plain when unfocused
            const uint32_t dark = 0xFF322139u;
            const bool quiet = !win->focused && !hot;
            MDraw::Circle(cx, cy, 13, quiet ? Theme::Opaque(C.edge) : dark, 255);
            MDraw::Circle(cx, cy, 11, quiet ? Theme::Opaque(C.panel) : hot ? 0xFFFFFFFFu : d.ctl_fill[i], 255);
            col = quiet ? Theme::Opaque(C.text2) : dark;
            a = 255;
        }
        if (d.glyphs == Glyphs::Dots) {
            if (hot) MDraw::Circle(cx, cy, 5, i == 0 ? Theme::Opaque(C.danger) : col, 255);
            else {
                MDraw::RoundOutline(cx - 5, cy - 5, 10, 10, 5, col, a);
                MDraw::RoundOutline(cx - 4, cy - 4, 8, 8, 4, col, a * 3 / 8);
            }
            continue;
        }
        if (d.glyphs == Glyphs::Squares) {
            MDraw::RoundRect(c.x + 7, cy - 8, 16, 16, 0, i == 0 ? Theme::Opaque(C.danger) : col, hot ? 255 : a);
            continue;
        }
        if (hot && !d.ctl_fill[i]) {
            if (i == 0) { MDraw::RoundRect(c.x, c.y, c.w, c.h, d.r_ctl, Theme::Opaque(C.danger), 255); col = 0xFFFFFFFFu; }
            else MDraw::RoundRect(c.x, c.y, c.w, c.h, d.r_ctl, hover_bg, 255);
        }
        if (i == 0) {
            stroke(cx - 5, cy - 5, 1, 11, col, a);
            stroke(cx + 4, cy - 5, -1, 11, col, a);
        } else if (i == 1) {
            MDraw::RoundRect(cx - 5, cy, 11, 2, 0, col, a);
        } else {
            int r = d.r_ctl < 2 ? d.r_ctl : 2;
            MDraw::RoundOutline(cx - 5, cy - 5, 11, 11, r, col, a);
            MDraw::RoundOutline(cx - 4, cy - 4, 9, 9, r ? 1 : 0, col, a / 2);
        }
    }
}

// the rail title, drawn flat into a small buffer and laid down reading upwards
const int VW = 512, VH = 28;
uint32_t g_vbuf[VW * VH];
void vtarget(uint32_t** buf, size_t* pitch, int* x0, int* y0, int* x1, int* y1) {
    *buf = g_vbuf; *pitch = VW; *x0 = 0; *y0 = 0; *x1 = VW; *y1 = VH;
}
void vtext(int x, int bottom, int maxlen, float px, char* s, uint32_t color) {
    if (maxlen > VW) maxlen = VW;
    if (maxlen < 12) return;
    int w = fit(s, maxlen, px);
    if (w <= 0) return;
    for (int i = 0; i < VW * VH; i++) g_vbuf[i] = 0xFF000000u;
    FontTTF::TargetFn old = FontTTF::Target();
    FontTTF::SetTarget(vtarget);
    FontTTF::DrawText(0, 2, px, s, 0xFFFFFFFFu, true);
    FontTTF::SetTarget(old);
    for (int tx = 0; tx < w && tx < VW; tx++)
        for (int ty = 0; ty < VH; ty++) {
            int cov = (int)(g_vbuf[ty * VW + tx] & 255u);
            if (cov) MDraw::RoundRect(x + ty, bottom - tx, 1, 1, 0, color, cov);
        }
}

// a solid strip of the frame. Graphics::FillRect marks new damage when the colour
// is opaque, and such marks came back every frame until they filled the damage
// list and grew into most of the screen.
void strip(int x, int y, int w, int h, uint32_t c) {
    const int a = Theme::Alpha(c);
    if (a >= 255) MDraw::RoundRect(x, y, w, h, 0, Theme::Opaque(c), 255);
    else Graphics::FillRectAlpha(x, y, w, h, (uint8_t)a, Theme::Opaque(c));
}

void shadow(const Window* win, int x, int y, int w, int h, bool focused) {
    const Theme::Def& d = Theme::Cur();
    const Theme::Colors& C = Theme::C();
    int r = d.r_win;
    int sa = Theme::Alpha(C.shadow);
    float fx = (float)x, fy = (float)y, fw = (float)w, fh = (float)h, rad = (float)r;
    switch (d.depth) {
        case Depth::Soft: {
            float e = win->fx_el.x < 0.0f ? 0.0f : win->fx_el.x > 1.0f ? 1.0f : win->fx_el.x;
            WMMotion::SoftShadow(fx, fy, fw, fh, rad + 6.0f, 22.0f + 16.0f * e, 8.0f + 8.0f * e,
                                 (int)((70.0f + 40.0f * e) * sa / 140.0f), true);
            WMMotion::SoftShadow(fx, fy, fw, fh, rad, 3.0f + 2.0f * e, 1.0f + e, (int)(60.0f + 20.0f * e), true);
            break;
        }
        case Depth::Hard: {
            int o = focused ? 10 : 6;
            const uint32_t c = Theme::Opaque(C.shadow);
            // only what sticks out right and below can show, the window covers the rest
            const int k = r + 2;
            { MDraw::Within in(x + w - k, y + o, k + o, h);
              MDraw::RoundRect(x + o, y + o, w, h, r, c, 255); }
            { MDraw::Within in(x + o, y + h - k, w - k - o, k + o);
              MDraw::RoundRect(x + o, y + o, w, h, r, c, 255); }
            break;
        }
        case Depth::Wide:
            ThemeArt::WideShadow(x, y, w, h, r, focused ? 90 : 52);
            break;
        case Depth::Hairline:
        case Depth::Outline:
            break;
    }
}

// the window edge over everything drawn so far
void edge(int x, int y, int w, int h, int r, bool focused) {
    const Theme::Def& d = Theme::Cur();
    const Theme::Colors& C = Theme::C();
    switch (d.depth) {
        case Depth::Soft:
            MDraw::RoundOutline(x, y, w, h, r, Theme::Dark() ? 0xFFFFFFFFu : 0xFF000000u, focused ? 46 : 26);
            break;
        case Depth::Hard:
            MDraw::RoundOutline(x, y, w, h, r, Theme::Opaque(C.edge), 255);
            MDraw::RoundOutline(x + 1, y + 1, w - 2, h - 2, r > 0 ? r - 1 : 0, Theme::Opaque(C.edge), 110);
            break;
        case Depth::Hairline: {
            uint32_t c = focused ? C.edge : C.line;
            MDraw::RoundOutline(x, y, w, h, r, Theme::Opaque(c), Theme::Alpha(c));
            break;
        }
        case Depth::Wide:
            MDraw::RoundOutline(x, y, w, h, r, Theme::Opaque(C.edge), Theme::Alpha(C.edge));
            break;
        case Depth::Outline: {
            int n = focused ? 3 : 2;
            for (int i = 0; i < n; i++)
                MDraw::RoundOutline(x + i, y + i, w - 2 * i, h - 2 * i, r > i ? r - i : 0, Theme::Opaque(C.edge), 255);
            break;
        }
    }
}

}  // namespace

int TabWidth(const Window* win) {
    const Theme::Def& d = Theme::Cur();
    if (d.title != Title::Tab) return 0;
    char t[96];
    title_text(win, t, sizeof(t));
    int w = 14 + 25 + FontTTF::MeasureText((float)title_px(), t, true) + 24 + 3 * 32 + 9;
    if (w < 240) w = 240;
    if (w > win->w) w = win->w;
    return w;
}

void Shadow(Window* win) {
    if (!win || win->state == WIN_FULLSCREEN) return;
    const Theme::Def& d = Theme::Cur();
    const int r = d.r_win, x = win->x, y = win->y, w = win->w, h = win->h;
    const bool tb = win->has_titlebar;
    const int tabw = tb && d.title == Title::Tab ? TabWidth(win) : 0;
    const int th = d.title_h;
    if (tabw) {
        shadow(win, x, y + th, w, h - th, win->focused);
        shadow(win, x, y, tabw, th + r, win->focused);
    } else {
        shadow(win, x, y, w, h, win->focused);
    }
}

uint32_t AppColor(const Window* win) { return Theme::Opaque(Theme::Cur().app_color[app_of(win)]); }

static void lift(const Window* win, int x, int y, int w, int h, float k) {
    const Theme::Def& d = Theme::Cur();
    const Theme::Colors& C = Theme::C();
    const int r = d.r_win;
    const float fx = (float)x, fy = (float)y, fw = (float)w, fh = (float)h, rad = (float)r;
    switch (d.depth) {
        case Depth::Soft: {
            const int sa = Theme::Alpha(C.shadow);
            WMMotion::SoftShadow(fx, fy, fw, fh, rad + 6.0f, 38.0f, 4.0f + 12.0f * k, (int)(110.0f * sa / 140.0f * k), true);
            WMMotion::SoftShadow(fx, fy, fw, fh, rad, 5.0f, 2.0f, (int)(80.0f * k), true);
            break;
        }
        case Depth::Hard: {   // the sheet comes off the table: its cut out shadow slides from under it
            const int o = (int)(10.0f * k + 0.5f), c = r + 2;
            if (!o) break;
            { MDraw::Within in(x + w - c, y + o, c + o, h);
              MDraw::RoundRect(x + o, y + o, w, h, r, Theme::Opaque(C.shadow), 255); }
            { MDraw::Within in(x + o, y + h - c, w - c - o, c + o);
              MDraw::RoundRect(x + o, y + o, w, h, r, Theme::Opaque(C.shadow), 255); }
            break;
        }
        case Depth::Wide:
            ThemeArt::WideShadow(x, y, w, h, r, (int)(100.0f * k));
            break;
        case Depth::Hairline: {   // a second engraved line steps out
            const int o = (int)(5.0f * k + 0.5f);
            MDraw::RoundOutline(x - o, y - o, w + 2 * o, h + 2 * o, r + o, Theme::Opaque(C.focus), (int)(190.0f * k));
            break;
        }
        case Depth::Outline: {   // the line gets broader, in the app's colour
            const int n = (int)(4.0f * k + 0.5f);
            for (int i = 1; i <= n; i++)
                MDraw::RoundOutline(x - i, y - i, w + 2 * i, h + 2 * i, r + i, AppColor(win), 255);
            break;
        }
    }
}

// the theme's own shadow under a window that is drawn somewhere else than it stands. false: the
// caller's soft one is right.
bool MovingShadow(const Window* win, float x, float y, float w, float h, float alpha) {
    const Theme::Def& d = Theme::Cur();
    const Theme::Colors& C = Theme::C();
    if (d.depth == Depth::Soft) return false;
    const int ix = (int)x, iy = (int)y, iw = (int)(w + 0.5f), ih = (int)(h + 0.5f), r = d.r_win;
    if (d.depth == Depth::Wide) ThemeArt::WideShadow(ix, iy, iw, ih, r, (int)((win->focused ? 90.0f : 52.0f) * alpha));
    if (d.depth != Depth::Hard) return true;
    const int o = win->focused ? 10 : 6, c = r + 2, a = (int)(255.0f * alpha);
    auto cut = [&](int bx, int by, int bw, int bh) {
        if (bw < 2 * c || bh < 2 * c) return;
        { MDraw::Within in(bx + bw - c, by + o, c + o, bh);
          MDraw::RoundRect(bx + o, by + o, bw, bh, r, Theme::Opaque(C.shadow), a); }
        { MDraw::Within in(bx + o, by + bh - c, bw - c - o, c + o);
          MDraw::RoundRect(bx + o, by + o, bw, bh, r, Theme::Opaque(C.shadow), a); }
    };
    const int tabw = win->has_titlebar && d.title == Title::Tab && win->w > 0 && win->h > 0 ? TabWidth(win) : 0;
    if (!tabw) { cut(ix, iy, iw, ih); return true; }
    const int tw = (int)((float)tabw * w / (float)win->w), th = (int)((float)d.title_h * h / (float)win->h);
    cut(ix, iy + th, iw, ih - th);
    cut(ix, iy, tw, th + r);
    return true;
}

void Lift(Window* win, float k) {
    if (!win || win->state == WIN_FULLSCREEN) return;
    const Theme::Def& d = Theme::Cur();
    const int tabw = win->has_titlebar && d.title == Title::Tab ? TabWidth(win) : 0, th = d.title_h;
    if (!tabw) { lift(win, win->x, win->y, win->w, win->h, k); return; }
    lift(win, win->x, win->y + th, win->w, win->h - th, k);
    lift(win, win->x, win->y, tabw, th + d.r_win, k);
}

void Draw(Window* win, bool with_shadow) {
    const Theme::Def& d = Theme::Cur();
    const Theme::Colors& C = Theme::C();
    const bool full = win->state == WIN_FULLSCREEN;
    const int r = full ? 0 : d.r_win;
    const int x = win->x, y = win->y, w = win->w, h = win->h;
    const bool foc = win->focused;
    const bool tb = win->has_titlebar;
    const uint32_t body = Theme::Opaque(win->bg_color == 0xFF1E1E2E ? C.win : win->bg_color);
    const int tabw = tb && d.title == Title::Tab ? TabWidth(win) : 0;
    const int th = d.title_h;

    if (with_shadow && !full) {
        if (tabw) {
            shadow(win, x, y + th, w, h - th, foc);
            shadow(win, x, y, tabw, th + r, foc);
        } else {
            shadow(win, x, y, w, h, foc);
        }
    }

    if (!tb) {
        WindowManager::FillBody(win, x, y, w, h, r, body);
        if (r > 0) edge(x, y, w, h, r, foc);
        return;
    }

    // titlebar colour: the panel tone, the focus colour, or the app's own
    uint32_t win2 = over(C.win2, body);
    uint32_t bar = win2;
    uint32_t ink = over(C.text2, win2), ink_hot = over(C.text, win2), label = foc ? ink_hot : ink;
    uint32_t hover_bg = over(C.hover, win2);
    if (foc && d.focus == Focus::Fill) {
        bar = Theme::Opaque(C.focus);
        ink = ink_hot = label = Theme::Opaque(C.accentInk);
        hover_bg = over(0x2E000000u, bar);
    } else if (foc && d.focus == Focus::Line) {
        int slot = app_of(win);
        bar = Theme::Opaque(d.app_color[slot]);
        uint32_t on = d.app_ink[slot] ? d.app_ink[slot] : C.accentInk;
        if (!d.app_ink[slot] && Theme::Dark()) on = 0xFFFFFFFFu;
        ink = ink_hot = label = Theme::Opaque(on);
        hover_bg = over(0x40000000u, bar);
    }
    const int alpha = foc ? 255 : 115;

    if (tabw) {
        WindowManager::FillBody(win, x, y + th, w, h - th, r, body);
        if (r > 0) strip(x, y + th, r, r, body);
        Graphics::PushClipRect(x, y, tabw, th);
        MDraw::RoundRect(x, y, tabw, th + r, r, bar, 255);
        Graphics::PopClipRect();
    } else {
        WindowManager::FillBody(win, x, y, w, h, r, body);
        Graphics::PushClipRect(x, y, Left() ? Left() : w, Left() ? h : th);
        MDraw::RoundRect(x, y, Left() ? Left() + r : w, Left() ? h : th + r, r, bar, 255);
        Graphics::PopClipRect();
        // hairline between the titlebar and the body
        uint32_t ln = C.line;
        if (Left()) strip(x + Left() - 1, y, 1, h, ln);
        else strip(x + 1, y + th - 1, w - 2, 1, ln);
    }

    // focus marks that sit on the bar
    if (foc && d.focus == Focus::Seam)
        MDraw::RoundRect(x, y + 11, 3, th - 22, 1, Theme::Opaque(C.focus), 255);
    if (foc && d.focus == Focus::Underline)
        strip(x + 1, y + th - 3, (tabw ? tabw : w) - 2, 3, Theme::Opaque(C.focus));

    const bool bar_in = d.title == Title::Rail ? !Graphics::OutsidePass(x, y, d.title_h, h)
                                               : !Graphics::OutsidePass(x + 8, y + 2, w - 16, th - 4);
    if (bar_in) {
        controls(win, ink, ink_hot, hover_bg, alpha);

        char t[96];
        title_text(win, t, sizeof(t));
        int gid = win->app_icon >= 0 ? win->app_icon : AppIcons::IdForName(win->title);
        if (d.title == Title::Rail) {
            int bottom_of_ctl = 8 + 3 * 30 + 8;
            vtext(x + (d.title_h - VH) / 2, y + h - 15, h - bottom_of_ctl - 14, 15.0f, t, label);
        } else {
            Cell c0 = cell(win, 1);                       // the innermost button
            bool left_ctl = d.controls == Theme::Controls::Left;
            if (left_ctl) c0 = cell(win, 2);
            int lo = left_ctl ? c0.x + c0.w + 8 : x + 16;
            int hi = left_ctl ? x + w - 12 : c0.x - 8;
            int ty = y + (th - title_px() - 3) / 2;
            bool centred = d.title == Title::Center;
            int icon = !centred && gid != AppIcons::GENERIC ? 25 : 0;
            int dot = foc && d.focus == Focus::Dot ? 16 : 0;
            int tw = fit(t, hi - lo - icon - dot, (float)title_px());
            if (tw > 0) {
                int tx = lo + icon;
                if (centred) {
                    tx = x + (w - tw - dot) / 2;
                    if (tx + tw + dot > hi) tx = hi - tw - dot;
                    if (tx < lo) tx = lo;
                }
                if (icon) AppIcons::Draw(gid, lo, y + (th - 16) / 2, 16);
                if (d.title_ticks && foc) label = Theme::Opaque(C.focus);
                FontTTF::DrawText(tx, ty, (float)title_px(), t, label, true);
                if (d.title_ticks)
                    for (int mx = tx + tw + 14; mx < hi - 6; mx += 8)
                        Graphics::FillRectAlpha(mx, y + th / 2 - 3, 1, 6, 150, Theme::Opaque(C.edge));
                if (dot) MDraw::Circle(tx + tw + 12, y + th / 2, 4, Theme::Opaque(C.focus), 255);
            }
        }
    }

    if (full) return;
    if (tabw) {
        edge(x, y + th, w, h - th, r, foc);
        Graphics::PushClipRect(x, y, tabw, th + 1);
        edge(x, y, tabw, th + r + 2, r, foc);
        Graphics::PopClipRect();
        if (d.depth == Depth::Hard) strip(x, y + th - 1, 2, r + 2, Theme::Opaque(C.edge));
    } else {
        edge(x, y, w, h, r, foc);
    }
    if (foc && d.focus == Focus::Frame)
        for (int i = 0; i < 2; i++)
            MDraw::RoundOutline(x + i, y + i, w - 2 * i, h - 2 * i, r > i ? r - i : 0, Theme::Opaque(C.focus), 255);
}

void Cluster(const Window* win, int* x, int* y, int* w, int* h) {
    Cell a = cell(win, 0), b = cell(win, 1), c = cell(win, 2);
    int x0 = a.x, y0 = a.y, x1 = a.x + a.w, y1 = a.y + a.h;
    const Cell* rest[2] = {&b, &c};
    for (const Cell* k : rest) {
        if (k->x < x0) x0 = k->x;
        if (k->y < y0) y0 = k->y;
        if (k->x + k->w > x1) x1 = k->x + k->w;
        if (k->y + k->h > y1) y1 = k->y + k->h;
    }
    *x = x0; *y = y0; *w = x1 - x0; *h = y1 - y0;
}

// app content is a square blit: put the frame's rounded bottom corners back
// over it. save after Draw, restore after the content.
static const int CORNER = 40;
static uint32_t g_corner[2][CORNER * CORNER];
static int corner_size(const Window* win) {
    int r = win->state == WIN_FULLSCREEN ? 0 : Theme::Cur().r_win;
    if (r > CORNER) r = CORNER;
    return (r < 5 || r * 2 > win->w || r > win->h) ? 0 : r;
}
static void corners(const Window* win, bool save) {
    const int r = corner_size(win);
    if (!r) return;
    const Theme::Def& d = Theme::Cur();
    uint8_t* back = Graphics::GetBackBuffer();
    if (!back) return;
    const int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    const size_t pitch = Graphics::GetPitch();
    const int line = d.depth == Depth::Hard || d.depth == Depth::Outline ? 2 : 1;
    const float in = (float)(r - line);
    for (int side = 0; side < 2; side++) {
        const int x0 = side ? win->x + win->w - r : win->x, y0 = win->y + win->h - r;
        for (int j = 0; j < r; j++) {
            const int y = y0 + j;
            if (y < 0 || y >= sh) continue;
            uint32_t* row = (uint32_t*)(back + (size_t)y * pitch);
            for (int i = 0; i < r; i++) {
                const int x = x0 + i;
                if (x < 0 || x >= sw) continue;
                if (save) { g_corner[side][j * CORNER + i] = row[x]; continue; }
                if (!Graphics::ClipRegionHit(x, y)) continue;
                const float dx = side ? (float)i + 0.5f : (float)(r - i) - 0.5f;
                const float dy = (float)j + 0.5f;
                const float cov = in + 0.5f - __builtin_sqrtf(dx * dx + dy * dy);
                const uint32_t o = g_corner[side][j * CORNER + i];
                if (cov <= 0.0f) row[x] = o;
                else if (cov < 1.0f) {
                    const uint32_t k = (uint32_t)(cov * 256.0f), n = row[x];
                    const uint32_t rb = ((n & 0xFF00FFu) * k + (o & 0xFF00FFu) * (256 - k)) >> 8;
                    const uint32_t g = ((n & 0x00FF00u) * k + (o & 0x00FF00u) * (256 - k)) >> 8;
                    row[x] = 0xFF000000u | (rb & 0xFF00FFu) | (g & 0x00FF00u);
                }
            }
        }
    }
}
void SaveCorners(const Window* win) { corners(win, true); }
void RestoreCorners(const Window* win) { corners(win, false); }

int ButtonAt(const Window* win, int mx, int my) {
    if (!win || !win->has_titlebar) return -1;
    for (int i = 0; i < 3; i++) {
        if (i == 0 && !win->closable) continue;
        Cell c = cell(win, i);
        if (mx >= c.x && mx < c.x + c.w && my >= c.y && my < c.y + c.h) return i;
    }
    return -1;
}

bool InTitle(const Window* win, int px, int py) {
    if (!win || !win->has_titlebar) return false;
    const Theme::Def& d = Theme::Cur();
    if (py < win->y || py >= win->y + win->h || px < win->x || px >= win->x + win->w) return false;
    if (d.title == Title::Rail) return px < win->x + d.title_h;
    if (py >= win->y + d.title_h) return false;
    return d.title != Title::Tab || px < win->x + TabWidth(win);
}

bool Hit(const Window* win, int px, int py) {
    const Theme::Def& d = Theme::Cur();
    if (!win->has_titlebar || d.title != Title::Tab) return true;
    return py >= win->y + d.title_h || px < win->x + TabWidth(win);
}

void MaskCapture(const Window* win, unsigned int* px, int w, int h, int r0, int r1) {
    const Theme::Def& d = Theme::Cur();
    if (!px || !win->has_titlebar || d.title != Title::Tab) return;
    int tw = TabWidth(win);
    if (r1 > d.title_h) r1 = d.title_h;
    for (int j = r0; j < r1 && j < h; j++)
        for (int i = tw; i < w; i++) px[(size_t)j * w + i] = 0;
}

}
