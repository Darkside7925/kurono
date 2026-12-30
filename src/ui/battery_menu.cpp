// battery menu: the popup under the menu bar battery icon (batt pair). See battery_menu.h.
#include "battery_menu.h"
#include "modern_draw.h"
#include "font.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"
#include "frame_cost.h"   // kurono.gui.rest
#include "../drivers/mouse.h"
#include "../system/kos.h"
#include "../system/battery.h"
#include "../system/power_saver.h"
#include "../apps/system_settings.h"

namespace {

const int W = 292;
const int PAD = 16;
const int HEAD_H = 70;     // glyph, level and estimate
const int ROW_SAVER_H = 50;
const int ROW_SET_H = 38;
const int H = 10 + HEAD_H + 8 + 1 + ROW_SAVER_H + ROW_SET_H + 6;
const uint32_t OPEN_MS = 150;
const uint32_t CLOSE_MS = 110;

bool     s_open = false;
bool     s_closing = false;
uint32_t s_t0 = 0;
int      s_x = 0, s_y = 0;
int      s_anchor = -1;      // centre x of the menu bar icon that opened it

int slen(const char* s) { int n = 0; while (s[n]) n++; return n; }
void sapp(char* d, const char* s, int cap) {
    int n = slen(d);
    while (*s && n < cap - 1) d[n++] = *s++;
    d[n] = 0;
}
void itoa_(int v, char* b, int cap) {
    char t[12]; int n = 0;
    if (v < 0) v = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 11);
    int k = 0;
    while (n && k < cap - 1) b[k++] = t[--n];
    b[k] = 0;
}

// "2 h 10 min left", "40 min until full", "Charging", "Fully charged", "Estimating..."
void estimate_text(char* out, int cap) {
    out[0] = 0;
    Battery::State st = Battery::GetState();
    int m = Battery::Minutes();
    if (st == Battery::S_FULL) { sapp(out, "Fully charged", cap); return; }
    if (m < 0) { sapp(out, st == Battery::S_CHARGING ? "Charging" : "Estimating time left", cap); return; }
    char n[12];
    if (m >= 60) {
        itoa_(m / 60, n, 12); sapp(out, n, cap); sapp(out, " h ", cap);
        itoa_(m % 60, n, 12); sapp(out, n, cap); sapp(out, " min", cap);
    } else {
        itoa_(m, n, 12); sapp(out, n, cap); sapp(out, " min", cap);
    }
    sapp(out, st == Battery::S_CHARGING ? " until full" : " left", cap);
}

float phase() {
    uint32_t now = Timer::GetRealMs();
    uint32_t e = now - s_t0;
    if (s_open) { float t = e >= OPEN_MS ? 1.0f : (float)e / (float)OPEN_MS; return t * (2.0f - t); }
    if (s_closing) { float t = e >= CLOSE_MS ? 0.0f : 1.0f - (float)e / (float)CLOSE_MS; return t; }
    return 0.0f;
}

struct Geo { int x, y, saver_y, set_y; };
Geo geo() {
    Geo g;
    g.x = s_x; g.y = s_y;
    g.saver_y = s_y + 10 + HEAD_H + 8 + 1;
    g.set_y = g.saver_y + ROW_SAVER_H;
    return g;
}

void switch_draw(int x, int y, bool on, const MDraw::Palette& P, int a) {
    uint32_t track = on ? P.accent : MDraw::Mix(P.panel, P.text2, 110);
    MDraw::RoundRect(x, y, 40, 22, 11, track, a);
    MDraw::Circle(x + (on ? 29 : 11), y + 11, 8, 0xFFFFFFFFu, a);
}

}  // namespace

