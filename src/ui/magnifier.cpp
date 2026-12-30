#include "magnifier.h"
#include "mag_lens.h"
#include "blit_simd.h"
#include "../drivers/graphics.h"
#include "../drivers/mouse.h"
#include "../drivers/outputs.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../drivers/virtio_gpu.h"
#include "../ui/boot_anim.h"   // CoversScreen: the desktop is not composed under the film
#include "../system/ui_config.h"

// the magnifier present transform. see PAIR_NOTES.md for the contract.
//
// the composed back buffer is the source of truth; this maps it into the front
// buffer with a zoom + pan (or only inside the lens), nearest or bilinear, and
// optionally inverted. the scene is never modified, the pointer is gated out of
// it (Mouse::DrawAt) and painted sharp on top by Present().

namespace Magnifier {

namespace {

bool g_inited = false;
bool g_on = false;
int  g_target_pct = 200;        // 100..1600
int  g_cur_q8 = 100 * 256;      // current spring zoom (percent << 8)
int  g_vel_q8 = 0;
int  g_mode = 0;                // 0 follow, 1 push, 2 centred
bool g_lens = false;
int  g_lens_size = 40;          // percent of the short side
bool g_smooth = true;
bool g_invert = false;

// boot overrides (ConfigureBoot) applied by Init()
bool g_boot_enable = false;
int  g_boot_zoom = 0;
bool g_boot_lens = false;      // kurono.mag.demo=lens (screenshot rig)
bool g_boot_invert = false;    // kurono.mag.demo=invert (screenshot rig)
int  g_boot_mode = -1;         // kurono.mag.opts=mode=N
int  g_boot_size = 0;          // kurono.mag.opts=size=N
int  g_boot_nearest = -1;      // kurono.mag.opts=nearest | smooth (-1 = unset)

// last mapping actually presented (to tell a moving view from an idle one)
bool g_have_last = false;
int  g_last_zoom_q8 = 0;
int  g_last_view_x = 0, g_last_view_y = 0;
int  g_last_lens_x = 0, g_last_lens_y = 0, g_last_lens_w = 0, g_last_lens_h = 0;
bool g_last_lens_on = false;
bool g_last_invert = false;
bool g_last_smooth = false;
int  g_last_mode = 0;
int  g_last_cur_x = -1000, g_last_cur_y = -1000;

int g_view_x = 0, g_view_y = 0;     // full-screen view origin (source px)
int g_lens_x = 0, g_lens_y = 0;     // lens rect (screen px)
int g_lens_w = 0, g_lens_h = 0;
bool g_was_active = false;
uint32_t g_save_ms = 0;             // ui.conf save due at (a drag must not write per frame)

int64_t clampi64(int64_t v, int64_t lo, int64_t hi) { return v < lo ? lo : (v > hi ? hi : v); }
int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
int64_t floordiv64(int64_t a, int64_t b) {
    int64_t q = a / b;
    if ((a % b) != 0 && ((a < 0) != (b < 0))) q--;
    return q;
}

// whole-word search on the boot cmdline.
bool has_token(const char* s, const char* tok) {
    if (!s || !tok) return 0;
    int n = 0;
    while (tok[n]) n++;
    for (const char* p = s; *p; p++) {
        if (p != s && p[-1] != ' ') continue;
        int i = 0;
        while (i < n && p[i] == tok[i]) i++;
        if (i == n && (p[n] == 0 || p[n] == ' ')) return 1;
    }
    return 0;
}

// percent math: zoom_q8 = percent << 8.
//  - MAG_STEP_Q8: a destination pixel in source q8 units (x * 100 * 256).
//  - MAG_PCT_Q8:  percent in q8 units (100 * 256), for pixel-size and inverse
//    (source -> destination) math.
#define MAG_STEP_Q8 6553600LL   // 100 * 256 * 256
#define MAG_PCT_Q8  25600LL     // 100 * 256

// a full-screen zoom mapping for x in [x0,x1): source x fixed point.
struct XMap { int si; uint8_t f; };
static XMap g_xfull[8192];
static XMap g_xlens[8192];

static void build_xmap_full(XMap* m, int x0, int x1, int view_x_q8, int zoom_q8, bool smooth, int sw) {
    for (int x = x0; x < x1; x++) {
        int64_t q = (int64_t)view_x_q8 + (int64_t)x * MAG_STEP_Q8 / zoom_q8;
        int si = (int)(q >> 8);
        if (si < 0) si = 0;
        if (si > sw - 1) si = sw - 1;
        uint8_t f = 0;
        if (smooth && si < sw - 1) f = (uint8_t)(q & 255);
        m[x].si = si; m[x].f = f;
    }
}

// lens mapping: the source under the pointer is the pointer itself, so the
// content around it zooms in place.
static void build_xmap_lens(XMap* m, int x0, int x1, int mx, int zoom_q8, bool smooth, int sw) {
    for (int x = x0; x < x1; x++) {
        int64_t q = (int64_t)mx * 256 + (int64_t)(x - mx) * MAG_STEP_Q8 / zoom_q8;
        int si = (int)(q >> 8);
        if (si < 0) si = 0;
        if (si > sw - 1) si = sw - 1;
        uint8_t f = 0;
        if (smooth && si < sw - 1) f = (uint8_t)(q & 255);
        m[x].si = si; m[x].f = f;
    }
}

static inline uint32_t ml_lerp(uint32_t a, uint32_t b, uint32_t f) {
    uint32_t rb = ((a & 0x00FF00FFu) * (256u - f) + (b & 0x00FF00FFu) * f) >> 8;
    uint32_t ag = (((a >> 8) & 0x00FF00FFu) * (256u - f) + ((b >> 8) & 0x00FF00FFu) * f);
    return (rb & 0x00FF00FFu) | (ag & 0xFF00FF00u);
}

static inline uint32_t ml_sample(const uint32_t* r0, const uint32_t* r1, const XMap& m, uint32_t yf) {
    uint32_t a = r0[m.si];
    if (m.f) a = ml_lerp(a, r0[m.si + 1], m.f);
    if (yf) {
        uint32_t c = r1[m.si];
        if (m.f) c = ml_lerp(c, r1[m.si + 1], m.f);
        a = ml_lerp(a, c, yf);
    }
    return a;
}

static inline uint32_t ml_invert(uint32_t a) { return (a & 0xFF000000u) | (~a & 0x00FFFFFFu); }

// the pan for the three modes. returns the source top-left of the visible
// window (clamped so it always lies inside the screen).
static void compute_view(int sw, int sh, int zoom_q8, int* out_x, int* out_y) {
    int64_t vw = (int64_t)sw * MAG_PCT_Q8 / zoom_q8;   // source window, pixels
    int64_t vh = (int64_t)sh * MAG_PCT_Q8 / zoom_q8;
    if (vw > sw) vw = sw;
    if (vh > sh) vh = sh;
    int mx = Mouse::mx, my = Mouse::my;
    int64_t x, y;
    if (g_mode == 2) {                       // centred
        x = (int64_t)mx - vw / 2;
        y = (int64_t)my - vh / 2;
    } else if (g_mode == 1) {                // push only at the edge
        x = g_view_x; y = g_view_y;
        if (!g_have_last) { x = (int64_t)mx - vw / 2; y = (int64_t)my - vh / 2; }
        int64_t mxl = vw / 6, myl = vh / 6;
        if (mx < x + mxl) x = (int64_t)mx - mxl;
        else if (mx > x + vw - mxl) x = (int64_t)mx - (vw - mxl);
        if (my < y + myl) y = (int64_t)my - myl;
        else if (my > y + vh - myl) y = (int64_t)my - (vh - myl);
    } else {                                 // follow: the point under the pointer stays put
        x = (int64_t)mx - (int64_t)mx * 25600 / zoom_q8;
        y = (int64_t)my - (int64_t)my * 25600 / zoom_q8;
    }
    if (vw >= sw) x = 0; else x = clampi64(x, 0, (int64_t)sw - vw);
    if (vh >= sh) y = 0; else y = clampi64(y, 0, (int64_t)sh - vh);
    *out_x = (int)x; *out_y = (int)y;
}

static void compute_lens(int sw, int sh, int* lx, int* ly, int* lw, int* lh) {
    int side = sw < sh ? sw : sh;
    int w = side * g_lens_size / 100;
    if (w < 48) w = 48;
    if (w > side) w = side;
    int x = Mouse::mx - w / 2;
    int y = Mouse::my - w / 2;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x + w > sw) x = sw - w;
    if (y + w > sh) y = sh - w;
    *lx = x; *ly = y; *lw = w; *lh = w;
}

void apply_now() {
    if (g_on && Graphics::ZeroCopyActive()) Graphics::ZeroCopyLeave();
    Graphics::MarkFullScreenDirty();
    Graphics::MarkUIDirty();
    Graphics::RequestFrameAt(Timer::GetRealMs() + 1);
}

void persist(int key, int v) {
    static const char* k[] = { "mag.on", "mag.zoom", "mag.mode", "mag.lens",
                               "mag.lens_size", "mag.smooth", "mag.invert" };
    // live update only; one Save 500 ms after the last change, so a slider drag
    // (SetZoomPct on every step) does not flash-write per frame.
    UIConfig::SetInt(k[key], v, false);
    g_save_ms = Timer::GetRealMs() + 500u;
    Graphics::RequestFrameAt(g_save_ms);
}

void flush_save() {
    if (!g_save_ms) return;
    if ((int32_t)(Timer::GetRealMs() - g_save_ms) < 0) return;
    g_save_ms = 0;
    UIConfig::Save();
}

}  // namespace

