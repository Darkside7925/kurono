#include "boot_anim.h"
#include "wm_motion.h"
#include "font.h"
#include "../drivers/graphics.h"
#include "../drivers/outputs.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../drivers/cpu_detect.h"
#include "../kernel/pmm.h"
#include "../proc/smp.h"
#include "../hal/hal.h"

// the boot animation derives lengths from the output height and times from the
// real clock, so all sizes and refresh rates match. the kintsugi emblem cracks,
// mends and blooms into the desktop.

// the glyph rasterizer (third_party/stb_truetype_glue.cpp), for the signature
extern "C" unsigned char* tt_raster_face(int face, unsigned int codepoint, float pixel_height,
                                         int* w, int* h, int* xoff, int* yoff, int* xadvance_26_6);
extern "C" void tt_free_bitmap(unsigned char* p);
extern "C" int tt_kern_face(int face, unsigned int c1, unsigned int c2, float pixel_height);
extern "C" int tt_ascent_face(int face, float pixel_height);

namespace BootAnim {
namespace {

// shared state (bsp, one ap, gui process)
enum { M_OFF = 0, M_AP = 1, M_PAUSE = 2, M_GUI = 3, M_DONE = 4 };
volatile int g_mode = M_OFF;
volatile int g_job = 0;         // posted for an ap, not yet claimed
volatile int g_claim = 0;       // cas-claimed by the ap or the gui
volatile int g_drawing = 0;     // ap is inside a frame
volatile int g_ap_in = 0;       // ap is inside ApService
volatile int g_bg_ready = 0;
volatile int g_need_full = 1;   // next ap frame repaints the whole screen
volatile int g_busy = 0;        // composite reentry guard
volatile int g_rebg = 0;        // ap must repaint the background (mode change)
int  g_static = 0;              // no ap: the bsp drew one formed frame
int  g_fast = 0;
uint64_t g_t0 = 0;
int  g_ready = 0;
float g_ready_r = 0;            // real ms since t0 when the gui took over
float g_tb = 0;                 // anim ms when the tail starts
// the bsp parks the ap around the display reconfiguration. while the emblem
// is still forming the film's clock stands still too, so the break is never
// skipped; the time paused is taken off the film clock.
volatile uint64_t g_pause_t = 0;
volatile uint64_t g_pause_ms = 0;

// formation timeline (anim ms)
const float FADE_IN   = 160.0f;
// the outline is traced, then the interior is filled with metal.
const float STROKE0   = 60.0f,  STROKE1 = 640.0f;
const float FILL0     = 440.0f, FILL1   = 840.0f;
const float FORMED    = 1000.0f;                       // traced and filled
// then a small ballistic hop: a crouch, a parabola up and down under one
// gravity, and the landing that breaks it
const float LIFT0     = FORMED, CROUCH = 120.0f, LAND = 1420.0f;
const float TAKEOFF   = LIFT0 + CROUCH;                // leaves the ground
const float LIFT_H    = 0.034f;                        // hop height, output heights
const float CRACK0    = LAND + 15.0f, CRACK_DUR = 230.0f;   // cracks run from the impact
const float SHAT0     = LAND + 290.0f, SHAT_DUR = 230.0f;   // the shards spring apart
const float BACK0     = LAND + 500.0f, JOIN = LAND + 790.0f; // and come back together
const float GOLD0     = LAND + 540.0f;                 // gold flows into the gaps
const float COOL      = 560.0f;                        // molten gold cools after the join
const float SOLID1    = JOIN + 90.0f;                  // mended: the bar may show
const float SHINE0    = JOIN + 700.0f;                 // hold: first glint along the gold
const float HOLD_CYC  = 2600.0f;
const float SIG0      = JOIN + 130.0f, SIG_FADE = 900.0f;   // the signature fades in
const float WARP      = 2.5f;              // formation speed-up once boot is done
const float BEAT      = 140.0f;            // pause between loaded and the tail
// tail, relative to its start. TC (the bloom) and TAIL_END keep the old film's
// length, so the gui is handed the desktop exactly as before.
const float TC        = 840.0f;
const float WAVE0     = 60.0f,  WAVE_DUR = 880.0f;      // after TC
const float RES0      = 520.0f, RES_DUR  = 900.0f;      // after TC
const float TAIL_END  = 1440.0f;                         // after TC
const float SIG_OUT   = 280.0f;            // signature gone this long into the tail

// test hooks: kurono.bootanim.hold=MS treats the system as ready no earlier
// than MS (shows the hold loop), kurono.bootanim.early=MS pretends the gui came
// up MS after the start (shows the formation warp).
int g_test_hold = 0, g_test_early = 0;
// small math (no libm in the kernel)
inline float sat(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
inline float smooth(float t) { t = sat(t); return t * t * (3.0f - 2.0f * t); }
inline float ease_out3(float t) { t = sat(t); float k = 1.0f - t; return 1.0f - k * k * k; }
inline float ease_out5(float t) { t = sat(t); float k = 1.0f - t; return 1.0f - k * k * k * k * k; }
inline float ease_io3(float t) {
    t = sat(t);
    if (t < 0.5f) return 4.0f * t * t * t;
    float k = -2.0f * t + 2.0f;
    return 1.0f - k * k * k * 0.5f;
}
inline float fabsf_(float v) { return v < 0.0f ? -v : v; }
// sqrtss directly: the kernel has no libm sqrtf for the errno path
inline float fsqrt(float v) {
    if (!(v > 0.0f)) return 0.0f;
    float r;
    __asm__("sqrtss %1, %0" : "=x"(r) : "x"(v));
    return r;
}
const float PI = 3.14159265f;

float fsin(float x) {
    const float TWO_PI = 6.28318531f;
    x = x - TWO_PI * (float)(int)(x / TWO_PI);
    if (x > PI) x -= TWO_PI;
    if (x < -PI) x += TWO_PI;
    if (x > PI * 0.5f) x = PI - x;
    else if (x < -PI * 0.5f) x = -PI - x;
    float x2 = x * x;
    return x * (1.0f - x2 / 6.0f * (1.0f - x2 / 20.0f * (1.0f - x2 / 42.0f)));
}
inline float fcos(float x) { return fsin(x + PI * 0.5f); }

// e^x for x <= 0 via 2^(x log2 e)
float fexpn(float x) {
    if (x < -40.0f) return 0.0f;
    if (x > 0.0f) x = 0.0f;
    float y = x * 1.44269504f;
    int i = (int)y;
    if ((float)i > y) i--;
    float f = y - (float)i;
    float p = 1.0f + f * (0.6931472f + f * (0.2402265f + f * (0.0555041f + f * (0.0096181f + f * 0.0013334f))));
    union { float f; uint32_t u; } v;
    v.f = p;
    int e = (int)((v.u >> 23) & 0xFF) + i;
    if (e <= 0) return 0.0f;
    v.u = (v.u & ~(0xFFu << 23)) | ((uint32_t)e << 23);
    return v.f;
}

inline uint32_t mixp(uint32_t a, uint32_t b, uint32_t t) {   // t 0..256
    uint32_t it = 256u - t;
    uint32_t rb = (((a & 0xFF00FFu) * it + (b & 0xFF00FFu) * t) >> 8) & 0xFF00FFu;
    uint32_t g  = (((a & 0x00FF00u) * it + (b & 0x00FF00u) * t) >> 8) & 0x00FF00u;
    return 0xFF000000u | rb | g;
}
inline uint32_t addp(uint32_t d, int r, int g, int b) {
    int R = (int)((d >> 16) & 255u) + r, G = (int)((d >> 8) & 255u) + g, B = (int)(d & 255u) + b;
    if (R > 255) R = 255;
    if (G > 255) G = 255;
    if (B > 255) B = 255;
    return 0xFF000000u | ((uint32_t)R << 16) | ((uint32_t)G << 8) | (uint32_t)B;
}
inline uint32_t rgb(int r, int g, int b) {
    return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}
inline uint32_t to256(float t) { return (uint32_t)(sat(t) * 256.0f + 0.5f); }

// sse2 through gcc builtins (the intrinsics headers need a hosted libc).
// mix4 blends 4 pixels at once with a 7-bit weight, t7 = 0..128.
typedef char  v16qi __attribute__((vector_size(16)));
typedef short v8hi  __attribute__((vector_size(16)));
inline v16qi ld4(const uint32_t* p) { v16qi v; __builtin_memcpy(&v, p, 16); return v; }
inline void  st4(uint32_t* p, v16qi v) { __builtin_memcpy(p, &v, 16); }
inline v16qi mix4(v16qi a, v16qi b, v8hi t7) {
    const v16qi z = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    v8hi alo = (v8hi)__builtin_ia32_punpcklbw128(a, z), ahi = (v8hi)__builtin_ia32_punpckhbw128(a, z);
    v8hi blo = (v8hi)__builtin_ia32_punpcklbw128(b, z), bhi = (v8hi)__builtin_ia32_punpckhbw128(b, z);
    v8hi lo = alo + (((blo - alo) * t7) >> 7);
    v8hi hi = ahi + (((bhi - ahi) * t7) >> 7);
    return __builtin_ia32_packuswb128(lo, hi);
}
inline v8hi splat7(uint32_t t256) {
    short t = (short)(t256 >> 1);
    v8hi v = {t, t, t, t, t, t, t, t};
    return v;
}
// dst[x] = mix(a[x], b[x], t) for n pixels
void mix_row(uint32_t* dst, const uint32_t* a, const uint32_t* b, uint32_t t256, int n) {
    v8hi t = splat7(t256);
    int x = 0;
    for (; x + 4 <= n; x += 4) st4(dst + x, mix4(ld4(a + x), ld4(b + x), t));
    for (; x < n; x++) dst[x] = mixp(a[x], b[x], t256);
}

inline uint64_t rdtsc_() { uint32_t lo, hi; __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }
uint64_t tsc_per_us() {
    uint64_t f = CPUDetect::GetInfo().frequency.tsc_frequency;
    return f >= 1000000ull ? f / 1000000ull : 2000ull;
}

// frame statistics, logged once at the end
struct Stat { uint32_t n; uint64_t sum; uint64_t max; };
Stat g_st_ap = {0, 0, 0}, g_st_scene = {0, 0, 0}, g_st_blur = {0, 0, 0};
void stat_add(Stat& s, uint64_t cyc) { s.n++; s.sum += cyc; if (cyc > s.max) s.max = cyc; }
void stat_log(const char* name, const Stat& s) {
    uint64_t k = tsc_per_us();
    SerialLogger::Log(name);
    SerialLogger::Log(" frames="); SerialLogger::LogDec((int)s.n);
    SerialLogger::Log(" avg_us="); SerialLogger::LogDec(s.n ? (int)(s.sum / s.n / k) : 0);
    SerialLogger::Log(" max_us="); SerialLogger::LogDec((int)(s.max / k));
}

// scene geometry
struct Scene {
    int W, H;              // virtual screen
    int ox, oy, ow, oh;    // primary output
    float u, s, cx, cy;    // unit, svg scale, emblem centre
    float lw;              // stroke width
    int rx0, ry0, rx1, ry1;   // formation dirty rect (emblem, bar, signature)
};
Scene g_sc;
uint32_t* g_bg = nullptr;
size_t g_bg_bytes = 0;

const float kA[8] = {187, 80, 182, 113, 124, 171, 97, 169};
const float kB[8] = {155, 154, 190, 187, 196, 221, 142, 168};
const float kSvgCX = 146.5f, kSvgCY = 150.5f;
const float kSvgTop = 80.0f, kSvgBot = 221.0f;
const float kImpX = 196.0f, kImpY = 221.0f;   // the lowest corner lands first

// the signature line: top of its box under the emblem, and its pixel height
const float SIG_Y = 0.118f, SIG_PX = 0.0165f;

void scene_setup(Scene& sc, int W, int H) {
    sc.W = W; sc.H = H;
    sc.ox = 0; sc.oy = 0; sc.ow = W; sc.oh = H;
    if (Outputs::Multi()) {
        const Output* o = Outputs::Get(0);
        if (o && o->w > 0 && o->h > 0 && o->x + o->w <= W && o->y + o->h <= H) {
            sc.ox = o->x; sc.oy = o->y; sc.ow = o->w; sc.oh = o->h;
        }
    }
    float oh = (float)sc.oh;
    sc.u  = oh / 768.0f;
    sc.s  = 0.072f * oh / 141.0f;     // a small emblem
    sc.cx = (float)sc.ox + (float)sc.ow * 0.5f;
    sc.cy = (float)sc.oy + oh * 0.46f;
    sc.lw = 1.0f * sc.u < 1.0f ? 1.0f : 1.0f * sc.u;
    // wide enough for the signature, tall enough for the bar and the signature
    // below and the shards above
    int hx = (int)(0.17f * oh) + 2;
    sc.rx0 = (int)sc.cx - hx; sc.rx1 = (int)sc.cx + hx;
    sc.ry0 = (int)(sc.cy - 0.075f * oh) - 2;
    sc.ry1 = (int)(sc.cy + (SIG_Y + 0.045f) * oh) + 2;
    if (sc.rx0 < 0) sc.rx0 = 0;
    if (sc.ry0 < 0) sc.ry0 = 0;
    if (sc.rx1 > W) sc.rx1 = W;
    if (sc.ry1 > H) sc.ry1 = H;
}

// background: true black for oled panels
void render_bg(uint32_t* dst, const Scene& sc) {
    const size_t n = (size_t)sc.W * (size_t)sc.H;
    for (size_t k = 0; k < n; k++) dst[k] = 0xFF000000u;
}

// the fracture (svg units, computed once). each cut splits the shard that
// holds its anchor point along a line, so a later cut can end on an earlier
// seam and the cracks branch. every cut leaves one seam: the segment where
// the line crossed that shard.
struct SPoly { int n, strip; float x[8], y[8]; uint8_t cut[8]; };
struct Seam { float x0, y0, x1, y1, delay; };      // a crack runs x0,y0 -> x1,y1
struct Move { float cx, cy, ux, uy, dist, rot; };   // shard centroid and its flight
const int MAXSH = 10, MAXSEAM = 8;
SPoly g_shp[MAXSH];
Move  g_mv[MAXSH];
Seam  g_seam[MAXSEAM];
int g_nsh = 0, g_nseam = 0;
float g_seam_dmax = 1.0f;   // farthest seam point from the emblem centre

struct Cut { int strip; float px, py, dx, dy; };
const Cut kCuts[] = {
    {0, 163.0f, 117.0f,  0.93f,  0.37f},
    {0, 139.0f, 141.0f,  0.06f,  1.00f},
    {0, 118.0f, 160.0f,  0.80f,  0.60f},
    {1, 165.0f, 177.0f, -0.82f,  0.57f},
    {1, 183.5f, 197.5f, -0.18f,  0.98f},
};

bool spoly_has(const SPoly& p, float x, float y) {
    int pos = 0, neg = 0;
    for (int i = 0; i < p.n; i++) {
        int j = (i + 1) % p.n;
        float c = (p.x[j] - p.x[i]) * (y - p.y[i]) - (p.y[j] - p.y[i]) * (x - p.x[i]);
        if (c > 0.0f) pos++; else if (c < 0.0f) neg++;
    }
    return !(pos && neg);
}

// sutherland-hodgman on both sides at once; the new edge along the cut is
// flagged, the rest keep their flags
bool spoly_split(const SPoly& p, const Cut& k, SPoly& L, SPoly& R, Seam& sm) {
    float sd[8];
    for (int i = 0; i < p.n; i++) sd[i] = k.dx * (p.y[i] - k.py) - k.dy * (p.x[i] - k.px);
    L.n = R.n = 0; L.strip = R.strip = p.strip;
    float ix[2] = {0, 0}, iy[2] = {0, 0};
    int ni = 0;
    for (int i = 0; i < p.n; i++) {
        int j = (i + 1) % p.n;
        bool li = sd[i] >= 0.0f, lj = sd[j] >= 0.0f;
        SPoly& S = li ? L : R;
        SPoly& O = li ? R : L;
        if (S.n >= 8 || O.n >= 7) return false;
        S.x[S.n] = p.x[i]; S.y[S.n] = p.y[i]; S.cut[S.n] = p.cut[i]; S.n++;
        if (li != lj) {
            float t = sd[i] / (sd[i] - sd[j]);
            float x = p.x[i] + (p.x[j] - p.x[i]) * t, y = p.y[i] + (p.y[j] - p.y[i]) * t;
            S.x[S.n] = x; S.y[S.n] = y; S.cut[S.n] = 1; S.n++;           // leaves along the cut
            O.x[O.n] = x; O.y[O.n] = y; O.cut[O.n] = p.cut[i]; O.n++;    // enters, rest of edge i
            if (ni < 2) { ix[ni] = x; iy[ni] = y; }
            ni++;
        }
    }
    if (ni != 2 || L.n < 3 || R.n < 3) return false;
    // the crack starts at the end nearer the impact
    float d0 = (ix[0] - kImpX) * (ix[0] - kImpX) + (iy[0] - kImpY) * (iy[0] - kImpY);
    float d1 = (ix[1] - kImpX) * (ix[1] - kImpX) + (iy[1] - kImpY) * (iy[1] - kImpY);
    int a = d0 <= d1 ? 0 : 1;
    sm.x0 = ix[a]; sm.y0 = iy[a]; sm.x1 = ix[1 - a]; sm.y1 = iy[1 - a];
    return true;
}

uint32_t g_frng = 0x2545F491u;
float frand2() {
    g_frng ^= g_frng << 13; g_frng ^= g_frng >> 17; g_frng ^= g_frng << 5;
    return (float)(g_frng & 0xFFFFFF) / 16777216.0f;
}

void fracture_setup() {
    if (g_nsh) return;
    const float* src[2] = {kA, kB};
    for (int k = 0; k < 2; k++) {
        SPoly& p = g_shp[g_nsh++];
        p.n = 4; p.strip = k;
        for (int i = 0; i < 4; i++) { p.x[i] = src[k][2 * i]; p.y[i] = src[k][2 * i + 1]; p.cut[i] = 0; }
    }
    float dimp_max = 1.0f;
    for (unsigned c = 0; c < sizeof(kCuts) / sizeof(kCuts[0]); c++) {
        const Cut& k = kCuts[c];
        for (int i = 0; i < g_nsh; i++) {
            if (g_shp[i].strip != k.strip || !spoly_has(g_shp[i], k.px, k.py)) continue;
            SPoly L, R; Seam sm;
            if (g_nsh < MAXSH && g_nseam < MAXSEAM && spoly_split(g_shp[i], k, L, R, sm)) {
                g_shp[i] = L;
                g_shp[g_nsh++] = R;
                g_seam[g_nseam++] = sm;
                float dx = sm.x0 - kImpX, dy = sm.y0 - kImpY;
                float d = fsqrt(dx * dx + dy * dy);
                if (d > dimp_max) dimp_max = d;
            }
            break;
        }
    }
    g_seam_dmax = 1.0f;
    for (int s = 0; s < g_nseam; s++) {
        Seam& sm = g_seam[s];
        float dx = sm.x0 - kImpX, dy = sm.y0 - kImpY;
        sm.delay = fsqrt(dx * dx + dy * dy) / dimp_max;   // 0..1, scaled by the crack time
        for (int e = 0; e < 2; e++) {
            float ex = (e ? sm.x1 : sm.x0) - kSvgCX, ey = (e ? sm.y1 : sm.y0) - kSvgCY;
            float d = fsqrt(ex * ex + ey * ey);
            if (d > g_seam_dmax) g_seam_dmax = d;
        }
    }
    // each shard flies off from the impact side, up and outward, and turns a little
    for (int i = 0; i < g_nsh; i++) {
        const SPoly& p = g_shp[i];
        Move& m = g_mv[i];
        m.cx = m.cy = 0.0f;
        for (int v = 0; v < p.n; v++) { m.cx += p.x[v]; m.cy += p.y[v]; }
        m.cx /= (float)p.n; m.cy /= (float)p.n;
        float ux = m.cx - kSvgCX, uy = m.cy - kSvgCY - 18.0f;
        float ul = fsqrt(ux * ux + uy * uy);
        m.ux = ul > 0.01f ? ux / ul : 0.0f;
        m.uy = ul > 0.01f ? uy / ul : -1.0f;
        m.dist = 9.0f + 9.0f * frand2();
        m.rot = (frand2() - 0.5f) * 0.36f;
    }
}

// primitives
struct Clip { int x0, y0, x1, y1; };   // half-open

// additive soft ellipse, falloff (1 - d^2)^2
void add_glow(uint32_t* bb, int pitch, const Clip& c, float x, float y, float rx, float ry,
              int R, int G, int B, float inten) {
    if (inten <= 0.003f || rx <= 0.0f || ry <= 0.0f) return;
    if (rx < 0.8f) { inten *= rx / 0.8f; rx = 0.8f; }
    if (ry < 0.8f) { inten *= ry / 0.8f; ry = 0.8f; }
    int x0 = (int)(x - rx), x1 = (int)(x + rx) + 1, y0 = (int)(y - ry), y1 = (int)(y + ry) + 1;
    if (x0 < c.x0) x0 = c.x0;
    if (y0 < c.y0) y0 = c.y0;
    if (x1 > c.x1) x1 = c.x1;
    if (y1 > c.y1) y1 = c.y1;
    if (x0 >= x1 || y0 >= y1) return;
    const float irx2 = 1.0f / (rx * rx), iry2 = 1.0f / (ry * ry);
    const float kr = (float)R * inten, kg = (float)G * inten, kb = (float)B * inten;
    if ((x1 - x0) * (y1 - y0) > 6000) {
        // big glows (bloom, flare): falloff from a table, 4 pixels per
        // saturating add, and only the span inside the ellipse
        uint32_t lut[260];
        for (int i = 0; i < 256; i++) {
            float w = 1.0f - (float)i / 256.0f;
            w *= w;
            int ar = (int)(kr * w), ag = (int)(kg * w), ab = (int)(kb * w);
            if (ar > 255) ar = 255;
            if (ag > 255) ag = 255;
            if (ab > 255) ab = 255;
            lut[i] = ((uint32_t)ar << 16) | ((uint32_t)ag << 8) | (uint32_t)ab;
        }
        lut[256] = lut[257] = lut[258] = lut[259] = 0;
        for (int py = y0; py < y1; py++) {
            float dy = (float)py + 0.5f - y;
            float ty = dy * dy * iry2;
            if (ty >= 1.0f) continue;
            float span = rx * fsqrt(1.0f - ty);
            int xa = (int)(x - span), xb = (int)(x + span) + 1;
            if (xa < x0) xa = x0;
            if (xb > x1) xb = x1;
            if (xa >= xb) continue;
            uint32_t* row = bb + (size_t)py * pitch;
            float dx = (float)xa + 0.5f - x;
            float d = dx * dx * irx2 + ty, dd = (2.0f * dx + 1.0f) * irx2;
            const float dd2 = 2.0f * irx2;
            int px = xa;
            uint32_t tmp[4];
            for (; px + 4 <= xb; px += 4) {
                for (int k = 0; k < 4; k++) {
                    int i = (int)(d * 256.0f);
                    tmp[k] = lut[i < 0 ? 0 : (i > 256 ? 256 : i)];
                    d += dd; dd += dd2;
                }
                st4(row + px, __builtin_ia32_paddusb128(ld4(row + px), ld4(tmp)));
            }
            for (; px < xb; px++) {
                int i = (int)(d * 256.0f);
                uint32_t a = lut[i < 0 ? 0 : (i > 256 ? 256 : i)];
                d += dd; dd += dd2;
                if (a) row[px] = addp(row[px], (int)((a >> 16) & 255u), (int)((a >> 8) & 255u), (int)(a & 255u));
            }
        }
        return;
    }
    for (int py = y0; py < y1; py++) {
        float dy = (float)py + 0.5f - y;
        float ty = dy * dy * iry2;
        if (ty >= 1.0f) continue;
        uint32_t* row = bb + (size_t)py * pitch;
        for (int px = x0; px < x1; px++) {
            float dx = (float)px + 0.5f - x;
            float d = dx * dx * irx2 + ty;
            if (d >= 1.0f) continue;
            float w = (1.0f - d);
            w *= w;
            int ar = (int)(kr * w), ag = (int)(kg * w), ab = (int)(kb * w);
            if (ar | ag | ab) row[px] = addp(row[px], ar, ag, ab);
        }
    }
}

// a light sweep across the metal (and the gold): a soft band along (nx, ny)
struct Shine { bool on; float nx, ny, pos, width, amt; };
inline float shine_at(const Shine* sh, float x, float y) {
    if (!sh || !sh->on) return 0.0f;
    float s = (x * sh->nx + y * sh->ny - sh->pos) / sh->width;
    float b = 1.0f - s * s;
    return b > 0.0f ? b * b * sh->amt : 0.0f;
}

// fill wipe for the opening: the fill shows behind a soft front moving along
// (nx, ny)
struct Wipe { bool on; float nx, ny, pos, soft; };
Wipe g_wipe = {false, 0, 0, 0, 1};

// vertical body gradient, read by draw_convex
struct Grad { bool on; float y0, y1; uint32_t top, bottom; };
Grad g_grad = {false, 0, 1, 0, 0};

// anti-aliased convex polygon (up to 8 corners): fill (alpha fa) plus a
// centred edge line (alpha ea)
void draw_convex(uint32_t* bb, int pitch, const Clip& c, const float* X, const float* Y, int n,
                 uint32_t fill, float fa, uint32_t edge, float ea, float lw, const Shine* sh) {
    float ea_[8], eb_[8], ec_[8];
    float area = 0.0f;
    for (int i = 0; i < n; i++) {
        int j = (i + 1) % n;
        area += X[i] * Y[j] - X[j] * Y[i];
    }
    float sg = area >= 0.0f ? 1.0f : -1.0f;
    int ne = 0;
    for (int i = 0; i < n; i++) {
        int j = (i + 1) % n;
        float ex = X[j] - X[i], ey = Y[j] - Y[i];
        float len = fsqrt(ex * ex + ey * ey);
        if (len < 0.01f) continue;
        float k = sg / len;
        ea_[ne] = -ey * k;
        eb_[ne] = ex * k;
        ec_[ne] = (ey * X[i] - ex * Y[i]) * k;
        ne++;
    }
    if (ne < 3) return;
    float mnx = X[0], mxx = X[0], mny = Y[0], mxy = Y[0];
    for (int i = 1; i < n; i++) {
        if (X[i] < mnx) mnx = X[i];
        if (X[i] > mxx) mxx = X[i];
        if (Y[i] < mny) mny = Y[i];
        if (Y[i] > mxy) mxy = Y[i];
    }
    float pad = lw + 1.5f;
    int x0 = (int)(mnx - pad), x1 = (int)(mxx + pad) + 1, y0 = (int)(mny - pad), y1 = (int)(mxy + pad) + 1;
    if (x0 < c.x0) x0 = c.x0;
    if (y0 < c.y0) y0 = c.y0;
    if (x1 > c.x1) x1 = c.x1;
    if (y1 > c.y1) y1 = c.y1;
    if (x0 >= x1 || y0 >= y1) return;
    const float half = lw * 0.5f;
    const float fa256 = sat(fa) * 256.0f, ea256 = sat(ea) * 256.0f;
    for (int py = y0; py < y1; py++) {
        float fy = (float)py + 0.5f, fx0 = (float)x0 + 0.5f;
        float d[8];
        for (int i = 0; i < ne; i++) d[i] = ea_[i] * fx0 + eb_[i] * fy + ec_[i];
        uint32_t* row = bb + (size_t)py * pitch;
        uint32_t rowcol = fill;
        if (g_grad.on) rowcol = mixp(g_grad.top, g_grad.bottom, to256((fy - g_grad.y0) / (g_grad.y1 - g_grad.y0)));
        for (int px = x0; px < x1; px++) {
            float m = d[0];
            for (int i = 1; i < ne; i++) if (d[i] < m) m = d[i];
            for (int i = 0; i < ne; i++) d[i] += ea_[i];
            if (m < -pad) continue;
            uint32_t o = row[px];
            float cf = m + 0.5f;
            if (cf > 0.0f && fa256 > 0.0f && g_wipe.on) {
                float wv = (g_wipe.pos - ((float)px * g_wipe.nx + fy * g_wipe.ny)) / g_wipe.soft;
                cf *= wv <= 0.0f ? 0.0f : (wv >= 1.0f ? 1.0f : wv * wv * (3.0f - 2.0f * wv));
            }
            if (cf > 0.0f && fa256 > 0.0f) {
                if (cf > 1.0f) cf = 1.0f;
                uint32_t col = rowcol;
                float b = shine_at(sh, (float)px, fy);
                if (b > 0.0f) col = mixp(col, 0xFFFFFFFFu, to256(b));
                o = mixp(o, col, (uint32_t)(cf * fa256));
            }
            if (ea256 > 0.0f) {
                float ce = half + 0.5f - fabsf_(m);
                if (ce > 0.0f) {
                    if (ce > 1.0f) ce = 1.0f;
                    o = mixp(o, edge, (uint32_t)(ce * ea256));
                }
            }
            row[px] = o;
        }
    }
}

// partial outline: frac of the perimeter from vertex 0 in path order. returns
// the pen head position.
void draw_stroke(uint32_t* bb, int pitch, const Clip& c, const float* PX, const float* PY, float frac, float lw,
                 uint32_t col, float alpha, float* hx, float* hy) {
    float L[4], tot = 0.0f;
    for (int i = 0; i < 4; i++) {
        int j = (i + 1) & 3;
        float ex = PX[j] - PX[i], ey = PY[j] - PY[i];
        L[i] = fsqrt(ex * ex + ey * ey);
        tot += L[i];
    }
    float want = sat(frac) * tot;
    float sx0[4], sy0[4], sx1[4], sy1[4];
    int ns = 0;
    *hx = PX[0]; *hy = PY[0];
    for (int i = 0; i < 4 && want > 0.0f; i++) {
        int j = (i + 1) & 3;
        float k = want >= L[i] ? 1.0f : want / L[i];
        sx0[ns] = PX[i]; sy0[ns] = PY[i];
        sx1[ns] = PX[i] + (PX[j] - PX[i]) * k;
        sy1[ns] = PY[i] + (PY[j] - PY[i]) * k;
        *hx = sx1[ns]; *hy = sy1[ns];
        ns++;
        want -= L[i];
    }
    if (!ns) return;
    float mnx = sx0[0], mxx = sx0[0], mny = sy0[0], mxy = sy0[0];
    for (int i = 0; i < ns; i++) {
        float xs[2] = {sx0[i], sx1[i]}, ys[2] = {sy0[i], sy1[i]};
        for (int k = 0; k < 2; k++) {
            if (xs[k] < mnx) mnx = xs[k];
            if (xs[k] > mxx) mxx = xs[k];
            if (ys[k] < mny) mny = ys[k];
            if (ys[k] > mxy) mxy = ys[k];
        }
    }
    float pad = lw + 1.5f;
    int x0 = (int)(mnx - pad), x1 = (int)(mxx + pad) + 1, y0 = (int)(mny - pad), y1 = (int)(mxy + pad) + 1;
    if (x0 < c.x0) x0 = c.x0;
    if (y0 < c.y0) y0 = c.y0;
    if (x1 > c.x1) x1 = c.x1;
    if (y1 > c.y1) y1 = c.y1;
    const float half = lw * 0.5f, lim2 = (half + 1.0f) * (half + 1.0f);
    const float a256 = sat(alpha) * 256.0f;
    for (int py = y0; py < y1; py++) {
        float fy = (float)py + 0.5f;
        uint32_t* row = bb + (size_t)py * pitch;
        for (int px = x0; px < x1; px++) {
            float fx = (float)px + 0.5f;
            float best = lim2;
            for (int i = 0; i < ns; i++) {
                float vx = sx1[i] - sx0[i], vy = sy1[i] - sy0[i];
                float wx = fx - sx0[i], wy = fy - sy0[i];
                float vv = vx * vx + vy * vy;
                float t = vv > 0.0001f ? (wx * vx + wy * vy) / vv : 0.0f;
                t = sat(t);
                float qx = wx - vx * t, qy = wy - vy * t;
                float d2 = qx * qx + qy * qy;
                if (d2 < best) best = d2;
            }
            if (best >= lim2) continue;
            float cov = half + 0.5f - fsqrt(best);
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            row[px] = mixp(row[px], col, (uint32_t)(cov * a256));
        }
    }
}

// anti-aliased line segment with round caps, blended over
void draw_seg(uint32_t* bb, int pitch, const Clip& c, float ax, float ay, float bx, float by, float w,
              uint32_t col, float alpha, const Shine* sh, uint32_t hi) {
    if (alpha <= 0.003f) return;
    if (w < 0.8f) { alpha *= w / 0.8f; w = 0.8f; }
    const float half = w * 0.5f, pad = half + 1.5f;
    int x0 = (int)((ax < bx ? ax : bx) - pad), x1 = (int)((ax > bx ? ax : bx) + pad) + 1;
    int y0 = (int)((ay < by ? ay : by) - pad), y1 = (int)((ay > by ? ay : by) + pad) + 1;
    if (x0 < c.x0) x0 = c.x0;
    if (y0 < c.y0) y0 = c.y0;
    if (x1 > c.x1) x1 = c.x1;
    if (y1 > c.y1) y1 = c.y1;
    if (x0 >= x1 || y0 >= y1) return;
    const float vx = bx - ax, vy = by - ay, vv = vx * vx + vy * vy;
    const float ivv = vv > 0.0001f ? 1.0f / vv : 0.0f;
    const float lim2 = (half + 0.5f) * (half + 0.5f);
    const float a256 = sat(alpha) * 256.0f;
    for (int py = y0; py < y1; py++) {
        float fy = (float)py + 0.5f;
        uint32_t* row = bb + (size_t)py * pitch;
        for (int px = x0; px < x1; px++) {
            float fx = (float)px + 0.5f;
            float wx = fx - ax, wy = fy - ay;
            float t = sat((wx * vx + wy * vy) * ivv);
            float qx = wx - vx * t, qy = wy - vy * t;
            float d2 = qx * qx + qy * qy;
            if (d2 >= lim2) continue;
            float cov = half + 0.5f - fsqrt(d2);
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            uint32_t k = col;
            float b = shine_at(sh, fx, fy);
            if (b > 0.0f) k = mixp(k, hi, to256(b));
            row[px] = mixp(row[px], k, (uint32_t)(cov * a256));
        }
    }
}

// additive soft line: the glow of a seam, falloff (1 - d^2)^2 across it
void add_seg(uint32_t* bb, int pitch, const Clip& c, float ax, float ay, float bx, float by, float r,
             int R, int G, int B, float inten) {
    if (inten <= 0.004f) return;
    if (r < 0.8f) { inten *= r / 0.8f; r = 0.8f; }
    const float pad = r + 1.0f;
    int x0 = (int)((ax < bx ? ax : bx) - pad), x1 = (int)((ax > bx ? ax : bx) + pad) + 1;
    int y0 = (int)((ay < by ? ay : by) - pad), y1 = (int)((ay > by ? ay : by) + pad) + 1;
    if (x0 < c.x0) x0 = c.x0;
    if (y0 < c.y0) y0 = c.y0;
    if (x1 > c.x1) x1 = c.x1;
    if (y1 > c.y1) y1 = c.y1;
    if (x0 >= x1 || y0 >= y1) return;
    const float vx = bx - ax, vy = by - ay, vv = vx * vx + vy * vy;
    const float ivv = vv > 0.0001f ? 1.0f / vv : 0.0f;
    const float ir2 = 1.0f / (r * r);
    const float kr = (float)R * inten, kg = (float)G * inten, kb = (float)B * inten;
    for (int py = y0; py < y1; py++) {
        float fy = (float)py + 0.5f;
        uint32_t* row = bb + (size_t)py * pitch;
        for (int px = x0; px < x1; px++) {
            float fx = (float)px + 0.5f;
            float wx = fx - ax, wy = fy - ay;
            float t = sat((wx * vx + wy * vy) * ivv);
            float qx = wx - vx * t, qy = wy - vy * t;
            float d2 = (qx * qx + qy * qy) * ir2;
            if (d2 >= 1.0f) continue;
            float k = 1.0f - d2;
            k *= k;
            int ar = (int)(kr * k), ag = (int)(kg * k), ab = (int)(kb * k);
            if (ar | ag | ab) row[px] = addp(row[px], ar, ag, ab);
        }
    }
}

// the signature, rasterized once per output size into a coverage mask by
// the bsp (or the gui after a mode change) while nobody else draws it; the
// frame owner only reads it once g_sig_ok is set.
const char* const kSigText = "a product of Amanaric";
const int SIG_MAXB = 96 * 1024;
uint8_t g_sig[SIG_MAXB];
int g_sig_w = 0, g_sig_h = 0, g_sig_oh = 0;
volatile int g_sig_ok = 0;
float g_sig_seen = -1.0f;   // anim time the mask was first drawn (late font)

void sig_build(const Scene& sc) {
    if (g_sig_ok && g_sig_oh == sc.oh) return;
    g_sig_ok = 0;
    __sync_synchronize();
    if (!FontTTF::Loaded()) return;
    float pxh = SIG_PX * (float)sc.oh;
    if (pxh < 11.0f) pxh = 11.0f;
    const int track26 = (int)(0.075f * pxh * 64.0f);   // open tracking reads as a signature
    const int asc = tt_ascent_face(0, pxh);
    const int h = (int)(pxh * 1.3f) + 3;
    // pass 0 measures, pass 1 draws
    int w = 0;
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) {
            if (w <= 0 || w * h > SIG_MAXB) return;
            for (int i = 0; i < w * h; i++) g_sig[i] = 0;
        }
        int pen26 = 2 * 64, maxx = 0;
        unsigned int prev = 0;
        for (const char* p = kSigText; *p; p++) {
            unsigned int cp = (unsigned char)*p;
            if (prev) pen26 += tt_kern_face(0, prev, cp, pxh) + track26;
            int gw = 0, gh = 0, gx = 0, gy = 0, adv = 0;
            unsigned char* bm = tt_raster_face(0, cp, pxh, &gw, &gh, &gx, &gy, &adv);
            int ox = ((pen26 + 32) >> 6) + gx, oy = asc + gy;
            if (bm) {
                if (ox + gw > maxx) maxx = ox + gw;
                if (pass == 1) {
                    for (int y = 0; y < gh; y++) {
                        int ty = oy + y;
                        if (ty < 0 || ty >= h) continue;
                        for (int x = 0; x < gw; x++) {
                            int tx = ox + x;
                            if (tx < 0 || tx >= w) continue;
                            int v = bm[y * gw + x];
                            v = v + (v * (255 - v)) / 340;   // the ui's coverage lift
                            if (v > 255) v = 255;
                            if (v > g_sig[ty * w + tx]) g_sig[ty * w + tx] = (uint8_t)v;
                        }
                    }
                }
                tt_free_bitmap(bm);
            }
            pen26 += adv;
            prev = cp;
        }
        if (pass == 0) w = maxx + 3;
    }
    g_sig_w = w; g_sig_h = h; g_sig_oh = sc.oh;
    __sync_synchronize();
    g_sig_ok = 1;
}

void draw_sig(uint32_t* bb, int pitch, const Clip& c, const Scene& sc, float alpha) {
    if (alpha <= 0.003f || !g_sig_ok) return;
    const int x0 = (int)(sc.cx - (float)g_sig_w * 0.5f + 0.5f);
    const int y0 = (int)(sc.cy + SIG_Y * (float)sc.oh + 0.5f);
    const uint32_t col = rgb(236, 230, 219);   // warm white, faint over black
    const uint32_t a = to256(alpha);
    for (int y = 0; y < g_sig_h; y++) {
        int py = y0 + y;
        if (py < c.y0 || py >= c.y1) continue;
        uint32_t* row = bb + (size_t)py * pitch;
        const uint8_t* m = g_sig + y * g_sig_w;
        for (int x = 0; x < g_sig_w; x++) {
            if (!m[x]) continue;
            int px = x0 + x;
            if (px < c.x0 || px >= c.x1) continue;
            row[px] = mixp(row[px], col, (a * m[x] + 128u) >> 8);
        }
    }
}

// the emblem in one pose: where it is, how far the shards are apart, and
// what the cracks and the gold look like
struct Look {
    float ox, oy;            // translation, px
    float ax, ay, sx, sy;    // scale about an anchor (squash, swell)
    float rot;               // lean about the anchor, radians
    float spread;            // 0 whole .. 1 shards at full flight
    float body_a, edge_a;
    float gold_body;         // body turns to gold (tail)
    float bright;            // body flares to white gold (tail)
    float crack, crack_a;    // crack progress (0..1 of the crack time)
    float seam;              // gold in the seams
    float molten;            // 1 hot, 0 cooled metal gold
    float glow;              // warm light around the seams
    float retreat;           // shutdown: lit part of the seams by distance, < 0 off
    Shine sh;
};

const uint32_t kSilverT = 0xFFDADDE3u, kSilverB = 0xFF8E95A2u;   // brushed metal
const uint32_t kGoldT   = 0xFFFFDC93u, kGoldB   = 0xFFB08236u;
const uint32_t kGold    = 0xFFE2B45Au, kGoldHi  = 0xFFFFEBB4u, kMolten = 0xFFFFF4DCu;
const uint32_t kEdge    = 0xFFE8EBF0u, kFlare   = 0xFFFFF6E6u;

void look_init(Look& L, const Scene& sc) {
    L.ox = L.oy = 0.0f;
    L.ax = sc.cx; L.ay = sc.cy; L.sx = L.sy = 1.0f; L.rot = 0.0f;
    L.spread = 0.0f;
    L.body_a = 1.0f; L.edge_a = 0.5f;
    L.gold_body = 0.0f; L.bright = 0.0f;
    L.crack = -1.0f; L.crack_a = 0.0f;
    L.seam = 0.0f; L.molten = 0.0f; L.glow = 0.0f;
    L.retreat = -1.0f;
    L.sh.on = false;
}

// svg point -> screen, through the whole-emblem transform
inline void xf(const Scene& sc, const Look& L, float x, float y, float* X, float* Y) {
    float px = sc.cx + (x - kSvgCX) * sc.s, py = sc.cy + (y - kSvgCY) * sc.s;
    float dx = (px - L.ax) * L.sx, dy = (py - L.ay) * L.sy;
    if (L.rot != 0.0f) {
        float cs = fcos(L.rot), sn = fsin(L.rot);
        float rx = dx * cs - dy * sn;
        dy = dx * sn + dy * cs;
        dx = rx;
    }
    *X = L.ax + dx + L.ox;
    *Y = L.ay + dy + L.oy;
}

// shard point: turned about its centroid and flown out, then the transform
inline void xf_sh(const Scene& sc, const Look& L, const Move& m, float cs, float sn, float x, float y,
                  float* X, float* Y) {
    float dx = x - m.cx, dy = y - m.cy;
    float rx = m.cx + dx * cs - dy * sn + m.ux * m.dist * L.spread;
    float ry = m.cy + dx * sn + dy * cs + m.uy * m.dist * L.spread;
    xf(sc, L, rx, ry, X, Y);
}

inline float seam_w(const Scene& sc) { float w = 1.55f * sc.u; return w < 1.3f ? 1.3f : w; }

void draw_emblem(uint32_t* bb, int pitch, const Clip& c, const Scene& sc, const Look& L) {
    if (L.body_a <= 0.003f && L.seam <= 0.003f && L.glow <= 0.003f) return;
    float tx, ty, bx_, by_;
    xf(sc, L, kSvgCX, kSvgTop, &tx, &ty);
    xf(sc, L, kSvgCX, kSvgBot, &bx_, &by_);
    uint32_t top = mixp(kSilverT, kGoldT, to256(L.gold_body));
    uint32_t bot = mixp(kSilverB, kGoldB, to256(L.gold_body));
    if (L.bright > 0.0f) { top = mixp(top, kFlare, to256(L.bright)); bot = mixp(bot, kFlare, to256(L.bright)); }
    g_grad.on = true;
    g_grad.y0 = ty; g_grad.y1 = by_;
    g_grad.top = top; g_grad.bottom = bot;
    uint32_t edge = mixp(kEdge, kGoldHi, to256(L.gold_body));
    const float sw = seam_w(sc);
    uint32_t gold = mixp(kGold, kMolten, to256(L.molten));
    if (L.bright > 0.0f) gold = mixp(gold, kFlare, to256(L.bright));
    const int gR = 255, gG = 168 + (int)(40.0f * L.molten), gB = 70 + (int)(60.0f * L.molten);
    const bool whole = L.spread <= 0.0005f;
    float X[8], Y[8];
    if (whole) {
        // whole strips: no hairline where two shards would meet
        const float* src[2] = {kA, kB};
        for (int k = 0; k < 2; k++) {
            for (int i = 0; i < 4; i++) xf(sc, L, src[k][2 * i], src[k][2 * i + 1], &X[i], &Y[i]);
            draw_convex(bb, pitch, c, X, Y, 4, top, L.body_a, edge, L.edge_a, sc.lw, &L.sh);
        }
    } else {
        for (int i = 0; i < g_nsh; i++) {
            const SPoly& p = g_shp[i];
            const Move& m = g_mv[i];
            float an = m.rot * L.spread, cs = fcos(an), sn = fsin(an);
            for (int v = 0; v < p.n; v++) xf_sh(sc, L, m, cs, sn, p.x[v], p.y[v], &X[v], &Y[v]);
            draw_convex(bb, pitch, c, X, Y, p.n, top, L.body_a, edge, L.edge_a, sc.lw, &L.sh);
            // broken faces: gold flows onto them as the gaps close
            for (int v = 0; v < p.n; v++) {
                if (!p.cut[v]) continue;
                int u = (v + 1) % p.n;
                if (L.glow > 0.0f) add_seg(bb, pitch, c, X[v], Y[v], X[u], Y[u], sw * 2.6f, gR, gG, gB, 0.45f * L.glow);
                draw_seg(bb, pitch, c, X[v], Y[v], X[u], Y[u], sw * 0.8f, gold, L.seam * L.body_a, &L.sh, kMolten);
            }
        }
    }
    g_grad.on = false;
    // cracks: white hairlines racing out from the impact
    if (whole && L.crack > 0.0f && L.crack_a > 0.003f) {
        const float lw = 0.85f * sc.lw;
        for (int s = 0; s < g_nseam; s++) {
            const Seam& sm = g_seam[s];
            float pr = sat((L.crack - 0.55f * sm.delay) / 0.45f);
            if (pr <= 0.0f) continue;
            pr = ease_out3(pr);
            float x0, y0, x1, y1;
            xf(sc, L, sm.x0, sm.y0, &x0, &y0);
            xf(sc, L, sm.x0 + (sm.x1 - sm.x0) * pr, sm.y0 + (sm.y1 - sm.y0) * pr, &x1, &y1);
            draw_seg(bb, pitch, c, x0, y0, x1, y1, lw, 0xFFFAFCFFu, L.crack_a, nullptr, 0);
            if (pr < 1.0f) {
                add_glow(bb, pitch, c, x1, y1, 3.2f * sc.u, 3.2f * sc.u, 190, 210, 255, 0.55f * L.crack_a);
                add_glow(bb, pitch, c, x1, y1, 1.2f * sc.u, 1.2f * sc.u, 255, 255, 255, 0.8f * L.crack_a);
            }
        }
    }
    // the mended seams
    if (whole && L.seam > 0.003f) {
        for (int s = 0; s < g_nseam; s++) {
            const Seam& sm = g_seam[s];
            if (L.retreat < 0.0f) {
                float x0, y0, x1, y1;
                xf(sc, L, sm.x0, sm.y0, &x0, &y0);
                xf(sc, L, sm.x1, sm.y1, &x1, &y1);
                if (L.glow > 0.0f) add_seg(bb, pitch, c, x0, y0, x1, y1, sw * 3.0f, gR, gG, gB, 0.42f * L.glow);
                draw_seg(bb, pitch, c, x0, y0, x1, y1, sw, gold, L.seam, &L.sh, kGoldHi);
                continue;
            }
            // shutdown: the light drains toward the centre; the part still lit
            // burns hottest at its edge
            const int NS = 8;
            for (int k = 0; k < NS; k++) {
                float t0 = (float)k / NS, t1 = (float)(k + 1) / NS, tm = (t0 + t1) * 0.5f;
                float mx = sm.x0 + (sm.x1 - sm.x0) * tm - kSvgCX, my = sm.y0 + (sm.y1 - sm.y0) * tm - kSvgCY;
                float d = fsqrt(mx * mx + my * my) / g_seam_dmax;
                float g = (L.retreat - d) / 0.10f;
                float lit = sat(g);
                if (lit <= 0.0f) continue;
                float hot = g < 3.0f ? fexpn(-(g - 0.5f) * (g - 0.5f) * 0.9f) : 0.0f;
                float x0, y0, x1, y1;
                xf(sc, L, sm.x0 + (sm.x1 - sm.x0) * t0, sm.y0 + (sm.y1 - sm.y0) * t0, &x0, &y0);
                xf(sc, L, sm.x0 + (sm.x1 - sm.x0) * t1, sm.y0 + (sm.y1 - sm.y0) * t1, &x1, &y1);
                add_seg(bb, pitch, c, x0, y0, x1, y1, sw * 2.4f, 255, 180, 90, (0.10f + 0.32f * hot) * lit * L.seam);
                draw_seg(bb, pitch, c, x0, y0, x1, y1, sw, mixp(kGold, kMolten, to256(hot)), lit * L.seam, nullptr, 0);
            }
        }
    }
}


// loading bar under the emblem: a hairline track with the filled part and a
// soft glint at its head; the right end is anti-aliased so slow progress
// still moves every frame
float g_bar = 0.0f, g_bar_alpha = 0.0f;
void draw_bar(uint32_t* bb, int pitch, const Clip& c, const Scene& sc, float p, float al) {
    if (al <= 0.003f) return;
    const float oh = (float)sc.oh;
    // a hairline: 1 px at 1080p, rounded ends, filled part in soft white with
    // a small glint riding its head
    const float bw = 0.085f * oh, x0 = sc.cx - bw * 0.5f, x1 = x0 + bw;
    const float xe = x0 + bw * sat(p);
    float th = 1.0f * sc.u;
    if (th < 1.0f) th = 1.0f;
    const float yc = sc.cy + 0.092f * oh;
    const float hr = th * 0.5f;
    int ya = (int)(yc - hr - 1.0f), yb = (int)(yc + hr + 1.0f) + 1;
    for (int py = ya; py < yb; py++) {
        if (py < c.y0 || py >= c.y1) continue;
        float fy = (float)py + 0.5f;
        uint32_t* row = bb + (size_t)py * pitch;
        for (int px = (int)(x0 - 1.0f); px <= (int)(x1 + 1.0f); px++) {
            if (px < c.x0 || px >= c.x1) continue;
            float fx = (float)px + 0.5f;
            // capsule distance (rounded ends)
            float qx = fx < x0 + hr ? x0 + hr - fx : (fx > x1 - hr ? fx - (x1 - hr) : 0.0f);
            float dy = fy - yc;
            float d = fsqrt(qx * qx + dy * dy) - hr;
            float cov = sat(0.5f - d);
            if (cov <= 0.0f) continue;
            uint32_t o = row[px];
            o = mixp(o, 0xFFFFFFFFu, to256(0.11f * al * cov));
            float cf = sat(xe - (float)px);       // filled part, antialiased head
            if (cf > 0.0f) o = mixp(o, rgb(238, 240, 245), to256(0.90f * al * cov * cf));
            row[px] = o;
        }
    }
    if (p > 0.002f && p < 0.999f)
        add_glow(bb, pitch, c, xe, yc, 5.0f * sc.u, 2.2f * sc.u, 190, 205, 240, 0.45f * al);
}

// the formation pose at anim time a
void form_look(const Scene& sc, float a, Look& L) {
    look_init(L, sc);
    const float oh = (float)sc.oh;
    if (a < LAND) {
        // all of it pivots on the corner that will land
        L.ax = sc.cx;
        L.ay = sc.cy + (kImpY - kSvgCY) * sc.s;
        if (a < TAKEOFF) {
            // the crouch: it settles into itself, then lets go fast
            float u = (a - LIFT0) / CROUCH;
            float c = u < 0.7f ? smooth(u / 0.7f) : 1.0f - smooth((u - 0.7f) / 0.3f);
            L.sy = 1.0f - 0.045f * c;
            L.sx = 1.0f + 0.022f * c;
        } else {
            // flight: one parabola, so it slows into the top, hangs, and
            // speeds up on the way down; a little stretch with the speed
            // and a slight lean that settles before it lands
            float t = (a - TAKEOFF) / (LAND - TAKEOFF);
            L.oy = -LIFT_H * oh * 4.0f * t * (1.0f - t);
            float v = fabsf_(1.0f - 2.0f * t);
            L.sy = 1.0f + 0.03f * v;
            L.sx = 1.0f - 0.015f * v;
            L.rot = -0.04f * fsin(PI * t);
        }
    } else {
        // landing: a damped squash about the corner that hit
        float t = a - LAND;
        float k = t < 700.0f ? fexpn(-t / 80.0f) * fcos(2.0f * PI * t / 210.0f) : 0.0f;
        L.ax = sc.cx;
        L.ay = sc.cy + (kImpY - kSvgCY) * sc.s;
        L.sy = 1.0f - 0.075f * k;
        L.sx = 1.0f + 0.035f * k;
    }
    if (a >= CRACK0 && a < SHAT0 + 20.0f) {
        L.crack = (a - CRACK0) / CRACK_DUR;
        // the cracks dim once run, then strain bright just before they give
        float strain = smooth((a - (SHAT0 - 70.0f)) / 70.0f);
        L.crack_a = 1.0f - 0.35f * smooth((a - CRACK0 - CRACK_DUR) / 80.0f) + 0.35f * strain;
    }
    if (a >= SHAT0) {
        float out = ease_out3((a - SHAT0) / SHAT_DUR);
        float drift = 0.08f * smooth((a - SHAT0 - SHAT_DUR * 0.6f) / 260.0f);   // they hang, still drifting
        float back = ease_io3((a - BACK0) / (JOIN - BACK0));
        L.spread = (out + drift) * (1.0f - back);
        if (L.spread > 0.0005f) L.crack_a = 0.0f;
    }
    // gold runs into the gaps as they close, molten, and cools after the join
    L.seam = smooth((a - GOLD0) / (JOIN - GOLD0 - 60.0f));
    L.molten = a < JOIN ? 1.0f : 1.0f - smooth((a - JOIN) / COOL);
    float pulse = a >= JOIN ? fexpn(-(a - JOIN) / 150.0f) : 0.0f;
    L.glow = L.seam * (0.10f + 0.55f * L.molten) + 0.9f * pulse;
    if (a > SHINE0) {
        // hold: light glances across the metal and along the gold
        float ph = a - SHINE0;
        ph -= HOLD_CYC * (float)(int)(ph / HOLD_CYC);
        if (ph < 900.0f) {
            L.sh.on = true;
            L.sh.nx = 0.857f; L.sh.ny = -0.514f;
            float span = 0.06f * oh;
            float cdot = sc.cx * L.sh.nx + sc.cy * L.sh.ny;
            L.sh.pos = cdot - span + 2.0f * span * ease_io3(ph / 900.0f);
            L.sh.width = 0.016f * oh;
            L.sh.amt = 0.30f * (0.5f - 0.5f * fcos(2.0f * PI * ph / 900.0f));
        }
    }
}

// chips knocked off when the shards spring apart, falling inside the
// formation rect
struct Chip { float x0, y0, vx, vy, life, sz, rot0, w; };
const int NCHIP = 16;
Chip g_chip[NCHIP];
int g_chip_oh = 0;

void chips_setup(const Scene& sc) {
    if (g_chip_oh == sc.oh) return;
    const float oh = (float)sc.oh, hu = oh / 1000.0f;
    uint32_t save = g_frng;
    g_frng = 0x68E31DA4u;
    for (int i = 0; i < NCHIP; i++) {
        Chip& ch = g_chip[i];
        const Seam& sm = g_seam[i % (g_nseam ? g_nseam : 1)];
        float t = frand2();
        float px = sm.x0 + (sm.x1 - sm.x0) * t, py = sm.y0 + (sm.y1 - sm.y0) * t;
        ch.x0 = sc.cx + (px - kSvgCX) * sc.s;
        ch.y0 = sc.cy + (py - kSvgCY) * sc.s;
        float ang = -PI * 0.5f + (frand2() + frand2() - 1.0f) * 1.5f;
        float sp = (0.05f + 0.12f * frand2()) * hu;
        ch.vx = fcos(ang) * sp;
        ch.vy = fsin(ang) * sp;
        ch.life = 360.0f + 280.0f * frand2();
        ch.sz = (0.0012f + 0.0018f * frand2()) * oh;
        ch.rot0 = frand2() * 6.28f;
        ch.w = (frand2() - 0.5f) * 0.03f;
    }
    g_frng = save;
    g_chip_oh = sc.oh;
}

void draw_chips(uint32_t* bb, int pitch, const Clip& c, const Scene& sc, float t) {
    if (t < 0.0f) return;
    const float gs = 0.45f * (float)sc.oh / 1000000.0f;
    for (int i = 0; i < NCHIP; i++) {
        const Chip& ch = g_chip[i];
        if (t > ch.life) continue;
        float x = ch.x0 + ch.vx * t, y = ch.y0 + ch.vy * t + 0.5f * gs * t * t;
        float al = 1.0f - t / ch.life;
        al *= al;
        float ang = ch.rot0 + ch.w * t, cs = fcos(ang), sn = fsin(ang);
        float lx[3] = {-ch.sz, ch.sz, 0.2f * ch.sz}, ly[3] = {-0.6f * ch.sz, -0.3f * ch.sz, 0.8f * ch.sz};
        float X[3], Y[3];
        for (int k = 0; k < 3; k++) { X[k] = x + lx[k] * cs - ly[k] * sn; Y[k] = y + lx[k] * sn + ly[k] * cs; }
        uint32_t col = mixp(kSilverB, kSilverT, to256(0.5f + 0.5f * cs));
        draw_convex(bb, pitch, c, X, Y, 3, col, al, 0, 0.0f, 1.0f, nullptr);
    }
}

// signature alpha in the formation and hold
const float SIG_A = 0.36f;
float sig_alpha(float a) {
    if (!g_sig_ok) return 0.0f;
    if (g_sig_seen < 0.0f) g_sig_seen = a;
    float s0 = g_sig_seen > SIG0 ? g_sig_seen : SIG0;
    return SIG_A * smooth((a - s0) / SIG_FADE);
}

// the opening: both outlines traced by a pen of light, then a soft front
// fills them with metal, settling into the kintsugi silver
void draw_trace(uint32_t* bb, int pitch, const Clip& c, const Scene& sc, float a) {
    const float oh = (float)sc.oh;
    float k1 = ease_io3((a - FILL0) / (FILL1 - FILL0));
    float k2 = ease_out5((a - FILL1) / (FORMED - FILL1));
    float fa = k1 <= 0.0f ? 0.0f : 0.55f + 0.45f * k2;
    const float eh = 0.075f * oh;
    g_wipe.on = k1 < 1.0f;
    g_wipe.nx = 0.6f; g_wipe.ny = -0.8f;
    g_wipe.soft = 0.05f * oh;
    {
        float d0 = (sc.cx - eh) * g_wipe.nx + (sc.cy + eh) * g_wipe.ny;   // bottom left
        float d1 = (sc.cx + eh) * g_wipe.nx + (sc.cy - eh) * g_wipe.ny;   // top right
        g_wipe.pos = d0 + (d1 - d0 + g_wipe.soft) * k1;
    }
    g_grad.on = true;
    g_grad.y0 = sc.cy + (kSvgTop - kSvgCY) * sc.s;
    g_grad.y1 = sc.cy + (kSvgBot - kSvgCY) * sc.s;
    g_grad.top = mixp(0xFFB0B3BAu, kSilverT, to256(k2));
    g_grad.bottom = mixp(0xFF767B86u, kSilverB, to256(k2));
    float sp = ease_io3((a - STROKE0) / (STROKE1 - STROKE0));
    bool stroking = sp < 1.0f;
    float settle = smooth((a - FILL1) / (FORMED - FILL1));
    uint32_t edge = mixp(0xFFF4F6FAu, kEdge, to256(settle));
    float ea = stroking ? 0.0f : 1.0f - 0.5f * settle;
    float X[2][4], Y[2][4];
    const float* src[2] = {kA, kB};
    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < 4; i++) {
            X[k][i] = sc.cx + (src[k][2 * i] - kSvgCX) * sc.s;
            Y[k][i] = sc.cy + (src[k][2 * i + 1] - kSvgCY) * sc.s;
        }
        draw_convex(bb, pitch, c, X[k], Y[k], 4, g_grad.top, fa, edge, ea, sc.lw, nullptr);
    }
    g_wipe.on = false;
    g_grad.on = false;
    if (stroking && a > STROKE0) {
        // the pen: a bright point with a tight bloom, fading as it closes
        float pen = 1.0f - smooth((sp - 0.85f) / 0.15f);
        for (int k = 0; k < 2; k++) {
            float hx, hy;
            draw_stroke(bb, pitch, c, X[k], Y[k], sp, sc.lw, edge, 1.0f, &hx, &hy);
            add_glow(bb, pitch, c, hx, hy, 4.5f * sc.u, 4.5f * sc.u, 170, 195, 255, 0.55f * pen);
            add_glow(bb, pitch, c, hx, hy, 1.6f * sc.u, 1.6f * sc.u, 255, 255, 255, 0.9f * pen);
        }
    }
}

