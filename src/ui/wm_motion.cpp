#include "wm_motion.h"
#include "../drivers/graphics.h"
#include "../kernel/heap.h"
#include "gfx_trace.h"   // kurono.gfxtrace: soft-shadow fx time
#include "frame_cost.h"  // kurono.wm.geniebounds
#include "blit_simd.h"   // SSE2 capture/save-under rows
#include "../drivers/timer.h"   // snapshot cache ages
#include "../proc/smp.h"        // kurono.gfx.aphelp: idle ap count + kick
#include "ap_help.h"

namespace WMMotion {

// these are damped-spring step responses, Q12, 65 samples each:
// x(t) = 1 - e^(-z*w*t) * (cos(wd*t) + z*w/wd * sin(wd*t)), w = 2*pi / response.
// regenerate rather than hand-edit.

// response 0.34s, damping 0.86, sampled over 620ms
static const short kOpenX[65] = {
    0, 59, 214, 434, 697, 984, 1280, 1575, 1861, 2133, 2387, 2621, 2833,
    3024, 3194, 3343, 3474, 3587, 3684, 3767, 3837, 3895, 3944, 3983, 4016, 4042,
    4062, 4079, 4091, 4100, 4107, 4111, 4114, 4116, 4117, 4116, 4116, 4115, 4114,
    4112, 4111, 4109, 4108, 4106, 4105, 4104, 4103, 4102, 4101, 4100, 4099, 4099,
    4098, 4098, 4097, 4097, 4097, 4097, 4096, 4096, 4096, 4096, 4096, 4096, 4096,
};
// response 0.42s, damping 0.8, sampled over 620ms
static const short kOpenY[65] = {
    0, 40, 147, 306, 504, 727, 967, 1216, 1468, 1717, 1958, 2190, 2409,
    2615, 2806, 2981, 3141, 3286, 3416, 3531, 3634, 3724, 3802, 3869, 3927, 3976,
    4017, 4051, 4079, 4102, 4119, 4133, 4143, 4150, 4155, 4157, 4158, 4158, 4156,
    4154, 4151, 4148, 4144, 4140, 4136, 4133, 4129, 4125, 4122, 4119, 4116, 4113,
    4111, 4109, 4107, 4105, 4103, 4102, 4101, 4100, 4099, 4098, 4097, 4097, 4096,
};
// response 0.32s, damping 0.74, sampled over 620ms
static const short kOpenW[65] = {
    0, 67, 245, 500, 806, 1140, 1485, 1827, 2157, 2467, 2752, 3009, 3237,
    3437, 3608, 3752, 3872, 3970, 4047, 4107, 4152, 4184, 4206, 4219, 4224, 4225,
    4221, 4214, 4205, 4195, 4184, 4174, 4163, 4153, 4143, 4135, 4127, 4120, 4114,
    4109, 4105, 4102, 4099, 4097, 4095, 4094, 4093, 4092, 4092, 4092, 4092, 4092,
    4092, 4093, 4093, 4093, 4094, 4094, 4094, 4095, 4095, 4095, 4095, 4095, 4096,
};
// response 0.38s, damping 0.78, sampled over 620ms
static const short kOpenH[65] = {
    0, 48, 178, 367, 599, 859, 1135, 1417, 1697, 1970, 2230, 2476, 2703,
    2912, 3102, 3272, 3423, 3556, 3672, 3772, 3857, 3929, 3988, 4037, 4077, 4108,
    4132, 4150, 4162, 4171, 4176, 4177, 4177, 4175, 4172, 4167, 4162, 4157, 4151,
    4146, 4140, 4135, 4130, 4125, 4121, 4117, 4114, 4110, 4108, 4105, 4103, 4101,
    4100, 4099, 4097, 4097, 4096, 4095, 4095, 4095, 4095, 4094, 4094, 4094, 4096,
};
// response 0.26s, damping 0.55, sampled over 420ms
static const short kIconBack[65] = {
    0, 49, 183, 385, 641, 935, 1255, 1589, 1928, 2262, 2585, 2891, 3176,
    3436, 3670, 3876, 4055, 4205, 4330, 4428, 4504, 4558, 4592, 4610, 4613, 4604,
    4584, 4556, 4522, 4484, 4443, 4401, 4358, 4316, 4276, 4238, 4203, 4171, 4142,
    4117, 4096, 4077, 4063, 4051, 4042, 4036, 4032, 4031, 4031, 4032, 4035, 4039,
    4043, 4048, 4054, 4059, 4064, 4070, 4075, 4079, 4084, 4088, 4091, 4094, 4096,
};

int Spring(SpringId id, int t_ms, int dur_ms) {
    const short* tab = kOpenX;
    switch (id) {
        case SPRING_OPEN_X: tab = kOpenX; break;
        case SPRING_OPEN_Y: tab = kOpenY; break;
        case SPRING_OPEN_W: tab = kOpenW; break;
        case SPRING_OPEN_H: tab = kOpenH; break;
        case SPRING_ICON:   tab = kIconBack; break;
    }
    if (t_ms <= 0 || dur_ms <= 0) return t_ms <= 0 ? 0 : 4096;
    if (t_ms >= dur_ms) return 4096;
    int pos = (int)(((long long)t_ms * 64 * 256) / dur_ms);   // Q8 table index
    int i = pos >> 8, f = pos & 255;
    return tab[i] + (((tab[i + 1] - tab[i]) * f) >> 8);
}

int Bezier(float x1, float y1, float x2, float y2, int t_ms, int dur_ms) {
    if (t_ms <= 0 || dur_ms <= 0) return t_ms <= 0 ? 0 : 4096;
    if (t_ms >= dur_ms) return 4096;
    float x = (float)t_ms / (float)dur_ms;
    // solve bx(u) = x, then return by(u). newton first, bisection if the
    // slope flattens out. coefficients of the 1-d cubic through 0, p1, p2, 1.
    float cx = 3.0f * x1, bx = 3.0f * (x2 - x1) - cx, ax = 1.0f - cx - bx;
    float cy = 3.0f * y1, by = 3.0f * (y2 - y1) - cy, ay = 1.0f - cy - by;
    float u = x;
    for (int i = 0; i < 8; i++) {
        float fx = ((ax * u + bx) * u + cx) * u - x;
        float d  = (3.0f * ax * u + 2.0f * bx) * u + cx;
        if (fx > -1e-5f && fx < 1e-5f) break;
        if (d > -1e-6f && d < 1e-6f) break;
        u -= fx / d;
    }
    if (u < 0.0f || u > 1.0f) {
        float lo = 0.0f, hi = 1.0f;
        u = x;
        for (int i = 0; i < 24; i++) {
            float fx = ((ax * u + bx) * u + cx) * u;
            if (fx < x) lo = u; else hi = u;
            u = 0.5f * (lo + hi);
        }
    }
    float y = ((ay * u + by) * u + cy) * u;
    int q = (int)(y * 4096.0f + 0.5f);
    if (q < 0) q = 0;
    if (q > 4096) q = 4096;
    return q;
}

uint32_t MixColor(uint32_t a, uint32_t b, int q12) {
    if (q12 <= 0) return a;
    if (q12 >= 4096) return b;
    uint32_t out = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        int ca = (int)((a >> sh) & 0xFF), cb = (int)((b >> sh) & 0xFF);
        out |= (uint32_t)(ca + (((cb - ca) * q12) >> 12)) << sh;
    }
    return out;
}

static inline bool screen32(uint32_t*& buf, int& pitch_px, int& sw, int& sh) {
    if (Graphics::GetBpp() != 32 || !Graphics::GetBuffer()) return false;
    buf = (uint32_t*)Graphics::GetBuffer();
    pitch_px = (int)(Graphics::GetPitch() / 4);
    sw = Graphics::GetWidth();
    sh = Graphics::GetHeight();
    return true;
}

// writers: the drawable box is [g_wx0, sw) x [g_wy0, sh), the screen or the
// damage scissor while a compositor pass runs (kurono.gfx.scissor=1).
// readers (captures) keep screen32 and see the whole screen.
static int g_wx0 = 0, g_wy0 = 0;
static inline bool screen32w(uint32_t*& buf, int& pitch_px, int& sw, int& sh) {
    if (!screen32(buf, pitch_px, sw, sh)) return false;
    Graphics::ScissorBounds(g_wx0, g_wy0, sw, sh);
    return true;
}

// a morph allocates two window-sized pictures and a fresh pmm block is zeroed.
// kurono.wm.snapcache keeps up to two released buffers of 1 MB or more, freed after 1.5 s.
struct BigBuf { void* p; size_t cap; uint32_t t; };
static BigBuf g_live[16];     // handed out: their capacity, for Release
static BigBuf g_spare[2];     // released, kept for reuse
static const size_t kBigMin = 1u << 20;