void Init() {
    if (g_inited) return;
    g_inited = true;
    g_on = UIConfig::Int("mag.on", 0) != 0;
    g_target_pct = clampi(UIConfig::Int("mag.zoom", 200), 100, 1600);
    g_mode = clampi(UIConfig::Int("mag.mode", 0), 0, 2);
    g_lens = UIConfig::Int("mag.lens", 0) != 0;
    g_lens_size = clampi(UIConfig::Int("mag.lens_size", 40), 20, 90);
    g_smooth = UIConfig::Int("mag.smooth", 1) != 0;
    g_invert = UIConfig::Int("mag.invert", 0) != 0;
    if (g_boot_enable) {
        g_on = true;
        if (g_boot_zoom) { g_target_pct = clampi(g_boot_zoom, 100, 1600); }
    }
    if (g_boot_lens) g_lens = true;
    if (g_boot_invert) g_invert = true;
    if (g_boot_mode >= 0) g_mode = clampi(g_boot_mode, 0, 2);
    if (g_boot_size) g_lens_size = clampi(g_boot_size, 20, 90);
    if (g_boot_nearest == 1) g_smooth = false;
    else if (g_boot_nearest == 0) g_smooth = true;
    g_cur_q8 = g_target_pct * 256;
    g_vel_q8 = 0;
    g_have_last = false;
}