// formation + hold at anim time a, drawn over an already restored bg
void draw_formed(uint32_t* bb, int pitch, const Clip& c, const Scene& sc, float a) {
    const float oh = (float)sc.oh;
    Look L;
    if (a < LIFT0) {
        draw_trace(bb, pitch, c, sc, a);
        draw_bar(bb, pitch, c, sc, g_bar, g_bar_alpha);
        return;
    }
    if (a < LAND && a > LAND - 90.0f) {
        // motion smear: faint copies a few ms behind
        static const float ga[4] = {0.0f, 0.12f, 0.06f, 0.03f};
        for (int gi = 3; gi >= 1; gi--) {
            form_look(sc, a - 5.0f * (float)gi, L);
            L.body_a *= ga[gi];
            L.edge_a = 0.0f;
            draw_emblem(bb, pitch, c, sc, L);
        }
    }
    form_look(sc, a, L);
    draw_emblem(bb, pitch, c, sc, L);
    // the landing: a point of light at the corner that hit and a thin line of
    // light along the ground it found
    if (a >= LAND && a < LAND + 300.0f) {
        float k = 1.0f - (a - LAND) / 300.0f;
        float e = ease_out3((a - LAND) / 300.0f);
        float ix = sc.cx + (kImpX - kSvgCX) * sc.s, iy = sc.cy + (kImpY - kSvgCY) * sc.s;
        add_glow(bb, pitch, c, ix, iy, (0.02f + 0.07f * e) * oh, 0.0022f * oh + 1.0f, 200, 215, 255, 0.85f * k * k);
        add_glow(bb, pitch, c, ix, iy, 0.010f * oh, 0.010f * oh, 255, 255, 255, 0.9f * k * k * k);
    }
    // the break: a flash at each seam and the chips
    if (a >= SHAT0 - 10.0f && a < SHAT0 + 200.0f) {
        float k = 1.0f - (a - SHAT0 + 10.0f) / 210.0f;
        for (int s = 0; s < g_nseam; s++) {
            const Seam& sm = g_seam[s];
            float mx = sc.cx + ((sm.x0 + sm.x1) * 0.5f - kSvgCX) * sc.s;
            float my = sc.cy + ((sm.y0 + sm.y1) * 0.5f - kSvgCY) * sc.s;
            add_glow(bb, pitch, c, mx, my, 0.008f * oh, 0.008f * oh, 220, 230, 255, 0.30f * k * k);
        }
    }
    if (a >= SHAT0 - 10.0f) draw_chips(bb, pitch, c, sc, a - SHAT0 + 10.0f);
    draw_bar(bb, pitch, c, sc, g_bar, g_bar_alpha);
    draw_sig(bb, pitch, c, sc, sig_alpha(a));
}