static void* snap_alloc(size_t bytes) {
    if (!FrameCost::g_snap_cache || bytes < kBigMin) return KernelHeap::Alloc(bytes);
    int best = -1;
    for (int i = 0; i < 2; i++) {
        // fit, without parking a much larger block on a small picture
        if (g_spare[i].p && g_spare[i].cap >= bytes && g_spare[i].cap <= bytes * 2 &&
            (best < 0 || g_spare[i].cap < g_spare[best].cap)) best = i;
    }
    void* p = nullptr;
    size_t cap = bytes;
    if (best >= 0) {
        p = g_spare[best].p; cap = g_spare[best].cap;
        g_spare[best].p = nullptr; g_spare[best].cap = 0;
    } else {
        p = KernelHeap::Alloc(bytes);
        if (!p) return nullptr;
    }
    for (int i = 0; i < 16; i++) if (!g_live[i].p) { g_live[i].p = p; g_live[i].cap = cap; return p; }
    return p;   // table full: Release frees it like any other block
}

static void snap_free(void* p) {
    if (!p) return;
    for (int i = 0; i < 16; i++) {
        if (g_live[i].p != p) continue;
        size_t cap = g_live[i].cap;
        g_live[i].p = nullptr; g_live[i].cap = 0;
        int slot = -1;
        for (int k = 0; k < 2 && slot < 0; k++) if (!g_spare[k].p) slot = k;
        if (slot < 0) {   // both kept: drop the older one
            slot = (int32_t)(g_spare[0].t - g_spare[1].t) <= 0 ? 0 : 1;
            KernelHeap::Free(g_spare[slot].p);
        }
        g_spare[slot].p = p; g_spare[slot].cap = cap; g_spare[slot].t = Timer::GetRealMs();
        return;
    }
    KernelHeap::Free(p);
}

void* BigAlloc(size_t bytes) { return snap_alloc(bytes); }
void BigFree(void* p) { snap_free(p); }

void SnapCacheTick(uint32_t now_ms) {
    for (int k = 0; k < 2; k++) {
        if (g_spare[k].p && (uint32_t)(now_ms - g_spare[k].t) > 1500u) {
            KernelHeap::Free(g_spare[k].p);
            g_spare[k].p = nullptr; g_spare[k].cap = 0;
        }
    }
}

bool Capture(Snapshot& s, int x, int y, int w, int h, int radius) {
    Release(s);
    uint32_t* buf; int pitch, sw, sh;
    if (w <= 0 || h <= 0 || !screen32(buf, pitch, sw, sh)) return false;
    uint32_t* px = (uint32_t*)snap_alloc((size_t)w * (size_t)h * 4);
    if (!px) return false;
    for (int j = 0; j < h; j++) {
        int yy = y + j;
        uint32_t* row = px + (size_t)j * w;
        for (int i = 0; i < w; i++) {
            int xx = x + i;
            row[i] = ((unsigned)xx < (unsigned)sw && (unsigned)yy < (unsigned)sh)
                     ? (buf[(size_t)yy * pitch + xx] | 0xFF000000u) : 0u;
        }
    }
    // key out what lies beyond the rounded corners.
    int r = radius;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    for (int j = 0; j < r; j++) {
        for (int i = 0; i < r; i++) {
            int dx = r - i, dy = r - j;            // distance from the corner centre
            if (dx * dx + dy * dy <= r * r) continue;
            px[(size_t)j * w + i]                       = 0;
            px[(size_t)j * w + (w - 1 - i)]             = 0;
            px[(size_t)(h - 1 - j) * w + i]             = 0;
            px[(size_t)(h - 1 - j) * w + (w - 1 - i)]   = 0;
        }
    }
    s.px = px; s.w = w; s.h = h;
    return true;
}

void Release(Snapshot& s) {
    if (s.px) snap_free(s.px);
    s.px = nullptr; s.w = s.h = 0;
}

static inline uint32_t blend(uint32_t src, uint32_t dst, int a256) {
    uint32_t rb = (((src & 0xFF00FFu) * a256 + (dst & 0xFF00FFu) * (256 - a256)) >> 8) & 0xFF00FFu;
    uint32_t g  = (((src & 0x00FF00u) * a256 + (dst & 0x00FF00u) * (256 - a256)) >> 8) & 0x00FF00u;
    return 0xFF000000u | rb | g;
}

void Blit(const Snapshot& s, int sx, int sy, int sw_, int sh_,
          int dx, int dy, int dw, int dh, int alpha) {
    if (!s.px || dw <= 0 || dh <= 0 || sw_ <= 0 || sh_ <= 0 || alpha <= 0) return;
    uint32_t* buf; int pitch, scr_w, scr_h;
    if (!screen32w(buf, pitch, scr_w, scr_h)) return;
    int a256 = alpha >= 255 ? 256 : alpha;
    int x0 = dx < g_wx0 ? g_wx0 : dx, x1 = dx + dw > scr_w ? scr_w : dx + dw;
    int y0 = dy < g_wy0 ? g_wy0 : dy, y1 = dy + dh > scr_h ? scr_h : dy + dh;
    if (x0 >= x1 || y0 >= y1) return;
    uint32_t step = (uint32_t)(((uint64_t)sw_ << 16) / (uint64_t)dw);
    for (int y = y0; y < y1; y++) {
        int src_row = sy + (int)(((long long)(y - dy) * sh_) / dh);
        if ((unsigned)src_row >= (unsigned)s.h) continue;
        const uint32_t* srow = s.px + (size_t)src_row * s.w;
        uint32_t* drow = buf + (size_t)y * pitch;
        uint32_t fx = (uint32_t)(x0 - dx) * step;
        for (int x = x0; x < x1; x++, fx += step) {
            int src_col = sx + (int)(fx >> 16);
            if ((unsigned)src_col >= (unsigned)s.w) continue;
            uint32_t p = srow[src_col];
            if ((p >> 24) == 0) continue;
            drow[x] = a256 >= 256 ? p : blend(p, drow[x], a256);
        }
    }
}

static int isqrt(int v) {
    if (v <= 0) return 0;
    int r = 0, bit = 1 << 30;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return r;
}

void FillRoundAlpha(int x, int y, int w, int h, int r, uint32_t color, int alpha) {
    if (w <= 0 || h <= 0 || alpha <= 0) return;
    uint32_t* buf; int pitch, scr_w, scr_h;
    if (!screen32w(buf, pitch, scr_w, scr_h)) return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    if (r < 0) r = 0;
    int a256 = alpha >= 255 ? 256 : alpha;
    uint32_t c = color | 0xFF000000u;
    for (int j = 0; j < h; j++) {
        int yy = y + j;
        if ((unsigned)(yy - g_wy0) >= (unsigned)(scr_h - g_wy0)) continue;
        int inset = 0;
        int dyc = j < r ? r - j : (j >= h - r ? j - (h - 1 - r) : 0);
        if (dyc > 0) inset = r - isqrt(r * r - dyc * dyc);
        int xa = x + inset, xb = x + w - inset;
        if (xa < g_wx0) xa = g_wx0;
        if (xb > scr_w) xb = scr_w;
        uint32_t* drow = buf + (size_t)yy * pitch;
        for (int xx = xa; xx < xb; xx++)
            drow[xx] = a256 >= 256 ? c : blend(c, drow[xx], a256);
    }
}

// physical springs + premultiplied snapshot toolkit

// per-primitive cycle counters for the [wmfx] probe: 0 shadow, 1 blit, 2 genie.
static unsigned long long g_prof[4];
static inline unsigned long long prof_tsc() { unsigned int lo, hi; __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi)); return ((unsigned long long)hi << 32) | lo; }
struct ProfScope { int i; unsigned long long c; ProfScope(int k) : i(k), c(prof_tsc()) {} ~ProfScope() { g_prof[i] += prof_tsc() - c; } };
unsigned long long ProfTake(int i) { unsigned long long v = g_prof[i & 3]; g_prof[i & 3] = 0; return v; }