bool IsOn() { if (!g_inited) Init(); return g_on; }

void SetOn(bool on) {
    if (!g_inited) Init();
    if (g_on == on) return;
    g_on = on;
    g_vel_q8 = 0;
    g_have_last = false;
    if (on) g_cur_q8 = 100 * 256;       // rise from 1x so the spring shows
    if (on && Graphics::ZeroCopyActive()) Graphics::ZeroCopyLeave();
    persist(0, on ? 1 : 0);
    apply_now();
    if (on && !Active())
        SerialLogger::Log("[mag] on, but this present cannot zoom (needs one output, scale 100, 32bpp, no flip/zero-copy)\r\n");
}

void Toggle() { SetOn(!IsOn()); }

int ZoomPct() { if (!g_inited) Init(); return g_target_pct; }

int CurrentZoomPct() {
    if (!g_inited) Init();
    if (!g_on) return 100;
    return (g_cur_q8 + 128) / 256;
}

void SetZoomPct(int pct) {
    if (!g_inited) Init();
    g_target_pct = clampi(pct, 100, 1600);
    persist(1, g_target_pct);
    if (g_on) {
        if (g_target_pct <= 100) { g_cur_q8 = 100 * 256; g_vel_q8 = 0; apply_now(); }
        else { Graphics::MarkUIDirty(); Graphics::RequestFrameAt(Timer::GetRealMs() + 1); }
    }
}

void ZoomStep(int dir) {
    if (!g_inited) Init();
    if (dir == 0) return;
    if (!g_on) {
        g_on = true;
        g_cur_q8 = 100 * 256;
        g_vel_q8 = 0;
        g_have_last = false;
        persist(0, 1);
        if (Graphics::ZeroCopyActive()) Graphics::ZeroCopyLeave();
        Graphics::MarkFullScreenDirty();
    }
    // keep the key steps on the Settings slider's 25 % grid.
    int step = ((g_target_pct / 8 + 12) / 25) * 25;
    if (step < 25) step = 25;
    int nt = clampi(g_target_pct + dir * step, 100, 1600);
    nt = ((nt + 12) / 25) * 25;
    if (nt < 100) nt = 100;
    if (nt > 1600) nt = 1600;
    if (nt == g_target_pct && nt <= 100) { apply_now(); return; }
    g_target_pct = nt;
    persist(1, g_target_pct);
    if (g_target_pct <= 100) { g_cur_q8 = 100 * 256; g_vel_q8 = 0; apply_now(); return; }
    Graphics::MarkUIDirty();
    Graphics::RequestFrameAt(Timer::GetRealMs() + 1);
}

int  Mode() { if (!g_inited) Init(); return g_mode; }
void SetMode(int m) {
    if (!g_inited) Init();
    g_mode = clampi(m, 0, 2);
    persist(2, g_mode);
    g_have_last = false;
    if (g_on) apply_now();
}

bool Lens() { if (!g_inited) Init(); return g_lens; }
void SetLens(bool on) {
    if (!g_inited) Init();
    if (g_lens == on) return;
    g_lens = on;
    persist(3, on ? 1 : 0);
    g_have_last = false;
    if (g_on) apply_now();
}

int  LensSizePct() { if (!g_inited) Init(); return g_lens_size; }
void SetLensSizePct(int pct) {
    if (!g_inited) Init();
    g_lens_size = clampi(pct, 20, 90);
    persist(4, g_lens_size);
    if (g_on) apply_now();
}