// tail: the mended emblem turns to gold, blooms, and opens onto the desktop;
// embers of gold rise from its seams and keep rising over the desktop
struct Ember { float x0, y0, vx, vy, life, delay, r, sway, freq, ph, warm; };
const int NEMBER = 40;
Ember g_ember[NEMBER];

uint32_t g_rng = 0x9E3779B9u;
float frand() {
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5;
    return (float)(g_rng & 0xFFFFFF) / 16777216.0f;
}

void tail_setup(const Scene& sc) {
    const float oh = (float)sc.oh;
    const float hu = oh / 1000.0f;   // px per ms at 1 screen height per second
    g_rng = 0x9E3779B9u;
    const float end = TC + TAIL_END - 60.0f;
    for (int i = 0; i < NEMBER; i++) {
        Ember& e = g_ember[i];
        const Seam& sm = g_seam[i % (g_nseam ? g_nseam : 1)];
        float t = frand();
        e.x0 = sc.cx + (sm.x0 + (sm.x1 - sm.x0) * t - kSvgCX) * sc.s;
        e.y0 = sc.cy + (sm.y0 + (sm.y1 - sm.y0) * t - kSvgCY) * sc.s;
        e.vx = (frand() - 0.5f) * 0.30f * hu;
        e.vy = -(0.10f + 0.22f * frand() + 0.12f * frand() * frand()) * hu;
        e.delay = 260.0f + 520.0f * frand();
        e.life = 900.0f + 500.0f * frand();
        if (e.delay + e.life > end) e.life = end - e.delay;   // done before the film ends
        e.r = (0.0010f + 0.0014f * frand()) * oh;
        e.sway = (0.004f + 0.012f * frand()) * oh;
        e.freq = 0.0016f + 0.0026f * frand();
        e.ph = frand() * 6.28f;
        e.warm = frand();
    }
}