float Exp(float x) {
    if (x < -60.0f) return 0.0f;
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

float Sin(float x) {
    const float PI = 3.14159265f, TWO_PI = 6.28318531f;
    x = x - TWO_PI * (float)(int)(x / TWO_PI);
    if (x > PI) x -= TWO_PI;
    if (x < -PI) x += TWO_PI;
    if (x > PI * 0.5f) x = PI - x;
    else if (x < -PI * 0.5f) x = -PI - x;
    float x2 = x * x;
    return x * (1.0f - x2 / 6.0f * (1.0f - x2 / 20.0f * (1.0f - x2 / 42.0f * (1.0f - x2 / 72.0f))));
}

float Cos(float x) { return Sin(x + 1.57079633f); }

float Sqrt(float x) { return x > 0.0f ? __builtin_sqrtf(x) : 0.0f; }

void SpringStep(Spring1& s, float response, float damping, float dt) {
    if (dt <= 0.0f) return;
    if (response < 0.01f) response = 0.01f;
    float x0 = s.x - s.t, v0 = s.v;
    float w0 = 6.28318531f / response;
    float x, v;
    if (damping < 0.999f) {
        float z = damping < 0.05f ? 0.05f : damping;
        float wd = w0 * Sqrt(1.0f - z * z);
        float e = Exp(-z * w0 * dt), c = Cos(wd * dt), sn = Sin(wd * dt);
        float B = (v0 + z * w0 * x0) / wd;
        float pos = x0 * c + B * sn;
        x = e * pos;
        v = e * (-z * w0 * pos + (-x0 * wd * sn + B * wd * c));
    } else {
        float e = Exp(-w0 * dt);
        float B = v0 + w0 * x0;
        float pos = x0 + B * dt;
        x = pos * e;
        v = (B - w0 * pos) * e;
    }
    s.x = s.t + x;
    s.v = v;
}

bool SpringRest(const Spring1& s, float eps) {
    float d = s.x - s.t;
    if (d < 0.0f) d = -d;
    float v = s.v < 0.0f ? -s.v : s.v;
    return d < eps && v < eps * 8.0f;
}

// 4x4 supersampled coverage (0..16) of corner cell (i, j) of radius r, the
// same sampling MDraw uses for its corners, so captures match the edges the
// window was drawn with.
static int corner_cov16(int i, int j, int r) {
    float r2 = (float)r * r;
    int n = 0;
    for (int b = 0; b < 4; b++) {
        float dy = j + (b + 0.5f) * 0.25f - r;
        for (int a = 0; a < 4; a++) {
            float dx = i + (a + 0.5f) * 0.25f - r;
            if (dx * dx + dy * dy <= r2) n++;
        }
    }
    return n;
}

bool CapturePremul(Snapshot& s, int x, int y, int w, int h, int radius) {
    return CapturePremulRows(s, x, y, w, h, radius, 0, h);
}

// kurono.wm.copyap: a large capture/save/restore row copy is split with an
// idle ap, the same job machinery a scaled blit uses (kurono.gfx.aphelp).
// mode 0 takes one row of a picture out of the frame (dst pitch = w, source at
// x, alpha forced opaque, off-screen rows zeroed); mode 1 is a plain word copy.
// exact: the same words, and the halves own disjoint rows.
struct CopyJobCtx {
    uint32_t* dst; const uint32_t* src;
    int dpitch, spitch, x, w, ybase, mode, sw, sh;
    bool simd;
};
static void copy_job(void* p, int ya, int yb, bool) {
    CopyJobCtx* c = (CopyJobCtx*)p;
    for (int j = ya; j < yb; j++) {
        uint32_t* dr = c->dst + (size_t)j * c->dpitch;
        if (c->mode == 0) {
            int yy = c->ybase + j;
            if ((unsigned)yy >= (unsigned)c->sh) {
                for (int i = 0; i < c->w; i++) dr[i] = 0;
                continue;
            }
            const uint32_t* sr = c->src + (size_t)yy * c->spitch;
            if (c->simd) { BlitSIMD::CopyOpaque(dr, sr + c->x, (size_t)c->w); continue; }
            for (int i = 0; i < c->w; i++) {
                int xx = c->x + i;
                dr[i] = (unsigned)xx < (unsigned)c->sw ? (sr[xx] | 0xFF000000u) : 0u;
            }
        } else {
            const uint32_t* sr = c->src + (size_t)j * c->spitch;
            if (c->simd) BlitSIMD::Copy(dr, sr, (size_t)c->w);
            else __builtin_memcpy(dr, sr, (size_t)c->w * 4u);
        }
    }
}
static bool copy_rows_split(const CopyJobCtx& c, int r0, int r1) {
    if (!FrameCost::g_copy_ap || r1 - r0 < 64 || (long long)c.w * (r1 - r0) < 400000) return false;
    return ParallelRows(copy_job, (void*)&c, r0, r1);
}

// rows [r0, r1) of the snapshot only; r0 == 0 (re)allocates it. a band
// capture fills the snapshot over several frames.
bool CapturePremulRows(Snapshot& s, int x, int y, int w, int h, int radius, int r0, int r1) {
    uint32_t* buf; int pitch, sw, sh;
    if (w <= 0 || h <= 0 || !screen32(buf, pitch, sw, sh)) return false;
    if (r0 < 0) r0 = 0;
    if (r1 > h) r1 = h;
    if (r0 >= r1) return s.px != nullptr;
    if (!s.px || s.w != w || s.h != h) {
        if (r0 > 0) return false;   // a later band of a picture that is gone
        Release(s);
        s.px = (uint32_t*)snap_alloc((size_t)w * (size_t)h * 4);
        if (!s.px) return false;
        s.w = w; s.h = h;
    }
    // kurono.gfx.fastblit (default): a row wholly on screen goes through the
    // SSE2 alpha-forcing copy, the same words as the loop.
    const bool simd = Graphics::FastBlit() && x >= 0 && x + w <= sw;
    // kurono.wm.copyap: a large copy is split with an idle ap like a scaled
    // blit (kurono.gfx.aphelp).
    CopyJobCtx cj = { s.px, buf, w, pitch, x, w, y, 0, sw, sh, simd };
    if (!copy_rows_split(cj, r0, r1)) {
        for (int j = r0; j < r1; j++) {
            int yy = y + j;
            uint32_t* row = s.px + (size_t)j * w;
            if ((unsigned)yy >= (unsigned)sh) {
                for (int i = 0; i < w; i++) row[i] = 0;
                continue;
            }
            const uint32_t* src = buf + (size_t)yy * pitch;
            if (simd) { BlitSIMD::CopyOpaque(row, src + x, (size_t)w); continue; }
            for (int i = 0; i < w; i++) {
                int xx = x + i;
                row[i] = (unsigned)xx < (unsigned)sw ? (src[xx] | 0xFF000000u) : 0u;
            }
        }
    }
    int r = radius;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    for (int j = 0; j < r; j++) {
        for (int i = 0; i < r; i++) {
            int cv = corner_cov16(i, j, r);
            if (cv >= 16) continue;
            uint32_t a = (uint32_t)(cv * 255 / 16);
            uint32_t* p[4] = { &s.px[(size_t)j * w + i], &s.px[(size_t)j * w + (w - 1 - i)],
                               &s.px[(size_t)(h - 1 - j) * w + i], &s.px[(size_t)(h - 1 - j) * w + (w - 1 - i)] };
            const bool top_in = j >= r0 && j < r1, bot_in = (h - 1 - j) >= r0 && (h - 1 - j) < r1;
            for (int k = 0; k < 4; k++) {
                if (!(k < 2 ? top_in : bot_in)) continue;   // that row is another band's
                if (!cv) { *p[k] = 0u; continue; }
                // keep colour <= coverage so premultiplied maths cannot carry
                uint32_t c = *p[k], rr = (c >> 16) & 255u, gg = (c >> 8) & 255u, bb = c & 255u;
                if (rr > a) rr = a;
                if (gg > a) gg = a;
                if (bb > a) bb = a;
                *p[k] = (a << 24) | (rr << 16) | (gg << 8) | bb;
            }
        }
    }
    return true;
}

static uint32_t* g_under = nullptr;
static size_t    g_under_cap = 0;
// up to four rects saved back to back in g_under: the rect, or the rect minus
// a kept inside (SaveUnderExcept).
struct URect { int x, y, w, h; size_t off; };
static URect g_ur[4];
static int g_un = 0;
static bool g_under_ok = false;

bool SaveUnderExcept(int x, int y, int w, int h, int kx, int ky, int kw, int kh) {
    g_under_ok = false;
    g_un = 0;
    uint32_t* buf; int pitch, sw, sh;
    if (!screen32(buf, pitch, sw, sh)) return false;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > sw) w = sw - x;
    if (y + h > sh) h = sh - y;
    if (w <= 0 || h <= 0) return false;
    // the kept inside, clipped to the rect
    int k0x = kx > x ? kx : x, k0y = ky > y ? ky : y;
    int k1x = kx + kw < x + w ? kx + kw : x + w, k1y = ky + kh < y + h ? ky + kh : y + h;
    URect r[4];
    int n = 0;
    if (kw <= 0 || kh <= 0 || k1x <= k0x || k1y <= k0y) {
        r[n++] = URect{ x, y, w, h, 0 };
    } else {
        if (k0y > y)     r[n++] = URect{ x, y, w, k0y - y, 0 };                 // above
        if (y + h > k1y) r[n++] = URect{ x, k1y, w, y + h - k1y, 0 };           // below
        if (k0x > x)     r[n++] = URect{ x, k0y, k0x - x, k1y - k0y, 0 };       // left
        if (x + w > k1x) r[n++] = URect{ k1x, k0y, x + w - k1x, k1y - k0y, 0 }; // right
    }
    size_t need = 0;
    for (int i = 0; i < n; i++) { r[i].off = need; need += (size_t)r[i].w * (size_t)r[i].h; }
    if (need > g_under_cap) {
        if (g_under) KernelHeap::Free(g_under);
        g_under = (uint32_t*)KernelHeap::Alloc(need * 4);
        g_under_cap = g_under ? need : 0;
        if (!g_under) return false;
    }
    const bool simd = Graphics::FastBlit();   // kurono.gfx.fastblit: SSE2 rows
    for (int i = 0; i < n; i++) {
        const URect& u = r[i];
        CopyJobCtx cj = { g_under + u.off, buf + (size_t)u.y * pitch + u.x, u.w, pitch, 0, u.w, 0, 1, 0, 0, simd };
        if (!copy_rows_split(cj, 0, u.h)) {
            for (int j = 0; j < u.h; j++) {
                uint32_t* d = g_under + u.off + (size_t)j * u.w;
                const uint32_t* src = buf + (size_t)(u.y + j) * pitch + u.x;
                if (simd) BlitSIMD::Copy(d, src, (size_t)u.w);
                else __builtin_memcpy(d, src, (size_t)u.w * 4);
            }
        }
        g_ur[i] = u;
    }
    g_un = n;
    g_under_ok = true;
    return true;
}

