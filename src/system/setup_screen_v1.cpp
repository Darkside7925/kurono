// setup_screen_v1.cpp keeps the old setup look behind kurono.setup.look=v1, byte
// for byte in behaviour, drawing straight into the 32 bpp back buffer.
#include "setup_screen.h"
#include "installer_service.h"
#include "installer_proto.h"
#include "installer_disk.h"
#include "linux_get.h"                 // the linux page and the downloads after the install
#include "../drivers/disklog.h"
#include "../fs/datafs.h"   // flush the data store (DataFs::SyncAll) before the setup restarts
#include "../virt/vm_host.h"
#include "../drivers/graphics.h"
#include "../drivers/mouse.h"
#include "../drivers/keyboard.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../fs/kvfs.h"
#include "../kernel/heap.h"
#include "../hal/hal.h"
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"
#include "../ui/font.h"
#include "../ui/live_wallpaper.h"
#include "../kui/kui_kernel.h"
#include "../linux/linux_syscall.h"   // LayerLock: the disk worker asks the service under kls

extern "C" void* memset(void* dst, int v, size_t n);
extern "C" void* memcpy(void* dst, const void* src, size_t n);
extern "C" unsigned char* tt_raster_face(int face, unsigned int codepoint, float pixel_height,
                                         int* w, int* h, int* xoff, int* yoff, int* xadvance_26_6);
extern "C" int tt_kern_face(int face, unsigned int c1, unsigned int c2, float pixel_height);
extern "C" int tt_ascent_face(int face, float pixel_height);
extern "C" void tt_free_bitmap(unsigned char* p);

// the clip only the installer kernel links (Makefile SETUP_KVID_OBJS). the
// daily kernel has none and draws the gradient. one 2560x1600 clip serves
// every screen: the ring's fill fit crops it to the screen's shape and scales
// it (a 4:3 crop is the 4:3 render's own framing, 16:9 loses 5% top and
// bottom). the three other shapes cost 155 MB of iso for no visible gain.
extern "C" {
extern const uint8_t _binary_setup_g2560x1600_kvd_start[] __attribute__((weak));
extern const uint8_t _binary_setup_g2560x1600_kvd_end[] __attribute__((weak));
}

// the facts: g_setup_facts is defined by setup_screen.cpp
extern "C" const char g_setup_facts[];
extern "C" const char g_setup_facts_end[];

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
    uint64_t v = b; const char* u = " B";
    if (b >= T) { v = b / T; u = " TB"; }
    else if (b >= G) { v = b / G; u = " GB"; }
    else if (b >= M) { v = b / M; u = " MB"; }
    else if (b >= K) { v = b / K; u = " KB"; }
    char n[24]; utoa(v, n);
    scpy(out, n, mx); scat(out, u, mx);
}
// a disk model without the padding identify leaves
void model_cpy(char* d, const char* s, int mx) {
    scpy(d, s, mx);
    int n = sl(d);
    while (n > 0 && (d[n - 1] == ' ' || d[n - 1] == '\t')) d[--n] = 0;
}

float clamp01(float t) { return t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t); }
float ease_out(float t) { t = clamp01(t); float u = 1.0f - t; return 1.0f - u * u * u; }
float ease_io(float t) { t = clamp01(t); return t < 0.5f ? 2.0f * t * t : 1.0f - (2.0f - 2.0f * t) * (2.0f - 2.0f * t) / 2.0f; }
int iround(float v) { return v < 0.0f ? (int)(v - 0.5f) : (int)(v + 0.5f); }
float fsqrt(float x) {
    if (x <= 0.0f) return 0.0f;
    float g = x > 1.0f ? x * 0.5f : 1.0f;
    for (int i = 0; i < 12; i++) g = 0.5f * (g + x / g);
    return g;
}
float fsin(float x) {
    const float PI = 3.14159265f, TAU = 6.28318531f;
    int k = (int)(x / TAU);
    x -= (float)k * TAU;
    if (x > PI) x -= TAU;
    if (x < -PI) x += TAU;
    if (x > PI / 2) x = PI - x;
    else if (x < -PI / 2) x = -PI - x;
    float x2 = x * x;
    return x * (1.0f - x2 / 6.0f * (1.0f - x2 / 20.0f * (1.0f - x2 / 42.0f)));
}
float fexp_neg(float x) {   // e^-x for x >= 0, plenty for falloffs
    if (x <= 0.0f) return 1.0f;
    if (x > 12.0f) return 0.0f;
    float t = 1.0f + x / 64.0f;
    for (int i = 0; i < 6; i++) t *= t;
    return 1.0f / t;
}

// palette: picked off the clip (sky, cloud, grass, her sweater)
const uint32_t INK   = 0x2B2838;   // deep violet grey, the text on panels
const uint32_t INK2  = 0x5A5470;
const uint32_t INK3  = 0x8C87A0;
const uint32_t ROSE  = 0xE2A0B3;   // her sweater: the kurono segment, selection
const uint32_t ROSE2 = 0xC9809A;
const uint32_t SAGE  = 0x9CBA93;   // the grass: the efi partition
const uint32_t LAV   = 0xA59FC2;   // the sky: other systems
const uint32_t MIST  = 0xC9C4D3;
const uint32_t WARN  = 0xB25E3E;   // terracotta, not neon
const uint32_t WARM  = 0xFFF5E8;   // the bar's light
const uint32_t NIGHT = 0x29233D;   // the halo under white text

// frame target
uint32_t* T = nullptr;
int TP = 0, TW = 0, TH = 0;
float S = 1.0f;          // layout scale, 1 = 1920x1080
int g_alpha = 255;       // the page fade, multiplies every draw

inline int sc(float v) { return iround(v * S); }
inline int A(int a) { int v = a * g_alpha / 255; return v < 0 ? 0 : (v > 255 ? 255 : v); }

inline void blend(uint32_t* d, uint32_t rgb, int a) {
    if (a <= 0) return;
    if (a >= 255) { *d = 0xFF000000u | rgb; return; }
    uint32_t dv = *d;
    uint32_t inv = 255u - (uint32_t)a;
    uint32_t rb = ((rgb & 0xFF00FFu) * (uint32_t)a + (dv & 0xFF00FFu) * inv + 0x800080u) >> 8;
    uint32_t g = ((rgb & 0x00FF00u) * (uint32_t)a + (dv & 0x00FF00u) * inv + 0x008000u) >> 8;
    *d = 0xFF000000u | (rb & 0xFF00FFu) | (g & 0x00FF00u);
}
uint32_t mix(uint32_t a, uint32_t b, int t) {   // t 0 = a, 255 = b
    uint32_t inv = 255u - (uint32_t)t;
    uint32_t rb = ((a & 0xFF00FFu) * inv + (b & 0xFF00FFu) * (uint32_t)t + 0x800080u) >> 8;
    uint32_t g = ((a & 0x00FF00u) * inv + (b & 0x00FF00u) * (uint32_t)t + 0x008000u) >> 8;
    return (rb & 0xFF00FFu) | (g & 0x00FF00u);
}

void fill(int x, int y, int w, int h, uint32_t rgb, int alpha) {
    int a = A(alpha);
    if (a <= 0) return;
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

// anti-aliased rounded rect; corners per pixel, the rest a flat span
void rrect(int x, int y, int w, int h, int r, uint32_t rgb, int alpha) {
    int a = A(alpha);
    if (a <= 0 || w <= 0 || h <= 0) return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    float hx = w * 0.5f, hy = h * 0.5f, cx = x + hx, cy = y + hy;
    int y0 = y < 0 ? 0 : y, y1 = y + h > TH ? TH : y + h;
    int x0c = x < 0 ? 0 : x, x1c = x + w > TW ? TW : x + w;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t* row = T + (size_t)yy * TP;
        bool band = yy < y + r || yy >= y + h - r;
        if (!band) { for (int xx = x0c; xx < x1c; xx++) blend(row + xx, rgb, a); continue; }
        for (int xx = x0c; xx < x1c; xx++) {
            if (xx >= x + r && xx < x + w - r) { blend(row + xx, rgb, a); continue; }
            float d = sdbox(xx + 0.5f - cx, yy + 0.5f - cy, hx, hy, (float)r);
            float cov = clamp01(0.5f - d);
            if (cov > 0.0f) blend(row + xx, rgb, iround(cov * a));
        }
    }
}

// a ring of width t along the inside of a rounded rect
void routline(int x, int y, int w, int h, int r, float t, uint32_t rgb, int alpha) {
    int a = A(alpha);
    if (a <= 0 || w <= 2 || h <= 2) return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    float hx = w * 0.5f, hy = h * 0.5f, cx = x + hx, cy = y + hy;
    int band = (int)t + 2;
    int y0 = y < 0 ? 0 : y, y1 = y + h > TH ? TH : y + h;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t* row = T + (size_t)yy * TP;
        bool edge_row = yy < y + r + band || yy >= y + h - r - band;
        for (int xx = (x < 0 ? 0 : x); xx < x + w && xx < TW; xx++) {
            if (!edge_row && xx >= x + band && xx < x + w - band) { xx = x + w - band - 1; continue; }
            float d = sdbox(xx + 0.5f - cx, yy + 0.5f - cy, hx, hy, (float)r);
            float cov = clamp01(0.5f - d) * clamp01(0.5f + d + t);
            if (cov > 0.0f) blend(row + xx, rgb, iround(cov * a));
        }
    }
}

void circle(float cx, float cy, float rad, uint32_t rgb, int alpha) {
    int a = A(alpha);
    if (a <= 0 || rad <= 0) return;
    int y0 = (int)(cy - rad - 1), y1 = (int)(cy + rad + 2), x0 = (int)(cx - rad - 1), x1 = (int)(cx + rad + 2);
    for (int yy = y0 < 0 ? 0 : y0; yy < y1 && yy < TH; yy++) {
        uint32_t* row = T + (size_t)yy * TP;
        for (int xx = x0 < 0 ? 0 : x0; xx < x1 && xx < TW; xx++) {
            float dx = xx + 0.5f - cx, dy = yy + 0.5f - cy;
            float cov = clamp01(rad - fsqrt(dx * dx + dy * dy) + 0.5f);
            if (cov > 0.0f) blend(row + xx, rgb, iround(cov * a));
        }
    }
}