// the tail pose at tail time b
void tail_look(const Scene& sc, float b, Look& L) {
    form_look(sc, JOIN + COOL + 400.0f, L);   // mended and cooled
    L.sh.on = false;
    const float oh = (float)sc.oh;
    float g = ease_io3((b - 40.0f) / 560.0f);
    L.gold_body = g;
    L.molten = 0.85f * smooth(b / 360.0f);
    L.glow = 0.12f + 0.55f * smooth(b / 420.0f);
    if (b > 80.0f && b < 760.0f) {
        // the gold front: a bright band sweeping up the emblem
        float p = (b - 80.0f) / 680.0f;
        L.sh.on = true;
        L.sh.nx = 0.6f; L.sh.ny = -0.8f;
        float span = 0.05f * oh;
        float cdot = sc.cx * L.sh.nx + sc.cy * L.sh.ny;
        L.sh.pos = cdot - span + 2.0f * span * ease_io3(p);
        L.sh.width = 0.022f * oh;
        L.sh.amt = 0.55f * fsin(PI * p);
    }
    float up = ease_io3((b - 240.0f) / (TC - 240.0f));
    L.oy = -0.010f * oh * up;
    L.sx = L.sy = 1.0f + 0.07f * up;
    L.bright = smooth((b - (TC - 240.0f)) / 240.0f);
    float fade = 1.0f - smooth((b - TC) / 150.0f);
    L.body_a = fade;
    L.edge_a = 0.5f * fade;
    L.seam *= fade;
    L.glow *= fade;
}