bool SaveUnder(int x, int y, int w, int h) {
    return SaveUnderExcept(x, y, w, h, 0, 0, 0, 0);
}

void RestoreUnder() {
    if (!g_under_ok) return;
    uint32_t* buf; int pitch, sw, sh;
    if (!screen32w(buf, pitch, sw, sh)) return;
    const bool simd = Graphics::FastBlit();   // kurono.gfx.fastblit: SSE2 rows
    for (int i = 0; i < g_un; i++) {
        const URect& u = g_ur[i];
        // only the part inside the drawable box goes back (all of it without a scissor).
        int x0 = u.x > g_wx0 ? u.x : g_wx0, x1 = u.x + u.w < sw ? u.x + u.w : sw;
        int y0 = u.y > g_wy0 ? u.y : g_wy0, y1 = u.y + u.h < sh ? u.y + u.h : sh;
        if (x1 <= x0 || y1 <= y0) continue;
        CopyJobCtx cj = { buf + (size_t)y0 * pitch + x0,
                          g_under + u.off + (size_t)(y0 - u.y) * u.w + (x0 - u.x),
                          pitch, u.w, 0, x1 - x0, 0, 1, 0, 0, simd };
        if (copy_rows_split(cj, 0, y1 - y0)) continue;
        for (int yy = y0; yy < y1; yy++) {
            const uint32_t* src = g_under + u.off + (size_t)(yy - u.y) * u.w + (x0 - u.x);
            if (simd) BlitSIMD::Copy(buf + (size_t)yy * pitch + x0, src, (size_t)(x1 - x0));
            else __builtin_memcpy(buf + (size_t)yy * pitch + x0, src, (size_t)(x1 - x0) * 4);
        }
    }
    g_under_ok = false;
}

// two packed lanes (rb, ag) weighted: wa + wb <= 256.
static inline uint32_t mix2w(uint32_t a, uint32_t b, uint32_t wa, uint32_t wb) {
    uint32_t rb = (((a & 0xFF00FFu) * wa + (b & 0xFF00FFu) * wb) >> 8) & 0xFF00FFu;
    uint32_t ag = ((((a >> 8) & 0xFF00FFu) * wa + ((b >> 8) & 0xFF00FFu) * wb)) & 0xFF00FF00u;
    return rb | ag;
}
static inline uint32_t scale2(uint32_t a, uint32_t w) {
    uint32_t rb = (((a & 0xFF00FFu) * w) >> 8) & 0xFF00FFu;
    uint32_t ag = (((a >> 8) & 0xFF00FFu) * w) & 0xFF00FF00u;
    return rb | ag;
}
// premultiplied source over dst
static inline uint32_t over(uint32_t s, uint32_t d) {
    uint32_t a = s >> 24;
    if (a >= 255) return s;
    if (a == 0) return d;
    return (s + scale2(d, 256 - (a + (a >> 7)))) | 0xFF000000u;
}

static inline int ifloor_(float v) { int i = (int)v; return (float)i > v ? i - 1 : i; }

// this sse2 code blends two source rows and composites four pixels at a time.
typedef char  v16qi __attribute__((vector_size(16)));
typedef short v8hi  __attribute__((vector_size(16)));
static inline v16qi ld4(const uint32_t* p) { v16qi v; __builtin_memcpy(&v, p, 16); return v; }
static inline void  st4(uint32_t* p, v16qi v) { __builtin_memcpy(p, &v, 16); }
static const v16qi kZ = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static inline v8hi lo16(v16qi a) { return (v8hi)__builtin_ia32_punpcklbw128(a, kZ); }
static inline v8hi hi16(v16qi a) { return (v8hi)__builtin_ia32_punpckhbw128(a, kZ); }

static const int ROWMAX = 8192;
static uint32_t g_trow[ROWMAX + 8];      // [0] and [sw + 1] stay 0
static uint32_t g_zrow[ROWMAX + 8];      // all zero

// t[1 + i] = mix(a[i], b[i]) for i in [c0, c1), weights 0..128 (sum 128).
static void vmix(uint32_t* t, const uint32_t* a, const uint32_t* b, int c0, int c1, int wb7) {
    v8hi w = {(short)wb7, (short)wb7, (short)wb7, (short)wb7, (short)wb7, (short)wb7, (short)wb7, (short)wb7};
    int i = c0;
    for (; i + 4 <= c1; i += 4) {
        v16qi A = ld4(a + i), B = ld4(b + i);
        v8hi l = lo16(A) + (((lo16(B) - lo16(A)) * w) >> 7);
        v8hi h = hi16(A) + (((hi16(B) - hi16(A)) * w) >> 7);
        st4(t + 1 + i, __builtin_ia32_packuswb128(l, h));
    }
    for (; i < c1; i++) t[1 + i] = mix2w(a[i], b[i], (uint32_t)(256 - wb7 * 2), (uint32_t)(wb7 * 2));
}

// premultiplied over for 4 pixels, src already resampled; g7 = opacity 0..128.
static inline v16qi over4(v16qi P, v16qi D, v8hi g7, bool fade) {
    v8hi pl = lo16(P), ph = hi16(P);
    if (fade) { pl = (pl * g7) >> 7; ph = (ph * g7) >> 7; }
    v8hi al = __builtin_ia32_pshufhw(__builtin_ia32_pshuflw(pl, 0xFF), 0xFF);
    v8hi ah = __builtin_ia32_pshufhw(__builtin_ia32_pshuflw(ph, 0xFF), 0xFF);
    v8hi k128 = {128, 128, 128, 128, 128, 128, 128, 128};
    v8hi il = k128 - ((al + (al >> 7)) >> 1), ih = k128 - ((ah + (ah >> 7)) >> 1);
    v8hi ol = pl + ((lo16(D) * il) >> 7);
    v8hi oh = ph + ((hi16(D) * ih) >> 7);
    return __builtin_ia32_packuswb128(ol, oh);
}

// per output column: scratch-row index (already offset past the left pad and
// clamped) and the 7-bit weight of its right neighbour, pre-splatted for two
// pixels per vector. built once per blit, or once per genie row.
typedef int v4si __attribute__((vector_size(16)));
static int  g_xi[ROWMAX + 8];
static v8hi g_xw[ROWMAX / 2 + 8];

static void xtab(int n, int sw, int32_t u, int32_t du) {
    for (int x = 0; x < n; x++) {
        int i0 = u >> 16;
        if (i0 < -1) i0 = -1;
        if (i0 > sw - 1) i0 = sw - 1;
        g_xi[x] = i0 + 1;
        short w = (short)((u >> 9) & 127);
        short* wv = (short*)&g_xw[x >> 1];
        int o = (x & 1) * 4;
        wv[o] = wv[o + 1] = wv[o + 2] = wv[o + 3] = w;
        u += du;
    }
    if (n & 1) { short* wv = (short*)&g_xw[n >> 1]; wv[4] = wv[5] = wv[6] = wv[7] = 0; }
}