// a soft shadow outside a rounded rect: falls off over `blur` px
void shadow(int x, int y, int w, int h, int r, int blur, int dy, uint32_t rgb, int alpha) {
    int a = A(alpha);
    if (a <= 0) return;
    float hx = w * 0.5f, hy = h * 0.5f, cx = x + hx, cy = y + hy + dy;
    int y0 = y + dy - blur, y1 = y + dy + h + blur, x0 = x - blur, x1 = x + w + blur;
    for (int yy = y0 < 0 ? 0 : y0; yy < y1 && yy < TH; yy++) {
        uint32_t* row = T + (size_t)yy * TP;
        for (int xx = x0 < 0 ? 0 : x0; xx < x1 && xx < TW; xx++) {
            float d = sdbox(xx + 0.5f - cx, yy + 0.5f - cy, hx, hy, (float)r);
            if (d < -2.0f) { if (xx > x + r && xx < x + w - r) xx = x + w - r - 1; continue; }
            float f = 1.0f - clamp01((d + 2.0f) / (float)blur);
            f = f * f;
            if (f > 0.0f) blend(row + xx, rgb, iround(f * a));
        }
    }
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
void glow_draw(GlowText& g, int x, int y, int alpha, uint32_t rgb = 0xFFFFFF) {
    if (!g.sharp) return;
    int gx = x - g.pad, gy = y - g.pad;
    mask_draw(g.wide, g.w, g.h, gx, gy, NIGHT, alpha * 50 / 100, 640);
    mask_draw(g.soft, g.w, g.h, gx, gy, rgb, alpha * 45 / 100, 420);
    mask_draw(g.sharp, g.w, g.h, gx, gy, rgb, alpha, 256);
}

// the background: the clip's picture or the soft gradient
uint32_t grad_at(int y) {
    // sky lavender -> cloud cream -> grass sage, the clip's own colours
    const uint32_t c0 = 0xDCD6EC, c1 = 0xF3E9E1, c2 = 0xE9E4D6, c3 = 0xBFD0B6;
    float t = TH > 1 ? (float)y / (float)(TH - 1) : 0.0f;
    if (t < 0.45f) return mix(c0, c1, iround(255.0f * ease_io(t / 0.45f)));
    if (t < 0.62f) return mix(c1, c2, iround(255.0f * ease_io((t - 0.45f) / 0.17f)));
    return mix(c2, c3, iround(255.0f * ease_io((t - 0.62f) / 0.38f)));
}

void draw_gradient() {
    for (int y = 0; y < TH; y++) {
        uint32_t c = 0xFF000000u | grad_at(y);
        uint32_t* r = T + (size_t)y * TP;
        for (int x = 0; x < TW; x++) r[x] = c;
    }
}

// the picture, crossfading in from the gradient for its first second
void draw_picture(const uint32_t* px, int pw, int ph, int fade) {
    for (int y = 0; y < TH; y++) {
        uint32_t* d = T + (size_t)y * TP;
        int sy = ph == TH ? y : (int)((int64_t)y * ph / TH);
        const uint32_t* s = px + (size_t)sy * pw;
        if (pw == TW && fade >= 255) { memcpy(d, s, (size_t)TW * 4); continue; }
        uint32_t g = grad_at(y);
        for (int x = 0; x < TW; x++) {
            uint32_t c = pw == TW ? s[x] : s[(int64_t)x * pw / TW];
            d[x] = 0xFF000000u | (fade >= 255 ? (c & 0xFFFFFFu) : mix(g, c & 0xFFFFFFu, fade));
        }
    }
}

// a vertical scrim toward the bottom: the bar and the facts sit in it
void scrim_bottom(float from, int alpha) {
    int a = A(alpha);
    if (a <= 0) return;
    int y0 = (int)(TH * from);
    for (int y = y0 < 0 ? 0 : y0; y < TH; y++) {
        float t = (float)(y - y0) / (float)(TH - y0);
        float f = t * t * (3.0f - 2.0f * t);
        int ay = iround(f * a);
        if (ay <= 0) continue;
        uint32_t* r = T + (size_t)y * TP;
        // ordered dither on the alpha: no bands in the slow ramp
        for (int x = 0; x < TW; x++) blend(r + x, NIGHT, ay + (((x ^ y) & 1) ? 1 : 0));
    }
}

// a wide soft oval of shade where the words sit, so white text holds on the
// bright grass without darkening the whole picture
void shade_oval(int cx, int cy, int rx, int ry, int alpha) {
    int a = A(alpha);
    if (a <= 0 || rx <= 0 || ry <= 0) return;
    for (int y = cy - ry; y < cy + ry; y++) {
        if (y < 0 || y >= TH) continue;
        float dy = (float)(y - cy) / (float)ry;
        uint32_t* r = T + (size_t)y * TP;
        for (int x = cx - rx; x < cx + rx; x++) {
            if (x < 0 || x >= TW) continue;
            float dx = (float)(x - cx) / (float)rx;
            float d = dx * dx + dy * dy;
            if (d >= 1.0f) continue;
            float f = 1.0f - d;
            f = f * f;
            blend(r + x, NIGHT, iround(f * a) + (((x ^ y) & 1) ? 1 : 0));
        }
    }
}

// frosted panel: the frame under it, shrunk, blurred, lightened
uint32_t* g_fz = nullptr;     // the small blurred copy
uint32_t* g_fzt = nullptr;
size_t g_fz_cap = 0;

void frost(int x, int y, int w, int h, int r, int alpha) {
    const int F = 8;
    int a = A(alpha);
    if (a <= 0 || w < 16 || h < 16) return;
    int sw = w / F + 3, sh = h / F + 3;
    size_t need = (size_t)sw * (size_t)sh;
    if (need > g_fz_cap) {
        if (g_fz) KernelHeap::Free(g_fz);
        if (g_fzt) KernelHeap::Free(g_fzt);
        g_fz = (uint32_t*)KernelHeap::Alloc(need * 4);
        g_fzt = (uint32_t*)KernelHeap::Alloc(need * 4 + 64 * 4);
        g_fz_cap = (g_fz && g_fzt) ? need : 0;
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
    // write back: bilinear from the small copy, lifted toward a warm white
    float hx = w * 0.5f, hy = h * 0.5f, cx = x + hx, cy = y + hy;
    const uint32_t lift = 0xFBF8F6;
    const int lift_a = 150;
    for (int yy = (y < 0 ? 0 : y); yy < y + h && yy < TH; yy++) {
        uint32_t* d = T + (size_t)yy * TP;
        // source y in small-copy units, 8.8 fixed
        int fyq = ((yy - by0) * 256) / F - 128;
        if (fyq < 0) fyq = 0;
        int j0 = fyq >> 8, fy = fyq & 255;
        if (j0 >= sh - 1) { j0 = sh - 2; fy = 255; }
        const uint32_t* r0 = g_fz + (size_t)j0 * sw;
        const uint32_t* r1 = r0 + sw;
        bool band = yy < y + r || yy >= y + h - r;
        for (int xx = (x < 0 ? 0 : x); xx < x + w && xx < TW; xx++) {
            int cov = 255;
            if (band && (xx < x + r || xx >= x + w - r)) {
                float dd = sdbox(xx + 0.5f - cx, yy + 0.5f - cy, hx, hy, (float)r);
                cov = iround(clamp01(0.5f - dd) * 255.0f);
                if (cov <= 0) continue;
            }
            int fxq = ((xx - bx0) * 256) / F - 128;
            if (fxq < 0) fxq = 0;
            int i0 = fxq >> 8, fx = fxq & 255;
            if (i0 >= sw - 1) { i0 = sw - 2; fx = 255; }
            uint32_t top = mix(r0[i0], r0[i0 + 1], fx), bot = mix(r1[i0], r1[i0 + 1], fx);
            uint32_t c = mix(mix(top, bot, fy), lift, lift_a);
            blend(d + xx, c, cov * a / 255);
        }
    }
    // a hairline of light along the top and a faint edge all round
    routline(x, y, w, h, r, 1.2f, 0xFFFFFF, 120);
    fill(x + r, y + 1, w - 2 * r, 1, 0xFFFFFF, 150);
}

// the clips
struct ClipInfo { const char* path; int w, h; const uint8_t* s; const uint8_t* e; };
ClipInfo g_clips[4];
int g_nclips = 0;
char g_override[128] = "";
bool g_classic = false;
bool g_auto = false;
bool g_fullrate = false;
bool g_render_kls = false;   // kurono.setup.kls=1: draw the frame under kls like the desktop
volatile bool g_active = false;
bool g_open_at_boot = false;

void add_clip(const char* path, int w, int h, const uint8_t* s, const uint8_t* e) {
    if (!s || !e || e <= s || g_nclips >= 4) return;
    g_clips[g_nclips++] = ClipInfo{ path, w, h, s, e };
}

// the clip for this screen: the closest aspect first, then the smallest one
// that covers the screen, else the biggest. fill crops the rest.
const char* pick_clip(int sw, int sh) {
    if (g_override[0]) return g_override;
    if (!g_nclips || sw <= 0 || sh <= 0) return nullptr;
    float sa = (float)sw / (float)sh;
    float best_d = 1e9f;
    for (int i = 0; i < g_nclips; i++) {
        float ca = (float)g_clips[i].w / (float)g_clips[i].h;
        float d = ca > sa ? ca / sa : sa / ca;
        if (d < best_d) best_d = d;
    }
    int pick = -1;
    for (int i = 0; i < g_nclips; i++) {
        float ca = (float)g_clips[i].w / (float)g_clips[i].h;
        float d = ca > sa ? ca / sa : sa / ca;
        if (d > best_d * 1.02f) continue;
        bool covers = g_clips[i].w >= sw && g_clips[i].h >= sh;
        if (pick < 0) { pick = i; continue; }
        bool pc = g_clips[pick].w >= sw && g_clips[pick].h >= sh;
        int64_t pa = (int64_t)g_clips[pick].w * g_clips[pick].h, ia = (int64_t)g_clips[i].w * g_clips[i].h;
        if (covers && (!pc || ia < pa)) pick = i;
        else if (!covers && !pc && ia > pa) pick = i;
    }
    return pick >= 0 ? g_clips[pick].path : nullptr;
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
enum { REQ_LIST = 1, REQ_PLAN = 2, REQ_START = 4, REQ_FWPLAN = 8, REQ_LINUX = 16 };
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
            return;
        }
    }
    __atomic_or_fetch(&g_req, what, __ATOMIC_ACQ_REL);
}