void draw_tail(uint32_t* bb, int pitch, const Clip& c, const Scene& sc, float b) {
    const float oh = (float)sc.oh;
    float up = ease_io3((b - 240.0f) / (TC - 240.0f));
    float hy = sc.cy - 0.010f * oh * up;
    // a warm halo gathers behind the emblem
    if (b < TC + 200.0f) {
        float k = smooth(b / 700.0f) * (1.0f - smooth((b - TC) / 200.0f));
        add_glow(bb, pitch, c, sc.cx, hy, (0.05f + 0.06f * up) * oh, (0.05f + 0.06f * up) * oh, 255, 186, 100, 0.28f * k);
    }
    if (b < TC + 160.0f) {
        Look L;
        tail_look(sc, b, L);
        draw_emblem(bb, pitch, c, sc, L);
    }
    draw_sig(bb, pitch, c, sc, sig_alpha(g_tb) * (1.0f - smooth(b / SIG_OUT)));
    // the bloom: a soft gold burst and a thin line of light through it
    float tc = b - TC;
    if (tc > -260.0f && tc < 420.0f) {
        float k = tc < 0.0f ? smooth((tc + 260.0f) / 260.0f) : 1.0f - smooth(tc / 420.0f);
        float e = ease_out3((tc + 260.0f) / 680.0f);
        add_glow(bb, pitch, c, sc.cx, hy, (0.06f + 0.12f * e) * oh, (0.06f + 0.12f * e) * oh, 255, 206, 140, 0.55f * k * k);
        add_glow(bb, pitch, c, sc.cx, hy, (0.08f + 0.34f * e) * oh, 0.0030f * oh + 1.0f, 255, 222, 176, 0.85f * k * k);
        add_glow(bb, pitch, c, sc.cx, hy, 0.016f * oh, 0.016f * oh, 255, 250, 236, 0.9f * k * k * k);
    }
    // embers
    for (int i = 0; i < NEMBER; i++) {
        const Ember& em = g_ember[i];
        float t = b - em.delay;
        if (t < 0.0f || t > em.life) continue;
        float drag = fexpn(-0.0009f * t);
        float m = (1.0f - drag) / 0.0009f;
        float x = em.x0 + em.vx * m + em.sway * fsin(em.ph + em.freq * t) * sat(t / 300.0f);
        float y = em.y0 + em.vy * m - 0.00000010f * oh * t * t;   // buoyancy: they keep rising
        float life = t / em.life;
        float fade = sat(t / 140.0f) * (1.0f - smooth((life - 0.5f) / 0.5f));
        float tw = 0.70f + 0.30f * fsin(em.ph * 3.0f + t * 0.021f);
        float in = fade * tw;
        int G = em.warm > 0.5f ? 196 : 222, B = em.warm > 0.5f ? 110 : 160;
        add_glow(bb, pitch, c, x, y, em.r * 3.4f, em.r * 3.4f, 255, G, B, 0.32f * in);
        add_glow(bb, pitch, c, x, y, em.r, em.r, 255, 248, 228, 0.95f * in);
    }
}
// blur pyramid for the reveal
// levels: L1 = desktop / 4, L1b = L1 softened, L2 = desktop / 16 softened, U2 =
// L2 brought back to L1 size. each frame the focus stage is mixed ONCE at L1
// size into C, C is widened to full width row by row (HC), and an output pixel
// then costs a single vertical lerp.
uint8_t* g_pool = nullptr;
size_t g_pool_bytes = 0;
int g_pw = 0, g_ph = 0;
uint32_t *g_l1 = nullptr, *g_l1b = nullptr, *g_l1t = nullptr, *g_l2 = nullptr, *g_l2t = nullptr;
uint32_t *g_u2 = nullptr, *g_c = nullptr, *g_hc = nullptr;
uint32_t *g_x1 = nullptr;     // full width -> L1 (index << 8 | frac)
uint32_t *g_x21 = nullptr;    // L1 width -> L2
uint32_t* g_acc = nullptr;    // row accumulators
uint32_t* g_rowt = nullptr;   // one scratch row
int g_w1, g_h1n, g_w2, g_h2n;
uint64_t g_built_ms = 0;      // last completed pyramid build
int g_bstep = 0;              // next pyramid slice

void pool_free() {
    if (g_pool) PMM::FreeBytes(g_pool, g_pool_bytes);
    g_pool = nullptr; g_pool_bytes = 0; g_pw = g_ph = 0;
}

void make_map(uint32_t* map, int out_n, int in_n, float f) {
    for (int x = 0; x < out_n; x++) {
        float s = ((float)x + 0.5f) / f - 0.5f;
        if (s < 0.0f) s = 0.0f;
        int i0 = (int)s;
        uint32_t fr = (uint32_t)((s - (float)i0) * 256.0f);
        if (i0 >= in_n - 1) { i0 = in_n - 1; fr = 0; }
        map[x] = ((uint32_t)i0 << 8) | fr;
    }
}

bool pool_alloc(int W, int H) {
    if (g_pool && g_pw == W && g_ph == H) return true;
    pool_free();
    int w1 = (W + 3) / 4, h1 = (H + 3) / 4, w2 = (w1 + 3) / 4, h2 = (h1 + 3) / 4;
    size_t a1 = (size_t)w1 * h1, a2 = (size_t)w2 * h2;
    size_t n = 5u * a1 + 2u * a2 + (size_t)h1 * W + 2u * (size_t)W + (size_t)w1 + 3u * (size_t)w1;
    size_t bytes = n * 4u;
    g_pool = (uint8_t*)PMM::AllocBytes(bytes);
    if (!g_pool) return false;
    g_pool_bytes = bytes;
    uint32_t* p = (uint32_t*)g_pool;
    g_l1 = p;  p += a1;
    g_l1b = p; p += a1;
    g_l1t = p; p += a1;
    g_u2 = p;  p += a1;
    g_c = p;   p += a1;
    g_l2 = p;  p += a2;
    g_l2t = p; p += a2;
    g_hc = p;  p += (size_t)h1 * W;
    g_x1 = p;  p += W;
    g_x21 = p; p += w1;
    g_rowt = p; p += W;
    g_acc = p;
    g_w1 = w1; g_h1n = h1; g_w2 = w2; g_h2n = h2;
    g_pw = W; g_ph = H;
    g_built_ms = 0; g_bstep = 0;
    make_map(g_x1, W, w1, 4.0f);
    make_map(g_x21, w1, w2, 4.0f);
    return true;
}