bool Smooth() { if (!g_inited) Init(); return g_smooth; }
void SetSmooth(bool on) {
    if (!g_inited) Init();
    g_smooth = on;
    persist(5, on ? 1 : 0);
    g_have_last = false;
    if (g_on) apply_now();
}

bool Invert() { if (!g_inited) Init(); return g_invert; }
void SetInvert(bool on) {
    if (!g_inited) Init();
    g_invert = on;
    persist(6, on ? 1 : 0);
    g_have_last = false;
    if (g_on) apply_now();
}

bool LensRect(int* x, int* y, int* w, int* h) {
    if (!g_inited) Init();
    if (!g_on || !g_lens) return false;
    int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    if (sw <= 0 || sh <= 0) return false;
    int lx, ly, lw, lh;
    compute_lens(sw, sh, &lx, &ly, &lw, &lh);
    if (x) *x = lx;
    if (y) *y = ly;
    if (w) *w = lw;
    if (h) *h = lh;
    return true;
}

// true when this frame must go through the zoom. the v1 limits live here so
// every caller sees the same decision.
bool Active() {
    if (!g_inited) Init();
    if (!g_on) return false;
    if (g_target_pct <= 100 && g_cur_q8 <= 100 * 256) return false;
    // while the boot film covers the screen the desktop is not composed into
    // the back buffer at all, so the zoom has nothing valid to read; it starts
    // on the first frame that shows the desktop (the transition repaints full).
    if (BootAnim::CoversScreen()) return false;
    if (Graphics::GetRenderMode() == Graphics::SINGLE_BUFFER) return false;
    if (Graphics::GetBpp() != 32) return false;
    if (Graphics::GetUIScale() != 100) return false;
    if (Outputs::Multi()) return false;
    // the KLD display bridge (and any output with its own damage sink) needs the
    // normal scatter/aux-present path; the zoom writes the primary fb directly.
    const Output* o0 = Outputs::Get(0);
    if (o0 && o0->present && (o0->kld || o0->ram || o0->aux_present)) return false;
    if (Graphics::ZeroCopyActive()) return false;
    if (Graphics::FlipHooked()) return false;
    if (!Graphics::GetBackBuffer() || !Graphics::GetFrontBuffer()) return false;
    return true;
}

void Tick() {
    if (!g_inited) Init();
    flush_save();          // a pending ui.conf write from a slider drag
    if (!g_on) return;

    bool act = Active();
    if (act != g_was_active) {
        // entering or leaving the transform: the next frame is a full repaint so
        // the pointer goes back into (or leaves) the scene and the front is
        // restored from a clean back buffer.
        g_was_active = act;
        g_have_last = false;
        Graphics::MarkFullScreenDirty();
        Graphics::MarkUIDirty();
        Graphics::RequestFrameAt(Timer::GetRealMs() + 1);
    }
    if (!act) return;

    bool moved = false;

    int target_q8 = g_target_pct * 256;
    int diff = target_q8 - g_cur_q8;
    if (diff != 0 || g_vel_q8 != 0) {
        g_vel_q8 += diff / 3;
        g_vel_q8 = g_vel_q8 * 5 / 8;
        if (diff > -192 && diff < 192 && g_vel_q8 > -96 && g_vel_q8 < 96) {
            g_cur_q8 = target_q8;
            g_vel_q8 = 0;
        } else {
            g_cur_q8 += g_vel_q8;
        }
        if (g_cur_q8 < 100 * 256) { g_cur_q8 = 100 * 256; g_vel_q8 = 0; }
        if (g_cur_q8 > 1600 * 256) { g_cur_q8 = 1600 * 256; g_vel_q8 = 0; }
        moved = true;
    }

    int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    int vx = g_view_x, vy = g_view_y;
    if (!g_lens) compute_view(sw, sh, g_cur_q8, &vx, &vy);
    int lx = g_lens_x, ly = g_lens_y, lw = g_lens_w, lh = g_lens_h;
    if (g_lens) compute_lens(sw, sh, &lx, &ly, &lw, &lh);
    if (vx != g_view_x || vy != g_view_y || lx != g_lens_x || ly != g_lens_y) moved = true;
    g_view_x = vx; g_view_y = vy;
    g_lens_x = lx; g_lens_y = ly; g_lens_w = lw; g_lens_h = lh;

    if (moved) {
        Graphics::MarkUIDirty();
        Graphics::RequestFrameAt(Timer::GetRealMs() + 1);
    }
}

// value of `key` (which ends in '=') in the boot cmdline, up to the next space.
static bool boot_value(const char* s, const char* key, char* out, int mx) {
    int kl = 0;
    while (key[kl]) kl++;
    for (const char* p = s; p && *p; p++) {
        if (p != s && p[-1] != ' ') continue;
        int i = 0;
        while (i < kl && p[i] == key[i]) i++;
        if (i != kl) continue;
        int j = 0;
        const char* q = p + kl;
        while (*q && *q != ' ' && j < mx - 1) out[j++] = *q++;
        out[j] = 0;
        return true;
    }
    return false;
}