// one output row of n pixels from the scratch row through the column table
// (columns tab0 .. tab0 + n). g256 = opacity.
static void hrow(uint32_t* dst, int n, int tab0, int g256, const uint32_t* T = g_trow) {
    const bool fade = g256 < 256;
    short g = (short)(g256 >> 1);
    v8hi g7 = {g, g, g, g, g, g, g, g};
    const int* xi = g_xi + tab0;
    const v16qi amask = {0, 0, 0, -1, 0, 0, 0, -1, 0, 0, 0, -1, 0, 0, 0, -1};
    const v16qi ones = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
    int x = 0;
    if ((tab0 & 1) == 0) {
        for (; x + 4 <= n; x += 4) {
            int i0 = xi[x], i1 = xi[x + 1], i2 = xi[x + 2], i3 = xi[x + 3];
            v4si Av = {(int)T[i0], (int)T[i1], (int)T[i2], (int)T[i3]};
            v4si Bv = {(int)T[i0 + 1], (int)T[i1 + 1], (int)T[i2 + 1], (int)T[i3 + 1]};
            v16qi A = (v16qi)Av, B = (v16qi)Bv;
            v8hi tl = g_xw[(tab0 + x) >> 1], th = g_xw[((tab0 + x) >> 1) + 1];
            v8hi l = lo16(A) + (((lo16(B) - lo16(A)) * tl) >> 7);
            v8hi h = hi16(A) + (((hi16(B) - hi16(A)) * th) >> 7);
            v16qi P = __builtin_ia32_packuswb128(l, h);
            if (!fade && __builtin_ia32_pmovmskb128(__builtin_ia32_pcmpeqb128(P | ~amask, ones)) == 0xFFFF)
                st4(dst + x, P);
            else
                st4(dst + x, over4(P, ld4(dst + x), g7, fade));
        }
    }
    for (; x < n; x++) {
        int i0 = xi[x];
        const short* wv = (const short*)&g_xw[(tab0 + x) >> 1];
        uint32_t f = (uint32_t)wv[((tab0 + x) & 1) * 4] * 2;
        uint32_t p = mix2w(T[i0], T[i0 + 1], 256 - f, f);
        if (fade) p = scale2(p, (uint32_t)g256);
        dst[x] = over(p, dst[x]);
    }
}

// hrow when the column table is the identity shifted by one (scale 1 on a
// whole-pixel position, every right-neighbour weight 0): the same per-4 pixel
// steps with contiguous loads instead of the gather. `src` points at the
// scratch entry of the first output column. a zero weight samples exactly the
// left column (mix2w(a, b, 256, 0) == a), so the pixels are hrow's.
static void hrow_contig(uint32_t* dst, const uint32_t* src, int n, int g256) {
    const bool fade = g256 < 256;
    short g = (short)(g256 >> 1);
    v8hi g7 = {g, g, g, g, g, g, g, g};
    const v16qi amask = {0, 0, 0, -1, 0, 0, 0, -1, 0, 0, 0, -1, 0, 0, 0, -1};
    const v16qi ones = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
    int x = 0;
    for (; x + 4 <= n; x += 4) {
        v16qi P = ld4(src + x);
        if (!fade && __builtin_ia32_pmovmskb128(__builtin_ia32_pcmpeqb128(P | ~amask, ones)) == 0xFFFF)
            st4(dst + x, P);
        else
            st4(dst + x, over4(P, ld4(dst + x), g7, fade));
    }
    for (; x < n; x++) {
        uint32_t p = src[x];
        if (fade) p = scale2(p, (uint32_t)g256);
        dst[x] = over(p, dst[x]);
    }
}

// vertical blend of source rows for output position v (pixel centres) into
// the scratch row, columns [c0, c1).
static void vrow_into(const Snapshot& s, float v, int c0, int c1, uint32_t* trow = g_trow) {
    int j0 = ifloor_(v);
    int w7 = (int)((v - (float)j0) * 128.0f);
    if (w7 > 128) w7 = 128;
    if (w7 < 0) w7 = 0;
    const uint32_t* a = (j0 >= 0 && j0 < s.h) ? s.px + (size_t)j0 * s.w : g_zrow;
    const uint32_t* b = (j0 + 1 >= 0 && j0 + 1 < s.h) ? s.px + (size_t)(j0 + 1) * s.w : g_zrow;
    vmix(trow, a, b, c0, c1, w7);
    trow[0] = 0;
    trow[s.w + 1] = 0;
}

// one band of a BlitSmooth: output rows [ya, yb). the column tables (g_xi,
// g_xw) are shared read-only; each caller brings its own scratch row.
static void blit_rows(const Snapshot& s, uint32_t* buf, int pitch, int x0, int n, int ya, int yb,
                      float dy, float ky, int c0, int c1, int alpha256, bool ident, int ifirst, uint32_t* trow) {
    for (int y = ya; y < yb; y++) {
        float v = ((float)y + 0.5f - dy) * ky - 0.5f;
        if (v <= -1.0f || v >= (float)s.h) continue;
        vrow_into(s, v, c0, c1, trow);
        if (ident) hrow_contig(buf + (size_t)y * pitch + x0, trow + 1 + ifirst, n, alpha256);
        else hrow(buf + (size_t)y * pitch + x0, n, 0, alpha256, trow);
    }
}

// kurono.gfx.aphelp has an idle ap draw the lower half of a large scaled blit while
// the gui draws the upper half. if no ap claims it, the gui takes it back.
struct RowJob {
    volatile int state;   // 0 none, 1 posted, 2 claimed, 3 done
    void (*fn)(void* ctx, int ya, int yb, bool ap);
    void* ctx;
    int ya, yb;
};
static RowJob g_rj;

// bands: one word holds the job number, the band count and the next band, so
// an ap that read an old job's word cannot claim from a new one by mistake.
static volatile uint64_t g_bw;
static volatile uint32_t g_bdone, g_bbusy;
static void (*g_bfn)(void*, int, int);
static void* g_bctx;
static int g_by0, g_by1;