// 4x4 box downsample of destination rows [ry0, ry1). step 2 samples every
// other row and column of each block, which is fine because the result is
// blurred further
void down4(const uint32_t* src, int sw, int sh, int spitch, uint32_t* dst, int dw, int dh, int step,
           int ry0 = 0, int ry1 = -1) {
    uint32_t* acc = g_acc;
    if (ry1 < 0 || ry1 > dh) ry1 = dh;
    for (int y = ry0; y < ry1; y++) {
        for (int i = 0; i < dw * 3; i++) acc[i] = 0;
        int ys = y * 4, ye = ys + 4 < sh ? ys + 4 : sh;
        int rows = 0;
        for (int yy = ys; yy < ye; yy += step) {
            const uint32_t* row = src + (size_t)yy * spitch;
            rows++;
            for (int x = 0; x < sw; x += step) {
                uint32_t v = row[x];
                uint32_t* a = acc + (x >> 2) * 3;
                a[0] += (v >> 16) & 255u; a[1] += (v >> 8) & 255u; a[2] += v & 255u;
            }
        }
        uint32_t* out = dst + (size_t)y * dw;
        for (int x = 0; x < dw; x++) {
            int cols = (x * 4 + 4 <= sw) ? 4 : sw - x * 4;
            cols = (cols + step - 1) / step;
            uint32_t n = (uint32_t)(rows * cols);
            if (!n) n = 1;
            uint32_t* a = acc + x * 3;
            out[x] = 0xFF000000u | ((a[0] / n) << 16) | ((a[1] / n) << 8) | (a[2] / n);
        }
    }
}

// one separable [1 2 1] pass
void blur121(uint32_t* img, uint32_t* tmp, int w, int h) {
    for (int y = 0; y < h; y++) {
        const uint32_t* r = img + (size_t)y * w;
        uint32_t* o = tmp + (size_t)y * w;
        for (int x = 0; x < w; x++) {
            uint32_t a = r[x > 0 ? x - 1 : 0], m = r[x], b = r[x + 1 < w ? x + 1 : w - 1];
            uint32_t rb = (((a & 0xFF00FFu) + 2u * (m & 0xFF00FFu) + (b & 0xFF00FFu)) >> 2) & 0xFF00FFu;
            uint32_t g = (((a & 0xFF00u) + 2u * (m & 0xFF00u) + (b & 0xFF00u)) >> 2) & 0xFF00u;
            o[x] = 0xFF000000u | rb | g;
        }
    }
    for (int y = 0; y < h; y++) {
        const uint32_t* ra = tmp + (size_t)(y > 0 ? y - 1 : 0) * w;
        const uint32_t* rm = tmp + (size_t)y * w;
        const uint32_t* rbw = tmp + (size_t)(y + 1 < h ? y + 1 : h - 1) * w;
        uint32_t* o = img + (size_t)y * w;
        for (int x = 0; x < w; x++) {
            uint32_t a = ra[x], m = rm[x], b = rbw[x];
            uint32_t rb = (((a & 0xFF00FFu) + 2u * (m & 0xFF00FFu) + (b & 0xFF00FFu)) >> 2) & 0xFF00FFu;
            uint32_t g = (((a & 0xFF00u) + 2u * (m & 0xFF00u) + (b & 0xFF00u)) >> 2) & 0xFF00u;
            o[x] = 0xFF000000u | rb | g;
        }
    }
}

inline void vrow(int y, float f, int n, int* a, int* b, uint32_t* t) {
    float s = ((float)y + 0.5f) / f - 0.5f;
    if (s < 0.0f) s = 0.0f;
    int i0 = (int)s;
    uint32_t fr = (uint32_t)((s - (float)i0) * 256.0f);
    if (i0 >= n - 1) { i0 = n - 1; fr = 0; }
    *a = i0; *b = i0 + 1 < n ? i0 + 1 : i0; *t = fr;
}

// L2 bilinear back up to L1 size
void up_l2() {
    for (int y = 0; y < g_h1n; y++) {
        int a, b; uint32_t t;
        vrow(y, 4.0f, g_h2n, &a, &b, &t);
        const uint32_t* ra = g_l2 + (size_t)a * g_w2;
        const uint32_t* rb = g_l2 + (size_t)b * g_w2;
        uint32_t* o = g_u2 + (size_t)y * g_w1;
        for (int x = 0; x < g_w1; x++) {
            uint32_t m = g_x21[x];
            uint32_t i0 = m >> 8, fr = m & 255u;
            uint32_t i1 = i0 + 1 < (uint32_t)g_w2 ? i0 + 1 : i0;
            o[x] = mixp(mixp(ra[i0], ra[i1], fr), mixp(rb[i0], rb[i1], fr), t);
        }
    }
}

// focus stages: 0 L2 -> L1b, 1 L1b -> L1, 2 L1 -> sharp, 3 sharp
inline int focus_stage(float f, uint32_t* w256) {
    if (f < 0.40f) { *w256 = to256(f / 0.40f); return 0; }
    if (f < 0.70f) { *w256 = to256((f - 0.40f) / 0.30f); return 1; }
    if (f < 1.0f)  { *w256 = to256((f - 0.70f) / 0.30f); return 2; }
    *w256 = 256; return 3;
}

inline int iceil(float v) { int c = (int)v; return ((float)c < v) ? c + 1 : c; }
inline int ifloor(float v) { int c = (int)v; return ((float)c > v) ? c - 1 : c; }

// the pyramid is rebuilt in 5 slices, one per frame (4 bands of L1, then the
// small levels), so no frame pays for a whole rebuild. g_built_ms is set once
// a full pass has completed.
void build_step(const uint32_t* bb, int pitch, int W, int H, uint64_t now) {
    if (g_bstep < 4) {
        int y0 = g_h1n * g_bstep / 4, y1 = g_h1n * (g_bstep + 1) / 4;
        down4(bb, W, H, pitch, g_l1, g_w1, g_h1n, 2, y0, y1);
        g_bstep++;
        return;
    }
    down4(g_l1, g_w1, g_h1n, g_w1, g_l2, g_w2, g_h2n, 1);
    blur121(g_l2, g_l2t, g_w2, g_h2n);
    blur121(g_l2, g_l2t, g_w2, g_h2n);
    up_l2();
    __builtin_memcpy(g_l1b, g_l1, (size_t)g_w1 * g_h1n * 4u);
    blur121(g_l1b, g_l1t, g_w1, g_h1n);
    blur121(g_l1b, g_l1t, g_w1, g_h1n);
    g_built_ms = now ? now : 1;
    g_bstep = 0;
}

typedef int v4si __attribute__((vector_size(16)));
inline v16qi mix4v(v16qi a, v16qi b, v8hi tlo, v8hi thi) {
    const v16qi z = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    v8hi alo = (v8hi)__builtin_ia32_punpcklbw128(a, z), ahi = (v8hi)__builtin_ia32_punpckhbw128(a, z);
    v8hi blo = (v8hi)__builtin_ia32_punpcklbw128(b, z), bhi = (v8hi)__builtin_ia32_punpckhbw128(b, z);
    v8hi lo = alo + (((blo - alo) * tlo) >> 7);
    v8hi hi = ahi + (((bhi - ahi) * thi) >> 7);
    return __builtin_ia32_packuswb128(lo, hi);
}

// widen one L1-size row to full width. with a 4x factor every group of 4
// outputs reads the same 3 neighbours at fixed weights, so it is one shuffle
// pair + one blend per 4 pixels.
void widen_row(const uint32_t* r, int w1, uint32_t* o, int W) {
    const v8hi tlo = {80, 80, 80, 80, 112, 112, 112, 112}, thi = {16, 16, 16, 16, 48, 48, 48, 48};
    int k = 1, kend = 1;
    while (kend + 2 < w1 && 4 * kend + 3 < W) kend++;
    for (int x = 0; x < 4 && x < W; x++) {
        uint32_t m = g_x1[x], i0 = m >> 8, i1 = i0 + 1 < (uint32_t)w1 ? i0 + 1 : i0;
        o[x] = mixp(r[i0], r[i1], m & 255u);
    }
    for (; k < kend; k++) {
        v4si V;
        __builtin_memcpy(&V, r + k - 1, 16);
        v16qi A = (v16qi)__builtin_ia32_pshufd(V, 0x50);
        v16qi B = (v16qi)__builtin_ia32_pshufd(V, 0xA5);
        st4(o + 4 * k, mix4v(A, B, tlo, thi));
    }
    for (int x = 4 * kend; x < W; x++) {
        uint32_t m = g_x1[x], i0 = m >> 8, i1 = i0 + 1 < (uint32_t)w1 ? i0 + 1 : i0;
        o[x] = mixp(r[i0], r[i1], m & 255u);
    }
}

// keep refreshing the pyramid one slice per frame (a full refresh every 5
// frames tracks a changing desktop), then mix this frame's stage into C and
// widen it to HC.
// widen it to HC. tint mixes the blur toward a colour (a warm light as the
// boot reveal opens, black as the shutdown dims).
void prepare_levels(const uint32_t* bb, int pitch, int W, int H, int stage, uint32_t w256, uint32_t tint256,
                    uint32_t tint, uint64_t now) {
    if (stage >= 3) return;
    if (!g_built_ms) {
        while (!g_built_ms) build_step(bb, pitch, W, H, now);   // slow display: finish it now
    } else {
        build_step(bb, pitch, W, H, now);
    }
    const int n = g_w1 * g_h1n;
    const uint32_t* A = stage == 0 ? g_u2 : (stage == 1 ? g_l1b : g_l1);
    const uint32_t* B = stage == 0 ? g_l1b : g_l1;
    if (stage == 2) __builtin_memcpy(g_c, A, (size_t)n * 4u);
    else mix_row(g_c, A, B, w256, n);
    if (tint256) {
        v8hi t = splat7(tint256);
        uint32_t tv[4] = {tint, tint, tint, tint};
        const v16qi wv = ld4(tv);
        int i = 0;
        for (; i + 4 <= n; i += 4) st4(g_c + i, mix4(ld4(g_c + i), wv, t));
        for (; i < n; i++) g_c[i] = mixp(g_c[i], tint, tint256);
    }
    for (int y = 0; y < g_h1n; y++) widen_row(g_c + (size_t)y * g_w1, g_w1, g_hc + (size_t)y * W, W);
}

// row *= keep (toward black), 4 pixels at a time
void dim_row(uint32_t* row, int n, uint32_t dark256) {
    if (!dark256) return;
    const v16qi z = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    v8hi t = splat7(dark256);
    int x = 0;
    for (; x + 4 <= n; x += 4) st4(row + x, mix4(ld4(row + x), z, t));
    for (; x < n; x++) row[x] = mixp(row[x], 0xFF000000u, dark256);
}

// reveal: a light front (radius R, rim E) opens from the emblem over the
// scene. inside it the pixel is the prepared blur (or its mix with the sharp
// desktop); the rim uses a per-frame table indexed by the squared distance,
// so no sqrt per pixel.
const float REV_AX = 1.12f;   // a little wider than tall, like the screen
void compose_reveal(uint32_t* bb, int pitch, const Scene& sc, float R, float E, int stage, uint32_t w256,
                    float rim) {
    const int W = sc.W, H = sc.H;
    const float AX = REV_AX, iax2 = 1.0f / (AX * AX);
    const float half = E * 0.5f;
    const float tin = R - half, tout = R + half;
    const float tout2 = tout * tout;
    const float q2min = tin > 0.0f ? tin * tin : 0.0f;
    const int LUTN = 512;
    static uint16_t lut_t[512];
    static int16_t lut_g[512];
    const float lscale = (tout2 > q2min) ? (float)(LUTN - 1) / (tout2 - q2min) : 0.0f;
    for (int i = 0; i < LUTN; i++) {
        float q = fsqrt(q2min + (float)i / (lscale > 0.0f ? lscale : 1.0f));
        lut_t[i] = (uint16_t)to256(smooth((tout - q) / E));
        float g = 1.0f - fabsf_(q - R) / half;
        lut_g[i] = (int16_t)(g > 0.0f ? rim * 255.0f * g * g : 0.0f);
    }
    const float ex = sc.cx, ey = sc.cy;
    for (int y = 0; y < H; y++) {
        uint32_t* row = bb + (size_t)y * pitch;
        const uint32_t* bgr = g_bg + (size_t)y * W;
        float dy = (float)y + 0.5f - ey;
        float dy2 = dy * dy;
        float hin = (tin > 0.0f && tin * tin > dy2) ? AX * fsqrt(tin * tin - dy2) : -1.0f;
        float hout = (tout > 0.0f && tout2 > dy2) ? AX * fsqrt(tout2 - dy2) : -1.0f;
        if (hout < 0.0f) {
            __builtin_memcpy(row, bgr, (size_t)W * 4u);
            continue;
        }
        int a1 = 0, b1 = 0; uint32_t t1 = 0;
        vrow(y, 4.0f, g_h1n, &a1, &b1, &t1);
        const uint32_t* ca = g_hc + (size_t)a1 * W;
        const uint32_t* cb = g_hc + (size_t)b1 * W;
        int xo0 = ifloor(ex - hout), xo1 = iceil(ex + hout) + 1;
        if (xo0 < 0) xo0 = 0;
        if (xo1 > W) xo1 = W;
        int xi0 = xo1, xi1 = xo1;
        if (hin >= 0.0f) {
            xi0 = iceil(ex - hin - 0.5f);
            xi1 = ifloor(ex + hin - 0.5f) + 1;
            if (xi0 < xo0) xi0 = xo0;
            if (xi1 > xo1) xi1 = xo1;
            if (xi1 < xi0) xi1 = xi0;
        }
        if (xo0 > 0) __builtin_memcpy(row, bgr, (size_t)xo0 * 4u);
        if (xo1 < W) __builtin_memcpy(row + xo1, bgr + xo1, (size_t)(W - xo1) * 4u);
        if (xi1 > xi0) {
            if (stage < 2) {
                mix_row(row + xi0, ca + xi0, cb + xi0, t1, xi1 - xi0);
            } else if (stage == 2) {
                mix_row(g_rowt + xi0, ca + xi0, cb + xi0, t1, xi1 - xi0);
                mix_row(row + xi0, g_rowt + xi0, row + xi0, w256, xi1 - xi0);
            }
        }
        for (int pass = 0; pass < 2; pass++) {
            int s0 = pass ? xi1 : xo0, s1 = pass ? xo1 : xi0;
            if (s1 <= s0) continue;
            // the scene under the rim, 4 pixels at a time; the loop below
            // only blends it in and adds the rim light
            const uint32_t* Bv = row;
            if (stage < 3) {
                mix_row(g_rowt + s0, ca + s0, cb + s0, t1, s1 - s0);
                if (stage == 2) mix_row(g_rowt + s0, g_rowt + s0, row + s0, w256, s1 - s0);
                Bv = g_rowt;
            }
            float dx = (float)s0 + 0.5f - ex;
            float q2 = dx * dx * iax2 + dy2, dq = (2.0f * dx + 1.0f) * iax2;
            const float ddq = 2.0f * iax2;
            for (int x = s0; x < s1; x++, q2 += dq, dq += ddq) {
                if (q2 >= tout2) { row[x] = bgr[x]; continue; }
                int li = (int)((q2 - q2min) * lscale);
                if (li < 0) li = 0;
                if (li >= LUTN) li = LUTN - 1;
                uint32_t o = mixp(bgr[x], Bv[x], lut_t[li]);
                int add = lut_g[li];
                if (add > 0) o = addp(o, add, (add * 200) >> 8, (add * 130) >> 8);   // a gold rim
                row[x] = o;
            }
        }
    }
}