// pages and state
enum Page { P_WELCOME = 0, P_DISKS, P_LAYOUT, P_CONFIRM, P_PROGRESS, P_DONE, P_ERROR, P_LINUX };
const char* const kPageName[] = { "welcome", "disks", "layout", "confirm", "progress", "done", "error", "linux" };

enum Ctl { C_PRIMARY = 0, C_SECOND, C_RESCAN, C_ACK1, C_ACK2, C_ACK3, C_OPT0, C_OPT1, C_OPT2, C_FW, C_LATER,
           C_DISK0, C_N = C_DISK0 + KIN_MAX_DISKS };
struct CtlRect { int x, y, w, h; bool used, enabled; float hov; };
CtlRect g_ctl[C_N];
int g_hover = -1, g_press = -1, g_focus = C_PRIMARY;
bool g_kbd = false;

int g_page = P_WELCOME;
uint32_t g_page_t0 = 0;
uint32_t g_open_t0 = 0;
uint32_t g_last_ms = 0;
float g_panel_h = 0.0f;        // the panel's animated height
float g_panel_v = 0.0f;
float g_panel_a = 0.0f;        // panel visibility 0..1
float g_scrim_a = 0.0f;        // install scrim visibility 0..1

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

bool g_start_pending = false;
uint32_t g_start_seen = 0;
bool g_started = false;
uint32_t g_started_t = 0;
KinStatus g_st;
uint32_t g_poll_t = 0;
float g_pct = 0.0f;           // shown percentage, eased toward the real one
bool g_done_seen = false;
uint32_t g_done_t = 0;

// video
char g_prev_src[260] = "";   // KWP_PATH_MAX is 256
int g_open_w = 0, g_open_h = 0;
bool g_video_on = false;
uint32_t g_first_pic_t = 0;

// facts on screen
int g_fact_cur = -1;
uint32_t g_fact_t0 = 0;        // when the current fact began to fade in
uint32_t g_fact_next = 0;      // when the next one may start
GlowText g_gfact[2];           // two lines at most
int g_gfact_n = 0;
GlowText g_glabel, g_gpct, g_gmark;

uint32_t g_auto_t = 0;
int g_auto_step = 0;

// the linux page and the downloads after the install
bool g_lx_page = true;           // LinuxGet::Enabled() when the setup opened
int  g_lx = 0;                   // 0 none, 1 alpine, 2 debian
bool g_lx_touched = false;       // the person picked; no more defaulting
bool g_fw_on = true;
bool g_fw_ready = false;
uint32_t g_fw_seen = 0;
int  g_fw_n = 0;
uint64_t g_fw_bytes = 0;
char g_fw_line[96] = "";
bool g_net_ok = false;
char g_net_line[96] = "";
uint32_t g_net_t = 0;
char g_auto_lx[16] = "none";     // kurono.setup.linux= for kurono.installer.auto=1
int  g_dl = 0;                   // 0 none, 1 asked the worker, 2 running, 3 finished
uint32_t g_lx_seen = 0;
uint32_t g_dl_t = 0, g_dl_poll = 0;
LinuxGet::Status g_ls;
float g_pct2 = 0.0f;
char g_dl_note[256] = "";
bool g_dl_ok = false;
GlowText g_grate;
int  steps_n() { return g_lx_page ? 4 : 3; }
int  step_of(int page) { int o = g_lx_page ? 1 : 0; return page == P_LINUX ? 0 : page == P_DISKS ? o : page == P_LAYOUT ? o + 1 : o + 2; }
bool want_dl() { return g_lx_page && (g_lx != 0 || (g_fw_on && g_fw_n > 0)); }
const char* lx_name(int lx) { return lx == 2 ? "Debian" : "Alpine"; }

bool need_keep() { return g_plan.has_other_os || g_plan.parts_n > 0; }
bool ready() {
    return g_plan_ok && (!need_keep() || g_ack_keep) && (!g_plan.need_convert || g_ack_conv) &&
           (!g_plan.need_os_ack || g_ack_os);
}

void set_err(const char* why) {
    scpy(g_err, why && why[0] ? why : "Setup could not continue.", sizeof(g_err));
}