namespace BatteryMenu {

void Toggle(int anchor_cx, int screen_w) {
    if (!Battery::Present()) return;
    if (s_open) { Close(); return; }
    s_anchor = anchor_cx;
    int x = anchor_cx - W / 2;
    if (x > screen_w - W - 8) x = screen_w - W - 8;
    if (x < 8) x = 8;
    s_x = x; s_y = 28 + 6;   // just under the menu bar
    s_open = true; s_closing = false;
    s_t0 = Timer::GetRealMs();
    Graphics::MarkUIDirty();
}

void Close() {
    if (!s_open) return;
    s_open = false; s_closing = true;
    s_t0 = Timer::GetRealMs();
    Graphics::MarkDirty(s_x - 24, s_y - 24, W + 48, H + 60);
    Graphics::MarkUIDirty();
}

bool IsOpen() { return s_open; }

bool IsAnimating() {
    if (s_open && (!FrameCost::g_gui_rest || Timer::GetRealMs() - s_t0 < OPEN_MS + 100u)) return true;
    if (s_closing) {
        if (Timer::GetRealMs() - s_t0 < CLOSE_MS + 40u) return true;
        s_closing = false;
    }
    return false;
}

// test rig (screenshots): kurono.battmenu=1 opens the menu once, 6 s after boot
bool test_flag() {
    static int f = -1;
    if (f < 0) {
        f = 0;
        const char* c = Kos::Cmdline();
        const char* k = "kurono.battmenu=1";
        for (; c && *c; c++) {
            int i = 0;
            while (k[i] && c[i] == k[i]) i++;
            if (!k[i]) { f = 1; break; }
        }
    }
    return f == 1;
}

void Render() {
    static bool test_done = false;
    if (!test_done && test_flag() && Battery::Present() && Timer::GetRealMs() > 6000u) {
        test_done = true;
        int sw = Graphics::GetWidth();
        Toggle(sw - 150, sw);
    }
    if (!s_open && !s_closing) return;
    if (!Battery::Present()) { s_open = false; s_closing = false; return; }
    float t = phase();
    if (t <= 0.01f && !s_open) { s_closing = false; return; }
    const MDraw::Palette& P = MDraw::Pal();
    int a = (int)(255.0f * t);
    if (a > 255) a = 255;
    Geo g = geo();
    int h = H;

    MDraw::Shadow(g.x, g.y, W, h, 12, 20, 8, (P.dark ? 120 : 64) * a / 255);
    MDraw::RoundRect(g.x, g.y, W, h, 12, P.panel, P.panel2, (P.dark ? 242 : 248) * a / 255);
    MDraw::RoundOutline(g.x, g.y, W, h, 12, P.line, (P.dark ? 34 : 22) * a / 255);
    Graphics::MarkDirty(g.x - 24, g.y - 24, W + 48, h + 60);
    if (t < 0.5f) return;
    int ta = (int)(255.0f * (t - 0.5f) / 0.5f);
    if (ta > 255) ta = 255;
    uint32_t tx = MDraw::Mix(P.panel, P.text, ta);
    uint32_t tx2 = MDraw::Mix(P.panel, P.text2, ta);

    int pct = Battery::Percent();
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int thr = PowerSaver::Threshold();
    bool low = pct <= thr && Battery::GetState() == Battery::S_DISCHARGING;
    uint32_t level_col = low ? P.danger : (Battery::GetState() == Battery::S_CHARGING ? 0xFF34C759u : P.accent);

    // the head: percent, the estimate, and the level bar
    int hx = g.x + PAD, hy = g.y + 12;
    char pb[12]; itoa_(pct, pb, 12); sapp(pb, "%", 12);
    FontTTF::DrawText(hx, hy, 26.0f, pb, tx, true);
    char est[48]; estimate_text(est, (int)sizeof(est));
    FontTTF::DrawText(hx, hy + 33, 13.0f, est, tx2);
    // a small battery glyph at the right of the head
    {
        int bx = g.x + W - PAD - 40, by = hy + 8;
        MDraw::RoundOutline(bx, by, 36, 18, 5, tx2, ta);
        MDraw::RoundRect(bx + 37, by + 6, 3, 6, 1, tx2, ta);
        int fill = (pct * 30) / 100; if (fill < 2) fill = 2;
        MDraw::RoundRect(bx + 3, by + 3, fill, 12, 3, level_col, ta);
    }
    int bar_y = g.y + 10 + HEAD_H - 14;
    MDraw::RoundRect(hx, bar_y, W - 2 * PAD, 6, 3, MDraw::Mix(P.panel, P.text2, 60), ta);
    int bw = ((W - 2 * PAD) * pct) / 100; if (bw < 6) bw = 6;
    MDraw::RoundRect(hx, bar_y, bw, 6, 3, level_col, ta);

    Graphics::FillRectAlpha(g.x + 10, g.saver_y - 1, W - 20, 1, (uint8_t)((P.dark ? 30 : 24) * ta / 255),
                            P.dark ? 0xFFFFFFFFu : 0xFF000000u);

    // the saver row
    bool eff = PowerSaver::On();
    bool man = PowerSaver::Manual();
    FontTTF::DrawText(hx, g.saver_y + 7, 14.5f, "Battery saver", tx);
    const char* sub;
    char subb[40];
    if (eff) sub = man ? "On" : "On, turned on automatically";
    else if (Battery::GetState() != Battery::S_DISCHARGING) sub = man ? "Starts when unplugged" : "Off while charging";
    else if (PowerSaver::Auto()) {
        subb[0] = 0; sapp(subb, "Turns on at ", 40);
        char n[12]; itoa_(thr, n, 12); sapp(subb, n, 40); sapp(subb, "%", 40);
        sub = subb;
    } else sub = "Off";
    FontTTF::DrawText(hx, g.saver_y + 27, 12.0f, sub, tx2);
    switch_draw(g.x + W - PAD - 40, g.saver_y + 14, eff, P, ta);

    // the settings row
    bool hot = Mouse::mx >= g.x + 6 && Mouse::mx < g.x + W - 6 && Mouse::my >= g.set_y && Mouse::my < g.set_y + ROW_SET_H;
    if (hot) MDraw::RoundRect(g.x + 6, g.set_y + 2, W - 12, ROW_SET_H - 4, 7, P.hover, P.hover, 235 * ta / 255);
    FontTTF::DrawText(hx, g.set_y + 10, 14.0f, "Battery Settings...", hot ? 0xFFFFFFFFu : tx);
}

bool HandleClick(int mx, int my) {
    if (!s_open) return false;
    Geo g = geo();
    if (mx < g.x || mx >= g.x + W || my < g.y || my >= g.y + H) {
        // the icon itself: a second click on it only closes
        if (my < 28 && mx >= s_anchor - 18 && mx < s_anchor + 18) { Close(); return true; }
        Close();
        return false;
    }
    if (my >= g.saver_y && my < g.saver_y + ROW_SAVER_H) {
        PowerSaver::SetManual(!PowerSaver::On());
        Graphics::MarkUIDirty();
        return true;
    }
    if (my >= g.set_y && my < g.set_y + ROW_SET_H) {
        Close();
        SystemSettings::OpenPage("power");
        return true;
    }
    return true;
}

bool HandleKey(int key) {
    if (s_open && key == 27) { Close(); return true; }
    return false;
}

}  // namespace BatteryMenu
