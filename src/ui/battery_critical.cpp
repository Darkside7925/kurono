// critical battery panel with its 60 second countdown. see battery_critical.h.
#include "battery_critical.h"
#include "modern_draw.h"
#include "font.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"
#include "../drivers/mouse.h"
#include "../system/battery.h"
#include "../system/power_saver.h"

namespace {

const int W = 440;
const int H = 262;
const int BTN_W = 170;
const int BTN_H = 40;
const uint32_t FADE_MS = 180;

bool     s_shown = false;     // CriticalActive() last frame
uint32_t s_t0 = 0;            // when it appeared or went away
float    s_t = 0.0f;          // 0..1 fade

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

void step() {
    bool act = PowerSaver::CriticalActive();
    uint32_t now = Timer::GetRealMs();
    if (act != s_shown) { s_shown = act; s_t0 = now; }
    uint32_t e = now - s_t0;
    float f = e >= FADE_MS ? 1.0f : (float)e / (float)FADE_MS;
    if (s_shown) s_t = f * (2.0f - f);
    else { float v = 1.0f - f; if (s_t > v) s_t = v; }   // fade out from where it was
}

void geo(int* x, int* y, int* bx, int* by) {
    int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    *x = (sw - W) / 2; *y = (sh - H) / 2 - 20;
    *bx = *x + (W - BTN_W) / 2; *by = *y + H - BTN_H - 22;
}

}  // namespace

namespace BatteryCritical {

bool IsActive() { step(); return s_shown || s_t > 0.01f; }

void Render() {
    step();
    if (!s_shown && s_t <= 0.01f) return;
    const MDraw::Palette& P = MDraw::Pal();
    int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    int a = (int)(255.0f * s_t); if (a > 255) a = 255;
    Graphics::FillRectAlpha(0, 0, sw, sh, (uint8_t)(120 * a / 255), 0xFF000000);
    int x, y, bx, by;
    geo(&x, &y, &bx, &by);
    MDraw::Shadow(x, y, W, H, 16, 28, 12, (P.dark ? 150 : 80) * a / 255);
    MDraw::RoundRect(x, y, W, H, 16, P.panel, P.panel2, 250 * a / 255);
    MDraw::RoundOutline(x, y, W, H, 16, P.line, (P.dark ? 40 : 26) * a / 255);
    if (s_t < 0.5f) return;
    int ta = (int)(255.0f * (s_t - 0.5f) / 0.5f); if (ta > 255) ta = 255;
    uint32_t tx = MDraw::Mix(P.panel, P.text, ta);
    uint32_t tx2 = MDraw::Mix(P.panel, P.text2, ta);

    PowerSaver::CriticalAction act = PowerSaver::GetCriticalAction();
    int secs = PowerSaver::CriticalSeconds();
    if (secs < 0) secs = 0;
    if (secs > 60) secs = 60;

    // a red battery glyph and the title
    int gx = x + 28, gy = y + 26;
    MDraw::RoundOutline(gx, gy, 34, 18, 5, P.danger, ta);
    MDraw::RoundRect(gx + 35, gy + 6, 3, 6, 1, P.danger, ta);
    MDraw::RoundRect(gx + 3, gy + 3, 4, 12, 2, P.danger, ta);
    FontTTF::DrawText(gx + 54, gy - 4, 21.0f, "Battery critical", tx, true);
    char pb[40]; pb[0] = 0;
    int pct = Battery::Percent(); if (pct < 0) pct = 0;
    char n[12]; itoa_(pct, n, 12);
    sapp(pb, n, 40); sapp(pb, "% left. Plug in the charger.", 40);
    FontTTF::DrawText(gx + 54, gy + 22, 13.0f, pb, tx2);

    // the number and what happens at zero
    itoa_(secs, n, 12);
    int nw = FontTTF::MeasureText(58.0f, n, true);
    FontTTF::DrawText(x + (W - nw) / 2, y + 78, 58.0f, n, secs <= 10 ? P.danger : tx, true);
    const char* what = act == PowerSaver::CRIT_SHUTDOWN ? "seconds until the computer shuts down"
                     : (act == PowerSaver::CRIT_SLEEP ? "seconds until the computer goes to sleep" : "seconds left");
    int ww = FontTTF::MeasureText(13.5f, what);
    FontTTF::DrawText(x + (W - ww) / 2, y + 150, 13.5f, what, tx2);

    // progress
    int px = x + 28, pw = W - 56, py = y + 176;
    MDraw::RoundRect(px, py, pw, 6, 3, MDraw::Mix(P.panel, P.text2, 60), ta);
    int fw = (pw * secs) / 60; if (fw < 6) fw = 6;
    MDraw::RoundRect(px, py, fw, 6, 3, P.danger, ta);

    // Cancel
    bool hot = Mouse::mx >= bx && Mouse::mx < bx + BTN_W && Mouse::my >= by && Mouse::my < by + BTN_H;
    MDraw::RoundRect(bx, by, BTN_W, BTN_H, 10, hot ? MDraw::Mix(P.accent, 0xFFFFFFFFu, 28) : P.accent, ta);
    int cw = FontTTF::MeasureText(15.0f, "Cancel", true);
    FontTTF::DrawText(bx + (BTN_W - cw) / 2, by + 11, 15.0f, "Cancel", 0xFFFFFFFFu, true);
    Graphics::MarkDirty(0, 0, sw, sh);
}

bool HandleClick(int mx, int my) {
    step();
    if (!s_shown) return false;
    int x, y, bx, by;
    geo(&x, &y, &bx, &by);
    if (mx >= bx && mx < bx + BTN_W && my >= by && my < by + BTN_H) {
        PowerSaver::CancelCritical();
        Graphics::MarkUIDirty();
    }
    return true;   // modal
}

bool HandleKey(int key) {
    step();
    if (!s_shown) return false;
    if (key == 27 || key == '\n' || key == '\r' || key == ' ') {
        PowerSaver::CancelCritical();
        Graphics::MarkUIDirty();
    }
    return true;   // the panel eats keys so a stray Enter does not reach an app
}

}  // namespace BatteryCritical
