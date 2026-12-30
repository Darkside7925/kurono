// setup_screen.cpp: the full screen setup, see setup_screen.h. one frame: the clip's picture (or a
// soft gradient until it is there), then a glass panel at the left with the page on it. while the
// install runs, a low scrim with the bar of light and a fact now and then takes its place. page
// changes move on springs.
#include "../hyper/load.h"
#include "../hyper/hyper.h"
#include "setup_screen.h"
#include "installer_service.h"
#include "installer_proto.h"
#include "installer_disk.h"
#include "linux_get.h"                 // the linux page and the downloads after the install
#include "gfx_pack.h"                  // the optional graphics pack in the first boot
#include "kbackup.h"                   // the first boot can restore from a backup
#include "user_mgmt.h"                 // the account step: names, salt, the kdf
#include "setup_state.h"                // SETUP.CFG: the first boot continues the setup
#include "../fs/persist.h"
#include "../fs/datafs.h"               // flush the data store (DataFs::SyncAll) before the setup restarts
#include "key_layouts.h"
#include "ui_config.h"
#include "power.h"
#include "../kernel/time.h"
#include "../kernel/tz.h"             // the zone table the picker searches
#include "../linux/kls.h"
#include "../net/network.h"
#include "../ui/style.h"
#include "../drivers/disklog.h"
#include "../drivers/blockdev.h"
#include "../virt/vm_host.h"
#include "../drivers/graphics.h"
#include "../drivers/outputs.h"
#include "../drivers/mouse.h"
#include "../drivers/keyboard.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../fs/kvfs.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../hal/hal.h"
#include "../ui/notification.h"
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"
#include "../security/ksa.h"
#include "../ui/font.h"
#include "../ui/frame_pacer.h"
#include "../ui/live_wallpaper.h"
#include "../ui/wm_motion.h"
#include "../ui/ap_help.h"
#include "../ui/boot_anim.h"            // the intro waits for the boot film's reveal
#include "../kui/kui_kernel.h"
#include "../linux/linux_syscall.h"   // LayerLock: the disk worker asks the service under kls
#include "../ui/avatar_art.h"   // the built-in user pictures

extern "C" void* memset(void* dst, int v, size_t n);
extern "C" void* memcpy(void* dst, const void* src, size_t n);
extern "C" unsigned char* tt_raster_face(int face, unsigned int codepoint, float pixel_height,
                                         int* w, int* h, int* xoff, int* yoff, int* xadvance_26_6);
extern "C" int tt_kern_face(int face, unsigned int c1, unsigned int c2, float pixel_height);
extern "C" int tt_ascent_face(int face, float pixel_height);
extern "C" void tt_free_bitmap(unsigned char* p);

// the clips only the installer kernel links (Makefile SETUP_KVID_OBJS). the
// daily kernel has none and draws the gradients. one 2560x1600 clip per scene
// serves every screen: the ring's fill fit crops it to the screen's shape and
// scales it. g = the girl in the grass (every page), b = the man under the
// bridge (the account step).
extern "C" {
extern const uint8_t _binary_setup_g2560x1600_kvd_start[] __attribute__((weak));
extern const uint8_t _binary_setup_g2560x1600_kvd_end[] __attribute__((weak));
extern const uint8_t _binary_setup_b2560x1600_kvd_start[] __attribute__((weak));
extern const uint8_t _binary_setup_b2560x1600_kvd_end[] __attribute__((weak));
}

// system/setup_facts.txt, one fact a line. make has no dependency on an
// .incbin file: the Makefile names it for setup_screen.o.
asm(".section .rodata\n"
    ".global g_setup_facts\n"
    "g_setup_facts:\n"
    ".incbin \"system/setup_facts.txt\"\n"
    ".global g_setup_facts_end\n"
    "g_setup_facts_end:\n"
    ".byte 0\n"
    ".previous\n");
extern "C" const char g_setup_facts[];
extern "C" const char g_setup_facts_end[];

// the setup screen's first look, kept whole (setup_screen_v1.cpp).
namespace SetupScreenV1 {
void SetClassic(bool on);
void SetMirror(int mode);
void SetVideoOverride(const char* src);
void SetAuto(bool on);
void SetFullRate(bool on);
void SetRenderKls(bool on);
void SetAutoLinux(const char* lx);
void RegisterClips();
bool Open();
void OpenAtBoot();
bool Active();
bool IsOpen();
bool WantsFrame();
void Prepare();
bool DrawsWithoutKls();
void Render(bool may_prepare);
void PumpInput();
}

namespace {

// small helpers
int sl(const char* s) { int n = 0; if (s) while (s[n]) n++; return n; }
void scpy(char* d, const char* s, int mx) {
    if (!d || mx < 1) return;
    int i = 0;
    if (s) while (s[i] && i < mx - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}
void scat(char* d, const char* s, int mx) {
    int n = sl(d), i = 0;
    if (s) while (s[i] && n < mx - 1) d[n++] = s[i++];
    d[n] = 0;
}
bool seq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
bool starts(const char* s, const char* p) {
    if (!s || !p) return false;
    while (*p) if (*s++ != *p++) return false;
    return true;
}
// a buffer that held a password: zeroed so the compiler cannot drop it
void wipe(void* p, int n) { volatile char* v = (volatile char*)p; for (int i = 0; i < n; i++) v[i] = 0; }
// messages from the installer service start lowercase; the screens use sentence case
void cap1(char* s) { if (s && *s >= 'a' && *s <= 'z') *s = (char)(*s - 32); }
void utoa(uint64_t v, char* out) {
    char t[24]; int n = 0;
    if (!v) t[n++] = '0';
    while (v) { t[n++] = (char)('0' + v % 10); v /= 10; }
    int p = 0;
    while (n) out[p++] = t[--n];
    out[p] = 0;
}
void fmt_size(uint64_t b, char* out, int mx) {
    const uint64_t K = 1024, M = K * K, G = M * K, T = G * K;
    uint64_t unit = 1; const char* u = " B";
    if (b >= T) { unit = T; u = " TB"; }
    else if (b >= G) { unit = G; u = " GB"; }
    else if (b >= M) { unit = M; u = " MB"; }
    else if (b >= K) { unit = K; u = " KB"; }
    uint64_t v = b / unit;
    // one decimal under 100 of the large units: a 1.9 TB disk is not "1 TB" and the 7.1 GB
    // partition is not "7 GB"
    uint64_t tenth = 0;
    if (unit >= G && v < 100) {
        tenth = ((b % unit) * 10 + unit / 2) / unit;
        if (tenth >= 10) { tenth = 0; v++; }
    }
    char n[24]; utoa(v, n);
    scpy(out, n, mx);
    if (tenth) { char d[3] = { '.', (char)('0' + tenth), 0 }; scat(out, d, mx); }
    scat(out, u, mx);
}
// a disk model without the padding identify leaves
void model_cpy(char* d, const char* s, int mx) {
    scpy(d, s, mx);
    int n = sl(d);
    while (n > 0 && (d[n - 1] == ' ' || d[n - 1] == '\t')) d[--n] = 0;
}

float clamp01(float t) { return t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t); }
float ease_out(float t) { t = clamp01(t); float u = 1.0f - t; return 1.0f - u * u * u; }
float ease_in(float t) { t = clamp01(t); return t * t * t; }
float ease_io(float t) { t = clamp01(t); return t < 0.5f ? 4.0f * t * t * t : 1.0f - (2.0f - 2.0f * t) * (2.0f - 2.0f * t) * (2.0f - 2.0f * t) / 2.0f; }
float smooth(float e0, float e1, float x) { float t = clamp01((x - e0) / (e1 - e0)); return t * t * (3.0f - 2.0f * t); }
int iround(float v) { return v < 0.0f ? (int)(v - 0.5f) : (int)(v + 0.5f); }
float lerpf(float a, float b, float t) { return a + (b - a) * t; }
// sqrtss: a hardware square root instead of a newton loop, which took most of a
// 2560x1600 frame.
inline float fsqrt(float x) { return x > 0.0f ? __builtin_sqrtf(x) : 0.0f; }
float fsin(float x) { return WMMotion::Sin(x); }
float fcos(float x) { return WMMotion::Cos(x); }
float fexp_neg(float x) { return x <= 0.0f ? 1.0f : WMMotion::Exp(-x); }   // e^-x, x >= 0

// a spring's step response from rest, 0 -> 1 at time t (s): `resp` is the
// period, `zeta` the damping (1 = no overshoot). stateless, so every staggered
// item can ask for its own time.
float spring01(float t, float resp, float zeta) {
    if (t <= 0.0f) return 0.0f;
    float w0 = 6.2831853f / resp;
    if (zeta >= 0.999f) return 1.0f - fexp_neg(w0 * t) * (1.0f + w0 * t);
    float wd = w0 * fsqrt(1.0f - zeta * zeta);
    float e = fexp_neg(zeta * w0 * t);
    return 1.0f - e * (fcos(wd * t) + (zeta * w0 / wd) * fsin(wd * t));
}

// palette: picked off the clips (sky, cloud, grass, her sweater)
const uint32_t INK   = 0x2B2838;   // deep violet grey, the text on panels
const uint32_t INK2  = 0x575170;
const uint32_t INK3  = 0x8A85A0;
const uint32_t ROSE  = 0xE2A0B3;   // her sweater: the kurono segment
const uint32_t ROSE2 = 0xC9809A;
const uint32_t SAGE  = 0x9CBA93;   // the grass: the efi partition
const uint32_t SAGE2 = 0x6E9A6A;
const uint32_t LAV   = 0xA59FC2;   // the sky: other systems
const uint32_t MIST  = 0xC9C4D3;
const uint32_t LXBLUE = 0x8DB3CF;  // the river under the bridge: the linux partition
const uint32_t WARN  = 0xB25E3E;   // terracotta, not neon
const uint32_t AMBER = 0xC98F3E;
const uint32_t WARM  = 0xFFF5E8;   // the bar's light
const uint32_t NIGHT = 0x29233D;   // the halo under white text
// the accent: violet into rose, the glowing things (primary button, the
// selected card, the focus ring, the step pill). white text on it stays above
// 3.8:1 at both ends.
const uint32_t ACC_A = 0x7A63C9;
const uint32_t ACC_B = 0xC4618C;
const uint32_t ACC   = 0x9F62AB;
const uint32_t GLOW_A = 0xB9A3FF;  // the light the accent throws
const uint32_t GLOW_B = 0xFF9EC4;

// frame target
uint32_t* T = nullptr;
int TP = 0, TW = 0, TH = 0;
float S = 1.0f;          // layout scale, 1 = 1920x1080
int g_alpha = 255;       // the item fade, multiplies every draw
int g_ox = 0, g_oy = 0;  // the item offset, added to every draw
bool g_layer = false;    // drawing into a premultiplied layer (the captured page)

inline int sc(float v) { return iround(v * S); }
inline int A(int a) { int v = a * g_alpha / 255; return v < 0 ? 0 : (v > 255 ? 255 : v); }

// over: on the frame the result is opaque; on a layer the colour is
// premultiplied and the alpha accumulates, so the same draw code fills both
inline void blend(uint32_t* d, uint32_t rgb, int a) {
    if (a <= 0) return;
    if (a >= 255) { *d = 0xFF000000u | rgb; return; }
    uint32_t dv = *d;
    uint32_t inv = 255u - (uint32_t)a;
    uint32_t rb = ((rgb & 0xFF00FFu) * (uint32_t)a + (dv & 0xFF00FFu) * inv + 0x800080u) >> 8;
    uint32_t g = ((rgb & 0x00FF00u) * (uint32_t)a + (dv & 0x00FF00u) * inv + 0x008000u) >> 8;
    uint32_t al = g_layer ? (uint32_t)a + (((dv >> 24) * inv + 127u) / 255u) : 255u;
    *d = (al << 24) | (rb & 0xFF00FFu) | (g & 0x00FF00u);
}
uint32_t mix(uint32_t a, uint32_t b, int t) {   // t 0 = a, 255 = b
    if (t <= 0) return a & 0xFFFFFFu;
    if (t >= 255) return b & 0xFFFFFFu;
    uint32_t inv = 255u - (uint32_t)t;
    uint32_t rb = ((a & 0xFF00FFu) * inv + (b & 0xFF00FFu) * (uint32_t)t + 0x800080u) >> 8;
    uint32_t g = ((a & 0x00FF00u) * inv + (b & 0x00FF00u) * (uint32_t)t + 0x008000u) >> 8;
    return (rb & 0xFF00FFu) | (g & 0x00FF00u);
}
uint32_t mixf(uint32_t a, uint32_t b, float t) { return mix(a, b, iround(clamp01(t) * 255.0f)); }

void fill(int x, int y, int w, int h, uint32_t rgb, int alpha) {
    int a = A(alpha);
    if (a <= 0) return;
    x += g_ox; y += g_oy;
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > TW ? TW : x + w, y1 = y + h > TH ? TH : y + h;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t* r = T + (size_t)yy * TP;
        for (int xx = x0; xx < x1; xx++) blend(r + xx, rgb, a);
    }
}

// signed distance to a rounded box centred at 0 (half sizes hx, hy)
inline float sdbox(float px, float py, float hx, float hy, float r) {
    float qx = (px < 0 ? -px : px) - (hx - r), qy = (py < 0 ? -py : py) - (hy - r);
    float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
    float in = qx > qy ? qx : qy;
    return fsqrt(ox * ox + oy * oy) + (in < 0 ? in : 0) - r;
}

// anti-aliased rounded rect, flat or with a left-to-right gradient. corners
// per pixel, the rest flat spans
void rrect_g(int x, int y, int w, int h, int r, uint32_t c0, uint32_t c1, int alpha) {
    int a = A(alpha);
    if (a <= 0 || w <= 0 || h <= 0) return;
    x += g_ox; y += g_oy;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    bool grad = c0 != c1;
    float hx = w * 0.5f, hy = h * 0.5f, cx = x + hx, cy = y + hy;
    int y0 = y < 0 ? 0 : y, y1 = y + h > TH ? TH : y + h;
    int x0c = x < 0 ? 0 : x, x1c = x + w > TW ? TW : x + w;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t* row = T + (size_t)yy * TP;
        bool band = yy < y + r || yy >= y + h - r;
        for (int xx = x0c; xx < x1c; xx++) {
            uint32_t c = grad ? mix(c0, c1, (xx - x) * 255 / (w > 1 ? w - 1 : 1)) : c0;
            if (!band || (xx >= x + r && xx < x + w - r)) { blend(row + xx, c, a); continue; }
            float d = sdbox(xx + 0.5f - cx, yy + 0.5f - cy, hx, hy, (float)r);
            float cov = clamp01(0.5f - d);
            if (cov > 0.0f) blend(row + xx, c, iround(cov * a));
        }
    }
}
void rrect(int x, int y, int w, int h, int r, uint32_t rgb, int alpha) { rrect_g(x, y, w, h, r, rgb, rgb, alpha); }

// a ring of width t along the inside of a rounded rect: corners per pixel,
// the straight edges as spans
void routline(int x, int y, int w, int h, int r, float t, uint32_t rgb, int alpha) {
    int a = A(alpha);
    if (a <= 0 || w <= 2 || h <= 2) return;
    x += g_ox; y += g_oy;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    float hx = w * 0.5f, hy = h * 0.5f, cx = x + hx, cy = y + hy;
    int band = (int)t + 2;
    int y0 = y < 0 ? 0 : y, y1 = y + h > TH ? TH : y + h;
    int ti = (int)t, ta = iround((t - (float)ti) * a);
    for (int yy = y0; yy < y1; yy++) {
        uint32_t* row = T + (size_t)yy * TP;
        bool corner_rows = yy < y + r || yy >= y + h - r;
        if (!corner_rows) {
            // left and right edges: t full pixels plus a fractional one
            for (int k = 0; k <= ti; k++) {
                int al = k < ti ? a : ta;
                int xl = x + k, xr = x + w - 1 - k;
                if (xl >= 0 && xl < TW) blend(row + xl, rgb, al);
                if (xr >= 0 && xr < TW && xr != xl) blend(row + xr, rgb, al);
            }
            continue;
        }
        bool edge_row = yy < y + band || yy >= y + h - band;
        for (int xx = (x < 0 ? 0 : x); xx < x + w && xx < TW; xx++) {
            bool in_corner = xx < x + r || xx >= x + w - r;
            if (!in_corner) {
                if (!edge_row) { xx = x + w - r - 1; continue; }
                int k = yy < y + band ? yy - y : y + h - 1 - yy;
                if (k < ti) blend(row + xx, rgb, a);
                else if (k == ti) blend(row + xx, rgb, ta);
                continue;
            }
            float d = sdbox(xx + 0.5f - cx, yy + 0.5f - cy, hx, hy, (float)r);
            float cov = clamp01(0.5f - d) * clamp01(0.5f + d + t);
            if (cov > 0.0f) blend(row + xx, rgb, iround(cov * a));
        }
    }
}

void circle(float cx, float cy, float rad, uint32_t rgb, int alpha) {
    int a = A(alpha);
    if (a <= 0 || rad <= 0) return;
    cx += g_ox; cy += g_oy;
    int y0 = (int)(cy - rad - 1), y1 = (int)(cy + rad + 2), x0 = (int)(cx - rad - 1), x1 = (int)(cx + rad + 2);
    float in2 = (rad - 1.0f) > 0 ? (rad - 1.0f) * (rad - 1.0f) : 0.0f;
    for (int yy = y0 < 0 ? 0 : y0; yy < y1 && yy < TH; yy++) {
        uint32_t* row = T + (size_t)yy * TP;
        for (int xx = x0 < 0 ? 0 : x0; xx < x1 && xx < TW; xx++) {
            float dx = xx + 0.5f - cx, dy = yy + 0.5f - cy;
            float d2 = dx * dx + dy * dy;
            if (d2 < in2) { blend(row + xx, rgb, a); continue; }
            float cov = clamp01(rad - fsqrt(d2) + 0.5f);
            if (cov > 0.0f) blend(row + xx, rgb, iround(cov * a));
        }
    }
}

// one of the built-in user pictures, round. painted once, 128 a side, four samples a pixel
void picture(float cx, float cy, float rad, int id, int alpha) {
    static uint32_t* art[AvatarArt::COUNT];
    const int N = 128;
    if (!AvatarArt::Is(id)) return;
    uint32_t*& p = art[id - AvatarArt::FIRST];
    if (!p) { p = (uint32_t*)KernelHeap::Alloc((size_t)N * N * 4u); if (!p) return; AvatarArt::Paint(p, N, id); }
    int a = A(alpha);
    if (a <= 0 || rad <= 0) return;
    cx += g_ox; cy += g_oy;
    const float k = (float)N / (2.0f * rad);
    int y0 = (int)(cy - rad - 1), y1 = (int)(cy + rad + 2), x0 = (int)(cx - rad - 1), x1 = (int)(cx + rad + 2);
    for (int yy = y0 < 0 ? 0 : y0; yy < y1 && yy < TH; yy++) {
        uint32_t* row = T + (size_t)yy * TP;
        for (int xx = x0 < 0 ? 0 : x0; xx < x1 && xx < TW; xx++) {
            float dx = xx + 0.5f - cx, dy = yy + 0.5f - cy, cov = clamp01(rad - fsqrt(dx * dx + dy * dy) + 0.5f);
            if (cov <= 0.0f) continue;
            uint32_t r = 0, g = 0, b = 0;
            for (int q = 0; q < 4; q++) {
                int sx = (int)((dx + rad + (q & 1 ? 0.25f : -0.25f)) * k), sy = (int)((dy + rad + (q & 2 ? 0.25f : -0.25f)) * k);
                sx = sx < 0 ? 0 : (sx >= N ? N - 1 : sx); sy = sy < 0 ? 0 : (sy >= N ? N - 1 : sy);
                uint32_t c = p[sy * N + sx]; r += (c >> 16) & 255; g += (c >> 8) & 255; b += c & 255;
            }
            blend(row + xx, ((r >> 2) << 16) | ((g >> 2) << 8) | (b >> 2), iround(cov * a));
        }
    }
}

void ring(float cx, float cy, float rad, float t, uint32_t rgb, int alpha) {
    int a = A(alpha);
    if (a <= 0 || rad <= 0) return;
    cx += g_ox; cy += g_oy;
    int y0 = (int)(cy - rad - 1), y1 = (int)(cy + rad + 2), x0 = (int)(cx - rad - 1), x1 = (int)(cx + rad + 2);
    for (int yy = y0 < 0 ? 0 : y0; yy < y1 && yy < TH; yy++) {
        uint32_t* row = T + (size_t)yy * TP;
        for (int xx = x0 < 0 ? 0 : x0; xx < x1 && xx < TW; xx++) {
            float dx = xx + 0.5f - cx, dy = yy + 0.5f - cy;
            float d = fsqrt(dx * dx + dy * dy);
            float cov = clamp01(rad - d + 0.5f) * clamp01(d - (rad - t) + 0.5f);
            if (cov > 0.0f) blend(row + xx, rgb, iround(cov * a));
        }
    }
}

// a stroke of round dots from a to b, the first `k` of it (the check mark)
void stroke(float ax, float ay, float bx, float by, float k, float rad, uint32_t rgb, int alpha) {
    float dx = bx - ax, dy = by - ay;
    float len = fsqrt(dx * dx + dy * dy);
    int n = (int)(len / (rad * 0.6f)) + 1;
    int m = (int)(n * clamp01(k));
    for (int i = 0; i <= m; i++) {
        float t = (float)i / (float)n;
        circle(ax + dx * t, ay + dy * t, rad, rgb, alpha);
    }
}

// soft rects: glows and shadows from cached falloff tiles
// the falloff outside a rounded rect is (1 - d/blur)^2 at distance d. it only
// depends on (r, blur): one corner tile and one edge profile serve every size,
// so a glow costs one blend per pixel of its band. a few sizes are live at once
// (panel, buttons, cards, the bar).
struct SoftTile { int r, b, n; uint8_t* corner; uint8_t* edge; uint32_t used; };
const int NSOFT = 32;
SoftTile g_soft[NSOFT];
uint32_t g_soft_tick = 0;

SoftTile* soft_tile(int r, int b) {
    g_soft_tick++;
    int lru = 0;
    for (int i = 0; i < NSOFT; i++) {
        if (g_soft[i].corner && g_soft[i].r == r && g_soft[i].b == b) { g_soft[i].used = g_soft_tick; return &g_soft[i]; }
        if (g_soft[i].used < g_soft[lru].used) lru = i;
    }
    SoftTile& t = g_soft[lru];
    if (t.corner) KernelHeap::Free(t.corner);
    if (t.edge) KernelHeap::Free(t.edge);
    t.corner = t.edge = nullptr;
    int n = r + b;
    if (n <= 0 || b <= 0) return nullptr;
    t.corner = (uint8_t*)KernelHeap::Alloc((size_t)n * n);
    t.edge = (uint8_t*)KernelHeap::Alloc((size_t)b);
    if (!t.corner || !t.edge) {
        if (t.corner) KernelHeap::Free(t.corner);
        if (t.edge) KernelHeap::Free(t.edge);
        t.corner = t.edge = nullptr;
        return nullptr;
    }
    t.r = r; t.b = b; t.n = n; t.used = g_soft_tick;
    // corner: (i, j) counts outward from the arc's centre
    for (int j = 0; j < n; j++)
        for (int i = 0; i < n; i++) {
            float d = fsqrt((i + 0.5f) * (i + 0.5f) + (j + 0.5f) * (j + 0.5f)) - (float)r;
            float f = d < 0.0f ? 1.0f : 1.0f - clamp01(d / (float)b);
            t.corner[j * n + i] = (uint8_t)iround(f * f * 255.0f);
        }
    for (int k = 0; k < b; k++) {
        float f = 1.0f - clamp01((k + 0.5f) / (float)b);
        t.edge[k] = (uint8_t)iround(f * f * 255.0f);
    }
    return &t;
}

// the glow (or shadow, dy > 0) of a rounded rect. hole = nothing inside the
// rect (glass panels must not darken under their own shadow). `mod` (may be
// null) scales the alpha by the direction from the centre, for the drifting
// rim lights: called per row or column on the edges, per pixel on corners.
typedef float (*SoftMod)(float u, float v, void* ctx);
void soft_m(int x, int y, int w, int h, int r, int b, int dy, uint32_t rgb, int alpha, bool hole,
            SoftMod mod, void* mctx) {
    int a = A(alpha);
    if (a <= 0 || b <= 0 || w <= 0 || h <= 0) return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    SoftTile* t = soft_tile(r, b);
    if (!t) return;
    x += g_ox; y += g_oy + dy;
    int n = t->n;
    float hx = w * 0.5f, hy = h * 0.5f, cx = x + hx, cy = y + hy;
    auto put = [&](int px, int py, int v, float m) {
        if (px < 0 || py < 0 || px >= TW || py >= TH || v <= 0) return;
        int al = (v * a + 127) / 255;
        if (m < 1.0f) al = iround(al * m);
        blend(T + (size_t)py * TP + px, rgb, al);
    };
    auto md = [&](int px, int py) -> float { return mod ? mod((px + 0.5f - cx) / hx, (py + 0.5f - cy) / hy, mctx) : 1.0f; };
    // corners
    int ccx[4] = { x + r - 1, x + w - r, x + r - 1, x + w - r };
    int ccy[4] = { y + r - 1, y + r - 1, y + h - r, y + h - r };
    int sx[4] = { -1, 1, -1, 1 }, sy[4] = { -1, -1, 1, 1 };
    for (int c = 0; c < 4; c++) {
        // the corner's mod, once (the corners are small)
        float mc = md(ccx[c] + sx[c] * (n / 2), ccy[c] + sy[c] * (n / 2));
        for (int j = 0; j < n; j++) {
            int py = ccy[c] + sy[c] * j;
            if (py < 0 || py >= TH) continue;
            for (int i = 0; i < n; i++) {
                if (i < r && j < r) {
                    // inside the arc: skip (the rect's own fill covers it when
                    // not a hole); the arc's edge is the rect's
                    float dd = (i + 0.5f) * (i + 0.5f) + (j + 0.5f) * (j + 0.5f);
                    if (dd < (float)(r * r)) continue;
                }
                put(ccx[c] + sx[c] * i, py, t->corner[j * n + i], mc);
            }
        }
    }
    // edges: top / bottom per column, left / right per row
    for (int xx = x + r; xx < x + w - r; xx++) {
        if (xx < 0 || xx >= TW) continue;
        float mt = md(xx, y), mb = md(xx, y + h);
        for (int k = 0; k < b; k++) {
            put(xx, y - 1 - k, t->edge[k], mt);
            put(xx, y + h + k, t->edge[k], mb);
        }
    }
    for (int yy = y + r; yy < y + h - r; yy++) {
        if (yy < 0 || yy >= TH) continue;
        float ml = md(x, yy), mr = md(x + w, yy);
        for (int k = 0; k < b; k++) {
            put(x - 1 - k, yy, t->edge[k], ml);
            put(x + w + k, yy, t->edge[k], mr);
        }
    }
    if (!hole) {
        // the inside at full strength (small things: a button's own glow)
        int sa = g_ox, sb = g_oy;
        g_ox = 0; g_oy = 0;
        rrect(x, y, w, h, r, rgb, alpha);
        g_ox = sa; g_oy = sb;
    }
}
void soft(int x, int y, int w, int h, int r, int b, int dy, uint32_t rgb, int alpha, bool hole) {
    soft_m(x, y, w, h, r, b, dy, rgb, alpha, hole, nullptr, nullptr);
}

// text: inter regular (0) and semibold (1) from the stb glue
struct Glyph { uint32_t key; unsigned char* bmp; int w, h, xo, yo, adv; };
const int GC = 1024;
Glyph g_gc[GC];
int g_gc_used = 0;

void gc_flush() {
    for (int i = 0; i < GC; i++) { if (g_gc[i].key && g_gc[i].bmp) tt_free_bitmap(g_gc[i].bmp); g_gc[i].key = 0; g_gc[i].bmp = nullptr; }
    g_gc_used = 0;
}
float qpx(float px) { return (float)((int)(px * 4.0f + 0.5f)) * 0.25f; }
Glyph* glyph(int face, float px, unsigned cp) {
    float pq = qpx(px);
    uint32_t q = (uint32_t)(pq * 4.0f) & 0x1FFFu;
    uint32_t key = ((uint32_t)(face + 1) << 29) | (q << 16) | (cp & 0xFFFFu);
    uint32_t hsh = (key * 2654435761u) >> 22;   // 10 bits
    for (int i = 0; i < GC; i++) {
        Glyph& g = g_gc[(hsh + (uint32_t)i) & (GC - 1)];
        if (g.key == key) return &g;
        if (!g.key) {
            if (g_gc_used > GC * 3 / 4) { gc_flush(); return glyph(face, px, cp); }
            int w = 0, h = 0, xo = 0, yo = 0, ad = 0;
            unsigned char* b = tt_raster_face(face, cp, pq, &w, &h, &xo, &yo, &ad);
            g.key = key; g.bmp = b; g.w = w; g.h = h; g.xo = xo; g.yo = yo; g.adv = ad;
            g_gc_used++;
            return &g;
        }
    }
    gc_flush();
    return glyph(face, px, cp);
}
unsigned next_cp(const char*& p) {
    unsigned char c = (unsigned char)*p;
    if (c < 0x80) { p++; return c; }
    unsigned cp = 0; int n = 0;
    if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 1; }
    else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 2; }
    else { cp = c & 0x07; n = 3; }
    p++;
    while (n-- && (*p & 0xC0) == 0x80) cp = (cp << 6) | (*p++ & 0x3F);
    return cp;
}
int measure(int face, float px, const char* s) {
    int pen = 0; unsigned prev = 0;
    for (const char* p = s; p && *p;) {
        unsigned cp = next_cp(p);
        Glyph* g = glyph(face, px, cp);
        if (prev) pen += tt_kern_face(face, prev, cp, qpx(px));
        pen += g->adv;
        prev = cp;
    }
    return (pen + 32) >> 6;
}
int ascent(int face, float px) { return tt_ascent_face(face, qpx(px)); }

// draws into the target, or (mask != null) the coverage into an a8 mask
int text_run(int face, int x, int top, float px, const char* s, uint32_t rgb, int alpha,
             uint8_t* mask = nullptr, int mw = 0, int mh = 0) {
    int a = mask ? 255 : A(alpha);
    if (!mask) { x += g_ox; top += g_oy; }
    int base = top + ascent(face, px);
    int pen = x * 64; unsigned prev = 0;
    for (const char* p = s; p && *p;) {
        unsigned cp = next_cp(p);
        Glyph* g = glyph(face, px, cp);
        if (prev) pen += tt_kern_face(face, prev, cp, qpx(px));
        if (g->bmp && a > 0) {
            int ox = ((pen + 32) >> 6) + g->xo, oy = base + g->yo;
            int W = mask ? mw : TW, H = mask ? mh : TH;
            for (int yy = 0; yy < g->h; yy++) {
                int ty = oy + yy;
                if (ty < 0 || ty >= H) continue;
                const unsigned char* br = g->bmp + (size_t)yy * g->w;
                for (int xx = 0; xx < g->w; xx++) {
                    int tx = ox + xx;
                    if (tx < 0 || tx >= W || !br[xx]) continue;
                    if (mask) { uint8_t& m = mask[(size_t)ty * mw + tx]; if (br[xx] > m) m = br[xx]; }
                    else blend(T + (size_t)ty * TP + tx, rgb, (br[xx] * a + 127) / 255);
                }
            }
        }
        pen += g->adv;
        prev = cp;
    }
    return ((pen + 32) >> 6) - x;
}
int text(int face, int x, int top, float px, const char* s, uint32_t rgb, int alpha) {
    return text_run(face, x, top, px, s, rgb, alpha);
}
void text_c(int face, int cx, int top, float px, const char* s, uint32_t rgb, int alpha) {
    text(face, cx - measure(face, px, s) / 2, top, px, s, rgb, alpha);
}

// word wrap into at most `maxl` lines of `maxw` px; returns the line count
int wrap(int face, float px, const char* s, int maxw, char lines[][160], int maxl) {
    int n = 0;
    char cur[160]; cur[0] = 0;
    const char* p = s;
    while (*p && n < maxl) {
        while (*p == ' ') p++;
        if (!*p) break;
        char word[96]; int wn = 0;
        while (*p && *p != ' ' && wn < 95) word[wn++] = *p++;
        word[wn] = 0;
        char trial[160];
        scpy(trial, cur, 160);
        if (trial[0]) scat(trial, " ", 160);
        scat(trial, word, 160);
        if (cur[0] && measure(face, px, trial) > maxw) {
            scpy(lines[n++], cur, 160);
            scpy(cur, word, 160);
        } else {
            scpy(cur, trial, 160);
        }
    }
    if (cur[0] && n < maxl) scpy(lines[n++], cur, 160);
    return n;
}
int para(int face, int x, int top, float px, float lh, const char* s, int maxw, uint32_t rgb, int alpha, int maxl = 6) {
    char lines[8][160];
    int n = wrap(face, px, s, maxw, lines, maxl > 8 ? 8 : maxl);
    for (int i = 0; i < n; i++) text(face, x, top + iround(i * lh), px, lines[i], rgb, alpha);
    return iround(n * lh);
}

// glowing text: an a8 mask, blurred twice, cached per string
void box_blur_a8(uint8_t* m, int w, int h, int rad, uint8_t* tmp) {
    if (rad < 1) return;
    int n = 2 * rad + 1;
    for (int pass = 0; pass < 3; pass++) {
        for (int y = 0; y < h; y++) {
            uint8_t* r = m + (size_t)y * w;
            int acc = 0;
            for (int i = -rad; i <= rad; i++) acc += r[i < 0 ? 0 : (i >= w ? w - 1 : i)];
            for (int x = 0; x < w; x++) {
                tmp[x] = (uint8_t)(acc / n);
                int ad = x + rad + 1, rm = x - rad;
                acc += r[ad >= w ? w - 1 : ad] - r[rm < 0 ? 0 : rm];
            }
            memcpy(r, tmp, (size_t)w);
        }
        for (int x = 0; x < w; x++) {
            int acc = 0;
            for (int i = -rad; i <= rad; i++) acc += m[(size_t)(i < 0 ? 0 : (i >= h ? h - 1 : i)) * w + x];
            for (int y = 0; y < h; y++) {
                tmp[y] = (uint8_t)(acc / n);
                int ad = y + rad + 1, rm = y - rad;
                acc += m[(size_t)(ad >= h ? h - 1 : ad) * w + x] - m[(size_t)(rm < 0 ? 0 : rm) * w + x];
            }
            for (int y = 0; y < h; y++) m[(size_t)y * w + x] = tmp[y];
        }
    }
}

struct GlowText {
    char str[200];
    int face; float px; float scale;
    int w, h, pad, tw;
    uint8_t* sharp; uint8_t* soft; uint8_t* wide;   // the text, a close glow, a wide halo
};

void glow_free(GlowText& g) {
    if (g.sharp) KernelHeap::Free(g.sharp);
    if (g.soft) KernelHeap::Free(g.soft);
    if (g.wide) KernelHeap::Free(g.wide);
    g.sharp = g.soft = g.wide = nullptr;
    g.str[0] = 0;
}

bool glow_build(GlowText& g, int face, float px, const char* s) {
    if (g.sharp && g.face == face && g.px == px && g.scale == S && seq(g.str, s)) return true;
    glow_free(g);
    scpy(g.str, s, sizeof(g.str));
    g.face = face; g.px = px; g.scale = S;
    g.tw = measure(face, px, s);
    g.pad = sc(26.0f);
    g.w = g.tw + 2 * g.pad;
    g.h = iround(px * 1.5f) + 2 * g.pad;
    size_t n = (size_t)g.w * (size_t)g.h;
    g.sharp = (uint8_t*)KernelHeap::Alloc(n);
    g.soft = (uint8_t*)KernelHeap::Alloc(n);
    g.wide = (uint8_t*)KernelHeap::Alloc(n);
    uint8_t* tmp = (uint8_t*)KernelHeap::Alloc((size_t)(g.w > g.h ? g.w : g.h));
    if (!g.sharp || !g.soft || !g.wide || !tmp) { if (tmp) KernelHeap::Free(tmp); glow_free(g); return false; }
    memset(g.sharp, 0, n);
    text_run(face, g.pad, g.pad, px, s, 0, 255, g.sharp, g.w, g.h);
    memcpy(g.soft, g.sharp, n);
    memcpy(g.wide, g.sharp, n);
    box_blur_a8(g.soft, g.w, g.h, sc(3.0f) < 1 ? 1 : sc(3.0f), tmp);
    box_blur_a8(g.wide, g.w, g.h, sc(9.0f) < 2 ? 2 : sc(9.0f), tmp);
    KernelHeap::Free(tmp);
    return true;
}

void mask_draw(const uint8_t* m, int w, int h, int x, int y, uint32_t rgb, int alpha, int gain) {
    int a = A(alpha);
    if (a <= 0 || !m) return;
    x += g_ox; y += g_oy;
    for (int yy = 0; yy < h; yy++) {
        int ty = y + yy;
        if (ty < 0 || ty >= TH) continue;
        const uint8_t* r = m + (size_t)yy * w;
        uint32_t* d = T + (size_t)ty * TP;
        for (int xx = 0; xx < w; xx++) {
            int tx = x + xx;
            if (tx < 0 || tx >= TW || !r[xx]) continue;
            int v = r[xx] * gain / 256;
            if (v > 255) v = 255;
            blend(d + tx, rgb, (v * a + 127) / 255);
        }
    }
}

// white text that glows, with a faint dark halo under it so it holds on the
// bright grass and sky. x is the text's left, y its top.
void glow_draw(GlowText& g, int x, int y, int alpha, uint32_t rgb = 0xFFFFFF, uint32_t halo = NIGHT) {
    if (!g.sharp) return;
    int gx = x - g.pad, gy = y - g.pad;
    mask_draw(g.wide, g.w, g.h, gx, gy, halo, alpha * 50 / 100, 640);
    mask_draw(g.soft, g.w, g.h, gx, gy, rgb, alpha * 45 / 100, 420);
    mask_draw(g.sharp, g.w, g.h, gx, gy, rgb, alpha, 256);
}

// the background: the clip's picture or the soft gradients
// a build without clips (KURONO_SETUP_VIDEO=0, the daily kernel) shows the
// scenes' own colours instead: the grass (lavender sky, cream cloud, sage)
// and, on the account step, the bridge (dusk under the deck, the warm
// horizon, the dark slope).
float g_scene_mix = 0.0f;   // 0 grass, 1 bridge: the gradient fallback's crossfade
uint32_t grad3(float t, const uint32_t* c, const float* at, int n) {
    if (t <= at[0]) return c[0];
    for (int i = 1; i < n; i++)
        if (t < at[i]) return mixf(c[i - 1], c[i], ease_io((t - at[i - 1]) / (at[i] - at[i - 1])));
    return c[n - 1];
}
uint32_t grad_at(int y) {
    static const uint32_t gc[4] = { 0xDCD6EC, 0xF3E9E1, 0xE9E4D6, 0xBFD0B6 };
    static const float ga[4] = { 0.0f, 0.45f, 0.62f, 1.0f };
    static const uint32_t bc[5] = { 0x2D2E42, 0x424256, 0xB3AAA4, 0x6F7876, 0x3B474F };
    static const float ba[5] = { 0.0f, 0.30f, 0.55f, 0.80f, 1.0f };
    float t = TH > 1 ? (float)y / (float)(TH - 1) : 0.0f;
    uint32_t a = grad3(t, gc, ga, 4);
    if (g_scene_mix > 0.004f) a = mixf(a, grad3(t, bc, ba, 5), g_scene_mix);
    return a;
}

// the darkening under the bar (a scrim toward the bottom and a soft oval where
// the words sit), folded into the background pass: one write per pixel, not a
// copy and then two blends over a third of the screen.
struct BgJob {
    const uint32_t* px; int pw, ph; int fade;
    int scrim_y0, scrim_a;            // rows from y0 down darken up to scrim_a
    int ov_cx, ov_cy, ov_rx, ov_ry, ov_a;
};
void bg_rows(void* ctx, int ya, int yb, bool) {
    const BgJob& j = *(const BgJob*)ctx;
    for (int y = ya; y < yb; y++) {
        uint32_t* d = T + (size_t)y * TP;
        bool pic = j.px != nullptr;
        if (pic) {
            int sy = j.ph == TH ? y : (int)((int64_t)y * j.ph / TH);
            const uint32_t* s = j.px + (size_t)sy * j.pw;
            if (j.pw == TW && j.fade >= 255) memcpy(d, s, (size_t)TW * 4);
            else {
                uint32_t g = grad_at(y);
                for (int x = 0; x < TW; x++) {
                    uint32_t c = j.pw == TW ? s[x] : s[(int64_t)x * j.pw / TW];
                    d[x] = 0xFF000000u | (j.fade >= 255 ? (c & 0xFFFFFFu) : mix(g, c & 0xFFFFFFu, j.fade));
                }
            }
        } else {
            uint32_t c = 0xFF000000u | grad_at(y);
            for (int x = 0; x < TW; x++) d[x] = c;
        }
        // the darkening
        int ra = 0;
        if (j.scrim_a > 0 && y >= j.scrim_y0) {
            float t = (float)(y - j.scrim_y0) / (float)(TH - j.scrim_y0);
            ra = iround(t * t * (3.0f - 2.0f * t) * j.scrim_a);
        }
        int ox0 = 0, ox1 = 0; float oyf = 0.0f;
        if (j.ov_a > 0 && j.ov_ry > 0 && y >= j.ov_cy - j.ov_ry && y < j.ov_cy + j.ov_ry) {
            float dy = (float)(y - j.ov_cy) / (float)j.ov_ry;
            oyf = dy * dy;
            float span = fsqrt(1.0f - oyf);
            ox0 = j.ov_cx - (int)(span * j.ov_rx); ox1 = j.ov_cx + (int)(span * j.ov_rx);
            if (ox0 < 0) ox0 = 0;
            if (ox1 > TW) ox1 = TW;
        }
        if (ra <= 0 && ox1 <= ox0) continue;
        float inv_rx2 = j.ov_rx > 0 ? 1.0f / ((float)j.ov_rx * (float)j.ov_rx) : 0.0f;
        for (int x = 0; x < TW; x++) {
            int a = ra;
            if (x >= ox0 && x < ox1) {
                float dx = (float)(x - j.ov_cx);
                float f = 1.0f - (dx * dx * inv_rx2 + oyf);
                if (f > 0.0f) a += iround(f * f * j.ov_a);
            }
            if (a <= 0) continue;
            // ordered dither on the alpha: no bands in the slow ramp
            a += ((x ^ y) & 1);
            uint32_t dv = d[x];
            uint32_t inv = 255u - (uint32_t)a;
            uint32_t rb = ((NIGHT & 0xFF00FFu) * (uint32_t)a + (dv & 0xFF00FFu) * inv + 0x800080u) >> 8;
            uint32_t g = ((NIGHT & 0x00FF00u) * (uint32_t)a + (dv & 0x00FF00u) * inv + 0x008000u) >> 8;
            d[x] = 0xFF000000u | (rb & 0xFF00FFu) | (g & 0x00FF00u);
        }
    }
}
void draw_background(const uint32_t* px, int pw, int ph, int fade, float scrim) {
    BgJob j;
    j.px = px; j.pw = pw; j.ph = ph; j.fade = fade;
    j.scrim_y0 = (int)(TH * 0.55f);
    j.scrim_a = iround(scrim * 84.0f);
    j.ov_cx = TW / 2; j.ov_cy = TH - sc(120.0f); j.ov_rx = (int)(TW * 0.42f); j.ov_ry = sc(170.0f);
    j.ov_a = iround(scrim * 70.0f);
    // half the rows on an idle ap when one is free (ui/ap_help.h)
    if (!WMMotion::ParallelRows(bg_rows, &j, 0, TH)) bg_rows(&j, 0, TH, false);
}

// frosted glass: the frame under it, shrunk, blurred, lightened
// the lift toward warm white is applied to the small copy (it is linear, so it
// commutes with the scale back up), with a little more at the top: glass lit
// from above. the write-back interpolates each small row pair once, then one
// mix per pixel.
uint32_t* g_fz = nullptr;     // the small blurred copy
uint32_t* g_fzt = nullptr;
uint32_t* g_fzr = nullptr;    // one interpolated small row
size_t g_fz_cap = 0;

struct FrostJob { int x, y, w, h, r, a, bx0, by0, sw, sh; };
const int F_FROST = 8;
uint32_t* g_fzr_ap = nullptr;   // the ap side's interpolated row
void frost_rows(void* ctx, int ya, int yb, bool ap) {
    const FrostJob& j = *(const FrostJob*)ctx;
    uint32_t* rowbuf = ap ? g_fzr_ap : g_fzr;
    float hx = j.w * 0.5f, hy = j.h * 0.5f, cx = j.x + hx, cy = j.y + hy;
    for (int yy = ya; yy < yb; yy++) {
        uint32_t* d = T + (size_t)yy * TP;
        int fyq = ((yy - j.by0) * 256) / F_FROST - 128;
        if (fyq < 0) fyq = 0;
        int j0 = fyq >> 8, fy = fyq & 255;
        if (j0 >= j.sh - 1) { j0 = j.sh - 2; fy = 255; }
        const uint32_t* r0 = g_fz + (size_t)j0 * j.sw;
        const uint32_t* r1 = r0 + j.sw;
        for (int i = 0; i < j.sw; i++) rowbuf[i] = mix(r0[i], r1[i], fy);
        bool band = yy < j.y + j.r || yy >= j.y + j.h - j.r;
        int x0 = j.x < 0 ? 0 : j.x, x1 = j.x + j.w > TW ? TW : j.x + j.w;
        for (int xx = x0; xx < x1; xx++) {
            int cov = 255;
            if (band && (xx < j.x + j.r || xx >= j.x + j.w - j.r)) {
                float dd = sdbox(xx + 0.5f - cx, yy + 0.5f - cy, hx, hy, (float)j.r);
                cov = iround(clamp01(0.5f - dd) * 255.0f);
                if (cov <= 0) continue;
            }
            int fxq = ((xx - j.bx0) * 256) / F_FROST - 128;
            if (fxq < 0) fxq = 0;
            int i0 = fxq >> 8, fx = fxq & 255;
            if (i0 >= j.sw - 1) { i0 = j.sw - 2; fx = 255; }
            uint32_t c = mix(rowbuf[i0], rowbuf[i0 + 1], fx);
            int al = cov * j.a / 255;
            if (al >= 255) d[xx] = 0xFF000000u | c;
            else blend(d + xx, c, al);
        }
    }
}

void frost(int x, int y, int w, int h, int r, int alpha) {
    const int F = 8;
    int a = A(alpha);
    if (a <= 0 || w < 16 || h < 16) return;
    x += g_ox; y += g_oy;
    int sw = w / F + 3, sh = h / F + 3;
    size_t need = (size_t)sw * (size_t)sh;
    if (need > g_fz_cap) {
        if (g_fz) KernelHeap::Free(g_fz);
        if (g_fzt) KernelHeap::Free(g_fzt);
        if (g_fzr) KernelHeap::Free(g_fzr);
        if (g_fzr_ap) KernelHeap::Free(g_fzr_ap);
        g_fz = (uint32_t*)KernelHeap::Alloc(need * 4);
        g_fzt = (uint32_t*)KernelHeap::Alloc(need * 4 + 64 * 4);
        g_fzr = (uint32_t*)KernelHeap::Alloc(need * 4 + 64 * 4);
        g_fzr_ap = (uint32_t*)KernelHeap::Alloc(need * 4 + 64 * 4);
        g_fz_cap = (g_fz && g_fzt && g_fzr && g_fzr_ap) ? need : 0;
        if (!g_fz_cap) return;
    }
    // shrink: average F x F blocks, the block grid starts one block out
    int bx0 = x - F, by0 = y - F;
    for (int j = 0; j < sh; j++) {
        for (int i = 0; i < sw; i++) {
            uint32_t sr = 0, sg = 0, sb = 0, n = 0;
            for (int yy = 0; yy < F; yy += 2) {
                int ty = by0 + j * F + yy;
                if (ty < 0) ty = 0;
                if (ty >= TH) ty = TH - 1;
                const uint32_t* row = T + (size_t)ty * TP;
                for (int xx = 0; xx < F; xx += 2) {
                    int tx = bx0 + i * F + xx;
                    if (tx < 0) tx = 0;
                    if (tx >= TW) tx = TW - 1;
                    uint32_t c = row[tx];
                    sr += (c >> 16) & 255; sg += (c >> 8) & 255; sb += c & 255; n++;
                }
            }
            g_fz[(size_t)j * sw + i] = ((sr / n) << 16) | ((sg / n) << 8) | (sb / n);
        }
    }
    // blur the small copy: two box passes of radius 2 each way
    for (int pass = 0; pass < 2; pass++) {
        for (int j = 0; j < sh; j++) {
            uint32_t* rw = g_fz + (size_t)j * sw;
            for (int i = 0; i < sw; i++) {
                uint32_t r_ = 0, g_ = 0, b_ = 0;
                for (int k = -2; k <= 2; k++) {
                    int ii = i + k < 0 ? 0 : (i + k >= sw ? sw - 1 : i + k);
                    uint32_t c = rw[ii];
                    r_ += (c >> 16) & 255; g_ += (c >> 8) & 255; b_ += c & 255;
                }
                g_fzt[i] = ((r_ / 5) << 16) | ((g_ / 5) << 8) | (b_ / 5);
            }
            memcpy(rw, g_fzt, (size_t)sw * 4);
        }
        for (int i = 0; i < sw; i++) {
            for (int j = 0; j < sh; j++) {
                uint32_t r_ = 0, g_ = 0, b_ = 0;
                for (int k = -2; k <= 2; k++) {
                    int jj = j + k < 0 ? 0 : (j + k >= sh ? sh - 1 : j + k);
                    uint32_t c = g_fz[(size_t)jj * sw + i];
                    r_ += (c >> 16) & 255; g_ += (c >> 8) & 255; b_ += c & 255;
                }
                g_fzt[j] = ((r_ / 5) << 16) | ((g_ / 5) << 8) | (b_ / 5);
            }
            for (int j = 0; j < sh; j++) g_fz[(size_t)j * sw + i] = g_fzt[j];
        }
    }
    // the lift: warm white, 172 at the top down to 138 at the bottom
    const uint32_t lift = 0xFBF8F6;
    for (int j = 0; j < sh; j++) {
        int la = 172 - (34 * j) / (sh > 1 ? sh - 1 : 1);
        uint32_t* rw = g_fz + (size_t)j * sw;
        for (int i = 0; i < sw; i++) rw[i] = mix(rw[i], lift, la);
    }
    // write back, half the rows on an idle ap
    FrostJob j;
    j.x = x; j.y = y; j.w = w; j.h = h; j.r = r; j.a = a; j.bx0 = bx0; j.by0 = by0; j.sw = sw; j.sh = sh;
    int ya = y < 0 ? 0 : y, yb = y + h > TH ? TH : y + h;
    if (yb > ya && !WMMotion::ParallelRows(frost_rows, &j, ya, yb)) frost_rows(&j, ya, yb, false);
}

// the panel's lights
// two soft lights travel round the glass's edge, a rose one one way and a
// lavender one the other, slow (17 s and 23 s a turn). `u, v` is the
// direction from the centre in half sizes.
struct Lobe { float lx, ly, base, gain; };
float lobe_mod(float u, float v, void* ctx) {
    const Lobe& L = *(const Lobe*)ctx;
    float len = fsqrt(u * u + v * v);
    if (len < 1e-4f) return L.base;
    float c = (u * L.lx + v * L.ly) / len;
    if (c <= 0.0f) return L.base;
    return L.base + L.gain * c * c * c;
}

// the rim: a hairline of light round the glass, brighter where a light passes
void rim(int x, int y, int w, int h, int r, float t_s, int alpha) {
    int a = A(alpha);
    if (a <= 0) return;
    float th1 = t_s * 6.2831853f / 17.0f, th2 = 3.14159265f - t_s * 6.2831853f / 23.0f;
    float l1x = fcos(th1), l1y = fsin(th1), l2x = fcos(th2), l2y = fsin(th2);
    int px = x + g_ox, py = y + g_oy;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    float hx = w * 0.5f, hy = h * 0.5f, cx = px + hx, cy = py + hy;
    auto lit = [&](float fx, float fy) -> int {
        float u = (fx - cx) / hx, v = (fy - cy) / hy;
        float len = fsqrt(u * u + v * v);
        float m = 0.0f;
        if (len > 1e-4f) {
            float c1 = (u * l1x + v * l1y) / len, c2 = (u * l2x + v * l2y) / len;
            float a1 = c1 > 0 ? c1 * c1 * c1 * c1 : 0.0f, a2 = c2 > 0 ? c2 * c2 * c2 * c2 : 0.0f;
            m = a1 > a2 ? a1 : a2;
        }
        // brighter along the top: the glass is lit from above
        float top = fy < cy ? 0.25f * (cy - fy) / hy : 0.0f;
        return iround((0.30f + 0.70f * m + top) * a);
    };
    int y0 = py < 0 ? 0 : py, y1 = py + h > TH ? TH : py + h;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t* row = T + (size_t)yy * TP;
        bool crow = yy < py + r || yy >= py + h - r;
        if (!crow) {
            if (px >= 0 && px < TW) blend(row + px, 0xFFFFFF, lit((float)px, (float)yy));
            int xr = px + w - 1;
            if (xr >= 0 && xr < TW) blend(row + xr, 0xFFFFFF, lit((float)xr, (float)yy));
            continue;
        }
        bool erow = yy < py + 2 || yy >= py + h - 2;
        for (int xx = (px < 0 ? 0 : px); xx < px + w && xx < TW; xx++) {
            bool corner = xx < px + r || xx >= px + w - r;
            if (!corner) {
                if (!erow) { xx = px + w - r - 1; continue; }
                int k = yy < py + 2 ? yy - py : py + h - 1 - yy;
                if (k == 0) blend(row + xx, 0xFFFFFF, lit((float)xx, (float)yy));
                else if (k == 1 && yy < py + 2) blend(row + xx, 0xFFFFFF, lit((float)xx, (float)yy) / 3);
                continue;
            }
            float d = sdbox(xx + 0.5f - cx, yy + 0.5f - cy, hx, hy, (float)r);
            float cov = clamp01(0.5f - d) * clamp01(0.5f + d + 1.2f);
            if (cov > 0.0f) blend(row + xx, 0xFFFFFF, iround(cov * lit((float)xx, (float)yy)));
        }
    }
}

// the panel: shadow, the two drifting glows round it, the glass, the rim
void glass_panel(int x, int y, int w, int h, int r, float t_s, int alpha) {
    if (alpha <= 0) return;
    float th1 = t_s * 6.2831853f / 17.0f, th2 = 3.14159265f - t_s * 6.2831853f / 23.0f;
    float breathe = 0.86f + 0.14f * fsin(t_s * 6.2831853f / 6.5f);
    soft(x, y, w, h, r, sc(46.0f), sc(16.0f), NIGHT, alpha * 40 / 255, true);
    Lobe l1 = { fcos(th1), fsin(th1), 0.18f, 0.82f };
    Lobe l2 = { fcos(th2), fsin(th2), 0.18f, 0.82f };
    int ga = iround(alpha * 74 / 255 * breathe);
    soft_m(x, y, w, h, r, sc(34.0f), 0, 0xFFC2D9, ga, true, lobe_mod, &l1);
    soft_m(x, y, w, h, r, sc(34.0f), 0, 0xC7BAFF, ga, true, lobe_mod, &l2);
    frost(x, y, w, h, r, alpha);
    rim(x, y, w, h, r, t_s, iround(alpha * 0.86f));
}

// the clips
struct ClipInfo { const char* path; int w, h; const uint8_t* s; const uint8_t* e; };
ClipInfo g_clips[2];          // 0 the grass, 1 the bridge
char g_override[128] = "";
bool g_classic = false;
int  g_mirror = 2;        // several screens: 0 the machine's own layout (kurono.setup.mirror=0), 1 one picture scaled to each (=scale), 2 each screen draws the setup at its own size
bool g_auto = false;
bool g_fullrate = false;
bool g_render_kls = false;   // kurono.setup.kls=1: draw the frame under kls like the desktop
bool g_v1 = false;           // kurono.setup.look=v1: the look before the redesign
int  g_acct_mode = 1;        // kurono.setup.account=0 off, 1 on, test = filled by the auto driver
volatile bool g_active = false;
bool g_open_at_boot = false;
bool g_firstboot_req = false;   // OpenFirstBoot: the next open is the first boot's
// arrows and esc from the input manager's event stream (KeyEvent): a press is
// counted even when it is over before the next frame looks
volatile int g_kq[5];           // up, down, left, right, esc
volatile bool g_kq_live = false;  // events arrive: the latches are the source
bool key_hit(int slot, Key k) {
    if (!__atomic_load_n(&g_kq_live, __ATOMIC_ACQUIRE)) return Keyboard::IsKeyPressed(k);
    int n = __atomic_load_n(&g_kq[slot], __ATOMIC_ACQUIRE);
    if (n <= 0) return false;
    __atomic_sub_fetch(&g_kq[slot], 1, __ATOMIC_ACQ_REL);
    return true;
}

void set_clip(int i, const char* path, int w, int h, const uint8_t* s, const uint8_t* e) {
    if (!s || !e || e <= s || i < 0 || i > 1) return;
    g_clips[i] = ClipInfo{ path, w, h, s, e };
}
char g_fb_clip[2][24];       // the first boot: the clips the installer copied to the KURONO root
const char* clip_path(int scene) {
    if (scene == 0 && g_override[0]) return g_override;
    if (scene >= 0 && scene <= 1 && g_fb_clip[scene][0]) return g_fb_clip[scene];
    if (scene < 0 || scene > 1 || !g_clips[scene].s) return nullptr;
    return g_clips[scene].path;
}

// facts
const int MAX_FACTS = 160;
const char* g_fact[MAX_FACTS];
int g_nfacts = 0;
int g_order[MAX_FACTS];
int g_order_at = 0;
char* g_fact_buf = nullptr;
int g_fade_ms = 800, g_hold_ms = 6000, g_gap_ms = 60000, g_first_ms = 3500;
uint32_t g_rng = 0x9E3779B9u;

uint32_t rnd() { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return g_rng; }

void shuffle_facts(int avoid_first) {
    for (int i = 0; i < g_nfacts; i++) g_order[i] = i;
    for (int i = g_nfacts - 1; i > 0; i--) { int j = (int)(rnd() % (uint32_t)(i + 1)); int t = g_order[i]; g_order[i] = g_order[j]; g_order[j] = t; }
    // the next round does not start with the fact that just went
    if (g_nfacts > 1 && g_order[0] == avoid_first) { int t = g_order[0]; g_order[0] = g_order[1]; g_order[1] = t; }
    g_order_at = 0;
}

int parse_int(const char* s) { int v = 0; while (*s == ' ') s++; while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0'); return v; }

void load_facts() {
    if (g_fact_buf) return;
    int n = (int)(g_setup_facts_end - g_setup_facts);
    if (n <= 0) return;
    g_fact_buf = (char*)KernelHeap::Alloc((size_t)n + 1);
    if (!g_fact_buf) return;
    memcpy(g_fact_buf, g_setup_facts, (size_t)n);
    g_fact_buf[n] = 0;
    char* p = g_fact_buf;
    while (*p && g_nfacts < MAX_FACTS) {
        char* line = p;
        while (*p && *p != '\n') p++;
        if (*p) *p++ = 0;
        int ln = sl(line);
        while (ln > 0 && (line[ln - 1] == '\r' || line[ln - 1] == ' ' || line[ln - 1] == '\t')) line[--ln] = 0;
        while (*line == ' ' || *line == '\t') line++;
        if (!*line || *line == '#') continue;
        if (*line == '@') {   // @fade 800, @hold 6000, @gap 60000, @first 3500
            if (starts(line, "@fade ")) g_fade_ms = parse_int(line + 6);
            else if (starts(line, "@hold ")) g_hold_ms = parse_int(line + 6);
            else if (starts(line, "@gap ")) g_gap_ms = parse_int(line + 5);
            else if (starts(line, "@first ")) g_first_ms = parse_int(line + 7);
            continue;
        }
        if (sl(line) > 190) line[190] = 0;
        g_fact[g_nfacts++] = line;
    }
    if (g_fade_ms < 100) g_fade_ms = 100;
    if (g_hold_ms < 1000) g_hold_ms = 1000;
    SerialLogger::Log("[setup] facts: ");
    SerialLogger::LogDec(g_nfacts);
    SerialLogger::Log("\r\n");
}

// the disk worker: asks the installer service off the gui thread
enum { REQ_LIST = 1, REQ_PLAN = 2, REQ_START = 4, REQ_FWPLAN = 8, REQ_LINUX = 16, REQ_ACCT_CREATE = 32,
       REQ_WIFI_SCAN = 64, REQ_WIFI_CONN = 128, REQ_GPTINSPECT = 256, REQ_GPTREPAIR = 512 };
volatile uint32_t g_req = 0;
volatile uint32_t g_busy = 0;
Spinlock g_res_lock;
int g_req_disk = 0;
uint32_t g_req_conv = 0, g_req_keep = 0, g_req_os = 0;
KinList g_res_list;
volatile uint32_t g_list_seq = 0;
int g_list_rc = -1;
KinPlan g_res_plan;
volatile uint32_t g_plan_seq = 0;
int g_plan_rc = -1;
KinReply g_res_start;
volatile uint32_t g_start_seq = 0;
int g_start_rc = -1;
bool g_worker_up = false;
// the linux page: the firmware this machine needs (a pci walk, so on the worker)
volatile uint32_t g_fw_seq = 0;
int g_res_fw_n = 0;
uint64_t g_res_fw_bytes = 0;
char g_res_fw_line[96];
// after the install: open the new partition, then start the downloads
int g_req_lx = 0;               // 0 none, 1 alpine, 2 debian
bool g_req_fw = false;
uint64_t g_req_part_lo = 0, g_req_part_hi = 0;
volatile uint32_t g_lx_seq = 0;
int g_lx_rc = -1;               // 0 started, 1 not this partition (no nvme / another one), 2 refused
char g_lx_why[160];
// the account (first boot): the worker makes it with UserManager (the kdf
// takes a moment) and signs in once with it to check it. the plaintext lives
// in g_req_pw from the press of Continue until then, and is wiped.
char g_req_user[32], g_req_name[48], g_req_pw[64];
int  g_req_avatar = 0;
volatile uint32_t g_acreate_seq = 0;
int  g_acreate_rc = -1;

// wi-fi on the first boot's network page: scan, and join with a password
// that is wiped once handed over
char g_req_ssid[40], g_req_wpw[64];
volatile uint32_t g_wifi_seq = 0;
int g_wifi_rc = 0;
// gpt repair: inspect the selected disk's two table copies and repair them
GptRepair::Info g_res_gi;
int g_gi_res_disk = -1;
volatile uint32_t g_gi_seq = 0;
int g_gi_rc = -1;
GptRepair::Fingerprint g_req_fp;
char g_gr_why[192];
int g_gr_rc = -1;
volatile uint32_t g_gr_seq = 0;
// the first boot's answers, applied by the finish step
char g_tz_name[40] = "UTC";   // an IANA name fits: the longest in tzdb 2026b is 32 chars
char g_lang_name[16] = "en_US";

[[noreturn]] void worker_entry() {
    static KinList l;
    static KinPlan pl;
    for (;;) {
        uint32_t r = __atomic_exchange_n(&g_req, 0u, __ATOMIC_ACQ_REL);
        if (r) __atomic_store_n(&g_busy, 1u, __ATOMIC_RELEASE);
        // the service calls ran on the gui thread under kls before (the kui
        // app); keep it so: the disk scan reads ahci/usb disks, the admin gate
        // writes its grants. the prompt lets kls go while it waits.
        bool kls = r && Scheduler::SchedV2();
        if (kls) LinuxSyscall::LayerLock();
        if (r & REQ_LIST) {
            memset(&l, 0, sizeof(l));
            int rc = InstallerService::List(&l);
            { SpinLockGuard g(g_res_lock); g_res_list = l; g_list_rc = rc; }
            __atomic_add_fetch(&g_list_seq, 1u, __ATOMIC_RELEASE);
        }
        if (r & REQ_PLAN) {
            int disk;
            { SpinLockGuard g(g_res_lock); disk = g_req_disk; }
            memset(&pl, 0, sizeof(pl));
            int rc = InstallerService::Plan(disk, 0, &pl);
            { SpinLockGuard g(g_res_lock); g_res_plan = pl; g_plan_rc = rc; }
            __atomic_add_fetch(&g_plan_seq, 1u, __ATOMIC_RELEASE);
        }
        if (r & REQ_START) {
            KinReq q;
            memset(&q, 0, sizeof(q));
            q.magic = KIN_MAGIC;
            q.kind = KIN_START;
            q.confirm = KIN_CONFIRM;
            { SpinLockGuard g(g_res_lock); q.disk = g_req_disk; q.convert_ack = g_req_conv; q.keep_ack = g_req_keep; q.os_ack = g_req_os; }
            KinReply rep;
            memset(&rep, 0, sizeof(rep));
            // the same gate as the kui app: an in-kernel client, uid 1000, so
            // the administrator prompt comes up (it may block here)
            int rc = InstallerService::Start(q, 0, 1000, &rep);
            { SpinLockGuard g(g_res_lock); g_res_start = rep; g_start_rc = rc; }
            __atomic_add_fetch(&g_start_seq, 1u, __ATOMIC_RELEASE);
        }
        if (r & REQ_FWPLAN) {
            uint64_t b = 0; char line[96]; line[0] = 0;
            int n = LinuxGet::FirmwarePlan(&b, line, sizeof(line));
            { SpinLockGuard g(g_res_lock); g_res_fw_n = n; g_res_fw_bytes = b; scpy(g_res_fw_line, line, sizeof(g_res_fw_line)); }
            __atomic_add_fetch(&g_fw_seq, 1u, __ATOMIC_RELEASE);
        }
        if (r & REQ_LINUX) {
            int lx; bool fw; uint64_t lo, hi;
            { SpinLockGuard g(g_res_lock); lx = g_req_lx; fw = g_req_fw; lo = g_req_part_lo; hi = g_req_part_hi; }
            // the live session found no KURONO partition at boot; the one just
            // made becomes its disk log and root-file store, but only when it is
            // exactly the partition this install wrote (nvme only)
            DiskLog::Reopen();   // a reinstall closed the old one
            if (!DiskLog::Ready()) { if (DiskLog::FindKuronoWindow()) DiskLog::Init(); }
            uint64_t plo = 0, pend = 0;
            int rc = 1;
            char why[160]; why[0] = 0;
            if (DiskLog::PartitionRange(&plo, &pend) && DiskLog::LbaSize() &&
                plo * DiskLog::LbaSize() == lo && pend * DiskLog::LbaSize() == hi) {
                uint32_t fl = (lx ? (uint32_t)LinuxGet::F_GUEST : 0u) | (fw ? (uint32_t)LinuxGet::F_FIRMWARE : 0u);
                rc = LinuxGet::Start(lx == 2 ? VMHost::DISTRO_DEBIAN : VMHost::DISTRO_ALPINE, fl, why, sizeof(why)) ? 0 : 2;
            } else {
                scpy(why, "the new partition is not one this session can write to (not nvme, or another KURONO partition is open)", sizeof(why));
                SerialLogger::Log("[setup] linux: ");
                SerialLogger::Log(why);
                SerialLogger::Log("\r\n");
            }
            { SpinLockGuard g(g_res_lock); g_lx_rc = rc; scpy(g_lx_why, why, sizeof(g_lx_why)); }
            __atomic_add_fetch(&g_lx_seq, 1u, __ATOMIC_RELEASE);
        }
        if (r & REQ_GPTINSPECT) {
            int disk; { SpinLockGuard g(g_res_lock); disk = g_req_disk; }
            static GptRepair::Info gi;
            memset(&gi, 0, sizeof(gi));
            int rc = InstallerService::GptInspect(disk, &gi);
            { SpinLockGuard g(g_res_lock); g_res_gi = gi; g_gi_rc = rc; g_gi_res_disk = disk; }
            __atomic_add_fetch(&g_gi_seq, 1u, __ATOMIC_RELEASE);
        }
        if (r & REQ_GPTREPAIR) {
            int disk; GptRepair::Fingerprint fp;
            { SpinLockGuard g(g_res_lock); disk = g_req_disk; fp = g_req_fp; }
            static GptRepair::Info gi;
            memset(&gi, 0, sizeof(gi));
            char why[192]; why[0] = 0;
            // the setup boot is trusted by the service for peer pid 0
            bool ok = InstallerService::GptRepairNow(disk, fp, &gi, why, sizeof(why), 0, 1000);
            { SpinLockGuard g(g_res_lock); g_res_gi = gi; g_gr_rc = ok ? 0 : -1; scpy(g_gr_why, why, sizeof(g_gr_why)); g_gi_res_disk = disk; }
            __atomic_add_fetch(&g_gr_seq, 1u, __ATOMIC_RELEASE);
        }
        if (r & REQ_WIFI_SCAN) {
            WiFi::Enable();
            WiFi::Scan();
            __atomic_add_fetch(&g_wifi_seq, 1u, __ATOMIC_RELEASE);
        }
        if (r & REQ_WIFI_CONN) {
            char ssid[40], wpw[64];
            {
                SpinLockGuard g(g_res_lock);
                scpy(ssid, g_req_ssid, sizeof(ssid));
                memcpy(wpw, g_req_wpw, sizeof(wpw));
                wipe(g_req_wpw, sizeof(g_req_wpw));
            }
            wpw[sizeof(wpw) - 1] = 0;
            bool ok = WiFi::Connect(ssid, wpw);
            wipe(wpw, sizeof(wpw));
            { SpinLockGuard g(g_res_lock); g_wifi_rc = ok ? 1 : -1; }
            __atomic_add_fetch(&g_wifi_seq, 1u, __ATOMIC_RELEASE);
        }
        if (r & REQ_ACCT_CREATE) {
            // the first boot's account: made here (kvfs, under kls), checked by
            // signing in with it once, kept in KURONO.KFS by the finish step
            char user[32], name[48], pw[64];
            int av;
            {
                SpinLockGuard g(g_res_lock);
                scpy(user, g_req_user, sizeof(user));
                scpy(name, g_req_name, sizeof(name));
                memcpy(pw, g_req_pw, sizeof(pw));
                wipe(g_req_pw, sizeof(g_req_pw));
                av = g_req_avatar;
            }
            pw[sizeof(pw) - 1] = 0;
            int pwn = 0;
            while (pw[pwn]) pwn++;
            int rc = -1;
            if (pwn >= 6) {   // a wiped or short password makes no account
                UserManager::Init();
                User u;
                memset(&u, 0, sizeof(u));
                scpy(u.username, user, sizeof(u.username));
                scpy(u.display_name, name[0] ? name : user, sizeof(u.display_name));
                u.avatar_id = av;
                u.is_admin = true;   // the machine's first account administers it
                scpy(u.timezone, g_tz_name, sizeof(u.timezone));
                scpy(u.language, g_lang_name, sizeof(u.language));
                // the first-boot setup makes the machine's FIRST account and
                // nothing else: with any account there it adds none (a forged
                // "pending" must not hand out an administrator). the one case it
                // accepts is its own account from an earlier try, by its password
                if (UserManager::FindByName(user)) {
                    rc = UserManager::Login(user, pw) ? 0 : -2;
                } else if (UserManager::GetUserCount() > 0) {
                    rc = -4;
                    SerialLogger::Log("[setup] account: refused, this machine has accounts already\r\n");
                } else if (UserManager::RegisterUser(u, pw)) {
                    rc = UserManager::Login(user, pw) ? 0 : -3;
                }
                UserManager::Logout();   // a check, not a session: nobody stays signed in
            }
            wipe(pw, sizeof(pw));
            SerialLogger::Log(rc == 0 ? "[setup] account: made and checked: " : "[setup] account: not made: ");
            SerialLogger::Log(user);
            SerialLogger::Log("\r\n");
            { SpinLockGuard g(g_res_lock); g_acreate_rc = rc; }
            __atomic_add_fetch(&g_acreate_seq, 1u, __ATOMIC_RELEASE);
        }
        if (kls) LinuxSyscall::LayerUnlock();
        if (r) __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
        Scheduler::SleepMs(r ? 5 : (g_active ? 30 : 250));   // rests once the setup is closed
    }
}

void worker_kick(uint32_t what) {
    if (!g_worker_up) {
        g_worker_up = true;
        if (!Scheduler::SpawnKernelProcess("setup-disk", worker_entry, PRIO_NORMAL, 256, 8192)) {
            SerialLogger::Log("[setup] disk worker spawn failed\r\n");
            g_worker_up = false;
            // nothing will take the request: no secret waits for it
            SpinLockGuard g(g_res_lock);
            wipe(g_req_pw, sizeof(g_req_pw));
            wipe(g_req_wpw, sizeof(g_req_wpw));
            if (what & REQ_ACCT_CREATE) { g_acreate_rc = -5; __atomic_add_fetch(&g_acreate_seq, 1u, __ATOMIC_RELEASE); }
            return;
        }
    }
    __atomic_or_fetch(&g_req, what, __ATOMIC_ACQ_REL);
}

// pages and state
// the installer's pages (the iso's setup boot), then the first boot's
enum Page { P_WELCOME = 0, P_DISKS, P_LAYOUT, P_CONFIRM, P_PROGRESS, P_DONE, P_ERROR, P_LINUX, P_ACCOUNT,
            P_HELLO, P_REGION, P_KEYS, P_NET, P_NAME, P_LOOK, P_FINISH, P_TZ, P_EASE, P_RESTORE, P_GPTREPAIR };
const char* const kPageName[] = { "welcome", "disks", "layout", "confirm", "progress", "done", "error", "linux", "account",
                                  "hello", "region", "keyboard", "network", "name", "appearance", "finish", "timezone", "ease", "restore", "gptrepair" };

enum Ctl { C_PRIMARY = 0, C_SECOND, C_RESCAN, C_ACK1, C_ACK2, C_ACK3, C_OPT0, C_OPT1, C_OPT2, C_FW, C_GFX, C_LATER,
           C_LXD0, C_LXD1, C_SZDN, C_SZUP, C_KDN, C_KUP, C_KALL, C_DDN, C_DUP, C_DALL, C_GAP0, C_GAPN = C_GAP0 + 5,
           // the shared ESP: where the boot files go (two cards), an ESP picker when
           // there are several, and the boot-entry tick box
           C_BOOT0, C_BOOT1, C_ESP0, C_ESPN = C_ESP0 + 4, C_BENTRY,
           C_F_NAME, C_F_USER, C_F_PW, C_F_PW2, C_F_PC, C_F_WIFI, C_F_TZ, C_AV0, C_LIST0 = C_AV0 + 8, C_DISK0 = C_LIST0 + 24,
           C_GPT_REPAIR = C_DISK0 + KIN_MAX_DISKS, C_GPT_ACK, C_N };
// a control's rect (for the hit test) and its animated states: hover, press,
// keyboard focus, selected. `fresh` = first frame on this page: the states
// start where they belong instead of animating in from zero.
struct CtlRect { int x, y, w, h; bool used, enabled, fresh; float hov, prs, foc, sel, sel_v, sel_t; };
CtlRect g_ctl[C_N];
CtlRect g_ctl_old[C_N];       // the page that just left, for its captured picture
CtlRect* g_cs = g_ctl;        // the set being drawn
int g_hover = -1, g_press = -1, g_focus = C_PRIMARY;
bool g_kbd = false;

int g_page = P_WELCOME;
uint32_t g_now = 0;           // this frame's time (ms)
uint32_t g_page_t0 = 0;
uint32_t g_open_t0 = 0;
uint32_t g_last_ms = 0;
int g_dir = 1;                // the page change's direction: 1 forward, -1 back

KinList g_list;
bool g_list_ok = false;
uint32_t g_list_seen = 0;
bool g_list_pending = false;
int g_sel = 0;
KinPlan g_plan;
bool g_plan_ok = false;
bool g_plan_pending = false;
uint32_t g_plan_seen = 0;
char g_err[192] = "";
bool g_ack_keep = false, g_ack_conv = false, g_ack_os = false;
// gpt repair page
GptRepair::Info g_gi;
int g_gpt_scroll = 0;
int gpt_rows() { return TH >= 1200 ? 10 : 6; }
bool g_gi_ok = false;
int  g_gi_disk = -1;
uint32_t g_gi_seen = 0;
bool g_gi_pending = false;
int  g_gr = 0;               // 0 details, 1 repairing, 2 result
bool g_gpt_ack = false;
bool g_gr_ok = false;
char g_gr_note[192] = "";
uint32_t g_gr_seen = 0;

bool g_start_pending = false;
uint32_t g_start_seen = 0;
bool g_started = false;
uint32_t g_started_t = 0;
KinStatus g_st;
uint32_t g_poll_t = 0;
float g_pct = 0.0f;           // shown percentage: a spring toward the real one, never past it
float g_pct_v = 0.0f;
bool g_done_seen = false;
uint32_t g_done_t = 0;

// video
bool g_live_welcome = false;   // kurono.livewelcome=1: the first page over a live desktop
bool g_from_live = false;      // kurono.setup.live=1: this installer sits beside a live system
bool g_skip_welcome = false;   // kurono.setup.go=1: "Install" was already said there
char g_prev_src[260] = "";   // KWP_PATH_MAX is 256
bool g_video_on = false;
uint32_t g_first_pic_t = 0;
int  g_scene_want = 0, g_scene_cur = 0;   // 0 grass, 1 bridge

// facts on screen
int g_fact_cur = -1;
uint32_t g_fact_t0 = 0;        // when the current fact began to fade in
uint32_t g_fact_next = 0;      // when the next one may start
GlowText g_gfact[2];           // two lines at most
int g_gfact_n = 0;
GlowText g_glabel[2], g_gpct, g_gmark;
int g_glabel_cur = 0;          // the stage label crossfades: [cur] comes in, the other goes
uint32_t g_glabel_t = 0;

uint32_t g_auto_t = 0;
int g_auto_step = 0;
int g_hold_page = -1;             // kurono.setup.hold=PAGE: the auto driver stays on that page

// the linux page and the downloads after the install
bool g_lx_page = true;           // LinuxGet::Enabled() when the setup opened
int  g_lx = 0;                   // 0 none, 1 alpine, 2 debian
bool g_lx_touched = false;       // the person picked; no more defaulting
bool g_fw_on = true;
volatile bool g_gfx_on = false;  // first boot: graphics pack tick box
bool g_gfx_touched = false;
bool g_fw_ready = false;
uint32_t g_fw_seen = 0;
int  g_fw_n = 0;
uint64_t g_fw_bytes = 0;
char g_fw_line[96] = "";
bool g_net_ok = false;
char g_net_line[96] = "";
uint32_t g_net_t = 0;
char g_auto_lx[16] = "none";     // kurono.setup.linux= for kurono.installer.auto=1
// where linux lives (the layout page): 0 a 3 GB file inside KURONO (default, as
// before), 1 its own KURONO-LINUX partition next to it, g_lxp_gb big
int  g_lxd = 0;
uint32_t g_lxp_gb = 32;
bool g_lxp_allowed = true;       // kurono.lxpart=0 clears it
bool g_auto_gptfix = false;       // kurono.setup.gptfix=1: the auto driver presses Repair on a damaged table
bool g_auto_reinst = false;       // kurono.setup.reinstall=1: the auto driver erases a whole install
int  g_auto_lxd = 0;             // kurono.setup.lxdisk= for kurono.installer.auto=1
uint32_t g_auto_lxp_gb = 32;
// the shared ESP (the layout page): 1 = also write \EFI\KURONO\ on an existing
// EFI system partition (the default when exactly one has room), 0 = only the
// KURONO partition. g_boot_esp_start: which ESP by its first lba (0 = the plan's
// pick). g_boot_touched: the person chose, stop defaulting.
int  g_boot = 0;
bool g_boot_touched = false;
uint64_t g_boot_esp_start = 0;
char g_auto_boot[8] = "";        // kurono.setup.boot=shared|own for kurono.installer.auto=1
bool g_plan_quiet = false;       // a re-plan for a changed linux disk: keep showing the last one
int  g_dl = 0;                   // 0 none, 1 asked the worker, 2 running, 3 finished
uint32_t g_lx_seen = 0;
uint32_t g_dl_t = 0, g_dl_poll = 0;
LinuxGet::Status g_ls;
float g_pct2 = 0.0f, g_pct2_v = 0.0f;
char g_dl_note[256] = "";
bool g_dl_ok = false;
GlowText g_grate;

// the two halves: the iso's setup boot installs and restarts; the
// installed system's first boot (SETUP.CFG pending) asks the rest and sets
// everything up. g_handoff: this install writes SETUP.CFG, so the account,
// the downloads and the settings happen on the first boot.
bool g_firstboot = false;
bool g_handoff = false;
// the account (first boot)
enum { ACCT_OFF = 0, ACCT_ASK, ACCT_CREATING, ACCT_SAVED, ACCT_FAILED };
bool g_acct_on = true;           // kurono.setup.firstboot=0 turns the hand-off off
int  g_acct = ACCT_OFF;
struct Field { char buf[64]; int len; int cap; uint32_t pop[64]; uint32_t edit_t; bool left; };
Field g_f[7];                    // name, username, password, confirm, the pc's name, the wi-fi password, the zone search
bool g_user_edited = false;      // set once the user types a username, so it stops following the name
int  g_avatar = 0;
WMMotion::Spring1 g_av_x;        // the selection ring's spring, in swatches
bool g_acct_tried = false;       // Continue was pressed once: show every hint
uint32_t g_acreate_seen = 0;
char g_acct_user[32] = "";       // what the done page names
bool g_acct_auto_filled = false;
int  g_ghost_pw = 0, g_ghost_st = -1;   // the leaving account page's dots and strength (no secret: lengths)

int  steps_n() { return g_firstboot ? 8 : (g_lx_page ? 1 : 0) + 3; }
int  step_of(int page) {
    if (g_firstboot) {
        switch (page) {
        case P_REGION: return 0;
        case P_TZ: return 1;
        case P_KEYS: return 2;
        case P_NET: return 3;
        case P_NAME: return 4;
        case P_LOOK: return 5;
        case P_EASE: return 6;
        case P_ACCOUNT: return 7;
        default: return -1;
        }
    }
    int o = g_lx_page ? 1 : 0;
    switch (page) {
    case P_LINUX: return 0;
    case P_DISKS: return o;
    case P_LAYOUT: return o + 1;
    case P_CONFIRM: return o + 2;
    default: return -1;
    }
}
bool want_dl() { return g_lx_page && (g_lx != 0 || (g_fw_on && g_fw_n > 0)); }
// the installer shows its network step only for a wireless radio with no link yet.
bool want_net_page() {
    return g_lx_page && !g_firstboot &&
           WiFi::DetectedLink() == WiFi::LINK_WIFI && !WiFi::IsLinkUp() &&
           !WiFi::WiredUp();
}
const char* lx_name(int lx) { return lx == 2 ? "Debian" : "Alpine"; }
bool acct_pending() { return g_acct >= ACCT_ASK && g_acct <= ACCT_CREATING; }

bool need_keep() { return g_plan.has_other_os || g_plan.parts_n > 0; }
bool ready() {
    return g_plan_ok && (!need_keep() || g_ack_keep) && (!g_plan.need_convert || g_ack_conv) &&
           (!g_plan.need_os_ack || g_ack_os);
}

void set_err(const char* why) {
    scpy(g_err, why && why[0] ? why : "Setup could not continue.", sizeof(g_err));
}

// the first boot's own work: downloads, settings, checks
// one kernel process, started when the first-boot setup opens. it downloads
// linux and the drivers while the person answers the questions, waits for
// the finish page, applies what was chosen, checks the system, saves, and
// marks SETUP.CFG done. the finish page shows each step as it goes.
enum { FBC_SETTINGS = 0, FBC_ACCOUNT, FBC_DRIVERS, FBC_LINUX, FBC_DISK, FBC_NET, FBC_GUEST, FBC_SAVE, FBC_N };
enum { FBS_WAIT = 0, FBS_RUN, FBS_OK, FBS_FAIL, FBS_SKIP };
struct FbCheck { const char* name; volatile int state; char note[96]; };
FbCheck g_fbc[FBC_N] = {
    { "Your settings", 0, "" }, { "Your account", 0, "" }, { "Drivers", 0, "" }, { "Linux", 0, "" },
    { "System files", 0, "" }, { "Network", 0, "" }, { "Linux starts", 0, "" }, { "Saving", 0, "" },
};
volatile int  g_fb_phase = 0;        // 0 idle, 1 downloading, 2 waiting for the answers, 3 checking, 4 done
volatile bool g_fb_apply = false;    // the finish page was reached
volatile bool g_fb_done_ok = false;  // SETUP.CFG is marked done
volatile bool g_fb_later = false;    // "Finish Later": stop the downloads
bool g_fb_up = false;
int  g_fb_distro = -1;               // the linux the installer chose (LXSETUP.CFG), -1 none
bool g_fb_fw = false;
char g_pc_name[64] = "kurono";       // the answer of the name page
void (*g_fb_apply_fn)() = nullptr;   // applies the settings (kls held), set by the pages' code

void fbc_set(int i, int st, const char* note) {
    if (i < 0 || i >= FBC_N) return;
    if (note) scpy(g_fbc[i].note, note, sizeof(g_fbc[i].note));
    __atomic_store_n(&g_fbc[i].state, st, __ATOMIC_RELEASE);
}

[[noreturn]] void fb_entry() {
    g_fb_phase = 1;
    // the downloads, while the questions are answered
    bool want_g = g_fb_distro >= 0, want_f = g_fb_fw;
    if (!want_g) fbc_set(FBC_LINUX, FBS_SKIP, "Not chosen");
    if (!want_f) fbc_set(FBC_DRIVERS, FBS_SKIP, "None needed");
    if (want_g || want_f) {
        if (want_g) fbc_set(FBC_LINUX, FBS_RUN, "Waiting for the network");
        if (want_f) fbc_set(FBC_DRIVERS, FBS_RUN, "Waiting for the network");
        char line[96];
        // the questions are still being answered, and one page connects the wi-fi: keep looking until
        // the finish page is there. from then on a pc without any link waits 5 s, one with a link
        // 90 s for the internet behind it.
        auto link_up = []() {
            int n = Network::GetInterfaceCount();
            NetworkInterface* nics = Network::GetInterfaces();
            for (int i = 0; nics && i < n; i++)
                if ((nics[i].type == NIC_ETHERNET || nics[i].type == NIC_WIFI) && nics[i].state == NIC_UP) return true;
            return false;
        };
        uint32_t t0 = 0;
        bool online = false;
        while (!(online = LinuxGet::Online(line, sizeof(line))) && !__atomic_load_n(&g_fb_later, __ATOMIC_ACQUIRE)) {
            if (__atomic_load_n(&g_fb_apply, __ATOMIC_ACQUIRE)) {
                uint32_t now = Timer::GetRealMs();
                if (!t0) t0 = now ? now : 1;
                if ((uint32_t)(now - t0) >= (link_up() ? 90000u : 5000u)) break;
            }
            Scheduler::SleepMs(500);
        }
        if (!online) {
            if (want_g) fbc_set(FBC_LINUX, FBS_FAIL, "No network. Download it later in Settings.");
            if (want_f) fbc_set(FBC_DRIVERS, FBS_FAIL, "No network. Download them later in Settings.");
        } else {
            char why[160]; why[0] = 0;
            uint32_t fl = (want_g ? (uint32_t)LinuxGet::F_GUEST : 0u) | (want_f ? (uint32_t)LinuxGet::F_FIRMWARE : 0u);
            if (Scheduler::SchedV2()) LinuxSyscall::LayerLock();
            bool ok = LinuxGet::Start(want_g ? g_fb_distro : VMHost::DISTRO_ALPINE, fl, why, sizeof(why));
            if (Scheduler::SchedV2()) LinuxSyscall::LayerUnlock();
            if (!ok) {
                SerialLogger::Log("[firstboot] downloads not started: "); SerialLogger::Log(why); SerialLogger::Log("\r\n");
                if (want_g) fbc_set(FBC_LINUX, FBS_FAIL, "Not downloaded. You can download it later in Settings.");
                if (want_f) fbc_set(FBC_DRIVERS, FBS_FAIL, "Not downloaded. You can download them later in Settings.");
            } else {
                // "Finish Later" on the finish page, or an hour at most, ends it:
                // linux can be finished from Settings
                LinuxGet::Status st;
                uint32_t t1 = Timer::GetRealMs();
                bool cancelled = false;
                for (;;) {
                    Scheduler::SleepMs(500);
                    LinuxGet::GetStatus(&st);
                    if (!st.running) break;
                    if (!cancelled && (__atomic_load_n(&g_fb_later, __ATOMIC_ACQUIRE) || (uint32_t)(Timer::GetRealMs() - t1) > 3600000u)) {
                        SerialLogger::Log("[firstboot] downloads: finish later\r\n");
                        LinuxGet::Cancel();
                        cancelled = true;
                        t1 = Timer::GetRealMs();
                    }
                    // a job that does not stop within a minute of the cancel is left
                    // behind: the setup goes on
                    if (cancelled && (uint32_t)(Timer::GetRealMs() - t1) > 60000u) {
                        SerialLogger::Log("[firstboot] downloads: did not stop, going on\r\n");
                        st.guest_ok = false; st.fw_ok = false;
                        break;
                    }
                }
                if (want_g) fbc_set(FBC_LINUX, st.guest_ok ? FBS_OK : FBS_FAIL,
                                    st.guest_ok ? (g_fb_distro == VMHost::DISTRO_DEBIAN ? "Debian is installed" : "Alpine is installed")
                                                : "Not finished. You can finish it later in Settings.");
                if (want_f) fbc_set(FBC_DRIVERS, st.fw_ok ? FBS_OK : FBS_FAIL,
                                    st.fw_ok ? "Installed" : "Some were not downloaded");
                if (st.detail[0] && !(st.guest_ok || !want_g)) { SerialLogger::Log("[firstboot] linux: "); SerialLogger::Log(st.detail); SerialLogger::Log("\r\n"); }
            }
        }
    }
    // the optional graphics pack, after Linux: skipped never blocks the setup
    if (g_fb_distro >= 0 && __atomic_load_n(&g_gfx_on, __ATOMIC_ACQUIRE) && GfxPack::Needed() &&
        !__atomic_load_n(&g_fb_later, __ATOMIC_ACQUIRE)) {
        GfxPack::Info gi = GfxPack::State();
        if (gi.phase != GfxPack::INSTALLED) {
            SerialLogger::Log("[firstboot] graphics: starting\r\n");
            if (GfxPack::Start()) {
                bool cancelled = false;
                uint32_t t1 = Timer::GetRealMs();
                for (;;) {
                    Scheduler::SleepMs(500);
                    gi = GfxPack::State();
                    if (gi.phase != GfxPack::DOWNLOADING) break;
                    if (!cancelled && (__atomic_load_n(&g_fb_later, __ATOMIC_ACQUIRE) ||
                                       (uint32_t)(Timer::GetRealMs() - t1) > 3600000u)) {
                        SerialLogger::Log("[firstboot] graphics: finish later\r\n");
                        GfxPack::Cancel();
                        cancelled = true; t1 = Timer::GetRealMs();
                    }
                    if (cancelled && (uint32_t)(Timer::GetRealMs() - t1) > 60000u) {
                        SerialLogger::Log("[firstboot] graphics: did not stop, going on\r\n");
                        break;
                    }
                }
                gi = GfxPack::State();
                SerialLogger::Log(gi.phase == GfxPack::INSTALLED ? "[firstboot] graphics: installed\r\n"
                                                                 : "[firstboot] graphics: not finished\r\n");
            }
        }
    }
    g_fb_phase = 2;
    while (!__atomic_load_n(&g_fb_apply, __ATOMIC_ACQUIRE)) Scheduler::SleepMs(100);
    g_fb_phase = 3;
    // the settings
    fbc_set(FBC_SETTINGS, FBS_RUN, nullptr);
    if (Scheduler::SchedV2()) LinuxSyscall::LayerLock();
    if (g_fb_apply_fn) g_fb_apply_fn();
    if (Scheduler::SchedV2()) LinuxSyscall::LayerUnlock();
    fbc_set(FBC_SETTINGS, FBS_OK, "Applied");
    // the system files the installer copied: each one's last 4 KiB read back (datafs: KURONO-DATA's superblock instead of KURONO.KFS)
    fbc_set(FBC_DISK, FBS_RUN, nullptr);
    {
        static const char* const all_names[] = { "BASH    ELF", "GIT     ELF", "CURL    ELF", "MUSLLIBCSO ", "KUITERM ELF",
                                                 "KUISETT ELF", "FONTS   TAR", "XKB     TAR", "KURONO  KFS", "KBOOT   CFG" };
        bool datafs_ok = false;
        if (DiskLog::Ready()) {
            char dstate[16];
            if (DiskLog::DataFsState(dstate, sizeof(dstate)) && seq(dstate, "ready")) {
                uint64_t dlo = 0, dend = 0;
                int ddev = -1;
                if (DiskLog::DataFsPartition(&dlo, &dend, &ddev) && ddev >= 0) {
                    uint8_t magic[2] = { 0, 0 };
                    uint32_t ss = DiskLog::LbaSize() ? DiskLog::LbaSize() : 512;
                    if (BlockDev::ReadBytes(ddev, dlo * (uint64_t)ss + 1024 + 56, 2, magic) &&
                        magic[0] == 0x53 && magic[1] == 0xEF)
                        datafs_ok = true;
                }
            }
        }
        static uint8_t buf[4096];
        int ok = 0, n = 0, bad = 0;
        for (unsigned i = 0; i < sizeof(all_names) / sizeof(all_names[0]); i++) {
            if (datafs_ok && seq(all_names[i], "KURONO  KFS")) continue;
            n++;
            const char* nm = all_names[i];
            uint64_t sz = 0;
            if (DiskLog::StatRootFile(nm, &sz) != 0 || !sz) { bad++; continue; }
            uint64_t off = sz > sizeof(buf) ? sz - sizeof(buf) : 0;
            int64_t got = DiskLog::ReadRootFileAt(nm, off, buf, sz - off);
            if (got == (int64_t)(sz - off)) ok++; else bad++;
        }
        if (datafs_ok) n++;   // the KURONO-DATA superblock counts as read back
        if (datafs_ok) ok++;
        char note[96], a[8], b[8];
        utoa((uint64_t)ok, a); utoa((uint64_t)n, b);
        scpy(note, a, sizeof(note)); scat(note, " of ", sizeof(note)); scat(note, b, sizeof(note)); scat(note, " read back", sizeof(note));
        fbc_set(FBC_DISK, bad ? FBS_FAIL : FBS_OK, note);
    }
    // the network
    {
        char line[96];
        bool on = LinuxGet::Online(line, sizeof(line));
        if (on) cap1(line);
        fbc_set(FBC_NET, on ? FBS_OK : FBS_SKIP, on ? line : "Not connected");
    }
    // the account: made by the account page's worker
    fbc_set(FBC_ACCOUNT, FBS_RUN, nullptr);
    for (int i = 0; i < 600 && __atomic_load_n(&g_acct, __ATOMIC_ACQUIRE) == ACCT_CREATING; i++) Scheduler::SleepMs(100);
    bool acct_ok = __atomic_load_n(&g_acct, __ATOMIC_ACQUIRE) == ACCT_SAVED;
    fbc_set(FBC_ACCOUNT, acct_ok ? FBS_OK : FBS_FAIL, acct_ok ? "Made and checked" : "Not made. Kurono will ask for one.");
    // linux: start what was built, like a person would, and ask it its name
    if (g_fbc[FBC_LINUX].state == FBS_OK) {
        fbc_set(FBC_GUEST, FBS_RUN, nullptr);
        bool gok = false;
        char out[256]; out[0] = 0;
        if (VMHost::Start(g_fb_distro, 0)) {
            for (int i = 0; i < 600 && VMHost::GetState() != VMHost::VMH_RUNNING && VMHost::GetState() != VMHost::VMH_FAILED; i++)
                Scheduler::SleepMs(100);
            int rc = -1;
            if (VMHost::GetState() == VMHost::VMH_RUNNING && VMHost::WaitAgent(240000) &&
                VMHost::Exec("uname -sr", out, sizeof(out), 60000, &rc) >= 0 && rc == 0) gok = true;
            VMHost::Stop();
        }
        for (int i = 0; out[i]; i++) if (out[i] == '\n' || out[i] == '\r') { out[i] = 0; break; }
        SerialLogger::Log("[firstboot] linux check: "); SerialLogger::Log(gok ? out : "failed"); SerialLogger::Log("\r\n");
        fbc_set(FBC_GUEST, gok ? FBS_OK : FBS_FAIL, gok ? out : "It did not start. Try it from Settings > Linux.");
    } else {
        fbc_set(FBC_GUEST, FBS_SKIP, "No Linux yet");
    }
    // the hypervisor's own tiles, now that the account is there: its word, the rescue code, the
    // spares. it draws them itself, on whatever picture there is by now.
    if (Hyper::Active() && acct_ok) {
        Hyper::PushPassword();
        const uint32_t said = Hyper::Setup();
        SerialLogger::Log(said == HV_SAID_SET ? "[firstboot] hypervisor: OK\r\n" : said == HV_SAID_SKIPPED ? "[firstboot] hypervisor: later\r\n" : "[firstboot] hypervisor: no word, not possible here\r\n");
    }
    // keep it all: the store, then SETUP.CFG (a power cut between the two runs
    // the setup again, which finds the account already there)
    fbc_set(FBC_SAVE, FBS_RUN, nullptr);
    if (Scheduler::SchedV2()) LinuxSyscall::LayerLock();
    bool saved = PersistStore::SaveTree();
    if (Scheduler::SchedV2()) LinuxSyscall::LayerUnlock();
    bool marked = saved && SetupState::MarkDone(g_acct_user, g_pc_name);
    fbc_set(FBC_SAVE, marked ? FBS_OK : FBS_FAIL, marked ? "Saved" : (saved ? "Saved, but SETUP.CFG was not updated" : "Not saved"));
    SerialLogger::Log(marked ? "[firstboot] all set\r\n" : "[firstboot] finished with a failed save\r\n");
    g_fb_done_ok = marked;
    g_fb_phase = 4;
    for (;;) Scheduler::SleepMs(60000);
}

uint32_t g_fb_done_t = 0;   // when the finish page saw the job end
void fb_finish_begin() { __atomic_store_n(&g_fb_apply, true, __ATOMIC_RELEASE); }
// the end of the first boot: the power path restarts (ring-3 programs asked
// to quit, the store saved again, kinit stopped)
void fb_restart(const char* why) {
    static uint32_t asked_t = 0;
    uint32_t now = Timer::GetRealMs();
    if (asked_t && (uint32_t)(now - asked_t) < 20000u) return;   // one request at a time; again after 20 s
    asked_t = now ? now : 1;
    SerialLogger::Log("[firstboot] restart: ");
    SerialLogger::Log(why);
    SerialLogger::Log("\r\n");
    DataFs::SyncAll();
    InstallerDisk::KuronoBootNext();   // this restart comes back here; after it the old boot order counts
    if (!PowerManager::Request(PowerManager::ACTION_RESTART, "setup")) HAL::Reboot();
}

void fb_start() {
    if (g_fb_up) return;
    g_fb_up = true;
    if (!Scheduler::SpawnKernelProcess("setup-firstboot", fb_entry, PRIO_NORMAL, 256, 8192)) {
        SerialLogger::Log("[firstboot] job spawn failed\r\n");
        g_fb_up = false;
    }
}

// the page that left: drawn once into a layer, then faded and blurred
struct Layer {
    uint32_t* px; size_t px_cap;      // premultiplied argb, the panel's size
    uint32_t* bl; size_t bl_cap;      // the same at half size, blurred
    uint8_t* tiles; size_t tiles_cap; // max alpha of every 16x16 tile (sharp, then blurred)
    int w, h, bw, bh, tw, th;
    bool live; uint32_t t0; int dir;
};
Layer g_ly;
bool g_cap_pending = false;
int  g_cap_page = -1;
bool g_capturing = false;
int  g_cap_ox = 0, g_cap_oy = 0;
extern bool g_tz_manual;          // the time zone page's mode, defined with the picker

void go(int p) {
    if (p != g_page && g_page == P_NET) { wipe(g_f[5].buf, sizeof(g_f[5].buf)); g_f[5].len = 0; memset(g_f[5].pop, 0, sizeof(g_f[5].pop)); }
    if (p != g_page) {
        // what is on screen now becomes the picture that leaves
        memcpy(g_ctl_old, g_ctl, sizeof(g_ctl));
        g_cap_page = g_page;
        g_cap_pending = g_page != P_PROGRESS;
        // back is the page before in the flow
        static const int order[] = { 0, 2, 3, 4, 7, 8, 8, 1, 10, 0, 1, 3, 4, 5, 6, 11, 2, 7, 0, 2 };   // P_* -> position
        g_dir = order[p] >= order[g_page] ? 1 : -1;
    }
    g_page = p;
    g_page_t0 = Timer::GetRealMs();
    g_hover = -1;
    g_press = -1;
    for (int i = 0; i < C_N; i++) {
        g_ctl[i].used = false; g_ctl[i].fresh = true;
        g_ctl[i].hov = g_ctl[i].prs = g_ctl[i].foc = 0.0f;
    }
    if (p == P_DISKS) g_focus = g_list_ok && g_list.count ? C_DISK0 + g_sel : C_SECOND;
    else if (p == P_GPTREPAIR) g_focus = C_SECOND;
    else if (p == P_CONFIRM) g_focus = need_keep() ? C_ACK1 : (g_plan.need_convert ? C_ACK2 : (g_plan.need_os_ack ? C_ACK3 : C_SECOND));
    else if (p == P_ACCOUNT) g_focus = C_F_NAME;
    else if (p == P_NAME) g_focus = C_F_PC;
    else if (p == P_TZ && !g_tz_manual) g_focus = C_F_TZ;
    else g_focus = C_PRIMARY;
    SerialLogger::Log("[setup] page ");
    SerialLogger::Log(kPageName[p]);
    SerialLogger::Log("\r\n");
    Graphics::MarkFullScreenDirty();
}

void request_list() {
    g_list_pending = true;
    worker_kick(REQ_LIST);
}
void request_plan(bool quiet = false) {
    if (!g_list.count) return;
    { SpinLockGuard g(g_res_lock); g_req_disk = g_list.disks[g_sel].index; }
    if (!quiet) g_plan_ok = false;
    g_plan_quiet = quiet;
    g_plan_pending = true;
    worker_kick(REQ_PLAN);
}
void request_gpt_inspect() {
    if (!g_list.count) return;
    int disk = g_list.disks[g_sel].index;
    { SpinLockGuard g(g_res_lock); g_req_disk = disk; }
    g_gi_disk = disk;
    g_gi_ok = false;
    g_gi_pending = true;
    worker_kick(REQ_GPTINSPECT);
}
void request_gpt_repair() {
    if (!g_list.count || !g_gi_ok) return;
    { SpinLockGuard g(g_res_lock); g_req_disk = g_list.disks[g_sel].index; g_req_fp = g_gi.fp; }
    g_gr = 1;
    worker_kick(REQ_GPTREPAIR);
}
bool gpt_damaged_state(uint32_t s) {
    return s == GptRepair::PRIMARY_DAMAGED || s == GptRepair::BACKUP_DAMAGED ||
           s == GptRepair::COPIES_DIFFER || s == GptRepair::BOTH_DAMAGED || s == GptRepair::READ_ERROR;
}
bool gpt_cur_ok() { return g_gi_ok && g_list.count && g_gi_disk == g_list.disks[g_sel].index; }
bool selected_table_damaged() {
    if (!g_list_ok || !g_list.count) return false;
    if (g_list.disks[g_sel].scheme == KIN_SCHEME_BAD) return true;
    // an install of ours that was cut off between the two copies: the scan knows it
    if (g_list.disks[g_sel].flags & KIN_DISK_LEFTOVER) return false;
    return gpt_cur_ok() && gpt_damaged_state(g_gi.state);
}

// the plan grows by the linux disk (a file inside KURONO) or gets a second
// partition next to it; a changed choice needs a new plan
void apply_lx_disk() {
    const char* id = g_lx == 2 ? "debian" : "alpine";
    if (!g_lx) InstallerDisk::SetGuestImage(nullptr, nullptr, 0);
    else if (g_lxd == 1 && g_lxp_allowed) InstallerDisk::SetGuestPartition(id, g_lxp_gb * 1024u);
    else if (g_lx == 1) InstallerDisk::SetGuestImage("ALPINE.IMG", id, LinuxGet::ImageMb(VMHost::DISTRO_ALPINE));
    else InstallerDisk::SetGuestImage("DEBIAN.IMG", id, LinuxGet::ImageMb(VMHost::DISTRO_DEBIAN));
}
bool lx_on_part() { return g_lx && g_lxd == 1 && g_lxp_allowed; }
// the size the plan gave (it clamps to the free space), in whole GB
uint32_t lxp_shown_gb() {
    if (g_plan.lx_bytes) return (uint32_t)(g_plan.lx_bytes >> 30);
    return g_lxp_gb;
}
uint32_t lxp_max_gb() { return (uint32_t)(g_plan.lx_max_bytes >> 30); }
void lxp_step(int dir) {
    static const uint32_t st[] = { 8, 16, 32, 64, 128, 256, 512, 1024 };
    uint32_t cur = lxp_shown_gb(), mx = lxp_max_gb();
    uint32_t nx = cur;
    if (dir > 0) {
        for (unsigned i = 0; i < sizeof(st) / sizeof(st[0]); i++) if (st[i] > cur) { nx = st[i]; break; }
        if (nx == cur || (mx && nx > mx)) nx = mx > cur ? mx : cur;   // the last step is all the free space
    } else {
        for (int i = (int)(sizeof(st) / sizeof(st[0])) - 1; i >= 0; i--) if (st[i] < cur) { nx = st[i]; break; }
        if (nx < InstallerDisk::GUEST_PART_MIN_MB / 1024u) nx = InstallerDisk::GUEST_PART_MIN_MB / 1024u;
    }
    if (nx == cur) return;
    g_lxp_gb = nx;
    apply_lx_disk();
    request_plan(true);
}

// where KURONO goes and how big: 0 = the plan's own pick. The plan clamps both to what fits
uint64_t g_gap_start = 0;
uint32_t g_ksz_mb = 0;
int g_choice_disk = -1;
void apply_part_choice() { InstallerDisk::SetPartChoice(g_gap_start, g_ksz_mb); }
bool part_resizable() { return g_plan_ok && g_plan.mode != KIN_PLAN_REINSTALL && g_plan.mode != KIN_PLAN_EXISTING && g_plan.part_max_bytes > g_plan.part_min_bytes; }
// one step of the size control: 1 GB up to 32 GB of room, then about a twentieth of it
uint64_t ksz_step_bytes() {
    uint64_t room = g_plan.part_max_bytes - g_plan.part_min_bytes;
    uint64_t gb = 1ull << 30;
    if (room <= 32 * gb) return gb;
    return (room / 20 / gb) * gb;
}
void ksz_set(uint64_t bytes) {
    if (bytes > g_plan.part_max_bytes) bytes = g_plan.part_max_bytes;
    if (bytes < g_plan.part_min_bytes) bytes = g_plan.part_min_bytes;
    uint32_t mb = (uint32_t)(bytes >> 20);
    if (mb == g_ksz_mb) return;
    g_ksz_mb = mb;
    apply_part_choice();
    request_plan(true);
}
void ksz_step(int dir) {
    uint64_t cur = g_plan.part_bytes, st = ksz_step_bytes();
    if (dir > 0) ksz_set(cur + st > g_plan.part_max_bytes ? g_plan.part_max_bytes : cur + st);
    else ksz_set(cur > st + g_plan.part_min_bytes ? cur - st : g_plan.part_min_bytes);
}
// how big KURONO-DATA gets: 0 = all the free space left
uint64_t g_dsz_mb = 0;
bool data_resizable() {
    return g_plan_ok && g_plan.mode != KIN_PLAN_REINSTALL && g_plan.mode != KIN_PLAN_EXISTING &&
           g_plan.data_bytes > 0 && g_plan.data_max_bytes > g_plan.data_min_bytes;
}
uint64_t dsz_step_bytes() {
    uint64_t room = g_plan.data_max_bytes - g_plan.data_min_bytes;
    uint64_t gb = 1ull << 30;
    if (room <= 32 * gb) return gb;
    return (room / 20 / gb) * gb;
}
void data_apply(uint64_t mb) {
    g_dsz_mb = mb;
    InstallerDisk::SetDataSize(mb);
    request_plan(true);
}
void dsz_set(uint64_t bytes_or_all) {
    if (bytes_or_all == 0 || bytes_or_all >= g_plan.data_max_bytes) { data_apply(0); return; }
    if (bytes_or_all < g_plan.data_min_bytes) bytes_or_all = g_plan.data_min_bytes;
    data_apply(bytes_or_all >> 20);
}
void dsz_step(int dir) {
    if (!data_resizable()) return;
    uint64_t cur = g_plan.data_bytes, st = dsz_step_bytes();
    if (dir > 0) {
        uint64_t nx = cur + st > g_plan.data_max_bytes ? g_plan.data_max_bytes : cur + st;
        if (nx >= g_plan.data_max_bytes) data_apply(0);
        else data_apply(nx >> 20);
    } else {
        uint64_t nx = cur > st + g_plan.data_min_bytes ? cur - st : g_plan.data_min_bytes;
        data_apply(nx >> 20);
    }
}
// the shared ESP: where the boot files go. The plan names the
// ESP with the most room (esp_rec: exactly one has room) and gives up on a disk
// without one. The person's choice is sticky until the disk changes.
void apply_boot() {
    InstallerDisk::SetBootTarget(g_boot ? KIN_BOOT_SHARED : KIN_BOOT_OWN, g_boot_esp_start);
    InstallerDisk::SetBootEntry(true);   // the tick box only exists in shared mode; on is the point
}
void boot_pick(int shared, uint64_t esp_start) {
    g_boot = shared ? 1 : 0;
    g_boot_touched = true;
    if (shared && esp_start) g_boot_esp_start = esp_start;
    apply_boot();
}
// the default is own-partition, always: writing into another system's EFI
// partition is something the person asks for, never a silent recommendation the
// setup makes for them. The shared card is offered (and marked recommended when
// exactly one ESP has room) but not preselected. kurono.setup.boot=shared is how
// the qemu driver and the tests pick it.
void boot_default() {
    if (g_boot_touched || !g_plan_ok) return;
    g_boot = 0;
    g_boot_esp_start = (g_plan.esp_sel != 0xFFFFFFFFu && g_plan.esp_sel < g_plan.parts_n)
                           ? g_plan.parts[g_plan.esp_sel].start_lba : 0;
    apply_boot();
}

void gap_pick(int idx) {
    if (idx < 0 || idx >= (int)g_plan.gaps_n || (uint32_t)idx == g_plan.gap_sel) return;
    g_gap_start = g_plan.gaps[idx].start_lba;
    apply_part_choice();
    request_plan(true);
    SerialLogger::Log("[setup] kurono goes into free space #"); SerialLogger::LogDec(idx); SerialLogger::Log("\r\n");
}

// the service's stage names, said the way the rest of the setup talks
const char* stage_label(const char* st) {
    if (!g_started) return "Waiting to start";
    if (!st || !st[0]) return "Starting";
    struct M { const char* k; const char* v; };
    static const M m[] = {
        { "starting the install", "Starting" },
        { "checking the disk", "Checking the disk" },
        { "the disk plan is valid", "Checking the disk" },
        { "writing the partition table", "Writing the partition table" },
        { "converting the partition table", "Converting the partition table" },
        { "preparing the KURONO partition", "Preparing the partition" },
        { "formatting the KURONO partition", "Formatting" },
        { "creating the EFI directories", "Installing the boot loader" },
        { "copying the EFI loader", "Installing the boot loader" },
        { "copying the emergency loader", "Installing the boot loader" },
        { "creating KURONO.LOG", "Creating the boot log" },
        { "copying the system pack files", "Copying system files" },
        { "making room for linux", "Setting up the Linux disk" },
        { "creating KURONO.KFS", "Setting up storage" },
        { "formatting the KURONO-DATA partition", "Setting up storage" },
        { "writing KURONO data files", "Setting up storage" },
        { "finishing the filesystem", "Finishing up" },
        { "creating the recovery partition", "Setting up recovery" },
        { "verifying the installation", "Verifying the installation" },
        { "installation complete", "Done" },
    };
    for (unsigned i = 0; i < sizeof(m) / sizeof(m[0]); i++) if (seq(st, m[i].k)) return m[i].v;
    static char other[96];
    scpy(other, st, sizeof(other)); cap1(other);
    return other;
}

// items: every block of a page comes in on its own spring
// item() before each block sets the fade and the offset for it: the first a
// little after the page change (the old page has begun to go), then 38 ms
// apart. from the right going forward, from the left going back.
int g_stag_i = 0;
float g_content_a = 1.0f;     // the panel's own visibility, times every item
void item() {
    if (g_capturing) { g_alpha = 255; g_ox = g_cap_ox; g_oy = g_cap_oy; return; }
    int i = g_stag_i++;
    float t = (float)(int32_t)(g_now - g_page_t0 - 70 - (uint32_t)(i * 38)) / 1000.0f;
    float p = spring01(t, 0.55f, 0.82f);
    float a = ease_out(t / 0.32f);
    g_alpha = iround(255.0f * a * g_content_a);
    g_ox = iround((1.0f - p) * 34.0f * S * (float)g_dir);
    g_oy = iround((1.0f - p) * 8.0f * S);
}

// controls
CtlRect& reg(int id, int x, int y, int w, int h, bool en) {
    CtlRect& c = g_cs[id];
    c.x = x; c.y = y; c.w = w; c.h = h; c.used = true; c.enabled = en;
    return c;
}
// the selected state with its pop: a spring with a little overshoot
float selv(CtlRect& c, bool on) {
    c.sel_t = on ? 1.0f : 0.0f;
    if (c.fresh && !g_capturing) { c.sel = c.sel_t; c.sel_v = 0.0f; }
    return c.sel;
}

// the keyboard's focus: a glowing ring just outside the control
void focus_ring(const CtlRect& c, int x, int y, int w, int h, int r) {
    float f = c.foc;
    if (f < 0.01f) return;
    int o = sc(4.0f);
    soft(x - o, y - o, w + 2 * o, h + 2 * o, r + o, sc(12.0f), 0, GLOW_B, iround(70.0f * f), true);
    routline(x - o, y - o, w + 2 * o, h + 2 * o, r + o, 2.0f * S, ACC, iround(235.0f * f));
}

// pill buttons. the primary is the accent gradient with its own glow under
// it, the glow grows on hover; the other is glass with a hairline. a press
// sinks it a few percent.
void button(int id, int x, int y, int w, int h, const char* label, bool primary, bool en) {
    CtlRect& c = reg(id, x, y, w, h, en);
    float hv = en ? c.hov : 0.0f, pr = en ? c.prs : 0.0f;
    float k = 1.0f - 0.035f * pr;
    int dw = iround(w * (1.0f - k) * 0.5f), dh = iround(h * (1.0f - k) * 0.5f);
    int bx = x + dw, by = y + dh - iround(hv * 1.5f * S), bw = w - 2 * dw, bh = h - 2 * dh;
    int r = bh / 2;
    float px = 15.5f * S;
    if (primary && en) {
        soft(bx + sc(6.0f), by + sc(5.0f), bw - sc(12.0f), bh, r, sc(18.0f + 10.0f * hv), 0,
             mixf(GLOW_A, GLOW_B, 0.5f), iround(60.0f + 55.0f * hv), false);
        uint32_t a0 = mixf(ACC_A, 0xFFFFFF, 0.10f * hv), a1 = mixf(ACC_B, 0xFFFFFF, 0.10f * hv);
        rrect_g(bx, by, bw, bh, r, a0, a1, 255);
        // a line of light along the top inside
        fill(bx + r, by + 1, bw - 2 * r, 1, 0xFFFFFF, 70);
        text_c(1, bx + bw / 2, by + (bh - iround(px * 1.22f)) / 2, px, label, 0xFFFFFF, 255);
    } else if (primary) {
        rrect(bx, by, bw, bh, r, MIST, 230);
        text_c(1, bx + bw / 2, by + (bh - iround(px * 1.22f)) / 2, px, label, 0xF4F2F7, 255);
    } else {
        rrect(bx, by, bw, bh, r, 0xFFFFFF, iround(80.0f + hv * 90.0f));
        routline(bx, by, bw, bh, r, 1.2f * S, INK, en ? iround(50.0f + 30.0f * hv) : 25);
        text_c(1, bx + bw / 2, by + (bh - iround(px * 1.22f)) / 2, px, label, en ? INK : INK3, 255);
    }
    focus_ring(c, bx, by, bw, bh, r);
}

// a rounded square that fills with the accent and draws its check
void checkbox(int id, int x, int y, int w, const char* label, bool on) {
    float px = 15.0f * S;
    char lines[3][160];
    int box = sc(22.0f);
    int tx = x + box + sc(14.0f);
    int n = wrap(0, px, label, w - (tx - x), lines, 3);
    int lh = iround(px * 1.45f);
    int h = n * lh > box ? n * lh : box;
    CtlRect& c = reg(id, x - sc(8.0f), y - sc(6.0f), w + sc(16.0f), h + sc(12.0f), true);
    float s = selv(c, on);
    if (c.hov > 0.01f) rrect(c.x, c.y, c.w, c.h, sc(12.0f), 0xFFFFFF, iround(c.hov * 80.0f));
    int by = y + (lh - box) / 2;
    float sk = clamp01(s);
    rrect(x, by, box, box, sc(6.0f), 0xFFFFFF, iround(170.0f * (1.0f - sk)));
    routline(x, by, box, box, sc(6.0f), 1.3f * S, INK, iround(110.0f * (1.0f - sk)));
    if (sk > 0.01f) {
        // the fill pops a little past its size, then settles
        float z = 0.6f + 0.4f * s;
        int bb = iround(box * z), o = (box - bb) / 2;
        soft(x + o, by + o, bb, bb, sc(6.0f), sc(10.0f), 0, GLOW_B, iround(50.0f * sk), true);
        rrect_g(x + o, by + o, bb, bb, sc(6.0f), ACC_A, ACC_B, iround(255.0f * sk));
        float x0 = x + box * 0.26f, y0 = by + box * 0.52f, x1 = x + box * 0.43f, y1 = by + box * 0.70f, x2 = x + box * 0.76f, y2 = by + box * 0.32f;
        float k = clamp01((sk - 0.2f) / 0.8f);
        stroke(x0, y0, x1, y1, k * 2.4f, 1.3f * S, 0xFFFFFF, 255);
        if (k > 0.42f) stroke(x1, y1, x2, y2, (k - 0.42f) / 0.58f, 1.3f * S, 0xFFFFFF, 255);
    }
    for (int i = 0; i < n; i++) text(0, tx, y + i * lh, px, lines[i], INK, 255);
    focus_ring(c, c.x, c.y, c.w, c.h, sc(12.0f));
}

// a radio dot: a ring, or the accent disc with a white centre that pops in
void radio(float cx, float cy, float s) {
    float sk = clamp01(s);
    ring(cx, cy, 10.0f * S, 1.4f * S, INK, iround(80.0f * (1.0f - sk)));
    if (sk <= 0.01f) return;
    float rr = 10.0f * S * (0.55f + 0.45f * s);
    circle(cx, cy, rr + 4.0f * S, GLOW_B, iround(40.0f * sk));
    circle(cx, cy, rr, ACC, iround(255.0f * sk));
    circle(cx, cy, 4.0f * S * sk, 0xFFFFFF, 255);
}

// a glass card: lifts and brightens on hover; selected, it lights up with an
// accent rim and a soft glow
void card_bg(CtlRect& c, int x, int y, int w, int h, float s, int* lift) {
    float sk = clamp01(s);
    int ly = -iround(c.hov * 2.0f * S);
    *lift = ly;
    int r = sc(16.0f);
    if (sk > 0.01f) soft(x, y + ly, w, h, r, sc(20.0f), 0, GLOW_B, iround(62.0f * sk), true);
    rrect(x, y + ly, w, h, r, 0xFFFFFF, iround(72.0f + c.hov * 58.0f + 110.0f * sk));
    if (sk > 0.01f) routline(x, y + ly, w, h, r, 1.6f * S, mixf(LAV, ACC, 0.7f), iround(215.0f * sk));
    else routline(x, y + ly, w, h, r, 1.0f * S, INK, 26);
}

// text fields: the account step
enum { FM_TEXT = 0, FM_PASSWORD = 1 };
const int FIELD_H = 46;
// returns the block's height; `hint` (may be null) goes under it, bad = warn colour
int field(int id, int x, int y, int w, const char* label, Field& f, int mode, const char* placeholder,
          const char* hint, bool bad, bool ok_mark) {
    item();
    int y0 = y;
    text(1, x, y, 13.0f * S, label, INK2, 255);
    y += sc(21.0f);
    int h = sc((float)FIELD_H), r = sc(12.0f);
    CtlRect& c = reg(id, x, y, w, h, true);
    float fo = c.foc, hv = c.hov;
    if (fo > 0.01f) soft(x, y, w, h, r, sc(16.0f), 0, GLOW_B, iround(58.0f * fo), true);
    rrect(x, y, w, h, r, 0xFFFFFF, iround(118.0f + 40.0f * hv + 72.0f * fo));
    routline(x, y, w, h, r, (1.1f + 0.5f * fo) * S, mixf(INK, ACC, fo), iround(48.0f + 170.0f * fo));
    float px = 16.0f * S;
    int tx = x + sc(16.0f), ty = y + (h - iround(px * 1.22f)) / 2;
    int cx = tx;
    if (f.len == 0) {
        if (placeholder && fo < 0.5f) text(0, tx, ty, px, placeholder, INK3, iround(255.0f * (1.0f - fo)));
    } else if (mode == FM_PASSWORD) {
        // dots that pop in as they are typed
        float step = 13.0f * S, rad = 4.2f * S;
        int maxn = (int)((w - sc(48.0f)) / step);
        int n = f.len < maxn ? f.len : maxn;
        for (int i = 0; i < n; i++) {
            int fi = f.len - n + i;
            float age = (float)(int32_t)(g_now - f.pop[fi]) / 1000.0f;
            float z = f.pop[fi] ? spring01(age, 0.28f, 0.45f) : 1.0f;
            circle(tx + rad + i * step, y + h / 2.0f, rad * z, INK, 255);
        }
        cx = tx + iround(n * step) + sc(2.0f);
    } else {
        cx = tx + text(0, tx, ty, px, f.buf, INK, 255) + sc(2.0f);
    }
    // the caret fades in and out instead of blinking, and stays solid right after a key.
    if (fo > 0.5f && !g_capturing) {
        float t = (float)(int32_t)(g_now - f.edit_t) / 1000.0f;
        float a = t < 0.5f ? 1.0f : 0.55f + 0.45f * fcos((t - 0.5f) * 6.2831853f / 1.1f);
        fill(cx, y + h / 2 - sc(11.0f), sc(2.0f) < 2 ? 2 : sc(2.0f), sc(22.0f), ACC, iround(255.0f * a * fo));
    }
    if (ok_mark) {
        // the confirm field's check, drawn in
        float k = clamp01(c.sel);
        float mx = x + w - sc(26.0f), my = y + h / 2.0f;
        circle(mx, my, 10.0f * S, SAGE2, iround(255.0f * k));
        stroke(mx - 4.5f * S, my + 0.2f * S, mx - 1.2f * S, my + 3.6f * S, k * 2.0f, 1.2f * S, 0xFFFFFF, 255);
        if (k > 0.5f) stroke(mx - 1.2f * S, my + 3.6f * S, mx + 4.8f * S, my - 3.4f * S, (k - 0.5f) * 2.0f, 1.2f * S, 0xFFFFFF, 255);
    }
    selv(c, ok_mark);
    focus_ring(c, x, y, w, h, r);
    y += h;
    if (hint && hint[0]) {
        y += sc(6.0f);
        text(0, x + sc(4.0f), y, 13.0f * S, hint, bad ? WARN : INK3, 255);
        y += sc(18.0f);
    }
    return y - y0;
}

// the captured page: composite, faded and blurred
inline uint32_t lerp32(uint32_t a, uint32_t b, uint32_t f) {   // f 0..256
    uint32_t inv = 256u - f;
    uint32_t rb = (((a & 0x00FF00FFu) * inv + (b & 0x00FF00FFu) * f) >> 8) & 0x00FF00FFu;
    uint32_t ag = ((((a >> 8) & 0x00FF00FFu) * inv + ((b >> 8) & 0x00FF00FFu) * f)) & 0xFF00FF00u;
    return rb | ag;
}
// premultiplied src over the opaque frame, scaled by f (0..256)
inline void over_pm(uint32_t* d, uint32_t s, uint32_t f) {
    uint32_t sa = ((s >> 24) * f) >> 8;
    if (!sa) return;
    uint32_t inv = 255u - sa, dv = *d;
    uint32_t r = ((((s >> 16) & 255u) * f) >> 8) + ((((dv >> 16) & 255u) * inv + 127u) / 255u);
    uint32_t g = ((((s >> 8) & 255u) * f) >> 8) + ((((dv >> 8) & 255u) * inv + 127u) / 255u);
    uint32_t b = (((s & 255u) * f) >> 8) + (((dv & 255u) * inv + 127u) / 255u);
    if (r > 255u) r = 255u;
    if (g > 255u) g = 255u;
    if (b > 255u) b = 255u;
    *d = 0xFF000000u | (r << 16) | (g << 8) | b;
}

bool layer_alloc(int w, int h) {
    size_t n = (size_t)w * (size_t)h;
    int bw = (w + 1) / 2, bh = (h + 1) / 2;
    size_t bn = (size_t)bw * (size_t)bh;
    int tw = (w + 15) / 16, th = (h + 15) / 16;
    size_t tn = (size_t)tw * (size_t)th * 2;
    if (n > g_ly.px_cap) {
        if (g_ly.px) PMM::FreeBytes(g_ly.px, g_ly.px_cap * 4);
        g_ly.px = (uint32_t*)PMM::AllocBytes(n * 4);
        g_ly.px_cap = g_ly.px ? n : 0;
    }
    if (bn > g_ly.bl_cap) {
        if (g_ly.bl) PMM::FreeBytes(g_ly.bl, g_ly.bl_cap * 4);
        g_ly.bl = (uint32_t*)PMM::AllocBytes(bn * 4);
        g_ly.bl_cap = g_ly.bl ? bn : 0;
    }
    if (tn > g_ly.tiles_cap) {
        if (g_ly.tiles) KernelHeap::Free(g_ly.tiles);
        g_ly.tiles = (uint8_t*)KernelHeap::Alloc(tn);
        g_ly.tiles_cap = g_ly.tiles ? tn : 0;
    }
    if (!g_ly.px || !g_ly.bl || !g_ly.tiles) return false;
    g_ly.w = w; g_ly.h = h; g_ly.bw = bw; g_ly.bh = bh; g_ly.tw = tw; g_ly.th = th;
    return true;
}
void layer_free() {
    if (g_ly.px) PMM::FreeBytes(g_ly.px, g_ly.px_cap * 4);
    if (g_ly.bl) PMM::FreeBytes(g_ly.bl, g_ly.bl_cap * 4);
    if (g_ly.tiles) KernelHeap::Free(g_ly.tiles);
    memset(&g_ly, 0, sizeof(g_ly));
}

// a box blur over premultiplied argb, radius r, in place
void blur_argb(uint32_t* m, int w, int h, int r, uint32_t* tmp) {
    int n = 2 * r + 1;
    for (int y = 0; y < h; y++) {
        uint32_t* row = m + (size_t)y * w;
        uint32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
        for (int i = -r; i <= r; i++) { uint32_t c = row[i < 0 ? 0 : (i >= w ? w - 1 : i)]; s0 += c & 255; s1 += (c >> 8) & 255; s2 += (c >> 16) & 255; s3 += c >> 24; }
        for (int x = 0; x < w; x++) {
            tmp[x] = (s0 / n) | ((s1 / n) << 8) | ((s2 / n) << 16) | ((s3 / n) << 24);
            uint32_t a = row[x + r + 1 >= w ? w - 1 : x + r + 1], b = row[x - r < 0 ? 0 : x - r];
            s0 += (a & 255) - (b & 255); s1 += ((a >> 8) & 255) - ((b >> 8) & 255);
            s2 += ((a >> 16) & 255) - ((b >> 16) & 255); s3 += (a >> 24) - (b >> 24);
        }
        memcpy(row, tmp, (size_t)w * 4);
    }
    for (int x = 0; x < w; x++) {
        uint32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
        for (int i = -r; i <= r; i++) { uint32_t c = m[(size_t)(i < 0 ? 0 : (i >= h ? h - 1 : i)) * w + x]; s0 += c & 255; s1 += (c >> 8) & 255; s2 += (c >> 16) & 255; s3 += c >> 24; }
        for (int y = 0; y < h; y++) {
            tmp[y] = (s0 / n) | ((s1 / n) << 8) | ((s2 / n) << 16) | ((s3 / n) << 24);
            uint32_t a = m[(size_t)(y + r + 1 >= h ? h - 1 : y + r + 1) * w + x], b = m[(size_t)(y - r < 0 ? 0 : y - r) * w + x];
            s0 += (a & 255) - (b & 255); s1 += ((a >> 8) & 255) - ((b >> 8) & 255);
            s2 += ((a >> 16) & 255) - ((b >> 16) & 255); s3 += (a >> 24) - (b >> 24);
        }
        for (int y = 0; y < h; y++) m[(size_t)y * w + x] = tmp[y];
    }
}

// after the page is drawn into px: the half size blurred copy and the tiles
void layer_finish() {
    Layer& L = g_ly;
    for (int y = 0; y < L.bh; y++) {
        for (int x = 0; x < L.bw; x++) {
            int sx = x * 2, sy = y * 2;
            int sx1 = sx + 1 < L.w ? sx + 1 : sx, sy1 = sy + 1 < L.h ? sy + 1 : sy;
            uint32_t a = L.px[(size_t)sy * L.w + sx], b = L.px[(size_t)sy * L.w + sx1];
            uint32_t c = L.px[(size_t)sy1 * L.w + sx], d = L.px[(size_t)sy1 * L.w + sx1];
            L.bl[(size_t)y * L.bw + x] = lerp32(lerp32(a, b, 128), lerp32(c, d, 128), 128);
        }
    }
    uint32_t* tmp = (uint32_t*)KernelHeap::Alloc((size_t)(L.bw > L.bh ? L.bw : L.bh) * 4 + 64);
    if (tmp) {
        int r = sc(3.0f) < 2 ? 2 : sc(3.0f);
        blur_argb(L.bl, L.bw, L.bh, r, tmp);
        blur_argb(L.bl, L.bw, L.bh, r, tmp);
        KernelHeap::Free(tmp);
    }
    size_t nt = (size_t)L.tw * L.th;
    memset(L.tiles, 0, nt * 2);
    for (int y = 0; y < L.h; y++)
        for (int x = 0; x < L.w; x++) {
            uint8_t a = (uint8_t)(L.px[(size_t)y * L.w + x] >> 24);
            uint8_t& t = L.tiles[(size_t)(y >> 4) * L.tw + (x >> 4)];
            if (a > t) t = a;
        }
    for (int y = 0; y < L.bh; y++)
        for (int x = 0; x < L.bw; x++) {
            uint8_t a = (uint8_t)(L.bl[(size_t)y * L.bw + x] >> 24);
            uint8_t& t = L.tiles[nt + (size_t)(y >> 3) * L.tw + (x >> 3)];
            if (a > t) t = a;
        }
}

// the layer at (ox, oy): the sharp page with weight fs, the blurred with fb (0..1)
void layer_draw(int ox, int oy, float fs, float fb) {
    Layer& L = g_ly;
    uint32_t s256 = (uint32_t)iround(clamp01(fs) * 256.0f), b256 = (uint32_t)iround(clamp01(fb) * 256.0f);
    size_t nt = (size_t)L.tw * L.th;
    for (int ty = 0; ty < L.th; ty++) {
        for (int tx = 0; tx < L.tw; tx++) {
            bool hs = s256 && L.tiles[(size_t)ty * L.tw + tx];
            bool hb = b256 && L.tiles[nt + (size_t)ty * L.tw + tx];
            if (!hs && !hb) continue;
            int x0 = tx * 16, y0 = ty * 16;
            int x1 = x0 + 16 > L.w ? L.w : x0 + 16, y1 = y0 + 16 > L.h ? L.h : y0 + 16;
            for (int y = y0; y < y1; y++) {
                int dy = oy + y;
                if (dy < 0 || dy >= TH) continue;
                uint32_t* drow = T + (size_t)dy * TP;
                const uint32_t* srow = L.px + (size_t)y * L.w;
                // the blurred copy's rows for y: 2x up, bilinear
                int syq = y * 128 - 64; if (syq < 0) syq = 0;
                int j0 = syq >> 8; uint32_t fy = (uint32_t)(syq & 255);
                if (j0 >= L.bh - 1) { j0 = L.bh - 1; fy = 0; }
                int j1 = j0 + 1 < L.bh ? j0 + 1 : j0;
                const uint32_t* b0 = L.bl + (size_t)j0 * L.bw;
                const uint32_t* b1 = L.bl + (size_t)j1 * L.bw;
                for (int x = x0; x < x1; x++) {
                    int dx = ox + x;
                    if (dx < 0 || dx >= TW) continue;
                    if (hs) { uint32_t s = srow[x]; if (s >> 24) over_pm(drow + dx, s, s256); }
                    if (hb) {
                        int sxq = x * 128 - 64; if (sxq < 0) sxq = 0;
                        int i0 = sxq >> 8; uint32_t fx = (uint32_t)(sxq & 255);
                        if (i0 >= L.bw - 1) { i0 = L.bw - 1; fx = 0; }
                        int i1 = i0 + 1 < L.bw ? i0 + 1 : i0;
                        uint32_t top = lerp32(b0[i0], b0[i1], fx), bot = lerp32(b1[i0], b1[i1], fx);
                        uint32_t c = lerp32(top, bot, fy);
                        if (c >> 24) over_pm(drow + dx, c, b256);
                    }
                }
            }
        }
    }
}

// the panel
struct Panel { int x, y, w, h, pad; };
WMMotion::Spring1 g_pan_h, g_pan_y;     // the panel's height and top, on springs
WMMotion::Spring1 g_pan_vis;            // 0 gone, 1 there (a little overshoot)
WMMotion::Spring1 g_par_x, g_par_y;     // the mouse's parallax nudge
WMMotion::Spring1 g_step_pos;           // the step pill, in steps
bool g_pan_init = false;
bool g_intro = false;         // the welcome glass has been let in (after the boot film)
float g_steps_a = 0.0f;
float g_bar_a = 0.0f, g_prog_a = 0.0f, g_scrim_a = 0.0f;
int g_content_h = 0;
Panel g_last_panel;

bool has_steps(int page) { return step_of(page) >= 0; }
int panel_w() {
    int w = sc(580.0f);
    if (w > TW * 46 / 100) w = TW * 46 / 100;
    if (w < 420 && TW >= 520) w = 420;
    return w;
}
int panel_x() {
    int x = (int)(TW * 0.075f);
    return x < sc(32.0f) ? sc(32.0f) : x;
}
// the top for a panel this tall: centred, but clear of the install bar when
// it shows under the account step
float panel_top_for(float h) {
    float y = (TH - h) * 0.5f;
    if (g_page == P_ACCOUNT && !g_firstboot) {
        float lim = TH - sc(196.0f) - h;
        if (y > lim) y = lim;
    }
    if (y < sc(28.0f)) y = (float)sc(28.0f);
    return y;
}

// the step marks: a dot each, the current one a glowing pill that slides and
// stretches from step to step
void draw_steps(int x, int y) {
    int n = steps_n();
    float pos = g_step_pos.x;
    float dot = 7.0f * S, pill = 26.0f * S, gap = 7.0f * S;
    int h = sc(7.0f) < 4 ? 4 : sc(7.0f);
    float cx = (float)x;
    for (int i = 0; i < n; i++) {
        float d = pos - (float)i;
        float k = clamp01(1.0f - (d < 0 ? -d : d));
        float w = lerpf(dot, pill, k);
        bool done = (float)i < pos - 0.5f;
        int ix = iround(cx), iw = iround(w);
        rrect(ix, y, iw, h, h / 2, done ? ROSE2 : INK3, done ? 170 : 85);
        if (k > 0.01f) {
            soft(ix, y, iw, h, h / 2, sc(10.0f), 0, GLOW_B, iround(80.0f * k), true);
            rrect_g(ix, y, iw, h, h / 2, ACC_A, ACC_B, iround(255.0f * k));
        }
        cx += w + gap;
    }
}

// pages
GlowText g_gword;    // the welcome wordmark's mask, for its accent glow

// one underlined line, centred on cx: the line grows to its full strength under the
// pointer. returns the height it took.
int under_link(int id, int cx, int y, const char* label) {
    float px = 15.5f * S;
    int tw = measure(1, px, label), h = iround(px * 1.22f);
    int px_x = sc(14.0f), px_y = sc(8.0f);
    CtlRect& c = reg(id, cx - tw / 2 - px_x, y - px_y, tw + 2 * px_x, h + 2 * px_y + sc(4.0f), true);
    int dy = iround(c.prs * 1.0f * S);
    uint32_t ink = mixf(INK2, ACC_A, c.hov);
    text_c(1, cx, y + dy, px, label, ink, 255);
    int th = sc(1.5f) > 0 ? sc(1.5f) : 1;
    fill(cx - tw / 2, y + h + dy + sc(1.0f), tw, th, ink, iround(150.0f + 105.0f * c.hov));
    focus_ring(c, c.x, c.y, c.w, c.h, c.h / 2);
    return h + sc(4.0f);
}

int draw_welcome(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    item();
    float px = 56.0f * S;
    if (glow_build(g_gword, 1, px, "Kurono")) {
        float t = (float)g_now / 1000.0f;
        int ga = iround(95.0f + 25.0f * fsin(t * 6.2831853f / 5.0f));
        mask_draw(g_gword.wide, g_gword.w, g_gword.h, x - sc(2.0f) - g_gword.pad, y - g_gword.pad, GLOW_B, ga, 520);
        mask_draw(g_gword.soft, g_gword.w, g_gword.h, x - sc(2.0f) - g_gword.pad, y - g_gword.pad, GLOW_A, ga / 2, 380);
    }
    text(1, x - sc(2.0f), y, px, "Kurono", INK, 255);
    y += sc(84.0f);
    item();
    y += para(0, x, y, 17.5f * S, 27.0f * S,
              "Install Kurono on this computer, or try it first without installing.",
              w, INK2, 255);
    y += sc(36.0f);
    item();
    int bh = sc(50.0f);
    button(C_PRIMARY, x, y, w, bh, "Install Kurono", true, true);
    y += bh + sc(20.0f);
    item();
    y += under_link(C_SECOND, x + w / 2, y, "Try live mode");
    return y - y0;
}

static bool g_tight_page = false;   // the layout page packs its sections closer
int title_block(int x, int y, int w, const char* title, const char* sub) {
    int y0 = y;
    item();
    text(1, x, y, 30.0f * S, title, INK, 255);
    y += sc(g_tight_page ? 36.0f : 48.0f);
    if (sub) {
        item();
        y += para(0, x, y, 15.5f * S, 23.5f * S, sub, w, INK2, 255);
    }
    return y - y0;
}

// a choice card: a title, a line under it, the radio at the right
int choice(int id, int x, int y, int w, const char* title, const char* sub, bool sel) {
    item();
    char lines[3][160];
    float spx = 13.5f * S;
    int n = wrap(0, spx, sub, w - sc(64.0f), lines, 3);
    int lh = iround(spx * 1.45f);
    int rh = sc(30.0f) + n * lh + sc(14.0f);
    CtlRect& c = reg(id, x, y, w, rh, true);
    float s = selv(c, sel);
    int lift;
    card_bg(c, x, y, w, rh, s, &lift);
    int tx = x + sc(20.0f);
    text(1, tx, y + lift + sc(13.0f), 16.0f * S, title, INK, 255);
    for (int i = 0; i < n; i++) text(0, tx, y + lift + sc(38.0f) + i * lh, spx, lines[i], INK2, 255);
    radio(x + w - sc(28.0f), y + lift + sc(24.0f), s);
    focus_ring(c, x, y + lift, w, rh, sc(16.0f));
    return rh;
}

int nav_buttons(int x, int y, int w, const char* back, const char* next, bool next_en) {
    item();
    int bh = sc(50.0f), bw = (w - sc(12.0f)) / 2;
    button(C_SECOND, x, y, bw, bh, back, false, true);
    button(C_PRIMARY, x + bw + sc(12.0f), y, bw, bh, next, true, next_en);
    return bh;
}

int draw_linux(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    y += title_block(x, y, w, "Install Linux", "Run Linux apps alongside Kurono. Linux downloads after the installation.");
    y += sc(20.0f);
    int gap = sc(10.0f);
    // with the partition choice the disk is picked on the layout page
    y += choice(C_OPT0, x, y, w, "Alpine (smaller)", g_lxp_allowed ? "Alpine 3.23. About 170 MB download." : "Alpine 3.23. About 170 MB download, 3 GB disk.", g_lx == 1) + gap;
    y += choice(C_OPT1, x, y, w, "Debian (recommended for NVIDIA)", g_lxp_allowed ? "Debian 13. About 560 MB download." : "Debian 13. About 560 MB download, 3 GB disk.", g_lx == 2) + gap;
    y += choice(C_OPT2, x, y, w, "Skip", "You can install Linux later in Settings.", g_lx == 0);
    y += sc(18.0f);
    item();
    if (g_fw_ready && g_fw_n > 0) {
        char lab[160];
        scpy(lab, "Download drivers for this computer (", sizeof(lab));
        scat(lab, g_fw_line, sizeof(lab));
        scat(lab, ")", sizeof(lab));
        checkbox(C_FW, x, y, w, lab, g_fw_on);
        y += g_cs[C_FW].h + sc(6.0f);
    } else if (g_fw_ready) {
        text(0, x, y, 14.0f * S, "No extra drivers needed for this computer.", INK3, 255);
        y += sc(26.0f);
    }
    // the network, as it is right now: a dot that breathes while connected
    item();
    {
        float cy = y + sc(10.0f);
        if (g_net_ok) {
            float b = 0.5f + 0.5f * fsin((float)g_now / 1000.0f * 6.2831853f / 2.4f);
            circle(x + sc(6.0f), cy, (5.0f + 4.0f * b) * S, SAGE, iround(60.0f * (1.0f - b)));
        }
        circle(x + sc(6.0f), cy, 5.0f * S, g_net_ok ? SAGE2 : WARN, 255);
        char nl[160];
        if (g_net_ok) { scpy(nl, "Connected: ", sizeof(nl)); scat(nl, g_net_line, sizeof(nl)); }
        else scpy(nl, (g_lx || (g_fw_on && g_fw_n)) ? "Not connected. Linux and drivers can be downloaded later in Settings."
                                                     : "Not connected.", sizeof(nl));
        y += para(0, x + sc(20.0f), y, 14.5f * S, 21.0f * S, nl, w - sc(20.0f), g_net_ok ? INK2 : WARN, 255);
    }
    y += sc(26.0f);
    y += nav_buttons(x, y, w, "Back", "Continue", true);
    return y - y0;
}

void drive_glyph(int x, int y, int s) {
    int h = s * 7 / 10, yy = y + (s - h) / 2;
    rrect(x, yy, s, h, h / 3, 0xD9D5E2, 255);
    rrect(x + s / 8, yy + h / 2 - sc(1.0f), s / 2, sc(2.5f) < 2 ? 2 : sc(2.5f), 1, INK, 70);
    circle(x + s - s / 5.0f, yy + h / 2.0f, s / 14.0f + 1, SAGE, 255);
}

void disk_sub(const KinDisk& d, char* sub, int mx) {
    fmt_size(d.bytes, sub, mx);
    const char* sch = d.scheme == KIN_SCHEME_NONE ? " · Empty" : (d.scheme == KIN_SCHEME_MBR ? " · MBR" : (d.scheme == KIN_SCHEME_GPT ? " · GPT" : " · Damaged partition table"));
    if (d.flags & KIN_DISK_RUNNING) { scat(sub, " · Running Kurono now", mx); }
    else if (d.flags & (KIN_DISK_WINDOWS | KIN_DISK_MAC | KIN_DISK_LINUX)) {
        // every system found, not only the first: "Windows and Linux"
        const char* nm[3] = { "Windows", "macOS", "Linux" };
        uint32_t bit[3] = { KIN_DISK_WINDOWS, KIN_DISK_MAC, KIN_DISK_LINUX };
        int n = 0, seen = 0;
        for (int i = 0; i < 3; i++) if (d.flags & bit[i]) n++;
        scat(sub, " · ", mx);
        for (int i = 0; i < 3; i++) {
            if (!(d.flags & bit[i])) continue;
            if (seen) scat(sub, seen == n - 1 ? " and " : ", ", mx);
            scat(sub, nm[i], mx);
            seen++;
        }
    } else scat(sub, sch, mx);
    if (d.flags & KIN_DISK_KURONO) scat(sub, " · Has a KURONO partition", mx);
    if (d.flags & KIN_DISK_REMOVABLE) scat(sub, " · Removable", mx);
}

// a soft light that runs along a line while something is being looked up
void searching(int x, int y, int w) {
    int h = sc(3.0f) < 2 ? 2 : sc(3.0f);
    rrect(x, y, w, h, h / 2, INK, 22);
    float ph = (float)(g_now % 1600u) / 1600.0f;
    int pw = w / 4;
    int px = x + iround(ease_io(ph) * (w + pw)) - pw;
    int a0 = px < x ? x : px, a1 = px + pw > x + w ? x + w : px + pw;
    if (a1 > a0) rrect_g(a0, y, a1 - a0, h, h / 2, ACC_A, ACC_B, 200);
}

int draw_disks(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    y += title_block(x, y, w, "Choose a disk", "Nothing is written until you confirm.");
    y += sc(22.0f);
    if (!g_list_ok) {
        item();
        text(0, x, y, 15.5f * S, g_list_pending ? "Looking for disks..." : "No answer from the installer service.", INK2, 255);
        y += sc(30.0f);
        if (g_list_pending) { searching(x, y, w); y += sc(10.0f); }
        else { button(C_RESCAN, x, y, sc(150.0f), sc(42.0f), "Refresh", false, true); y += sc(42.0f); }
    } else if (g_list.count == 0) {
        item();
        y += para(0, x, y, 15.5f * S, 23.0f * S, "No disks found.", w, INK2, 255);
        y += sc(12.0f);
        button(C_RESCAN, x, y, sc(150.0f), sc(42.0f), "Refresh", false, true);
        y += sc(42.0f);
    } else {
        int n = (int)g_list.count;
        if (n > KIN_MAX_DISKS) n = KIN_MAX_DISKS;
        int rh = sc(70.0f), gap = sc(10.0f);
        int maxn = (TH - sc(360.0f)) / (rh + gap);
        if (maxn < 1) maxn = 1;
        if (n > maxn) n = maxn;
        for (int i = 0; i < n; i++) {
            item();
            const KinDisk& d = g_list.disks[i];
            CtlRect& c = reg(C_DISK0 + i, x, y, w, rh, true);
            float s = selv(c, i == g_sel);
            int lift;
            card_bg(c, x, y, w, rh, s, &lift);
            int gs = sc(30.0f);
            drive_glyph(x + sc(18.0f), y + lift + (rh - gs) / 2, gs);
            char name[64], sub[96];
            model_cpy(name, d.model[0] ? d.model : d.name, sizeof(name));
            disk_sub(d, sub, sizeof(sub));
            int tx = x + sc(64.0f);
            text(1, tx, y + lift + rh / 2 - sc(21.0f), 16.0f * S, name, INK, 255);
            text(0, tx, y + lift + rh / 2 + sc(2.0f), 13.5f * S, sub, INK2, 255);
            radio(x + w - sc(28.0f), y + lift + rh / 2.0f, s);
            focus_ring(c, x, y + lift, w, rh, sc(16.0f));
            y += rh + gap;
        }
        y -= gap;
    }
    if (selected_table_damaged()) {
        bool has = gpt_cur_ok();
        bool dmg = has && gpt_damaged_state(g_gi.state);
        if (g_list.disks[g_sel].scheme == KIN_SCHEME_BAD || dmg) {
            y += sc(16.0f);
            item();
            text(1, x, y, 17.0f * S, "The partition table of this disk is damaged", WARN, 255);
            y += sc(30.0f);
            item();
            y += para(0, x, y, 15.0f * S, 22.5f * S,
                      "Kurono will not write to this disk until the partition table is repaired, so nothing can be installed on it yet.",
                      w, INK2, 255) + sc(10.0f);
            if (!InstallerDisk::GptRepairEnabled()) {
                item();
                y += para(0, x, y, 14.5f * S, 21.5f * S, "Partition table repair is turned off (kurono.gptrepair=0).", w, INK2, 255) + sc(8.0f);
            } else if (!has) {
                item();
                text(0, x, y, 14.5f * S, "Checking the partition table...", INK2, 255);
                y += sc(30.0f);
            } else if (g_gi.repairable) {
                item();
                button(C_GPT_REPAIR, x, y, sc(150.0f), sc(42.0f), "Repair", false, true);
                y += sc(48.0f);
            } else {
                item();
                const char* what = g_gi.state == GptRepair::BOTH_DAMAGED
                    ? "Both copies are damaged, so there is nothing to repair from. Use Recovery's disk tools or another computer to recover the partitions."
                    : g_gi.state == GptRepair::READ_ERROR
                    ? "The partition table could not be read. Check the disk connection, then choose Refresh."
                    : (g_gi.reason[0] ? g_gi.reason : "This partition table cannot be repaired safely here.");
                y += para(0, x, y, 14.5f * S, 21.5f * S, what, w, INK2, 255) + sc(10.0f);
            }
        }
    }
    y += sc(34.0f);
    y += nav_buttons(x, y, w, "Back", "Continue", g_list_ok && g_list.count > 0 && !selected_table_damaged());
    return y - y0;
}

uint32_t part_color(const KinPart& p) {
    if (p.flags & KIN_PART_KURONO) return ROSE;
    if (p.flags & KIN_PART_DATA) return SAGE2;
    switch (p.kind) {
        case KPK_WINDOWS: case KPK_MSR: case KPK_RECOVERY: return LAV;
        case KPK_WINEFI: case KPK_EFI: return SAGE;
        case KPK_LINUX: case KPK_SWAP: return LXBLUE;
        case KPK_KURONO_DATA: return SAGE2;
        case KPK_DATA: return MIST;
        default: break;
    }
    if (p.flags & KIN_PART_ESP) return SAGE;
    if (p.flags & KIN_PART_OTHER_OS) return LAV;
    return MIST;
}
// the plan is a new partition in free space (not the one that is already there)
bool new_part() {
    return g_plan_ok && (g_plan.mode == KIN_PLAN_CREATE || g_plan.mode == KIN_PLAN_APPEND || g_plan.mode == KIN_PLAN_CONVERT);
}
// a whole Kurono is there and the setup may erase it when asked
bool can_erase() { return !g_plan_pending && g_plan.mode == KIN_PLAN_EXISTING && g_plan.can_erase; }
bool has_data_part() {
    for (uint32_t i = 0; i < g_plan.parts_n && i < KIN_MAX_PARTS; i++) if (g_plan.parts[i].flags & KIN_PART_DATA) return true;
    return false;
}
// a reinstall formats KURONO; the plan says whether the KURONO-DATA next to it holds the
// user's files and stays
bool data_kept() { return g_plan.data_keep && !g_plan.split; }
bool reinst_part() { return g_plan_ok && g_plan.mode == KIN_PLAN_REINSTALL; }
uint64_t disk_sectors() {
    const KinDisk& d = g_list.disks[g_sel];
    uint32_t ss = d.sector_size ? d.sector_size : 512;
    uint64_t n = d.bytes / ss;
    if (g_plan.part_last_lba + 1 > n) n = g_plan.part_last_lba + 1;
    for (uint32_t i = 0; i < g_plan.parts_n && i < KIN_MAX_PARTS; i++)
        if (g_plan.parts[i].last_lba + 1 > n) n = g_plan.parts[i].last_lba + 1;
    return n ? n : 1;
}

// the disk as a row of segments, in disk order: every partition, the free space between them,
// and the spot Kurono (and Linux) will take. The bar and the labels under it are both drawn
// from this list, so they always agree.
enum SegT { SEG_PART = 0, SEG_FREE = 1, SEG_NEWK = 2, SEG_NEWL = 3, SEG_NEWD = 4 };
struct Seg {
    int      t;
    uint64_t s, e;       // first lba, last lba + 1
    const KinPart* p;    // SEG_PART
};
int build_segs(Seg* out, int cap) {
    const KinDisk& d = g_list.disks[g_sel];
    uint32_t ss = d.sector_size ? d.sector_size : 512;
    uint64_t total = disk_sectors();
    uint64_t min_free = (64ull << 20) / ss;   // gaps under 64 MB are alignment slack, not free space
    int n = 0;
    uint32_t idx[KIN_MAX_PARTS];
    int np = 0;
    for (uint32_t i = 0; i < g_plan.parts_n && i < KIN_MAX_PARTS; i++) idx[np++] = i;
    for (int i = 1; i < np; i++) { uint32_t t = idx[i]; int j = i - 1; while (j >= 0 && g_plan.parts[idx[j]].start_lba > g_plan.parts[t].start_lba) { idx[j + 1] = idx[j]; j--; } idx[j + 1] = t; }
    uint64_t cur = 34;
    auto gap = [&](uint64_t from, uint64_t to) {   // [from, to)
        if (to <= from || to - from < min_free) return;
        // the new partitions sit inside this gap
        uint64_t a = from;
        if (new_part() && g_plan.part_start_lba >= from && g_plan.part_last_lba < to) {
            if (g_plan.part_start_lba > a && g_plan.part_start_lba - a >= min_free && n < cap) out[n++] = { SEG_FREE, a, g_plan.part_start_lba, nullptr };
            if (n < cap) out[n++] = { SEG_NEWK, g_plan.part_start_lba, g_plan.part_last_lba + 1, nullptr };
            a = g_plan.part_last_lba + 1;
            if (g_plan.lx_bytes && lx_on_part() && g_plan.lx_start_lba >= a && g_plan.lx_last_lba < to) {
                if (g_plan.lx_start_lba > a && g_plan.lx_start_lba - a >= min_free && n < cap) out[n++] = { SEG_FREE, a, g_plan.lx_start_lba, nullptr };
                if (n < cap) out[n++] = { SEG_NEWL, g_plan.lx_start_lba, g_plan.lx_last_lba + 1, nullptr };
                a = g_plan.lx_last_lba + 1;
            }
            if (g_plan.data_bytes && g_plan.data_start_lba >= a && g_plan.data_last_lba < to) {
                if (g_plan.data_start_lba > a && g_plan.data_start_lba - a >= min_free && n < cap) out[n++] = { SEG_FREE, a, g_plan.data_start_lba, nullptr };
                if (n < cap) out[n++] = { SEG_NEWD, g_plan.data_start_lba, g_plan.data_last_lba + 1, nullptr };
                a = g_plan.data_last_lba + 1;
            }
        }
        if (to > a && to - a >= min_free && n < cap) out[n++] = { SEG_FREE, a, to, nullptr };
    };
    for (int i = 0; i < np; i++) {
        const KinPart& p = g_plan.parts[idx[i]];
        gap(cur, p.start_lba);
        if (g_plan_ok && g_plan.split && (p.flags & KIN_PART_KURONO)) {   // its range becomes two
            if (n < cap) out[n++] = { SEG_NEWK, g_plan.part_start_lba, g_plan.part_last_lba + 1, nullptr };
            if (n < cap) out[n++] = { SEG_NEWD, g_plan.data_start_lba, g_plan.data_last_lba + 1, nullptr };
            cur = g_plan.data_last_lba + 1;
            continue;
        }
        if (n < cap) out[n++] = { SEG_PART, p.start_lba, p.last_lba + 1, &p };
        if (p.last_lba + 1 > cur) cur = p.last_lba + 1;
    }
    // free space after the last partition stops 34 sectors short of the disk end (the gpt backup)
    gap(cur, total > 34 ? total - 34 : total);
    return n;
}

const char* kind_title(const KinPart& p) {
    if (p.flags & KIN_PART_KURONO) return !reinst_part() ? "Kurono" : g_plan.erase_valid ? (data_kept() ? "Kurono (replaced)" : "Kurono (erased)") : "Kurono (unfinished)";
    if (p.flags & KIN_PART_DATA) return "Kurono data";
    switch (p.kind) {
        case KPK_WINDOWS:  return "Windows";
        case KPK_WINEFI:   return "Windows boot (EFI)";
        case KPK_EFI:      return "EFI boot files";
        case KPK_MSR:      return "Windows reserved (MSR)";
        case KPK_RECOVERY: return "Windows recovery";
        case KPK_LINUX:    return "Linux";
        case KPK_SWAP:     return "Linux swap";
        case KPK_DATA:     return "Data";
        case KPK_KURONO_DATA: return "Kurono data";
        case KPK_MAC:      return "Mac";
        default: break;
    }
    return "Other";
}
// "NTFS, 1.6 TB" with the volume name when it has one
void seg_detail(const Seg& sg, uint32_t ss, char* out, int mx) {
    char sz[24];
    fmt_size((sg.e - sg.s) * (uint64_t)ss, sz, sizeof(sz));
    out[0] = 0;
    if (sg.t == SEG_FREE) { scpy(out, sz, mx); return; }
    if (sg.t == SEG_NEWK) { scpy(out, "FAT32, ", mx); scat(out, sz, mx); return; }
    if (sg.t == SEG_NEWL) { scpy(out, sz, mx); return; }
    if (sg.t == SEG_NEWD) { scpy(out, "ext4, ", mx); scat(out, sz, mx); return; }
    const KinPart& p = *sg.p;
    const char* fs = p.fstype;
    bool known = fs[0] && !(fs[0] == 'u' && fs[1] == 'n');
    if (known) {
        const char* up = fs[0] == 'n' ? "NTFS" : (fs[0] == 'f' ? "FAT32" : fs);
        scpy(out, up, mx); scat(out, ", ", mx);
    }
    scat(out, sz, mx);
    if (p.label[0] && !(p.flags & KIN_PART_KURONO)) { scat(out, ", ", mx); scat(out, p.label, mx); }
}
const char* seg_title(const Seg& sg) {
    if (sg.t == SEG_FREE) return "Free space";
    if (sg.t == SEG_NEWK) return "Kurono goes here";
    if (sg.t == SEG_NEWL) return "Linux for Kurono";
    if (sg.t == SEG_NEWD) return "Kurono data";
    return kind_title(*sg.p);
}
uint32_t seg_color(const Seg& sg) {
    if (sg.t == SEG_FREE) return 0xFFFFFF;
    if (sg.t == SEG_NEWK) return ROSE;
    if (sg.t == SEG_NEWL) return LXBLUE;
    if (sg.t == SEG_NEWD) return SAGE2;
    return part_color(*sg.p);
}

// the disk as one bar: what is there, and the new kurono part growing in
// with its own glow. Every segment keeps a visible width (a 16 MB reserved partition
// would be a hair on a 2 TB disk) and the big ones give up the room it takes. Free space
// is an empty outlined box with a hatch, never a filled colour.
void diskbar(int x, int y, int w, int h, float grow) {
    Seg sg[48];
    int n = build_segs(sg, 48);
    uint64_t total = disk_sectors();
    int r = h / 2;
    rrect(x, y, w, h, r, 0xFFFFFF, 150);
    routline(x, y, w, h, r, 1.0f * S, INK, 22);
    int pad = sc(4.0f), ir = (h - 2 * pad) / 2;
    int inner = w - 2 * pad;
    int minw = sc(16.0f);
    int wd[48];
    bool isbig[48];
    long long big = 0;
    int small_sum = 0;
    for (int i = 0; i < n; i++) {
        long long share = (long long)((sg[i].e - sg[i].s) * (uint64_t)inner / total);
        isbig[i] = share >= minw;
        if (!isbig[i]) { wd[i] = minw; small_sum += minw; }
        else { wd[i] = (int)share; big += share; }
    }
    if (small_sum + big > inner && big > 0) {
        long long room = inner - small_sum;
        if (room < 1) room = 1;
        for (int i = 0; i < n; i++) if (isbig[i]) wd[i] = (int)((long long)wd[i] * room / big);
    }
    int cx = x + pad;
    for (int i = 0; i < n; i++) {
        int sw = wd[i];
        if (i == n - 1) sw = x + w - pad - cx;   // the row ends at the bar's end
        if (sw < 3) { cx += sw; continue; }
        int rr = ir < sw / 2 ? ir : sw / 2;
        int sx = cx + 1, bw = sw - 2;
        if (sg[i].t == SEG_FREE) {
            // empty, outlined, hatched: nothing is on it
            rrect(sx, y + pad, bw, h - 2 * pad, rr, 0xFFFFFF, 90);
            routline(sx, y + pad, bw, h - 2 * pad, rr, 1.2f * S, INK3, 150);
            for (int hx = sx + rr; hx < sx + bw - rr; hx += sc(9.0f)) {
                int hh = h - 2 * pad - 2 * sc(3.0f);
                for (int k = 0; k < hh; k += 2) fill(hx + (k >> 1) % sc(9.0f), y + pad + sc(3.0f) + k, 1, 1, INK3, 70);
            }
        } else if (sg[i].t == SEG_NEWK) {
            int cw = iround(bw * clamp01(grow));
            rrect(sx, y + pad, bw, h - 2 * pad, rr, 0xFFFFFF, 70);
            routline(sx, y + pad, bw, h - 2 * pad, rr, 1.2f * S, ROSE, 200);
            if (cw > 0) {
                if (cw < 2 * rr) cw = 2 * rr < bw ? 2 * rr : bw;
                soft(sx, y + pad, cw, h - 2 * pad, rr, sc(12.0f), 0, GLOW_B, 70, true);
                rrect_g(sx, y + pad, cw, h - 2 * pad, rr, mixf(ROSE, ACC_A, 0.25f), ROSE, 255);
                fill(sx + rr, y + pad + 1, cw - 2 * rr, 1, 0xFFFFFF, 90);
            }
        } else if (sg[i].t == SEG_NEWL) {
            float g2 = clamp01(grow * 1.4f - 0.4f);
            int cw = iround(bw * g2);
            if (cw > 0) {
                if (cw < 2 * rr) cw = 2 * rr < bw ? 2 * rr : bw;
                rrect_g(sx, y + pad, cw, h - 2 * pad, rr, mixf(LXBLUE, ACC_A, 0.18f), LXBLUE, 255);
                fill(sx + rr, y + pad + 1, cw - 2 * rr, 1, 0xFFFFFF, 80);
            }
        } else if (sg[i].t == SEG_NEWD) {
            float g3 = clamp01(grow * 1.4f - 0.4f);
            int cw = iround(bw * g3);
            if (cw > 0) {
                if (cw < 2 * rr) cw = 2 * rr < bw ? 2 * rr : bw;
                rrect_g(sx, y + pad, cw, h - 2 * pad, rr, mixf(SAGE2, ACC_A, 0.18f), SAGE2, 255);
                fill(sx + rr, y + pad + 1, cw - 2 * rr, 1, 0xFFFFFF, 80);
            }
        } else {
            rrect(sx, y + pad, bw, h - 2 * pad, rr, part_color(*sg[i].p), 255);
            if (sg[i].p->flags & KIN_PART_KURONO) routline(sx, y + pad, bw, h - 2 * pad, rr, 1.4f * S, WARN, 200);
        }
        // the name inside a segment that is wide enough to hold it
        const char* nm = sg[i].t == SEG_PART ? kind_title(*sg[i].p) : (sg[i].t == SEG_FREE ? "Free" : (sg[i].t == SEG_NEWK ? "Kurono" : (sg[i].t == SEG_NEWD ? "Data" : "Linux")));
        float tpx = 12.5f * S;
        int tw = measure(1, tpx, nm);
        if (bw > tw + sc(18.0f) && (sg[i].t != SEG_NEWK || grow > 0.8f))
            text_c(1, sx + bw / 2, y + (h - iround(tpx * 1.2f)) / 2, tpx, nm, sg[i].t == SEG_FREE ? INK2 : INK, 255);
        cx += sw;
    }
}

int legend(int x, int y, int w) {
    Seg sg[48];
    int n = build_segs(sg, 48);
    const KinDisk& d = g_list.disks[g_sel];
    uint32_t ss = d.sector_size ? d.sector_size : 512;
    float px = 14.0f * S;
    int lh = n > 7 ? sc(20.0f) : sc(30.0f);   // many rows: tighter, so the page still fits a small screen
    // two columns when the panel is wide and there are many rows
    int cols = (w >= sc(760.0f) && n > 5) ? 2 : 1;
    int cw = w / cols;
    int rows = (n + cols - 1) / cols;
    for (int i = 0; i < n; i++) {
        int col = i / rows, row = i % rows;
        int cx = x + col * cw, cy = y + row * lh;
        uint32_t c = seg_color(sg[i]);
        bool newk = sg[i].t == SEG_NEWK || sg[i].t == SEG_NEWL || sg[i].t == SEG_NEWD || (sg[i].t == SEG_PART && (sg[i].p->flags & KIN_PART_KURONO));
        float dx = cx + sc(6.0f), dy = cy + px * 0.62f;
        if (sg[i].t == SEG_FREE) {
            circle(dx, dy, 5.2f * S, INK3, 200);
            circle(dx, dy, 3.6f * S, 0xFFFFFF, 255);
        } else circle(dx, dy, 5.2f * S, c, 255);
        const char* tt = seg_title(sg[i]);
        int tw = text(1, cx + sc(18.0f), cy, px, tt, newk ? INK : INK, 255);
        char det[96];
        seg_detail(sg[i], ss, det, sizeof(det));
        text(0, cx + sc(18.0f) + tw + sc(10.0f), cy, px, det, INK2, 255);
    }
    return rows * lh;
}

// the name of the partition just before a free gap ("after Windows"), so the gaps can be told apart
const char* gap_after_name(uint64_t gap_start_lba) {
    const KinPart* best = nullptr;
    for (uint32_t i = 0; i < g_plan.parts_n && i < KIN_MAX_PARTS; i++) {
        const KinPart& p = g_plan.parts[i];
        if (p.last_lba < gap_start_lba && (!best || p.last_lba > best->last_lba)) best = &p;
    }
    return best ? kind_title(*best) : nullptr;
}

// one line per free gap: a radio card of a single row
int gap_row(int id, int x, int y, int w, const char* title, const char* sub, bool sel) {
    item();
    int rh = sc(40.0f);
    CtlRect& c = reg(id, x, y, w, rh, true);
    float s = selv(c, sel);
    int lift;
    card_bg(c, x, y, w, rh, s, &lift);
    int tx = x + sc(18.0f);
    int tw = text(1, tx, y + lift + (rh - iround(15.0f * S * 1.22f)) / 2, 15.0f * S, title, INK, 255);
    text(0, tx + tw + sc(10.0f), y + lift + (rh - iround(13.5f * S * 1.22f)) / 2, 13.5f * S, sub, INK2, 255);
    radio(x + w - sc(28.0f), y + lift + rh / 2.0f, s);
    focus_ring(c, x, y + lift, w, rh, sc(14.0f));
    return rh;
}

// where Kurono goes (when the disk has several free gaps) and how big it is
int kurono_place_size(int x, int y, int w) {
    int y0 = y;
    uint32_t ss = g_list.disks[g_sel].sector_size ? g_list.disks[g_sel].sector_size : 512;
    if (g_plan.gaps_n > 1) {
        item();
        text(1, x, y, 15.0f * S, "Where Kurono goes", INK, 255);
        y += sc(22.0f);
        for (uint32_t i = 0; i < g_plan.gaps_n && i < 5; i++) {
            char t[64], sub[128], sz[24];
            fmt_size((g_plan.gaps[i].last_lba - g_plan.gaps[i].start_lba + 1) * (uint64_t)ss, sz, sizeof(sz));
            scpy(t, "Free space, ", sizeof(t)); scat(t, sz, sizeof(t));
            const char* an = gap_after_name(g_plan.gaps[i].start_lba);
            if (an) { scpy(sub, "after ", sizeof(sub)); scat(sub, an, sizeof(sub)); }
            else scpy(sub, "at the start of the disk", sizeof(sub));
            y += gap_row(C_GAP0 + (int)i, x, y, w, t, sub, i == g_plan.gap_sel) + sc(6.0f);
        }
        y += sc(10.0f);
    }
    if (part_resizable()) {
        item();
        text(1, x, y, 15.0f * S, "Size of Kurono", INK, 255);
        y += sc(22.0f);
        int bw = sc(46.0f), bh = sc(34.0f);
        button(C_KDN, x, y, bw, bh, "-", false, !g_plan_pending && g_plan.part_bytes > g_plan.part_min_bytes);
        button(C_KUP, x + bw + sc(10.0f), y, bw, bh, "+", false, !g_plan_pending && g_plan.part_bytes < g_plan.part_max_bytes);
        char lab[64], mx[24];
        fmt_size(g_plan.part_bytes, lab, sizeof(lab));
        fmt_size(g_plan.part_max_bytes, mx, sizeof(mx));
        scat(lab, " of up to ", sizeof(lab)); scat(lab, mx, sizeof(lab));
        text(1, x + 2 * bw + sc(26.0f), y + (bh - iround(15.5f * S * 1.22f)) / 2, 15.5f * S, lab, INK, 255);
        button(C_KALL, x + w - sc(170.0f), y, sc(170.0f), bh, "Use all free space", false, !g_plan_pending && g_plan.part_bytes < g_plan.part_max_bytes);
        y += bh + sc(4.0f);
        // what the extra room is for, plainly: the user's files (KURONO.KFS) stop at 3 GB
        char note[256], kf[24];
        if (g_plan.data_bytes) {
            scpy(note, "Boot and system files live here; your files and apps live on the data partition.", sizeof(note));
        } else {
            fmt_size(g_plan.kfs_cap_bytes, kf, sizeof(kf));
            scpy(note, "Your files live in a store of up to ", sizeof(note)); scat(note, kf, sizeof(note));
            scat(note, ". A bigger partition does not make that store bigger; the rest is free room for Linux disks and downloads.", sizeof(note));
        }
        y += para(0, x, y, 13.5f * S, 19.0f * S, note, w, INK2, 255, 3);
    }
    return y - y0;
}

// how big KURONO-DATA is: default all the free gap left after KURONO and Linux
int data_place_size(int x, int y, int w) {
    int y0 = y;
    if (!g_plan.data_bytes) return 0;
    item();
    text(1, x, y, 15.0f * S, "Size of KURONO-DATA", INK, 255);
    y += sc(22.0f);
    int bw = sc(46.0f), bh = sc(34.0f);
    button(C_DDN, x, y, bw, bh, "-", false, !g_plan_pending && data_resizable() && g_plan.data_bytes > g_plan.data_min_bytes);
    button(C_DUP, x + bw + sc(10.0f), y, bw, bh, "+", false, !g_plan_pending && data_resizable() && g_plan.data_bytes < g_plan.data_max_bytes);
    char lab[64], mx[24];
    fmt_size(g_plan.data_bytes, lab, sizeof(lab));
    fmt_size(g_plan.data_max_bytes, mx, sizeof(mx));
    scat(lab, " of up to ", sizeof(lab)); scat(lab, mx, sizeof(lab));
    text(1, x + 2 * bw + sc(26.0f), y + (bh - iround(15.5f * S * 1.22f)) / 2, 15.5f * S, lab, INK, 255);
    button(C_DALL, x + w - sc(170.0f), y, sc(170.0f), bh, "Use all free space", false, !g_plan_pending && g_plan.data_bytes < g_plan.data_max_bytes);
    y += bh + sc(4.0f);
    y += para(0, x, y, 13.5f * S, 19.0f * S,
              g_plan.data_keep ? "Your files, apps and settings live here. This partition stays as it is."
                               : "Your files, apps and settings live here. This install formats it as ext4.", w, INK2, 255, 2);
    return y - y0;
}

// where linux goes: a 3 GB file inside KURONO, or its own partition with a size
int lx_disk_choice(int x, int y, int w) {
    int y0 = y;
    item();
    text(1, x, y, 15.0f * S, "Linux disk", INK, 255);
    y += sc(22.0f);
    int gap = sc(8.0f);
    y += choice(C_LXD0, x, y, w, "Inside Kurono", "A 3 GB disk file in the Kurono partition.", g_lxd == 0) + gap;
    char sub[128];
    if (g_lxd == 1 && g_plan.lx_bytes) {
        char sz[24], mx[24];
        fmt_size(g_plan.lx_bytes, sz, sizeof(sz));
        fmt_size(g_plan.lx_max_bytes, mx, sizeof(mx));
        scpy(sub, sz, sizeof(sub)); scat(sub, " next to Kurono, up to ", sizeof(sub)); scat(sub, mx, sizeof(sub));
        scat(sub, ". More room for apps and drivers.", sizeof(sub));
    } else if (g_lxd == 1 && g_plan_pending) {
        scpy(sub, "Reading the free space...", sizeof(sub));
    } else {
        scpy(sub, "A separate Linux partition next to Kurono, as big as you like.", sizeof(sub));
    }
    y += choice(C_LXD1, x, y, w, "Its own partition", sub, g_lxd == 1);
    if (g_lxd == 1 && g_plan.lx_bytes) {
        item();
        y += sc(12.0f);
        int bw = sc(46.0f), bh = sc(34.0f);
        uint32_t cur = lxp_shown_gb(), mxg = lxp_max_gb();
        button(C_SZDN, x, y, bw, bh, "-", false, !g_plan_pending && cur > InstallerDisk::GUEST_PART_MIN_MB / 1024u);
        button(C_SZUP, x + bw + sc(10.0f), y, bw, bh, "+", false, !g_plan_pending && cur < mxg);
        char lab[48];
        fmt_size(g_plan.lx_bytes, lab, sizeof(lab));
        scat(lab, " for Linux", sizeof(lab));
        text(1, x + 2 * bw + sc(26.0f), y + (bh - iround(15.5f * S * 1.22f)) / 2, 15.5f * S, lab, INK, 255);
        y += bh;
    }
    return y - y0;
}

// where the boot files go. The shared card is only offered when
// the disk has a FAT32 EFI system partition, and its sub-line says what will be
// written and what will not: two files under \EFI\KURONO\ and one boot entry, and
// nothing else on that partition.
int boot_choice(int x, int y, int w) {
    int y0 = y;
    item();
    text(1, x, y, 15.0f * S, "Boot files", INK, 255);
    y += sc(22.0f);
    int gap = sc(8.0f);
    char sub[256];
    if (g_plan.esp_n) {
        char sz[24];
        fmt_size(g_plan.esp_free_bytes, sz, sizeof(sz));
        if (g_plan.esp_n == 1) {
            scpy(sub, "Adds EFI\\KURONO and a boot entry; nothing else there changes. ", sizeof(sub));
            if (g_plan.esp_free_bytes) { scat(sub, sz, sizeof(sub)); scat(sub, " free there; only EFI\\KURONO and the boot entry change.", sizeof(sub)); }
        } else {
            char n[8]; int nn = 0, v = (int)g_plan.esp_n;
            char rev[4]; int rn = 0;
            while (v) { rev[rn++] = (char)('0' + v % 10); v /= 10; }
            while (rn) n[nn++] = rev[--rn];
            n[nn] = 0;
            scpy(sub, n, sizeof(sub));
            scat(sub, " EFI partitions here; the Kurono boot files go on the one you pick.", sizeof(sub));
        }
        y += choice(C_BOOT1, x, y, w, g_plan.esp_rec ? "Use the existing EFI partition (recommended)" : "Use the existing EFI partition",
                     sub, g_boot == 1) + gap;
        if (g_boot == 1) {
            // which ESP, when there are several
            if (g_plan.esp_n > 1) {
                int k = 0;
                for (uint32_t i = 0; i < g_plan.parts_n && i < KIN_MAX_PARTS; i++) {
                    if (!(g_plan.parts[i].flags & KIN_PART_ESP)) continue;
                    if (k >= (int)(C_ESPN - C_ESP0)) break;
                    char t[96], d[96];
                    const KinPart& p = g_plan.parts[i];
                    scpy(t, kind_title(p), sizeof(t));
                    scat(t, "  ", sizeof(t));
                    scat(t, p.name, sizeof(t));
                    fmt_size(p.bytes, d, sizeof(d));
                    scat(d, "  ", sizeof(d));
                    bool sel = g_boot_esp_start ? p.start_lba == g_boot_esp_start
                                                : (g_plan.esp_sel != 0xFFFFFFFFu && g_plan.esp_sel < KIN_MAX_PARTS &&
                                                   g_plan.parts[g_plan.esp_sel].start_lba == p.start_lba);
                    y += gap_row(C_ESP0 + k, x, y, w, t, d, sel) + sc(6.0f);
                    k++;
                }
            } else {
                item();
                y += para(0, x, y, 13.5f * S, 19.0f * S,
                          g_plan.esp_why[0] ? g_plan.esp_why : "Kurono adds an EFI\\KURONO folder and a boot entry to it. Nothing else there is touched.",
                          w, INK2, 255, 2);
            }
        }
    } else {
        scpy(sub, "This disk has no FAT32 EFI partition, so Kurono's boot files stay in the Kurono partition.", sizeof(sub));
        y += para(0, x, y, 13.5f * S, 19.0f * S, sub, w, INK2, 255, 2);
    }
    y += gap;
    y += choice(C_BOOT0, x, y, w, "Only in the Kurono partition",
                 g_plan.esp_n ? "Other partitions stay as they are. Kurono OS is added to the boot menu."
                              : "Boot Kurono through a boot manager such as GRUB.",
                 g_boot == 0);
    return y - y0;
}

int draw_layout(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    g_tight_page = true;
    char sub[128];
    sub[0] = 0;
    if (g_list.count) {
        const KinDisk& d = g_list.disks[g_sel];
        char sz[24];
        model_cpy(sub, d.model[0] ? d.model : d.name, 80);
        fmt_size(d.bytes, sz, sizeof(sz));
        scat(sub, ", ", sizeof(sub)); scat(sub, sz, sizeof(sub));
    }
    y += title_block(x, y, w, "Disk layout", sub[0] ? sub : nullptr);
    y += sc(8.0f);
    item();
    if (g_plan_pending && !g_plan_quiet) {
        text(0, x, y, 15.5f * S, "Reading the disk...", INK2, 255);
        y += sc(30.0f);
        searching(x, y, w);
        y += sc(10.0f);
    } else {
        // no plan and nothing on the disk: no bar, just the reason
        if (g_plan_ok || g_plan.parts_n > 0) {
            float grow = g_capturing ? 1.0f : spring01((float)(int32_t)(g_now - g_page_t0 - 260) / 1000.0f, 0.9f, 0.9f);
            diskbar(x, y, w, sc(40.0f), grow);
            y += sc(44.0f);
            item();
            y += legend(x, y, w);
            y += sc(8.0f);
        }
        const char* msg = nullptr;
        uint32_t mc = INK2;
        char why[192];
        char rmsg[384];
        if (g_plan.mode == KIN_PLAN_EXISTING) {
            msg = !g_plan.can_erase ? "Kurono is already installed on this disk."
                : data_kept() ? "Kurono is already installed on this disk. To leave it as it is, close the setup: nothing has been changed. "
                                "Or install it again: the system is replaced; your files, accounts and settings are kept."
                              : "Kurono is already installed on this disk. To keep it, close the setup: nothing has been changed. "
                                "Or erase it and install again: every file, account, setting and app in that Kurono is deleted.";
            mc = INK;
        }
        else if (g_plan_ok && g_plan.erase_valid && data_kept()) {
            msg = "This replaces the Kurono system on this disk. Your files, accounts, settings and apps are on KURONO-DATA "
                  "and are kept. Every other partition stays as it is.";
            mc = INK;
        }
        else if (g_plan_ok && g_plan.erase_valid) {
            char ksz[24], dsz[24];
            fmt_size(g_plan.part_bytes, ksz, sizeof(ksz));
            fmt_size(g_plan.data_bytes, dsz, sizeof(dsz));
            scpy(rmsg, "This erases KURONO (", sizeof(rmsg)); scat(rmsg, ksz, sizeof(rmsg));
            scat(rmsg, ") and deletes its files, accounts, settings and apps. It may still hold files from an unfinished install.", sizeof(rmsg));
            if (g_plan.data_bytes) {
                scat(rmsg, " It also formats KURONO-DATA (", sizeof(rmsg)); scat(rmsg, dsz, sizeof(rmsg));
                scat(rmsg, ") as ext4 and deletes its files.", sizeof(rmsg));
            }
            scat(rmsg, " Every other partition stays as it is.", sizeof(rmsg));
            msg = rmsg; mc = WARN;
        }
        else if (g_plan_ok && g_plan.mode == KIN_PLAN_REINSTALL) {
            // an install that stopped part way: say what is wrong and what will happen
            char ksz[24], dsz[24];
            fmt_size(g_plan.part_bytes, ksz, sizeof(ksz));
            fmt_size(g_plan.data_bytes, dsz, sizeof(dsz));
            scpy(rmsg, "An earlier Kurono install on this disk did not finish (", sizeof(rmsg));
            scat(rmsg, g_plan.broken_why, sizeof(rmsg));
            scat(rmsg, "). Reinstall here formats KURONO (", sizeof(rmsg)); scat(rmsg, ksz, sizeof(rmsg));
            scat(rmsg, ")", sizeof(rmsg));
            if (g_plan.data_bytes && !g_plan.data_keep) {
                scat(rmsg, " and KURONO-DATA (", sizeof(rmsg)); scat(rmsg, dsz, sizeof(rmsg));
                scat(rmsg, ") as ext4", sizeof(rmsg));
            }
            scat(rmsg, g_plan.data_keep ? " again. Your files on KURONO-DATA and all other partitions stay as they are."
                                        : " again. Other partitions stay as they are.", sizeof(rmsg));
            msg = rmsg; mc = INK;
        } else if (!g_plan_ok) {
            scpy(why, g_err[0] ? g_err : "There is not enough free space on this disk.", sizeof(why));
            cap1(why);
            msg = why; mc = WARN;
        } else if (g_plan.os_line[0]) {
            scpy(why, g_plan.os_line, sizeof(why)); cap1(why);
            msg = why; mc = WARN;
        } else if (new_part()) {
            msg = g_plan.mode == KIN_PLAN_CREATE ? "This disk is empty. Kurono will create new partitions on it."
                : (g_plan.mode == KIN_PLAN_CONVERT ? "The disk will be converted to GPT. Existing partitions are kept."
                                                   : "Kurono will be installed in the free space. Other partitions are kept.");
        }
        if (msg) { item(); y += para(0, x, y, 15.5f * S, 23.0f * S, msg, w, mc, 255); }
        if (g_plan_ok && (new_part())) y += kurono_place_size(x, y + sc(8.0f), w) + sc(8.0f);
        if (g_plan_ok && !g_plan_pending && (new_part() || reinst_part())) y += boot_choice(x, y + sc(8.0f), w) + sc(8.0f);
        if (g_lx && g_lxp_allowed && g_plan.mode != KIN_PLAN_EXISTING) y += lx_disk_choice(x, y + sc(8.0f), w) + sc(8.0f);
        if (g_plan_ok && !g_plan_pending && g_plan.data_bytes) y += data_place_size(x, y + sc(4.0f), w) + sc(8.0f);
    }
    y += sc(10.0f);
    y += nav_buttons(x, y, w, "Back", can_erase() ? (data_kept() ? "Install again" : "Erase and reinstall") : reinst_part() && !g_plan.erase_valid ? "Reinstall here" : "Continue",
                     (g_plan_ok || can_erase()) && !g_plan_pending);
    g_tight_page = false;
    return y - y0;
}

const char* table_text(uint32_t m) {
    if (m == KIN_PLAN_CREATE) return "New GPT";
    if (m == KIN_PLAN_APPEND) return "Existing GPT";
    if (m == KIN_PLAN_CONVERT) return "MBR to GPT";
    if (m == KIN_PLAN_REINSTALL && g_plan.split) return "KURONO split in two";
    if (m == KIN_PLAN_EXISTING || m == KIN_PLAN_REINSTALL) return "Unchanged";
    return "None";
}

int draw_confirm(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    y += title_block(x, y, w, "Ready to install", nullptr);
    y += sc(10.0f);
    char dl[64], np[48];
    if (g_list.count) model_cpy(dl, g_list.disks[g_sel].model[0] ? g_list.disks[g_sel].model : g_list.disks[g_sel].name, sizeof(dl));
    else scpy(dl, "?", sizeof(dl));
    fmt_size(g_plan.part_bytes, np, sizeof(np));
    scat(np, ", FAT32", sizeof(np));
    if (reinst_part()) scat(np, ", formatted again", sizeof(np));   // say which partition is wiped
    float px = 15.5f * S;
    int kx = x, vx = x + sc(150.0f);
    char lxv[64], lxdv[64];
    if (g_lx) { scpy(lxv, lx_name(g_lx), sizeof(lxv)); scat(lxv, g_net_ok ? ", after the install" : ", later", sizeof(lxv)); }
    else scpy(lxv, "None", sizeof(lxv));
    // where it goes: its own partition (size) or a file inside KURONO
    if (lx_on_part() && g_plan.lx_bytes) { fmt_size(g_plan.lx_bytes, lxdv, sizeof(lxdv)); scat(lxdv, ", its own partition", sizeof(lxdv)); }
    else { fmt_size((uint64_t)LinuxGet::ImageMb(g_lx == 2 ? VMHost::DISTRO_DEBIAN : VMHost::DISTRO_ALPINE) << 20, lxdv, sizeof(lxdv)); scat(lxdv, ", inside Kurono", sizeof(lxdv)); }
    // where the boot files go: the ESP and the boot entry, or own only
    char bt[72];
    if (g_boot && g_plan.esp_n) {
        scpy(bt, "EFI partition + boot entry", sizeof(bt));
    } else scpy(bt, "Kurono partition only", sizeof(bt));
    char dv[64];
    bool has_data = g_plan.data_bytes != 0;
    if (has_data) { fmt_size(g_plan.data_bytes, dv, sizeof(dv)); scat(dv, g_plan.data_keep ? ", kept as it is" : ", ext4, formatted", sizeof(dv)); }
    else scpy(dv, "None", sizeof(dv));
    const char* ks[7];
    const char* vs[7];
    int rows = (g_lx_page ? (g_lx ? 5 : 4) : 3) + 1;
    if (has_data) {
        ks[0] = "Disk"; vs[0] = dl;
        ks[1] = "Partition"; vs[1] = np;
        ks[2] = "Table"; vs[2] = table_text(g_plan.mode);
        ks[3] = "Linux"; vs[3] = lxv;
        ks[4] = "KURONO-DATA"; vs[4] = dv;
        ks[5] = "Linux disk"; vs[5] = lxdv;
        ks[6] = "Boot files"; vs[6] = bt;
        rows++;
    } else {
        ks[0] = "Disk"; vs[0] = dl;
        ks[1] = "Partition"; vs[1] = np;
        ks[2] = "Table"; vs[2] = table_text(g_plan.mode);
        ks[3] = "Linux"; vs[3] = lxv;
        ks[4] = "Linux disk"; vs[4] = lxdv;
        ks[5] = "Boot files"; vs[5] = bt;
        ks[6] = ""; vs[6] = "";
    }
    if (rows > 7) rows = 7;
    item();
    int rh = sc(34.0f);
    rrect(x, y, w, rows * rh + sc(12.0f), sc(16.0f), 0xFFFFFF, 80);
    y += sc(6.0f);
    for (int i = 0; i < rows; i++) {
        if (i) fill(x + sc(16.0f), y, w - sc(32.0f), 1, INK, 18);
        text(0, kx + sc(16.0f), y + sc(8.0f), px, ks[i], INK3, 255);
        text(1, vx, y + sc(8.0f), px, vs[i], INK, 255);
        y += rh;
    }
    y += sc(14.0f);
    item();
    y += para(0, x, y, 13.5f * S, 19.0f * S, "Adds Kurono OS to your PC's boot menu. Windows and your other systems stay first.",
              w, INK2, 255, 2) + sc(8.0f);
    if (need_keep()) {
        item();
        checkbox(C_ACK1, x, y, w, "Keep the existing partitions", g_ack_keep);
        y += g_cs[C_ACK1].h + sc(4.0f);
    }
    if (g_plan.need_convert) {
        item();
        checkbox(C_ACK2, x, y, w, "Convert this disk to GPT", g_ack_conv);
        y += g_cs[C_ACK2].h + sc(4.0f);
    }
    if (g_plan.os_line[0]) {
        item();
        char ol[64]; scpy(ol, g_plan.os_line, sizeof(ol)); cap1(ol);
        y += sc(6.0f);
        text(1, x, y, px, ol, WARN, 255);
        y += sc(30.0f);
    }
    if (g_plan.need_os_ack) {
        item();
        char tick[192];
        if (g_plan.data_keep) {
            checkbox(C_ACK3, x, y, w, g_plan.erase_valid ? "Replace the Kurono system, keep my files" : "Format the unfinished KURONO partition again, keep my files", g_ack_os);
        } else if (g_plan.erase_valid) {
            char ksz[24], dsz[24];
            fmt_size(g_plan.part_bytes, ksz, sizeof(ksz));
            scpy(tick, "Erase KURONO (", sizeof(tick)); scat(tick, ksz, sizeof(tick));
            if (g_plan.data_bytes) {
                fmt_size(g_plan.data_bytes, dsz, sizeof(dsz));
                scat(tick, ") and format KURONO-DATA (", sizeof(tick)); scat(tick, dsz, sizeof(tick));
                scat(tick, "); all files go, and it may still hold files", sizeof(tick));
            } else {
                scat(tick, "), with all its files; it may still hold files", sizeof(tick));
            }
            checkbox(C_ACK3, x, y, w, tick, g_ack_os);
        } else if (g_plan.mode == KIN_PLAN_REINSTALL) {
            char ksz[24], dsz[24];
            fmt_size(g_plan.part_bytes, ksz, sizeof(ksz));
            scpy(tick, "Format KURONO (", sizeof(tick)); scat(tick, ksz, sizeof(tick));
            if (g_plan.data_bytes) {
                fmt_size(g_plan.data_bytes, dsz, sizeof(dsz));
                scat(tick, ") and KURONO-DATA (", sizeof(tick)); scat(tick, dsz, sizeof(tick));
                scat(tick, ") again", sizeof(tick));
            } else {
                scat(tick, ") again", sizeof(tick));
            }
            checkbox(C_ACK3, x, y, w, tick, g_ack_os);
        } else {
            checkbox(C_ACK3, x, y, w, "Install anyway", g_ack_os);
        }
        y += g_cs[C_ACK3].h + sc(4.0f);
    }
    y += sc(24.0f);
    y += nav_buttons(x, y, w, "Back", reinst_part() ? "Reinstall" : "Install", ready());
    return y - y0;
}

// the account step
bool user_ok() { return UserManager::IsUsernameValid(g_f[1].buf) && !seq(g_f[1].buf, "root"); }
bool pw_ok() { return g_f[2].len >= 6; }
bool pw_match() {
    if (g_f[2].len != g_f[3].len) return false;
    for (int i = 0; i < g_f[2].len; i++) if (g_f[2].buf[i] != g_f[3].buf[i]) return false;
    return true;
}
bool name_ok() {
    for (int i = 0; i < g_f[0].len; i++) if (g_f[0].buf[i] == ':' || (unsigned char)g_f[0].buf[i] < 0x20) return false;
    return true;
}
bool acct_ready() { return user_ok() && pw_ok() && pw_match() && name_ok(); }

void initials(const char* name, char out[3]) {
    out[0] = out[1] = out[2] = 0;
    int i = 0;
    while (name[i] == ' ') i++;
    if (name[i]) out[0] = name[i];
    for (; name[i]; i++) if (i > 0 && name[i - 1] == ' ' && name[i] != ' ') { out[1] = name[i]; break; }
    for (int k = 0; k < 2; k++) if (out[k] >= 'a' && out[k] <= 'z') out[k] = (char)(out[k] - 32);
}

int draw_account(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    y += title_block(x, y, w, "Create your account", "You will use it to sign in to Kurono.");
    y += sc(16.0f);
    // the picture the sign-in screen will show, and the ones to choose from
    item();
    {
        float r = 27.0f * S;
        float cx = x + r, cy = y + r;
        circle(cx, cy, r + 4.0f * S, 0xFFFFFF, 60);
        picture(cx, cy, r, AvatarArt::FIRST + g_avatar, 255);
        float sx = x + 2.0f * r + 22.0f * S, pitch = 36.0f * S, sr = 13.0f * S;
        float scy = cy;
        for (int i = 0; i < 8; i++) {
            float scx = sx + sr + i * pitch;
            CtlRect& c = reg(C_AV0 + i, iround(scx - sr - 4.0f * S), iround(scy - sr - 4.0f * S), iround(2 * sr + 8.0f * S), iround(2 * sr + 8.0f * S), true);
            float z = 1.0f + 0.12f * c.hov;
            picture(scx, scy, sr * z, AvatarArt::FIRST + i, 255);
            if (c.foc > 0.01f) ring(scx, scy, sr + 7.0f * S, 2.0f * S, ACC, iround(220.0f * c.foc));
        }
        // the selection ring slides between the swatches
        float rx = sx + sr + g_av_x.x * pitch;
        ring(rx, scy, sr + 4.5f * S, 2.2f * S, 0xFFFFFF, 245);
        y += iround(2.0f * r) + sc(20.0f);
    }
    // the fields
    const char* uh = nullptr; bool ubad = false;
    // while the name is being typed the derived username may be short: no
    // complaint until it is typed by hand, left, or Continue is pressed
    bool ushow = g_user_edited || g_f[1].left || g_acct_tried;
    if (g_f[1].len && !UserManager::IsUsernameValid(g_f[1].buf) && ushow) { uh = "Use 3 to 31 lowercase letters, numbers, - or _."; ubad = true; }
    else if (seq(g_f[1].buf, "root")) { uh = "This name is reserved."; ubad = true; }
    else if (!g_f[1].len && g_acct_tried) { uh = "Choose a username."; ubad = true; }
    y += field(C_F_NAME, x, y, w, "Full name", g_f[0], FM_TEXT, "Your name", nullptr, false, false) + sc(14.0f);
    y += field(C_F_USER, x, y, w, "Username", g_f[1], FM_TEXT, "username", uh, ubad, false) + sc(14.0f);
    // the picture of the page leaving after Continue: the passwords are wiped
    // by then, so it shows their dots, not empty fields with complaints
    bool ghost = g_capturing && g_acct == ACCT_CREATING;
    Field fpw = g_f[2], fcf = g_f[3];
    if (ghost) { fpw.len = g_ghost_pw; fcf.len = g_ghost_pw; memset(fpw.pop, 0, sizeof(fpw.pop)); memset(fcf.pop, 0, sizeof(fcf.pop)); }
    y += field(C_F_PW, x, y, w, "Password", fpw, FM_PASSWORD, "At least 6 characters", nullptr, false, false);
    // strength: four bars that fill and change colour
    {
        y += sc(8.0f);
        int st = ghost ? g_ghost_st : (g_f[2].len ? UserManager::MeasurePassword(g_f[2].buf) : -1);
        bool shortpw = !ghost && g_f[2].len > 0 && g_f[2].len < 6;
        static const char* const names[4] = { "Weak", "Fair", "Strong", "Very strong" };
        static const uint32_t cols[4] = { WARN, AMBER, SAGE, SAGE2 };
        const char* lab = shortpw && (g_f[2].left || g_acct_tried) ? "Use at least 6 characters." : (st >= 0 ? names[st] : "");
        uint32_t lc = shortpw && (g_f[2].left || g_acct_tried) ? WARN : (st >= 0 ? cols[st] : INK3);
        int lw = sc(150.0f);
        int bw = (w - lw - sc(3.0f * 6.0f)) / 4;
        int bh = sc(4.0f) < 3 ? 3 : sc(4.0f);
        for (int i = 0; i < 4; i++) {
            int bx = x + i * (bw + sc(6.0f));
            rrect(bx, y + sc(6.0f), bw, bh, bh / 2, INK, 26);
            if (st >= i) rrect(bx, y + sc(6.0f), bw, bh, bh / 2, cols[st], 255);
        }
        if (lab[0]) {
            int tw = measure(0, 13.0f * S, lab);
            text(0, x + w - tw, y, 13.0f * S, lab, lc, 255);
        }
        y += sc(22.0f) + sc(14.0f);
    }
    const char* ch = nullptr;
    if (g_f[3].len && !pw_match() && (g_f[3].left || g_f[3].len >= g_f[2].len || g_acct_tried)) ch = "The passwords do not match.";
    else if (!g_f[3].len && g_acct_tried) ch = "Enter the password again.";
    if (ghost) ch = nullptr;
    y += field(C_F_PW2, x, y, w, "Confirm password", fcf, FM_PASSWORD, nullptr, ch, true, ghost || (g_f[3].len > 0 && pw_ok() && pw_match()));
    y += sc(26.0f);
    if (g_firstboot) {
        y += nav_buttons(x, y, w, "Back", "Continue", ghost || acct_ready());
        return y - y0;
    }
    item();
    int bh = sc(50.0f);
    button(C_PRIMARY, x, y, w, bh, "Continue", true, acct_ready());
    y += bh;
    return y - y0;
}

// a glowing disc whose check is drawn in, t seconds after it began
int success_mark(int x, int y, float t) {
    float r = 26.0f * S, cx = x + r, cy = y + r;
    float z = spring01(t, 0.5f, 0.55f), k = clamp01((t - 0.25f) / 0.45f);
    if (z > 0.01f) {
        circle(cx, cy, r * z + 10.0f * S, GLOW_B, iround(45.0f * clamp01(z)));
        circle(cx, cy, r * z, mixf(ACC_A, ACC_B, 0.45f), 255);
        stroke(cx - 9.0f * S, cy + 0.5f * S, cx - 2.5f * S, cy + 7.0f * S, k * 2.2f, 1.9f * S, 0xFFFFFF, 255);
        if (k > 0.45f) stroke(cx - 2.5f * S, cy + 7.0f * S, cx + 10.0f * S, cy - 6.5f * S, (k - 0.45f) / 0.55f, 1.9f * S, 0xFFFFFF, 255);
    }
    return iround(2.0f * r);
}

const int RESTART_S = 15;   // the installer's done page restarts by itself

int draw_done(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    item();
    y += success_mark(x, y, g_capturing ? 2.0f : (float)(int32_t)(g_now - g_page_t0 - 150) / 1000.0f) + sc(22.0f);
    item();
    text(1, x, y, 34.0f * S, g_handoff ? "Kurono is installed" : "Installation complete", INK, 255);
    y += sc(56.0f);
    bool refused = InstallerDisk::BootEntryState() == 2;
    if (refused) {
        item();
        y += para(0, x, y, 15.0f * S, 22.0f * S, "Your PC did not accept a new line in its boot menu, so it will not start Kurono by itself. "
                  "Start \\EFI\\KURONO\\KURONO.EFI from the Kurono partition with your boot manager, or run this setup "
                  "again and choose \"Use the existing EFI partition\".", w, WARN, 255, 6) + sc(14.0f);
    }
    // where to find it on the next power on
    auto later = [&]() {
        item();
        y += para(0, x, y, 14.0f * S, 20.0f * S, "Later, start Kurono by choosing Kurono OS in your PC's boot menu: usually F12 on "
                  "Lenovo and Dell, F11 on MSI, F8 on ASUS, F9 on HP.", w, INK2, 255, 3);
    };
    if (g_handoff && !refused) {
        // the first boot finishes the setup: restart into it
        item();
        int left = RESTART_S - (int)((int32_t)(g_now - g_page_t0) / 1000);
        if (left < 0) left = 0;
        char l[160], n[8];
        utoa((uint64_t)left, n);
        scpy(l, "Remove the installation media. Your computer restarts into Kurono in ", sizeof(l));
        scat(l, n, sizeof(l));
        scat(l, left == 1 ? " second to finish setting up." : " seconds to finish setting up.", sizeof(l));
        y += para(0, x, y, 16.0f * S, 24.0f * S, l, w, INK2, 255);
        y += sc(12.0f);
        later();
        y += sc(24.0f);
        item();
        int bh = sc(50.0f), bw = (w - sc(12.0f)) / 2;
        button(C_PRIMARY, x, y, bw, bh, "Restart Now", true, true);
        button(C_SECOND, x + bw + sc(12.0f), y, bw, bh, "Later", false, true);
        y += bh;
        return y - y0;
    }
    if (g_dl_note[0]) {
        item();
        y += para(0, x, y, 16.0f * S, 24.0f * S, g_dl_note, w, g_dl_ok ? INK2 : WARN, 255);
        y += sc(12.0f);
    }
    item();
    y += para(0, x, y, 16.0f * S, 24.0f * S, "Remove the installation media and restart your computer.", w, INK2, 255);
    y += sc(12.0f);
    if (!refused) later();
    y += sc(24.0f);
    item();
    int bh = sc(50.0f), bw = (w - sc(12.0f)) / 2;
    button(C_PRIMARY, x, y, bw, bh, "Restart Now", true, true);
    button(C_SECOND, x + bw + sc(12.0f), y, bw, bh, "Later", false, true);
    y += bh;
    return y - y0;
}

int draw_error(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    item();
    {
        float r = 22.0f * S, cx = x + r, cy = y + r;
        circle(cx, cy, r + 8.0f * S, WARN, 40);
        circle(cx, cy, r, WARN, 255);
        fill(iround(cx - 1.5f * S), iround(cy - 10.0f * S), sc(3.0f), sc(12.0f), 0xFFFFFF, 255);
        circle(cx, cy + 7.5f * S, 1.9f * S, 0xFFFFFF, 255);
        y += iround(2.0f * r) + sc(20.0f);
    }
    item();
    text(1, x, y, 32.0f * S, g_started ? "Installation failed" : "Kurono was not installed", INK, 255);
    y += sc(54.0f);
    char why[192];
    scpy(why, g_err[0] ? g_err : g_st.detail, sizeof(why));
    cap1(why);
    item();
    if (why[0]) { y += para(0, x, y, 16.0f * S, 24.0f * S, why, w, WARN, 255); y += sc(10.0f); }
    // the job never ran: nothing touched the disk. once it ran, say so plainly
    y += para(0, x, y, 15.5f * S, 23.0f * S,
              g_started ? "The disk may be partly written. Start over or choose another disk."
                        : "No changes were made.", w, INK2, 255);
    y += sc(30.0f);
    item();
    int bh = sc(50.0f), bw = (w - sc(12.0f)) / 2;
    button(C_PRIMARY, x, y, bw, bh, "Start Over", true, true);
    button(C_SECOND, x + bw + sc(12.0f), y, bw, bh, "Close", false, true);
    y += bh;
    return y - y0;
}

// the first boot's pages
struct Opt { const char* title; const char* sub; };
int g_opt_scroll = 0;
int g_opt_scroll_page = -1;

// a list of choices, `rows` visible, the selection kept in view
int option_list(int x, int y, int w, const Opt* o, int n, int sel, int rows) {
    int y0 = y;
    if (g_opt_scroll_page != g_page) { g_opt_scroll_page = g_page; g_opt_scroll = 0; }
    if (sel < g_opt_scroll) g_opt_scroll = sel;
    if (sel >= g_opt_scroll + rows) g_opt_scroll = sel - rows + 1;
    if (g_opt_scroll > n - rows) g_opt_scroll = n - rows;
    if (g_opt_scroll < 0) g_opt_scroll = 0;
    int rh = sc(46.0f), gap = sc(6.0f);
    int shown = n < rows ? n : rows;
    for (int k = 0; k < shown; k++) {
        int i = g_opt_scroll + k;
        item();
        CtlRect& c = reg(C_LIST0 + k, x, y, w, rh, true);
        float s = selv(c, i == sel);
        int lift;
        card_bg(c, x, y, w, rh, s, &lift);
        float tpx = 15.5f * S;
        text(i == sel ? 1 : 0, x + sc(18.0f), y + lift + (rh - iround(tpx * 1.22f)) / 2, tpx, o[i].title, INK, 255);
        if (o[i].sub && o[i].sub[0]) {
            float spx = 13.5f * S;
            int tw = measure(0, spx, o[i].sub);
            text(0, x + w - sc(48.0f) - tw, y + lift + (rh - iround(spx * 1.22f)) / 2, spx, o[i].sub, INK3, 255);
        }
        radio(x + w - sc(24.0f), y + lift + rh / 2.0f, s);
        focus_ring(c, x, y + lift, w, rh, sc(16.0f));
        y += rh + gap;
    }
    y -= gap;
    // where the view is in a longer list: a slim bar at the right
    if (n > rows) {
        int th = y - y0, bh = th * rows / n, by = y0 + th * g_opt_scroll / n;
        rrect(x + w + sc(8.0f), y0, sc(3.0f), th, sc(1.5f), INK, 20);
        rrect(x + w + sc(8.0f), by, sc(3.0f), bh, sc(1.5f), ACC, 170);
    }
    return y - y0;
}

int one_button(int x, int y, int w, const char* label, bool en) {
    item();
    int bh = sc(50.0f);
    button(C_PRIMARY, x, y, w, bh, label, true, en);
    return bh;
}

int draw_hello(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    item();
    float px = 56.0f * S;
    if (glow_build(g_gword, 1, px, "Hi.")) {
        int ga = iround(95.0f + 25.0f * fsin((float)g_now / 1000.0f * 6.2831853f / 5.0f));
        mask_draw(g_gword.wide, g_gword.w, g_gword.h, x - sc(2.0f) - g_gword.pad, y - g_gword.pad, GLOW_B, ga, 520);
    }
    text(1, x - sc(2.0f), y, px, "Hi.", INK, 255);
    y += sc(84.0f);
    item();
    y += para(0, x, y, 17.5f * S, 27.0f * S,
              (g_fb_distro >= 0 || g_fb_fw)
                  ? "Kurono is installed. Answer a few questions and it sets itself up. Linux and drivers download in the meantime."
                  : "Kurono is installed. Answer a few questions and it sets itself up.",
              w, INK2, 255);
    y += sc(36.0f);
    if (g_fb_distro >= 0 && GfxPack::Needed() && GfxPack::State().phase != GfxPack::INSTALLED) {
        item();
        char lab[160], sz[24];
        fmt_size(GfxPack::SizeBytes(), sz, sizeof(sz));
        scpy(lab, "Download graphics support for Linux apps (", sizeof(lab));
        scat(lab, sz, sizeof(lab)); scat(lab, ")", sizeof(lab));
        checkbox(C_GFX, x, y, w, lab, __atomic_load_n(&g_gfx_on, __ATOMIC_ACQUIRE));
        y += g_cs[C_GFX].h + sc(10.0f);
        item();
        text(0, x + sc(30.0f), y, 13.0f * S, "Mesa for Linux apps: hardware 3D and a software fallback.", INK3, 255);
        y += sc(26.0f);
    }
    y += one_button(x, y, w / 2, "Continue", true);
    if (KBackup::Enabled()) {
        // a backup of an earlier Kurono brings its files and accounts back instead of the questions
        y += sc(14.0f);
        item();
        int bh = sc(46.0f);
        button(C_SECOND, x, y, w / 2, bh, "Restore from a backup", false, true);
        y += bh;
    }
    return y - y0;
}

// the pc's name: what other machines see
bool pc_ok() {
    const Field& f = g_f[4];
    if (f.len < 1 || f.len > 31 || f.buf[0] == '-' || f.buf[f.len - 1] == '-') return false;
    for (int i = 0; i < f.len; i++) {
        char c = f.buf[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
    }
    return true;
}

int draw_name(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    y += title_block(x, y, w, "Name your PC", "Other computers on your network see it by this name.");
    y += sc(20.0f);
    const char* h = nullptr; bool bad = false;
    if (g_f[4].len && !pc_ok()) { h = "Use letters, numbers and -. It cannot start or end with -."; bad = true; }
    y += field(C_F_PC, x, y, w, "PC name", g_f[4], FM_TEXT, "kurono", h, bad, false);
    y += sc(30.0f);
    y += nav_buttons(x, y, w, "Back", "Continue", pc_ok());
    return y - y0;
}

// the first boot's questions
// region: the formats (ui.conf locale.region, clock.24h, locale.datefmt,
// locale.weekstart), the same table as settings > language
struct RegionDef { const char* id; const char* name; bool h24; int datefmt; int weekstart; int tz; const char* kbd; const char* lang; };
const RegionDef kRegionDefs[] = {
    { "us", "United States",  false, 1, 1, -300, "us", "en_US" },
    { "gb", "United Kingdom", true,  0, 0, 0,    "gb", "en_GB" },
    { "de", "Germany",        true,  0, 0, 60,   "de", "en_US" },
    { "fr", "France",         true,  0, 0, 60,   "fr", "en_US" },
    { "es", "Spain",          true,  0, 0, 60,   "es", "en_US" },
    { "it", "Italy",          true,  0, 0, 60,   "it", "en_US" },
    { "jp", "Japan",          true,  2, 1, 540,  "us", "en_US" },
    { "ca", "Canada",         false, 2, 1, -300, "us", "en_US" },
    { "au", "Australia",      false, 0, 0, 600,  "us", "en_GB" },
};
const int kRegionN = (int)(sizeof(kRegionDefs) / sizeof(kRegionDefs[0]));
Opt g_region_opts[kRegionN];

// time zones: kurono's clock is utc plus a fixed offset, with summer time as
// one more hour when it is on, so a zone is its offset
struct TzDef { int min; const char* name; const char* id; };
const TzDef kTz[] = {
    { -600, "Hawaii", "Pacific/Honolulu" }, { -540, "Alaska", "America/Anchorage" },
    { -480, "Pacific Time (Los Angeles)", "America/Los_Angeles" }, { -420, "Mountain Time (Denver)", "America/Denver" },
    { -360, "Central Time (Chicago)", "America/Chicago" }, { -300, "Eastern Time (New York)", "America/New_York" },
    { -240, "Atlantic Time (Halifax)", "America/Halifax" }, { -180, "Sao Paulo, Buenos Aires", "America/Sao_Paulo" },
    { -60, "Azores", "Atlantic/Azores" }, { 0, "London, Lisbon, Dublin", "Europe/London" },
    { 60, "Berlin, Paris, Rome, Madrid", "Europe/Berlin" }, { 120, "Athens, Helsinki, Cairo", "Europe/Athens" },
    { 180, "Moscow, Istanbul, Riyadh", "Europe/Moscow" }, { 210, "Tehran", "Asia/Tehran" },
    { 240, "Dubai", "Asia/Dubai" }, { 270, "Kabul", "Asia/Kabul" }, { 300, "Karachi, Tashkent", "Asia/Karachi" },
    { 330, "India", "Asia/Kolkata" }, { 345, "Kathmandu", "Asia/Kathmandu" }, { 360, "Dhaka", "Asia/Dhaka" },
    { 420, "Bangkok, Jakarta", "Asia/Bangkok" }, { 480, "Beijing, Singapore, Perth", "Asia/Shanghai" },
    { 540, "Tokyo, Seoul", "Asia/Tokyo" }, { 570, "Adelaide, Darwin", "Australia/Adelaide" },
    { 600, "Sydney, Melbourne, Brisbane", "Australia/Sydney" }, { 720, "Auckland", "Pacific/Auckland" },
};
const int kTzN = (int)(sizeof(kTz) / sizeof(kTz[0]));
Opt g_tz_opts[kTzN];
char g_tz_subs[kTzN][12];

// appearance and ease: the values settings > personalize / accessibility / power use
const uint32_t kAccents[] = { 0xFF0A84FF, 0xFF5E5CE6, 0xFFBF5AF2, 0xFFFF375F, 0xFFFF453A, 0xFFFF9F0A, 0xFFFFCC00, 0xFF30D158, 0xFF8E8E93 };
const int kAccentN = 9;
const int kScales[] = { 100, 125, 150, 200 };

int  g_region = 0, g_tz = 5, g_kbl = 0;   // g_kbl: the keyboard layout's index
bool g_dst = false;
int  g_theme = 1, g_style = 0, g_accent = 0, g_scale = 0;     // dark, modern, blue, 100%
bool g_reduce_motion = false, g_high_contrast = false;
int  g_power = 1;                                              // balanced
int  g_wifi_sel = -1;
bool g_wifi_scanned = false;
bool g_wifi_none = false;   // looked for long enough and there is none
char g_wifi_line[96] = "";

void fb_opts_init() {
    for (int i = 0; i < kRegionN; i++) { g_region_opts[i].title = kRegionDefs[i].name; g_region_opts[i].sub = ""; }
    for (int i = 0; i < kTzN; i++) {
        int m = kTz[i].min, a = m < 0 ? -m : m;
        char* b = g_tz_subs[i];
        b[0] = 'U'; b[1] = 'T'; b[2] = 'C'; b[3] = m < 0 ? '-' : '+';
        b[4] = (char)('0' + (a / 60) / 10); b[5] = (char)('0' + (a / 60) % 10); b[6] = ':';
        b[7] = (char)('0' + (a % 60) / 10); b[8] = (char)('0' + (a % 60) % 10); b[9] = 0;
        g_tz_opts[i].title = kTz[i].name; g_tz_opts[i].sub = b;
    }
}
int tz_index_for(int minutes) { for (int i = 0; i < kTzN; i++) if (kTz[i].min == minutes) return i; return 9; }

// the real-zone picker: a search field filters the embedded IANA table, and
// the first 8 matches are the list (the same idea as Settings > Date & time).
// "Manual (UTC offset)" keeps the old fixed-offset list (kTz) and its summer
// time box. The table is the one the kernel engine reads, so a row's sub line
// is that zone's own offset and abbreviation at the clock's now.
bool g_tz_manual = false;
int  g_tz_zone = -1;              // the chosen zone (a TzDb index), when !g_tz_manual
int  g_tz_hits[8];                // the matches shown
int  g_tz_nhits = 0;
int  g_tz_sel = 0;                // index into g_tz_hits
Opt  g_tz_hit_opts[8];
char g_tz_hit_sub[8][24];

void tz_hits_refresh() {
    int from = 0;
    g_tz_nhits = 0;
    for (int i = 0; i < 8; i++) {
        int z = TzDb::FindZoneLike(g_f[6].buf, from);
        if (z < 0) break;
        g_tz_hits[g_tz_nhits++] = z;
        from = z + 1;
    }
    g_tz_sel = 0;
    // while searching, the top match is what Continue applies (applied live on a
    // click or an arrow); an empty search keeps the region's suggestion, and the
    // ring is then only on it when it is one of the shown rows, so the highlight
    // never disagrees with the "Selected:" line.
    if (g_f[6].len > 0 && g_tz_nhits > 0) g_tz_zone = g_tz_hits[0];
    g_tz_sel = -1;
    for (int i = 0; i < g_tz_nhits; i++) if (g_tz_hits[i] == g_tz_zone) g_tz_sel = i;
}

// "UTC-07:00 MST": zone z's offset and abbreviation at the clock's now, into
// `out`. no libc, so it formats by hand.
void tz_zone_sub(int z, char* out, int cap) {
    TzResult r;
    const int64_t now = (int64_t)(TimeManager::NowUTC().us / 1000000ull);
    if (!TzDb::LocalFromUtc(z, now, &r)) { if (cap > 0) out[0] = 0; return; }
    int p = 0;
    out[p++] = 'U'; out[p++] = 'T'; out[p++] = 'C';
    const int32_t a = r.offset < 0 ? -r.offset : r.offset;
    out[p++] = r.offset < 0 ? '-' : '+';
    out[p++] = (char)('0' + (a / 3600) / 10); out[p++] = (char)('0' + (a / 3600) % 10);
    if ((a % 3600) / 60) {
        out[p++] = ':';
        out[p++] = (char)('0' + ((a % 3600) / 60) / 10);
        out[p++] = (char)('0' + ((a % 3600) / 60) % 10);
    }
    out[p++] = ' ';
    const char* ab = r.abbr ? r.abbr : "";
    for (int i = 0; ab[i] && p < cap - 1; i++) out[p++] = ab[i];
    out[p] = 0;
}

// the zone a region's minutes suggest (the region page still picks the offset;
// the time zone page starts on the matching real zone).
int tz_zone_for_minutes(int minutes) {
    return TzDb::FindZone(kTz[tz_index_for(minutes)].id);
}

int kbd_index_for(const char* id) { for (int i = 0; i < KeyLayouts::kLayoutCount; i++) if (seq(KeyLayouts::kLayouts[i].id, id)) return i; return 0; }

int draw_region(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    y += title_block(x, y, w, "Region", "Sets how dates, times and the week are shown.");
    y += sc(18.0f);
    y += option_list(x, y, w, g_region_opts, kRegionN, g_region, 6);
    y += sc(28.0f);
    y += nav_buttons(x, y, w, "Back", "Continue", true);
    return y - y0;
}

int draw_tz(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    y += title_block(x, y, w, "Time zone", "The clock follows a real zone, daylight saving included.");
    y += sc(16.0f);
    item();
    checkbox(C_ACK1, x, y, w, "Manual (UTC offset)", g_tz_manual);
    y += g_cs[C_ACK1].h;
    y += sc(12.0f);
    if (g_tz_manual) {
        y += option_list(x, y, w, g_tz_opts, kTzN, g_tz, 6);
        y += sc(18.0f);
        item();
        checkbox(C_ACK2, x, y, w, "Summer time (daylight saving) is on now", g_dst);
        y += g_cs[C_ACK2].h;
    } else {
        y += field(C_F_TZ, x, y, w, "Search", g_f[6], FM_TEXT,
                   "city or region, e.g. Denver", nullptr, false, false);
        if (g_tz_zone >= 0 && TimeManager::ZoneNameAt(g_tz_zone)) {
            char line[80];
            int p2 = 0;
            const char* pre = "Selected: ";
            while (*pre) line[p2++] = *pre++;
            const char* zn = TimeManager::ZoneNameAt(g_tz_zone);
            for (int i = 0; zn[i] && p2 < 60; i++) line[p2++] = zn[i];
            line[p2++] = ' ';
            line[p2++] = '(';
            char sub[24];
            tz_zone_sub(g_tz_zone, sub, (int)sizeof(sub));
            for (int i = 0; sub[i] && p2 < 76; i++) line[p2++] = sub[i];
            line[p2++] = ')';
            line[p2] = 0;
            item();
            text(0, x, y, 13.5f * S, line, INK3, 255);
            y += sc(22.0f);
        }
        y += sc(12.0f);
        for (int i = 0; i < g_tz_nhits; i++) {
            g_tz_hit_opts[i].title = TimeManager::ZoneNameAt(g_tz_hits[i]);
            tz_zone_sub(g_tz_hits[i], g_tz_hit_sub[i], (int)sizeof(g_tz_hit_sub[i]));
            g_tz_hit_opts[i].sub = g_tz_hit_sub[i];
        }
        if (g_tz_nhits == 0) {
            item();
            text(0, x, y, 14.5f * S, "No zone matches that.", INK2, 255);
            y += sc(32.0f);
        } else {
            y += option_list(x, y, w, g_tz_hit_opts, g_tz_nhits, g_tz_sel, 6);
        }
    }
    y += sc(24.0f);
    y += nav_buttons(x, y, w, "Back", "Continue", true);
    return y - y0;
}

int draw_keys(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    y += title_block(x, y, w, "Keyboard", "Choose the layout of your keyboard. It applies at once.");
    y += sc(18.0f);
    static Opt o[KeyLayouts::kLayoutCount];
    int n = KeyLayouts::kLayoutCount;
    for (int i = 0; i < n; i++) { o[i].title = KeyLayouts::kLayouts[i].name; o[i].sub = KeyLayouts::kLayouts[i].id; }
    y += option_list(x, y, w, o, n, g_kbl, 6);
    y += sc(28.0f);
    y += nav_buttons(x, y, w, "Back", "Continue", true);
    return y - y0;
}

int draw_net(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    y += title_block(x, y, w, "Network", "Linux, drivers and the clock come over the network.");
    y += sc(18.0f);
    item();
    {
        float cy = y + sc(10.0f);
        if (g_net_ok) {
            float b = 0.5f + 0.5f * fsin((float)g_now / 1000.0f * 6.2831853f / 2.4f);
            circle(x + sc(6.0f), cy, (5.0f + 4.0f * b) * S, SAGE, iround(60.0f * (1.0f - b)));
        }
        circle(x + sc(6.0f), cy, 5.0f * S, g_net_ok ? SAGE2 : WARN, 255);
        char nl[160];
        if (g_net_ok) { scpy(nl, "Connected: ", sizeof(nl)); scat(nl, g_net_line, sizeof(nl)); }
        else scpy(nl, "Not connected.", sizeof(nl));
        y += para(0, x + sc(20.0f), y, 15.0f * S, 22.0f * S, nl, w - sc(20.0f), g_net_ok ? INK2 : WARN, 255);
    }
    bool wifi = WiFi::DetectedLink() == WiFi::LINK_WIFI || WiFi::WirelessChipName()[0];
    if (!g_net_ok && wifi) {
        y += sc(16.0f);
        int n = WiFi::GetNetworkCount();
        WiFiNetwork* nets = WiFi::GetNetworks();
        if (n > 8) n = 8;
        if (n <= 0 || !nets) {
            item();
            text(0, x, y, 14.5f * S, g_wifi_none ? "No Wi-Fi networks found." : "Looking for Wi-Fi networks...", INK2, 255);
            y += sc(28.0f);
        } else {
            static Opt o[8];
            static char subs[8][16];
            for (int i = 0; i < n; i++) {
                o[i].title = nets[i].ssid;
                scpy(subs[i], nets[i].security == WIFI_OPEN ? "Open" : "Secured", sizeof(subs[i]));
                o[i].sub = subs[i];
            }
            y += option_list(x, y, w, o, n, g_wifi_sel < 0 ? 0 : g_wifi_sel, 5);
            y += sc(14.0f);
            if (g_wifi_sel >= 0 && g_wifi_sel < n && nets[g_wifi_sel].security != WIFI_OPEN) {
                y += field(C_F_WIFI, x, y, w, "Wi-Fi password", g_f[5], FM_PASSWORD, nullptr, nullptr, false, false);
                y += sc(12.0f);
            }
            if (g_wifi_sel >= 0) {
                item();
                button(C_ACK2, x, y, sc(160.0f), sc(42.0f), "Connect", false, true);
                if (g_wifi_line[0]) text(0, x + sc(176.0f), y + sc(12.0f), 14.0f * S, g_wifi_line, INK2, 255);
                y += sc(42.0f);
            }
        }
        item();
        y += sc(10.0f);
        button(C_RESCAN, x, y, sc(150.0f), sc(38.0f), "Scan again", false, true);
        y += sc(38.0f);
    } else if (!g_net_ok) {
        y += sc(10.0f);
        item();
        y += para(0, x, y, 14.5f * S, 21.0f * S, "Plug in a network cable, or continue and connect later in Settings.", w, INK2, 255);
    }
    y += sc(28.0f);
    y += nav_buttons(x, y, w, "Back", "Continue", true);
    return y - y0;
}

// two or more small cards in a row (theme, style, size, power)
int card_row(int first_id, int x, int y, int w, const char* const* labels, int n, int sel) {
    item();
    int gap = sc(10.0f), cw = (w - gap * (n - 1)) / n, ch = sc(46.0f);
    for (int i = 0; i < n; i++) {
        int cx = x + i * (cw + gap);
        CtlRect& c = reg(first_id + i, cx, y, cw, ch, true);
        float s = selv(c, i == sel);
        int lift;
        card_bg(c, cx, y, cw, ch, s, &lift);
        float px = 15.0f * S;
        text_c(i == sel ? 1 : 0, cx + cw / 2, y + lift + (ch - iround(px * 1.22f)) / 2, px, labels[i], INK, 255);
        focus_ring(c, cx, y + lift, cw, ch, sc(16.0f));
    }
    return ch;
}
int label_line(int x, int y, const char* t) {
    text(1, x, y, 13.0f * S, t, INK2, 255);
    return sc(22.0f);
}

int draw_look(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    y += title_block(x, y, w, "Appearance", "You can change all of this later in Settings.");
    y += sc(16.0f);
    static const char* const themes[] = { "Light", "Dark" };
    static const char* const styles[] = { "Modern", "Classic" };
    static const char* const sizes[] = { "100%", "125%", "150%", "200%" };
    y += label_line(x, y, "Theme");
    y += card_row(C_LIST0, x, y, w, themes, 2, g_theme) + sc(16.0f);
    y += label_line(x, y, "Style");
    y += card_row(C_LIST0 + 2, x, y, w, styles, 2, g_style) + sc(16.0f);
    y += label_line(x, y, "Accent color");
    item();
    {
        float sr = 12.0f * S, pitch = 34.0f * S;
        for (int i = 0; i < kAccentN; i++) {
            float cx = x + sr + i * pitch, cy = y + sr + 4.0f * S;
            CtlRect& c = reg(C_LIST0 + 4 + i, iround(cx - sr - 4.0f * S), iround(cy - sr - 4.0f * S), iround(2 * sr + 8.0f * S), iround(2 * sr + 8.0f * S), true);
            circle(cx, cy, sr * (1.0f + 0.12f * c.hov), kAccents[i] & 0xFFFFFF, 255);
            if (i == g_accent) ring(cx, cy, sr + 4.5f * S, 2.2f * S, INK, 220);
            if (c.foc > 0.01f) ring(cx, cy, sr + 8.0f * S, 2.0f * S, ACC, iround(220.0f * c.foc));
        }
        y += iround(2.0f * sr + 8.0f * S) + sc(14.0f);
    }
    y += label_line(x, y, "Size of text and windows");
    y += card_row(C_LIST0 + 13, x, y, w, sizes, 4, g_scale);
    y += sc(28.0f);
    y += nav_buttons(x, y, w, "Back", "Continue", true);
    return y - y0;
}

int draw_ease(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    y += title_block(x, y, w, "Accessibility and power", "You can change these later in Settings.");
    y += sc(18.0f);
    item();
    checkbox(C_ACK1, x, y, w, "Reduce motion", g_reduce_motion);
    y += g_cs[C_ACK1].h + sc(6.0f);
    item();
    checkbox(C_ACK2, x, y, w, "High contrast", g_high_contrast);
    y += g_cs[C_ACK2].h + sc(20.0f);
    static const char* const plans[] = { "Performance", "Balanced", "Battery saver" };
    y += label_line(x, y, "Power mode");
    y += card_row(C_LIST0, x, y, w, plans, 3, g_power);
    y += sc(28.0f);
    y += nav_buttons(x, y, w, "Back", "Continue", true);
    return y - y0;
}

// the answers into ui.conf (and the live clock / keyboard); the fb job
// calls it with kls held at the finish page
void fb_apply() {
    const RegionDef& r = kRegionDefs[g_region];
    UIConfig::Set("locale.region", r.id, false);
    UIConfig::Set("clock.24h", r.h24 ? "1" : "0", false);
    UIConfig::SetInt("locale.datefmt", r.datefmt, false);
    UIConfig::SetInt("locale.weekstart", r.weekstart, false);
    if (g_tz_manual) {
        UIConfig::Set("clock.tz", "", false);
        UIConfig::SetInt("clock.tz_minutes", kTz[g_tz].min, false);
        UIConfig::Set("clock.dst", g_dst ? "1" : "0", false);
        TimeManager::SetTimezoneMinutes(kTz[g_tz].min);
        TimeManager::EnableDST(g_dst);
        TimeManager::SetZone("");
        scpy(g_tz_name, kTz[g_tz].id, sizeof(g_tz_name));
    } else {
        const char* zn = TimeManager::ZoneNameAt(g_tz_zone);
        if (!zn || !zn[0]) zn = "UTC";
        UIConfig::Set("clock.tz", zn, false);
        UIConfig::SetInt("clock.tz_minutes", 0, false);
        UIConfig::Set("clock.dst", "0", false);
        TimeManager::SetTimezoneMinutes(0);
        TimeManager::EnableDST(false);
        TimeManager::SetZone(zn);
        scpy(g_tz_name, zn, sizeof(g_tz_name));
    }
    UIConfig::Set("kbd.layout", KeyLayouts::kLayouts[g_kbl].id, false);
    UIConfig::Set("system.hostname", g_pc_name, false);
    KVFS::WriteString("/etc/hostname", g_pc_name);
    {
        KLSConfig* kc = KLS::GetConfig();
        if (kc) scpy(kc->hostname, g_pc_name, sizeof(kc->hostname));
    }
    UIConfig::Set("ui.appearance", g_theme == 0 ? "light" : "dark", false);
    uint32_t a = kAccents[g_accent];
    uint32_t dim = 0xFF000000u | ((((a >> 16) & 0xFF) * 7 / 8) << 16) | ((((a >> 8) & 0xFF) * 7 / 8) << 8) | ((a & 0xFF) * 7 / 8);
    UIConfig::SetColor("theme.accent", a, false);
    UIConfig::SetColor("taskbar.start_btn_bg", a, false);
    UIConfig::SetColor("taskbar.start_btn_hover", dim, false);
    UIConfig::SetInt("display.ui_scale", kScales[g_scale], false);
    UIConfig::Set("compositor.reduced_motion", g_reduce_motion ? "1" : "0", false);
    UIConfig::Set("a11y.high_contrast", g_high_contrast ? "1" : "0", false);
    UIConfig::SetInt("power.plan", g_power == 0 ? 0 : (g_power == 1 ? 1 : 2), false);
    // the key only: UIStyle::Set would switch the font under the frame being
    // drawn; the restart applies it
    UIConfig::Set("ui.style", g_style == 0 ? "modern" : "classic", false);
    UIConfig::Save();
    SerialLogger::Log("[firstboot] settings: region=");
    SerialLogger::Log(r.id);
    SerialLogger::Log(" tz=");
    SerialLogger::Log(g_tz_name);
    SerialLogger::Log(" kbd=");
    SerialLogger::Log(KeyLayouts::kLayouts[g_kbl].id);
    SerialLogger::Log(" pc=");
    SerialLogger::Log(g_pc_name);
    SerialLogger::Log("\r\n");
}

// the finish page: each step as the job does it
void check_icon(float cx, float cy, int st, float t) {
    float r = 10.0f * S;
    if (st == FBS_OK) {
        circle(cx, cy, r, SAGE2, 255);
        stroke(cx - 4.5f * S, cy + 0.2f * S, cx - 1.2f * S, cy + 3.6f * S, 2.0f, 1.2f * S, 0xFFFFFF, 255);
        stroke(cx - 1.2f * S, cy + 3.6f * S, cx + 4.8f * S, cy - 3.4f * S, 1.0f, 1.2f * S, 0xFFFFFF, 255);
    } else if (st == FBS_FAIL) {
        circle(cx, cy, r, WARN, 255);
        fill(iround(cx - 1.2f * S), iround(cy - 5.5f * S), sc(2.4f) < 2 ? 2 : sc(2.4f), sc(6.5f), 0xFFFFFF, 255);
        circle(cx, cy + 4.2f * S, 1.4f * S, 0xFFFFFF, 255);
    } else if (st == FBS_RUN) {
        // a short arc of light going round
        ring(cx, cy, r - 1.0f * S, 2.0f * S, INK, 30);
        for (int k = 0; k < 6; k++) {
            float a = t * 6.2831853f * 0.9f + k * 0.28f;
            circle(cx + fcos(a) * (r - 2.0f * S), cy + fsin(a) * (r - 2.0f * S), 1.6f * S, ACC, 255 - k * 38);
        }
    } else if (st == FBS_SKIP) {
        ring(cx, cy, r - 1.0f * S, 1.4f * S, INK, 70);
        fill(iround(cx - 4.0f * S), iround(cy), sc(8.0f), sc(1.6f) < 1 ? 1 : sc(1.6f), INK, 110);
    } else {
        ring(cx, cy, r - 1.0f * S, 1.4f * S, INK, 50);
    }
}

int draw_finish(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    bool done = g_fb_phase == 4;
    bool failed = false;   // something did not work: stay here until the person has read it
    for (int k = 0; k < FBC_N; k++) if (g_fbc[k].state == FBS_FAIL) failed = true;
    if (done) {
        item();
        y += success_mark(x, y, g_capturing ? 2.0f : (float)(int32_t)(g_now - g_fb_done_t - 100) / 1000.0f) + sc(20.0f);
    }
    y += title_block(x, y, w, done ? (failed ? "Almost all set" : "All set") : "Setting things up",
                     done ? nullptr : "This takes a few minutes. Keep your computer on.");
    y += sc(16.0f);
    float t = (float)g_now / 1000.0f;
    static const int order[] = { FBC_SETTINGS, FBC_ACCOUNT, FBC_DRIVERS, FBC_LINUX, FBC_DISK, FBC_NET, FBC_GUEST, FBC_SAVE };
    for (unsigned k = 0; k < sizeof(order) / sizeof(order[0]); k++) {
        const FbCheck& c = g_fbc[order[k]];
        item();
        int rh = sc(40.0f);
        check_icon(x + sc(10.0f), y + rh / 2.0f, c.state, t);
        text(c.state == FBS_RUN ? 1 : 0, x + sc(32.0f), y + sc(3.0f), 15.0f * S, c.name, INK, 255);
        char note[96];
        scpy(note, c.note, sizeof(note));
        if (order[k] == FBC_LINUX && c.state == FBS_RUN) {
            // the download's own words and percentage
            LinuxGet::Status ls;
            LinuxGet::GetStatus(&ls);
            if (ls.running) {
                scpy(note, ls.label[0] ? ls.label : "Downloading", sizeof(note)); cap1(note);
                char pc[8]; utoa((uint64_t)(ls.pct > 100 ? 100 : ls.pct), pc);
                scat(note, ", ", sizeof(note)); scat(note, pc, sizeof(note)); scat(note, "%", sizeof(note));
            }
        }
        if (note[0]) text(0, x + sc(32.0f), y + sc(22.0f), 13.0f * S, note, c.state == FBS_FAIL ? WARN : INK3, 255);
        y += rh + sc(6.0f);
    }
    y += sc(14.0f);
    if (!done && g_fb_phase <= 2 + 1 && (g_fbc[FBC_LINUX].state == FBS_RUN || g_fbc[FBC_DRIVERS].state == FBS_RUN) &&
        !__atomic_load_n(&g_fb_later, __ATOMIC_ACQUIRE)) {
        item();
        button(C_LATER, x, y, sc(160.0f), sc(42.0f), "Finish Later", false, true);
        y += sc(42.0f);
    }
    if (done) {
        item();
        if (failed) {
            y += para(0, x, y, 15.5f * S, 23.0f * S, "Kurono is ready. What is marked above did not work and can be done later in Settings.",
                      w, INK2, 255, 3) + sc(18.0f);
            y += one_button(x, y, w / 2, "Restart Now", true);
            return y - y0;
        }
        int left = 8 - (int)((int32_t)(g_now - g_fb_done_t) / 1000);
        if (left < 0) left = 0;
        char l[96], n[8];
        utoa((uint64_t)left, n);
        scpy(l, "Kurono restarts in ", sizeof(l));
        scat(l, n, sizeof(l));
        scat(l, left == 1 ? " second." : " seconds.", sizeof(l));
        y += para(0, x, y, 15.5f * S, 23.0f * S, l, w, INK2, 255);
        y += sc(18.0f);
        y += one_button(x, y, w / 2, "Restart Now", true);
    }
    return y - y0;
}

// the first boot: restore from a backup (system/kbackup.cpp)
// Hi -> "Restore from a backup" -> the backups on plugged-in disks -> what a restore would do ->
// the restore on a bar -> restart. the restore marks the setup done itself (F_FINISH_SETUP): the
// restored accounts are the account. the engine's own worker does the disk work.
void draw_bar(int x, int y, int w, float frac);
int  g_rs = 0;                       // 0 choose, 1 checking, 2 the plan, 3 restoring, 4 finished
bool g_rs_scanned = false;
int  g_rs_sel = 0, g_rs_n = 0;
int  g_rs_tgi[KBackup::MAX_TARGETS];
char g_rs_lab[KBackup::MAX_TARGETS][64], g_rs_sub[KBackup::MAX_TARGETS][96];
Opt  g_rs_opt[KBackup::MAX_TARGETS];
uint32_t g_rs_flags = 0;
KBackup::Plan g_rs_plan;
char g_rs_msg[200] = "";
bool g_rs_ok = false;

void rs_size(uint64_t b, char* o, int cap) {
    o[0] = 0;
    uint64_t mb = b >> 20, gb = mb >> 10;
    char t[24];
    if (gb >= 10) { utoa(gb, t); scat(o, t, cap); scat(o, " GB", cap); }
    else if (gb >= 1) { utoa(gb, t); scat(o, t, cap); scat(o, ".", cap); utoa((mb % 1024) * 10 / 1024, t); scat(o, t, cap); scat(o, " GB", cap); }
    else { utoa(mb, t); scat(o, t, cap); scat(o, " MB", cap); }
}
void rs_enter() {
    g_rs = 0; g_rs_scanned = false; g_rs_sel = 0; g_rs_n = 0; g_rs_msg[0] = 0; g_rs_ok = false;
    g_rs_flags = KBackup::F_RESTORE_DEFAULT | KBackup::F_FINISH_SETUP;
    char w[96];
    KBackup::StartScan(w, sizeof(w));
}
void rs_fill() {
    static KBackup::Target tg[KBackup::MAX_TARGETS];
    int n = KBackup::Targets(tg, KBackup::MAX_TARGETS);
    g_rs_n = 0;
    for (int i = 0; i < n; i++) {
        if (!tg[i].has_backup) continue;
        int k = g_rs_n++;
        g_rs_tgi[k] = i;
        char pn[8]; utoa((uint64_t)tg[i].part_no, pn);
        scpy(g_rs_lab[k], tg[i].label[0] ? tg[i].label : "Backup", sizeof(g_rs_lab[k]));
        scat(g_rs_lab[k], "  ", sizeof(g_rs_lab[k])); scat(g_rs_lab[k], tg[i].dev_name, sizeof(g_rs_lab[k])); scat(g_rs_lab[k], pn, sizeof(g_rs_lab[k]));
        char sz[24]; rs_size(tg[i].backup_bytes, sz, sizeof(sz));
        scpy(g_rs_sub[k], tg[i].backup_when, sizeof(g_rs_sub[k])); scat(g_rs_sub[k], ", ", sizeof(g_rs_sub[k])); scat(g_rs_sub[k], sz, sizeof(g_rs_sub[k]));
        g_rs_opt[k].title = g_rs_lab[k]; g_rs_opt[k].sub = g_rs_sub[k];
    }
    if (g_rs_sel >= g_rs_n) g_rs_sel = 0;
}
// every frame while the page is up: follow the engine's job into the next state
void rs_tick() {
    KBackup::Status st; KBackup::GetStatus(&st);
    bool dirty = st.running;
    if (g_rs == 0 && !g_rs_scanned && !st.running && st.op == KBackup::OP_SCAN && st.result != KBackup::RES_NONE) { g_rs_scanned = true; rs_fill(); dirty = true; }
    if (g_rs == 1 && !st.running && st.op == KBackup::OP_INSPECT && st.result != KBackup::RES_NONE) {
        if (st.result == KBackup::RES_OK) g_rs = 2;
        else { scpy(g_rs_msg, st.result == KBackup::RES_CANCELLED ? "Stopped." : st.detail, sizeof(g_rs_msg)); g_rs = 0; }
        dirty = true;
    }
    if (g_rs == 3 && !st.running && st.op == KBackup::OP_RESTORE && st.result != KBackup::RES_NONE) {
        g_rs_ok = st.result == KBackup::RES_OK;
        scpy(g_rs_msg, st.detail[0] ? st.detail : (g_rs_ok ? "Done" : "The restore did not finish"), sizeof(g_rs_msg));
        g_rs = 4; dirty = true;
    }
    if (g_rs == 2) KBackup::GetPlan(g_rs_flags, &g_rs_plan);
    if (dirty) Graphics::MarkUIDirty();
}

int draw_restore(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    KBackup::Status st; KBackup::GetStatus(&st);
    int bh = sc(46.0f);
    if (g_rs == 0) {
        y += title_block(x, y, w, "Restore from a backup", "Pick a Kurono backup on a disk that is plugged in. It is checked before anything is written.");
        y += sc(18.0f);
        if (!g_rs_scanned) {
            item();
            text(0, x, y, 15.5f * S, "Looking at the disks...", INK2, 255);
            y += sc(44.0f);
        } else if (g_rs_n == 0) {
            item();
            y += para(0, x, y, 15.5f * S, 23.5f * S, "No Kurono backup was found. Plug in the disk or stick that holds one, then choose Look again.", w, INK2, 255) + sc(14.0f);
        } else {
            y += option_list(x, y, w, g_rs_opt, g_rs_n, g_rs_sel, 4) + sc(10.0f);
        }
        if (g_rs_msg[0]) { item(); y += para(0, x, y, 14.0f * S, 21.0f * S, g_rs_msg, w, WARN, 255, 3) + sc(8.0f); }
        item();
        button(C_RESCAN, x, y, w / 3, bh, "Look again", false, !st.running);
        y += bh + sc(16.0f);
        y += nav_buttons(x, y, w, "Back", "Check it", g_rs_n > 0 && !st.running);
    } else if (g_rs == 1 || g_rs == 3) {
        y += title_block(x, y, w, g_rs == 1 ? "Checking the backup" : "Restoring", g_rs == 1 ? "Every file is read and checked against its hash." : "Do not turn the computer off.");
        y += sc(20.0f);
        item();
        text(0, x, y, 15.0f * S, st.label[0] ? st.label : "Starting", INK, 255);
        y += sc(30.0f);
        item();
        draw_bar(x, y, w, st.pct / 100.0f);
        y += sc(30.0f);
        item();
        button(C_SECOND, x, y, w / 3, bh, "Stop", false, st.running);
        y += bh;
    } else if (g_rs == 2) {
        y += title_block(x, y, w, "Ready to restore", nullptr);
        y += sc(8.0f);
        for (int i = 0; i < g_rs_plan.n_lines && i < 7; i++) {
            item();
            uint32_t col = g_rs_plan.lines[i].sev >= 2 ? WARN : INK2;
            y += para(0, x, y, 14.5f * S, 21.5f * S, g_rs_plan.lines[i].text, w, col, 255, 2) + sc(6.0f);
        }
        y += sc(8.0f);
        if (g_rs_plan.has_guests) {
            char lab[96], sz[24]; rs_size(g_rs_plan.guest_bytes, sz, sizeof(sz));
            scpy(lab, "Restore the Linux disks too (", sizeof(lab)); scat(lab, sz, sizeof(lab)); scat(lab, ")", sizeof(lab));
            item(); checkbox(C_ACK1, x, y, w, lab, (g_rs_flags & KBackup::F_GUESTS) != 0); y += g_cs[C_ACK1].h + sc(6.0f);
        }
        if (g_rs_plan.has_logins) { item(); checkbox(C_ACK2, x, y, w, "Restore the saved Claude and OpenCode logins", (g_rs_flags & KBackup::F_LOGINS) != 0); y += g_cs[C_ACK2].h + sc(6.0f); }
        y += sc(14.0f);
        y += nav_buttons(x, y, w, "Back", g_rs_plan.blocked || g_rs_plan.can_restore ? "Restore" : "Nothing to restore", g_rs_plan.can_restore);
    } else {
        item();
        if (g_rs_ok) y += success_mark(x, y, g_capturing ? 2.0f : (float)(int32_t)(g_now - g_page_t0 - 150) / 1000.0f) + sc(20.0f);
        y += title_block(x, y, w, g_rs_ok ? "Restored" : "The restore did not finish", nullptr);
        item();
        y += para(0, x, y, 15.5f * S, 23.5f * S, g_rs_msg, w, g_rs_ok ? INK2 : WARN, 255, 4) + sc(24.0f);
        if (g_rs_ok) y += one_button(x, y, w / 2, "Restart Now", true);
        else { item(); button(C_SECOND, x, y, w / 2, bh, "Back", false, true); y += bh; }
    }
    return y - y0;
}

int draw_gptrepair(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    if (g_gr == 0) {
        char sub[128];
        sub[0] = 0;
        if (g_list.count) model_cpy(sub, g_list.disks[g_sel].model[0] ? g_list.disks[g_sel].model : g_list.disks[g_sel].name, sizeof(sub));
        y += title_block(x, y, w, "Repair the partition table", sub[0] ? sub : nullptr);
        y += sc(12.0f);
        const char* which = g_gi.state == GptRepair::PRIMARY_DAMAGED
            ? "The primary copy (at the start of the disk) is damaged. The backup copy is good."
            : g_gi.state == GptRepair::BACKUP_DAMAGED
            ? "The backup copy (at the end of the disk) is damaged. The primary copy is good."
            : "Both copies are valid but list different partitions. The primary copy is used, as firmware, Windows and Linux use it.";
        item();
        y += para(0, x, y, 15.0f * S, 22.5f * S, which, w, INK, 255) + sc(12.0f);
        item();
        text(1, x, y, 14.0f * S, "Partitions in the good copy", INK2, 255);
        y += sc(24.0f);
        uint32_t ss = g_list.count && g_list.disks[g_sel].sector_size ? g_list.disks[g_sel].sector_size : 512;
        int rows = gpt_rows();
        int maxs = (int)g_gi.parts_n > rows ? (int)g_gi.parts_n - rows : 0;
        if (g_gpt_scroll > maxs) g_gpt_scroll = maxs;
        if (g_gpt_scroll < 0) g_gpt_scroll = 0;
        int ly0 = y, shown = 0;
        for (uint32_t i = (uint32_t)g_gpt_scroll; i < g_gi.parts_n && shown < rows; i++) {
            const GptRepair::Part& pt = g_gi.parts[i];
            char sz[24], ln[128], extra[64];
            fmt_size((pt.last_lba - pt.first_lba + 1) * (uint64_t)ss, sz, sizeof(sz));
            ln[0] = 0; scat(ln, pt.name, sizeof(ln)); scat(ln, "  ", sizeof(ln)); scat(ln, sz, sizeof(ln));
            extra[0] = 0;
            if (pt.fstype[0]) { scat(extra, pt.fstype, sizeof(extra)); if (pt.label[0]) { scat(extra, ", ", sizeof(extra)); scat(extra, pt.label, sizeof(extra)); } }
            else if (pt.type_name[0]) scat(extra, pt.type_name, sizeof(extra));
            if (extra[0]) { scat(ln, "  ", sizeof(ln)); scat(ln, extra, sizeof(ln)); }
            item();
            text(0, x, y, 14.5f * S, ln, INK, 255);
            y += sc(23.0f);
            shown++;
        }
        if (g_gi.parts_n == 0) {
            item();
            text(0, x, y, 14.5f * S, "No partitions are listed in the good copy.", INK2, 255);
            y += sc(23.0f);
        }
        if ((int)g_gi.parts_n > rows) {
            int lh = y - ly0;
            int bx = x + w + sc(8.0f), bw = sc(4.0f) < 3 ? 3 : sc(4.0f);
            int th = lh * rows / (int)g_gi.parts_n; if (th < sc(16.0f)) th = sc(16.0f);
            int span = lh - th; if (span < 1) span = 1;
            int by = ly0 + span * g_gpt_scroll / (int)(g_gi.parts_n - rows);
            rrect(bx, ly0, bw, lh, bw / 2, INK, 20);
            rrect(bx, by, bw, th, bw / 2, ACC, 180);
        }
        y += sc(10.0f);
        item();
        y += para(0, x, y, 15.0f * S, 22.5f * S, "Kurono will rewrite only the damaged copy. Your files are not touched.", w, INK, 255) + sc(10.0f);
        item();
        checkbox(C_GPT_ACK, x, y, w, "These are my partitions", g_gpt_ack);
        y += g_cs[C_GPT_ACK].h + sc(10.0f);
        y += sc(18.0f);
        y += nav_buttons(x, y, w, "Back", "Repair", g_gpt_ack && g_gi.repairable);
    } else if (g_gr == 1) {
        y += title_block(x, y, w, "Repairing the partition table", nullptr);
        y += sc(24.0f);
        item();
        text(0, x, y, 15.5f * S, "Writing the damaged copy...", INK2, 255);
        y += sc(40.0f);
    } else {
        y += title_block(x, y, w, g_gr_ok ? "Partition table repaired" : "The partition table was not repaired", nullptr);
        y += sc(16.0f);
        item();
        char msg[320];
        if (g_gr_ok) {
            scpy(msg, "The damaged copy was rewritten from the good one. Both copies now match, and your partitions and files were not touched.", sizeof(msg));
        } else {
            scpy(msg, "The repair did not finish. ", sizeof(msg));   // a late failure has already written
            scat(msg, g_gr_note, sizeof(msg));
        }
        y += para(0, x, y, 15.5f * S, 23.5f * S, msg, w, g_gr_ok ? INK2 : WARN, 255, 6) + sc(24.0f);
        item();
        button(C_PRIMARY, x, y, w / 2, sc(46.0f), "Continue", true, true);
        y += sc(46.0f);
    }
    return y - y0;
}

int draw_page(int page, const Panel& p, int y) {
    switch (page) {
    case P_GPTREPAIR: return draw_gptrepair(p, y);
    case P_RESTORE: return draw_restore(p, y);
    case P_WELCOME: return draw_welcome(p, y);
    case P_LINUX: return draw_linux(p, y);
    case P_DISKS: return draw_disks(p, y);
    case P_LAYOUT: return draw_layout(p, y);
    case P_CONFIRM: return draw_confirm(p, y);
    case P_ACCOUNT: return draw_account(p, y);
    case P_HELLO: return draw_hello(p, y);
    case P_NAME: return draw_name(p, y);
    case P_FINISH: return draw_finish(p, y);
    case P_REGION: return draw_region(p, y);
    case P_TZ: return draw_tz(p, y);
    case P_EASE: return draw_ease(p, y);
    case P_KEYS: return draw_keys(p, y);
    case P_NET: return draw_net(p, y);
    case P_LOOK: return draw_look(p, y);
    case P_DONE: return draw_done(p, y);
    case P_ERROR: return draw_error(p, y);
    default: return 0;
    }
}
int page_top(int page, const Panel& p) { return p.y + p.pad + (has_steps(page) ? sc(30.0f) : 0); }

// the page that just left, into the layer, at the panel it was drawn on
void capture_old(const Panel& p) {
    if (g_cap_page < 0 || g_cap_page == P_PROGRESS || p.w < 16 || p.h < 16) return;
    if (!layer_alloc(p.w, p.h)) { g_ly.live = false; return; }
    memset(g_ly.px, 0, (size_t)p.w * p.h * 4);
    uint32_t* sT = T; int sTP = TP, sTW = TW, sTH = TH;
    T = g_ly.px; TP = TW = p.w; TH = p.h;
    g_layer = true; g_capturing = true; g_cs = g_ctl_old;
    g_cap_ox = -p.x; g_cap_oy = -p.y;
    draw_page(g_cap_page, p, page_top(g_cap_page, p));
    g_layer = false; g_capturing = false; g_cs = g_ctl;
    g_alpha = 255; g_ox = g_oy = 0;
    T = sT; TP = sTP; TW = sTW; TH = sTH;
    layer_finish();
    g_ly.live = true;
}

// the old page leaving: it slides back the way it came, fades, and blurs
// as it goes (260 ms)
void draw_exit(const Panel& p) {
    if (!g_ly.live) return;
    float k = (float)(int32_t)(g_now - g_ly.t0) / 260.0f;
    if (k >= 1.0f) { g_ly.live = false; return; }
    float a = (1.0f - ease_io(k)) * g_content_a;
    float bm = smooth(0.0f, 0.65f, k);
    int dx = -g_ly.dir * iround(30.0f * S * ease_in(k * 1.2f));
    layer_draw(p.x + dx, p.y, a * (1.0f - bm), a * bm);
}

// the install view: the scene, a bar of light, a fact now and then
// the bar: a glass track, the lit part a warm gradient with a bloom round it,
// a brighter breath running along it, and a glowing head that breathes
void draw_bar(int x, int y, int w, float frac) {
    int h = sc(4.0f) < 3 ? 3 : sc(4.0f);
    // the light picks up the scene right above it
    uint32_t sr = 0, sg = 0, sb = 0, n = 0;
    int sy = y - sc(60.0f) + g_oy;
    if (sy < 0) sy = 0;
    if (sy >= TH) sy = TH - 1;
    for (int i = 0; i < 16; i++) {
        int sx = x + (w * i) / 15 + g_ox;
        if (sx < 0) sx = 0;
        if (sx >= TW) sx = TW - 1;
        uint32_t c = T[(size_t)sy * TP + sx];
        sr += (c >> 16) & 255; sg += (c >> 8) & 255; sb += c & 255; n++;
    }
    uint32_t scene = ((sr / n) << 16) | ((sg / n) << 8) | (sb / n);
    uint32_t glowc = mix(WARM, scene, 70);
    rrect(x, y, w, h, h / 2, 0xFFFFFF, 50);
    int fw = iround(w * clamp01(frac));
    if (fw <= 0) return;
    if (fw < h) fw = h;
    float t = (float)g_now / 1000.0f;
    soft(x, y, fw, h, h / 2, sc(16.0f), 0, glowc, 105, true);
    rrect_g(x, y, fw, h, h / 2, mixf(WARM, GLOW_A, 0.18f), mixf(WARM, GLOW_B, 0.30f), 255);
    // the shimmer: a brighter breath along the lit part every 3.2 s
    float ph = (float)(g_now % 3200u) / 3200.0f;
    float sxp = x - sc(80.0f) + (fw + sc(160.0f)) * ph;
    int sw = sc(90.0f);
    for (int yy = y; yy < y + h; yy++) {
        int ty = yy + g_oy;
        if (ty < 0 || ty >= TH) continue;
        uint32_t* row = T + (size_t)ty * TP;
        for (int xx = x; xx < x + fw; xx++) {
            int tx = xx + g_ox;
            if (tx < 0 || tx >= TW) continue;
            float u = ((float)xx - sxp) / (float)sw;
            if (u < -2.0f || u > 2.0f) continue;
            float f = fexp_neg(u * u * 2.5f);
            if (f > 0.02f) blend(row + tx, 0xFFFFFF, iround(f * 190.0f * g_alpha / 255));
        }
    }
    // the head
    if (frac < 0.999f) {
        float b = 0.75f + 0.25f * fsin(t * 6.2831853f / 1.6f);
        int hx = x + fw - h;
        soft(hx, y, h, h, h / 2, sc(14.0f), 0, WARM, iround(150.0f * b), false);
    }
}

void fact_tick(uint32_t now) {
    if (!g_nfacts) return;
    if (g_fact_cur < 0) {
        if (!g_fact_next) g_fact_next = now + (uint32_t)g_first_ms;
        if ((int32_t)(now - g_fact_next) < 0) return;
        if (g_order_at >= g_nfacts) shuffle_facts(g_order[g_nfacts - 1]);
        g_fact_cur = g_order[g_order_at++];
        g_fact_t0 = now;
        g_gfact_n = 0;
        SerialLogger::Log("[setup] fact: ");
        SerialLogger::Log(g_fact[g_fact_cur]);
        SerialLogger::Log("\r\n");
        return;
    }
    uint32_t life = (uint32_t)(2 * g_fade_ms + g_hold_ms);
    if ((uint32_t)(now - g_fact_t0) >= life) {
        g_fact_cur = -1;
        g_fact_next = now + (uint32_t)g_gap_ms;
    }
}

int g_fact_bottom = 0;   // > 0: the fact block ends here (above the bar while linux downloads)
void draw_fact() {
    if (g_fact_cur < 0) return;
    uint32_t el = g_now - g_fact_t0;
    float a;
    if (el < (uint32_t)g_fade_ms) a = ease_io((float)el / (float)g_fade_ms);
    else if (el < (uint32_t)(g_fade_ms + g_hold_ms)) a = 1.0f;
    else a = 1.0f - ease_io((float)(el - g_fade_ms - g_hold_ms) / (float)g_fade_ms);
    if (a <= 0.003f) return;
    float px = 19.0f * S;
    if (!g_gfact_n) {
        char lines[2][160];
        int n = wrap(0, px, g_fact[g_fact_cur], (int)(TW * 0.62f), lines, 2);
        for (int i = 0; i < n; i++) glow_build(g_gfact[i], 0, px, lines[i]);
        g_gfact_n = n;
    }
    int lh = iround(px * 1.55f);
    int y = TH - sc(64.0f) - (g_gfact_n - 1) * lh - iround(px * 1.2f);
    if (g_fact_bottom > 0) y = g_fact_bottom - (g_gfact_n - 1) * lh - iround(px * 1.2f);
    // a slow rise while it comes in, a slower one as it goes
    if (el < (uint32_t)g_fade_ms) y += iround((1.0f - a) * 8.0f * S);
    else y -= iround((1.0f - a) * 5.0f * S);
    for (int i = 0; i < g_gfact_n; i++)
        glow_draw(g_gfact[i], TW / 2 - g_gfact[i].tw / 2, y + i * lh, iround(a * 235.0f));
}

void fmt_mb1(uint64_t b, char* out, int mx) {
    uint64_t t = (b * 10 + (1u << 19)) >> 20;
    out[0] = 0;
    char d[24]; utoa(t / 10, d); scat(out, d, mx);
    if (t < 1000) { char f[3] = { '.', (char)('0' + t % 10), 0 }; scat(out, f, mx); }
    scat(out, " MB", mx);
}

// the label over the bar: a new one rises in as the old one lifts away
void draw_label(int x, int y, const char* lab, int alpha) {
    float lpx = 17.5f * S;
    GlowText& cur = g_glabel[g_glabel_cur];
    if (!cur.sharp || !seq(cur.str, lab)) {
        if (cur.sharp) { g_glabel_cur ^= 1; g_glabel_t = g_now; }
        glow_build(g_glabel[g_glabel_cur], 0, lpx, lab);
    }
    float k = ease_out((float)(int32_t)(g_now - g_glabel_t) / 380.0f);
    GlowText& old = g_glabel[g_glabel_cur ^ 1];
    if (k < 1.0f && old.sharp) glow_draw(old, x, y - iround(7.0f * S * k), iround(alpha * (1.0f - k)));
    glow_draw(g_glabel[g_glabel_cur], x, y + iround(7.0f * S * (1.0f - k)), iround(alpha * k));
}

// the downloads after the install: the same bar, their own label, bytes and
// speed on the right, and a quiet way out
void draw_dl(int bx, int by, int bw) {
    char lab[96];
    if (g_dl == 1) scpy(lab, "Preparing", sizeof(lab));
    else scpy(lab, g_ls.label[0] ? g_ls.label : "Starting", sizeof(lab));
    draw_label(bx, by - sc(34.0f), lab, 240);
    char r[96]; r[0] = 0;
    if (g_dl == 2) {
        char a[24], b[24];
        if (g_ls.phase_total) {
            fmt_mb1(g_ls.phase_done, a, sizeof(a)); fmt_mb1(g_ls.phase_total, b, sizeof(b));
            scpy(r, a, sizeof(r)); scat(r, " of ", sizeof(r)); scat(r, b, sizeof(r));
        } else if (g_ls.bytes) {
            fmt_mb1(g_ls.bytes, a, sizeof(a));
            scpy(r, a, sizeof(r));
        }
        if (g_ls.rate > 1024) {
            fmt_mb1(g_ls.rate, a, sizeof(a));
            if (r[0]) scat(r, "  ", sizeof(r));
            scat(r, a, sizeof(r)); scat(r, "/s", sizeof(r));
        }
    }
    if (r[0]) {
        glow_build(g_grate, 0, 15.0f * S, r);
        glow_draw(g_grate, bx + bw - g_grate.tw, by - sc(32.0f), 230);
    }
    draw_bar(bx, by, bw, g_pct2 / 100.0f);
    if (g_dl == 2 && g_page == P_PROGRESS) {
        int bh = sc(38.0f), lw = sc(150.0f);
        button(C_LATER, bx + (bw - lw) / 2, by + sc(26.0f), lw, bh, "Finish Later", false, true);
    }
}

// the wordmark, small, top left, only on the install page
void draw_mark() {
    glow_build(g_gmark, 1, 19.0f * S, "Kurono");
    glow_draw(g_gmark, (int)(TW * 0.045f), (int)(TH * 0.05f), 200);
}

// the bar view: under the account step (no facts) and on the install page
void draw_view() {
    if (g_bar_a < 0.004f) return;
    int sa = g_alpha;
    int bw = sc(640.0f);
    if (bw > TW * 6 / 10) bw = TW * 6 / 10;
    int bx = (TW - bw) / 2, by = TH - sc(150.0f);
    g_ox = 0; g_oy = iround((1.0f - g_bar_a) * 14.0f * S);
    g_alpha = iround(g_prog_a * 255.0f);
    if (g_prog_a > 0.004f) draw_mark();
    g_alpha = iround(g_bar_a * 255.0f);
    if (g_dl) {
        draw_dl(bx, by, bw);
        // the "finish later" button sits under the bar: the facts go above it
        g_alpha = iround(g_prog_a * 255.0f);
        g_fact_bottom = by - sc(96.0f);
        g_oy = 0;
        draw_fact();
        g_fact_bottom = 0;
        g_alpha = sa; g_ox = g_oy = 0;
        return;
    }
    const char* lab = stage_label(g_st.stage);
    if (g_done_seen && acct_pending() && g_page == P_PROGRESS) lab = "Saving your account";
    draw_label(bx, by - sc(34.0f), lab, 240);
    char pc[16];
    int pv = iround(g_pct);
    if (pv > 100) pv = 100;
    if (!g_started) pc[0] = 0;
    else { utoa((uint64_t)pv, pc); scat(pc, "%", sizeof(pc)); }
    if (pc[0]) {
        glow_build(g_gpct, 1, 17.5f * S, pc);
        glow_draw(g_gpct, bx + bw - g_gpct.tw, by - sc(34.0f), 240);
    }
    if (g_started) {
        draw_bar(bx, by, bw, g_pct / 100.0f);
    } else {
        // before the job runs: a short soft light drifting along the track
        int h = sc(4.0f) < 3 ? 3 : sc(4.0f);
        rrect(bx, by, bw, h, h / 2, 0xFFFFFF, 50);
        float ph = 0.5f + 0.5f * fsin((float)(g_now % 4000u) / 4000.0f * 6.2831853f);
        int pw = sc(120.0f);
        int px = bx + iround(ph * (bw - pw));
        soft(px, by, pw, h, h / 2, sc(14.0f), 0, WARM, 90, true);
        rrect(px, by, pw, h, h / 2, WARM, 210);
    }
    g_alpha = iround(g_prog_a * 255.0f);
    g_oy = 0;
    draw_fact();
    g_alpha = sa; g_ox = g_oy = 0;
}

// actions
void wipe_secrets() {
    for (int i = 2; i < 6; i++) {
        if (i == 4) continue;   // the pc's name is no secret
        wipe(g_f[i].buf, sizeof(g_f[i].buf)); g_f[i].len = 0; memset(g_f[i].pop, 0, sizeof(g_f[i].pop));
    }
    SpinLockGuard g(g_res_lock);
    wipe(g_req_pw, sizeof(g_req_pw));
    wipe(g_req_wpw, sizeof(g_req_wpw));
}

struct GlowSet { GlowText fact[2], label[2], pct, mark, rate, word; };
struct SecOut { uint32_t* px; size_t cap; GlowSet gs; };
SecOut g_so[OUTPUT_MAX];
void glow_swap(GlowSet& gs) {
    GlowText* mine[8] = { &gs.fact[0], &gs.fact[1], &gs.label[0], &gs.label[1], &gs.pct, &gs.mark, &gs.rate, &gs.word };
    GlowText* glob[8] = { &g_gfact[0], &g_gfact[1], &g_glabel[0], &g_glabel[1], &g_gpct, &g_gmark, &g_grate, &g_gword };
    for (int i = 0; i < 8; i++) { GlowText t = *mine[i]; *mine[i] = *glob[i]; *glob[i] = t; }
}
void sec_free() {
    for (int i = 0; i < OUTPUT_MAX; i++) {
        if (g_so[i].px) PMM::FreeBytes(g_so[i].px, g_so[i].cap * 4);
        g_so[i].px = nullptr; g_so[i].cap = 0;
        GlowSet& gs = g_so[i].gs;
        GlowText* all[8] = { &gs.fact[0], &gs.fact[1], &gs.label[0], &gs.label[1], &gs.pct, &gs.mark, &gs.rate, &gs.word };
        for (int k = 0; k < 8; k++) glow_free(*all[k]);
    }
}
void draw_arrow(uint32_t* buf, int pitch, int w, int h, int x, int y) {
    static const uint8_t bm[16][12] = {
        {1,1,0,0,0,0,0,0,0,0,0,0},{1,2,1,0,0,0,0,0,0,0,0,0},{1,2,2,1,0,0,0,0,0,0,0,0},{1,2,2,2,1,0,0,0,0,0,0,0},
        {1,2,2,2,2,1,0,0,0,0,0,0},{1,2,2,2,2,2,1,0,0,0,0,0},{1,2,2,2,2,2,2,1,0,0,0,0},{1,2,2,2,2,2,2,2,1,0,0,0},
        {1,2,2,2,2,2,2,2,2,1,0,0},{1,2,2,2,2,2,1,1,1,1,0,0},{1,2,2,1,2,2,1,0,0,0,0,0},{1,2,1,0,1,2,2,1,0,0,0,0},
        {1,1,0,0,1,2,2,1,0,0,0,0},{0,0,0,0,0,1,2,2,1,0,0,0},{0,0,0,0,0,1,2,2,1,0,0,0},{0,0,0,0,0,0,1,1,0,0,0,0} };
    for (int cy = 0; cy < 16; cy++)
        for (int cx = 0; cx < 12; cx++) {
            uint8_t v = bm[cy][cx];
            int px = x + cx, py = y + cy;
            if (!v || px < 0 || py < 0 || px >= w || py >= h) continue;
            buf[(size_t)py * pitch + px] = v == 1 ? 0xFF000000u : 0xFFFFFFFFu;
        }
}

void close_setup(const char* why) {
    InstallerDisk::SetGuestImage(nullptr, nullptr, 0);   // a later kui installer reserves nothing
    InstallerDisk::SetSetupFile(false, false);
    InstallerDisk::SetPartChoice(0, 0);
    InstallerDisk::SetDataSize(0);
    g_dsz_mb = 0;
    wipe_secrets();
    SerialLogger::Log("[setup] closed: ");
    SerialLogger::Log(why);
    SerialLogger::Log("\r\n");
    if (g_video_on) {
        LiveWP::SetForceRun(false);
        LiveWP::SetSessionFpsCap(0);
        LiveWP::SetSessionXfadeMs(0);
        LiveWP::SetSessionSource(0, g_prev_src);
        g_video_on = false;
    }
    layer_free();
    sec_free();
    g_active = false;
    if (g_mirror) Graphics::RequestOutputOp(8, 0, 0);   // the screens go back to the layout the desktop uses
    Graphics::MarkFullScreenDirty();
    Graphics::MarkUIDirty();
}

// the live stick shows this first page over its desktop; the installer is a system of its own on
// the same stick (it may write to the disks, the live one never does). one small file tells the
// start menu which of the two comes next; the loader takes it away again.
void start_installer() {
    static bool s_going = false;
    if (s_going) return;
    static const char note[] = "the installer starts next\r\n";
    int rc = DiskLog::Ready() ? DiskLog::WriteRootFile("INSTALL TXT", note, (uint32_t)sizeof(note) - 1) : 1;
    if (rc != 0) {
        SerialLogger::Log("[setup] the installer's note could not be written to the stick\r\n");
        NotificationManager::Post("Kurono", "Restart and choose \"Install Kurono\" in the first menu.", NotificationManager::ICON_WARNING, 8000);
        return;
    }
    s_going = true;
    SerialLogger::Log("[setup] restarting into the installer\r\n");
    if (!PowerManager::Request(PowerManager::ACTION_RESTART, "setup")) HAL::Reboot();
}

void begin_install() {
    if (!ready()) return;
    // a second activation of the Install button (a click and a tap, or a held key) in the same
    // input pass reached here before the page had changed: it asked the service to start a
    // second install, was told one was already running, and the error page covered the
    // install that was in fact going on
    if (g_start_pending || g_started || g_page == P_PROGRESS) return;
    memset(&g_st, 0, sizeof(g_st));
    g_started = false;
    g_done_seen = false;
    g_pct = 0.0f; g_pct_v = 0.0f;
    g_start_pending = true;
    g_fact_cur = -1;
    g_fact_next = 0;
    {
        SpinLockGuard g(g_res_lock);
        g_req_disk = g_plan.disk_index;   // the disk the user saw planned
        g_req_conv = g_ack_conv ? 1u : 0u;
        g_req_keep = g_ack_keep ? 1u : 0u;
        g_req_os = g_ack_os ? 1u : 0u;
    }
    // where the boot files go: the layout page's choice, kept
    // in the installer's globals since boot_default()
    apply_boot();
    // the hand-off: the job writes SETUP.CFG and the installed system's first
    // boot asks the rest, downloads linux and the drivers and tests itself.
    // it reads SETUP.CFG through its disk log, which is nvme only: another
    // disk gets today's flow (downloads here, autologin there)
    g_handoff = g_acct_on && g_list.count && starts(g_list.disks[g_sel].driver, "nvme");
    if (g_acct_on && !g_handoff) SerialLogger::Log("[setup] not an nvme disk: no first-boot setup\r\n");
    InstallerDisk::SetSetupFile(g_handoff, g_fw_on && g_fw_n > 0);
    g_acct = ACCT_OFF;
    go(P_PROGRESS);
    worker_kick(REQ_START);
}

// the username follows the first name until it is typed in by hand
void derive_user() {
    if (g_user_edited) return;
    const char* n = g_f[0].buf;
    char out[32]; int k = 0;
    auto take = [&](char c) {
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) && k < 31) out[k++] = c;
    };
    int i = 0;
    while (n[i] == ' ') i++;
    for (; n[i] && n[i] != ' '; i++) take(n[i]);
    if (k < 3) { k = 0; for (i = 0; n[i]; i++) take(n[i]); }
    out[k] = 0;
    if (k && out[0] >= '0' && out[0] <= '9') {
        if (k > 30) k = 30;
        for (int j = k; j > 0; j--) out[j] = out[j - 1];
        out[0] = 'u'; out[++k] = 0;
    }
    scpy(g_f[1].buf, out, sizeof(g_f[1].buf));
    g_f[1].len = sl(g_f[1].buf);
}

void acct_submit() {
    g_acct_tried = true;
    if (!acct_ready()) {
        g_focus = !user_ok() ? C_F_USER : (!pw_ok() ? C_F_PW : C_F_PW2);
        return;
    }
    {
        SpinLockGuard g(g_res_lock);
        scpy(g_req_user, g_f[1].buf, sizeof(g_req_user));
        scpy(g_req_name, g_f[0].len ? g_f[0].buf : g_f[1].buf, sizeof(g_req_name));
        memcpy(g_req_pw, g_f[2].buf, sizeof(g_req_pw));
        g_req_avatar = AvatarArt::FIRST + g_avatar;
    }
    scpy(g_acct_user, g_f[1].buf, sizeof(g_acct_user));
    g_ghost_pw = g_f[2].len;
    g_ghost_st = UserManager::MeasurePassword(g_f[2].buf);
    for (int i = 2; i < 4; i++) { wipe(g_f[i].buf, sizeof(g_f[i].buf)); g_f[i].len = 0; memset(g_f[i].pop, 0, sizeof(g_f[i].pop)); }
    g_acct = ACCT_CREATING;
    worker_kick(REQ_ACCT_CREATE);
    SerialLogger::Log("[setup] account: ");
    SerialLogger::Log(g_acct_user);
    SerialLogger::Log("\r\n");
    fb_finish_begin();
    go(P_FINISH);
}

void activate(int id) {
    if (id < 0 || id >= C_N || !g_ctl[id].used || !g_ctl[id].enabled) return;
    if (id >= C_DISK0 && id < C_DISK0 + KIN_MAX_DISKS) {
        int i = id - C_DISK0;
        if (i < (int)g_list.count && i != g_sel) {
            g_sel = i; g_plan_ok = false;
            g_gi_disk = -1; g_gi_ok = false;
            // another disk: its own ESPs, so its own recommendation
            g_boot_touched = false;
            g_boot_esp_start = 0;
        }
        g_focus = id;
        return;
    }
    if (id >= C_AV0 && id < C_AV0 + 8) { g_avatar = id - C_AV0; g_focus = id; return; }
    if (id >= C_F_NAME && id <= C_F_TZ) { g_focus = id; return; }
    int li = (id >= C_LIST0 && id < C_LIST0 + 24) ? id - C_LIST0 : -1;   // a card of a list or row
    int pick = li >= 0 ? g_opt_scroll + li : -1;                          // the item a list card shows
    if (li >= 0) g_focus = id;
    switch (g_page) {
    case P_HELLO:
        if (id == C_GFX) { __atomic_store_n(&g_gfx_on, !__atomic_load_n(&g_gfx_on, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE); g_gfx_touched = true; }
        else if (id == C_PRIMARY) go(P_REGION);
        else if (id == C_SECOND && KBackup::Enabled()) { rs_enter(); go(P_RESTORE); }
        break;
    case P_RESTORE:
        if (g_rs == 0) {
            char w[96];
            if (li >= 0 && pick < g_rs_n) g_rs_sel = pick;
            else if (id == C_RESCAN) { g_rs_scanned = false; g_rs_msg[0] = 0; KBackup::StartScan(w, sizeof(w)); }
            else if (id == C_SECOND) go(P_HELLO);
            else if (id == C_PRIMARY && g_rs_n > 0) { g_rs_msg[0] = 0; if (KBackup::StartInspect(g_rs_tgi[g_rs_sel], w, sizeof(w))) g_rs = 1; else scpy(g_rs_msg, w, sizeof(g_rs_msg)); }
        } else if (g_rs == 1 || g_rs == 3) {
            if (id == C_SECOND) KBackup::Cancel();
        } else if (g_rs == 2) {
            char w[96];
            if (id == C_ACK1) g_rs_flags ^= KBackup::F_GUESTS;
            else if (id == C_ACK2) g_rs_flags ^= KBackup::F_LOGINS;
            else if (id == C_SECOND) g_rs = 0;
            else if (id == C_PRIMARY && g_rs_plan.can_restore) {
                LinuxGet::Cancel();   // the first boot's own download must not write the same files
                if (KBackup::StartRestore(g_rs_flags, w, sizeof(w))) g_rs = 3; else scpy(g_rs_msg, w, sizeof(g_rs_msg));
            }
        } else {
            if (id == C_PRIMARY && g_rs_ok) fb_restart("restored from a backup");
            else if (id == C_SECOND) { rs_enter(); }
        }
        break;
    case P_REGION:
        if (li >= 0 && pick < kRegionN) {
            g_region = pick;
            // the region suggests the clock and the keyboard until they are chosen
            g_tz = tz_index_for(kRegionDefs[pick].tz);
            g_tz_zone = tz_zone_for_minutes(kRegionDefs[pick].tz);
            g_kbl = kbd_index_for(kRegionDefs[pick].kbd);
            scpy(g_lang_name, kRegionDefs[pick].lang, sizeof(g_lang_name));
        }
        else if (id == C_SECOND) go(P_HELLO);
        else if (id == C_PRIMARY) { tz_hits_refresh(); go(P_TZ); }
        break;
    case P_TZ:
        if (g_tz_manual) {
            if (li >= 0 && pick < kTzN) g_tz = pick;
            else if (id == C_ACK1) { g_tz_manual = false; g_opt_scroll = 0; g_tz_sel = 0; g_focus = C_F_TZ; }
            else if (id == C_ACK2) g_dst = !g_dst;
            else if (id == C_SECOND) go(P_REGION);
            else if (id == C_PRIMARY) { scpy(g_tz_name, kTz[g_tz].id, sizeof(g_tz_name)); go(P_KEYS); }
        } else {
            if (li >= 0 && pick < g_tz_nhits) {
                // a real zone: apply it at once so the clock and Linux follow
                g_tz_sel = pick;
                g_tz_zone = g_tz_hits[pick];
                const char* zn = TimeManager::ZoneNameAt(g_tz_zone);
                TimeManager::SetZone(zn);
                scpy(g_tz_name, zn, sizeof(g_tz_name));
            }
            else if (id == C_F_TZ) g_focus = C_F_TZ;
            else if (id == C_ACK1) { g_tz_manual = true; g_opt_scroll = 0; }
            else if (id == C_SECOND) go(P_REGION);
            else if (id == C_PRIMARY) {
                if (g_tz_zone >= 0) {
                    const char* zn = TimeManager::ZoneNameAt(g_tz_zone);
                    TimeManager::SetZone(zn);
                    scpy(g_tz_name, zn, sizeof(g_tz_name));
                }
                go(P_KEYS);
            }
        }
        break;
    case P_KEYS:
        if (li >= 0 && pick < KeyLayouts::kLayoutCount) {
            g_kbl = pick;
            UIConfig::Set("kbd.layout", KeyLayouts::kLayouts[g_kbl].id, false);   // the next fields type with it
        }
        else if (id == C_SECOND) go(P_TZ);
        else if (id == C_PRIMARY) { UIConfig::Set("kbd.layout", KeyLayouts::kLayouts[g_kbl].id, false); go(P_NET); }
        break;
    case P_NET:
        if (li >= 0) { g_wifi_sel = pick; g_wifi_line[0] = 0; }
        else if (id == C_RESCAN) worker_kick(REQ_WIFI_SCAN);
        else if (id == C_ACK2 && g_wifi_sel >= 0 && g_wifi_sel < WiFi::GetNetworkCount() && WiFi::GetNetworks()) {
            {
                SpinLockGuard g(g_res_lock);
                scpy(g_req_ssid, WiFi::GetNetworks()[g_wifi_sel].ssid, sizeof(g_req_ssid));
                memcpy(g_req_wpw, g_f[5].buf, sizeof(g_req_wpw));
            }
            wipe(g_f[5].buf, sizeof(g_f[5].buf)); g_f[5].len = 0;
            scpy(g_wifi_line, "Connecting...", sizeof(g_wifi_line));
            worker_kick(REQ_WIFI_CONN);
        }
        else if (id == C_SECOND) go(g_firstboot ? P_KEYS : P_WELCOME);
        else if (id == C_PRIMARY) go(g_firstboot ? P_NAME : P_LINUX);
        break;
    case P_NAME:
        if (id == C_SECOND) go(P_NET);
        else if (id == C_PRIMARY && pc_ok()) { scpy(g_pc_name, g_f[4].buf, sizeof(g_pc_name)); go(P_LOOK); }
        break;
    case P_LOOK:
        if (li >= 0 && li < 2) g_theme = li;
        else if (li >= 2 && li < 4) g_style = li - 2;
        else if (li >= 4 && li < 4 + kAccentN) g_accent = li - 4;
        else if (li >= 13 && li < 17) g_scale = li - 13;
        else if (id == C_SECOND) go(P_NAME);
        else if (id == C_PRIMARY) go(P_EASE);
        break;
    case P_EASE:
        if (id == C_ACK1) g_reduce_motion = !g_reduce_motion;
        else if (id == C_ACK2) g_high_contrast = !g_high_contrast;
        else if (li >= 0 && li < 3) g_power = li;
        else if (id == C_SECOND) go(P_LOOK);
        else if (id == C_PRIMARY) go(P_ACCOUNT);
        break;
    case P_FINISH:
        if (id == C_PRIMARY && g_fb_phase == 4) fb_restart("restart now");
        else if (id == C_LATER) __atomic_store_n(&g_fb_later, true, __ATOMIC_RELEASE);
        break;
    case P_WELCOME:
        if (id == C_PRIMARY && g_live_welcome) start_installer();
        else if (id == C_PRIMARY) {
            if (!g_list_ok && !g_list_pending) request_list();
            if (g_lx_page) {
                if (!g_fw_ready) worker_kick(REQ_FWPLAN);
                // a wireless machine with no cable joins Wi-Fi before the install
                go(want_net_page() ? P_NET : P_LINUX);
            } else go(P_DISKS);
        }
        else if (id == C_SECOND && g_from_live) {
            // the installer is a system of its own: the live one starts anew from the stick
            SerialLogger::Log("[setup] restarting into live mode\r\n");
            if (!PowerManager::Request(PowerManager::ACTION_RESTART, "setup")) HAL::Reboot();
        }
        else if (id == C_SECOND) close_setup("try it first");
        break;
    case P_LINUX:
        if (id == C_OPT0) { g_lx = 1; g_lx_touched = true; }
        else if (id == C_OPT1) { g_lx = 2; g_lx_touched = true; }
        else if (id == C_OPT2) { g_lx = 0; g_lx_touched = true; }
        else if (id == C_FW) g_fw_on = !g_fw_on;
        else if (id == C_SECOND) go(want_net_page() ? P_NET : P_WELCOME);
        else if (id == C_PRIMARY) {
            // the plan grows by the linux disk; a changed choice needs a new plan
            apply_lx_disk();
            g_plan_ok = false;
            SerialLogger::Log("[setup] linux: ");
            SerialLogger::Log(g_lx == 2 ? "debian" : g_lx == 1 ? "alpine" : "none");
            SerialLogger::Log(g_fw_on && g_fw_n ? ", drivers on\r\n" : ", no drivers\r\n");
            go(P_DISKS);
        }
        break;
    case P_DISKS:
        if (id == C_PRIMARY && g_list_ok && g_list.count) {
            g_ack_keep = g_ack_conv = g_ack_os = false;
            // another disk: its gaps are not the old disk's, start from the plan's own pick
            if (g_list.disks[g_sel].index != g_choice_disk) {
                g_gap_start = 0; g_ksz_mb = 0; g_choice_disk = g_list.disks[g_sel].index;
                apply_part_choice();
            }
            InstallerDisk::SetReinstall(false);   // asked for on the layout page, for this disk
            request_plan();
            go(P_LAYOUT);
        } else if (id == C_SECOND) go(g_lx_page ? P_LINUX : P_WELCOME);
        else if (id == C_RESCAN) { g_gi_disk = -1; g_gi_ok = false; request_list(); }
        else if (id == C_GPT_REPAIR && InstallerDisk::GptRepairEnabled() && gpt_cur_ok() && g_gi.repairable) {
            g_gpt_ack = false;
            g_gpt_scroll = 0;
            g_gr = 0;
            g_gr_ok = false;
            g_gr_note[0] = 0;
            go(P_GPTREPAIR);
        }
        break;
    case P_GPTREPAIR:
        if (g_gr == 0) {
            if (id == C_GPT_ACK) g_gpt_ack = !g_gpt_ack;
            else if (id == C_SECOND) go(P_DISKS);
            else if (id == C_PRIMARY && g_gpt_ack && g_gi_ok && g_gi.repairable) request_gpt_repair();
        } else if (g_gr == 2 && id == C_PRIMARY) {
            g_gi_disk = -1; g_gi_ok = false;
            request_list();
            go(P_DISKS);
        }
        break;
    case P_LAYOUT:
        if (id == C_PRIMARY && can_erase()) {
            SerialLogger::Log("[setup] erase the kurono that is there and install again: asked for\r\n");
            InstallerDisk::SetReinstall(true);
            request_plan();
        }
        else if (id == C_PRIMARY && g_plan_ok && !g_plan_pending) { g_ack_keep = g_ack_conv = g_ack_os = false; go(P_CONFIRM); }
        else if (id == C_SECOND) go(P_DISKS);
        else if ((id == C_LXD0 || id == C_LXD1) && g_lx) {
            int v = id == C_LXD1 ? 1 : 0;
            if (v != g_lxd) {
                g_lxd = v;
                apply_lx_disk();
                request_plan(true);
                SerialLogger::Log(v ? "[setup] linux disk: its own partition\r\n" : "[setup] linux disk: inside kurono\r\n");
            }
        }
        else if (id == C_SZUP && lx_on_part()) lxp_step(1);
        else if (id == C_SZDN && lx_on_part()) lxp_step(-1);
        else if (id == C_KUP && part_resizable()) ksz_step(1);
        else if (id == C_KDN && part_resizable()) ksz_step(-1);
        else if (id == C_KALL && part_resizable()) ksz_set(g_plan.part_max_bytes);
        else if (id == C_DUP && data_resizable()) dsz_step(1);
        else if (id == C_DDN && data_resizable()) dsz_step(-1);
        else if (id == C_DALL && data_resizable()) dsz_set(0);
        else if (id >= C_GAP0 && id <= C_GAPN) gap_pick(id - C_GAP0);
        else if (id == C_BOOT0) boot_pick(0, 0);
        else if (id == C_BOOT1 && g_plan.esp_n) boot_pick(1, 0);
        else if (id >= C_ESP0 && id < C_ESPN) {
            // the k-th ESP candidate (parts[] order), by its start lba
            int k = id - C_ESP0, seen = 0;
            for (uint32_t i = 0; i < g_plan.parts_n && i < KIN_MAX_PARTS; i++) {
                if (!(g_plan.parts[i].flags & KIN_PART_ESP)) continue;
                if (seen++ == k) { boot_pick(1, g_plan.parts[i].start_lba); break; }
            }
        }
        break;
    case P_CONFIRM:
        if (id == C_ACK1) g_ack_keep = !g_ack_keep;
        else if (id == C_ACK2) g_ack_conv = !g_ack_conv;
        else if (id == C_ACK3) g_ack_os = !g_ack_os;
        else if (id == C_SECOND) go(P_LAYOUT);
        // a double click on continue must not land on install: the button only
        // answers once the page has settled
        else if (id == C_PRIMARY && ready() && (int32_t)(Timer::GetRealMs() - g_page_t0) >= 700) begin_install();
        break;
    case P_ACCOUNT:
        if (id == C_PRIMARY) acct_submit();
        else if (id == C_SECOND && g_firstboot) go(P_EASE);
        break;
    case P_PROGRESS:
        if (id == C_LATER && g_dl == 2) {
            SerialLogger::Log("[setup] linux: finish later\r\n");
            LinuxGet::Cancel();
        }
        break;
    case P_DONE:
        if (id == C_PRIMARY) {
            SerialLogger::Log("[setup] restart\r\n");
            DataFs::SyncAll();
            HAL::Reboot();
        } else if (id == C_SECOND) close_setup("not yet");
        break;
    case P_ERROR:
        if (id == C_PRIMARY) { g_err[0] = 0; g_started = false; g_acct = ACCT_OFF; request_list(); go(P_DISKS); }
        else if (id == C_SECOND) close_setup("closed after an error");
        break;
    default: break;
    }
}

int hit(int x, int y) {
    for (int i = 0; i < C_N; i++) {
        const CtlRect& c = g_ctl[i];
        if (c.used && x >= c.x && x < c.x + c.w && y >= c.y && y < c.y + c.h) return i;
    }
    return -1;
}

void move_focus(int step) {
    int order[C_N], n = 0;
    // reading order: the picture, the fields, the choices, acks, disks, then
    // the buttons left to right
    const int seqo[] = { C_LIST0, C_LIST0 + 1, C_LIST0 + 2, C_LIST0 + 3, C_LIST0 + 4, C_LIST0 + 5, C_LIST0 + 6, C_LIST0 + 7,
                         C_LIST0 + 8, C_LIST0 + 9, C_LIST0 + 10, C_LIST0 + 11, C_LIST0 + 12, C_LIST0 + 13, C_LIST0 + 14,
                         C_LIST0 + 15, C_LIST0 + 16, C_F_WIFI, C_F_TZ, C_F_PC, C_AV0, C_F_NAME, C_F_USER, C_F_PW, C_F_PW2,
                         C_OPT0, C_OPT1, C_OPT2, C_FW, C_GFX, C_LATER, C_GAP0, C_GAP0 + 1, C_GAP0 + 2, C_GAP0 + 3, C_GAP0 + 4, C_GAPN, C_KDN, C_KUP, C_KALL, C_DDN, C_DUP, C_DALL, C_LXD0, C_LXD1, C_SZDN, C_SZUP, C_ACK1, C_ACK2, C_ACK3, C_DISK0, C_DISK0 + 1, C_DISK0 + 2, C_DISK0 + 3, C_DISK0 + 4,
                         C_DISK0 + 5, C_DISK0 + 6, C_DISK0 + 7, C_GPT_REPAIR, C_GPT_ACK, C_RESCAN, C_PRIMARY, C_SECOND };
    bool second_first = g_page == P_DISKS || g_page == P_LAYOUT || g_page == P_CONFIRM || g_page == P_LINUX ||
                        (g_firstboot && g_page != P_HELLO && g_page != P_FINISH);
    for (unsigned i = 0; i < sizeof(seqo) / sizeof(seqo[0]); i++) {
        int id = seqo[i];
        if (id == C_AV0) id = C_AV0 + g_avatar;   // the swatches are one stop; arrows pick
        if (second_first && id == C_PRIMARY) id = C_SECOND;
        else if (second_first && id == C_SECOND) id = C_PRIMARY;
        if (g_ctl[id].used && g_ctl[id].enabled) order[n++] = id;
    }
    if (!n) return;
    int at = -1;
    for (int i = 0; i < n; i++) if (order[i] == g_focus || (g_focus >= C_AV0 && g_focus < C_AV0 + 8 && order[i] >= C_AV0 && order[i] < C_AV0 + 8)) at = i;
    g_focus = order[(at < 0 ? (step > 0 ? 0 : n - 1) : (at + step + n) % n)];
    g_kbd = true;
}

// a key into the focused field
void field_key(char c) {
    if (g_focus < C_F_NAME || g_focus > C_F_TZ) return;
    int fi = g_focus - C_F_NAME;
    Field& f = g_f[fi];
    f.edit_t = g_now;
    if (c == '\b') {
        if (f.len > 0) { f.buf[--f.len] = 0; f.pop[f.len] = 0; }
        if (fi == 1 && f.len == 0) g_user_edited = false;   // emptied: follows the name again
        if (fi == 0) derive_user();
        if (fi == 6) tz_hits_refresh();                     // the zone search narrows
        return;
    }
    if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7E) return;
    if (fi == 6) {   // the time zone search: letters, digits, space and / _ -
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == ' ' || c == '/' || c == '_' || c == '-'))
            return;
        if (f.len >= f.cap) return;
        f.pop[f.len] = g_now ? g_now : 1;
        f.buf[f.len++] = c;
        f.buf[f.len] = 0;
        tz_hits_refresh();
        return;
    }
    if (fi == 1) {
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return;
        g_user_edited = true;
    }
    if (fi == 4) {   // the pc's name: lowercase letters, digits and -
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (c == ' ' || c == '_') c = '-';
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return;
    }
    if (fi == 0 && c == ' ' && f.len == 0) return;
    if (fi == 0 && c == ':') return;   // /etc/passwd's separator
    if (f.len >= f.cap) return;
    f.pop[f.len] = g_now ? g_now : 1;
    f.buf[f.len++] = c;
    f.buf[f.len] = 0;
    if (fi == 0) derive_user();
}

void tick(uint32_t now) {
    // disk worker results
    uint32_t ls = __atomic_load_n(&g_list_seq, __ATOMIC_ACQUIRE);
    if (ls != g_list_seen) {
        g_list_seen = ls;
        g_list_pending = false;
        { SpinLockGuard g(g_res_lock); g_list = g_res_list; g_list_ok = g_list_rc >= 0; }
        if (g_sel >= (int)g_list.count) g_sel = g_list.count ? (int)g_list.count - 1 : 0;
        if (g_page == P_DISKS && g_list.count && g_focus < C_DISK0) g_focus = C_DISK0 + g_sel;
        g_gi_disk = -1;
        g_gi_ok = false;
    }
    if (g_list_ok && g_list.count && g_page == P_DISKS && !g_gi_pending && g_gi_disk != g_list.disks[g_sel].index)
        request_gpt_inspect();
    uint32_t gis = __atomic_load_n(&g_gi_seq, __ATOMIC_ACQUIRE);
    if (gis != g_gi_seen) {
        g_gi_seen = gis;
        g_gi_pending = false;
        int rd, rc; static GptRepair::Info gi;   // 45 kb, not on the stack
        { SpinLockGuard g(g_res_lock); gi = g_res_gi; rd = g_gi_res_disk; rc = g_gi_rc; }
        if (rd >= 0 && rd == g_gi_disk) { g_gi = gi; g_gi_ok = rc == 0; }
    }
    uint32_t grs = __atomic_load_n(&g_gr_seq, __ATOMIC_ACQUIRE);
    if (grs != g_gr_seen) {
        g_gr_seen = grs;
        if (g_gr == 1) {
            int rc; char why[192]; static GptRepair::Info gi;
            { SpinLockGuard g(g_res_lock); rc = g_gr_rc; scpy(why, g_gr_why, sizeof(why)); gi = g_res_gi; }
            g_gr = 2;
            g_gr_ok = rc == 0;
            scpy(g_gr_note, why, sizeof(g_gr_note));
            if (g_gr_ok) g_gi = gi;
            g_gi_disk = -1; g_gi_ok = false;
            request_list();
        }
    }
    uint32_t ps = __atomic_load_n(&g_plan_seq, __ATOMIC_ACQUIRE);
    if (ps != g_plan_seen) {
        g_plan_seen = ps;
        g_plan_pending = false;
        g_plan_quiet = false;
        int rc;
        { SpinLockGuard g(g_res_lock); g_plan = g_res_plan; rc = g_plan_rc; }
        // the answer came late, for a disk that is not the selected one now: ask again.
        if (g_list.count && g_plan.disk_index != g_list.disks[g_sel].index) {
            memset(&g_plan, 0, sizeof(g_plan));
            request_plan();
            g_last_ms = now;
            return;
        }
        g_plan_ok = rc == 0 && g_plan.ok && g_plan.mode != KIN_PLAN_EXISTING;
        boot_default();   // the shared ESP's recommendation for this disk
        if (g_plan.mode == KIN_PLAN_EXISTING) set_err("Kurono is already installed on this disk.");
        else if (!g_plan_ok) set_err(g_plan.why[0] ? g_plan.why : "No install plan for this disk.");
        else g_err[0] = 0;
        if (g_auto) g_auto_t = now + 1800;
    }
    bool on_job = g_page == P_PROGRESS || g_page == P_ACCOUNT;
    uint32_t ss = __atomic_load_n(&g_start_seq, __ATOMIC_ACQUIRE);
    if (ss != g_start_seen) {
        g_start_seen = ss;
        g_start_pending = false;
        KinReply rep; int rc;
        { SpinLockGuard g(g_res_lock); rep = g_res_start; rc = g_start_rc; }
        if ((rc != 0 || !rep.ok) && rep.code == 5 && g_page == P_PROGRESS) {
            // "an install is already running": ours, started a moment ago. Keep showing it.
            g_started = true;
            g_started_t = now;
            g_poll_t = 0;
        } else if (rc != 0 || !rep.ok) {
            set_err(rep.why[0] ? rep.why : "The installer refused the request.");
            g_started = false;
            g_acct = ACCT_OFF;
            wipe_secrets();
            go(P_ERROR);
        } else {
            g_started = true;
            g_started_t = now;
            g_poll_t = 0;
        }
    }
    // the running job
    if (on_job && g_started && (int32_t)(now - g_poll_t) >= 0) {
        g_poll_t = now + 150;
        KinStatus st;
        memset(&st, 0, sizeof(st));
        if (InstallerService::Status(&st) == 0) g_st = st;
        if (g_st.failed) {
            set_err(g_st.detail[0] ? g_st.detail : "The installation failed.");
            g_acct = ACCT_OFF;
            wipe_secrets();
            go(P_ERROR);
            on_job = false;
        } else if (g_st.done && !g_done_seen) {
            g_done_seen = true;
            g_done_t = now;
            SerialLogger::Log("[setup] install done in ");
            SerialLogger::LogDec((int)(now - g_started_t));
            SerialLogger::Log(" ms\r\n");
        }
    }
    float dt = (float)(int32_t)(now - g_last_ms) / 1000.0f;
    if (dt < 0) dt = 0;
    if (dt > 0.1f) dt = 0.1f;
    // the shown percentage: a critically damped spring toward the real one,
    // so it starts and stops softly; never past it, never back
    {
        float target = g_started ? (float)(g_st.pct > 100 ? 100 : g_st.pct) : 0.0f;
        if (g_done_seen) target = 100.0f;
        WMMotion::Spring1 s = { g_pct, g_pct_v, target };
        WMMotion::SpringStep(s, 0.9f, 1.0f, dt);
        if (s.x > target) { s.x = target; s.v = 0.0f; }
        if (s.x < g_pct) { s.x = g_pct; s.v = 0.0f; }
        g_pct = s.x; g_pct_v = s.v;
        if (target - g_pct < 0.05f) { g_pct = target; g_pct_v = 0.0f; }
    }
    // the account (first boot)
    uint32_t ac = __atomic_load_n(&g_acreate_seq, __ATOMIC_ACQUIRE);
    if (ac != g_acreate_seen) {
        g_acreate_seen = ac;
        int rc; { SpinLockGuard g(g_res_lock); rc = g_acreate_rc; }
        if (g_acct == ACCT_CREATING) g_acct = rc == 0 ? ACCT_SAVED : ACCT_FAILED;
    }
    // the base system is done: the linux and driver downloads on the same
    // bar, then the done page once the account is saved too
    static bool s_base_handled = false;
    if (!g_done_seen) s_base_handled = false;
    if (g_done_seen && on_job && g_pct >= 99.5f && (int32_t)(now - g_done_t) >= 1200 && !g_dl && !s_base_handled) {
        s_base_handled = true;
        if (g_handoff) {
            // the first boot downloads linux and the drivers
        } else if (want_dl() && g_net_ok) {
            {
                SpinLockGuard g(g_res_lock);
                g_req_lx = g_lx;
                g_req_fw = g_fw_on && g_fw_n > 0;
                g_req_part_lo = g_plan.part_start_lba * (g_list.count ? g_list.disks[g_sel].sector_size : 512);
                g_req_part_hi = (g_plan.part_last_lba + 1) * (g_list.count ? g_list.disks[g_sel].sector_size : 512);
            }
            g_dl = 1;
            g_dl_t = now;
            g_pct2 = 0.0f; g_pct2_v = 0.0f;
            memset(&g_ls, 0, sizeof(g_ls));
            worker_kick(REQ_LINUX);
            SerialLogger::Log("[setup] base system done, now linux and drivers\r\n");
        } else if (g_lx) {
            scpy(g_dl_note, "Linux was not downloaded because there is no network. You can download it later in Settings.", sizeof(g_dl_note));
            g_dl_ok = false;
        }
    }
    // the downloads
    uint32_t lxs = __atomic_load_n(&g_lx_seq, __ATOMIC_ACQUIRE);
    if (g_dl == 1 && lxs != g_lx_seen) {
        g_lx_seen = lxs;
        int rc; char why[160];
        { SpinLockGuard g(g_res_lock); rc = g_lx_rc; scpy(why, g_lx_why, sizeof(why)); }
        if (rc == 0) { g_dl = 2; g_dl_poll = 0; }
        else {
            g_dl = 3;
            g_dl_t = now - 1200;
            g_pct2 = 100.0f;
            scpy(g_dl_note, "Linux was not downloaded. You can download it later in Settings.", sizeof(g_dl_note));
            SerialLogger::Log("[setup] linux not started: ");
            SerialLogger::Log(why);
            SerialLogger::Log("\r\n");
            g_dl_ok = false;
        }
    }
    if (g_dl == 2 && (int32_t)(now - g_dl_poll) >= 0) {
        g_dl_poll = now + 250;
        LinuxGet::GetStatus(&g_ls);
        if (!g_ls.running) {
            g_dl = 3;
            g_dl_t = now;
            bool want_g = g_lx != 0, want_f = g_fw_on && g_fw_n > 0;
            g_dl_ok = (!want_g || g_ls.guest_ok) && (!want_f || g_ls.fw_ok);
            g_dl_note[0] = 0;
            // plain lines; the reason goes to the log and to settings > linux
            if (want_g && g_ls.guest_ok) { scpy(g_dl_note, lx_name(g_lx), sizeof(g_dl_note)); scat(g_dl_note, " is installed.", sizeof(g_dl_note)); }
            else if (want_g) {
                scpy(g_dl_note, lx_name(g_lx), sizeof(g_dl_note));
                scat(g_dl_note, " was not finished. You can finish it later in Settings.", sizeof(g_dl_note));
            }
            if (want_f) {
                if (g_dl_note[0]) scat(g_dl_note, " ", sizeof(g_dl_note));
                scat(g_dl_note, g_ls.fw_ok ? "Drivers are installed." : "Some drivers were not downloaded.", sizeof(g_dl_note));
            }
            if (g_ls.detail[0] && !g_dl_ok) { SerialLogger::Log("[setup] linux detail: "); SerialLogger::Log(g_ls.detail); SerialLogger::Log("\r\n"); }
            SerialLogger::Log("[setup] linux job ended: ");
            SerialLogger::Log(g_dl_note);
            SerialLogger::Log("\r\n");
        }
    }
    if (g_dl >= 2) {
        float target = g_dl == 3 ? 100.0f : (float)(g_ls.pct > 100 ? 100 : g_ls.pct);
        WMMotion::Spring1 s = { g_pct2, g_pct2_v, target };
        WMMotion::SpringStep(s, 0.9f, 1.0f, dt);
        if (s.x > target) { s.x = target; s.v = 0.0f; }
        if (s.x < g_pct2) { s.x = g_pct2; s.v = 0.0f; }
        g_pct2 = s.x; g_pct2_v = s.v;
        if (target - g_pct2 < 0.05f) { g_pct2 = target; g_pct2_v = 0.0f; }
    }
    // everything settled: the done page
    bool dl_settled = g_dl == 0 || (g_dl == 3 && g_pct2 >= 99.5f && (int32_t)(now - g_dl_t) >= 1200);
    if (s_base_handled && dl_settled && g_page == P_PROGRESS && !acct_pending()) go(P_DONE);
    // the installer's done page restarts into the first-boot setup by itself
    if (g_page == P_DONE && g_handoff && InstallerDisk::BootEntryState() != 2 && (int32_t)(now - g_page_t0) >= RESTART_S * 1000) {
        SerialLogger::Log("[setup] restart into the first-boot setup\r\n");
        DataFs::SyncAll();
        HAL::Reboot();
    }
    // the firmware plan and the network line for the linux page
    uint32_t fws = __atomic_load_n(&g_fw_seq, __ATOMIC_ACQUIRE);
    if (fws != g_fw_seen) {
        g_fw_seen = fws;
        SpinLockGuard g(g_res_lock);
        g_fw_n = g_res_fw_n; g_fw_bytes = g_res_fw_bytes; scpy(g_fw_line, g_res_fw_line, sizeof(g_fw_line));
        g_fw_ready = true;
    }
    if (g_page == P_RESTORE) rs_tick();
    // wi-fi answers and the first scan: both halves use P_NET now - the first
    // boot's setup, and the installer's network step on a wireless machine with
    // no cable
    {
        static uint32_t s_wifi_seen = 0;
        static bool s_scan_asked = false;
        uint32_t ws = __atomic_load_n(&g_wifi_seq, __ATOMIC_ACQUIRE);
        if (ws != s_wifi_seen) {
            s_wifi_seen = ws;
            g_wifi_scanned = true;
            int rc; { SpinLockGuard g(g_res_lock); rc = g_wifi_rc; g_wifi_rc = 0; }
            if (rc > 0) scpy(g_wifi_line, "Connected", sizeof(g_wifi_line));
            else if (rc < 0) scpy(g_wifi_line, "Could not connect", sizeof(g_wifi_line));
            g_net_t = 0;
        }
        // the driver may still be starting: look again every few seconds until there is a list. it
        // looked once, too early, and the page stayed empty.
        static uint32_t s_scan_t = 0, s_scan_from = 0;
        const bool none = WiFi::GetNetworkCount() <= 0;
        if (g_page == P_NET && !g_net_ok && WiFi::WirelessChipName()[0] &&
            (!s_scan_asked || (none && now - s_scan_t >= 4000))) {
            if (!s_scan_asked) s_scan_from = now;
            s_scan_asked = true; s_scan_t = now;
            worker_kick(REQ_WIFI_SCAN);
        }
        g_wifi_none = none && s_scan_asked && now - s_scan_from > 45000;
    }
    // the first boot: the end of the job
    if (g_firstboot) {
        if (g_fb_phase == 4 && !g_fb_done_t) { g_fb_done_t = now ? now : 1; Graphics::MarkUIDirty(); }
        bool fb_bad = false;
        for (int k = 0; k < FBC_N; k++) if (g_fbc[k].state == FBS_FAIL) fb_bad = true;
        if (g_fb_phase == 4 && g_page == P_FINISH && !(fb_bad && !g_auto) && (int32_t)(now - g_fb_done_t) >= 8000) fb_restart("all set");
    }
    if (g_firstboot && g_page == P_HELLO && !g_gfx_touched && g_fb_distro >= 0 &&
        GfxPack::Needed() && g_net_ok) __atomic_store_n(&g_gfx_on, true, __ATOMIC_RELEASE);
    if ((g_page == P_LINUX || g_page == P_CONFIRM || g_page == P_NET || on_job || g_firstboot) && (int32_t)(now - g_net_t) >= 0 && g_dl == 0) {
        g_net_t = now + 1000;
        bool was = g_net_ok;
        g_net_ok = LinuxGet::Online(g_net_line, sizeof(g_net_line));
        // online when the page opened: alpine unless the person chose
        if (g_page == P_LINUX && !g_lx_touched && g_net_ok && !was && !g_auto) g_lx = 1;
    }
    if (g_page == P_PROGRESS && g_started) fact_tick(now);   // not over the admin prompt

    // the test driver walks the same screens a person would
    if (g_auto && g_hold_page >= 0 && g_page == g_hold_page) g_auto_t = now + 1600;   // kurono.setup.hold=PAGE: stay
    if (g_skip_welcome && g_page == P_WELCOME && g_ctl[C_PRIMARY].used && (int32_t)(now - g_open_t0) > 900) {
        g_skip_welcome = false;   // chosen on the live system's first page already
        activate(C_PRIMARY);
    }
    if (g_auto && (int32_t)(now - g_auto_t) >= 0) {
        g_auto_t = now + 1600;
        switch (g_page) {
        case P_WELCOME: if (g_live_welcome) break;
            if (g_auto_step == 0 && g_ctl[C_PRIMARY].used) { g_auto_step = 1; activate(C_PRIMARY); } break;   // wait for the first draw
        case P_LINUX:
            if (g_fw_ready && (int32_t)(now - g_page_t0) >= 1500) {
                g_lx = seq(g_auto_lx, "debian") ? 2 : seq(g_auto_lx, "alpine") ? 1 : 0;
                g_lx_touched = true;
                activate(C_PRIMARY);
            }
            break;
        case P_DISKS:
            // the test driver repairs a damaged table the way a person does
            if (selected_table_damaged()) {
                if (g_auto_gptfix && g_gr != 2 && gpt_cur_ok() && g_gi.repairable && (int32_t)(now - g_page_t0) >= 1500) activate(C_GPT_REPAIR);
            } else if (g_list_ok && g_list.count && (gpt_cur_ok() || !g_auto_gptfix)) activate(C_PRIMARY);
            break;
        case P_GPTREPAIR:
            if (g_gr == 0 && !g_gpt_ack && (int32_t)(now - g_page_t0) >= 1500) activate(C_GPT_ACK);
            else if ((g_gr == 0 && g_gpt_ack) || (g_gr == 2 && g_gr_ok)) activate(C_PRIMARY);
            break;
        case P_LAYOUT:
            // kurono.setup.lxdisk=part[:GB]: the "its own partition" card, once
            if (g_auto_reinst && can_erase()) activate(C_PRIMARY);   // kurono.setup.reinstall=1
            else if (g_lx && g_auto_lxd == 1 && g_lxd != 1 && g_lxp_allowed && !g_plan_pending) {
                g_lxd = 1; g_lxp_gb = g_auto_lxp_gb;
                apply_lx_disk();
                request_plan(true);
                SerialLogger::Log("[setup] linux disk: its own partition (auto)\r\n");
            } else if (g_plan_ok && !g_plan_pending) {
                // kurono.setup.boot=shared|own preselects the boot-file card like a
                // person would; the default is already in g_boot
                if (seq(g_auto_boot, "shared") && g_plan.esp_n) boot_pick(1, 0);
                else if (seq(g_auto_boot, "own")) boot_pick(0, 0);
                if (g_boot) SerialLogger::Log("[setup] boot files: the existing EFI partition (auto)\r\n");
                activate(C_PRIMARY);
            }
            break;
        case P_CONFIRM:
            g_ack_keep = need_keep();
            g_ack_conv = g_plan.need_convert != 0;
            if (g_plan.mode == KIN_PLAN_REINSTALL) g_ack_os = true;   // the test driver agrees to a reinstall
            if ((int32_t)(now - g_page_t0) >= 1500) activate(C_PRIMARY);
            break;
        case P_HELLO: case P_REGION: case P_TZ: case P_KEYS: case P_NET: case P_LOOK: case P_EASE:
            if ((int32_t)(now - g_page_t0) >= 1500) activate(C_PRIMARY);
            break;
        case P_NAME:
            if ((int32_t)(now - g_page_t0) >= 1500 && pc_ok()) activate(C_PRIMARY);
            break;
        case P_ACCOUNT:
            // kurono.setup.account=test: a fixed test account, typed in
            if (!g_acct_auto_filled) {
                g_acct_auto_filled = true;
                const char* nm = "Test User";
                for (const char* p = nm; *p; p++) { g_focus = C_F_NAME; field_key(*p); }
                const char* pw = "kurono-test";
                g_focus = C_F_PW; for (const char* p = pw; *p; p++) field_key(*p);
                g_focus = C_F_PW2; for (const char* p = pw; *p; p++) field_key(*p);
                g_avatar = 4;
                g_focus = C_PRIMARY;
            } else if ((int32_t)(now - g_page_t0) >= 2500 && g_ctl[C_PRIMARY].used) {
                activate(C_PRIMARY);
            }
            break;
        default: break;
        }
    }
    g_last_ms = now;
}

bool usable() {
    return !g_classic && Graphics::GetBpp() == 32 && Graphics::GetBuffer() && FontTTF::Loaded() &&
           Graphics::GetWidth() >= 640 && Graphics::GetHeight() >= 480;
}

// [setupfps]: what a frame costs, every 10 s
uint64_t g_cen_sec_ns = 0;   // the other outputs' frames this frame (native mode)
struct Census {
    uint32_t t0, frames;
    uint64_t sum_us, max_us;
    uint64_t sec_us[4];      // background, view, panel, page
    uint64_t out2_us;        // the other outputs' frames (native mode)
    uint32_t hist[80];       // 0.5 ms buckets
};
Census g_cen;
void census_frame(uint64_t total_ns, const uint64_t* sec_ns, bool thr) {
    uint32_t now = g_now;
    if (!g_cen.t0) g_cen.t0 = now;
    uint64_t us = total_ns / 1000u;
    g_cen.frames++;
    g_cen.sum_us += us;
    g_cen.out2_us += g_cen_sec_ns / 1000u; g_cen_sec_ns = 0;
    if (us > g_cen.max_us) g_cen.max_us = us;
    for (int i = 0; i < 4; i++) g_cen.sec_us[i] += sec_ns[i] / 1000u;
    uint32_t b = (uint32_t)(us / 500u);
    g_cen.hist[b > 79 ? 79 : b]++;
    if ((uint32_t)(now - g_cen.t0) < 10000u) return;
    uint32_t n = g_cen.frames ? g_cen.frames : 1;
    uint32_t want = n - n / 20, acc = 0, p95 = 0;
    for (int i = 0; i < 80; i++) { acc += g_cen.hist[i]; if (acc >= want) { p95 = (uint32_t)i * 500u + 500u; break; } }
    auto ms = [](uint64_t v) {
        char b2[24]; utoa(v / 1000u, b2); SerialLogger::Log(b2); SerialLogger::Log(".");
        char d[4] = { (char)('0' + (v / 100u) % 10u), 0 }; SerialLogger::Log(d);
    };
    SerialLogger::Log("[setupfps] page="); SerialLogger::Log(kPageName[g_page]);
    SerialLogger::Log(" "); SerialLogger::LogDec(TW); SerialLogger::Log("x"); SerialLogger::LogDec(TH);
    SerialLogger::Log(" frames="); SerialLogger::LogDec((int)g_cen.frames);
    SerialLogger::Log(" in "); SerialLogger::LogDec((int)(now - g_cen.t0));
    SerialLogger::Log("ms avg="); ms(g_cen.sum_us / n);
    SerialLogger::Log(" p95="); ms(p95);
    SerialLogger::Log(" max="); ms(g_cen.max_us);
    SerialLogger::Log(" bg="); ms(g_cen.sec_us[0] / n);
    SerialLogger::Log(" view="); ms(g_cen.sec_us[1] / n);
    SerialLogger::Log(" glass="); ms(g_cen.sec_us[2] / n);
    SerialLogger::Log(" page="); ms(g_cen.sec_us[3] / n);
    SerialLogger::Log(" outs="); ms(g_cen.out2_us / n);
    SerialLogger::Log(thr ? " 30fps" : " 60fps");
    SerialLogger::Log("\r\n");
    memset(&g_cen, 0, sizeof(g_cen));
    g_cen.t0 = now;
}

}  // namespace

namespace SetupScreen {

void SetClassic(bool on) { g_classic = on; SetupScreenV1::SetClassic(on); }
void SetMirror(int mode) { g_mirror = mode; }
bool Classic() { return g_classic; }
void SetVideoOverride(const char* src) { scpy(g_override, src ? src : "", sizeof(g_override)); SetupScreenV1::SetVideoOverride(src); }
void SetAuto(bool on) { g_auto = on; SetupScreenV1::SetAuto(on); }
void SetHoldPage(const char* name) {
    g_hold_page = -1;
    for (int i = 0; name && name[0] && i < (int)(sizeof(kPageName) / sizeof(kPageName[0])); i++)
        if (seq(kPageName[i], name)) { g_hold_page = i; break; }
}
void SetFullRate(bool on) { g_fullrate = on; SetupScreenV1::SetFullRate(on); }
void SetRenderKls(bool on) { g_render_kls = on; SetupScreenV1::SetRenderKls(on); }
void SetAutoLinux(const char* lx) { scpy(g_auto_lx, lx ? lx : "none", sizeof(g_auto_lx)); SetupScreenV1::SetAutoLinux(lx); }
void SetAutoReinstall(bool on) { g_auto_reinst = on; }
void SetAutoGptFix(bool on) { g_auto_gptfix = on; }
void SetAutoLinuxDisk(const char* v) {
    g_auto_lxd = (v && v[0] == 'p') ? 1 : 0;
    const char* c = v;
    while (c && *c && *c != ':') c++;
    if (c && *c == ':') {
        uint32_t gb = 0;
        for (c++; *c >= '0' && *c <= '9'; c++) gb = gb * 10 + (uint32_t)(*c - '0');
        if (gb >= 4 && gb <= 65536) g_auto_lxp_gb = gb;
    }
}
void SetLinuxPartAllowed(bool on) { g_lxp_allowed = on; }
void SetAutoBoot(const char* v) {
    // only for kurono.installer.auto=1; a person still picks it on the layout page
    bool shared = v && seq(v, "shared"), own = v && seq(v, "own");
    if (!shared && !own) { g_auto_boot[0] = 0; return; }
    scpy(g_auto_boot, shared ? "shared" : "own", sizeof(g_auto_boot));
}
void SetLookV1(bool on) { g_v1 = on; }
void SetAccountMode(int mode) { g_acct_mode = mode; }

void RegisterClips() {
    if (g_v1) { SetupScreenV1::RegisterClips(); return; }
    set_clip(0, "/system/share/setup/girl-2560x1600.kvid", 2560, 1600, _binary_setup_g2560x1600_kvd_start, _binary_setup_g2560x1600_kvd_end);
    set_clip(1, "/system/share/setup/bridge-2560x1600.kvid", 2560, 1600, _binary_setup_b2560x1600_kvd_start, _binary_setup_b2560x1600_kvd_end);
    int n = 0;
    uint64_t total = 0;
    for (int i = 0; i < 2; i++) {
        if (!g_clips[i].s) continue;
        if (!n) KVFS::Mkdirs("/system/share/setup");
        uint64_t sz = (uint64_t)(g_clips[i].e - g_clips[i].s);
        if (sz > 0xFFFFFFFFull) continue;
        KVFS::WriteFileStatic(g_clips[i].path, g_clips[i].s, (uint32_t)sz);
        total += sz;
        n++;
    }
    if (!n) return;
    SerialLogger::Log("[setup] clips: ");
    SerialLogger::LogDec(n);
    SerialLogger::Log(" linked, mb=");
    SerialLogger::LogDec((int)(total >> 20));
    SerialLogger::Log(g_clips[1].s ? " (grass, bridge)\r\n" : " (grass)\r\n");
}

bool Open() {
    if (g_v1) return SetupScreenV1::Open();
    if (g_active) return true;
    if (!usable()) {
        SerialLogger::Log(g_classic ? "[setup] classic mode: the kui installer\r\n"
                                    : "[setup] cannot draw here (not 32 bpp / no font): the kui installer\r\n");
        return false;
    }
    load_facts();
    g_rng ^= (uint32_t)Timer::GetRealMs64() * 2654435761u;
    if (g_nfacts) shuffle_facts(-1);
    memset(g_ctl, 0, sizeof(g_ctl));
    memset(&g_list, 0, sizeof(g_list));
    memset(&g_plan, 0, sizeof(g_plan));
    memset(&g_st, 0, sizeof(g_st));
    g_list_ok = false; g_plan_ok = false; g_started = false; g_done_seen = false;
    // the linux page: shown when downloads are on and no job of an earlier open
    // still runs; the plan forgets an earlier linux choice
    g_lx_page = LinuxGet::Enabled() && !LinuxGet::Busy();
    g_lxd = 0; g_lxp_gb = 32; g_plan_quiet = false;
    g_gap_start = 0; g_ksz_mb = 0; g_choice_disk = -1; apply_part_choice();
    g_dsz_mb = 0; InstallerDisk::SetDataSize(0);
    g_lx = 0; g_lx_touched = false; g_fw_on = true; g_fw_ready = false; g_fw_n = 0; g_fw_line[0] = 0;
    __atomic_store_n(&g_gfx_on, false, __ATOMIC_RELEASE); g_gfx_touched = false;
    g_dl = 0; g_dl_note[0] = 0; g_dl_ok = false; g_pct2 = 0.0f; g_pct2_v = 0.0f; g_net_t = 0;
    g_lx_seen = __atomic_load_n(&g_lx_seq, __ATOMIC_ACQUIRE);
    InstallerDisk::SetGuestImage(nullptr, nullptr, 0);
    InstallerDisk::SetSetupFile(false, false);
    // the hand-off to the first boot: a headless auto run keeps the old flow
    // (downloads here, no first-boot setup, autologin) unless
    // kurono.setup.firstboot=test
    g_acct_on = g_acct_mode == 2 || (g_acct_mode == 1 && !g_auto);
    g_handoff = false;
    g_acct = ACCT_OFF;
    memset(g_f, 0, sizeof(g_f));
    g_f[0].cap = 47; g_f[1].cap = 31; g_f[2].cap = 63; g_f[3].cap = 63; g_f[4].cap = 31; g_f[5].cap = 63; g_f[6].cap = 23;   // the pc name fits the kls config
    g_user_edited = false; g_avatar = 0; g_acct_tried = false; g_acct_user[0] = 0; g_acct_auto_filled = false;
    WMMotion::SpringSet(g_av_x, 0.0f);
    g_acreate_seen = __atomic_load_n(&g_acreate_seq, __ATOMIC_ACQUIRE);
    g_firstboot = g_firstboot_req;
    g_fb_clip[0][0] = g_fb_clip[1][0] = 0;
    if (g_firstboot) {
        // what the installer handed over (SETUP.CFG, LXSETUP.CFG) and the
        // clips it copied; the job starts now, the questions come meanwhile
        g_lx_page = false;
        fb_opts_init();
        g_fb_fw = SetupState::WantsFirmware();
        int lst = -1;
        int d = LinuxGet::RecordedDistro(&lst);
        g_fb_distro = (d >= 0 && lst == 0) ? d : -1;
        g_region = 0; g_tz = tz_index_for(kRegionDefs[0].tz); g_kbl = kbd_index_for(UIConfig::Str("kbd.layout", "us"));
        g_tz_zone = tz_zone_for_minutes(kRegionDefs[0].tz);
        g_tz_manual = false; g_f[6].len = 0; g_f[6].buf[0] = 0; tz_hits_refresh();
        scpy(g_tz_name, kTz[g_tz].id, sizeof(g_tz_name));
        scpy(g_f[4].buf, "kurono", sizeof(g_f[4].buf)); g_f[4].len = sl(g_f[4].buf);
        scpy(g_pc_name, g_f[4].buf, sizeof(g_pc_name));
        uint64_t sz = 0;
        if (DiskLog::Ready() && DiskLog::StatRootFile("SETUPG  KVD", &sz) == 0 && sz) scpy(g_fb_clip[0], "kurono:SETUPG.KVD", sizeof(g_fb_clip[0]));
        if (DiskLog::Ready() && DiskLog::StatRootFile("SETUPB  KVD", &sz) == 0 && sz) scpy(g_fb_clip[1], "kurono:SETUPB.KVD", sizeof(g_fb_clip[1]));
        g_fb_apply_fn = fb_apply;
        SerialLogger::Log("[firstboot] open: linux=");
        SerialLogger::Log(g_fb_distro < 0 ? "none" : (g_fb_distro == VMHost::DISTRO_DEBIAN ? "debian" : "alpine"));
        SerialLogger::Log(g_fb_fw ? " drivers=yes clips=" : " drivers=no clips=");
        SerialLogger::Log(g_fb_clip[0][0] ? "yes\r\n" : "no\r\n");
        fb_start();
    }
    g_err[0] = 0; g_sel = 0; g_pct = 0.0f; g_pct_v = 0.0f;
    g_fact_cur = -1; g_fact_next = 0;
    g_pan_init = false; g_steps_a = 0.0f; g_bar_a = g_prog_a = g_scrim_a = 0.0f;
    g_ly.live = false; g_cap_pending = false;
    g_first_pic_t = 0;
    g_intro = false;
    g_scene_want = g_scene_cur = 0; g_scene_mix = 0.0f;
    memset(&g_cen, 0, sizeof(g_cen));
    uint32_t now = Timer::GetRealMs();
    g_open_t0 = now;
    g_last_ms = now;
    g_now = now;
    g_auto_t = now + 2500;
    g_auto_step = 0;
    // the grass clip, played by the live wallpaper path. the user's own live
    // wallpaper (if any) comes back when the setup closes.
    // this kernel carries no clip of its own: the stick has it as a file
    uint64_t csz = 0;
    if (g_live_welcome && DiskLog::Ready() && DiskLog::StatRootFile("SETUPG  KVD", &csz) == 0 && csz)
        scpy(g_fb_clip[0], "kurono:SETUPG.KVD", sizeof(g_fb_clip[0]));
    const char* clip = clip_path(0);
    if (clip && LiveWP::Enabled()) {
        scpy(g_prev_src, LiveWP::Source(0), sizeof(g_prev_src));
        LiveWP::SetForceRun(true);
        LiveWP::SetSessionXfadeMs(1100);    // grass <-> bridge: a slow dissolve
        LiveWP::SetSessionSource(0, clip);
        g_video_on = true;
        SerialLogger::Log("[setup] video: ");
        SerialLogger::Log(clip);
        SerialLogger::Log("\r\n");
    } else {
        SerialLogger::Log(clip ? "[setup] video off (kurono.wallpaper.anim=0): the gradient\r\n"
                               : "[setup] no setup clip in this kernel: the gradient\r\n");
    }
    if (!g_firstboot) request_list();
    // several screens: the same picture on each, scaled to its own size (the layout the machine
    // guessed is not used while the setup is up). The compositor applies it at the top of its
    // next frame; with one screen it does nothing.
    if (g_mirror) Graphics::RequestOutputOp(8, g_mirror, 0);
    g_active = true;
    g_page = g_firstboot ? P_HELLO : P_WELCOME;
    go(g_page);
    g_cap_pending = false;
    SerialLogger::Log("[setup] open\r\n");
    return true;
}

void OpenAtBoot() {
    if (g_v1) { SetupScreenV1::OpenAtBoot(); return; }
    g_open_at_boot = true;
}

bool CanOpen() { return usable(); }

void OpenLiveWelcome() {
    g_live_welcome = true;
    g_open_at_boot = true;
}

void SkipWelcome() { g_skip_welcome = true; }
void SetBesideLive() { g_from_live = true; }

void OpenFirstBoot() {
    g_v1 = false;   // the first boot has one look
    g_firstboot_req = true;
    g_open_at_boot = true;
}

bool Active() {
    if (g_v1) return SetupScreenV1::Active();
    if (__atomic_exchange_n(&g_open_at_boot, false, __ATOMIC_ACQ_REL)) {
        if (!Open()) KuiKernel::SetTestOpen("installer");   // the kui installer, as before
    }
    return g_active;
}

bool IsOpen() { return g_v1 ? SetupScreenV1::IsOpen() : g_active; }

// while the job runs the scene is drawn at half rate
uint32_t g_last_render = 0;
bool g_throttle = false;
bool installing() {
    return (((g_started || g_start_pending) && !g_done_seen) || g_dl == 2) ||
           (g_firstboot && g_page == P_FINISH && g_fb_phase < 4);   // the first boot's job comes first
}

bool WantsFrame() {
    if (g_v1) return SetupScreenV1::WantsFrame();
    if (!Active()) return false;
    if (!g_throttle) return true;
    // while the job runs the clip's own 30 fps timeline asks for the frames
    // (LiveWP::FrameBegin); this is only the backstop for the bar and the
    // facts, and for the gradient when there is no clip
    return (int32_t)(Timer::GetRealMs() - g_last_render) >= (g_video_on && g_first_pic_t ? 45 : 32);
}

// the frame in two halves: Prepare under kls (the live wallpaper ring, the
// worker's answers, the job status), Render without it (only drawing).
const uint32_t* g_pic = nullptr;
int g_pic_w = 0, g_pic_h = 0;
bool g_prepared = false;
uint32_t g_frame_dt_ms = 16;

void Prepare() {
    if (g_v1) { SetupScreenV1::Prepare(); return; }
    if (!g_active) return;
    TW = Graphics::GetWidth();
    TH = Graphics::GetHeight();
    uint32_t now = Timer::GetRealMs();
    // the install keeps priority: half the frames and half the clip while the
    // job runs. kurono.setup.fullrate=1 keeps 60.
    bool thr = installing() && !g_fullrate;
    if (thr != g_throttle) {
        g_throttle = thr;
        if (g_video_on) LiveWP::SetSessionFpsCap(thr ? 30 : 0);
        SerialLogger::Log(thr ? "[setup] install running: 30 fps\r\n" : "[setup] back to full rate\r\n");
    }
    tick(now);
    // the scene for this page: the bridge under the account step. the ring
    // swaps the clip and its own crossfade holds the last picture until the
    // new one is there, then dissolves
    g_scene_want = g_page == P_ACCOUNT ? 1 : 0;
    if (g_video_on && g_scene_want != g_scene_cur) {
        g_scene_cur = g_scene_want;
        const char* clip = clip_path(g_scene_want);
        if (!clip) clip = clip_path(0);
        if (clip && !seq(clip, LiveWP::Source(0))) {
            LiveWP::SetSessionSource(0, clip);
            SerialLogger::Log("[setup] scene: ");
            SerialLogger::Log(clip);
            SerialLogger::Log("\r\n");
        }
    }
    LiveWP::FrameBegin();
    // the picture stays pinned until the next FrameBegin, which only this
    // thread calls: safe to blit after kls is let go
    g_pic_w = g_pic_h = 0;
    g_pic = g_video_on ? LiveWP::Picture(0, &g_pic_w, &g_pic_h, nullptr) : nullptr;
    if (g_video_on && LiveWP::Fading()) {
        int fw = g_pic ? g_pic_w : TW, fh = g_pic ? g_pic_h : TH;
        const void* id = nullptr;
        const uint32_t* f = LiveWP::FadeCompose(g_pic, fw, fh, &id);
        if (f) { g_pic = f; g_pic_w = fw; g_pic_h = fh; }
    }
    if (g_pic && g_pic_w > 0 && g_pic_h > 0 && !g_first_pic_t) {
        g_first_pic_t = now;
        SerialLogger::Log("[setup] first video frame after ");
        SerialLogger::LogDec((int)(now - g_open_t0));
        SerialLogger::Log(" ms\r\n");
    }
    g_prepared = true;
}

bool DrawsWithoutKls() {
    if (g_v1) return SetupScreenV1::DrawsWithoutKls();
    return g_active && g_prepared && !g_render_kls;
}

// a secondary output's frame (native mode) only draws: no spring or fade moves in it, so every output
// shows the same state at the same moment
bool g_sec = false;
Panel g_sec_panel;
void step(WMMotion::Spring1& s, float target, float resp, float damp, float dt) { if (g_sec) return; s.t = target; WMMotion::SpringStep(s, resp, damp, dt); }
float approach(float v, float target, float rate, float dt) {
    if (g_sec) return v;
    v += (target - v) * (1.0f - fexp_neg(dt * rate));
    if (v - target < 0.002f && target - v < 0.002f) v = target;
    return v;
}

struct FrameT { uint64_t a, b, c, d, e; };

// one frame of the scene and the panel into T (TW x TH, scale S): the primary's, or in native mode a
// secondary output's
void draw_frame(uint32_t now, float dt, float t_s, bool on_panel, FrameT& ft) {
    // the scene
    ft.a = FramePacer::NowNs();
    if (g_pic && g_pic_w > 0 && g_pic_h > 0) {
        int fade = iround(255.0f * ease_io((float)(now - g_first_pic_t) / 1100.0f));
        draw_background(g_pic, g_pic_w, g_pic_h, fade, g_scrim_a);
    } else {
        draw_background(nullptr, 0, 0, 255, g_scrim_a);
    }
    ft.b = FramePacer::NowNs();

    for (int i = 0; i < C_N; i++) g_ctl[i].used = false;
    // the install view (under the panel: the account step shows it too)
    draw_view();
    ft.c = FramePacer::NowNs();

    // the panel
    ft.d = ft.c; ft.e = ft.c;
    step(g_pan_vis, on_panel ? 1.0f : 0.0f, on_panel ? 0.55f : 0.62f, on_panel ? 0.74f : 1.0f, dt);
    if (g_pan_vis.x < 0.0f) { g_pan_vis.x = 0.0f; g_pan_vis.v = 0.0f; }
    float vis = g_pan_vis.x;
    // before the intro the page is laid out unseen, so the glass knows its height
    if (vis > 0.003f || g_cap_pending || !g_intro) {
        int pw = panel_w(), pad = sc(44.0f);
        float want_h = (float)(g_content_h + 2 * pad);
        if (want_h > TH - sc(56.0f)) want_h = (float)(TH - sc(56.0f));
        if (!on_panel && g_intro) want_h = g_pan_h.x;   // the install page: the glass keeps its size as it goes
        if (!g_sec && (!g_pan_init || g_pan_h.x < 1.0f)) {
            WMMotion::SpringSet(g_pan_h, want_h);
            WMMotion::SpringSet(g_pan_y, panel_top_for(want_h));
            WMMotion::SpringSet(g_par_x, 0.0f);
            WMMotion::SpringSet(g_par_y, 0.0f);
            g_pan_init = true;
        }
        step(g_pan_h, want_h, 0.42f, 1.0f, dt);
        step(g_pan_y, (on_panel || !g_intro) ? panel_top_for(want_h) : g_pan_y.t, 0.42f, 1.0f, dt);
        Panel p;
        p.w = pw; p.pad = pad;
        p.x = panel_x() + iround(g_par_x.x);
        p.h = iround(g_pan_h.x);
        p.y = iround(g_pan_y.x + g_par_y.x);
        // appearing / leaving: the glass grows from 94% and rises a little
        float z = 0.93f + 0.07f * vis;
        int gw = iround(p.w * z), gh = iround(p.h * z);
        int gx = p.x + (p.w - gw) / 2, gy = p.y + (p.h - gh) / 2 + iround((1.0f - clamp01(vis)) * 28.0f * S);
        // coming in it is there at once and grows; going, it fades from the
        // first frame together with its page
        float ga = on_panel ? clamp01(vis * 1.5f) : smooth(0.0f, 1.0f, vis);
        int galpha = iround(255.0f * ga);
        glass_panel(gx, gy, gw, gh, sc(26.0f), t_s, galpha);
        ft.d = FramePacer::NowNs();
        g_content_a = !g_intro ? 0.0f : (on_panel ? clamp01(vis * 1.3f) : 1.0f);   // a leaving page has its own fade
        if (g_cap_pending && !g_sec) {
            g_cap_pending = false;
            capture_old(g_last_panel);
            g_ly.t0 = now;
            g_ly.dir = g_dir;
        }
        if (g_steps_a > 0.004f) {
            g_alpha = iround(255.0f * g_steps_a * g_content_a);
            g_ox = g_oy = 0;
            draw_steps(p.x + p.pad, p.y + p.pad);
            g_alpha = 255;
        }
        draw_exit(p);
        g_stag_i = 0;
        int ch = draw_page(g_page, p, page_top(g_page, p));
        g_alpha = 255; g_ox = g_oy = 0;
        if (!g_sec) {
            if (on_panel || !g_intro) g_content_h = ch + (has_steps(g_page) ? sc(30.0f) : 0);
            g_last_panel = p;
        } else g_sec_panel = p;
        ft.e = FramePacer::NowNs();
    }

}


// native mode: every other output draws the same setup at its own size
// one frame per output per pass: the video picture was decoded once (g_pic) and each output scales
// it to fill its own pixels; the panel, text and glow are laid out for that output's size. The
// state (page, springs, fades, control hover) is the primary's and is read, never moved. The pointer
// is shared in page coordinates: the same spot on the glass on every output.
void secondary_frames(uint32_t now, float dt, float t_s, bool on_panel) {
    if (Outputs::SetupMirror() != 2) return;
    for (int oi = 1; oi < Outputs::Total() && oi < OUTPUT_MAX; oi++) {
        const Output* o = Outputs::Get(oi);
        if (!o || !o->present || !o->connected || !o->mirror || !o->native || !o->fb) continue;
        int w = o->pw, h = o->ph;
        if (w < 320 || h < 240) continue;
        SecOut& so = g_so[oi];
        size_t need = (size_t)w * (size_t)h;
        if (need > so.cap) {
            if (so.px) PMM::FreeBytes(so.px, so.cap * 4);
            so.px = (uint32_t*)PMM::AllocBytes(need * 4);
            so.cap = so.px ? need : 0;
        }
        if (!so.px) continue;
        // what the primary's frame left, to put back
        uint32_t* sT = T; int sTP = TP, sTW = TW, sTH = TH; float sS = S;
        int sch = g_content_h; Panel slp = g_last_panel;
        WMMotion::Spring1 sh = g_pan_h, sy = g_pan_y, spx = g_par_x, spy = g_par_y;
        float topA = panel_top_for(g_pan_h.x);
        static CtlRect saved[C_N];
        memcpy(saved, g_ctl, sizeof(g_ctl));
        // this output's frame
        T = so.px; TP = TW = w; TH = h;
        float sx = TW / 1920.0f, sy2 = TH / 1080.0f;
        S = sx < sy2 ? sx : sy2;
        if (S < 0.72f) S = 0.72f;
        if (S > 2.4f) S = 2.4f;
        float kk = S / sS;
        float topB = panel_top_for(sh.x * kk);
        g_pan_h.x = sh.x * kk;
        g_pan_y.x = topB + (sy.x - topA) * kk;
        g_par_x.x = spx.x * kk; g_par_y.x = spy.x * kk;
        glow_swap(so.gs);
        g_sec = true;
        FrameT ft;
        draw_frame(now, dt, t_s, on_panel, ft);
        g_sec = false;
        // the shared pointer: the primary's spot on the glass, in page units, on this glass
        {
            int mx, my;
            Mouse::GetPosition(mx, my);
            float u = (mx - slp.x) / sS, v = (my - slp.y) / sS;
            int ax = g_sec_panel.x + iround(u * S), ay = g_sec_panel.y + iround(v * S);
            if (ax < 0) ax = 0;
            if (ay < 0) ay = 0;
            if (ax > w - 1) ax = w - 1;
            if (ay > h - 1) ay = h - 1;
            draw_arrow(so.px, w, w, h, ax, ay);
        }
        glow_swap(so.gs);
        Graphics::PresentOutputBuffer(oi, so.px, w, h);
        // put the primary's frame state back
        T = sT; TP = sTP; TW = sTW; TH = sTH; S = sS;
        g_content_h = sch; g_last_panel = slp;
        g_pan_h = sh; g_pan_y = sy; g_par_x = spx; g_par_y = spy;
        memcpy(g_ctl, saved, sizeof(g_ctl));
    }
}

void Render(bool may_prepare) {
    if (g_v1) { SetupScreenV1::Render(may_prepare); return; }
    if (!g_active) return;
    // the kls-free path never prepares here: FrameBegin needs kls. if another
    // pump took this frame's preparation, its picture is still the pinned one
    if (!g_prepared && may_prepare) Prepare();
    g_prepared = false;
    uint64_t t_start = FramePacer::NowNs();
    uint32_t now = Timer::GetRealMs();
    g_now = now;
    g_frame_dt_ms = g_last_render ? now - g_last_render : 16;
    if (g_frame_dt_ms > 100) g_frame_dt_ms = 100;
    g_last_render = now;
    T = (uint32_t*)Graphics::GetBuffer();
    TP = (int)(Graphics::GetPitch() / 4);
    TW = Graphics::GetWidth();
    TH = Graphics::GetHeight();
    if (!T || TW <= 0 || TH <= 0 || Graphics::GetBpp() != 32) return;
    float sx = TW / 1920.0f, sy = TH / 1080.0f;
    S = sx < sy ? sx : sy;
    if (S < 0.72f) S = 0.72f;   // type stays readable on small screens, and 1280x800 fits the layout page
    if (S > 2.4f) S = 2.4f;
    float dt = (float)g_frame_dt_ms / 1000.0f;
    float t_s = (float)(now - g_open_t0) / 1000.0f;
    g_alpha = 255; g_ox = g_oy = 0;

    // the intro: the boot film covers the first second or two, so the glass
    // waits for the clip's first picture (or 2.5 s without one) and then rises
    // in with its items
    if (!g_intro) {
        // the boot film's reveal dissolves over the first frames: the glass
        // waits for it too, so its rise is seen (8 s at most)
        bool pic_in = g_first_pic_t && (int32_t)(now - g_first_pic_t) >= 250;
        bool film = BootAnim::Active() && (int32_t)(now - g_open_t0) < 8000;
        if (!film && (pic_in || !g_video_on || (int32_t)(now - g_open_t0) >= 2500)) {
            g_intro = true;
            if (g_page == P_WELCOME) g_page_t0 = now;
        }
    }
    // what follows the page
    bool on_panel = g_page != P_PROGRESS && g_intro;
    bool acct_bar = g_page == P_ACCOUNT && !g_firstboot;   // the install bar under the installer's account step only
    g_bar_a = approach(g_bar_a, (g_page == P_PROGRESS || acct_bar) ? 1.0f : 0.0f, 6.0f, dt);
    g_prog_a = approach(g_prog_a, g_page == P_PROGRESS ? 1.0f : 0.0f, 5.0f, dt);
    g_scrim_a = approach(g_scrim_a, g_page == P_PROGRESS ? 1.0f : (acct_bar ? 0.55f : 0.0f), 4.0f, dt);
    g_steps_a = approach(g_steps_a, has_steps(g_page) ? 1.0f : 0.0f, 9.0f, dt);
    g_scene_mix = approach(g_scene_mix, g_page == P_ACCOUNT ? 1.0f : 0.0f, 2.2f, dt);
    if (has_steps(g_page)) {
        if (!g_pan_init) WMMotion::SpringSet(g_step_pos, (float)step_of(g_page));
        step(g_step_pos, (float)step_of(g_page), 0.45f, 0.78f, dt);
    }
    step(g_av_x, (float)g_avatar, 0.32f, 0.72f, dt);
    // the parallax: the glass leans a few pixels away from the mouse
    {
        int mx, my;
        Mouse::GetPosition(mx, my);
        float tx = -((float)mx / (float)TW - 0.5f) * 10.0f * S, ty = -((float)my / (float)TH - 0.5f) * 6.0f * S;
        step(g_par_x, tx, 1.1f, 1.0f, dt);
        step(g_par_y, ty, 1.1f, 1.0f, dt);
    }

    FrameT ft;
    draw_frame(now, dt, t_s, on_panel, ft);
    uint64_t t_a = ft.a, t_b = ft.b, t_c = ft.c, t_d = ft.d, t_e = ft.e;
    // the other outputs: every frame while the two together fit a 60 fps frame (about 14 ms); when
    // they do not (2560x1600 twice with the clip), every other frame, the screen keeps the last one.
    // while the install runs the loop is 30 fps and has the room.
    {
        uint64_t t_sec0 = FramePacer::NowNs();
        static uint64_t ema_p = 0, ema_s = 0;
        static uint32_t sec_n = 0;
        uint64_t prim_ns = t_sec0 - t_start;
        ema_p += ((int64_t)prim_ns - (int64_t)ema_p) / 16;
        bool heavy = !g_throttle && (ema_p + ema_s) > 14000000ull;
        if (!heavy || (sec_n++ & 1) == 0) {
            secondary_frames(now, dt, t_s, on_panel);
            uint64_t d = FramePacer::NowNs() - t_sec0;
            ema_s += ((int64_t)d - (int64_t)ema_s) / 16;
            g_cen_sec_ns += d;
        }
    }

    // the controls' springs
    for (int i = 0; i < C_N; i++) {
        CtlRect& c = g_ctl[i];
        bool field_ctl = i >= C_F_NAME && i <= C_F_WIFI;
        float th = (g_hover == i && c.enabled) ? 1.0f : 0.0f;
        float tp = (g_press == i && g_hover == i && c.enabled) ? 1.0f : 0.0f;
        float tf = (g_focus == i && (g_kbd || field_ctl)) ? 1.0f : 0.0f;
        if (c.fresh) {
            c.hov = th; c.prs = tp; c.foc = tf; c.sel = c.sel_t; c.sel_v = 0.0f;
            if (c.used) c.fresh = false;
            continue;
        }
        c.hov = approach(c.hov, th, 16.0f, dt);
        c.prs = approach(c.prs, tp, 30.0f, dt);
        c.foc = approach(c.foc, tf, 14.0f, dt);
        WMMotion::Spring1 s = { c.sel, c.sel_v, c.sel_t };
        WMMotion::SpringStep(s, 0.36f, 0.6f, dt);
        c.sel = s.x; c.sel_v = s.v;
    }
    Graphics::MarkFullScreenDirty();
    uint64_t t_end = FramePacer::NowNs();
    uint64_t sec[4] = { t_b - t_a, t_c - t_b, t_d - t_c, t_e - t_d };
    census_frame(t_end - t_start, sec, g_throttle);
}

void KeyEvent(int key) {
    int slot = key == KEY_UP ? 0 : key == KEY_DOWN ? 1 : key == KEY_LEFT ? 2 : key == KEY_RIGHT ? 3 : key == KEY_ESC ? 4 : -1;
    __atomic_store_n(&g_kq_live, true, __ATOMIC_RELEASE);
    if (slot >= 0 && __atomic_load_n(&g_kq[slot], __ATOMIC_ACQUIRE) < 8) __atomic_add_fetch(&g_kq[slot], 1, __ATOMIC_ACQ_REL);
}

void PumpInput() {
    if (g_v1) { SetupScreenV1::PumpInput(); return; }
    if (!g_active) return;
    InstallerService::Pump();   // the installer-job worker comes up from here (kls held)
    // the administrator prompt reads the keyboard itself: leave it every key
    if (KSA::ModalActive()) {
        g_hover = -1; g_press = -1;
        for (int i = 0; i < 5; i++) __atomic_store_n(&g_kq[i], 0, __ATOMIC_RELEASE);   // the prompt's arrows are not ours
        return;
    }
    // nothing is clickable before the glass is let in
    if (!g_intro) {
        while (Keyboard::HasChar()) Keyboard::GetChar();
        for (int i = 0; i < 5; i++) __atomic_store_n(&g_kq[i], 0, __ATOMIC_RELEASE);
        while (Mouse::HasEvent()) Mouse::GetEvent();
        g_hover = -1; g_press = -1;
        return;
    }
    int mx, my;
    Mouse::GetPosition(mx, my);
    static int s_lx = -1, s_ly = -1;
    if (mx != s_lx || my != s_ly) {
        if (s_lx >= 0 && g_kbd) g_kbd = false;
        s_lx = mx; s_ly = my;
    }
    // the install page takes input only for "finish later" while linux downloads
    bool busy = g_page == P_PROGRESS && g_dl != 2;
    int ph = g_hover;
    g_hover = busy ? -1 : hit(mx, my);
    if (ph != g_hover) Graphics::MarkUIDirty();
    bool any_evt = false;
    while (Mouse::HasEvent()) {
        Mouse::Event e = Mouse::GetEvent();
        if (e.type == 3) {
            if (g_page == P_GPTREPAIR && g_gr == 0 && e.dz) {
                int maxs = (int)g_gi.parts_n - gpt_rows(); if (maxs < 0) maxs = 0;
                g_gpt_scroll -= e.dz;
                if (g_gpt_scroll < 0) g_gpt_scroll = 0;
                if (g_gpt_scroll > maxs) g_gpt_scroll = maxs;
                Graphics::MarkUIDirty();
            }
            continue;
        }
        if (e.button != 0 || (e.type != 1 && e.type != 2)) continue;
        any_evt = true;
        if (busy) continue;
        if (e.type == 1) g_press = hit(e.x, e.y);
        else {
            int h = hit(e.x, e.y);
            if (g_press >= 0 && h == g_press) activate(h);
            g_press = -1;
        }
    }
    if (Mouse::LeftClicked() && !any_evt && !busy) {
        int h = hit(mx, my);
        if (h >= 0) activate(h);
    }
    if (!Mouse::IsLeftDown() && !any_evt) g_press = -1;

    // a text field has the keys while it has the focus and is on this page
    auto field_has_keys = [&]() { return g_focus >= C_F_NAME && g_focus <= C_F_TZ && g_ctl[g_focus].used; };
    bool in_field = field_has_keys();
    while (Keyboard::HasChar()) {
        char c = Keyboard::GetChar();
        if (busy) continue;
        if (c == '\t') {
            const KeyboardState& ks = Keyboard::GetState();
            if (in_field) g_f[g_focus - C_F_NAME].left = true;
            move_focus(ks.shift ? -1 : 1);
            in_field = field_has_keys();
        } else if (c == '\r' || c == '\n') {
            g_kbd = true;
            if (in_field) {
                g_f[g_focus - C_F_NAME].left = true;
                if (g_page == P_ACCOUNT) {
                    // enter walks the account's fields, then continues
                    if (g_focus < C_F_PW2) g_focus++;
                    else activate(C_PRIMARY);
                } else if (g_focus == C_F_WIFI) activate(C_ACK2);
                else activate(C_PRIMARY);
                in_field = field_has_keys();
            } else if (g_page == P_DISKS && g_focus >= C_DISK0 && g_focus < C_DISK0 + KIN_MAX_DISKS) activate(C_PRIMARY);
            else if (g_focus >= C_LIST0 && g_focus < C_LIST0 + 24 &&
                     (g_page == P_REGION || g_page == P_TZ || g_page == P_KEYS)) activate(C_PRIMARY);   // a list: enter continues
            else activate(g_focus);
        } else if (in_field) {
            field_key(c);
        } else if (c == ' ') {
            g_kbd = true;
            activate(g_focus);
        }
    }
    // each arrow and esc read once a frame (a latch is used up when read)
    bool k_up = key_hit(0, KEY_UP), k_dn = key_hit(1, KEY_DOWN), k_lf = key_hit(2, KEY_LEFT), k_rt = key_hit(3, KEY_RIGHT);
    bool k_esc = key_hit(4, KEY_ESC);
    if (g_page == P_RESTORE && g_rs == 0 && g_rs_n > 0 && (k_up || k_dn)) {
        int ns = g_rs_sel + (k_dn ? 1 : -1);
        if (ns >= 0 && ns < g_rs_n) g_rs_sel = ns;
    }
    // the first boot's lists: up and down move the choice
    if (g_page == P_TZ && (k_up || k_dn)) {
        if (g_tz_manual) {
            int ns = g_tz + (k_dn ? 1 : -1);
            if (ns < 0) ns = 0;
            if (ns >= kTzN) ns = kTzN - 1;
            if (ns != g_tz) g_tz = ns;
        } else if (g_tz_nhits > 0) {
            int ns = g_tz_sel + (k_dn ? 1 : -1);
            if (ns < 0) ns = 0;
            if (ns >= g_tz_nhits) ns = g_tz_nhits - 1;
            if (ns != g_tz_sel) {
                g_tz_sel = ns;
                g_tz_zone = g_tz_hits[ns];
                const char* zn = TimeManager::ZoneNameAt(g_tz_zone);
                TimeManager::SetZone(zn);
                scpy(g_tz_name, zn, sizeof(g_tz_name));
            }
        }
        g_kbd = true;
    }
    if ((g_page == P_REGION || g_page == P_KEYS) && (k_up || k_dn)) {
        int* cur = g_page == P_REGION ? &g_region : &g_kbl;
        int n = g_page == P_REGION ? kRegionN : KeyLayouts::kLayoutCount;
        int ns = *cur + (k_dn ? 1 : -1);
        if (ns < 0) ns = 0;
        if (ns >= n) ns = n - 1;
        if (ns != *cur) {
            // through activate, so the region's suggestions and the live keyboard follow
            int k = ns - g_opt_scroll;
            if (k < 0 || k >= 24 || !g_ctl[C_LIST0 + k].used) {
                if (g_page == P_REGION) {
                    g_region = ns; g_tz = tz_index_for(kRegionDefs[ns].tz);
                    g_tz_zone = tz_zone_for_minutes(kRegionDefs[ns].tz);
                    g_kbl = kbd_index_for(kRegionDefs[ns].kbd);
                    scpy(g_lang_name, kRegionDefs[ns].lang, sizeof(g_lang_name));
                } else { g_kbl = ns; UIConfig::Set("kbd.layout", KeyLayouts::kLayouts[ns].id, false); }
            } else activate(C_LIST0 + k);
        }
        g_kbd = true;
    }
    if (g_page == P_GPTREPAIR && g_gr == 0 && (k_up || k_dn)) {
        int maxs = (int)g_gi.parts_n - gpt_rows(); if (maxs < 0) maxs = 0;
        g_gpt_scroll += k_dn ? 1 : -1;
        if (g_gpt_scroll < 0) g_gpt_scroll = 0;
        if (g_gpt_scroll > maxs) g_gpt_scroll = maxs;
        g_kbd = true;
        Graphics::MarkUIDirty();
    }
    if (busy || g_page == P_PROGRESS) return;
    if (k_esc) {
        if (g_page == P_GPTREPAIR && g_gr != 1) go(P_DISKS);
        else if (g_page == P_DISKS) go(g_lx_page ? P_LINUX : P_WELCOME);
        else if (g_page == P_LINUX) go(P_WELCOME);
        else if (g_page == P_LAYOUT) go(P_DISKS);
        else if (g_page == P_CONFIRM) go(P_LAYOUT);
    }
    if (g_page == P_DISKS && g_list.count && (k_up || k_dn)) {
        int ns = g_sel + (k_dn ? 1 : -1);
        if (ns < 0) ns = 0;
        if (ns >= (int)g_list.count) ns = (int)g_list.count - 1;
        g_kbd = true;
        if (ns != g_sel) { g_sel = ns; g_plan_ok = false; g_gi_disk = -1; g_gi_ok = false; }
        g_focus = C_DISK0 + ns;
    }
    // the picture: left and right while its swatches have the focus
    if (g_page == P_ACCOUNT && g_focus >= C_AV0 && g_focus < C_AV0 + 8 &&
        (k_lf || k_rt)) {
        int na = g_avatar + (k_rt ? 1 : -1);
        if (na < 0) na = 0;
        if (na > 7) na = 7;
        g_avatar = na;
        g_focus = C_AV0 + na;
        g_kbd = true;
    }
}

}  // namespace SetupScreen

// end of file.