// shutdown: the whole desktop at one focus stage, dimmed toward black
void compose_full(uint32_t* bb, int pitch, int W, int H, int stage, uint32_t w256, uint32_t dark256) {
    for (int y = 0; y < H; y++) {
        uint32_t* row = bb + (size_t)y * pitch;
        if (stage < 3) {
            int a1 = 0, b1 = 0; uint32_t t1 = 0;
            vrow(y, 4.0f, g_h1n, &a1, &b1, &t1);
            const uint32_t* ca = g_hc + (size_t)a1 * W;
            const uint32_t* cb = g_hc + (size_t)b1 * W;
            if (stage < 2) {
                mix_row(row, ca, cb, t1, W);
            } else {
                mix_row(g_rowt, ca, cb, t1, W);
                mix_row(row, g_rowt, row, w256, W);
            }
        }
        dim_row(row, W, dark256);
    }
}

// time
// shutdown has a film of its own, on its own clock
volatile int g_rev = 0, g_rev_done = 0, g_rev_pending = 0;
int g_rev_action = 0;            // 1 = halt the cpu when the film ends
uint64_t g_rev_t0 = 0, g_rev_black = 0;
int g_tail_ok = 0;
const float SD_DIM  = 650.0f;    // the desktop blurs away to black
const float SD_EM0  = 380.0f, SD_EM1 = 940.0f;    // the mended emblem appears
const float SD_RET0 = 1150.0f, SD_RET1 = 1850.0f; // its gold drains to the centre
const float SD_PT1  = 2150.0f;   // the last point of light goes out
const float SD_END  = 2250.0f;

// real ms of film since the start, without the time parked in Pause
inline float film_r(uint64_t now) { return (float)(now - g_t0 - g_pause_ms); }

void unpause(uint64_t now) {
    if (g_pause_t) { g_pause_ms += now - g_pause_t; g_pause_t = 0; }
}

float anim_time(uint64_t now) {
    float r = film_r(now);
    float a;
    if (!g_ready || g_ready_r >= SOLID1) a = r;
    else {
        float rr = g_ready_r;
        float rF = rr + (SOLID1 - rr) / WARP;
        if (r < rr) a = r;
        else if (r < rF) a = rr + (r - rr) * WARP;
        else a = SOLID1 + (r - rF);
    }
    if (g_static && a < SOLID1) a = SOLID1;
    return a;
}

inline float tail_scale() { return g_fast ? 1.6f : 1.0f; }

void copy_bg_full(uint32_t* bb, int pitch, const Scene& sc, float fade) {
    if (fade >= 1.0f) {
        for (int y = 0; y < sc.H; y++)
            __builtin_memcpy(bb + (size_t)y * pitch, g_bg + (size_t)y * sc.W, (size_t)sc.W * 4u);
        return;
    }
    uint32_t k = to256(fade);
    for (int y = 0; y < sc.H; y++) {
        const uint32_t* s = g_bg + (size_t)y * sc.W;
        uint32_t* d = bb + (size_t)y * pitch;
        for (int x = 0; x < sc.W; x++) d[x] = mixp(0xFF000000u, s[x], k);
    }
}

void copy_bg_rect(uint32_t* bb, int pitch, const Scene& sc, int x0, int y0, int x1, int y1) {
    for (int y = y0; y < y1; y++)
        __builtin_memcpy(bb + (size_t)y * pitch + x0, g_bg + (size_t)y * sc.W + x0, (size_t)(x1 - x0) * 4u);
}

bool geometry_ok() {
    return Graphics::GetBackBuffer() && Graphics::GetWidth() == g_sc.W && Graphics::GetHeight() == g_sc.H &&
           Graphics::GetBpp() == 32;
}

// boot progress: the shown value chases the goal with a time constant, so it is the same at any frame rate.
volatile float g_prog_target = 0.04f;
volatile uint64_t g_prog_ms = 0;
uint64_t g_bar_ms = 0, g_bar_done = 0;
// default: the bar stays hidden while loading and shows only at the end. it fades
// in, fills, and fades out. kurono.bootbar=live shows it during loading. the
// progress still runs hidden, so the final fill starts from the real position. it
// never shows before the emblem is mended (SOLID1).
bool g_bar_live = false;
uint64_t g_bar_show = 0;

bool system_ready(uint64_t now) {
    return g_ready && film_r(now) >= g_ready_r;
}

void bar_update(uint64_t now, float a) {
    if (g_rev) { g_bar_alpha = 0.0f; return; }
    bool ready = system_ready(now);
    float dt = g_bar_ms ? (float)(now - g_bar_ms) : 0.0f;
    g_bar_ms = now;
    if (a >= SOLID1) {
        float goal;
        if (ready) {
            goal = 1.0f;
        } else {
            float t = g_prog_target;
            float cap = t + 0.22f > 0.94f ? 0.94f : t + 0.22f;
            float k = 1.0f - fexpn(-(float)(now - g_prog_ms) / 2500.0f);
            goal = t + (cap - t) * k;
        }
        float follow = 1.0f - fexpn(-dt / (ready ? 130.0f : 260.0f));
        if (goal > g_bar) g_bar += (goal - g_bar) * follow;
        if (ready && g_bar > 0.996f) {
            g_bar = 1.0f;
            if (!g_bar_done) g_bar_done = now;
        }
    }
    float al = smooth((a - SOLID1) / 300.0f);
    if (!g_bar_live) {
        // hidden until the system is ready, then a short fade in; the fade out
        // waits until the bar has been visible long enough to read the fill.
        if (!ready || a < SOLID1) { g_bar_alpha = 0.0f; return; }
        if (!g_bar_show) g_bar_show = now;
        al = smooth((float)(now - g_bar_show) / 220.0f);
        if (g_bar_done && now < g_bar_show + 420u) g_bar_done = now;
    }
    if (g_bar_done) al *= 1.0f - smooth((float)(now - g_bar_done) / 240.0f);
    g_bar_alpha = al;
}

void set_progress(float p) {
    if (p > g_prog_target) {
        g_prog_target = p;
        g_prog_ms = Timer::GetRealMs64();
    }
}

// ap frame (formation + hold, dirty rect)
void ap_frame(uint64_t now) {
    if (!geometry_ok()) return;
    uint64_t c0 = rdtsc_();
    uint32_t* bb = (uint32_t*)Graphics::GetBackBuffer();
    int pitch = (int)(Graphics::GetPitch() / 4u);
    float a = anim_time(now);
    bar_update(now, a);
    const Scene& sc = g_sc;
    if (g_need_full || a < FADE_IN + 40.0f) {
        copy_bg_full(bb, pitch, sc, ease_out3(a / FADE_IN));
        Clip c = {0, 0, sc.W, sc.H};
        draw_formed(bb, pitch, c, sc, a);
        Graphics::MarkDirty(0, 0, sc.W, sc.H);
        if (a >= FADE_IN) g_need_full = 0;
    } else {
        // while it falls the rect reaches up to where it fell from
        int y0 = sc.ry0;
        if (a >= LIFT0 - 20.0f && a < LAND + 40.0f) {
            y0 = (int)((float)sc.ry0 - LIFT_H * (float)sc.oh) - 2;
            if (y0 < 0) y0 = 0;
        }
        copy_bg_rect(bb, pitch, sc, sc.rx0, y0, sc.rx1, sc.ry1);
        Clip c = {sc.rx0, y0, sc.rx1, sc.ry1};
        draw_formed(bb, pitch, c, sc, a);
        Graphics::MarkDirty(sc.rx0, y0, sc.rx1 - sc.rx0, sc.ry1 - y0);
    }
    Graphics::SwapBuffers();
    Graphics::PresentVirtioIfActive();
    stat_add(g_st_ap, rdtsc_() - c0);
}

bool start_rev(int action);

void finish() {
    g_mode = M_DONE;
    g_rev = 0;
    uint64_t now = Timer::GetRealMs64();
    SerialLogger::Log("[bootanim] done r=");
    SerialLogger::LogDec((int)(now - g_t0));
    SerialLogger::Log("ms ");
    stat_log("ap", g_st_ap);
    stat_log(" scene", g_st_scene);
    stat_log(" reveal", g_st_blur);
    SerialLogger::Log(" res=");
    SerialLogger::LogDec(g_sc.W); SerialLogger::Log("x"); SerialLogger::LogDec(g_sc.H);
    SerialLogger::Log("\r\n");
    pool_free();
    if (g_bg) PMM::FreeBytes(g_bg, g_bg_bytes);
    g_bg = nullptr; g_bg_bytes = 0;
    Graphics::MarkUIDirty();
    // a shutdown asked for while the boot film played starts now
    if (g_rev_pending) {
        int act = g_rev_pending - 1;
        g_rev_pending = 0;
        if (!start_rev(act)) g_rev_done = 1;
    }
}

bool bg_alloc(int W, int H) {
    size_t need = (size_t)W * (size_t)H * 4u;
    if (g_bg && g_bg_bytes == need) return true;
    if (g_bg) PMM::FreeBytes(g_bg, g_bg_bytes);
    g_bg = (uint32_t*)PMM::AllocBytes(need);
    g_bg_bytes = g_bg ? need : 0;
    return g_bg != nullptr;
}

bool start_rev(int action) {
    int W = Graphics::GetWidth(), H = Graphics::GetHeight();
    if (W < 320 || H < 240 || Graphics::GetBpp() != 32 || !Graphics::GetBackBuffer()) return false;
    scene_setup(g_sc, W, H);
    fracture_setup();
    if (!bg_alloc(W, H)) return false;
    render_bg(g_bg, g_sc);
    g_bg_ready = 1;
    g_tail_ok = 0;
    g_fast = 0; g_static = 0; g_ready = 1;
    g_built_ms = 0; g_bstep = 0;
    g_st_scene.n = g_st_blur.n = 0;
    g_st_scene.sum = g_st_blur.sum = g_st_scene.max = g_st_blur.max = 0;
    g_rev_action = action;
    g_rev_done = 0;
    g_rev_black = 0;
    g_rev_t0 = Timer::GetRealMs64();
    g_rev = 1;
    __sync_synchronize();
    g_mode = M_GUI;
    SerialLogger::Log("[bootanim] shutdown film start\r\n");
    Graphics::MarkUIDirty();
    return true;
}

void spin_until(volatile int* flag, int want_clear, uint32_t max_ms) {
    uint64_t t = Timer::GetRealMs64();
    while (*flag && want_clear) {
        if (Timer::GetRealMs64() - t > max_ms) break;
        __asm__ volatile("pause");
    }
}

// one shutdown frame at film time s; the gui drew the desktop into bb
void shutdown_frame(uint32_t* bb, int pitch, int W, int H, const Scene& sc, float s) {
    Clip full = {0, 0, W, H};
    if (s < SD_DIM) {
        float f = s / SD_DIM;
        float fz = 1.0f - ease_io3(f * 1.1f);         // 1 sharp .. 0 the softest blur
        uint32_t dark = to256(ease_io3(f));
        uint32_t w256;
        int stage = focus_stage(fz, &w256);
        if (stage < 3 && !pool_alloc(W, H)) stage = 3;
        if (stage < 3) prepare_levels(bb, pitch, W, H, stage, w256, 0, 0, Timer::GetRealMs64());
        compose_full(bb, pitch, W, H, stage, w256, dark);
    } else {
        copy_bg_full(bb, pitch, sc, 1.0f);
    }
    const float oh = (float)sc.oh;
    if (s > SD_EM0 && s < SD_PT1) {
        Look L;
        form_look(sc, JOIN + COOL + 400.0f, L);
        L.sh.on = false;
        float ap = smooth((s - SD_EM0) / (SD_EM1 - SD_EM0));
        float sc1 = 1.035f - 0.035f * ease_out3((s - SD_EM0) / (SD_EM1 - SD_EM0));
        L.sx = L.sy = sc1;
        float r = ease_io3((s - SD_RET0) / (SD_RET1 - SD_RET0));
        float body = ap * (1.0f - smooth((s - SD_RET0) / 600.0f));
        L.body_a = body;
        L.edge_a = 0.5f * body;
        L.seam = ap;
        L.glow = 0.0f;
        if (s > SD_RET0) L.retreat = 1.12f * (1.0f - r);
        // a soft warm light under the emblem while it rests
        float hk = ap * (1.0f - smooth((s - SD_RET0) / 500.0f));
        add_glow(bb, pitch, full, sc.cx, sc.cy, 0.07f * oh, 0.07f * oh, 255, 186, 100, 0.10f * hk);
        draw_emblem(bb, pitch, full, sc, L);
    }
    // the light gathers into one point at the heart, which goes out
    if (s > SD_RET0 + 250.0f && s < SD_END) {
        float rise = smooth((s - SD_RET0 - 250.0f) / 450.0f);
        float fall = 1.0f - smooth((s - SD_RET1) / (SD_PT1 - SD_RET1));
        float k = rise * fall;
        float rr = (0.003f + 0.003f * rise) * oh * (0.35f + 0.65f * fall);
        add_glow(bb, pitch, full, sc.cx, sc.cy, rr * 3.5f, rr * 3.5f, 255, 170, 80, 0.30f * k);
        add_glow(bb, pitch, full, sc.cx, sc.cy, rr, rr, 255, 236, 200, 0.95f * k);
    }
}

} // namespace

