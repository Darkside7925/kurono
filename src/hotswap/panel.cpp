#include "panel.h"
#include "../ui/modern_draw.h"
#include "../ui/font.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"
#include "../drivers/mouse.h"
#include "../proc/spinlock.h"

namespace HotPanel {
namespace {
constexpr int W = 520, H = 76, BTN_W = 96, BTN_H = 34, TOP = 44;
constexpr uint32_t FADE_MS = 280;
struct What { Kind kind; char title[64], text[160], button[20]; uint32_t t0, secs, total; };
Spinlock g_lock;
What g_next = {}, g_now = {};
volatile uint32_t g_gen = 0, g_seen = 0;
volatile bool g_pressed = false;
float g_in = 0.0f;                    // 0 away, 1 there
uint32_t g_last = 0;

void cpy(char* d, const char* s, int max) { int i = 0; for (; s && s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }
void step() {
    const uint32_t now = Timer::GetRealMs();
    if (g_seen != g_gen) { SpinLockGuard g(g_lock); if (g_next.kind != NONE) g_now = g_next; else g_now.secs = 1, g_now.t0 = now - 1000; g_seen = g_gen; }
    if (g_now.kind != NONE && g_now.secs && now - g_now.t0 >= g_now.secs * 1000u) { if (g_in <= 0.01f) g_now.kind = NONE; }
    const bool there = g_now.kind != NONE && !(g_now.secs && now - g_now.t0 >= g_now.secs * 1000u);
    float d = g_last ? (float)(now - g_last) / (float)FADE_MS : 0.0f;
    if (d > 0.34f) d = 0.34f;
    g_last = now;
    g_in += there ? d : -d;
    if (g_in > 1.0f) g_in = 1.0f;
    if (g_in < 0.0f) g_in = 0.0f;
}
void place(int* x, int* y) {
    const float e = 1.0f - (1.0f - g_in) * (1.0f - g_in) * (1.0f - g_in);
    *x = (Graphics::GetWidth() - W) / 2;
    *y = TOP - (int)((1.0f - e) * (float)(TOP + H + 30));      // it slides in from above, whole
}
}

void Show(Kind k, const char* title, const char* text, const char* button, uint32_t secs, uint32_t total_ms) {
    {
        SpinLockGuard g(g_lock);
        g_next.kind = k; g_next.secs = secs; g_next.total = total_ms; g_next.t0 = Timer::GetRealMs();
        cpy(g_next.title, title, sizeof(g_next.title)); cpy(g_next.text, text, sizeof(g_next.text)); cpy(g_next.button, button, sizeof(g_next.button));
        g_pressed = false;
        __atomic_add_fetch(&g_gen, 1, __ATOMIC_RELEASE);
    }
    Graphics::MarkUIDirty();
}
void Hide() { { SpinLockGuard g(g_lock); g_next.kind = NONE; __atomic_add_fetch(&g_gen, 1, __ATOMIC_RELEASE); } Graphics::MarkUIDirty(); }
bool Pressed() { return __atomic_exchange_n(&g_pressed, false, __ATOMIC_ACQ_REL); }
bool OnScreen() { return g_seen == g_gen && g_in >= 1.0f; }

bool IsActive() { step(); return g_now.kind != NONE && (g_in > 0.01f || !g_now.secs || Timer::GetRealMs() - g_now.t0 < g_now.secs * 1000u); }

void Render() {
    step();
    if (g_now.kind == NONE || g_in <= 0.01f) return;
    const MDraw::Palette& P = MDraw::Pal();
    int x, y;
    place(&x, &y);
    const int a = 255;
    MDraw::Shadow(x, y, W, H, 14, 22, 8, (P.dark ? 130 : 70) * a / 255);
    MDraw::RoundRect(x, y, W, H, 14, P.panel, P.panel2, 248 * a / 255);
    MDraw::RoundOutline(x, y, W, H, 14, P.line, (P.dark ? 40 : 26) * a / 255);
    const uint32_t tx = MDraw::Mix(P.panel, P.text, a), tx2 = MDraw::Mix(P.panel, P.text2, a);
    const uint32_t col = g_now.kind == BAD ? P.danger : P.accent;
    // three bars that rise one after the other while something is under way, still when it is done
    const uint32_t now = Timer::GetRealMs();
    for (int i = 0; i < 3; i++) {
        int h = 10 + i * 5;
        if (g_now.kind == BUSY) { int p = (int)((now / 3 + 900 - i * 90) % 360); h = 8 + (p < 180 ? p : 360 - p) / 12; }
        MDraw::RoundRect(x + 24 + i * 9, y + 46 - h, 5, h, 2, col, a);
    }
    const int bw = g_now.button[0] ? BTN_W + 16 : 0, room = W - 66 - bw - 14;
    FontTTF::DrawText(x + 66, y + 14, 15.0f, g_now.title, tx, true);
    // the text ends where the button begins
    char t[160]; int n = 0;
    for (; g_now.text[n]; n++) t[n] = g_now.text[n];
    t[n] = 0;
    if (FontTTF::MeasureText(12.5f, t) > room) {
        while (n > 4 && FontTTF::MeasureText(12.5f, t) > room) { n--; t[n] = 0; if (n > 3) { t[n - 1] = '.'; t[n - 2] = '.'; t[n - 3] = '.'; } }
    }
    FontTTF::DrawText(x + 66, y + 38, 12.5f, t, tx2);
    if (g_now.total) {
        const uint32_t e = now - g_now.t0 < g_now.total ? now - g_now.t0 : g_now.total;
        const int pw = W - 90 - bw, fw = (int)((uint64_t)pw * e / g_now.total);
        MDraw::RoundRect(x + 66, y + 61, pw, 4, 2, MDraw::Mix(P.panel, P.text2, 60), a);
        if (fw > 4) MDraw::RoundRect(x + 66, y + 61, fw, 4, 2, col, a);
    }
    if (bw) {
        const int bx = x + W - BTN_W - 16, by = y + (H - BTN_H) / 2;
        const bool hot = Mouse::mx >= bx && Mouse::mx < bx + BTN_W && Mouse::my >= by && Mouse::my < by + BTN_H;
        MDraw::RoundRect(bx, by, BTN_W, BTN_H, 9, hot ? MDraw::Mix(P.accent, 0xFFFFFFFFu, 28) : P.accent, a);
        const int tw = FontTTF::MeasureText(13.5f, g_now.button, true);
        FontTTF::DrawText(bx + (BTN_W - tw) / 2, by + 9, 13.5f, g_now.button, 0xFFFFFFFFu, true);
    }
    Graphics::MarkDirty(x - 30, 0, W + 60, TOP + H + 60);
}

bool HandleClick(int mx, int my) {
    if (g_now.kind == NONE || g_in < 0.5f) return false;
    int x, y;
    place(&x, &y);
    if (mx < x || mx >= x + W || my < y || my >= y + H) return false;
    const int bx = x + W - BTN_W - 16, by = y + (H - BTN_H) / 2;
    if (g_now.button[0] && mx >= bx && mx < bx + BTN_W && my >= by && my < by + BTN_H) __atomic_store_n(&g_pressed, true, __ATOMIC_RELEASE);
    return true;
}
}