static bool band_left() {
    uint64_t w = __atomic_load_n(&g_bw, __ATOMIC_ACQUIRE);
    return (w & 0xFFFFu) < ((w >> 16) & 0xFFFFu);
}
static volatile uint32_t g_bhelp;
static void band_run(int i, int n) {
    int h = g_by1 - g_by0;
    g_bfn(g_bctx, g_by0 + (int)((long long)h * i / n), g_by0 + (int)((long long)h * (i + 1) / n));
    __atomic_add_fetch(&g_bdone, 1u, __ATOMIC_RELEASE);
}
static void band_work(bool helper) {
    uint64_t w = __atomic_load_n(&g_bw, __ATOMIC_ACQUIRE);
    for (;;) {
        uint32_t i = w & 0xFFFFu, n = (w >> 16) & 0xFFFFu;
        if (i >= n) return;
        if (!__atomic_compare_exchange_n(&g_bw, &w, w + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
        if (helper) __atomic_add_fetch(&g_bhelp, 1u, __ATOMIC_RELAXED);
        band_run((int)i, (int)n);
        w = __atomic_load_n(&g_bw, __ATOMIC_ACQUIRE);
    }
}

bool ParallelBands(void (*fn)(void* ctx, int ya, int yb), void* ctx, int y0, int y1, size_t row_bytes) {
    int cpus = (int)SMP::OnlineCount();
    if (!FrameCost::g_par_copy || cpus < 2 || y1 - y0 < 64) return false;
    const bool nb = FrameCost::g_par_bands;
    uint64_t bytes = (uint64_t)(y1 - y0) * (uint64_t)(row_bytes ? row_bytes : 4u);
    if (nb && bytes < (1u << 20)) return false;            // share only above 1 MB
    if (__sync_lock_test_and_set(&g_bbusy, 1u)) return false;
    int helpers = cpus > 4 ? 3 : cpus - 1;
    if (FrameCost::g_par_helpers > 0 && FrameCost::g_par_helpers < helpers) helpers = FrameCost::g_par_helpers;
    if (helpers < 1) helpers = 1;
    int h = y1 - y0;
    uint32_t n;
    if (nb) {
        // 64 KB of target rows per band: a helper that claimed one and stalled holds the
        // caller for one small band, and one that never starts claims nothing.
        uint64_t rb = row_bytes ? row_bytes : 4u;
        uint64_t bh = (65536u + rb - 1u) / rb;
        if (bh < 1) bh = 1;
        n = (uint32_t)(((uint64_t)h + bh - 1u) / bh);
        if (n < 2) n = 2;
        if (n > 4096) n = 4096;
    } else {
        n = (uint32_t)((helpers + 1) * 2);
    }
    g_bfn = fn; g_bctx = ctx; g_by0 = y0; g_by1 = y1;
    g_bdone = 0; g_bhelp = 0;
    uint64_t gen = (__atomic_load_n(&g_bw, __ATOMIC_RELAXED) >> 32) + 1u;
    __atomic_store_n(&g_bw, (gen << 32) | ((uint64_t)n << 16), __ATOMIC_RELEASE);
    for (int i = 0; i < helpers; i++) SMP::KickOneIdle();
    band_work(false);
    uint64_t t0 = FrameCost::Tsc();
    while (__atomic_load_n(&g_bdone, __ATOMIC_ACQUIRE) != n) __builtin_ia32_pause();
    uint64_t waited = FrameCost::Tsc() - t0;
    FrameCost::NoteParBands(__atomic_load_n(&g_bhelp, __ATOMIC_RELAXED), waited);
    __sync_lock_release(&g_bbusy);
    return true;
}

bool ApJobPending() { return g_rj.state == 1 || band_left(); }
void ApJobService() {
    band_work(true);
    if (__sync_val_compare_and_swap(&g_rj.state, 1, 2) != 1) return;
    __sync_synchronize();
    g_rj.fn(g_rj.ctx, g_rj.ya, g_rj.yb, true);
    __sync_synchronize();
    g_rj.state = 3;
}

bool ParallelRows(void (*fn)(void* ctx, int ya, int yb, bool ap), void* ctx, int y0, int y1) {
    if (!FrameCost::g_ap_help || y1 - y0 < 64 || SMP::OnlineCount() < 2 || g_rj.state != 0) return false;
    int mid = y0 + (y1 - y0) / 2;
    g_rj.fn = fn; g_rj.ctx = ctx; g_rj.ya = mid; g_rj.yb = y1;
    __sync_synchronize();
    g_rj.state = 1;
    SMP::KickOneIdle();
    fn(ctx, y0, mid, false);
    if (__sync_val_compare_and_swap(&g_rj.state, 1, 0) == 1) {
        fn(ctx, mid, y1, false);   // no ap took it
    } else {
        while (g_rj.state != 3) __builtin_ia32_pause();
        __sync_synchronize();
        g_rj.state = 0;
    }
    return true;
}

struct BlitCtx {
    const Snapshot* s;
    uint32_t* buf;
    int pitch, x0, n, c0, c1, alpha, ifirst;
    float dy, ky;
    bool ident;
};
static uint32_t g_trow_ap[ROWMAX + 8];
static void blit_job(void* p, int ya, int yb, bool ap) {
    BlitCtx* c = (BlitCtx*)p;
    blit_rows(*c->s, c->buf, c->pitch, c->x0, c->n, ya, yb, c->dy, c->ky, c->c0, c->c1, c->alpha,
              c->ident, c->ifirst, ap ? g_trow_ap : g_trow);
}

void BlitSmooth(const Snapshot& s, float dx, float dy, float dw, float dh, int alpha256) {
    ProfScope ps(1);
    FrameCost::Prof _fp(FrameCost::S_BLIT);   // kurono.fcprof
    if (!s.px || s.w <= 0 || s.h <= 0 || s.w > ROWMAX || dw < 0.5f || dh < 0.5f || alpha256 <= 0) return;
    uint32_t* buf; int pitch, scr_w, scr_h;
    if (!screen32w(buf, pitch, scr_w, scr_h)) return;
    if (alpha256 > 256) alpha256 = 256;
    int x0 = ifloor_(dx), x1 = ifloor_(dx + dw) + 1;
    int y0 = ifloor_(dy), y1 = ifloor_(dy + dh) + 1;
    if (x0 < g_wx0) x0 = g_wx0;
    if (y0 < g_wy0) y0 = g_wy0;
    if (x1 > scr_w) x1 = scr_w;
    if (y1 > scr_h) y1 = scr_h;
    if (x0 >= x1 || y0 >= y1) return;
    const float kx = (float)s.w / dw, ky = (float)s.h / dh;
    // exact 1:1 placement on whole pixels: plain composite, no filtering
    bool unit = kx > 0.9999f && kx < 1.0001f && ky > 0.9999f && ky < 1.0001f &&
                (float)ifloor_(dx) == dx && (float)ifloor_(dy) == dy;
    if (unit) {
        int ox = (int)dx, oy = (int)dy;
        for (int y = y0; y < y1; y++) {
            int sy = y - oy;
            if ((unsigned)sy >= (unsigned)s.h) continue;
            const uint32_t* sr = s.px + (size_t)sy * s.w;
            uint32_t* dr = buf + (size_t)y * pitch;
            for (int x = x0; x < x1; x++) {
                int sx = x - ox;
                if ((unsigned)sx >= (unsigned)s.w) continue;
                uint32_t p = sr[sx];
                if (alpha256 < 256) p = scale2(p, (uint32_t)alpha256);
                dr[x] = over(p, dr[x]);
            }
        }
        return;
    }
    const float u0 = ((float)x0 + 0.5f - dx) * kx - 0.5f;
    xtab(x1 - x0, s.w, (int32_t)(u0 * 65536.0f), (int32_t)(kx * 65536.0f));
    // only the source columns this row span reads (each output column reads
    // its column and the next), not the whole picture width: a pass over a
    // 47 px strip mixed all 2560 columns of every row. g_xi is monotonic; the
    // pads at 0 and s.w + 1 stay zero. same pixels.
    int c0 = 0, c1 = s.w;
    if (FrameCost::g_blit_cols) {
        c0 = g_xi[0] - 1;
        c1 = g_xi[x1 - x0 - 1] + 1;
        if (c0 < 0) c0 = 0;
        if (c1 > s.w) c1 = s.w;
    }
    // kurono.wm.blitident (default): scale 1 across on a whole-pixel x (a
    // maximise settling at full width) reads the scratch row straight.
    const int32_t du = (int32_t)(kx * 65536.0f), uu = (int32_t)(u0 * 65536.0f);
    const int ifirst = uu >> 16;
    const bool ident = FrameCost::g_blit_ident && du == 65536 && (uu & 0xFFFF) == 0 &&
                       ifirst >= -1 && ifirst + (x1 - x0) - 1 <= s.w - 1;
    const int n = x1 - x0;
    if ((long long)(y1 - y0) * n >= 400000) {
        BlitCtx c = { &s, buf, pitch, x0, n, c0, c1, alpha256, ifirst, dy, ky, ident };
        if (ParallelRows(blit_job, &c, y0, y1)) return;
    }
    blit_rows(s, buf, pitch, x0, n, y0, y1, dy, ky, c0, c1, alpha256, ident, ifirst, g_trow);
}

static int g_gx0, g_gy0, g_gx1, g_gy1;
void LastGenieBounds(int& x0, int& y0, int& x1, int& y1) { x0 = g_gx0; y0 = g_gy0; x1 = g_gx1; y1 = g_gy1; }

static inline float sat_(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
static inline float smooth_(float t) { t = sat_(t); return t * t * (3.0f - 2.0f * t); }

void Genie(const Snapshot& s, int wx, int wy, int ww, int wh,
           float tx, float ty, float tw, float th, float p) {
    ProfScope ps(2);
    g_gx0 = g_gy0 = 0; g_gx1 = g_gy1 = 0;
    if (!s.px || s.w <= 0 || s.h <= 0 || s.w > ROWMAX) return;
    uint32_t* buf; int pitch, scr_w, scr_h;
    if (!screen32w(buf, pitch, scr_w, scr_h)) return;
    p = sat_(p);
    const float D = ty + th;                       // bottom of the tube
    float span = D - (float)wy;
    if (span < 8.0f || ty + th * 0.5f < (float)(wy + wh) * 0.5f) {
        // target is not below the window: a plain scale into it
        float q = smooth_(p);
        float cx = (float)wx + ww * 0.5f + (tx + tw * 0.5f - (float)wx - ww * 0.5f) * q;
        float cy = (float)wy + wh * 0.5f + (ty + th * 0.5f - (float)wy - wh * 0.5f) * q;
        float w = (float)ww + (tw - (float)ww) * q, h = (float)wh + (th - (float)wh) * q;
        BlitSmooth(s, cx - w * 0.5f, cy - h * 0.5f, w, h, (int)(256.0f * (1.0f - smooth_((p - 0.6f) / 0.4f))));
        g_gx0 = (int)(cx - w * 0.5f) - 2; g_gy0 = (int)(cy - h * 0.5f) - 2;
        g_gx1 = (int)(cx + w * 0.5f) + 3; g_gy1 = (int)(cy + h * 0.5f) + 3;
        return;
    }
    // the sides bend into a funnel first, the bottom is pulled down to the
    // icon, then the body slides down the funnel; the top lands last.
    const float bend = smooth_(p / 0.42f);
    const float bot = (float)(wy + wh) + (D - (float)(wy + wh)) * smooth_(p / 0.55f);
    const float slide = p < 0.18f ? 0.0f : (p - 0.18f) / 0.82f;
    const float sl = slide * slide * (3.0f - 2.0f * slide);
    const float top = (float)wy + (ty - (float)wy) * sl;
    const float yk = (ty - (float)wy) / span;      // where the funnel neck reaches icon width
    const float hgt = bot - top;
    if (hgt < 0.5f) return;
    int alpha = (int)(256.0f * (1.0f - 0.85f * smooth_((p - 0.72f) / 0.28f)));
    if (alpha <= 0) return;
    int y0 = ifloor_(top), y1 = ifloor_(bot) + 1;
    if (y0 < g_wy0) y0 = g_wy0;
    if (y1 > scr_h) y1 = scr_h;
    const float ky = (float)s.h / hgt;
    const float L0 = (float)wx, R0 = (float)(wx + ww), L1 = tx, R1 = tx + tw;
    int bx0 = scr_w, bx1 = 0, by0 = scr_h, by1 = 0;
    for (int y = y0; y < y1; y++) {
        float fy = (float)y + 0.5f;
        float yn = (fy - (float)wy) / span;
        float shape = yk > 0.01f ? smooth_(yn / yk) : 1.0f;
        float k = bend * shape;
        float L = L0 + (L1 - L0) * k, R = R0 + (R1 - R0) * k;
        float rw = R - L;
        if (rw < 0.5f) continue;
        // vertical coverage at the top and bottom edge rows
        float vc = 1.0f;
        if ((float)y < top) vc = (float)(y + 1) - top;
        if ((float)(y + 1) > bot) vc = vc - ((float)(y + 1) - bot);
        if (vc <= 0.0f) continue;
        int ra = (int)((float)alpha * vc);
        if (ra <= 0) continue;
        vrow_into(s, (fy - top) * ky - 0.5f, 0, s.w);
        const float kx = (float)s.w / rw;
        // interior pixels through the simd row, the two partial edge pixels
        // with their coverage (the funnel walls stay smooth)
        int ia = ifloor_(L) + 1, ib = ifloor_(R);
        int xa = ia - 1, xb = ib + 1;
        if (xa < g_wx0) xa = g_wx0;
        if (xb > scr_w) xb = scr_w;
        if (xa < bx0) bx0 = xa;
        if (xb > bx1) bx1 = xb;
        if (y < by0) by0 = y;
        if (y + 1 > by1) by1 = y + 1;
        uint32_t* dr = buf + (size_t)y * pitch;
        int ca = ia < g_wx0 ? g_wx0 : ia, cb = ib > scr_w ? scr_w : ib;
        if (cb > ca) {
            float u0 = ((float)ca + 0.5f - L) * kx - 0.5f;
            xtab(cb - ca, s.w, (int32_t)(u0 * 65536.0f), (int32_t)(kx * 65536.0f));
            hrow(dr + ca, cb - ca, 0, ra);
        }
        const uint32_t* T = g_trow + 1;
        for (int e = 0; e < 2; e++) {
            int x = e ? ib : ia - 1;
            if (x < g_wx0 || x >= scr_w || (e && ib < ia - 1)) continue;
            if (e && x == ia - 1) continue;
            float hc = 1.0f;
            if ((float)x < L) hc = (float)(x + 1) - L;
            if ((float)(x + 1) > R) hc -= (float)(x + 1) - R;
            if (hc <= 0.0f) continue;
            float u = ((float)x + 0.5f - L) * kx - 0.5f;
            int i0 = ifloor_(u);
            if (i0 < -1) i0 = -1;
            if (i0 > s.w - 1) i0 = s.w - 1;
            uint32_t f = (uint32_t)((u - (float)ifloor_(u)) * 256.0f);
            if (f > 256) f = 256;
            uint32_t px = mix2w(T[i0], T[i0 + 1], 256 - f, f);
            px = scale2(px, (uint32_t)((float)ra * hc));
            dr[x] = over(px, dr[x]);
        }
    }
    // the bounds must be what this pass really painted: bx0/by0 start at the
    // clip's right/bottom edge, so a row that never drew left them inverted and
    // the caller damaged (and carried) a garbage rect.
    if (bx1 > bx0 && by1 > by0) {
        g_gx0 = bx0 - 2; g_gy0 = by0 - 2; g_gx1 = bx1 + 2; g_gy1 = by1 + 2;
    }
    // kurono.wm.geniebounds reports what the whole genie paints this frame, not just
    // the clipped pass, so rounds stop adding a sliver.
    if (FrameCost::g_genie_bounds && (g_wx0 > 0 || g_wy0 > 0 || scr_w < Graphics::GetWidth() || scr_h < Graphics::GetHeight())) {
        const int fw = Graphics::GetWidth(), fh = Graphics::GetHeight();
        int fy0 = ifloor_(top), fy1 = ifloor_(bot) + 1;
        if (fy0 < 0) fy0 = 0;
        if (fy1 > fh) fy1 = fh;
        int ux0 = fw, ux1 = 0, uy0 = fh, uy1 = 0;
        for (int y = fy0; y < fy1; y++) {
            float fy = (float)y + 0.5f;
            float yn = (fy - (float)wy) / span;
            float shape = yk > 0.01f ? smooth_(yn / yk) : 1.0f;
            float k = bend * shape;
            float L = L0 + (L1 - L0) * k, R = R0 + (R1 - R0) * k;
            if (R - L < 0.5f) continue;
            float vc = 1.0f;
            if ((float)y < top) vc = (float)(y + 1) - top;
            if ((float)(y + 1) > bot) vc = vc - ((float)(y + 1) - bot);
            if (vc <= 0.0f) continue;
            if ((int)((float)alpha * vc) <= 0) continue;
            int xa = ifloor_(L), xb = ifloor_(R) + 2;
            if (xa < 0) xa = 0;
            if (xb > fw) xb = fw;
            if (xa < ux0) ux0 = xa;
            if (xb > ux1) ux1 = xb;
            if (y < uy0) uy0 = y;
            if (y + 1 > uy1) uy1 = y + 1;
        }
        if (ux1 > ux0 && uy1 > uy0) {
            g_gx0 = ux0 - 2; g_gy0 = uy0 - 2; g_gx1 = ux1 + 2; g_gy1 = uy1 + 2;
        } else {
            g_gx0 = g_gy0 = g_gx1 = g_gy1 = 0;
        }
    }
}

// falloff of a blurred edge: 1 well inside, 0.5 on the edge, 0 at +blur. a
// smootherstep stands in for the gaussian's erf.
static uint8_t g_fall[257];
static bool g_fall_ok = false;
static void fall_init() {
    for (int i = 0; i <= 256; i++) {
        float u = (float)i / 256.0f;               // 0 at -blur, 1 at +blur
        float s = u * u * u * (u * (u * 6.0f - 15.0f) + 10.0f);
        g_fall[i] = (uint8_t)(255.0f * (1.0f - s) + 0.5f);
    }
    g_fall_ok = true;
}

// kurono.wm.shadowsimd: the shadow's straight runs (scale2 by one weight, or by
// one weight per column) four pixels at a time. pmullw/psrlw on each channel is
// scale2 exactly.
typedef unsigned short sh_v8hu __attribute__((vector_size(16)));
typedef char           sh_v16qi __attribute__((vector_size(16)));
typedef short          sh_v8hi __attribute__((vector_size(16)));
static inline void shade4(uint32_t* p, sh_v8hu wl, sh_v8hu wh) {
    const sh_v16qi z = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    sh_v16qi v;
    __builtin_memcpy(&v, p, 16);
    sh_v8hi lo = (sh_v8hi)((sh_v8hu)((sh_v8hi)__builtin_ia32_punpcklbw128(v, z) * (sh_v8hi)wl) >> 8);
    sh_v8hi hi = (sh_v8hi)((sh_v8hu)((sh_v8hi)__builtin_ia32_punpckhbw128(v, z) * (sh_v8hi)wh) >> 8);
    const sh_v16qi a = {0, 0, 0, -1, 0, 0, 0, -1, 0, 0, 0, -1, 0, 0, 0, -1};
    v = __builtin_ia32_packuswb128(lo, hi) | a;
    __builtin_memcpy(p, &v, 16);
}
static inline void shade_run(uint32_t* row, int px, int e, uint32_t w) {
    const unsigned short s = (unsigned short)w;
    const sh_v8hu k = {s, s, s, s, s, s, s, s};
    for (; px + 4 <= e; px += 4) shade4(row + px, k, k);
    for (; px < e; px++) row[px] = scale2(row[px], w) | 0xFF000000u;
}
// per column weights ws[0..n) (256 = untouched)
static inline void shade_cols(uint32_t* row, int px, const uint16_t* ws, int n) {
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        const unsigned short a = ws[i], b = ws[i + 1], c = ws[i + 2], d = ws[i + 3];
        const sh_v8hu wl = {a, a, a, a, b, b, b, b}, wh = {c, c, c, c, d, d, d, d};
        shade4(row + px + i, wl, wh);
    }
    for (; i < n; i++) if (ws[i] < 256) row[px + i] = scale2(row[px + i], ws[i]) | 0xFF000000u;
}

void SoftShadow(float x, float y, float w, float h, float r, float blur, float dy, int alpha, bool hole) {
    GfxTrace::Scope _ft(GfxTrace::PH_FX);   // fractal soft shadow
    FrameCost::Prof _fp(FrameCost::S_SHADOW);   // kurono.fcprof
    ProfScope ps(0);
    if (alpha <= 0 || w < 1.0f || h < 1.0f) return;
    static bool s_ss_split = false;
    if (Graphics::ClipRegionOn() && !s_ss_split) {
        s_ss_split = true;
        int sx = 0, sy = 0, sw = 0, sh = 0;
        bool had = Graphics::GetScissor(sx, sy, sw, sh);
        int rn = Graphics::ClipRegionCount();
        for (int i = 0; i < rn; i++) {
            Graphics::Rect b = Graphics::ClipRegionBox(i);
            if (had) {
                int ax0 = b.x > sx ? b.x : sx, ay0 = b.y > sy ? b.y : sy;
                int ax1 = b.x + b.w < sx + sw ? b.x + b.w : sx + sw;
                int ay1 = b.y + b.h < sy + sh ? b.y + b.h : sy + sh;
                if (ax1 <= ax0 || ay1 <= ay0) continue;
                b = Graphics::Rect{ ax0, ay0, ax1 - ax0, ay1 - ay0 };
            }
            Graphics::SetScissor(b.x, b.y, b.w, b.h);
            SoftShadow(x, y, w, h, r, blur, dy, alpha, hole);
        }
        if (had) Graphics::SetScissor(sx, sy, sw, sh); else Graphics::ClearScissor();
        s_ss_split = false;
        return;
    }
    uint32_t* buf; int pitch, scr_w, scr_h;
    if (!screen32w(buf, pitch, scr_w, scr_h)) return;
    if (!g_fall_ok) fall_init();
    if (alpha > 255) alpha = 255;
    if (blur < 1.0f) blur = 1.0f;
    if (r * 2.0f > w) r = w * 0.5f;
    if (r * 2.0f > h) r = h * 0.5f;
    const float cx = x + w * 0.5f, cy = y + dy + h * 0.5f;
    const float hx = w * 0.5f - r, hy = h * 0.5f - r;
    int X0 = ifloor_(x - blur), X1 = ifloor_(x + w + blur) + 1;
    int Y0 = ifloor_(y + dy - blur), Y1 = ifloor_(y + dy + h + blur) + 1;
    if (X0 < g_wx0) X0 = g_wx0;
    if (Y0 < g_wy0) Y0 = g_wy0;
    if (X1 > scr_w) X1 = scr_w;
    if (Y1 > scr_h) Y1 = scr_h;
    if (X0 >= X1 || Y0 >= Y1) return;
    const float inv = 128.0f / blur;               // d -> lut index around 128
    // pixels whose column lies over the straight top/bottom edge: |qx| <= 0
    int mx0 = (int)(cx - hx - 0.5f) + 1, mx1 = (int)(cx + hx - 0.5f) + 1;
    if (mx0 < X0) mx0 = X0;
    if (mx1 > X1) mx1 = X1;
    if (mx1 < mx0) mx1 = mx0;
    // hole: the caster's own inside (cross shape). it is skipped always: an
    // opaque caster hides it, and under a fading one the shadow stays outside
    // like a real cast shadow would.
    (void)hole;
    int hx0 = (int)x, hx1 = (int)(x + w), hy0 = (int)y, hy1 = (int)(y + h), hr = (int)r + 1;
    // the side bands of the rows along the straight left and right edges have
    // one weight per column: worked out once, drawn four at a time.
    static uint16_t s_side[2][256];
    int nl = 0, nr = 0, l0 = 0;   // l0: left columns too far out to darken
    const int rx0 = hx1 > X0 ? hx1 : X0;
    if (FrameCost::g_shadow_simd) {
        nl = (hx0 < X1 ? hx0 : X1) - X0;
        nr = X1 - rx0;
        if (nl < 0 || nl > 256) nl = 0;
        if (nr < 0 || nr > 256) nr = 0;
        for (int side = 0; side < 2; side++) {
            const int n = side ? nr : nl, first = side ? rx0 : X0;
            for (int i = 0; i < n; i++) {
                float qx = (float)(first + i) + 0.5f - cx;
                if (qx < 0.0f) qx = -qx;
                qx -= hx;
                int li = (int)((qx - r) * inv) + 128;
                if (li < 0) li = 0;
                const uint32_t a = li >= 256 ? 0 : ((uint32_t)g_fall[li] * (uint32_t)alpha) >> 8;
                s_side[side][i] = (uint16_t)(256 - a);
            }
        }
        // outside the falloff nothing is written, as in the pixel loop
        while (l0 < nl && s_side[0][l0] == 256) l0++;
        while (nr > 0 && s_side[1][nr - 1] == 256) nr--;
    }
    // a band too wide for the table stays with the pixel loop
    const bool side_ok = FrameCost::g_shadow_simd && (hx0 < X1 ? hx0 : X1) - X0 <= 256 && X1 - rx0 <= 256;
    for (int py = Y0; py < Y1; py++) {
        float qy = (float)py + 0.5f - cy;
        if (qy < 0.0f) qy = -qy;
        qy -= hy;
        uint32_t* row = buf + (size_t)py * pitch;
        int sk0 = X1, sk1 = X1;
        if (py >= hy0 && py < hy1) {
            bool mid = py >= hy0 + hr && py < hy1 - hr;
            sk0 = mid ? hx0 : hx0 + hr;
            sk1 = mid ? hx1 : hx1 - hr;
            if (sk0 < X0) sk0 = X0;
            if (sk1 > X1) sk1 = X1;
            if (sk1 < sk0) sk1 = sk0;
        }
        // middle span over a straight edge: one alpha for the whole run
        uint32_t ma = 0;
        bool mconst = qy >= 0.0f;
        if (mconst) {
            int li = (int)((qy - r) * inv) + 128;
            if (li < 0) li = 0;
            ma = li >= 256 ? 0 : ((uint32_t)g_fall[li] * (uint32_t)alpha) >> 8;
        }
        // a straight side row (between the corners, the caster's whole width
        // skipped, qy < 0): only the two side bands draw.
        if (qy < 0.0f && py >= hy0 + hr && py < hy1 - hr &&
            sk0 == (hx0 > X0 ? hx0 : X0) && sk1 == (hx1 < X1 ? hx1 : X1) && side_ok) {
            if (nl > l0) shade_cols(row, X0 + l0, s_side[0] + l0, nl - l0);
            if (nr) shade_cols(row, rx0, s_side[1], nr);
            continue;
        }
        for (int px = X0; px < X1; px++) {
            if (px >= sk0 && px < sk1) { px = sk1 - 1; continue; }
            if (mconst && px >= mx0 && px < mx1) {
                int e = mx1;
                if (sk0 > px && sk0 < e) e = sk0;
                if (ma && FrameCost::g_shadow_simd && px < e) { shade_run(row, px, e, 256 - ma); px = e; }
                else if (ma) for (; px < e; px++) row[px] = scale2(row[px], 256 - ma) | 0xFF000000u;
                else px = e;
                px--;
                continue;
            }
            if (py >= hy0 && py < hy1 && px >= hx0 && px < hx1) {
                // inside a corner square of the caster: skip what the caster
                // itself covers, so a translucent card shows no dark corners
                float ccx = px < hx0 + hr ? x + r : x + w - r;
                float ccy = py < hy0 + hr ? y + r : y + h - r;
                float ex = (float)px + 0.5f - ccx, ey = (float)py + 0.5f - ccy;
                bool in_x = (px < hx0 + hr && ex <= 0.0f) || (px >= hx1 - hr && ex >= 0.0f);
                bool in_y = (py < hy0 + hr && ey <= 0.0f) || (py >= hy1 - hr && ey >= 0.0f);
                if (!(in_x && in_y) || ex * ex + ey * ey <= (r - 0.5f) * (r - 0.5f)) continue;
            }
            float qx = (float)px + 0.5f - cx;
            if (qx < 0.0f) qx = -qx;
            qx -= hx;
            float d;
            if (qx > 0.0f && qy > 0.0f) d = Sqrt(qx * qx + qy * qy) - r;
            else d = (qx > qy ? qx : qy) - r;
            int li = (int)(d * inv) + 128;
            if (li >= 256) continue;
            if (li < 0) li = 0;
            uint32_t a = ((uint32_t)g_fall[li] * (uint32_t)alpha) >> 8;
            if (!a) continue;
            row[px] = scale2(row[px], 256 - a) | 0xFF000000u;
        }
    }
}

}

// end of file.