static int boot_num(const char* s) {
    int v = 0;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    return v;
}

void ConfigureBoot(const char* cmd) {
    if (!cmd) return;
    bool demo = has_token(cmd, "kurono.magtest=demo");
    bool enable = has_token(cmd, "kurono.mag.enable=1");
    if (demo) { g_boot_enable = true; g_boot_zoom = 250; }
    else if (enable) { g_boot_enable = true; }
    // screenshot rig variants of the demo: lens and/or inversion.
    if (has_token(cmd, "kurono.mag.demo=lens")) g_boot_lens = true;
    if (has_token(cmd, "kurono.mag.demo=invert")) g_boot_invert = true;
    if (g_boot_lens || g_boot_invert) g_boot_enable = true;
    // kurono.mag.opts=lens,invert,nearest,mode=1,size=50,zoom=300: override the
    // saved values for this boot only (screenshot rig, like kurono.mag.enable).
    char opts[128];
    if (boot_value(cmd, "kurono.mag.opts=", opts, sizeof(opts))) {
        g_boot_enable = true;
        const char* p = opts;
        while (*p) {
            const char* e = p;
            while (*e && *e != ',') e++;
            int n = (int)(e - p);
            if (n == 4 && p[0] == 'l' && p[1] == 'e' && p[2] == 'n' && p[3] == 's') g_boot_lens = true;
            else if (n == 6 && p[0] == 'i' && p[1] == 'n' && p[2] == 'v' && p[3] == 'e' && p[4] == 'r' && p[5] == 't') g_boot_invert = true;
            else if (n == 7 && p[0] == 'n' && p[1] == 'e' && p[2] == 'a' && p[3] == 'r' && p[4] == 'e' && p[5] == 's' && p[6] == 't') g_boot_nearest = 1;
            else if (n == 6 && p[0] == 's' && p[1] == 'm' && p[2] == 'o' && p[3] == 'o' && p[4] == 't' && p[5] == 'h') g_boot_nearest = 0;
            else if (n > 5 && p[0] == 'z' && p[1] == 'o' && p[2] == 'o' && p[3] == 'm' && p[4] == '=') g_boot_zoom = boot_num(p + 5);
            else if (n > 5 && p[0] == 'm' && p[1] == 'o' && p[2] == 'd' && p[3] == 'e' && p[4] == '=') g_boot_mode = boot_num(p + 5);
            else if (n > 5 && p[0] == 's' && p[1] == 'i' && p[2] == 'z' && p[3] == 'e' && p[4] == '=') g_boot_size = boot_num(p + 5);
            p = *e ? e + 1 : e;
        }
    }
    if (g_inited && g_boot_enable) {
        g_on = true;
        if (g_boot_zoom) { g_target_pct = clampi(g_boot_zoom, 100, 1600); g_cur_q8 = g_target_pct * 256; }
        if (g_boot_lens) g_lens = true;
        if (g_boot_invert) g_invert = true;
        if (g_boot_mode >= 0) g_mode = clampi(g_boot_mode, 0, 2);
        if (g_boot_size) g_lens_size = clampi(g_boot_size, 20, 90);
        if (g_boot_nearest == 1) g_smooth = false;
        else if (g_boot_nearest == 0) g_smooth = true;
        apply_now();
    }
}

// the transform

namespace {

// draw one zoomed run of a row into rowbuf (global x).
static void zoom_run(uint32_t* rowbuf, const uint8_t* src, uint32_t spitch,
                     int x0, int x1, const XMap* map, int sy, uint32_t yf) {
    const uint32_t* r0 = (const uint32_t*)(src + (size_t)sy * spitch);
    const uint32_t* r1 = yf ? (const uint32_t*)(src + (size_t)(sy + 1) * spitch) : r0;
    for (int x = x0; x < x1; x++) rowbuf[x] = ml_sample(r0, r1, map[x], yf);
}

// 1:1 run into rowbuf from the source at the same coords.
static void copy_run(uint32_t* rowbuf, const uint8_t* src, uint32_t spitch, int y, int x0, int x1) {
    const uint32_t* s = (const uint32_t*)(src + (size_t)y * spitch);
    for (int x = x0; x < x1; x++) rowbuf[x] = s[x];
}

// map one source (scene) damage rect to the destination rect it feeds.
static void src_to_dest(int rx, int ry, int rw, int rh, int view_x, int view_y,
                        int zoom_q8, int* dx0, int* dy0, int* dx1, int* dy1) {
    int64_t z = zoom_q8;
    int64_t x0 = floordiv64((int64_t)(rx - view_x) * z, MAG_PCT_Q8) - 1;
    int64_t y0 = floordiv64((int64_t)(ry - view_y) * z, MAG_PCT_Q8) - 1;
    int64_t x1 = floordiv64((int64_t)(rx + rw - view_x) * z, MAG_PCT_Q8) + 2;
    int64_t y1 = floordiv64((int64_t)(ry + rh - view_y) * z, MAG_PCT_Q8) + 2;
    *dx0 = (int)x0; *dy0 = (int)y0; *dx1 = (int)x1; *dy1 = (int)y1;
}

}  // namespace

