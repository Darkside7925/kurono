//  kurono themes: the change animation. the new look is composed once off screen
//  (the old frame stays up), then only uncovered: each frame copies the newly
//  revealed rows, no blending and no redraw. one extra frame of ram, freed at
//  the end.
#include "theme.h"
#include "theme_wall.h"
#include "desktop.h"
#include "kss.h"
#include "window_manager.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../kernel/pmm.h"
#include "../kernel/heap.h"
#include "../system/ui_config.h"

namespace Theme {

namespace {

enum Phase { IDLE, RUNNING };
Phase    g_phase = IDLE;
uint8_t* g_new = nullptr;       // the finished new frame
size_t   g_bytes = 0;
int      g_w = 0, g_h = 0;
uint32_t g_t0 = 0, g_ms = 0;
int      g_ox = -1, g_oy = -1;
Switch   g_style = Switch::Cut;
int      g_frames = 0;
bool     g_drawn = false;      // something was on screen before

void done() {
    if (g_new) PMM::FreeBytes(g_new, g_bytes);
    g_new = nullptr;
    g_phase = IDLE;
    g_ox = g_oy = -1;
    Graphics::MarkFullScreenDirty();
    Graphics::MarkUIDirty();
}

int isqrt(int64_t v) {
    if (v <= 0) return 0;
    int64_t x = v, y = (x + 1) / 2;
    while (y < x) { x = y; y = (x + v / x) / 2; }
    return (int)x;
}

// copy [x0,x1) of row y from the new frame into the back buffer
inline void reveal(uint8_t* bb, uint32_t pitch, int y, int x0, int x1) {
    if (x0 < 0) x0 = 0;
    if (x1 > g_w) x1 = g_w;
    if (x1 <= x0) return;
    __builtin_memcpy(bb + (size_t)y * pitch + (size_t)x0 * 4,
                     g_new + (size_t)y * pitch + (size_t)x0 * 4, (size_t)(x1 - x0) * 4);
}

// p is the eased progress 0..4096
void draw(int p) {
    uint8_t* bb = Graphics::GetBackBuffer();
    uint32_t pitch = Graphics::GetPitch();
    static int s_prev = 0;
    if (g_frames == 0) s_prev = 0;
    int prev = s_prev;
    s_prev = p;
    if (g_style == Switch::Wipe) {
        // a slanted edge from the left
        int slant = g_h / 4;
        int e0 = (int)((int64_t)(g_w + slant) * prev / 4096), e1 = (int)((int64_t)(g_w + slant) * p / 4096);
        for (int y = 0; y < g_h; y++) {
            int s = slant - (int)((int64_t)slant * y / g_h);
            reveal(bb, pitch, y, e0 - slant + s, e1 - slant + s);
        }
        int lo = e0 - slant; if (lo < 0) lo = 0;
        Graphics::MarkDirty(lo, 0, e1 - lo, g_h);
    } else if (g_style == Switch::Blinds) {
        const int n = 9;
        for (int k = 0; k < n; k++) {
            int y0 = g_h * k / n, y1 = g_h * (k + 1) / n;
            int a = y0 + (int)((int64_t)(y1 - y0) * prev / 4096), b = y0 + (int)((int64_t)(y1 - y0) * p / 4096);
            for (int y = a; y < b; y++) reveal(bb, pitch, y, 0, g_w);
            Graphics::MarkDirty(0, a, g_w, b - a);
        }
    } else {
        // bloom: a circle from the click
        int cx = g_ox, cy = g_oy;
        int fx = cx > g_w - cx ? cx : g_w - cx, fy = cy > g_h - cy ? cy : g_h - cy;
        int far = isqrt((int64_t)fx * fx + (int64_t)fy * fy) + 2;
        int64_t r0 = (int64_t)far * prev / 4096, r1 = (int64_t)far * p / 4096;
        const int bands = 16;
        for (int k = 0; k < bands; k++) {
            int y0 = g_h * k / bands, y1 = g_h * (k + 1) / bands;
            int lo = g_w, hi = 0;
            for (int y = y0; y < y1; y++) {
                int64_t dy = y - cy;
                int64_t o2 = r1 * r1 - dy * dy;
                if (o2 <= 0) continue;
                int o = isqrt(o2);
                int64_t i2 = r0 * r0 - dy * dy;
                if (i2 > 0) {
                    int in = isqrt(i2);
                    reveal(bb, pitch, y, cx - o, cx - in);
                    reveal(bb, pitch, y, cx + in, cx + o);
                } else {
                    reveal(bb, pitch, y, cx - o, cx + o);
                }
                if (cx - o < lo) lo = cx - o;
                if (cx + o > hi) hi = cx + o;
            }
            if (lo < 0) lo = 0;
            if (hi > g_w) hi = g_w;
            if (hi > lo) Graphics::MarkDirty(lo, y0, hi - lo, y1 - y0);
        }
    }
}

// compose the new theme's frame into the back buffer, keep a copy of it and put
// the old frame back. false = no animation, the next normal frame is the new look.
bool start() {
    Switch style = Switch::Cut;
    int ms = 0;
    Graphics::ZcSuspendIfActive();
    uint8_t* bb = Graphics::GetBackBuffer();
    int w = Graphics::GetWidth(), h = Graphics::GetHeight();
    uint32_t pitch = Graphics::GetPitch();
    size_t need = (size_t)pitch * (size_t)h;
    uint8_t* oldf = nullptr;
    if (bb && Graphics::GetBpp() == 32 && g_drawn && !UIConfig::Bool("compositor.reduced_motion", false)) {
        oldf = (uint8_t*)PMM::AllocBytes(need);
        if (oldf) __builtin_memcpy(oldf, bb, need);
    }
    Reload();
    if (oldf) {
        // the style of the look being entered, or the one being left for kurono
        if (Active()) { style = Cur().sw; ms = Cur().sw_ms; }
        else { style = Switch::Bloom; ms = 420; }
    }
    if (!oldf || style == Switch::Cut || ms <= 0) {
        if (oldf) PMM::FreeBytes(oldf, need);
        Graphics::MarkFullScreenDirty();
        Graphics::MarkUIDirty();
        return false;
    }
    Graphics::ClearDirtyRegions();
    Graphics::MarkFullScreenDirty();
    Graphics::MarkUIDirty();
    DesktopEnvironment::Render();
    Graphics::ClearDirtyRegions();
    // back = new, oldf = old: swap them so back = old and oldf = new
    static uint8_t row[4096];
    for (size_t off = 0; off < need; off += sizeof(row)) {
        size_t n = need - off < sizeof(row) ? need - off : sizeof(row);
        __builtin_memcpy(row, bb + off, n);
        __builtin_memcpy(bb + off, oldf + off, n);
        __builtin_memcpy(oldf + off, row, n);
    }
    g_new = oldf; g_bytes = need; g_w = w; g_h = h;
    if (g_ox < 0 || g_ox >= w) g_ox = w / 2;
    if (g_oy < 0 || g_oy >= h) g_oy = h / 2;
    g_style = style;
    g_ms = (uint32_t)ms;
    g_frames = 0;
    g_t0 = Timer::GetRealMs();
    g_phase = RUNNING;
    return true;
}

}  // namespace

static bool g_easeout = true;
void SetSwitchEaseOut(bool on) { g_easeout = on; }
void SetSwitchOrigin(int x, int y) { g_ox = x; g_oy = y; }
bool Switching() { return g_phase != IDLE; }

// kurono.themetest=N: N rounds over all six themes in both modes with whatever
// windows are open, then kurono again. memory is logged per round.
static int g_test_rounds = 0, g_test_step = 0;
static uint32_t g_test_ms = 0;
void StartTest(int rounds) { g_test_rounds = rounds > 0 ? rounds : 0; g_test_step = 0; }
static void test_log(const char* what, int n) {
    SerialLogger::Log("[themetest] ");
    SerialLogger::Log(what);
    SerialLogger::LogDec((uint32_t)n);
    SerialLogger::Log(" switches=");
    SerialLogger::LogDec((uint32_t)g_test_step);
    SerialLogger::Log(" pmm_used_mb=");
    SerialLogger::LogDec((uint32_t)((PMM::GetUsedFrames() * 4096ull) >> 20));
    SerialLogger::Log(" heap_used_kb=");
    SerialLogger::LogDec((uint32_t)(KernelHeap::GetUsed() >> 10));
    SerialLogger::Log("\r\n");
}
static void test_tick() {
    static const char* kIds[6] = { "ink", "press", "still", "signal", "sorbet", "observatory" };
    uint32_t now = Timer::GetRealMs();
    if (!g_test_ms) { g_test_ms = now + 20000u; return; }     // let the windows open
    if ((int32_t)(now - g_test_ms) < 0) return;
    g_test_ms = now + 900u;
    if (g_test_step % 12 == 0) test_log("round ", g_test_step / 12);
    if (g_test_step >= g_test_rounds * 12) {
        UIConfig::Set("ui.theme", "kurono", false);
        test_log("PASS rounds ", g_test_rounds);
        g_test_rounds = 0;
    } else {
        // a window opened now and then, closed just before a change
        if (g_test_step % 12 == 4) DesktopEnvironment::LaunchFileBrowser();
        if (g_test_step % 12 == 8)
            if (Window* w = WindowManager::GetFocusedWindow()) WindowManager::UserCloseWindow(w->id);
        SetSwitchOrigin(200 + (g_test_step * 97) % 600, 200);
        UIConfig::Set("ui.appearance", (g_test_step / 6) & 1 ? "dark" : "light", false);
        UIConfig::Set("ui.theme", kIds[g_test_step % 6], false);
        g_test_step++;
    }
    Graphics::MarkUIDirty();
}

bool Step() {
    if (g_phase == IDLE && g_test_rounds) test_tick();
    if (g_phase == IDLE) {
        static uint32_t s_wait = 0;
        if (!Pending()) { g_drawn = true; s_wait = 0; return false; }
        // the old look stays up while the new picture loads elsewhere. a second
        // at the most, then the change happens anyway
        const char* id = nullptr; bool dark = false;
        if (g_drawn && Next(id, dark)) {
            const uint32_t now = Timer::GetRealMs();
            if (!s_wait) s_wait = now ? now : 1u;
            if (!ThemeWall::Prepare(id, dark, Graphics::GetWidth(), Graphics::GetHeight()) && now - s_wait < 1000u) return false;
        }
        s_wait = 0;
        if (!start()) return false;
    }
    // the screen changed size under us: drop the animation
    if (Graphics::GetWidth() != g_w || Graphics::GetHeight() != g_h) { done(); return false; }
    uint32_t e = Timer::GetRealMs() - g_t0;
    int t = e >= g_ms ? 4096 : (int)(e * 4096u / g_ms);
    // out cubic: the change is seen at once and settles slowly, while in-out showed only a
    // twentieth after 100 ms. kurono.theme.easeout=0 uses the older in-out curve.
    int64_t x = t, p;
    if (g_easeout) { int64_t u = 4096 - x; p = 4096 - u * u * u / (4096LL * 4096LL); }
    else if (x < 2048) p = 4 * x * x * x / (4096LL * 4096LL);
    else { int64_t u = 4096 - x; p = 4096 - 4 * u * u * u / (4096LL * 4096LL); }
    draw((int)p);
    g_frames++;
    Graphics::SwapBuffers();
    if (t >= 4096) {
        SerialLogger::Log("[theme] change shown in ");
        SerialLogger::LogDec((int)e);
        SerialLogger::Log(" ms, frames ");
        SerialLogger::LogDec(g_frames);
        SerialLogger::Log("\r\n");
        done();
    }
    return true;
}

void NotifyShell() {
    KSS::Reload();
    KSS::Sheet::Retheme();
    Taskbar::ReloadFromConfig();
    Taskbar::ApplyDesktopArea();
    WindowManager::ThemeChanged();
}

}