void go(int p) {
    g_page = p;
    g_page_t0 = Timer::GetRealMs();
    g_hover = -1;
    g_press = -1;
    for (int i = 0; i < C_N; i++) { g_ctl[i].used = false; g_ctl[i].hov = 0.0f; }
    if (p == P_DISKS) g_focus = g_list_ok && g_list.count ? C_DISK0 + g_sel : C_SECOND;
    else if (p == P_CONFIRM) g_focus = need_keep() ? C_ACK1 : (g_plan.need_convert ? C_ACK2 : (g_plan.need_os_ack ? C_ACK3 : C_SECOND));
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
void request_plan() {
    if (!g_list.count) return;
    { SpinLockGuard g(g_res_lock); g_req_disk = g_list.disks[g_sel].index; }
    g_plan_ok = false;
    g_plan_pending = true;
    worker_kick(REQ_PLAN);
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

// controls
CtlRect& reg(int id, int x, int y, int w, int h, bool en) {
    CtlRect& c = g_ctl[id];
    c.x = x; c.y = y; c.w = w; c.h = h; c.used = true; c.enabled = en;
    return c;
}
void focus_ring(int id, int x, int y, int w, int h, int r) {
    if (!g_kbd || g_focus != id) return;
    int o = sc(4.0f);
    routline(x - o, y - o, w + 2 * o, h + 2 * o, r + o, 2.0f * S, ROSE2, 230);
}

// pill buttons: the primary is ink, the other a hairline
void button(int id, int x, int y, int w, int h, const char* label, bool primary, bool en) {
    CtlRect& c = reg(id, x, y, w, h, en);
    float hv = c.hov;
    bool down = g_press == id && g_hover == id;
    int r = h / 2;
    int ins = down ? sc(1.5f) : 0;
    float px = 16.0f * S;
    if (primary) {
        uint32_t fillc = en ? mix(INK, 0x48425C, iround(hv * 255.0f)) : MIST;
        shadow(x, y, w, h, r, sc(14.0f), sc(4.0f), INK, en ? 40 : 0);
        rrect(x + ins, y + ins, w - 2 * ins, h - 2 * ins, r, fillc, 255);
        text_c(1, x + w / 2, y + (h - iround(px * 1.22f)) / 2, px, label, en ? 0xFFFFFF : 0xF4F2F7, 255);
    } else {
        rrect(x + ins, y + ins, w - 2 * ins, h - 2 * ins, r, 0xFFFFFF, iround(70.0f + hv * 80.0f));
        routline(x, y, w, h, r, 1.2f * S, INK, en ? 60 : 30);
        text_c(0, x + w / 2, y + (h - iround(px * 1.22f)) / 2, px, label, en ? INK : INK3, 255);
    }
    focus_ring(id, x, y, w, h, r);
}

// a rounded square that fills with ink and gets a check
void checkbox(int id, int x, int y, int w, const char* label, bool on) {
    float px = 15.5f * S;
    char lines[3][160];
    int box = sc(22.0f);
    int tx = x + box + sc(14.0f);
    int n = wrap(0, px, label, w - (tx - x), lines, 3);
    int lh = iround(px * 1.45f);
    int h = n * lh > box ? n * lh : box;
    CtlRect& c = reg(id, x - sc(8.0f), y - sc(6.0f), w + sc(16.0f), h + sc(12.0f), true);
    if (c.hov > 0.01f) rrect(c.x, c.y, c.w, c.h, sc(12.0f), 0xFFFFFF, iround(c.hov * 90.0f));
    int by = y + (lh - box) / 2;
    if (on) {
        rrect(x, by, box, box, sc(6.0f), INK, 255);
        // the check: two strokes of dots
        float x0 = x + box * 0.26f, y0 = by + box * 0.52f, x1 = x + box * 0.43f, y1 = by + box * 0.70f, x2 = x + box * 0.76f, y2 = by + box * 0.32f;
        for (float t = 0; t <= 1.0f; t += 0.04f) circle(x0 + (x1 - x0) * t, y0 + (y1 - y0) * t, 1.25f * S, 0xFFFFFF, 255);
        for (float t = 0; t <= 1.0f; t += 0.03f) circle(x1 + (x2 - x1) * t, y1 + (y2 - y1) * t, 1.25f * S, 0xFFFFFF, 255);
    } else {
        rrect(x, by, box, box, sc(6.0f), 0xFFFFFF, 170);
        routline(x, by, box, box, sc(6.0f), 1.3f * S, INK, 110);
    }
    for (int i = 0; i < n; i++) text(0, tx, y + i * lh, px, lines[i], INK, 255);
    focus_ring(id, c.x, c.y, c.w, c.h, sc(12.0f));
}

// panel layout
struct Panel { int x, y, w, h, pad; };

Panel panel_geom(float want_h) {
    Panel p;
    p.w = sc(560.0f);
    if (p.w > TW * 44 / 100) p.w = TW * 44 / 100;
    if (p.w < 420 && TW >= 520) p.w = 420;
    p.x = (int)(TW * 0.075f);
    if (p.x < sc(32.0f)) p.x = sc(32.0f);
    p.pad = sc(44.0f);
    p.h = iround(want_h);
    if (p.h > TH - sc(80.0f)) p.h = TH - sc(80.0f);
    p.y = (TH - p.h) / 2;
    return p;
}

// the panel's content height for each page, computed the same way the panel draws it.
int g_content_h = 0;

// the step mark: three short dashes, the current one ink
void steps(int x, int y, int page) {
    int w = sc(22.0f), g = sc(6.0f), h = sc(3.0f) < 2 ? 2 : sc(3.0f);
    int cur = step_of(page), n = steps_n();
    for (int i = 0; i < n; i++) rrect(x + i * (w + g), y, w, h, h / 2, i == cur ? INK : INK3, i == cur ? 230 : 90);
}

int draw_welcome(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    text(1, x - sc(2.0f), y, 54.0f * S, "Kurono", INK, 255);
    y += sc(80.0f);
    y += para(0, x, y, 17.5f * S, 27.0f * S,
              "Install Kurono on this computer, or try it first without installing.",
              w, INK2, 255);
    y += sc(34.0f);
    int bh = sc(50.0f), bw = (w - sc(12.0f)) / 2;
    button(C_PRIMARY, x, y, bw, bh, "Install Kurono", true, true);
    button(C_SECOND, x + bw + sc(12.0f), y, bw, bh, "Try Kurono", false, true);
    y += bh;
    return y - y0;
}

// a choice row: a title, a line under it, a ring that fills when picked
int choice(int id, int x, int y, int w, const char* title, const char* sub, bool sel) {
    char lines[3][160];
    float spx = 13.5f * S;
    int n = wrap(0, spx, sub, w - sc(64.0f), lines, 3);
    int lh = iround(spx * 1.45f);
    int rh = sc(30.0f) + n * lh + sc(14.0f);
    CtlRect& c = reg(id, x, y, w, rh, true);
    rrect(x, y, w, rh, sc(16.0f), 0xFFFFFF, sel ? 200 : iround(80.0f + c.hov * 70.0f));
    if (sel) routline(x, y, w, rh, sc(16.0f), 1.6f * S, INK, 200);
    int tx = x + sc(20.0f);
    text(1, tx, y + sc(13.0f), 16.0f * S, title, INK, 255);
    for (int i = 0; i < n; i++) text(0, tx, y + sc(38.0f) + i * lh, spx, lines[i], INK2, 255);
    float cx = x + w - sc(28.0f), cy = y + sc(24.0f);
    if (sel) { circle(cx, cy, 10.0f * S, INK, 255); circle(cx, cy, 4.0f * S, 0xFFFFFF, 255); }
    else { circle(cx, cy, 10.0f * S, INK, 60); circle(cx, cy, 8.6f * S, 0xFFFFFF, 220); }
    focus_ring(id, x, y, w, rh, sc(16.0f));
    return rh;
}

int draw_linux(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    steps(x, y, P_LINUX);
    y += sc(26.0f);
    text(1, x, y, 32.0f * S, "Install Linux", INK, 255);
    y += sc(50.0f);
    y += para(0, x, y, 16.0f * S, 24.0f * S,
              "Run Linux apps alongside Kurono. Linux downloads after the installation.",
              w, INK2, 255);
    y += sc(20.0f);
    int gap = sc(10.0f);
    y += choice(C_OPT0, x, y, w, "Alpine (smaller)", "Alpine 3.23. About 170 MB download, 3 GB disk.", g_lx == 1) + gap;
    y += choice(C_OPT1, x, y, w, "Debian (recommended for NVIDIA)", "Debian 13. About 560 MB download, 3 GB disk.", g_lx == 2) + gap;
    y += choice(C_OPT2, x, y, w, "Skip", "You can install Linux later in Settings.", g_lx == 0);
    y += sc(18.0f);
    if (g_fw_ready && g_fw_n > 0) {
        char lab[160];
        scpy(lab, "Download drivers for this computer (", sizeof(lab));
        scat(lab, g_fw_line, sizeof(lab));
        scat(lab, ")", sizeof(lab));
        checkbox(C_FW, x, y, w, lab, g_fw_on);
        y += g_ctl[C_FW].h + sc(6.0f);
    } else if (g_fw_ready) {
        text(0, x, y, 14.0f * S, "No extra drivers needed for this computer.", INK3, 255);
        y += sc(26.0f);
    }
    // the network, as it is right now
    {
        float cy = y + sc(10.0f);
        circle(x + sc(6.0f), cy, 5.0f * S, g_net_ok ? SAGE : WARN, 255);
        char nl[160];
        if (g_net_ok) { scpy(nl, "Connected: ", sizeof(nl)); scat(nl, g_net_line, sizeof(nl)); }
        else scpy(nl, (g_lx || (g_fw_on && g_fw_n)) ? "Not connected. Linux and drivers can be downloaded later in Settings."
                                                     : "Not connected.", sizeof(nl));
        int n = para(0, x + sc(20.0f), y, 14.5f * S, 21.0f * S, nl, w - sc(20.0f), g_net_ok ? INK2 : WARN, 255);
        y += n;
    }
    y += sc(26.0f);
    int bh = sc(50.0f), bw = (w - sc(12.0f)) / 2;
    button(C_SECOND, x, y, bw, bh, "Back", false, true);
    button(C_PRIMARY, x + bw + sc(12.0f), y, bw, bh, "Continue", true, true);
    y += bh;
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
    if (d.flags & KIN_DISK_RUNNING) sch = " · Running Kurono now";
    else if (d.flags & KIN_DISK_WINDOWS) sch = " · Windows";
    else if (d.flags & KIN_DISK_MAC) sch = " · macOS";
    else if (d.flags & KIN_DISK_LINUX) sch = " · Linux";
    scat(sub, sch, mx);
    if (d.flags & KIN_DISK_REMOVABLE) scat(sub, " · Removable", mx);
}

int draw_disks(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    steps(x, y, P_DISKS);
    y += sc(26.0f);
    text(1, x, y, 32.0f * S, "Choose a disk", INK, 255);
    y += sc(50.0f);
    y += para(0, x, y, 16.0f * S, 24.0f * S, "Nothing is written until you confirm.", w, INK2, 255);
    y += sc(22.0f);
    if (!g_list_ok) {
        text(0, x, y, 15.5f * S, g_list_pending ? "Looking for disks..." : "No answer from the installer service.", INK2, 255);
        y += sc(30.0f);
        if (!g_list_pending) { button(C_RESCAN, x, y, sc(150.0f), sc(42.0f), "Refresh", false, true); y += sc(42.0f); }
    } else if (g_list.count == 0) {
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
            const KinDisk& d = g_list.disks[i];
            CtlRect& c = reg(C_DISK0 + i, x, y, w, rh, true);
            bool sel = i == g_sel;
            rrect(x, y, w, rh, sc(16.0f), 0xFFFFFF, sel ? 200 : iround(80.0f + c.hov * 70.0f));
            if (sel) routline(x, y, w, rh, sc(16.0f), 1.6f * S, INK, 200);
            int gs = sc(30.0f);
            drive_glyph(x + sc(18.0f), y + (rh - gs) / 2, gs);
            char name[64], sub[96];
            model_cpy(name, d.model[0] ? d.model : d.name, sizeof(name));
            disk_sub(d, sub, sizeof(sub));
            int tx = x + sc(64.0f), tw = w - sc(64.0f) - sc(48.0f);
            (void)tw;
            text(1, tx, y + rh / 2 - sc(21.0f), 16.0f * S, name, INK, 255);
            text(0, tx, y + rh / 2 + sc(2.0f), 13.5f * S, sub, INK2, 255);
            float cx = x + w - sc(28.0f), cy = y + rh / 2.0f;
            if (sel) { circle(cx, cy, 10.0f * S, INK, 255); circle(cx, cy, 4.0f * S, 0xFFFFFF, 255); }
            else { circle(cx, cy, 10.0f * S, INK, 60); circle(cx, cy, 8.6f * S, 0xFFFFFF, 220); }
            focus_ring(C_DISK0 + i, x, y, w, rh, sc(16.0f));
            y += rh + gap;
        }
        y -= gap;
    }
    y += sc(34.0f);
    int bh = sc(50.0f), bw = (w - sc(12.0f)) / 2;
    button(C_SECOND, x, y, bw, bh, "Back", false, true);
    button(C_PRIMARY, x + bw + sc(12.0f), y, bw, bh, "Continue", true, g_list_ok && g_list.count > 0);
    y += bh;
    return y - y0;
}

uint32_t part_color(const KinPart& p) {
    if (p.flags & KIN_PART_KURONO) return ROSE;
    if (p.flags & KIN_PART_ESP) return SAGE;
    if (p.flags & KIN_PART_OTHER_OS) return LAV;
    return MIST;
}
bool new_part() {
    return g_plan_ok && (g_plan.mode == KIN_PLAN_CREATE || g_plan.mode == KIN_PLAN_APPEND || g_plan.mode == KIN_PLAN_CONVERT);
}
uint64_t disk_sectors() {
    const KinDisk& d = g_list.disks[g_sel];
    uint32_t ss = d.sector_size ? d.sector_size : 512;
    uint64_t n = d.bytes / ss;
    if (g_plan.part_last_lba + 1 > n) n = g_plan.part_last_lba + 1;
    for (uint32_t i = 0; i < g_plan.parts_n && i < KIN_MAX_PARTS; i++)
        if (g_plan.parts[i].last_lba + 1 > n) n = g_plan.parts[i].last_lba + 1;
    return n ? n : 1;
}

// the disk as one bar: what is there, and the new kurono part growing in
void diskbar(int x, int y, int w, int h, float grow) {
    uint64_t total = disk_sectors();
    int r = h / 2;
    rrect(x, y, w, h, r, 0xFFFFFF, 150);
    int pad = sc(4.0f), ir = (h - 2 * pad) / 2;
    auto sx_of = [&](uint64_t lba) { return x + (int)((lba * (uint64_t)w) / total); };
    for (uint32_t i = 0; i < g_plan.parts_n && i < KIN_MAX_PARTS; i++) {
        const KinPart& p = g_plan.parts[i];
        int sx = sx_of(p.start_lba), ex = sx_of(p.last_lba + 1);
        if (sx < x + pad) sx = x + pad;
        if (ex > x + w - pad) ex = x + w - pad;
        if (ex - sx < 2 * ir) ex = sx + 2 * ir;
        rrect(sx + 1, y + pad, ex - sx - 2, h - 2 * pad, ir, part_color(p), 255);
    }
    if (new_part()) {
        int sx = sx_of(g_plan.part_start_lba), ex = sx_of(g_plan.part_last_lba + 1);
        if (sx < x + pad) sx = x + pad;
        if (ex > x + w - pad) ex = x + w - pad;
        int full = ex - sx - 2;
        int cw = iround(full * clamp01(grow));
        if (cw > 0) {
            if (cw < 2 * ir) cw = 2 * ir;
            rrect(sx + 1, y + pad, cw, h - 2 * pad, ir, ROSE, 255);
            routline(sx + 1, y + pad, cw, h - 2 * pad, ir, 1.2f * S, ROSE2, 200);
        }
    }
}

int legend(int x, int y, int w) {
    struct It { uint32_t c; char t[64]; bool strong; uint64_t lba; };
    It it[KIN_MAX_PARTS + 1];
    int n = 0;
    auto add = [&](uint32_t c, const char* name, uint64_t bytes, bool strong, uint64_t lba) {
        if (n >= KIN_MAX_PARTS + 1) return;
        char sz[24]; fmt_size(bytes, sz, sizeof(sz));
        scpy(it[n].t, name, 32); scat(it[n].t, "  ", 64); scat(it[n].t, sz, 64);
        it[n].c = c; it[n].strong = strong; it[n].lba = lba; n++;
    };
    if (new_part()) add(ROSE, "Kurono", g_plan.part_bytes, true, g_plan.part_start_lba);
    for (uint32_t i = 0; i < g_plan.parts_n && i < KIN_MAX_PARTS && n < 7; i++) {
        const KinPart& p = g_plan.parts[i];
        char nm[32];
        if (p.label[0]) scpy(nm, p.label, sizeof(nm));
        else if (p.flags & KIN_PART_ESP) scpy(nm, "EFI", sizeof(nm));
        else scpy(nm, p.fstype[0] ? p.fstype : "Other", sizeof(nm));
        add(part_color(p), nm, p.bytes, false, p.start_lba);
    }
    for (int i = 1; i < n; i++) { It t = it[i]; int j = i - 1; while (j >= 0 && it[j].lba > t.lba) { it[j + 1] = it[j]; j--; } it[j + 1] = t; }
    float px = 14.0f * S;
    int cx = x, cy = y, lh = sc(28.0f);
    for (int i = 0; i < n; i++) {
        int iw = sc(18.0f) + measure(it[i].strong ? 1 : 0, px, it[i].t);
        if (cx + iw > x + w && cx > x) { cx = x; cy += lh; }
        circle(cx + sc(5.0f), cy + px * 0.62f, 5.0f * S, it[i].c, 255);
        text(it[i].strong ? 1 : 0, cx + sc(16.0f), cy, px, it[i].t, it[i].strong ? INK : INK2, 255);
        cx += iw + sc(20.0f);
    }
    return cy + lh - y;
}

int draw_layout(const Panel& p, int y, uint32_t now) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    steps(x, y, P_LAYOUT);
    y += sc(26.0f);
    text(1, x, y, 32.0f * S, "Disk layout", INK, 255);
    y += sc(50.0f);
    if (g_list.count) {
        const KinDisk& d = g_list.disks[g_sel];
        char sub[128], sz[24];
        model_cpy(sub, d.model[0] ? d.model : d.name, 80);
        fmt_size(d.bytes, sz, sizeof(sz));
        scat(sub, ", ", sizeof(sub)); scat(sub, sz, sizeof(sub));
        text(0, x, y, 16.0f * S, sub, INK2, 255);
    }
    y += sc(40.0f);
    if (g_plan_pending) {
        text(0, x, y, 15.5f * S, "Reading the disk...", INK2, 255);
        y += sc(30.0f);
    } else {
        // no plan and nothing on the disk: no bar, just the reason
        if (g_plan_ok || g_plan.parts_n > 0) {
            float grow = ease_out((float)(int32_t)(now - g_page_t0 - 250) / 900.0f);
            diskbar(x, y, w, sc(40.0f), grow);
            y += sc(56.0f);
            y += legend(x, y, w);
            y += sc(8.0f);
        }
        const char* msg = nullptr;
        uint32_t mc = INK2;
        char why[192];
        if (g_plan.mode == KIN_PLAN_EXISTING) { msg = "Kurono is already installed on this disk."; mc = INK; }
        else if (!g_plan_ok) {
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
        if (msg) y += para(0, x, y, 15.5f * S, 23.0f * S, msg, w, mc, 255);
    }
    y += sc(34.0f);
    int bh = sc(50.0f), bw = (w - sc(12.0f)) / 2;
    button(C_SECOND, x, y, bw, bh, "Back", false, true);
    button(C_PRIMARY, x + bw + sc(12.0f), y, bw, bh, "Continue", true, g_plan_ok && !g_plan_pending);
    y += bh;
    return y - y0;
}

const char* table_text(uint32_t m) {
    if (m == KIN_PLAN_CREATE) return "New GPT";
    if (m == KIN_PLAN_APPEND) return "Existing GPT";
    if (m == KIN_PLAN_CONVERT) return "MBR to GPT";
    if (m == KIN_PLAN_EXISTING) return "Unchanged";
    return "None";
}

int draw_confirm(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    steps(x, y, P_CONFIRM);
    y += sc(26.0f);
    text(1, x, y, 32.0f * S, "Ready to install", INK, 255);
    y += sc(58.0f);
    char dl[64], np[48];
    if (g_list.count) model_cpy(dl, g_list.disks[g_sel].model[0] ? g_list.disks[g_sel].model : g_list.disks[g_sel].name, sizeof(dl));
    else scpy(dl, "?", sizeof(dl));
    fmt_size(g_plan.part_bytes, np, sizeof(np));
    scat(np, ", FAT32", sizeof(np));
    float px = 15.5f * S;
    int kx = x, vx = x + sc(150.0f);
    char lxv[64];
    if (g_lx) { scpy(lxv, lx_name(g_lx), sizeof(lxv)); scat(lxv, g_net_ok ? ", after the install" : ", later", sizeof(lxv)); }
    else scpy(lxv, "None", sizeof(lxv));
    const char* ks[4] = { "Disk", "Partition", "Table", "Linux" };
    const char* vs[4] = { dl, np, table_text(g_plan.mode), lxv };
    for (int i = 0; i < (g_lx_page ? 4 : 3); i++) {
        text(0, kx, y, px, ks[i], INK3, 255);
        text(1, vx, y, px, vs[i], INK, 255);
        y += sc(30.0f);
    }
    y += sc(16.0f);
    if (need_keep()) {
        checkbox(C_ACK1, x, y, w, "Keep the existing partitions", g_ack_keep);
        y += g_ctl[C_ACK1].h + sc(4.0f);
    }
    if (g_plan.need_convert) {
        checkbox(C_ACK2, x, y, w, "Convert this disk to GPT", g_ack_conv);
        y += g_ctl[C_ACK2].h + sc(4.0f);
    }
    if (g_plan.os_line[0]) {
        char ol[64]; scpy(ol, g_plan.os_line, sizeof(ol)); cap1(ol);
        y += sc(6.0f);
        text(1, x, y, px, ol, WARN, 255);
        y += sc(30.0f);
    }
    if (g_plan.need_os_ack) {
        checkbox(C_ACK3, x, y, w, "Install anyway", g_ack_os);
        y += g_ctl[C_ACK3].h + sc(4.0f);
    }
    y += sc(30.0f);
    int bh = sc(50.0f), bw = (w - sc(12.0f)) / 2;
    button(C_SECOND, x, y, bw, bh, "Back", false, true);
    button(C_PRIMARY, x + bw + sc(12.0f), y, bw, bh, "Install", true, ready());
    y += bh;
    return y - y0;
}

int draw_done(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    text(1, x, y, 38.0f * S, "Installation complete", INK, 255);
    y += sc(60.0f);
    if (g_dl_note[0]) {
        y += para(0, x, y, 16.0f * S, 24.0f * S, g_dl_note, w, g_dl_ok ? INK2 : WARN, 255);
        y += sc(14.0f);
    }
    y += para(0, x, y, 17.0f * S, 26.0f * S, "Remove the installation media and restart your computer.", w, INK2, 255);
    y += sc(34.0f);
    int bh = sc(50.0f), bw = (w - sc(12.0f)) / 2;
    button(C_PRIMARY, x, y, bw, bh, "Restart Now", true, true);
    button(C_SECOND, x + bw + sc(12.0f), y, bw, bh, "Later", false, true);
    y += bh;
    return y - y0;
}

int draw_error(const Panel& p, int y) {
    int x = p.x + p.pad, w = p.w - 2 * p.pad;
    int y0 = y;
    text(1, x, y, 34.0f * S, g_started ? "Installation failed" : "Kurono was not installed", INK, 255);
    y += sc(58.0f);
    char why[192];
    scpy(why, g_err[0] ? g_err : g_st.detail, sizeof(why));
    cap1(why);
    if (why[0]) { y += para(0, x, y, 16.5f * S, 25.0f * S, why, w, WARN, 255); y += sc(10.0f); }
    // the job never ran: nothing touched the disk. once it ran, say so plainly
    y += para(0, x, y, 15.5f * S, 23.0f * S,
              g_started ? "The disk may be partly written. Start over or choose another disk."
                        : "No changes were made.", w, INK2, 255);
    y += sc(30.0f);
    int bh = sc(50.0f), bw = (w - sc(12.0f)) / 2;
    button(C_PRIMARY, x, y, bw, bh, "Start Over", true, true);
    button(C_SECOND, x + bw + sc(12.0f), y, bw, bh, "Close", false, true);
    y += bh;
    return y - y0;
}

// the install page: the scene, a bar of light, a fact now and then
void draw_bar(int x, int y, int w, float frac, uint32_t now) {
    int h = sc(3.0f) < 2 ? 2 : sc(3.0f);
    // the light picks up the scene right above it
    uint32_t sr = 0, sg = 0, sb = 0, n = 0;
    int sy = y - sc(60.0f);
    if (sy < 0) sy = 0;
    for (int i = 0; i < 16; i++) {
        int sx = x + (w * i) / 15;
        if (sx >= TW) sx = TW - 1;
        uint32_t c = T[(size_t)sy * TP + sx];
        sr += (c >> 16) & 255; sg += (c >> 8) & 255; sb += c & 255; n++;
    }
    uint32_t scene = ((sr / n) << 16) | ((sg / n) << 8) | (sb / n);
    uint32_t glowc = mix(WARM, scene, 70);
    rrect(x, y, w, h, h / 2, 0xFFFFFF, 46);
    int fw = iround(w * clamp01(frac));
    if (fw <= 0) return;
    if (fw < h) fw = h;
    // bloom: a soft falloff around the lit part
    int R = sc(16.0f);
    int y0 = y - R, y1 = y + h + R, x0 = x - R, x1 = x + fw + R;
    for (int yy = y0 < 0 ? 0 : y0; yy < y1 && yy < TH; yy++) {
        uint32_t* row = T + (size_t)yy * TP;
        float dy = yy < y ? (float)(y - yy) : (yy >= y + h ? (float)(yy - (y + h - 1)) : 0.0f);
        for (int xx = x0 < 0 ? 0 : x0; xx < x1 && xx < TW; xx++) {
            float dx = xx < x ? (float)(x - xx) : (xx >= x + fw ? (float)(xx - (x + fw - 1)) : 0.0f);
            float d = fsqrt(dx * dx + dy * dy) / (float)R;
            if (d >= 1.0f) continue;
            float f = (1.0f - d);
            f = f * f * f;
            blend(row + xx, glowc, iround(f * 120.0f * g_alpha / 255));
        }
    }
    rrect(x, y, fw, h, h / 2, WARM, 255);
    // the shimmer: a brighter breath running along the lit part every 3.2 s
    float ph = (float)(now % 3200u) / 3200.0f;
    float sxp = x - sc(80.0f) + (fw + sc(160.0f)) * ph;
    int sw = sc(90.0f);
    for (int yy = y - sc(3.0f); yy < y + h + sc(3.0f); yy++) {
        if (yy < 0 || yy >= TH) continue;
        uint32_t* row = T + (size_t)yy * TP;
        float fy = 1.0f - clamp01((yy < y ? (float)(y - yy) : (yy >= y + h ? (float)(yy - y - h + 1) : 0.0f)) / (3.0f * S));
        for (int xx = x; xx < x + fw && xx < TW; xx++) {
            float t = ((float)xx - sxp) / (float)sw;
            float f = fexp_neg(t * t * 2.5f) * fy;
            if (f > 0.02f) blend(row + xx, 0xFFFFFF, iround(f * 200.0f * g_alpha / 255));
        }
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
void draw_fact(uint32_t now) {
    if (g_fact_cur < 0) return;
    uint32_t el = now - g_fact_t0;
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
    // a slow rise while it comes in
    y += iround((1.0f - a) * 6.0f * S);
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

// the downloads after the install: the same bar, their own label, bytes and
// speed on the right, and a quiet way out
void draw_dl(uint32_t now, int bx, int by, int bw) {
    float lpx = 17.5f * S;
    char lab[96];
    if (g_dl == 1) scpy(lab, "Preparing", sizeof(lab));
    else scpy(lab, g_ls.label[0] ? g_ls.label : "Starting", sizeof(lab));
    glow_build(g_glabel, 0, lpx, lab);
    glow_draw(g_glabel, bx, by - sc(34.0f), 240);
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
    draw_bar(bx, by, bw, g_pct2 / 100.0f, now);
    if (g_dl == 2) {
        int bh = sc(38.0f), lw = sc(150.0f);
        button(C_LATER, bx + (bw - lw) / 2, by + sc(26.0f), lw, bh, "Finish Later", false, true);
    }
}

void draw_progress(uint32_t now, float vis) {
    int sa = g_alpha;
    g_alpha = iround(vis * 255.0f);
    int bw = sc(640.0f);
    if (bw > TW * 6 / 10) bw = TW * 6 / 10;
    int bx = (TW - bw) / 2, by = TH - sc(150.0f);
    if (g_dl) {
        draw_dl(now, bx, by, bw);
        // the "finish later" button sits under the bar: the facts go above it
        g_fact_bottom = by - sc(96.0f);
        draw_fact(now);
        g_fact_bottom = 0;
        g_alpha = sa;
        return;
    }
    const char* lab = stage_label(g_st.stage);
    float lpx = 17.5f * S;
    glow_build(g_glabel, 0, lpx, lab);
    glow_draw(g_glabel, bx, by - sc(34.0f), 240);
    char pc[16];
    int pv = iround(g_pct);
    if (pv > 100) pv = 100;
    if (!g_started) pc[0] = 0;
    else { utoa((uint64_t)pv, pc); scat(pc, "%", sizeof(pc)); }
    if (pc[0]) {
        glow_build(g_gpct, 1, lpx, pc);
        glow_draw(g_gpct, bx + bw - g_gpct.tw, by - sc(34.0f), 240);
    }
    if (g_started) {
        draw_bar(bx, by, bw, g_pct / 100.0f, now);
    } else {
        // before the job runs: a short soft light drifting along the track
        int h = sc(3.0f) < 2 ? 2 : sc(3.0f);
        rrect(bx, by, bw, h, h / 2, 0xFFFFFF, 46);
        float ph = 0.5f + 0.5f * fsin((float)(now % 4000u) / 4000.0f * 6.2831853f);
        int pw = sc(120.0f);
        rrect(bx + iround(ph * (bw - pw)), by, pw, h, h / 2, WARM, 200);
    }
    draw_fact(now);
    g_alpha = sa;
}

// the wordmark, small, top left, only on the install page
void draw_mark(float vis) {
    if (vis <= 0.01f) return;
    glow_build(g_gmark, 1, 19.0f * S, "Kurono");
    int sa = g_alpha;
    g_alpha = iround(vis * 255.0f);
    glow_draw(g_gmark, (int)(TW * 0.045f), (int)(TH * 0.05f), 200);
    g_alpha = sa;
}

// actions
void close_setup(const char* why) {
    InstallerDisk::SetGuestImage(nullptr, nullptr, 0);   // a later kui installer reserves nothing
    SerialLogger::Log("[setup] closed: ");
    SerialLogger::Log(why);
    SerialLogger::Log("\r\n");
    if (g_video_on) {
        LiveWP::SetForceRun(false);
        LiveWP::SetSessionFpsCap(0);
        LiveWP::SetSessionSource(0, g_prev_src);
        g_video_on = false;
    }
    g_active = false;
    Graphics::MarkFullScreenDirty();
    Graphics::MarkUIDirty();
}

void begin_install() {
    if (!ready()) return;
    memset(&g_st, 0, sizeof(g_st));
    g_started = false;
    g_done_seen = false;
    g_pct = 0.0f;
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
    go(P_PROGRESS);
    worker_kick(REQ_START);
}

void activate(int id) {
    if (id < 0 || id >= C_N || !g_ctl[id].used || !g_ctl[id].enabled) return;
    if (id >= C_DISK0) {
        int i = id - C_DISK0;
        if (i < (int)g_list.count && i != g_sel) { g_sel = i; g_plan_ok = false; }
        g_focus = id;
        return;
    }
    switch (g_page) {
    case P_WELCOME:
        if (id == C_PRIMARY) {
            if (!g_list_ok && !g_list_pending) request_list();
            if (g_lx_page) { if (!g_fw_ready) worker_kick(REQ_FWPLAN); go(P_LINUX); }
            else go(P_DISKS);
        }
        else if (id == C_SECOND) close_setup("try it first");
        break;
    case P_LINUX:
        if (id == C_OPT0) { g_lx = 1; g_lx_touched = true; }
        else if (id == C_OPT1) { g_lx = 2; g_lx_touched = true; }
        else if (id == C_OPT2) { g_lx = 0; g_lx_touched = true; }
        else if (id == C_FW) g_fw_on = !g_fw_on;
        else if (id == C_SECOND) go(P_WELCOME);
        else if (id == C_PRIMARY) {
            // the plan grows by the linux disk; a changed choice needs a new plan
            if (g_lx == 1) InstallerDisk::SetGuestImage("ALPINE.IMG", "alpine", LinuxGet::ImageMb(VMHost::DISTRO_ALPINE));
            else if (g_lx == 2) InstallerDisk::SetGuestImage("DEBIAN.IMG", "debian", LinuxGet::ImageMb(VMHost::DISTRO_DEBIAN));
            else InstallerDisk::SetGuestImage(nullptr, nullptr, 0);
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
            request_plan();
            go(P_LAYOUT);
        } else if (id == C_SECOND) go(g_lx_page ? P_LINUX : P_WELCOME);
        else if (id == C_RESCAN) request_list();
        break;
    case P_LAYOUT:
        if (id == C_PRIMARY && g_plan_ok && !g_plan_pending) { g_ack_keep = g_ack_conv = g_ack_os = false; go(P_CONFIRM); }
        else if (id == C_SECOND) go(P_DISKS);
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
        if (id == C_PRIMARY) { g_err[0] = 0; g_started = false; request_list(); go(P_DISKS); }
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
    // reading order: acks, disks, then the buttons left to right
    const int seqo[] = { C_OPT0, C_OPT1, C_OPT2, C_FW, C_LATER, C_ACK1, C_ACK2, C_ACK3, C_DISK0, C_DISK0 + 1, C_DISK0 + 2, C_DISK0 + 3, C_DISK0 + 4,
                         C_DISK0 + 5, C_DISK0 + 6, C_DISK0 + 7, C_RESCAN, C_PRIMARY, C_SECOND };
    bool second_first = g_page == P_DISKS || g_page == P_LAYOUT || g_page == P_CONFIRM || g_page == P_LINUX;
    for (unsigned i = 0; i < sizeof(seqo) / sizeof(seqo[0]); i++) {
        int id = seqo[i];
        if (second_first && id == C_PRIMARY) id = C_SECOND;
        else if (second_first && id == C_SECOND) id = C_PRIMARY;
        if (g_ctl[id].used && g_ctl[id].enabled) order[n++] = id;
    }
    if (!n) return;
    int at = -1;
    for (int i = 0; i < n; i++) if (order[i] == g_focus) at = i;
    g_focus = order[(at < 0 ? (step > 0 ? 0 : n - 1) : (at + step + n) % n)];
    g_kbd = true;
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
    }
    uint32_t ps = __atomic_load_n(&g_plan_seq, __ATOMIC_ACQUIRE);
    if (ps != g_plan_seen) {
        g_plan_seen = ps;
        g_plan_pending = false;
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
        if (g_plan.mode == KIN_PLAN_EXISTING) set_err("Kurono is already installed on this disk.");
        else if (!g_plan_ok) set_err(g_plan.why[0] ? g_plan.why : "No install plan for this disk.");
        else g_err[0] = 0;
        if (g_auto) g_auto_t = now + 1800;
    }
    uint32_t ss = __atomic_load_n(&g_start_seq, __ATOMIC_ACQUIRE);
    if (ss != g_start_seen) {
        g_start_seen = ss;
        g_start_pending = false;
        KinReply rep; int rc;
        { SpinLockGuard g(g_res_lock); rep = g_res_start; rc = g_start_rc; }
        if (rc != 0 || !rep.ok) {
            set_err(rep.why[0] ? rep.why : "The installer refused the request.");
            g_started = false;
            go(P_ERROR);
        } else {
            g_started = true;
            g_started_t = now;
            g_poll_t = 0;
        }
    }
    // the running job
    if (g_page == P_PROGRESS && g_started && (int32_t)(now - g_poll_t) >= 0) {
        g_poll_t = now + 150;
        KinStatus st;
        memset(&st, 0, sizeof(st));
        if (InstallerService::Status(&st) == 0) g_st = st;
        if (g_st.failed) {
            set_err(g_st.detail[0] ? g_st.detail : "The installation failed.");
            go(P_ERROR);
        } else if (g_st.done && !g_done_seen) {
            g_done_seen = true;
            g_done_t = now;
            SerialLogger::Log("[setup] install done in ");
            SerialLogger::LogDec((int)(now - g_started_t));
            SerialLogger::Log(" ms\r\n");
        }
    }
    float target = g_started ? (float)(g_st.pct > 100 ? 100 : g_st.pct) : 0.0f;
    if (g_done_seen) target = 100.0f;
    float dt = (float)(int32_t)(now - g_last_ms) / 1000.0f;
    if (dt < 0) dt = 0;
    if (dt > 0.1f) dt = 0.1f;
    // the shown percentage eases toward the real one, never past it
    g_pct += (target - g_pct) * (1.0f - fexp_neg(dt * 3.2f));
    if (target - g_pct < 0.05f) g_pct = target;
    // the base system is done: straight to the done page, or first the linux
    // and driver downloads on the same bar
    if (g_done_seen && g_page == P_PROGRESS && g_pct >= 99.5f && (int32_t)(now - g_done_t) >= 1200 && !g_dl) {
        if (want_dl() && g_net_ok) {
            {
                SpinLockGuard g(g_res_lock);
                g_req_lx = g_lx;
                g_req_fw = g_fw_on && g_fw_n > 0;
                g_req_part_lo = g_plan.part_start_lba * (g_list.count ? g_list.disks[g_sel].sector_size : 512);
                g_req_part_hi = (g_plan.part_last_lba + 1) * (g_list.count ? g_list.disks[g_sel].sector_size : 512);
            }
            g_dl = 1;
            g_dl_t = now;
            g_pct2 = 0.0f;
            memset(&g_ls, 0, sizeof(g_ls));
            worker_kick(REQ_LINUX);
            SerialLogger::Log("[setup] base system done, now linux and drivers\r\n");
        } else {
            if (g_lx) {
                scpy(g_dl_note, "Linux was not downloaded because there is no network. You can download it later in Settings.", sizeof(g_dl_note));
                g_dl_ok = false;
            }
            go(P_DONE);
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
            scpy(g_dl_note, "Linux was not downloaded. You can download it later in Settings.", sizeof(g_dl_note));
            SerialLogger::Log("[setup] linux not started: ");
            SerialLogger::Log(why);
            SerialLogger::Log("\r\n");
            g_dl_ok = false;
            go(P_DONE);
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
        float dt2 = (float)(int32_t)(now - g_last_ms) / 1000.0f;
        if (dt2 < 0) dt2 = 0;
        if (dt2 > 0.1f) dt2 = 0.1f;
        g_pct2 += (target - g_pct2) * (1.0f - fexp_neg(dt2 * 3.2f));
        if (target - g_pct2 < 0.05f) g_pct2 = target;
        if (g_dl == 3 && g_page == P_PROGRESS && g_pct2 >= 99.5f && (int32_t)(now - g_dl_t) >= 1200) go(P_DONE);
    }
    // the firmware plan and the network line for the linux page
    uint32_t fws = __atomic_load_n(&g_fw_seq, __ATOMIC_ACQUIRE);
    if (fws != g_fw_seen) {
        g_fw_seen = fws;
        SpinLockGuard g(g_res_lock);
        g_fw_n = g_res_fw_n; g_fw_bytes = g_res_fw_bytes; scpy(g_fw_line, g_res_fw_line, sizeof(g_fw_line));
        g_fw_ready = true;
    }
    if ((g_page == P_LINUX || g_page == P_CONFIRM || g_page == P_PROGRESS) && (int32_t)(now - g_net_t) >= 0 && g_dl == 0) {
        g_net_t = now + 1000;
        bool was = g_net_ok;
        g_net_ok = LinuxGet::Online(g_net_line, sizeof(g_net_line));
        // online when the page opened: alpine unless the person chose
        if (g_page == P_LINUX && !g_lx_touched && g_net_ok && !was && !g_auto) g_lx = 1;
    }
    if (g_page == P_PROGRESS && g_started) fact_tick(now);   // not over the admin prompt

    // the test driver walks the same screens a person would
    if (g_auto && (int32_t)(now - g_auto_t) >= 0) {
        g_auto_t = now + 1600;
        switch (g_page) {
        case P_WELCOME: if (g_auto_step == 0) { g_auto_step = 1; activate(C_PRIMARY); } break;
        case P_LINUX:
            if (g_fw_ready && (int32_t)(now - g_page_t0) >= 1500) {
                g_lx = seq(g_auto_lx, "debian") ? 2 : seq(g_auto_lx, "alpine") ? 1 : 0;
                g_lx_touched = true;
                activate(C_PRIMARY);
            }
            break;
        case P_DISKS: if (g_list_ok && g_list.count) activate(C_PRIMARY); break;
        case P_LAYOUT: if (g_plan_ok && !g_plan_pending) activate(C_PRIMARY); break;
        case P_CONFIRM:
            g_ack_keep = need_keep();
            g_ack_conv = g_plan.need_convert != 0;
            if ((int32_t)(now - g_page_t0) >= 1500) activate(C_PRIMARY);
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

}  // namespace

namespace SetupScreenV1 {

void SetClassic(bool on) { g_classic = on; }
bool Classic() { return g_classic; }
void SetVideoOverride(const char* src) { scpy(g_override, src ? src : "", sizeof(g_override)); }
void SetAuto(bool on) { g_auto = on; }
void SetFullRate(bool on) { g_fullrate = on; }
void SetRenderKls(bool on) { g_render_kls = on; }
void SetAutoLinux(const char* lx) { scpy(g_auto_lx, lx ? lx : "none", sizeof(g_auto_lx)); }

void RegisterClips() {
    add_clip("/system/share/setup/girl-2560x1600.kvid", 2560, 1600, _binary_setup_g2560x1600_kvd_start, _binary_setup_g2560x1600_kvd_end);
    if (!g_nclips) return;
    KVFS::Mkdirs("/system/share/setup");
    uint64_t total = 0;
    for (int i = 0; i < g_nclips; i++) {
        uint64_t n = (uint64_t)(g_clips[i].e - g_clips[i].s);
        if (n > 0xFFFFFFFFull) continue;
        KVFS::WriteFileStatic(g_clips[i].path, g_clips[i].s, (uint32_t)n);
        total += n;
    }
    SerialLogger::Log("[setup] clips: ");
    SerialLogger::LogDec(g_nclips);
    SerialLogger::Log(" linked, mb=");
    SerialLogger::LogDec((int)(total >> 20));
    SerialLogger::Log("\r\n");
}

bool Open() {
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
    g_lx = 0; g_lx_touched = false; g_fw_on = true; g_fw_ready = false; g_fw_n = 0; g_fw_line[0] = 0;
    g_dl = 0; g_dl_note[0] = 0; g_dl_ok = false; g_pct2 = 0.0f; g_net_t = 0;
    g_lx_seen = __atomic_load_n(&g_lx_seq, __ATOMIC_ACQUIRE);
    InstallerDisk::SetGuestImage(nullptr, nullptr, 0);
    g_err[0] = 0; g_sel = 0; g_pct = 0.0f;
    g_fact_cur = -1; g_fact_next = 0;
    g_panel_h = 0.0f; g_panel_v = 0.0f; g_panel_a = 0.0f; g_scrim_a = 0.0f;
    g_first_pic_t = 0;
    uint32_t now = Timer::GetRealMs();
    g_open_t0 = now;
    g_last_ms = now;
    g_auto_t = now + 2500;
    g_auto_step = 0;
    // the clip for this screen, played by the live wallpaper path. the user's
    // own live wallpaper (if any) comes back when the setup closes.
    g_open_w = Graphics::GetWidth();
    g_open_h = Graphics::GetHeight();
    const char* clip = pick_clip(g_open_w, g_open_h);
    if (clip && LiveWP::Enabled()) {
        scpy(g_prev_src, LiveWP::Source(0), sizeof(g_prev_src));
        LiveWP::SetForceRun(true);
        LiveWP::SetSessionSource(0, clip);
        g_video_on = true;
        SerialLogger::Log("[setup] video: ");
        SerialLogger::Log(clip);
        SerialLogger::Log("\r\n");
    } else {
        SerialLogger::Log(clip ? "[setup] video off (kurono.wallpaper.anim=0): the gradient\r\n"
                               : "[setup] no setup clip in this kernel: the gradient\r\n");
    }
    request_list();
    g_active = true;
    go(P_WELCOME);
    SerialLogger::Log("[setup] open\r\n");
    return true;
}

void OpenAtBoot() { g_open_at_boot = true; }

bool Active() {
    if (__atomic_exchange_n(&g_open_at_boot, false, __ATOMIC_ACQ_REL)) {
        if (!Open()) KuiKernel::SetTestOpen("installer");   // the kui installer, as before
    }
    return g_active;
}

bool IsOpen() { return g_active; }

// while the job runs the scene is drawn at half rate
uint32_t g_last_render = 0;
bool g_throttle = false;
bool installing() { return g_page == P_PROGRESS && (((g_started || g_start_pending) && !g_done_seen) || g_dl == 2); }

bool WantsFrame() {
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
    // the screen changed under the setup (a mode switch, a new monitor): the
    // clip that fits it best may be another one
    if (g_video_on && (TW != g_open_w || TH != g_open_h)) {
        g_open_w = TW; g_open_h = TH;
        const char* clip = pick_clip(TW, TH);
        if (clip && !seq(clip, LiveWP::Source(0))) {
            LiveWP::SetSessionSource(0, clip);
            g_first_pic_t = 0;
            SerialLogger::Log("[setup] screen changed, video: ");
            SerialLogger::Log(clip);
            SerialLogger::Log("\r\n");
        }
    }
    tick(now);
    LiveWP::FrameBegin();
    // the picture stays pinned until the next FrameBegin, which only this
    // thread calls: safe to blit after kls is let go
    g_pic_w = g_pic_h = 0;
    g_pic = g_video_on ? LiveWP::Picture(0, &g_pic_w, &g_pic_h, nullptr) : nullptr;
    if (g_pic && g_pic_w > 0 && g_pic_h > 0 && !g_first_pic_t) {
        g_first_pic_t = now;
        SerialLogger::Log("[setup] first video frame after ");
        SerialLogger::LogDec((int)(now - g_open_t0));
        SerialLogger::Log(" ms\r\n");
    }
    g_prepared = true;
}

bool DrawsWithoutKls() { return g_active && g_prepared && !g_render_kls; }

void Render(bool may_prepare) {
    if (!g_active) return;
    // the kls-free path never prepares here: FrameBegin needs kls. if another
    // pump took this frame's preparation, its picture is still the pinned one
    if (!g_prepared && may_prepare) Prepare();
    g_prepared = false;
    uint32_t now = Timer::GetRealMs();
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
    if (S < 0.8f) S = 0.8f;   // type stays readable on small screens
    if (S > 2.4f) S = 2.4f;

    // the scene
    if (g_pic && g_pic_w > 0 && g_pic_h > 0) {
        int fade = iround(255.0f * ease_io((float)(now - g_first_pic_t) / 1100.0f));
        draw_picture(g_pic, g_pic_w, g_pic_h, fade);
    } else {
        draw_gradient();
    }

    // panel and scrim visibility follow the page
    float dt = (float)g_frame_dt_ms / 1000.0f;
    bool on_panel = g_page != P_PROGRESS;
    g_panel_a += ((on_panel ? 1.0f : 0.0f) - g_panel_a) * (1.0f - fexp_neg(dt * 9.0f));
    g_scrim_a += ((on_panel ? 0.0f : 1.0f) - g_scrim_a) * (1.0f - fexp_neg(dt * 5.0f));
    if (g_panel_a < 0.004f) g_panel_a = 0.0f;
    if (g_panel_a > 0.996f) g_panel_a = 1.0f;

    for (int i = 0; i < C_N; i++) g_ctl[i].used = false;
    // the install page: scrim, mark, bar, facts
    if (g_scrim_a > 0.004f) {
        g_alpha = 255;
        scrim_bottom(0.55f, iround(g_scrim_a * 84.0f));
        shade_oval(TW / 2, TH - sc(120.0f), (int)(TW * 0.42f), sc(170.0f), iround(g_scrim_a * 70.0f));
        draw_mark(g_scrim_a);
        draw_progress(now, g_scrim_a);
    }

    // the panel: it slides its height between pages; the content fades and
    // rises in on each page change
    if (g_panel_a > 0.004f && g_page != P_PROGRESS) {
        float k = clamp01((float)(int32_t)(now - g_page_t0) / 380.0f);
        float e = ease_out(k);
        Panel p = panel_geom(g_panel_h > 1.0f ? g_panel_h : (float)(g_content_h + sc(88.0f)));
        int rise = iround((1.0f - e) * 10.0f * S);
        g_alpha = 255;
        int pa = iround(g_panel_a * 255.0f);
        g_alpha = pa;
        shadow(p.x, p.y, p.w, p.h, sc(26.0f), sc(40.0f), sc(10.0f), NIGHT, 34);
        frost(p.x, p.y, p.w, p.h, sc(26.0f), 255);
        g_alpha = pa * iround(e * 255.0f) / 255;
        int ch = 0;
        int cy = p.y + p.pad + rise;
        switch (g_page) {
        case P_WELCOME: ch = draw_welcome(p, cy); break;
        case P_LINUX: ch = draw_linux(p, cy); break;
        case P_DISKS: ch = draw_disks(p, cy); break;
        case P_LAYOUT: ch = draw_layout(p, cy, now); break;
        case P_CONFIRM: ch = draw_confirm(p, cy); break;
        case P_DONE: ch = draw_done(p, cy); break;
        default: ch = draw_error(p, cy); break;
        }
        g_alpha = 255;
        g_content_h = ch;
        float want = (float)(ch + 2 * p.pad);
        if (g_panel_h < 1.0f) g_panel_h = want;
        // a critically damped spring on the height
        float w0 = 6.2831853f / 0.42f;
        float acc = -w0 * w0 * (g_panel_h - want) - 2.0f * w0 * g_panel_v;
        g_panel_v += acc * dt;
        g_panel_h += g_panel_v * dt;
        if ((g_panel_h - want) * (g_panel_h - want) < 0.25f && g_panel_v * g_panel_v < 1.0f) { g_panel_h = want; g_panel_v = 0.0f; }
    }

    // hover springs
    for (int i = 0; i < C_N; i++) {
        float t = (g_hover == i && g_ctl[i].enabled) ? 1.0f : 0.0f;
        g_ctl[i].hov += (t - g_ctl[i].hov) * (1.0f - fexp_neg(dt * 17.0f));
    }
    Graphics::MarkFullScreenDirty();
}

void PumpInput() {
    if (!g_active) return;
    InstallerService::Pump();   // the installer-job worker comes up from here (kls held)
    int mx, my;
    Mouse::GetPosition(mx, my);
    static int s_lx = -1, s_ly = -1;
    if (mx != s_lx || my != s_ly) {
        if (s_lx >= 0 && g_kbd) g_kbd = false;
        s_lx = mx; s_ly = my;
    }
    // the progress page takes input only for "finish later" while linux downloads
    bool busy = g_page == P_PROGRESS && g_dl != 2;
    int ph = g_hover;
    g_hover = busy ? -1 : hit(mx, my);
    if (ph != g_hover) Graphics::MarkUIDirty();
    bool any_evt = false;
    while (Mouse::HasEvent()) {
        Mouse::Event e = Mouse::GetEvent();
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

    while (Keyboard::HasChar()) {
        char c = Keyboard::GetChar();
        if (busy) continue;
        if (c == '\t') {
            const KeyboardState& ks = Keyboard::GetState();
            move_focus(ks.shift ? -1 : 1);
        } else if (c == '\r' || c == '\n') {
            g_kbd = true;
            if (g_page == P_DISKS && g_focus >= C_DISK0) activate(C_PRIMARY);
            else activate(g_focus);
        } else if (c == ' ') {
            g_kbd = true;
            activate(g_focus);
        }
    }
    if (busy || g_page == P_PROGRESS) return;
    if (Keyboard::IsKeyPressed(KEY_ESC)) {
        if (g_page == P_DISKS) go(g_lx_page ? P_LINUX : P_WELCOME);
        else if (g_page == P_LINUX) go(P_WELCOME);
        else if (g_page == P_LAYOUT) go(P_DISKS);
        else if (g_page == P_CONFIRM) go(P_LAYOUT);
    }
    if (g_page == P_DISKS && g_list.count && (Keyboard::IsKeyPressed(KEY_UP) || Keyboard::IsKeyPressed(KEY_DOWN))) {
        int ns = g_sel + (Keyboard::IsKeyPressed(KEY_DOWN) ? 1 : -1);
        if (ns < 0) ns = 0;
        if (ns >= (int)g_list.count) ns = (int)g_list.count - 1;
        g_kbd = true;
        if (ns != g_sel) { g_sel = ns; g_plan_ok = false; }
        g_focus = C_DISK0 + ns;
    }
}

}  // namespace SetupScreenV1

// end of file.