// one pixel of the panel tone for the lens frame's unzoomed source samples.
static uint32_t mag_tone_px(uint32_t c) { return Graphics::TonePixel(c, 0); }

void Present() {
    if (!g_inited) Init();
    const int sw = Graphics::GetWidth();
    const int sh = Graphics::GetHeight();
    uint8_t* front = Graphics::GetFrontBuffer();
    uint8_t* back = Graphics::GetBackBuffer();
    const uint32_t spitch = Graphics::GetPitch();
    const int zoom_q8 = g_cur_q8;
    const bool tone = Graphics::ToneActive(0);

    if (!front || !back || sw <= 0 || sh <= 0 || sw > 8192) {
        Graphics::ClearDirtyRegions();
        return;
    }

    // virtio keeps the previous transfer from reading the buffer we overwrite.
    VirtIOGPU::DrainPresent();

    // current mapping
    int vx = g_view_x, vy = g_view_y, lx = g_lens_x, ly = g_lens_y, lw = g_lens_w, lh = g_lens_h;
    if (g_lens) compute_lens(sw, sh, &lx, &ly, &lw, &lh);
    else        compute_view(sw, sh, zoom_q8, &vx, &vy);
    g_view_x = vx; g_view_y = vy;
    g_lens_x = lx; g_lens_y = ly; g_lens_w = lw; g_lens_h = lh;

    bool map_changed = !g_have_last || g_last_zoom_q8 != zoom_q8 || g_last_invert != g_invert ||
                       g_last_smooth != g_smooth || g_last_mode != g_mode || g_last_lens_on != g_lens;
    if (!g_lens && (g_last_view_x != vx || g_last_view_y != vy)) map_changed = true;
    if (g_lens && (g_last_lens_x != lx || g_last_lens_y != ly || g_last_lens_w != lw)) map_changed = true;

    // build the column maps
    if (!g_lens) build_xmap_full(g_xfull, 0, sw, vx * 256, zoom_q8, g_smooth, sw);
    else         build_xmap_lens(g_xlens, 0, sw, Mouse::mx, zoom_q8, g_smooth, sw);

    static uint32_t rowbuf[8192];

    // render one destination rect.
    auto render_dest = [&](int dx0, int dy0, int dx1, int dy1) {
        if (dx0 < 0) dx0 = 0;
        if (dy0 < 0) dy0 = 0;
        if (dx1 > sw) dx1 = sw;
        if (dy1 > sh) dy1 = sh;
        if (dx1 <= dx0 || dy1 <= dy0) return;
        for (int y = dy0; y < dy1; y++) {
            int span[3][2]; int ns = 0;   // [zoom?][x0,x1]
            bool yzoom = false;
            int sy = 0; uint32_t yf = 0;
            if (g_lens) {
                bool inside = (y >= ly && y < ly + lh);
                if (inside) {
                    int64_t q = (int64_t)Mouse::my * 256 + (int64_t)(y - Mouse::my) * MAG_STEP_Q8 / zoom_q8;
                    sy = (int)(q >> 8);
                    if (sy < 0) sy = 0;
                    if (sy > sh - 1) sy = sh - 1;
                    if (g_smooth && sy < sh - 1) yf = (uint32_t)(q & 255);
                    yzoom = true;
                }
                // split the row around the lens rect
                int a = dx0, b = dx1;
                int lx0 = lx, lx1 = lx + lw;
                if (lx0 < a) lx0 = a;
                if (lx1 > b) lx1 = b;
                if (lx1 > lx0) {
                    if (a < lx0) { span[ns][0] = a; span[ns][1] = lx0; ns++; }
                    span[ns][0] = lx0; span[ns][1] = lx1; ns++;
                    if (lx1 < b) { span[ns][0] = lx1; span[ns][1] = b; ns++; }
                } else {
                    span[0][0] = a; span[0][1] = b; ns = 1;
                }
                (void)inside;
            } else {
                int64_t q = (int64_t)vy * 256 + (int64_t)y * MAG_STEP_Q8 / zoom_q8;
                sy = (int)(q >> 8);
                if (sy < 0) sy = 0;
                if (sy > sh - 1) sy = sh - 1;
                if (g_smooth && sy < sh - 1) yf = (uint32_t)(q & 255);
                yzoom = true;
                span[0][0] = dx0; span[0][1] = dx1; ns = 1;
            }
            for (int s = 0; s < ns; s++) {
                int x0 = span[s][0], x1 = span[s][1];
                bool zoom = g_lens ? (y >= ly && y < ly + lh && x0 >= lx && x1 <= lx + lw) : yzoom;
                if (zoom) zoom_run(rowbuf, back, spitch, x0, x1, g_lens ? g_xlens : g_xfull, sy, yf);
                else      copy_run(rowbuf, back, spitch, y, x0, x1);
                if (tone) Graphics::ToneRow(rowbuf + x0, rowbuf + x0, x1 - x0, 0);
                if (g_invert && zoom) for (int x = x0; x < x1; x++) rowbuf[x] = ml_invert(rowbuf[x]);
                BlitSIMD::CopyNT(front + (size_t)y * spitch + (size_t)x0 * 4,
                                 rowbuf + x0, (size_t)(x1 - x0) * 4);
            }
        }
    };

    // collect destination rects: the current frame's damage mapped forward,
    // plus the pointer footprint and the lens shadow margin, or the whole
    // output when the mapping itself moved.
    Graphics::Rect src[40];
    int nsrc = Graphics::GetFrameDamage(src, 40);
    if (map_changed) {
        render_dest(0, 0, sw, sh);
    } else {
        for (int i = 0; i < nsrc; i++) {
            int rx = src[i].x, ry = src[i].y, rw = src[i].w, rh = src[i].h;
            if (rw <= 0 || rh <= 0) continue;
            if (g_lens) {
                // outside the lens the picture is 1:1; the lens area itself is
                // refreshed below. clamp the scene rect to the whole screen.
                render_dest(rx, ry, rx + rw, ry + rh);
            } else {
                int dx0, dy0, dx1, dy1;
                src_to_dest(rx, ry, rw, rh, vx, vy, zoom_q8, &dx0, &dy0, &dx1, &dy1);
                render_dest(dx0, dy0, dx1, dy1);
            }
        }
        if (g_lens) {
            int m = MagLens::Margin();
            // old lens area (restored from the scene) and the new one (zoomed +
            // frame). both are inside the current lens decision, so an old area
            // that is now outside simply comes back 1:1.
            if (g_last_lens_on) render_dest(g_last_lens_x - m, g_last_lens_y - m,
                                            g_last_lens_x + g_last_lens_w + m,
                                            g_last_lens_y + g_last_lens_h + m);
            render_dest(lx - m, ly - m, lx + lw + m, ly + lh + m);
        } else if (g_last_cur_x > -1000) {
            // the sharp arrow lives in the front buffer only; repaint where it
            // was when the mapping did not move.
            render_dest(g_last_cur_x - 2, g_last_cur_y - 2, g_last_cur_x + 14, g_last_cur_y + 18);
        }
    }

    if (g_lens) MagLens::DrawFrame(front, spitch, back, spitch, sw, sh, lx, ly, lw, lh,
                                   g_invert, tone ? &mag_tone_px : nullptr);

    // the pointer, sharp, on top of the zoomed picture
    Mouse::DrawAtDirect(front, spitch, Mouse::mx, Mouse::my);

    __asm__ __volatile__("sfence" ::: "memory");
    Graphics::SetPresentDamage(0, 0, (uint32_t)sw, (uint32_t)sh);
    Graphics::ClearDirtyRegions();

    g_have_last = true;
    g_last_zoom_q8 = zoom_q8;
    g_last_view_x = vx; g_last_view_y = vy;
    g_last_lens_x = lx; g_last_lens_y = ly; g_last_lens_w = lw; g_last_lens_h = lh;
    g_last_lens_on = g_lens;
    g_last_invert = g_invert; g_last_smooth = g_smooth; g_last_mode = g_mode;
    g_last_cur_x = Mouse::mx; g_last_cur_y = Mouse::my;
}