// public
void SetLiveBar(bool on) { g_bar_live = on; }

bool Start(int mode) {
    if (mode <= 0) return false;
    int W = Graphics::GetWidth(), H = Graphics::GetHeight();
    if (W < 320 || H < 240 || Graphics::GetBpp() != 32 || !Graphics::GetBackBuffer()) return false;
    scene_setup(g_sc, W, H);
    fracture_setup();
    chips_setup(g_sc);
    if (!bg_alloc(W, H)) return false;
    g_fast = (mode == 2);
    g_t0 = Timer::GetRealMs64();
    g_prog_ms = g_t0;
    g_need_full = 1;
    g_mode = M_AP;
    bool have_ap = SMP::OnlineCount() > 1;
    SerialLogger::Log("[bootanim] start ");
    SerialLogger::LogDec(W); SerialLogger::Log("x"); SerialLogger::LogDec(H);
    SerialLogger::Log(have_ap ? " on an ap" : " static (no ap)");
    SerialLogger::Log(g_fast ? " fast\r\n" : "\r\n");
    if (have_ap) {
        __sync_synchronize();
        g_job = 1;
        return true;
    }
    // single cpu: one formed frame from the bsp, the tail still plays later
    __sync_val_compare_and_swap(&g_claim, 0, 1);
    render_bg(g_bg, g_sc);
    g_bg_ready = 1;
    g_static = 1;
    uint32_t* bb = (uint32_t*)Graphics::GetBackBuffer();
    int pitch = (int)(Graphics::GetPitch() / 4u);
    copy_bg_full(bb, pitch, g_sc, 1.0f);
    Clip c = {0, 0, W, H};
    draw_formed(bb, pitch, c, g_sc, JOIN + COOL + 400.0f);
    Graphics::MarkDirty(0, 0, W, H);
    Graphics::SwapBuffers();
    g_mode = M_PAUSE;
    return true;
}

bool ApPending() { return g_job != 0; }

void ApService() {
    if (!g_job) return;
    if (__sync_val_compare_and_swap(&g_claim, 0, 1) != 0) { g_job = 0; return; }
    g_job = 0;
    g_ap_in = 1;
    __sync_synchronize();
    render_bg(g_bg, g_sc);
    __sync_synchronize();
    g_bg_ready = 1;
    uint64_t next = 0;
    for (;;) {
        if (g_rebg) {   // display mode changed under us
            __sync_synchronize();
            render_bg(g_bg, g_sc);
            g_rebg = 0;
            __sync_synchronize();
            g_bg_ready = 1;
            continue;
        }
        int m = g_mode;
        if (m != M_AP && m != M_PAUSE) break;
        uint64_t now = Timer::GetRealMs64();
        if (m == M_AP && now >= next) {
            g_drawing = 1;
            __sync_synchronize();
            if (g_mode == M_AP) ap_frame(now);
            __sync_synchronize();
            g_drawing = 0;
            uint32_t fps = Graphics::GetTargetFPS();
            if (fps < 30) fps = 60;
            if (fps > 240) fps = 240;
            uint64_t fms = 1000u / fps;
            next = now + (fms ? fms : 1);
            continue;
        }
        // far from the next frame: halt until the 100 hz ap tick, else spin
        if (m == M_PAUSE || (next > now && next - now > 11)) __asm__ volatile("sti; hlt");
        else __asm__ volatile("pause");
    }
    __sync_synchronize();
    g_ap_in = 0;
}

void SetTest(int hold_ms, int early_ms) {
    g_test_hold = hold_ms > 0 ? hold_ms : 0;
    g_test_early = early_ms > 0 ? early_ms : 0;
}

void Pause() {
    if (g_mode != M_AP) return;
    g_mode = M_PAUSE;
    __sync_synchronize();
    spin_until(&g_drawing, 1, 200);
    {
        uint64_t now = Timer::GetRealMs64();
        if (!g_static && anim_time(now) < SOLID1) g_pause_t = now;
    }
    set_progress(0.60f);   // desktop layout reached
    SerialLogger::Log("[bootanim] pause r=");
    SerialLogger::LogDec((int)(Timer::GetRealMs64() - g_t0));
    SerialLogger::Log("ms\r\n");
}

void Progress(int pct) {
    set_progress((float)(pct < 0 ? 0 : (pct > 95 ? 95 : pct)) / 100.0f);
    // the bsp rasterizes the signature as soon as the ui face is loaded; the
    // ap only reads the mask once it is published
    int m = g_mode;
    if (!g_sig_ok && (m == M_AP || m == M_PAUSE)) sig_build(g_sc);
}

void Resume() {
    set_progress(0.80f);   // display manager is up
    unpause(Timer::GetRealMs64());
    if (g_mode != M_PAUSE || g_static) return;
    if (!geometry_ok()) {
        // new mode or ui scale: lay the scene out again here (cheap) and let
        // the ap repaint the background before its next frame
        int W = Graphics::GetWidth(), H = Graphics::GetHeight();
        if (W < 320 || H < 240 || Graphics::GetBpp() != 32 || !Graphics::GetBackBuffer() || !g_bg_ready) return;
        g_bg_ready = 0;
        __sync_synchronize();
        scene_setup(g_sc, W, H);
        chips_setup(g_sc);
        if (!bg_alloc(W, H)) { g_mode = M_DONE; return; }
        g_rebg = 1;
        SerialLogger::Log("[bootanim] display changed, new scene\r\n");
    }
    sig_build(g_sc);   // the ap is parked: safe to (re)build the mask
    g_need_full = 1;
    __sync_synchronize();
    g_mode = M_AP;
    SerialLogger::Log("[bootanim] resume r=");
    SerialLogger::LogDec((int)(Timer::GetRealMs64() - g_t0));
    SerialLogger::Log("ms\r\n");
}

void GuiTakeover() {
    int m = g_mode;
    if (m == M_OFF || m == M_DONE || m == M_GUI) return;   // once per boot
    g_mode = M_GUI;
    __sync_synchronize();
    spin_until(&g_drawing, 1, 300);
    if (!g_bg_ready) {
        if (__sync_val_compare_and_swap(&g_claim, 0, 1) == 0) {
            g_job = 0;
            render_bg(g_bg, g_sc);
            g_bg_ready = 1;
        } else {
            uint64_t t = Timer::GetRealMs64();
            while (!g_bg_ready && Timer::GetRealMs64() - t < 300) __asm__ volatile("pause");
            if (!g_bg_ready) { finish(); return; }
        }
    }
    if (!g_drawing) sig_build(g_sc);   // a late font: the gui owns the frames now
    uint64_t now = Timer::GetRealMs64();
    unpause(now);   // a takeover straight out of a pause (lock screen)
    g_ready_r = film_r(now);
    if (g_test_early && g_ready_r > (float)g_test_early) {
        g_pause_ms = 0;
        g_t0 = now - (uint64_t)g_test_early;
        g_ready_r = (float)g_test_early;
        g_static = 0;
    }
    if (g_test_hold && (float)g_test_hold > g_ready_r) g_ready_r = (float)g_test_hold;
    g_ready = 1;
    // the tail waits for the loading bar to fill and fade (Composite sets it)
    g_tb = 1.0e9f;
    SerialLogger::Log("[bootanim] gui takeover r=");
    SerialLogger::LogDec((int)g_ready_r);
    SerialLogger::Log("ms ");
    stat_log("ap", g_st_ap);
    SerialLogger::Log("\r\n");
    Graphics::MarkUIDirty();
}

bool Active() { return g_mode == M_GUI; }

bool StartShutdown(int action) {
    if (g_mode == M_OFF) return false;   // animations disabled or no display
    if (g_rev) return true;
    if (g_mode == M_GUI || g_mode == M_AP || g_mode == M_PAUSE) {
        g_rev_pending = action + 1;      // after the boot film
        return true;
    }
    return start_rev(action);
}

bool ShutdownDone() { return g_rev_done != 0; }

void CancelShutdown() {
    if (!g_rev && !g_rev_pending && !g_rev_done) return;
    g_rev_pending = 0;
    g_rev = 0;
    // tsc/pause spin, not SleepMs: the caller is the power worker, which may be
    // running on a donated slice and cannot rely on another scheduler wake.
    uint64_t cancel_t0 = Timer::GetRealMs64();
    while (g_busy && Timer::GetRealMs64() - cancel_t0 < 2000u)
        for (volatile uint32_t d = 0; d < 10000; d++) asm volatile("pause");
    g_rev_done = 0;
    g_rev_action = 0;
    if (!g_busy) finish();          // frees the film buffers, safe off the gui
    else { g_mode = M_DONE; Graphics::MarkUIDirty(); }
    SerialLogger::Log("[bootanim] shutdown film cancelled\r\n");
}

bool CoversScreen() {
    if (g_mode != M_GUI || !g_ready) return false;
    uint64_t now = Timer::GetRealMs64();
    if (g_rev) return (float)(now - g_rev_t0) >= SD_DIM;   // the desktop has gone to black
    float a = anim_time(now);
    if (a < g_tb) return true;
    // the reveal needs the desktop from shortly before the wave
    return (a - g_tb) * tail_scale() < TC - 260.0f;
}

void Composite() {
    if (g_mode != M_GUI) return;
    if (__sync_lock_test_and_set(&g_busy, 1)) return;
    uint64_t c0 = rdtsc_();
    uint32_t* bb = (uint32_t*)Graphics::GetBackBuffer();
    int W = Graphics::GetWidth(), H = Graphics::GetHeight();
    if (!bb || Graphics::GetBpp() != 32 || W < 320 || H < 240) { finish(); __sync_lock_release(&g_busy); return; }
    if (W != g_sc.W || H != g_sc.H) {
        // the display mode or ui scale changed after the ap phase
        scene_setup(g_sc, W, H);
        if (!bg_alloc(W, H)) { finish(); __sync_lock_release(&g_busy); return; }
        render_bg(g_bg, g_sc);
        chips_setup(g_sc);
        if (!g_rev) sig_build(g_sc);
        g_tail_ok = 0;
    }
    if (!g_tail_ok) { tail_setup(g_sc); g_tail_ok = 1; }
    int pitch = (int)(Graphics::GetPitch() / 4u);
    const Scene& sc = g_sc;
    Clip full = {0, 0, W, H};
    uint64_t now = Timer::GetRealMs64();
    bool reveal = false;
    Graphics::MarkUIDirty();   // keep every ui pump drawing while the film plays
    if (g_rev) {
        float s = (float)(now - g_rev_t0);
        if (s >= SD_END) {
            // shutdown film over: hold black until the caller powers off
            for (int y = 0; y < H; y++) __builtin_memset(bb + (size_t)y * pitch, 0, (size_t)W * 4u);
            Graphics::MarkDirty(0, 0, W, H);
            if (!g_rev_done) {
                g_rev_done = 1;
                g_rev_black = now;
                SerialLogger::Log("[bootanim] shutdown film done ");
                stat_log("frame", g_st_scene);
                SerialLogger::Log("\r\n");
            }
            __sync_lock_release(&g_busy);
            if (g_rev_action == 1 && now - g_rev_black > 150u) {
                HAL::DisableInterrupts();
                HAL::Halt();
            }
            return;
        }
        shutdown_frame(bb, pitch, W, H, sc, s);
        Graphics::MarkDirty(0, 0, W, H);
        stat_add(g_st_scene, rdtsc_() - c0);
        __sync_lock_release(&g_busy);
        return;
    }
    float a = anim_time(now);
    if (g_tb > 1.0e8f) {
        // loading finished: once the bar has filled and faded on a mended
        // emblem, schedule the tail
        bar_update(now, a);
        if (g_bar_done && a >= SOLID1 && now - g_bar_done >= 240u) {
            g_tb = a + BEAT;
            SerialLogger::Log("[bootanim] loaded, tail at r=");
            SerialLogger::LogDec((int)(now - g_t0));
            SerialLogger::Log("ms\r\n");
        }
    }
    if (a < g_tb) {
        copy_bg_full(bb, pitch, sc, ease_out3(a / FADE_IN));
        draw_formed(bb, pitch, full, sc, a);
    } else {
        float b = (a - g_tb) * tail_scale();
        float tc = b - TC;
        if (tc >= TAIL_END) {
            finish();
            __sync_lock_release(&g_busy);
            return;
        }
        if (tc < WAVE0) {
            // the back buffer still holds this frame's desktop: build the blur
            // pyramid now, in a cheap frame, so the first reveal frame does not
            // pay for it
            if (tc >= -160.0f && pool_alloc(W, H) && !g_built_ms) build_step(bb, pitch, W, H, Timer::GetRealMs64());
            copy_bg_full(bb, pitch, sc, 1.0f);
        } else {
            reveal = true;
            if (!pool_alloc(W, H)) { finish(); __sync_lock_release(&g_busy); return; }
            float f = ease_io3((tc - RES0) / RES_DUR);
            // the light keeps some speed to the end, so it reads as opening
            // light rather than a pop
            float wp = (float)WMMotion::Bezier(0.32f, 0.42f, 0.25f, 1.0f, (int)(tc - WAVE0), (int)WAVE_DUR) / 4096.0f;
            float far_x = sc.cx > (float)W - sc.cx ? sc.cx : (float)W - sc.cx;
            float far_y = sc.cy > (float)H - sc.cy ? sc.cy : (float)H - sc.cy;
            float E = 0.30f * (float)sc.oh;   // a wide, soft front
            float Rreq = fsqrt((far_x / REV_AX) * (far_x / REV_AX) + far_y * far_y);
            float R = (Rreq + E) * wp;
            uint32_t w256;
            int stage = focus_stage(f, &w256);
            float lift = 0.16f * (1.0f - f);
            float rim = 0.16f * (1.0f - wp);
            prepare_levels(bb, pitch, W, H, stage, w256, to256(lift), rgb(255, 238, 212), Timer::GetRealMs64());
            compose_reveal(bb, pitch, sc, R, E, stage, w256, rim);
        }
        draw_tail(bb, pitch, full, sc, b);
    }
    Graphics::MarkDirty(0, 0, W, H);
    uint64_t cyc = rdtsc_() - c0;
    stat_add(reveal ? g_st_blur : g_st_scene, cyc);
    {   // name the few frames that blow a 60 hz budget
        static int s_slow = 0;
        uint64_t us = cyc / tsc_per_us();
        if (us > 16000 && s_slow < 6) {
            s_slow++;
            SerialLogger::Log("[bootanim] slow frame us=");
            SerialLogger::LogDec((int)us);
            SerialLogger::Log(" a=");
            SerialLogger::LogDec((int)a);
            SerialLogger::Log(reveal ? " reveal\r\n" : " scene\r\n");
        }
    }
    __sync_lock_release(&g_busy);
}

} // namespace BootAnim

// end of file.