// self-test (kurono.magtest=1): the same mapping math on scratch buffers.

namespace {
uint32_t g_tsrc[40 * 30];
uint32_t g_tdst[140 * 100];

static uint32_t pat(int x, int y) { return 0xFF000000u | ((uint32_t)x << 16) | ((uint32_t)y << 8) | (uint32_t)((x * 7 + y * 13) & 0xFF); }

// scale the whole source into dst (dims given) with the production map/sample.
static void scale_all(const uint32_t* src, int sw, int sh, uint32_t* dst, int dw, int dh,
                      int view_x, int view_y, int zoom_q8, bool smooth, bool invert) {
    build_xmap_full(g_xfull, 0, dw, view_x * 256, zoom_q8, smooth, sw);
    for (int y = 0; y < dh; y++) {
        int64_t q = (int64_t)view_y * 256 + (int64_t)y * MAG_STEP_Q8 / zoom_q8;
        int sy = (int)(q >> 8);
        if (sy < 0) sy = 0;
        if (sy > sh - 1) sy = sh - 1;
        uint32_t yf = 0;
        if (smooth && sy < sh - 1) yf = (uint32_t)(q & 255);
        const uint32_t* r0 = src + (size_t)sy * sw;
        const uint32_t* r1 = yf ? src + (size_t)(sy + 1) * sw : r0;
        for (int x = 0; x < dw; x++) {
            uint32_t a = ml_sample(r0, r1, g_xfull[x], yf);
            dst[(size_t)y * dw + x] = invert ? ml_invert(a) : a;
        }
    }
}
}  // namespace

bool SelfTest() {
    for (int y = 0; y < 30; y++)
        for (int x = 0; x < 40; x++) g_tsrc[y * 40 + x] = pat(x, y);

    int pass = 0, total = 4;

    // 1) 2x nearest is pixel exact
    {
        int ok = 0, bad = 0;
        scale_all(g_tsrc, 40, 30, g_tdst, 80, 60, 0, 0, 200 * 256, false, false);
        for (int y = 0; y < 30; y++)
            for (int x = 0; x < 40; x++) {
                uint32_t e = g_tsrc[y * 40 + x];
                if (g_tdst[(2 * y) * 80 + 2 * x] == e && g_tdst[(2 * y + 1) * 80 + 2 * x + 1] == e) ok++;
                else bad++;
            }
        if (!bad) pass++;
        SerialLogger::Log(bad ? "[magtest] 2x FAIL\r\n" : "[magtest] 2x ok\r\n");
    }
    // 2) 3x nearest is pixel exact with a non-zero view
    {
        int bad = 0;
        scale_all(g_tsrc, 40, 30, g_tdst, 120, 90, 5, 3, 300 * 256, false, false);
        for (int y = 0; y + 3 < 30; y++)
            for (int x = 0; x + 5 < 40; x++) {
                uint32_t e = g_tsrc[(y + 3) * 40 + (x + 5)];
                for (int k = 0; k < 3; k++) {
                    if (g_tdst[(3 * y + k) * 120 + 3 * x] != e) bad++;
                    if (g_tdst[(3 * y + k) * 120 + 3 * x + 1] != e) bad++;
                    if (g_tdst[(3 * y + k) * 120 + 3 * x + 2] != e) bad++;
                }
            }
        if (!bad) pass++;
        SerialLogger::Log(bad ? "[magtest] 3x FAIL\r\n" : "[magtest] 3x ok\r\n");
    }
    // 3) invert flips rgb and keeps alpha
    {
        int bad = 0;
        scale_all(g_tsrc, 40, 30, g_tdst, 80, 60, 0, 0, 200 * 256, false, true);
        for (int y = 0; y < 30; y++)
            for (int x = 0; x < 40; x++) {
                uint32_t e = g_tsrc[y * 40 + x] ^ 0x00FFFFFFu;
                if (g_tdst[(2 * y) * 80 + 2 * x] != e) bad++;
            }
        if (!bad) pass++;
        SerialLogger::Log(bad ? "[magtest] invert FAIL\r\n" : "[magtest] invert ok\r\n");
    }
    // 4) the pan clamps inside the screen in every mode
    {
        int bad = 0;
        int save_mode = g_mode; int save_have = g_have_last;
        int save_vx = g_view_x, save_vy = g_view_y;
        int mx0 = Mouse::mx, my0 = Mouse::my;
        for (int m = 0; m < 3; m++) {
            g_mode = m;
            for (int p = 0; p < 4; p++) {
                int px[4] = { 0, 999, 0, 999 }, py[4] = { 0, 0, 799, 799 };
                Mouse::mx = px[p]; Mouse::my = py[p];
                g_have_last = (p != 0);
                int vx = 0, vy = 0;
                compute_view(1000, 800, 400 * 256, &vx, &vy);
                int vw = 1000 * 100 / 400, vh = 800 * 100 / 400;
                if (vx < 0 || vy < 0 || vx > 1000 - vw || vy > 800 - vh) bad++;
            }
        }
        Mouse::mx = mx0; Mouse::my = my0;
        g_mode = save_mode; g_have_last = save_have; g_view_x = save_vx; g_view_y = save_vy;
        if (!bad) pass++;
        SerialLogger::Log(bad ? "[magtest] pan FAIL\r\n" : "[magtest] pan ok\r\n");
    }

    SerialLogger::Log("[magtest] ");
    SerialLogger::LogDec(pass);
    SerialLogger::Log("/");
    SerialLogger::LogDec(total);
    SerialLogger::Log(pass == total ? " PASS\r\n" : " FAIL\r\n");
    return pass == total;
}

}  // namespace Magnifier

// end
