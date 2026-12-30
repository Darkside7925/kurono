// kwp_scene.h - cpu renderer for the 2d subset of wallpaper engine scene wallpapers Header only,
// static functions, c99, no globals. All state lives in the kws handle. The code is its own, written
// from the format notes (tools/wallpaper_engine/ we_inspect.py) and from the stock effect shaders that
// ship inside each scene.pkg. Files come through a callback.
#ifndef KWP_SCENE_H
#define KWP_SCENE_H

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>
#include <strings.h>
#include <pthread.h>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif

// the daemon includes stb_image.h with STB_IMAGE_IMPLEMENTATION first; only pull the
// declarations in when nobody did (the implementation part is not include guarded)
#ifndef STBI_INCLUDE_STB_IMAGE_H
#include "third_party/stb_image.h"
#endif
#include "kwp_json.h"

typedef int (*kws_read_fn)(void* ctx, const char* path, unsigned char** data, unsigned long* len);

#define KWS_PI 3.14159265358979f
#define KWS_TWO_PI 6.28318530717959f
#define KWS_MAXFX 8
#define KWS_ACT 64
#define KWS_MAXTHREADS 16
#define KWS_PCAP 1500            // live particles per system
#define KWS_MASKCAP 768          // longest side of a stored mask

// types
typedef struct kws_tex {
    int w, h;                    // stored size
    int ow, oh;                  // size of the source image before pre-scale
    uint32_t* px;                // 0xAARRGGBB, premultiplied for colour textures, raw for masks
    int opaque;                  // every texel alpha 255
    int uni;                     // every texel identical (white, noflow ...)
    float ur, ug;                // the constant (0..1) when uni
    int nfr;                     // sprite sheet frames
    float* fr;                   // 4 floats per frame: x y w h in stored texels
    float* frt;                  // frame durations (seconds)
    float* fbb;                  // per frame visible box u0 v0 u1 v1 (particle sprites)
} kws_tex;

typedef struct { unsigned char* data; unsigned long len; } kws_blob;

typedef struct { char* name; uint32_t off, size; } kws_pe;
typedef struct {
    unsigned char* data; unsigned long len;
    kws_pe* e; int n; unsigned long base;
} kws_pkg;

enum { KWS_FX_SHAKE = 1, KWS_FX_WAVES, KWS_FX_PULSE, KWS_FX_FOLIAGE, KWS_FX_RIPPLE };

typedef struct {
    int type;
    float p[14];                 // parameters, see kws_build_fx
    int ip[4];                   // integer combos
    kws_tex* m[4];               // textures (NULL = constant default)
    int cidx;                    // colour op index (pulse)
    float fr[12];                // per frame constants
    int has_act;
    int bb[4];                   // active cell bbox (inclusive), meaningful when has_act
    uint8_t act[KWS_ACT * KWS_ACT];
} kws_fx;

typedef struct {
    kws_tex* tex;                // NULL for nothing
    int additive, simple;        // simple: opaque texels, no tint, plain alpha-over
    int solid;                   // axis aligned flat fill, no texture sampling
    int ka, kr, kg, kb;          // 0..256 style multipliers (alpha, tint*alpha)
    float fwd[6];                // layer uv -> output px
    float inv[6];                // output px -> layer uv
    int bx0, by0, bx1, by1;      // clipped screen box
    int aligned;                 // 1:1 texel to pixel
    int gx, gy;                  // tile grid origin (screen px)
    int ts;                      // tile size
    int ntx, nty;                // tile counts
    int ia0, ia1, ja0, ja1;      // tile range touched by animated effects
    int nfx, ncol;
    kws_fx fx[KWS_MAXFX];
} kws_layer;

typedef struct {
    float cx, cy;                // centre in output px
    float m00, m01, m10, m11;    // pixel delta -> sprite uv delta
    float fx0, fy0, fw, fh;      // frame rect in texels
    int kr, kg, kb, ka;          // 0..256
    int x0, y0, x1, y1;          // clipped bbox
    int nearest;                 // 1: nearest sampling is good enough
    float rk;                    // stable random for the pixel budget cut
} kws_spr;

typedef struct {
    // emitter
    int shape;                   // 0 sphere 1 box
    float rate, dmin[3], dmax[3], dirs[3], origin[3], smin, smax;
    // initializers
    float life_min, life_max;
    float size_min, size_max, size_exp;
    float col_min[3], col_max[3];
    float al_min, al_max;
    float vel_min[3], vel_max[3];
    float rot_min, rot_max, av_min, av_max;
    float tv_smin, tv_smax;
    int has_tv, has_col, has_rot, has_av;
    // operators
    int has_move; float gravity[3], drag;
    int has_fade; float fade_in, fade_out;
    int has_sc; float sc_s, sc_e, sc_v0, sc_v1;
    int has_ac; float ac_s, ac_e, ac_v0, ac_v1;
    int has_oa; float oa_fmin, oa_fmax, oa_smin, oa_smax;
    int has_op; float op_fmin, op_fmax, op_smin, op_smax, op_pmin, op_pmax, op_mask[3];
    int has_tu; float tu_smin, tu_smax, tu_scale, tu_ts, tu_mask[3];
    // render
    kws_tex* tex;
    int additive, seq, refract;
    float seqmul;
    float starttime;
    int maxcount;
    float m[6];                  // local -> output px
    float ov_alpha, ov_size, ov_life, ov_rate, ov_speed, ov_count, ov_col[3];
    uint32_t seed;
    kws_spr* spr; int nspr, cap;
} kws_psys;

typedef struct { int kind; void* p; } kws_item;     // kind 0 layer, 1 particle system

typedef struct {
    char key[160];
    int usage, tw, th;
    kws_tex* t;
} kws_cent;

typedef struct kws_pool kws_pool;
typedef struct kws {
    kws_pool* pool;              // the band threads, kept between frames
    kws_read_fn rd; void* ctx;
    int ow, oh, fit, threads;
    float sw, sh;                // scene size
    float fwd[6];                // scene (y up) -> output px
    float clear[3]; uint32_t clearpx;
    int skipclear;
    kws_pkg pkg;
    kwj_doc pj, sj;
    const kwj* props;
    kws_tex** texs; int ntex, captex;
    kws_cent* cache; int ncache, capcache;
    kws_item* items; int nitems, capitems;
    char skipped[1024]; char notes[512]; int unsup;
    int maxnodes;
    // render scratch
    uint32_t* outp;
    double t;
    int nlayers, npsys;
    long st_nodes, st_apx, st_ppx; unsigned long long st_tn; long st_why[4];   // debug counters
} kws;

// small helpers
static inline float kws_clampf(float x, float a, float b) { return x < a ? a : (x > b ? b : x); }
static inline int kws_clampi(int x, int a, int b) { return x < a ? a : (x > b ? b : x); }
static inline float kws_mixf(float a, float b, float t) { return a + (b - a) * t; }
static inline float kws_smooth(float a, float b, float x) {
    if (b == a) return x < a ? 0.f : 1.f;
    float t = kws_clampf((x - a) / (b - a), 0.f, 1.f);
    return t * t * (3.f - 2.f * t);
}

static void kws_note(char* dst, size_t cap, const char* what) {
    if (strstr(dst, what)) return;
    size_t n = strlen(dst);
    size_t w = strlen(what);
    if (n + w + 3 >= cap) return;
    if (n) { dst[n++] = ','; dst[n++] = ' '; }
    memcpy(dst + n, what, w + 1);
}
static void kws_skip(kws* s, const char* fmt, ...) {
    char b[128];
    va_list ap; va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    kws_note(s->skipped, sizeof s->skipped, b);
    s->unsup = 1;
}
static void kws_info(kws* s, const char* fmt, ...) {
    char b[128];
    va_list ap; va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    kws_note(s->notes, sizeof s->notes, b);
}

static inline uint32_t kws_h(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16;
    return x;
}
static inline float kws_rnd(uint32_t seed, uint32_t k, uint32_t i) {
    return (float)(kws_h(seed ^ kws_h(k * 0x9E3779B1U + i * 0x85EBCA6BU + 1U)) >> 8) * (1.0f / 16777216.0f);
}

// 2x3 affine matrices: x' = m0 x + m1 y + m2, y' = m3 x + m4 y + m5
static void kws_mmul(float* r, const float* a, const float* b) {     // r = a * b (b applied first)
    float t[6];
    t[0] = a[0] * b[0] + a[1] * b[3]; t[1] = a[0] * b[1] + a[1] * b[4]; t[2] = a[0] * b[2] + a[1] * b[5] + a[2];
    t[3] = a[3] * b[0] + a[4] * b[3]; t[4] = a[3] * b[1] + a[4] * b[4]; t[5] = a[3] * b[2] + a[4] * b[5] + a[5];
    memcpy(r, t, sizeof t);
}
static int kws_minv(float* r, const float* a) {
    float det = a[0] * a[4] - a[1] * a[3];
    if (fabsf(det) < 1e-12f) return -1;
    float id = 1.f / det, t[6];
    t[0] = a[4] * id; t[1] = -a[1] * id; t[3] = -a[3] * id; t[4] = a[0] * id;
    t[2] = -(t[0] * a[2] + t[1] * a[5]); t[5] = -(t[3] * a[2] + t[4] * a[5]);
    memcpy(r, t, sizeof t);
    return 0;
}
static void kws_mtrs(float* m, float tx, float ty, float rad, float sx, float sy) {
    float c = cosf(rad), sn = sinf(rad);
    m[0] = c * sx; m[1] = -sn * sy; m[2] = tx;
    m[3] = sn * sx; m[4] = c * sy;  m[5] = ty;
}

static inline uint32_t kws_lerp32(uint32_t a, uint32_t b, uint32_t f) {      // f 0..256
    uint32_t rb = (((a & 0x00FF00FFu) * (256 - f) + (b & 0x00FF00FFu) * f) >> 8) & 0x00FF00FFu;
    uint32_t ag = ((((a >> 8) & 0x00FF00FFu) * (256 - f) + ((b >> 8) & 0x00FF00FFu) * f)) & 0xFF00FF00u;
    return rb | ag;
}

static inline uint32_t kws_bil(const kws_tex* t, float x, float y) {
    float mx = (float)(t->w - 1), my = (float)(t->h - 1);
    x = x < 0.f ? 0.f : (x > mx ? mx : x);
    y = y < 0.f ? 0.f : (y > my ? my : y);
    int x0 = (int)x, y0 = (int)y;
    int x1 = x0 + 1 < t->w ? x0 + 1 : x0, y1 = y0 + 1 < t->h ? y0 + 1 : y0;
    uint32_t fx = (uint32_t)((x - (float)x0) * 256.f), fy = (uint32_t)((y - (float)y0) * 256.f);
    const uint32_t* r0 = t->px + (size_t)y0 * t->w;
    const uint32_t* r1 = t->px + (size_t)y1 * t->w;
    return kws_lerp32(kws_lerp32(r0[x0], r0[x1], fx), kws_lerp32(r1[x0], r1[x1], fx), fy);
}

// float sample of a mask/noise texture at uv, giving r,g,b in 0..1
static void kws_msamp(const kws_tex* t, float u, float v, int repeat, float* r, float* g, float* b) {
    if (!t) { *r = 1.f; if (g) *g = 1.f; if (b) *b = 1.f; return; }
    if (t->uni) { *r = t->ur; if (g) *g = t->ug; if (b) *b = t->ur; return; }
    float x = u * (float)t->w - 0.5f, y = v * (float)t->h - 0.5f;
    int x0 = (int)floorf(x), y0 = (int)floorf(y);
    float fx = x - (float)x0, fy = y - (float)y0;
    int x1 = x0 + 1, y1 = y0 + 1;
    if (repeat) {
        x0 = ((x0 % t->w) + t->w) % t->w; x1 = ((x1 % t->w) + t->w) % t->w;
        y0 = ((y0 % t->h) + t->h) % t->h; y1 = ((y1 % t->h) + t->h) % t->h;
    } else {
        x0 = kws_clampi(x0, 0, t->w - 1); x1 = kws_clampi(x1, 0, t->w - 1);
        y0 = kws_clampi(y0, 0, t->h - 1); y1 = kws_clampi(y1, 0, t->h - 1);
    }
    uint32_t p00 = t->px[(size_t)y0 * t->w + x0], p10 = t->px[(size_t)y0 * t->w + x1];
    uint32_t p01 = t->px[(size_t)y1 * t->w + x0], p11 = t->px[(size_t)y1 * t->w + x1];
    float w00 = (1 - fx) * (1 - fy), w10 = fx * (1 - fy), w01 = (1 - fx) * fy, w11 = fx * fy;
    const float k = 1.f / 255.f;
    *r = (float)(((p00 >> 16) & 255) * w00 + ((p10 >> 16) & 255) * w10 + ((p01 >> 16) & 255) * w01 + ((p11 >> 16) & 255) * w11) * k;
    if (g) *g = (float)(((p00 >> 8) & 255) * w00 + ((p10 >> 8) & 255) * w10 + ((p01 >> 8) & 255) * w01 + ((p11 >> 8) & 255) * w11) * k;
    if (b) *b = (float)((p00 & 255) * w00 + (p10 & 255) * w10 + (p01 & 255) * w01 + (p11 & 255) * w11) * k;
}

// pkg reader (in memory, bounds checked)
static int kws_rd32(const unsigned char* d, unsigned long len, unsigned long* p, uint32_t* v) {
    if (*p + 4 > len) return -1;
    *v = (uint32_t)d[*p] | ((uint32_t)d[*p + 1] << 8) | ((uint32_t)d[*p + 2] << 16) | ((uint32_t)d[*p + 3] << 24);
    *p += 4;
    return 0;
}

static void kws_pkg_free(kws_pkg* k) {
    for (int i = 0; i < k->n; i++) free(k->e[i].name);
    free(k->e); free(k->data);
    memset(k, 0, sizeof *k);
}

static int kws_pkg_parse(kws_pkg* k) {
    unsigned long p = 0;
    uint32_t n, cnt;
    if (kws_rd32(k->data, k->len, &p, &n) || n < 4 || n > 64 || p + n > k->len) return -1;
    if (memcmp(k->data + p, "PKGV", 4) != 0) return -1;
    p += n;
    if (kws_rd32(k->data, k->len, &p, &cnt) || cnt > 200000) return -1;
    k->e = (kws_pe*)calloc(cnt ? cnt : 1, sizeof(kws_pe));
    if (!k->e) return -1;
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t nl, off, sz;
        if (kws_rd32(k->data, k->len, &p, &nl) || nl > 4096 || p + nl > k->len) return -1;
        char* nm = (char*)malloc(nl + 1);
        if (!nm) return -1;
        memcpy(nm, k->data + p, nl); nm[nl] = 0;
        p += nl;
        if (kws_rd32(k->data, k->len, &p, &off) || kws_rd32(k->data, k->len, &p, &sz)) { free(nm); return -1; }
        k->e[i].name = nm; k->e[i].off = off; k->e[i].size = sz;
        k->n = (int)i + 1;
    }
    k->base = p;
    return 0;
}

// find a file: package first, then the assets dir through the callback.
// *owned is set when the buffer must be free()d by the caller.
static int kws_file(kws* s, const char* name, const unsigned char** d, unsigned long* len, unsigned char** owned) {
    *owned = NULL;
    for (int i = 0; i < s->pkg.n; i++) {
        if (strcasecmp(s->pkg.e[i].name, name) == 0) {
            unsigned long off = s->pkg.base + s->pkg.e[i].off;
            if (off > s->pkg.len || (unsigned long)s->pkg.e[i].size > s->pkg.len - off) return -1;
            *d = s->pkg.data + off; *len = s->pkg.e[i].size;
            return 0;
        }
    }
    char path[512];
    if (strlen(name) + 8 >= sizeof path) return -1;
    snprintf(path, sizeof path, "assets/%s", name);
    unsigned char* b = NULL; unsigned long l = 0;
    if (s->rd(s->ctx, path, &b, &l) < 0 || !b) return -1;
    *owned = b; *d = b; *len = l;
    return 0;
}

static int kws_json_file(kws* s, const char* name, kwj_doc* doc) {
    const unsigned char* d; unsigned long l; unsigned char* o;
    if (kws_file(s, name, &d, &l, &o) < 0) return -1;
    int r = kwj_parse(doc, d, l);
    free(o);
    return r;
}

// texture decode
static int kws_lz4(const uint8_t* src, size_t sn, uint8_t* dst, size_t dn) {
    size_t i = 0, o = 0;
    while (i < sn) {
        unsigned tok = src[i++];
        size_t lit = tok >> 4;
        if (lit == 15) {
            unsigned b;
            do { if (i >= sn) return -1; b = src[i++]; lit += b; } while (b == 255);
        }
        if (lit > sn - i || lit > dn - o) return -1;
        memcpy(dst + o, src + i, lit);
        i += lit; o += lit;
        if (i >= sn) break;
        if (i + 2 > sn) return -1;
        size_t off = (size_t)src[i] | ((size_t)src[i + 1] << 8);
        i += 2;
        size_t ml = tok & 15;
        if (ml == 15) {
            unsigned b;
            do { if (i >= sn) return -1; b = src[i++]; ml += b; } while (b == 255);
        }
        ml += 4;
        if (off == 0 || off > o || ml > dn - o) return -1;
        for (size_t k = 0; k < ml; k++) dst[o + k] = dst[o + k - off];
        o += ml;
    }
    return o == dn ? 0 : -1;
}

static inline uint32_t kws_c565(uint32_t v) {
    uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    r = (r << 3) | (r >> 2); g = (g << 2) | (g >> 4); b = (b << 3) | (b >> 2);
    return (r << 16) | (g << 8) | b;
}

// kind 1/3/5 = dxt1/3/5 into 0xAARRGGBB straight alpha
static int kws_dxt(const uint8_t* d, size_t n, int w, int h, int kind, uint32_t* out) {
    int bw = (w + 3) / 4, bh = (h + 3) / 4;
    size_t bsz = kind == 1 ? 8 : 16;
    if ((size_t)bw * bh * bsz > n) return -1;
    const uint8_t* p = d;
    for (int by = 0; by < bh; by++) {
        for (int bx = 0; bx < bw; bx++, p += bsz) {
            const uint8_t* cb = p + (bsz - 8);
            uint32_t c0 = cb[0] | (cb[1] << 8), c1 = cb[2] | (cb[3] << 8);
            uint32_t pal[4];
            uint32_t a = kws_c565(c0), b = kws_c565(c1);
            pal[0] = 0xFF000000u | a; pal[1] = 0xFF000000u | b;
            if (c0 > c1 || kind != 1) {
                uint32_t r2 = (2 * ((a >> 16) & 255) + ((b >> 16) & 255)) / 3, g2 = (2 * ((a >> 8) & 255) + ((b >> 8) & 255)) / 3, b2 = (2 * (a & 255) + (b & 255)) / 3;
                uint32_t r3 = (((a >> 16) & 255) + 2 * ((b >> 16) & 255)) / 3, g3 = (((a >> 8) & 255) + 2 * ((b >> 8) & 255)) / 3, b3 = ((a & 255) + 2 * (b & 255)) / 3;
                pal[2] = 0xFF000000u | (r2 << 16) | (g2 << 8) | b2;
                pal[3] = 0xFF000000u | (r3 << 16) | (g3 << 8) | b3;
            } else {
                uint32_t r2 = (((a >> 16) & 255) + ((b >> 16) & 255)) / 2, g2 = (((a >> 8) & 255) + ((b >> 8) & 255)) / 2, b2 = ((a & 255) + (b & 255)) / 2;
                pal[2] = 0xFF000000u | (r2 << 16) | (g2 << 8) | b2;
                pal[3] = 0;
            }
            uint32_t idx = (uint32_t)cb[4] | ((uint32_t)cb[5] << 8) | ((uint32_t)cb[6] << 16) | ((uint32_t)cb[7] << 24);
            uint32_t al[16];
            for (int i = 0; i < 16; i++) al[i] = 255;
            if (kind == 3) {
                for (int i = 0; i < 16; i++) al[i] = ((p[i / 2] >> (4 * (i & 1))) & 15) * 17;
            } else if (kind == 5) {
                uint32_t a0 = p[0], a1 = p[1], t[8];
                t[0] = a0; t[1] = a1;
                if (a0 > a1) for (uint32_t i = 1; i < 7; i++) t[i + 1] = ((7 - i) * a0 + i * a1) / 7;
                else {
                    for (uint32_t i = 1; i < 5; i++) t[i + 1] = ((5 - i) * a0 + i * a1) / 5;
                    t[6] = 0; t[7] = 255;
                }
                uint64_t bits = 0;
                for (int i = 0; i < 6; i++) bits |= (uint64_t)p[2 + i] << (8 * i);
                for (int i = 0; i < 16; i++) al[i] = t[(bits >> (3 * i)) & 7];
            }
            for (int i = 0; i < 16; i++) {
                int x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x >= w || y >= h) continue;
                uint32_t c = pal[(idx >> (2 * i)) & 3];
                if (kind == 1) out[(size_t)y * w + x] = c;
                else out[(size_t)y * w + x] = (al[i] << 24) | (c & 0x00FFFFFFu);
            }
        }
    }
    return 0;
}

typedef struct {
    int w, h;
    uint32_t* px;
    int nfr; float* fr; float* frt;
} kws_img;

// usage 0 colour layer, 1 mask (raw channels, r in bits 16..23, g in 8..15), 2 particle sprite
// (r8 becomes alpha). colour output is premultiplied.
static int kws_decode_tex(const unsigned char* d, unsigned long n, int usage, kws_img* o) {
    memset(o, 0, sizeof *o);
    unsigned long p = 0;
    if (n < 64 || memcmp(d, "TEXV", 4) != 0) return -1;
    p = 9;
    if (memcmp(d + p, "TEXI", 4) != 0) return -1;
    p += 9;
    uint32_t fmt, flags, tw, th, iw, ih, unk, cnt;
    if (kws_rd32(d, n, &p, &fmt) || kws_rd32(d, n, &p, &flags) || kws_rd32(d, n, &p, &tw) || kws_rd32(d, n, &p, &th) ||
        kws_rd32(d, n, &p, &iw) || kws_rd32(d, n, &p, &ih) || kws_rd32(d, n, &p, &unk)) return -1;
    if (p + 9 > n || memcmp(d + p, "TEXB", 4) != 0) return -1;
    int texb = atoi((const char*)d + p + 4);
    p += 9;
    if (kws_rd32(d, n, &p, &cnt) || cnt < 1 || cnt > 64) return -1;
    int32_t fif = -1;
    uint32_t isvideo = 0;
    if (texb >= 3) { uint32_t v; if (kws_rd32(d, n, &p, &v)) return -1; fif = (int32_t)v; }
    if (texb >= 4) { if (kws_rd32(d, n, &p, &isvideo)) return -1; }
    if (isvideo) return -1;
    const uint8_t* mip0 = NULL; size_t mip0n = 0; uint8_t* mip0own = NULL;
    uint32_t mw = 0, mh = 0;
    for (uint32_t im = 0; im < cnt; im++) {
        uint32_t mc;
        if (kws_rd32(d, n, &p, &mc) || mc < 1 || mc > 32) { free(mip0own); return -1; }
        for (uint32_t k = 0; k < mc; k++) {
            uint32_t w, h, lz = 0, us = 0, cs;
            if (kws_rd32(d, n, &p, &w) || kws_rd32(d, n, &p, &h)) { free(mip0own); return -1; }
            if (texb >= 2) { if (kws_rd32(d, n, &p, &lz) || kws_rd32(d, n, &p, &us)) { free(mip0own); return -1; } }
            if (kws_rd32(d, n, &p, &cs)) { free(mip0own); return -1; }
            if (cs > n - p) { free(mip0own); return -1; }
            if (im == 0 && k == 0) {
                mw = w; mh = h;
                if (lz) {
                    if (us == 0 || us > (1u << 29)) { free(mip0own); return -1; }
                    mip0own = (uint8_t*)malloc(us);
                    if (!mip0own || kws_lz4(d + p, cs, mip0own, us)) { free(mip0own); return -1; }
                    mip0 = mip0own; mip0n = us;
                } else { mip0 = d + p; mip0n = cs; }
            }
            p += cs;
        }
    }
    // optional animation block
    if (p + 13 <= n && memcmp(d + p, "TEXS", 4) == 0) {
        int texs = atoi((const char*)d + p + 4);
        p += 9;
        uint32_t nf;
        if (kws_rd32(d, n, &p, &nf) == 0 && nf >= 1 && nf <= 4096) {
            if (texs >= 3) { uint32_t a, b; kws_rd32(d, n, &p, &a); kws_rd32(d, n, &p, &b); }
            o->fr = (float*)calloc((size_t)nf * 4, sizeof(float));
            o->frt = (float*)calloc(nf, sizeof(float));
            int got = 0;
            for (uint32_t i = 0; o->fr && i < nf; i++) {
                uint32_t idx, v[6]; float f[6], dur;
                if (kws_rd32(d, n, &p, &idx)) break;
                uint32_t dd; if (kws_rd32(d, n, &p, &dd)) break;
                memcpy(&dur, &dd, 4);
                int bad = 0;
                for (int k = 0; k < 6; k++) {
                    if (kws_rd32(d, n, &p, &v[k])) { bad = 1; break; }
                    if (texs == 1) f[k] = (float)v[k]; else memcpy(&f[k], &v[k], 4);
                }
                if (bad) break;
                // layout: x y w (unused unused) h
                // NaN / Inf from a crafted file become 0: (int)NaN is INT_MIN
                for (int k = 0; k < 6; k++) if (!(f[k] == f[k]) || f[k] > 1e9f || f[k] < -1e9f) f[k] = 0.f;
                o->fr[got * 4 + 0] = fabsf(f[0]); o->fr[got * 4 + 1] = fabsf(f[1]);
                o->fr[got * 4 + 2] = fabsf(f[2]); o->fr[got * 4 + 3] = fabsf(f[5]);
                o->frt[got] = (dur == dur && dur > 0.f && dur < 1000.f) ? dur : 0.1f;
                got++;
            }
            o->nfr = got;
            if (!got) { free(o->fr); free(o->frt); o->fr = NULL; o->frt = NULL; }
        }
    }
    int ok = 0;
    uint32_t* px = NULL;
    int w = 0, h = 0;
    if (fif != -1) {
        int comp = 0;
        unsigned char* img = stbi_load_from_memory(mip0, (int)mip0n, &w, &h, &comp, 4);
        if (img && w > 0 && h > 0 && w <= 16384 && h <= 16384) {
            px = (uint32_t*)malloc((size_t)w * h * 4);
            if (px) {
                for (size_t i = 0, e = (size_t)w * h; i < e; i++)
                    px[i] = ((uint32_t)img[i * 4 + 3] << 24) | ((uint32_t)img[i * 4] << 16) | ((uint32_t)img[i * 4 + 1] << 8) | img[i * 4 + 2];
                ok = 1;
            }
        }
        if (img) stbi_image_free(img);
    } else {
        w = (int)mw; h = (int)mh;
        if (w >= 1 && h >= 1 && w <= 16384 && h <= 16384 && (size_t)w * h <= (1u << 27)) {
            size_t np = (size_t)w * h;
            px = (uint32_t*)malloc(np * 4);
            if (px) {
                ok = 1;
                switch (fmt) {
                case 0:
                    if (mip0n < np * 4) { ok = 0; break; }
                    for (size_t i = 0; i < np; i++)
                        px[i] = ((uint32_t)mip0[i * 4 + 3] << 24) | ((uint32_t)mip0[i * 4] << 16) | ((uint32_t)mip0[i * 4 + 1] << 8) | mip0[i * 4 + 2];
                    break;
                case 1:
                    if (mip0n < np * 3) { ok = 0; break; }
                    for (size_t i = 0; i < np; i++)
                        px[i] = 0xFF000000u | ((uint32_t)mip0[i * 3] << 16) | ((uint32_t)mip0[i * 3 + 1] << 8) | mip0[i * 3 + 2];
                    break;
                case 2:
                    if (mip0n < np * 2) { ok = 0; break; }
                    for (size_t i = 0; i < np; i++)
                        px[i] = 0xFF000000u | kws_c565((uint32_t)mip0[i * 2] | ((uint32_t)mip0[i * 2 + 1] << 8));
                    break;
                case 4: ok = kws_dxt(mip0, mip0n, w, h, 5, px) == 0; break;
                case 6: ok = kws_dxt(mip0, mip0n, w, h, 3, px) == 0; break;
                case 7: ok = kws_dxt(mip0, mip0n, w, h, 1, px) == 0; break;
                case 8:
                    if (mip0n < np * 2) { ok = 0; break; }
                    for (size_t i = 0; i < np; i++) {
                        uint32_t r = mip0[i * 2], g = mip0[i * 2 + 1];
                        if (usage == 1) px[i] = 0xFF000000u | (r << 16) | (g << 8);
                        else px[i] = (g << 24) | (r << 16) | (r << 8) | r;
                    }
                    break;
                case 9:
                    if (mip0n < np) { ok = 0; break; }
                    for (size_t i = 0; i < np; i++) {
                        uint32_t r = mip0[i];
                        if (usage == 1) px[i] = 0xFF000000u | (r << 16);
                        else if (usage == 2) px[i] = (r << 24) | (r << 16) | (r << 8) | r;
                        else px[i] = 0xFF000000u | (r << 16) | (r << 8) | r;
                    }
                    break;
                default: ok = 0; break;
                }
            }
        }
        // crop padded allocations to the real image
        if (ok && iw >= 1 && ih >= 1 && ((int)iw < w || (int)ih < h) && (int)iw <= w && (int)ih <= h) {
            uint32_t* c = (uint32_t*)malloc((size_t)iw * ih * 4);
            if (c) {
                for (uint32_t y = 0; y < ih; y++) memcpy(c + (size_t)y * iw, px + (size_t)y * w, iw * 4);
                free(px); px = c; w = (int)iw; h = (int)ih;
            }
        }
    }
    free(mip0own);
    if (!ok || !px) { free(px); free(o->fr); free(o->frt); o->fr = NULL; o->frt = NULL; o->nfr = 0; return -1; }
    // premultiply colour textures
    if (usage != 1) {
        for (size_t i = 0, e = (size_t)w * h; i < e; i++) {
            uint32_t v = px[i], a = v >> 24;
            if (a == 255) continue;
            if (a == 0) { px[i] = 0; continue; }
            uint32_t r = (((v >> 16) & 255) * a + 127) / 255, g = (((v >> 8) & 255) * a + 127) / 255, b = ((v & 255) * a + 127) / 255;
            px[i] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    }
    o->w = w; o->h = h; o->px = px;
    return 0;
}

// resampling: integer box reduce, then bilinear to the exact size
static uint32_t* kws_resize(const uint32_t* s, int sw, int sh, int dw, int dh) {
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    int k = sw / dw < sh / dh ? sw / dw : sh / dh;
    if (k < 1) k = 1;
    const uint32_t* src = s;
    uint32_t* tmp = NULL;
    int rw = sw, rh = sh;
    if (k > 1) {
        rw = sw / k; rh = sh / k;
        tmp = (uint32_t*)malloc((size_t)rw * rh * 4);
        if (!tmp) return NULL;
        uint32_t kk = (uint32_t)(k * k);
        uint64_t inv = ((1ull << 32) + kk - 1) / kk;
        for (int y = 0; y < rh; y++) {
            for (int x = 0; x < rw; x++) {
                uint32_t sa = 0, sr = 0, sg = 0, sb = 0;
                for (int yy = 0; yy < k; yy++) {
                    const uint32_t* r = s + (size_t)(y * k + yy) * sw + (size_t)x * k;
                    for (int xx = 0; xx < k; xx++) {
                        uint32_t v = r[xx];
                        sa += v >> 24; sr += (v >> 16) & 255; sg += (v >> 8) & 255; sb += v & 255;
                    }
                }
                // round to nearest
                sa = (uint32_t)(((uint64_t)(sa + kk / 2) * inv) >> 32);
                sr = (uint32_t)(((uint64_t)(sr + kk / 2) * inv) >> 32);
                sg = (uint32_t)(((uint64_t)(sg + kk / 2) * inv) >> 32);
                sb = (uint32_t)(((uint64_t)(sb + kk / 2) * inv) >> 32);
                tmp[(size_t)y * rw + x] = (sa << 24) | (sr << 16) | (sg << 8) | sb;
            }
        }
        src = tmp;
        if (rw == dw && rh == dh) return tmp;
    }
    uint32_t* d = (uint32_t*)malloc((size_t)dw * dh * 4);
    if (!d) { free(tmp); return NULL; }
    int* xi = (int*)malloc((size_t)dw * 3 * sizeof(int));
    if (!xi) { free(d); free(tmp); return NULL; }
    for (int x = 0; x < dw; x++) {
        float sx = ((float)x + 0.5f) * (float)rw / (float)dw - 0.5f;
        if (sx < 0) sx = 0;
        if (sx > (float)(rw - 1)) sx = (float)(rw - 1);
        int x0 = (int)sx;
        xi[x * 3] = x0; xi[x * 3 + 1] = x0 + 1 < rw ? x0 + 1 : x0; xi[x * 3 + 2] = (int)((sx - (float)x0) * 256.f);
    }
    for (int y = 0; y < dh; y++) {
        float sy = ((float)y + 0.5f) * (float)rh / (float)dh - 0.5f;
        if (sy < 0) sy = 0;
        if (sy > (float)(rh - 1)) sy = (float)(rh - 1);
        int y0 = (int)sy, y1 = y0 + 1 < rh ? y0 + 1 : y0;
        uint32_t fy = (uint32_t)((sy - (float)y0) * 256.f);
        const uint32_t* r0 = src + (size_t)y0 * rw;
        const uint32_t* r1 = src + (size_t)y1 * rw;
        uint32_t* o = d + (size_t)y * dw;
        for (int x = 0; x < dw; x++) {
            uint32_t fx = (uint32_t)xi[x * 3 + 2];
            o[x] = kws_lerp32(kws_lerp32(r0[xi[x * 3]], r0[xi[x * 3 + 1]], fx), kws_lerp32(r1[xi[x * 3]], r1[xi[x * 3 + 1]], fx), fy);
        }
    }
    free(xi); free(tmp);
    return d;
}

static uint32_t* kws_crop(const uint32_t* s, int sw, int sh, int x, int y, int w, int h) {
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= sw || y >= sh) return NULL;
    if (x + w > sw) w = sw - x;
    if (y + h > sh) h = sh - y;
    if (w < 1 || h < 1) return NULL;
    uint32_t* d = (uint32_t*)malloc((size_t)w * h * 4);
    if (!d) return NULL;
    for (int r = 0; r < h; r++) memcpy(d + (size_t)r * w, s + (size_t)(y + r) * sw + x, (size_t)w * 4);
    return d;
}

// texture registry
static kws_tex* kws_tex_new(kws* s, uint32_t* px, int w, int h, int ow, int oh) {
    kws_tex* t = (kws_tex*)calloc(1, sizeof *t);
    if (!t) { free(px); return NULL; }
    t->px = px; t->w = w; t->h = h; t->ow = ow; t->oh = oh;
    if (s->ntex == s->captex) {
        int nc = s->captex ? s->captex * 2 : 32;
        kws_tex** nt = (kws_tex**)realloc(s->texs, (size_t)nc * sizeof(kws_tex*));
        if (!nt) { free(px); free(t); return NULL; }
        s->texs = nt; s->captex = nc;
    }
    s->texs[s->ntex++] = t;
    uint32_t a = 0xFF, first = px[0];
    int uni = 1;
    size_t np = (size_t)w * h;
    for (size_t i = 0; i < np; i++) { a &= px[i] >> 24; if (px[i] != first) uni = 0; }
    t->opaque = a == 255;
    t->uni = uni;
    t->ur = (float)((first >> 16) & 255) / 255.f;
    t->ug = (float)((first >> 8) & 255) / 255.f;
    return t;
}

static void kws_tex_free(kws_tex* t) {
    if (!t) return;
    free(t->px); free(t->fr); free(t->frt); free(t->fbb); free(t);
}

static kws_tex* kws_cache_find(kws* s, const char* key, int usage, int tw, int th) {
    for (int i = 0; i < s->ncache; i++)
        if (s->cache[i].usage == usage && s->cache[i].tw == tw && s->cache[i].th == th && strcmp(s->cache[i].key, key) == 0)
            return s->cache[i].t;
    return NULL;
}
static void kws_cache_add(kws* s, const char* key, int usage, int tw, int th, kws_tex* t) {
    if (s->ncache == s->capcache) {
        int nc = s->capcache ? s->capcache * 2 : 32;
        kws_cent* n = (kws_cent*)realloc(s->cache, (size_t)nc * sizeof(kws_cent));
        if (!n) return;
        s->cache = n; s->capcache = nc;
    }
    kws_cent* e = &s->cache[s->ncache++];
    snprintf(e->key, sizeof e->key, "%s", key);
    e->usage = usage; e->tw = tw; e->th = th; e->t = t;
}

// load "materials/<name>.tex" decoded at full size (caller owns img)
static int kws_load_img(kws* s, const char* name, int usage, kws_img* img) {
    char path[400];
    snprintf(path, sizeof path, "materials/%s.tex", name);
    const unsigned char* d; unsigned long l; unsigned char* own;
    if (kws_file(s, path, &d, &l, &own) < 0) return -1;
    int r = kws_decode_tex(d, l, usage, img);
    free(own);
    return r;
}

// a mask / noise / flow texture, long side capped
static kws_tex* kws_get_mask(kws* s, const char* name, int cap) {
    kws_tex* t = kws_cache_find(s, name, 1, cap, 0);
    if (t) return t;
    kws_img im;
    if (kws_load_img(s, name, 1, &im) < 0) return NULL;
    int w = im.w, h = im.h;
    uint32_t* px = im.px;
    int ow = w, oh = h;
    int ls = w > h ? w : h;
    if (ls > cap) {
        int dw = (int)((float)w * cap / ls + 0.5f), dh = (int)((float)h * cap / ls + 0.5f);
        uint32_t* r = kws_resize(px, w, h, dw, dh);
        if (r) { free(px); px = r; w = dw < 1 ? 1 : dw; h = dh < 1 ? 1 : dh; }
    }
    free(im.fr); free(im.frt);
    t = kws_tex_new(s, px, w, h, ow, oh);
    if (t) kws_cache_add(s, name, 1, cap, 0, t);
    return t;
}

// blending of one pixel (premultiplied source)
static inline uint32_t kws_blend(const kws_layer* L, uint32_t d, uint32_t s) {
    uint32_t sa = s >> 24;
    if (!sa && !L->additive) return d;
    uint32_t sr = (((s >> 16) & 255) * (uint32_t)L->kr) >> 8;
    uint32_t sg = (((s >> 8) & 255) * (uint32_t)L->kg) >> 8;
    uint32_t sb = ((s & 255) * (uint32_t)L->kb) >> 8;
    uint32_t dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
    if (L->additive) {
        dr += sr; dg += sg; db += sb;
    } else {
        uint32_t a = (sa * (uint32_t)L->ka) >> 8;
        uint32_t inv = 256 - a - (a >> 7);
        dr = sr + ((dr * inv) >> 8); dg = sg + ((dg * inv) >> 8); db = sb + ((db * inv) >> 8);
    }
    if (dr > 255) dr = 255;
    if (dg > 255) dg = 255;
    if (db > 255) db = 255;
    return 0xFF000000u | (dr << 16) | (dg << 8) | db;
}

// blend n premultiplied source pixels over dst
static void kws_blend_span(const kws_layer* L, uint32_t* dst, const uint32_t* src, int n) {
    int i = 0;
#if defined(__SSE2__)
    if (L->kr <= 256 && L->kg <= 256 && L->kb <= 256 && L->ka <= 256) {
        const __m128i zero = _mm_setzero_si128();
        // channel multipliers in memory order b g r a, two pixels per register
        const __m128i K = _mm_set_epi16((short)L->ka, (short)L->kr, (short)L->kg, (short)L->kb, (short)L->ka, (short)L->kr, (short)L->kg, (short)L->kb);
        const __m128i c256 = _mm_set1_epi16(256);
        const __m128i amask = _mm_set1_epi32((int)0xFF000000u);
        if (L->additive) {
            for (; i + 4 <= n; i += 4) {
                __m128i sv = _mm_loadu_si128((const __m128i*)(src + i));
                if (_mm_movemask_epi8(_mm_cmpeq_epi8(sv, zero)) == 0xFFFF) continue;
                __m128i dv = _mm_loadu_si128((const __m128i*)(dst + i));
                __m128i lo = _mm_srli_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(sv, zero), K), 8);
                __m128i hi = _mm_srli_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(sv, zero), K), 8);
                __m128i r = _mm_adds_epu8(dv, _mm_packus_epi16(lo, hi));
                _mm_storeu_si128((__m128i*)(dst + i), _mm_or_si128(r, amask));
            }
        } else {
            for (; i + 4 <= n; i += 4) {
                __m128i sv = _mm_loadu_si128((const __m128i*)(src + i));
                if (_mm_movemask_epi8(_mm_cmpeq_epi8(sv, zero)) == 0xFFFF) continue;
                __m128i dv = _mm_loadu_si128((const __m128i*)(dst + i));
                __m128i slo = _mm_srli_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(sv, zero), K), 8);
                __m128i shi = _mm_srli_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(sv, zero), K), 8);
                // inv = 256 - a - (a >> 7), alpha broadcast over each pixel's four lanes
                __m128i alo = _mm_shufflehi_epi16(_mm_shufflelo_epi16(slo, 0xFF), 0xFF);
                __m128i ahi = _mm_shufflehi_epi16(_mm_shufflelo_epi16(shi, 0xFF), 0xFF);
                __m128i ilo = _mm_sub_epi16(_mm_sub_epi16(c256, alo), _mm_srli_epi16(alo, 7));
                __m128i ihi = _mm_sub_epi16(_mm_sub_epi16(c256, ahi), _mm_srli_epi16(ahi, 7));
                __m128i dlo = _mm_srli_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(dv, zero), ilo), 8);
                __m128i dhi = _mm_srli_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(dv, zero), ihi), 8);
                __m128i r = _mm_packus_epi16(_mm_add_epi16(slo, dlo), _mm_add_epi16(shi, dhi));
                _mm_storeu_si128((__m128i*)(dst + i), _mm_or_si128(r, amask));
            }
        }
    }
#endif
    for (; i < n; i++) dst[i] = kws_blend(L, dst[i], src[i]);
}

static void kws_plain_span(const kws_layer* L, uint32_t* dst, const uint32_t* src, int n) {
    if (L->simple) { memcpy(dst, src, (size_t)n * 4); return; }
    kws_blend_span(L, dst, src, n);
}

// effects: per frame constants, per node evaluation
static inline int kws_fx_cell(const kws_fx* f, float u, float v) {
    if (!f->has_act) return 1;
    int cx = (int)(u * KWS_ACT), cy = (int)(v * KWS_ACT);
    if (u < 0.f || v < 0.f || cx >= KWS_ACT || cy >= KWS_ACT) return 0;
    return f->act[cy * KWS_ACT + cx];
}

static void kws_fx_frame(kws_fx* f, double t) {
    const double TP = 6.283185307179586;
    switch (f->type) {
    case KWS_FX_SHAKE: {
        double sp = (double)f->p[0];
        f->fr[0] = (float)fmod(sp * t, TP);
        if (f->ip[0]) {
            for (int k = 0; k < 4; k++) {
                static const double c[4] = {1.0, -0.16161616, 0.0083333, -0.00019841};
                double x = sp * t / (TP / 4.0) * c[k];
                f->fr[1 + k] = (float)((x - floor(x)) * (TP / 4.0));
            }
        }
        break;
    }
    case KWS_FX_WAVES: f->fr[0] = (float)fmod((double)f->p[0] * t, TP); break;
    case KWS_FX_PULSE: {
        float sp = f->p[0], ph = f->p[1], am = f->p[2];
        float e = (float)(fmod((double)sp * t, TP) + ph);
        float pulse = kws_smooth(f->p[3], f->p[4], sinf(e) * 0.5f + 0.5f) * am;
        if (f->p[6] != 0.f) {
            float nr, ng, nb;
            float u = (float)fmod(t * f->p[5], 1.0), v = (float)fmod(t * 0.333 * f->p[5], 1.0);
            kws_msamp(f->m[0], u, v, 1, &nr, &ng, &nb);
            pulse += nr * f->p[6];
        }
        if (pulse < 0.f) pulse = 0.f;
        f->fr[0] = f->p[7] == 1.f ? pulse : powf(pulse, f->p[7]);
        break;
    }
    case KWS_FX_FOLIAGE: {
        static const double a[4] = {1.0, -0.16161616, 0.0083333, -0.00019841};
        static const double b[4] = {-0.5, 0.041666666, -0.0013888889, 0.000024801587};
        double base = (double)f->p[0] * t;
        for (int k = 0; k < 4; k++) {
            f->fr[k] = (float)fmod(base * a[k], TP);
            f->fr[4 + k] = (float)fmod(base * b[k], TP);
        }
        break;
    }
    case KWS_FX_RIPPLE: {
        f->fr[0] = (float)(t * (double)f->p[1] * (double)f->p[1]);
        f->fr[1] = (float)(t * (double)f->p[3] * (double)f->p[3]);
        break;
    }
    default: break;
    }
}

static inline float kws_powsign(float x, float p) {
    if (p == 1.f) return x;
    return (x < 0.f ? -1.f : 1.f) * powf(fabsf(x), p);
}

// run the effect chain (last effect first) for one layer-uv point. out[0..1] = sample uv,
// out[2 + 2c], out[3 + 2c] = colour op params. returns 1 when something was evaluated.
static int kws_eval_node(const kws_layer* L, float u0, float v0, float* out) {
    float u = u0, v = v0;
    int touched = 0;
    for (int c = 0; c < L->ncol * 2; c++) out[2 + c] = 0.f;
    for (int i = L->nfx - 1; i >= 0; i--) {
        const kws_fx* f = &L->fx[i];
        if (!kws_fx_cell(f, u, v)) continue;
        touched = 1;
        switch (f->type) {
        case KWS_FX_SHAKE: {
            float fr_, fg_, ph_, dummy;
            kws_msamp(f->m[1], u, v, 0, &ph_, &dummy, &dummy);
            kws_msamp(f->m[0], u, v, 0, &fr_, &fg_, &dummy);
            float phase = ph_ * (KWS_PI * 0.5f);
            float fmx = (fr_ - 0.498f) * 2.f, fmy = (fg_ - 0.498f) * 2.f;
            float off;
            float fx = f->p[2], fy = f->p[3];
            if (f->ip[0]) {
                float sum = 0.f;
                for (int k = 0; k < 4; k++) {
                    float a = phase + f->fr[1 + k];
                    float sn = sinf(a), cs = cosf(a);
                    float sv = sn * 0.498f + 0.5f;
                    float bs = cs >= 0.f ? 1.f : 0.f;
                    float s1 = 1.f - powf(1.f - sv, fx), s2 = powf(sv, fy);
                    sum += (s1 + (s2 - s1) * bs) * 0.5f;
                }
                off = sum;
            } else {
                float time = f->fr[0] + phase;
                float x = time / (KWS_PI * 0.5f);
                x = x - floorf(x);
                off = sinf(x * (KWS_PI * 0.5f));
                off = off * 0.498f + 0.5f;
                float bs = cosf(time) >= 0.f ? 1.f : 0.f;
                float o1 = fx == 1.f ? off : 1.f - powf(1.f - off, fx);
                float o2 = fy == 1.f ? off : powf(off, fy);
                off = o1 + (o2 - o1) * bs;
            }
            off = kws_clampf((off - f->p[4]) * f->p[5], 0.f, 1.f);
            if (f->ip[1] == 0) off = off * 2.f - 1.f;
            else if (f->ip[1] == 2) off = off - 1.f;
            float amp2 = f->p[1] * f->p[1];
            float dx = off * amp2 * fmx, dy = off * amp2 * fmy;
            float mk = 1.f;
            if (f->m[2]) { float d1; kws_msamp(f->m[2], u + dx, v + dy, 0, &mk, &d1, &d1); }
            u += dx * mk; v += dy * mk;
            break;
        }
        case KWS_FX_WAVES: {
            float mk, d1;
            kws_msamp(f->m[0], u, v, 0, &mk, &d1, &d1);
            float dx = f->p[5], dy = f->p[6];                    // direction
            float pos = fabsf((u - 0.5f) * dx + (v - 0.5f) * dy);
            float dist = f->fr[0] + (u * dx + v * dy) * (f->p[1] + f->p[3] * pos);
            float st = f->p[2] * f->p[2] + f->p[3] * pos;
            float sn = sinf(dist) * st * mk;
            u += dy * sn; v += -dx * sn;
            break;
        }
        case KWS_FX_PULSE: {
            float mk = 1.f, d1;
            if (f->m[1]) kws_msamp(f->m[1], u, v, 0, &mk, &d1, &d1);
            out[2 + 2 * f->cidx] = f->fr[0];
            out[3 + 2 * f->cidx] = mk;
            break;
        }
        case KWS_FX_FOLIAGE: {
            float amp = f->p[7];
            if (f->m[0]) { float mk, d1; kws_msamp(f->m[0], u, v, 0, &mk, &d1, &d1); amp *= mk; }
            float nr, ng, nb;
            kws_msamp(f->m[1], u * f->p[4], v * f->p[4], 1, &nr, &ng, &nb);
            float cd = f->p[5], sd = f->p[6];                    // cos/sin of scroll direction
            float vpx = u * cd - v * sd, vpy = u * sd + v * cd;
            float phase = (ng * KWS_TWO_PI + vpx * 10.f + vpy * 5.f) * f->p[2];
            float ss = 0.f, cc = 0.f;
            for (int k = 0; k < 4; k++) {
                ss += kws_powsign(sinf(phase + f->fr[k]), f->p[1]);
                cc += kws_powsign(sinf(0.4f + phase + f->fr[4 + k]), f->p[1]);
            }
            float aspect = f->p[3];
            float tnx = (1.f / aspect) * cd - aspect * sd, tny = (1.f / aspect) * sd + aspect * cd;
            u += tnx * ss * amp; v += tny * cc * amp;
            break;
        }
        case KWS_FX_RIPPLE: {
            float mk, d1;
            kws_msamp(f->m[0], u, v, 0, &mk, &d1, &d1);
            float sc = f->p[2], ta = f->fr[0], scr = f->fr[1];
            float ax = (u + ta + scr * f->p[7]) * sc * f->p[4];
            float ay = (v + ta + scr * f->p[8]) * sc * f->p[5];
            float bx = (u * 1.333f - ta + scr * f->p[7]) * sc * f->p[4];
            float by = (v * 1.333f - ta + scr * f->p[8]) * sc * f->p[5];
            float n1x, n1y, n1z, n2x, n2y, n2z;
            kws_msamp(f->m[2], ax, ay, 1, &n1x, &n1y, &n1z);
            kws_msamp(f->m[2], bx, by, 1, &n2x, &n2y, &n2z);
            float nx = (n1x * 2.f - 1.f) + (n2x * 2.f - 1.f), ny = (n1y * 2.f - 1.f) + (n2y * 2.f - 1.f);
            float nz = n1z * 2.f - 1.f;
            float len = sqrtf(nx * nx + ny * ny + nz * nz);
            if (len > 1e-6f) { nx /= len; ny /= len; }
            float st = f->p[0] * f->p[0] * mk;
            u += nx * st; v += ny * st;
            break;
        }
        default: break;
        }
    }
    out[0] = u; out[1] = v;
    return touched;
}

// apply the colour ops of one pixel; p premultiplied 0xAARRGGBB
static uint32_t kws_color_ops(const kws_layer* L, uint32_t px, const float* k) {
    float a = (float)(px >> 24), r = (float)((px >> 16) & 255), g = (float)((px >> 8) & 255), b = (float)(px & 255);
    for (int i = 0; i < L->nfx; i++) {
        const kws_fx* f = &L->fx[i];
        if (f->type != KWS_FX_PULSE) continue;
        float pulse = k[2 * f->cidx], mk = k[2 * f->cidx + 1];
        if (mk <= 0.f) continue;
        float tl[3] = {f->p[8], f->p[9], f->p[10]}, th[3] = {f->p[11], f->p[12], f->p[13]};
        float c[3] = {r, g, b}, o[3];
        for (int q = 0; q < 3; q++) {
            float A = c[q] * tl[q], B = c[q] * th[q], S;
            if (f->ip[2] == 2) S = a > 0.5f ? A * B / a : 0.f;          // multiply
            else S = A + B < a ? A + B : a;                               // add (default)
            float X = A + pulse * (S - A);
            o[q] = c[q] + mk * (X - c[q]);
            if (o[q] < 0.f) o[q] = 0.f;
            if (o[q] > a) o[q] = a;
        }
        r = o[0]; g = o[1]; b = o[2];
    }
    return ((uint32_t)a << 24) | ((uint32_t)(r + 0.5f) << 16) | ((uint32_t)(g + 0.5f) << 8) | (uint32_t)(b + 0.5f);
}

// layer drawing
// bilinear row at constant fractional offsets: dst[i] <- lerp of s0/s1 (next row) at (fx, fy) 0..255
static void kws_bil_row_raw(uint32_t* dst, const uint32_t* s0, const uint32_t* s1, int n, uint32_t fx, uint32_t fy) {
    int i = 0;
#if defined(__SSE2__)
    {
        const __m128i zero = _mm_setzero_si128();
        const __m128i wx0 = _mm_set1_epi16((short)(256 - fx)), wx1 = _mm_set1_epi16((short)fx);
        const __m128i wy0 = _mm_set1_epi16((short)(256 - fy)), wy1 = _mm_set1_epi16((short)fy);
        for (; i + 4 <= n; i += 4) {
            __m128i a0 = _mm_loadu_si128((const __m128i*)(s0 + i)), a1 = _mm_loadu_si128((const __m128i*)(s0 + i + 1));
            __m128i b0 = _mm_loadu_si128((const __m128i*)(s1 + i)), b1 = _mm_loadu_si128((const __m128i*)(s1 + i + 1));
            __m128i tl = _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(a0, zero), wx0), _mm_mullo_epi16(_mm_unpacklo_epi8(a1, zero), wx1)), 8);
            __m128i th = _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(a0, zero), wx0), _mm_mullo_epi16(_mm_unpackhi_epi8(a1, zero), wx1)), 8);
            __m128i bl = _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(b0, zero), wx0), _mm_mullo_epi16(_mm_unpacklo_epi8(b1, zero), wx1)), 8);
            __m128i bh = _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(b0, zero), wx0), _mm_mullo_epi16(_mm_unpackhi_epi8(b1, zero), wx1)), 8);
            __m128i rl = _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(tl, wy0), _mm_mullo_epi16(bl, wy1)), 8);
            __m128i rh = _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(th, wy0), _mm_mullo_epi16(bh, wy1)), 8);
            _mm_storeu_si128((__m128i*)(dst + i), _mm_packus_epi16(rl, rh));
        }
    }
#endif
    for (; i < n; i++) {
        uint32_t top = fx ? kws_lerp32(s0[i], s0[i + 1], fx) : s0[i];
        uint32_t p = top;
        if (fy) {
            uint32_t bot = fx ? kws_lerp32(s1[i], s1[i + 1], fx) : s1[i];
            p = kws_lerp32(top, bot, fy);
        }
        dst[i] = p;
    }
}


static void kws_bil_row(const kws_layer* L, uint32_t* dst, const uint32_t* s0, const uint32_t* s1, int n, uint32_t fx, uint32_t fy) {
    if (!L->simple) {
        // bilinear into a small buffer, then blend it
        uint32_t tmp[64];
        while (n > 0) {
            int c = n < 64 ? n : 64;
            kws_bil_row_raw(tmp, s0, s1, c, fx, fy);
            kws_blend_span(L, dst, tmp, c);
            dst += c; s0 += c; s1 += c; n -= c;
        }
        return;
    }
    kws_bil_row_raw(dst, s0, s1, n, fx, fy);
}

// pixels of the layer without any animated effect on them, rows ya..yb, columns x0..x1
static void kws_flush_plain(const kws_layer* L, uint32_t* out, int ow, int ya, int yb, int x0, int x1) {
    const kws_tex* t = L->tex;
    if (L->aligned) {
        for (int y = ya; y < yb; y++)
            kws_plain_span(L, out + (size_t)y * ow + x0, t->px + (size_t)(y - L->gy) * t->w + (x0 - L->gx), x1 - x0);
        return;
    }
    const float tw = (float)t->w, th = (float)t->h;
    for (int y = ya; y < yb; y++) {
        uint32_t* dst = out + (size_t)y * ow;
        float fyp = (float)y + 0.5f;
        for (int x = x0; x < x1; x++) {
            float fxp = (float)x + 0.5f;
            float u = L->inv[0] * fxp + L->inv[1] * fyp + L->inv[2];
            float v = L->inv[3] * fxp + L->inv[4] * fyp + L->inv[5];
            if (u < 0.f || v < 0.f || u >= 1.f || v >= 1.f) continue;
            dst[x] = kws_blend(L, dst[x], kws_bil(t, u * tw - 0.5f, v * th - 0.5f));
        }
    }
}

// scratch: 2 node rows of (nn) * stride floats plus 2 flag rows. aligned layers store the
// displacement in texels in node[0..1], rotated ones the sample uv.
static void kws_draw_tilerow(const kws* s, kws_layer* L, uint32_t* out, int j, int ya, int yb, float* nodes, uint8_t* flags) {
    const int TS = L->ts, ow = s->ow;
    const int stride = 2 + 2 * L->ncol;
    const kws_tex* t = L->tex;
    const int ia0 = L->ia0, ia1 = L->ia1;
    const int nn = ia1 - ia0 + 1;
    float* rowA = nodes; float* rowB = nodes + (size_t)nn * stride;
    uint8_t* fa = flags; uint8_t* fb = flags + nn;
    const int have_nodes = L->nfx > 0;
    const float tw = (float)t->w, th = (float)t->h;
#ifdef KWS_STATS
    unsigned long long tn0 = __builtin_ia32_rdtsc();
#endif
    if (have_nodes) {
        for (int r = 0; r < 2; r++) {
            float* row = r ? rowB : rowA; uint8_t* fl = r ? fb : fa;
            float Y = (float)(L->gy + (j + r) * TS);
            for (int i = 0; i < nn; i++) {
                float X = (float)(L->gx + (ia0 + i) * TS);
                float u0 = L->inv[0] * X + L->inv[1] * Y + L->inv[2];
                float v0 = L->inv[3] * X + L->inv[4] * Y + L->inv[5];
                float* nd = row + (size_t)i * stride;
                fl[i] = (uint8_t)kws_eval_node(L, u0, v0, nd);
                if (L->aligned) { nd[0] = (nd[0] - u0) * tw; nd[1] = (nd[1] - v0) * th; }
#ifdef KWS_STATS
                ((kws*)s)->st_nodes++;
#endif
            }
        }
    }
#ifdef KWS_STATS
    ((kws*)s)->st_tn += __builtin_ia32_rdtsc() - tn0;
#endif
    const int xs0 = L->bx0, xs1 = L->bx1;
    const int xa = L->gx + ia0 * TS, xb = L->gx + ia1 * TS;
    int xm0 = xs0, xm1 = xs1;
    if (L->aligned) {
        xm0 = xa > xs0 ? xa : xs0; xm1 = xb < xs1 ? xb : xs1;
        if (xs0 < xm0) kws_flush_plain(L, out, ow, ya, yb, xs0, xm0 < xs1 ? xm0 : xs1);
        if (xm1 < xs1 && xm1 >= xs0) kws_flush_plain(L, out, ow, ya, yb, xm1, xs1);
        else if (xm1 < xs0) kws_flush_plain(L, out, ow, ya, yb, xs0, xs1);
        if (xm0 >= xm1) return;
    }
    if (!have_nodes) { kws_flush_plain(L, out, ow, ya, yb, xm0, xm1); return; }
    int run0 = -1, run1 = -1;
    for (int i = 0; i < nn - 1; i++) {
        int tx0 = L->gx + (ia0 + i) * TS, tx1 = tx0 + TS;
        int px0 = tx0 > xm0 ? tx0 : xm0, px1 = tx1 < xm1 ? tx1 : xm1;
        if (px0 >= px1) continue;
        int active = fa[i] | fa[i + 1] | fb[i] | fb[i + 1];
        if (!active) { if (run0 < 0) run0 = px0; run1 = px1; continue; }
        if (run0 >= 0) { kws_flush_plain(L, out, ow, ya, yb, run0, run1); run0 = -1; }
#ifdef KWS_STATS
        ((kws*)s)->st_apx += (long)(px1 - px0) * (yb - ya);
#endif
        const float* a0 = rowA + (size_t)i * stride, *a1 = rowA + (size_t)(i + 1) * stride;
        const float* b0 = rowB + (size_t)i * stride, *b1 = rowB + (size_t)(i + 1) * stride;
        int anyk = 0;
        for (int c = 0; c < L->ncol; c++) {
            float mk = a0[3 + 2 * c] + a1[3 + 2 * c] + b0[3 + 2 * c] + b1[3 + 2 * c];
            float pl = a0[2 + 2 * c] + a1[2 + 2 * c] + b0[2 + 2 * c] + b1[2 + 2 * c];
            anyk |= mk > 0.002f && pl > 0.002f;
        }
#ifdef KWS_STATS
        if (anyk) ((kws*)s)->st_why[0] += (long)(px1 - px0) * (yb - ya);
#endif
        if (L->aligned && !anyk) {
            // nearly constant displacement over the tile: one fractional offset, fast bilinear rows
            float dxa = (a0[0] + a1[0] + b0[0] + b1[0]) * 0.25f, dya = (a0[1] + a1[1] + b0[1] + b1[1]) * 0.25f;
            float dev = fabsf(a0[0] - dxa);
            float e;
            e = fabsf(a1[0] - dxa); if (e > dev) dev = e;
            e = fabsf(b0[0] - dxa); if (e > dev) dev = e;
            e = fabsf(b1[0] - dxa); if (e > dev) dev = e;
            e = fabsf(a0[1] - dya); if (e > dev) dev = e;
            e = fabsf(a1[1] - dya); if (e > dev) dev = e;
            e = fabsf(b0[1] - dya); if (e > dev) dev = e;
            e = fabsf(b1[1] - dya); if (e > dev) dev = e;
            if (dev < 1.0f && fabsf(dxa) < 4096.f && fabsf(dya) < 4096.f) {
                int ix = (int)floorf(dxa), iy = (int)floorf(dya);
                uint32_t fxw = (uint32_t)((dxa - (float)ix) * 256.f), fyw = (uint32_t)((dya - (float)iy) * 256.f);
                if (fxw > 255) fxw = 255;
                if (fyw > 255) fyw = 255;
                int sx0 = px0 - L->gx + ix, sx1 = px1 - 1 - L->gx + ix + 1;
                int sy0 = ya - L->gy + iy, sy1 = yb - 1 - L->gy + iy + 1;
                if (sx0 >= 0 && sx1 < t->w && sy0 >= 0 && sy1 < t->h) {
#ifdef KWS_STATS
                    ((kws*)s)->st_ppx += (long)(px1 - px0) * (yb - ya);
#endif
                    for (int y = ya; y < yb; y++) {
                        const uint32_t* r0 = t->px + (size_t)(y - L->gy + iy) * t->w + sx0;
                        kws_bil_row(L, out + (size_t)y * ow + px0, r0, r0 + t->w, px1 - px0, fxw, fyw);
                    }
                    continue;
                }
#ifdef KWS_STATS
                ((kws*)s)->st_why[2] += (long)(px1 - px0) * (yb - ya);
#endif
            }
#ifdef KWS_STATS
            else ((kws*)s)->st_why[1] += (long)(px1 - px0) * (yb - ya);
#endif
        }
        if (L->aligned && !anyk) {
            // varying displacement, no colour ops: 16.16 fixed point stepping along each row
            const int W1 = t->w - 1, H1 = t->h - 1;
            const float istp0 = 1.f / (float)TS;
            for (int y = ya; y < yb; y++) {
                uint32_t* dst = out + (size_t)y * ow;
                float fy = ((float)y + 0.5f - (float)(L->gy + j * TS)) * istp0;
                float lx = a0[0] + (b0[0] - a0[0]) * fy, rx = a1[0] + (b1[0] - a1[0]) * fy;
                float ly = a0[1] + (b0[1] - a0[1]) * fy, ry = a1[1] + (b1[1] - a1[1]) * fy;
                float fx0 = ((float)px0 + 0.5f - (float)tx0) * istp0;
                float dxs = (rx - lx) * istp0, dys = (ry - ly) * istp0;
                int32_t sx = (int32_t)(((float)(px0 - L->gx) + lx + (rx - lx) * fx0) * 65536.f);
                int32_t sy = (int32_t)(((float)(y - L->gy) + ly + (ry - ly) * fx0) * 65536.f);
                int32_t ix = (int32_t)(dxs * 65536.f) + 65536, iy = (int32_t)(dys * 65536.f);
                for (int x = px0; x < px1; x++, sx += ix, sy += iy) {
                    int32_t cx = sx < 0 ? 0 : (sx > (W1 << 16) ? (W1 << 16) : sx);
                    int32_t cy = sy < 0 ? 0 : (sy > (H1 << 16) ? (H1 << 16) : sy);
                    int x0 = cx >> 16, y0 = cy >> 16;
                    uint32_t fxw = (uint32_t)(cx >> 8) & 255, fyw = (uint32_t)(cy >> 8) & 255;
                    int x1 = x0 < W1 ? x0 + 1 : x0, y1 = y0 < H1 ? y0 + 1 : y0;
                    const uint32_t* r0 = t->px + (size_t)y0 * t->w; const uint32_t* r1 = t->px + (size_t)y1 * t->w;
                    uint32_t p = kws_lerp32(kws_lerp32(r0[x0], r0[x1], fxw), kws_lerp32(r1[x0], r1[x1], fxw), fyw);
                    dst[x] = L->simple ? p : kws_blend(L, dst[x], p);
                }
            }
            continue;
        }
        // general: interpolate the node values per pixel
        const float istp = 1.f / (float)TS;
        for (int y = ya; y < yb; y++) {
            uint32_t* dst = out + (size_t)y * ow;
            float fy = ((float)y + 0.5f - (float)(L->gy + j * TS)) * istp;
            float cur[2 + 2 * KWS_MAXFX], step[2 + 2 * KWS_MAXFX];
            float fx0 = ((float)px0 + 0.5f - (float)tx0) * istp;
            for (int c = 0; c < stride; c++) {
                float l = a0[c] + (b0[c] - a0[c]) * fy, r = a1[c] + (b1[c] - a1[c]) * fy;
                step[c] = (r - l) * istp;
                cur[c] = l + (r - l) * fx0;
            }
            for (int x = px0; x < px1; x++) {
                float su, sv;
                if (L->aligned) { su = (float)(x - L->gx) + cur[0]; sv = (float)(y - L->gy) + cur[1]; }
                else {
                    float fxp = (float)x + 0.5f, fyp = (float)y + 0.5f;
                    float u0 = L->inv[0] * fxp + L->inv[1] * fyp + L->inv[2];
                    float v0 = L->inv[3] * fxp + L->inv[4] * fyp + L->inv[5];
                    if (u0 < 0.f || v0 < 0.f || u0 >= 1.f || v0 >= 1.f) goto next_px;
                    su = cur[0] * tw - 0.5f; sv = cur[1] * th - 0.5f;
                }
                {
                    uint32_t px = kws_bil(t, su, sv);
                    if (anyk) px = kws_color_ops(L, px, cur + 2);
                    dst[x] = L->simple ? px : kws_blend(L, dst[x], px);
                }
            next_px:
                for (int c = 0; c < stride; c++) cur[c] += step[c];
            }
        }
    }
    if (run0 >= 0) kws_flush_plain(L, out, ow, ya, yb, run0, run1);
}

static void kws_draw_layer(const kws* s, kws_layer* L, uint32_t* out, int y0, int y1, float* nodes, uint8_t* flags) {
    int ya = L->by0 > y0 ? L->by0 : y0, yb = L->by1 < y1 ? L->by1 : y1;
    if (ya >= yb || L->bx0 >= L->bx1) return;
    const kws_tex* t = L->tex;
    const int ow = s->ow;
    if (L->solid) {
        const int x0 = L->bx0, n = L->bx1 - L->bx0;
        if (L->ka == 256 && !L->additive) {
            uint32_t c = 0xFF000000u | (((255u * (uint32_t)L->kr) >> 8) << 16) | (((255u * (uint32_t)L->kg) >> 8) << 8) | ((255u * (uint32_t)L->kb) >> 8);
            if (L->kr > 256 || L->kg > 256 || L->kb > 256) c = kws_blend(L, 0, 0xFFFFFFFFu);
            for (int y = ya; y < yb; y++) { uint32_t* d = out + (size_t)y * ow + x0; for (int i = 0; i < n; i++) d[i] = c; }
        } else {
            for (int y = ya; y < yb; y++) { uint32_t* d = out + (size_t)y * ow + x0; for (int i = 0; i < n; i++) d[i] = kws_blend(L, d[i], 0xFFFFFFFFu); }
        }
        return;
    }
    if (L->aligned && L->ja0 >= L->ja1) {
        for (int y = ya; y < yb; y++)
            kws_plain_span(L, out + (size_t)y * ow + L->bx0, t->px + (size_t)(y - L->gy) * t->w + (L->bx0 - L->gx), L->bx1 - L->bx0);
        return;
    }
    int y = ya;
    while (y < yb) {
        int j = (y - L->gy) / L->ts;
        if (L->aligned && (j < L->ja0 || j >= L->ja1)) {
            // plain rows up to the next animated tile row
            int ny = j < L->ja0 ? L->gy + L->ja0 * L->ts : yb;
            if (ny > yb) ny = yb;
            for (; y < ny; y++)
                kws_plain_span(L, out + (size_t)y * ow + L->bx0, t->px + (size_t)(y - L->gy) * t->w + (L->bx0 - L->gx), L->bx1 - L->bx0);
            continue;
        }
        int ny = L->gy + (j + 1) * L->ts;
        if (ny > yb) ny = yb;
        kws_draw_tilerow(s, L, out, j, y, ny, nodes, flags);
        y = ny;
    }
}

// particles
static void kws_draw_spr(const kws_psys* P, const kws_spr* sp, uint32_t* out, int ow, int y0, int y1) {
    const kws_tex* t = P->tex;
    int ya = sp->y0 > y0 ? sp->y0 : y0, yb = sp->y1 < y1 ? sp->y1 : y1;
    if (ya >= yb) return;
    float fx1 = sp->fx0 + sp->fw - 1.f, fy1 = sp->fy0 + sp->fh - 1.f;
    for (int y = ya; y < yb; y++) {
        float dy = (float)y + 0.5f - sp->cy;
        uint32_t* dst = out + (size_t)y * ow;
        for (int x = sp->x0; x < sp->x1; x++) {
            float dx = (float)x + 0.5f - sp->cx;
            float u = sp->m00 * dx + sp->m01 * dy + 0.5f, v = sp->m10 * dx + sp->m11 * dy + 0.5f;
            if (u < 0.f || v < 0.f || u >= 1.f || v >= 1.f) continue;
            uint32_t s0;
            if (sp->nearest) {
                int xi = (int)(sp->fx0 + u * sp->fw), yi = (int)(sp->fy0 + v * sp->fh);
                if ((float)xi > fx1) xi = (int)fx1;
                if ((float)yi > fy1) yi = (int)fy1;
                s0 = t->px[(size_t)yi * t->w + xi];
            } else {
                float tx = sp->fx0 + u * sp->fw - 0.5f, ty = sp->fy0 + v * sp->fh - 0.5f;
                tx = kws_clampf(tx, sp->fx0, fx1); ty = kws_clampf(ty, sp->fy0, fy1);
                int x0 = (int)tx, y0i = (int)ty;
                int x1i = (float)x0 + 1.f <= fx1 ? x0 + 1 : x0, y1i = (float)y0i + 1.f <= fy1 ? y0i + 1 : y0i;
                uint32_t fxw = (uint32_t)((tx - (float)x0) * 256.f), fyw = (uint32_t)((ty - (float)y0i) * 256.f);
                const uint32_t* r0 = t->px + (size_t)y0i * t->w; const uint32_t* r1 = t->px + (size_t)y1i * t->w;
                s0 = kws_lerp32(kws_lerp32(r0[x0], r0[x1i], fxw), kws_lerp32(r1[x0], r1[x1i], fxw), fyw);
            }
            uint32_t sa = s0 >> 24;
            if (!sa) continue;
            uint32_t sr = (((s0 >> 16) & 255) * (uint32_t)sp->kr) >> 8, sg = (((s0 >> 8) & 255) * (uint32_t)sp->kg) >> 8, sb = ((s0 & 255) * (uint32_t)sp->kb) >> 8;
            uint32_t d = dst[x], dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
            // refracting sprites multiply their colour by what is behind them
            if (P->refract) { sr = (sr * dr) >> 8; sg = (sg * dg) >> 8; sb = (sb * db) >> 8; }
            if (P->additive) { dr += sr; dg += sg; db += sb; }
            else {
                uint32_t a = (sa * (uint32_t)sp->ka) >> 8;
                uint32_t inv = 256 - a - (a >> 7);
                dr = sr + ((dr * inv) >> 8); dg = sg + ((dg * inv) >> 8); db = sb + ((db * inv) >> 8);
            }
            if (dr > 255) dr = 255;
            if (dg > 255) dg = 255;
            if (db > 255) db = 255;
            dst[x] = 0xFF000000u | (dr << 16) | (dg << 8) | db;
        }
    }
}

static inline float kws_lerprn(float a, float b, float r) { return a + (b - a) * r; }

// closed form particle state at time T (system clock), emits sprites into P->spr
static void kws_psys_frame(kws* s, kws_psys* P, double t) {
    P->nspr = 0;
    if (!P->tex) return;
    float rate = P->rate * P->ov_rate;
    if (rate <= 0.f) return;
    double T = t + (double)P->starttime;
    float lmax = P->life_max * P->ov_life;
    if (lmax <= 0.f) return;
    int cap = P->maxcount < KWS_PCAP ? P->maxcount : KWS_PCAP;
    cap = (int)((float)cap * P->ov_count);
    if (cap < 1) return;
    if (cap > P->cap) cap = P->cap;
    double khi = floor(T * (double)rate);
    double klo = floor((T - (double)lmax) * (double)rate) - 1.0;
    if (klo < 0) klo = 0;
    long nk = (long)(khi - klo) + 1;
    if (nk < 1) return;
    long step = (nk + cap - 1) / cap;
    if (step < 1) step = 1;
    long kstart = ((long)klo / step) * step;
    const float* M = P->m;
    float lin = sqrtf(fabsf(M[0] * M[4] - M[1] * M[3]));
    float sizeref = lin;
    (void)sizeref;
    for (long k = kstart; k <= (long)khi && P->nspr < cap; k += step) {
        uint32_t kk = (uint32_t)k;
        float jit = kws_rnd(P->seed, kk, 1);
        double emit = ((double)k + (double)jit) / (double)rate;
        float life = kws_lerprn(P->life_min, P->life_max, kws_rnd(P->seed, kk, 2)) * P->ov_life;
        double age = T - emit;
        if (age < 0 || life <= 0.f || age >= (double)life) continue;
        float a = (float)age, fl = a / life;
        // spawn
        float px, py, ox = P->origin[0], oy = P->origin[1];
        float r3 = kws_rnd(P->seed, kk, 3), r4 = kws_rnd(P->seed, kk, 4);
        float sx = 0.f, sy = 0.f;
        if (P->shape == 1) {
            sx = (r3 * 2.f - 1.f) * P->dmax[0]; sy = (r4 * 2.f - 1.f) * P->dmax[1];
        } else {
            float ang = r3 * KWS_TWO_PI;
            float rad = kws_lerprn(P->dmin[0], P->dmax[0], sqrtf(r4));
            sx = cosf(ang) * rad * P->dirs[0]; sy = sinf(ang) * rad * P->dirs[1];
        }
        px = ox + sx; py = oy + sy;
        // velocity
        float vx = kws_lerprn(P->vel_min[0], P->vel_max[0], kws_rnd(P->seed, kk, 5));
        float vy = kws_lerprn(P->vel_min[1], P->vel_max[1], kws_rnd(P->seed, kk, 6));
        if (P->smax > 0.f || P->smin > 0.f) {
            float sp = kws_lerprn(P->smin, P->smax, kws_rnd(P->seed, kk, 7));
            float l = sqrtf(sx * sx + sy * sy);
            if (l > 1e-4f) { vx += sx / l * sp; vy += sy / l * sp; }
            else { float an = kws_rnd(P->seed, kk, 8) * KWS_TWO_PI; vx += cosf(an) * sp; vy += sinf(an) * sp; }
        }
        if (P->has_tv) {
            float sp = kws_lerprn(P->tv_smin, P->tv_smax, kws_rnd(P->seed, kk, 9));
            float an = kws_rnd(P->seed, kk, 10) * KWS_TWO_PI;
            vx += cosf(an) * sp; vy += sinf(an) * sp;
        }
        vx *= P->ov_speed; vy *= P->ov_speed;
        if (P->has_move) {
            float d = P->drag, gx = P->gravity[0], gy = P->gravity[1];
            if (d > 1e-4f) {
                float e = 1.f - expf(-d * a);
                px += (vx + gx / d) * e / d - gx * a / d;
                py += (vy + gy / d) * e / d - gy * a / d;
            } else {
                px += vx * a + 0.5f * gx * a * a; py += vy * a + 0.5f * gy * a * a;
            }
        }
        if (P->has_op) {
            float fq = kws_lerprn(P->op_fmin, P->op_fmax, kws_rnd(P->seed, kk, 11));
            float ph = kws_lerprn(P->op_pmin, P->op_pmax, kws_rnd(P->seed, kk, 12));
            float sc = kws_lerprn(P->op_smin, P->op_smax, kws_rnd(P->seed, kk, 13));
            float w = sinf(fq * a + ph) * sc * 0.02f;
            px += w * P->op_mask[0]; py += w * P->op_mask[1];
        }
        if (P->has_tu) {
            float sp = kws_lerprn(P->tu_smin, P->tu_smax, kws_rnd(P->seed, kk, 14));
            float ph = kws_rnd(P->seed, kk, 15) * KWS_TWO_PI;
            float w = P->tu_ts * 0.3f + 0.5f;
            float A = sp * 0.6f;
            px += A * sinf(w * a + ph) * P->tu_mask[0];
            py += A * cosf(w * 0.77f * a + ph * 1.3f) * P->tu_mask[1];
        }
        // size / alpha / colour
        float sz = kws_lerprn(P->size_min, P->size_max, powf(kws_rnd(P->seed, kk, 16), P->size_exp)) * P->ov_size;
        float al = kws_lerprn(P->al_min, P->al_max, kws_rnd(P->seed, kk, 17)) * P->ov_alpha;
        float cr = 1.f, cg = 1.f, cb = 1.f;
        if (P->has_col) {
            float rc = kws_rnd(P->seed, kk, 18);
            cr = kws_lerprn(P->col_min[0], P->col_max[0], rc); cg = kws_lerprn(P->col_min[1], P->col_max[1], rc); cb = kws_lerprn(P->col_min[2], P->col_max[2], rc);
        }
        cr *= P->ov_col[0]; cg *= P->ov_col[1]; cb *= P->ov_col[2];
        if (P->has_fade) {
            float fi = P->fade_in, fo = P->fade_out;
            if (fi > 0.f && fl < fi) al *= fl / fi;
            if (fo > 0.f && fl > 1.f - fo) al *= (1.f - fl) / fo;
        }
        if (P->has_sc) {
            float w = kws_smooth(P->sc_s, P->sc_e, fl);
            sz *= kws_mixf(P->sc_v0, P->sc_v1, w);
        }
        if (P->has_ac) {
            float w = kws_smooth(P->ac_s, P->ac_e, fl);
            al *= kws_mixf(P->ac_v0, P->ac_v1, w);
        }
        if (P->has_oa) {
            float fq = kws_lerprn(P->oa_fmin, P->oa_fmax, kws_rnd(P->seed, kk, 19));
            float ph = kws_rnd(P->seed, kk, 20) * KWS_TWO_PI;
            float w = sinf(fq * a + ph) * 0.5f + 0.5f;
            al *= kws_mixf(P->oa_smin, P->oa_smax, w);
        }
        float rot = 0.f;
        if (P->has_rot) rot = kws_lerprn(P->rot_min, P->rot_max, kws_rnd(P->seed, kk, 21));
        if (P->has_av) rot += kws_lerprn(P->av_min, P->av_max, kws_rnd(P->seed, kk, 22)) * a;
        if (sz <= 0.01f || al <= 0.002f) continue;
        // to output pixels
        float cx = M[0] * px + M[1] * py + M[2], cy = M[3] * px + M[4] * py + M[5];
        float c = cosf(rot), sn = sinf(rot);
        float axx = (M[0] * c + M[1] * sn) * sz, axy = (M[3] * c + M[4] * sn) * sz;
        float ayx = (M[0] * -sn + M[1] * c) * sz, ayy = (M[3] * -sn + M[4] * c) * sz;
        float det = axx * ayy - ayx * axy;
        if (fabsf(det) < 1e-6f) continue;
        kws_spr* sp = &P->spr[P->nspr];
        int nf = P->tex->nfr;
        int fi = 0;
        if (nf > 1) {
            if (P->seq) fi = (int)(fl * P->seqmul * (float)nf) % nf;
            else fi = (int)(kws_rnd(P->seed, kk, 23) * (float)nf) % nf;
        }
        if (nf > 0) {
            sp->fx0 = P->tex->fr[fi * 4]; sp->fy0 = P->tex->fr[fi * 4 + 1];
            sp->fw = P->tex->fr[fi * 4 + 2]; sp->fh = P->tex->fr[fi * 4 + 3];
        } else { sp->fx0 = 0; sp->fy0 = 0; sp->fw = (float)P->tex->w; sp->fh = (float)P->tex->h; }
        // only the part of the quad that holds visible texels needs visiting
        const float* bb = P->tex->fbb + (nf > 0 ? fi : 0) * 4;
        float lxa = bb[0] - 0.5f, lxb = bb[2] - 0.5f, lya = 0.5f - bb[3], lyb = 0.5f - bb[1];
        float bx0 = 1e30f, bx1 = -1e30f, by0 = 1e30f, by1 = -1e30f;
        for (int q = 0; q < 4; q++) {
            float lx = (q & 1) ? lxb : lxa, ly = (q & 2) ? lyb : lya;
            float qx = cx + axx * lx + ayx * ly, qy = cy + axy * lx + ayy * ly;
            if (qx < bx0) bx0 = qx;
            if (qx > bx1) bx1 = qx;
            if (qy < by0) by0 = qy;
            if (qy > by1) by1 = qy;
        }
        sp->x0 = kws_clampi((int)floorf(bx0), 0, s->ow); sp->x1 = kws_clampi((int)ceilf(bx1) + 1, 0, s->ow);
        sp->y0 = kws_clampi((int)floorf(by0), 0, s->oh); sp->y1 = kws_clampi((int)ceilf(by1) + 1, 0, s->oh);
        if (sp->x0 >= sp->x1 || sp->y0 >= sp->y1) continue;
        float id = 1.f / det;
        // delta = A * (lx, ly): (lx, ly) = A^-1 delta; v = 0.5 - ly
        float ilx0 = ayy * id, ilx1 = -ayx * id, ily0 = -axy * id, ily1 = axx * id;
        sp->cx = cx; sp->cy = cy;
        sp->m00 = ilx0; sp->m01 = ilx1; sp->m10 = -ily0; sp->m11 = -ily1;
        {
            float scr = sqrtf(fabsf(det));                 // sprite edge in pixels
            sp->nearest = (scr < 12.f) || (scr > 0.8f * sp->fw && scr < 1.3f * sp->fw && fabsf(rot) < 0.01f);
            sp->rk = kws_rnd(P->seed, kk, 30);
        }
        sp->kr = (int)(kws_clampf(cr, 0.f, 4.f) * al * 256.f); sp->kg = (int)(kws_clampf(cg, 0.f, 4.f) * al * 256.f);
        sp->kb = (int)(kws_clampf(cb, 0.f, 4.f) * al * 256.f);
        sp->ka = (int)(kws_clampf(al, 0.f, 1.f) * 256.f);
        P->nspr++;
    }
    // pixel budget: drop a stable random share when the sprites would cover too much
    double area = 0;
    for (int i = 0; i < P->nspr; i++) area += (double)(P->spr[i].x1 - P->spr[i].x0) * (P->spr[i].y1 - P->spr[i].y0);
    double budget = 0.20 * (double)s->ow * (double)s->oh;
    if (area > budget) {
        float keep = (float)(budget / area);
        int n = 0;
        for (int i = 0; i < P->nspr; i++) if (P->spr[i].rk < keep) P->spr[n++] = P->spr[i];
        P->nspr = n;
    }
}

// scene building
static const kwj* kws_pass0(const kwj* mat) { return kwj_at(kwj_get(mat, "passes"), 0); }

static void kws_item_add(kws* s, int kind, void* p) {
    if (s->nitems == s->capitems) {
        int nc = s->capitems ? s->capitems * 2 : 32;
        kws_item* n = (kws_item*)realloc(s->items, (size_t)nc * sizeof(kws_item));
        if (!n) return;
        s->items = n; s->capitems = nc;
    }
    s->items[s->nitems].kind = kind; s->items[s->nitems].p = p; s->nitems++;
}

// constant lookup: pass override first, then the effect material's own values
typedef struct { const kwj* ov; const kwj* mat; const kwj* props; } kws_pv;
static const kwj* kws_pvget(const kws_pv* p, const char* a, const char* b) {
    const kwj* n = kwj_get(p->ov, a);
    if (!n && b) n = kwj_get(p->ov, b);
    if (!n) n = kwj_get(p->mat, a);
    if (!n && b) n = kwj_get(p->mat, b);
    return n;
}
static float kws_pvf(const kws_pv* p, const char* a, const char* b, float def) {
    const kwj* n = kws_pvget(p, a, b);
    return n ? (float)kwj_rnum(n, p->props, def) : def;
}
static void kws_pvv(const kws_pv* p, const char* a, const char* b, float* out, int cnt, const float* def) {
    const kwj* n = kws_pvget(p, a, b);
    if (n) kwj_rvec(n, p->props, out, cnt, def); else for (int i = 0; i < cnt; i++) out[i] = def[i];
}

// coarse activity bitmap from a mask: a cell is active when any texel passes. mode 0: red above
// thr (0..1); mode 1: flow vector (r,g around 0.498, doubled) longer than thr on either axis
static void kws_act_and(uint8_t* bm, const kws_tex* t, int mode, float thr) {
    if (!t) return;
    uint8_t tmp[KWS_ACT * KWS_ACT];
    memset(tmp, 0, sizeof tmp);
    int ti = (int)(thr * 255.f);
    if (ti < 1) ti = 1;
    int tf = (int)(thr * 127.5f);
    if (tf < 1) tf = 1;
    for (int y = 0; y < t->h; y++) {
        int cy = y * KWS_ACT / t->h;
        const uint32_t* r = t->px + (size_t)y * t->w;
        for (int x = 0; x < t->w; x++) {
            int rr = (r[x] >> 16) & 255, gg = (r[x] >> 8) & 255;
            int on;
            if (mode == 0) on = rr >= ti;
            else on = abs(rr - 127) >= tf || abs(gg - 127) >= tf;
            if (on) tmp[cy * KWS_ACT + x * KWS_ACT / t->w] = 1;
        }
    }
    for (int i = 0; i < KWS_ACT * KWS_ACT; i++) bm[i] &= tmp[i];
}

static const kwj* kws_ov_tex(const kwj* pass, int idx, const kwj* props) {
    (void)props;
    const kwj* n = kwj_at(kwj_get(pass, "textures"), idx);
    return (n && n->type == KWJ_STR) ? n : NULL;
}

static kws_tex* kws_fx_tex(kws* s, const kwj* ovpass, const kwj* matpass, int idx, const char* def, int* provided, int cap) {
    const kwj* n = kws_ov_tex(ovpass, idx, s->props);
    if (provided) *provided = n != NULL;
    const char* name = n ? n->str : NULL;
    if (!name) { const kwj* m = kws_ov_tex(matpass, idx, s->props); if (m) name = m->str; }
    if (!name) name = def;
    if (!name) return NULL;
    return kws_get_mask(s, name, cap);
}

static int kws_combo(const kwj* ovpass, const kwj* matpass, const char* name, int def) {
    const kwj* c = kwj_get(kwj_get(ovpass, "combos"), name);
    if (!c) c = kwj_get(kwj_get(matpass, "combos"), name);
    return c ? (int)kwj_num(c, def) : def;
}

// blend in straight float space for the baked colour effects
static void kws_blend_rgb(int mode, const float* A, const float* B, float m, float* o) {
    for (int i = 0; i < 3; i++) {
        float a = A[i], b = B[i], r;
        switch (mode) {
        case 30: r = (A[0] > A[1] ? (A[0] > A[2] ? A[0] : A[2]) : (A[1] > A[2] ? A[1] : A[2])) * b; break;
        case 2: r = a * b; break;
        case 7: r = 1.f - (1.f - a) * (1.f - b); break;
        case 9: r = a + b > 1.f ? 1.f : a + b; break;
        case 31: o[i] = a + b * m; continue;
        case 32: r = a + a * b; break;
        case 18: r = fabsf(a - b); break;
        case 6: r = a > b ? a : b; break;
        case 1: r = a < b ? a : b; break;
        default: r = b; break;
        }
        o[i] = a + (r - a) * m;
    }
}

// bake a tint effect into the layer texture
static void kws_bake_tint(kws_tex* t, const kws_tex* mask, int mode, const float* col, float alpha) {
    for (int y = 0; y < t->h; y++) {
        for (int x = 0; x < t->w; x++) {
            uint32_t p = t->px[(size_t)y * t->w + x];
            float a = (float)(p >> 24) / 255.f;
            if (a <= 0.f) continue;
            float m = alpha;
            if (mask) { float r, d; kws_msamp(mask, ((float)x + 0.5f) / (float)t->w, ((float)y + 0.5f) / (float)t->h, 0, &r, &d, &d); m = r; }
            if (m <= 0.f) continue;
            float A[3] = {(float)((p >> 16) & 255) / 255.f / a, (float)((p >> 8) & 255) / 255.f / a, (float)(p & 255) / 255.f / a}, o[3];
            kws_blend_rgb(mode, A, col, m, o);
            uint32_t r = (uint32_t)(kws_clampf(o[0], 0.f, 1.f) * a * 255.f + 0.5f), g = (uint32_t)(kws_clampf(o[1], 0.f, 1.f) * a * 255.f + 0.5f), b = (uint32_t)(kws_clampf(o[2], 0.f, 1.f) * a * 255.f + 0.5f);
            t->px[(size_t)y * t->w + x] = (p & 0xFF000000u) | (r << 16) | (g << 8) | b;
        }
    }
}

static void kws_bake_opacity(kws_tex* t, const kws_tex* mask, float alpha) {
    for (int y = 0; y < t->h; y++) {
        for (int x = 0; x < t->w; x++) {
            uint32_t p = t->px[(size_t)y * t->w + x];
            if (!p) continue;
            float m = alpha;
            if (mask) { float r, d; kws_msamp(mask, ((float)x + 0.5f) / (float)t->w, ((float)y + 0.5f) / (float)t->h, 0, &r, &d, &d); m = r * alpha; }
            if (m >= 0.999f) continue;
            uint32_t k = (uint32_t)(kws_clampf(m, 0.f, 1.f) * 256.f);
            uint32_t a = ((p >> 24) * k) >> 8, r = (((p >> 16) & 255) * k) >> 8, g = (((p >> 8) & 255) * k) >> 8, b = ((p & 255) * k) >> 8;
            t->px[(size_t)y * t->w + x] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    }
}

// build the effects of one layer; texture t is already at its final size
static void kws_build_fx(kws* s, kws_layer* L, const kwj* o, kws_tex* t, const char* lname) {
    const kwj* effs = kwj_get(o, "effects");
    int n = kwj_len(effs);
    for (int i = 0; i < n; i++) {
        const kwj* e = kwj_at(effs, i);
        if (!kwj_rbool(kwj_get(e, "visible"), s->props, 1)) continue;
        const char* file = kwj_cstr(kwj_get(e, "file"));
        if (!file) continue;
        char nm[96];
        int ws = 0;
        {   // effects/<name>/effect.json or effects/workshop/<id>/<name>/effect.json
            const char* p = strchr(file, '/');
            if (p && strncmp(p + 1, "workshop/", 9) == 0) {
                ws = 1;
                const char* q = strchr(p + 10, '/');
                if (q) { q++; const char* r = strchr(q, '/'); size_t l = r ? (size_t)(r - q) : strlen(q); if (l > 80) l = 80; snprintf(nm, sizeof nm, "ws:%.*s", (int)l, q); }
                else snprintf(nm, sizeof nm, "ws:?");
            } else if (p) {
                const char* r = strchr(p + 1, '/');
                size_t l = r ? (size_t)(r - (p + 1)) : strlen(p + 1);
                if (l > 90) l = 90;
                snprintf(nm, sizeof nm, "%.*s", (int)l, p + 1);
            } else snprintf(nm, sizeof nm, "%.90s", file);
        }
        int type = 0;
        if (!ws) {
            if (!strcmp(nm, "shake")) type = KWS_FX_SHAKE;
            else if (!strcmp(nm, "waterwaves")) type = KWS_FX_WAVES;
            else if (!strcmp(nm, "pulse")) type = KWS_FX_PULSE;
            else if (!strcmp(nm, "foliagesway")) type = KWS_FX_FOLIAGE;
            else if (!strcmp(nm, "waterripple")) type = KWS_FX_RIPPLE;
        }
        int is_tint = !ws && !strcmp(nm, "tint"), is_opa = !ws && !strcmp(nm, "opacity");
        if (!type && !is_tint && !is_opa) { kws_skip(s, "fx %s", nm); continue; }
        // effect material (defaults)
        kwj_doc ej, mj;
        memset(&ej, 0, sizeof ej); memset(&mj, 0, sizeof mj);
        const kwj* matpass = NULL;
        const kwj* ep = NULL;
        if (kws_json_file(s, file, &ej) == 0) {
            ep = kwj_at(kwj_get(ej.root, "passes"), 0);
            const char* mp = kwj_cstr(kwj_get(ep, "material"));
            if (mp && kws_json_file(s, mp, &mj) == 0) matpass = kws_pass0(mj.root);
            if (kwj_len(kwj_get(ej.root, "passes")) > 1) kws_skip(s, "fx %s multipass", nm);
        }
        const kwj* ovp = kwj_at(kwj_get(e, "passes"), 0);
        kws_pv pv = { kwj_get(ovp, "constantshadervalues"), kwj_get(matpass, "constantshadervalues"), s->props };
        int provided = 0;
        if (is_tint || is_opa) {
            kws_tex* mk = kws_fx_tex(s, ovp, matpass, 1, NULL, &provided, KWS_MASKCAP * 2);
            if (is_tint) {
                float col[3], def[3] = {1, 0, 0};
                kws_pvv(&pv, "color", "ui_editor_properties_color", col, 3, def);
                float al = kws_pvf(&pv, "alpha", "ui_editor_properties_alpha", 1.f);
                int mode = kws_combo(ovp, matpass, "BLENDMODE", 30);
                kws_bake_tint(t, provided ? mk : NULL, mode, col, al);
            } else {
                float al = kws_pvf(&pv, "alpha", "ui_editor_properties_alpha", 1.f);
                kws_bake_opacity(t, provided ? mk : NULL, al);
            }
            kwj_free(&ej); kwj_free(&mj);
            continue;
        }
        if (L->nfx >= KWS_MAXFX) { kws_skip(s, "fx limit"); kwj_free(&ej); kwj_free(&mj); continue; }
        kws_fx* f = &L->fx[L->nfx];
        memset(f, 0, sizeof *f);
        f->type = type;
        f->cidx = -1;
        int ok = 1;
        float d2[2];
        memset(f->act, 1, sizeof f->act);
        switch (type) {
        case KWS_FX_SHAKE: {
            f->p[0] = kws_pvf(&pv, "speed", NULL, 1.f);
            f->p[1] = kws_pvf(&pv, "strength", NULL, 0.1f);
            const float dfr[2] = {1, 1}, dbd[2] = {0, 1};
            kws_pvv(&pv, "friction", NULL, d2, 2, dfr); f->p[2] = d2[0]; f->p[3] = d2[1];
            kws_pvv(&pv, "bounds", NULL, d2, 2, dbd);
            f->p[4] = d2[0]; f->p[5] = d2[1] != d2[0] ? 1.f / (d2[1] - d2[0]) : 1e6f;
            f->ip[0] = kws_combo(ovp, matpass, "NOISE", 0);
            f->ip[1] = kws_combo(ovp, matpass, "DIRECTION", 0);
            f->m[0] = kws_fx_tex(s, ovp, matpass, 1, "util/noflow", NULL, KWS_MASKCAP);
            f->m[1] = kws_fx_tex(s, ovp, matpass, 2, "util/white", NULL, KWS_MASKCAP);
            int hasmask = 0;
            kws_tex* mk = kws_fx_tex(s, ovp, matpass, 3, "util/white", &hasmask, KWS_MASKCAP);
            if (kws_combo(ovp, matpass, "MASK", hasmask) && mk) f->m[2] = mk;
            if (!f->m[0] || !f->m[1]) ok = 0;
            if (ok) {
                f->has_act = 1;
                float thr = 0.5f / (f->p[1] * f->p[1] * (float)(t->w > t->h ? t->w : t->h));
                if (thr < 0.004f) thr = 0.004f;
                kws_act_and(f->act, f->m[0], 1, thr);
                if (f->m[2]) kws_act_and(f->act, f->m[2], 0, 0.03f);
            }
            break;
        }
        case KWS_FX_WAVES: {
            f->p[0] = kws_pvf(&pv, "speed", NULL, 5.f);
            f->p[1] = kws_pvf(&pv, "scale", NULL, 200.f);
            f->p[2] = kws_pvf(&pv, "strength", NULL, 0.1f);
            f->p[3] = kws_pvf(&pv, "perspective", NULL, 0.f);
            float dir = kws_pvf(&pv, "direction", NULL, 0.f);
            f->p[5] = -sinf(dir); f->p[6] = cosf(dir);
            f->m[0] = kws_fx_tex(s, ovp, matpass, 1, "util/white", NULL, KWS_MASKCAP);
            if (!f->m[0]) ok = 0;
            else {
                f->has_act = 1;
                float thr = 0.5f / (f->p[2] * f->p[2] * (float)(t->w > t->h ? t->w : t->h));
                kws_act_and(f->act, f->m[0], 0, thr < 0.02f ? 0.02f : thr);
            }
            break;
        }
        case KWS_FX_PULSE: {
            f->p[0] = kws_pvf(&pv, "speed", NULL, 3.f);
            f->p[1] = kws_pvf(&pv, "phase", NULL, 0.f);
            f->p[2] = kws_pvf(&pv, "amount", NULL, 1.f);
            const float dbd[2] = {0, 1};
            kws_pvv(&pv, "bounds", NULL, d2, 2, dbd); f->p[3] = d2[0]; f->p[4] = d2[1];
            f->p[5] = kws_pvf(&pv, "noisespeed", NULL, 0.1f);
            f->p[6] = kws_pvf(&pv, "noiseamount", NULL, 0.f);
            f->p[7] = kws_pvf(&pv, "power", NULL, 1.f);
            const float w3[3] = {1, 1, 1};
            kws_pvv(&pv, "tintlow", NULL, f->p + 8, 3, w3);
            kws_pvv(&pv, "tinthigh", NULL, f->p + 11, 3, w3);
            f->ip[2] = kws_combo(ovp, matpass, "BLENDMODE", 9);
            if (kws_combo(ovp, matpass, "PULSEALPHA", 0)) kws_skip(s, "pulse alpha");
            if (kws_combo(ovp, matpass, "AUDIOPROCESSING", 0)) kws_skip(s, "audio fx");
            f->m[0] = kws_fx_tex(s, ovp, matpass, 1, "util/noise", NULL, 512);
            int hasmask = 0;
            kws_tex* mk = kws_fx_tex(s, ovp, matpass, 2, "util/white", &hasmask, KWS_MASKCAP);
            if (kws_combo(ovp, matpass, "MASK", hasmask) && mk) f->m[1] = mk;
            if (f->p[6] != 0.f && !f->m[0]) f->p[6] = 0.f;
            if (f->m[1]) { f->has_act = 1; kws_act_and(f->act, f->m[1], 0, 0.02f); }
            f->cidx = L->ncol;
            break;
        }
        case KWS_FX_FOLIAGE: {
            if (kws_combo(ovp, matpass, "MODE", 0) != 0) { kws_skip(s, "foliagesway vertex"); ok = 0; break; }
            f->p[0] = kws_pvf(&pv, "speeduv", "speed", 5.f);
            f->p[1] = kws_pvf(&pv, "power", NULL, 1.f);
            f->p[2] = kws_pvf(&pv, "phase", NULL, 0.5f);
            float strength = kws_pvf(&pv, "strength", NULL, 0.4f);
            float ratio = kws_pvf(&pv, "ratio", NULL, 0.3f);
            f->p[4] = kws_pvf(&pv, "scale", NULL, 0.05f);
            float dir = kws_pvf(&pv, "scrolldirection", NULL, 0.f);
            f->p[5] = cosf(dir); f->p[6] = sinf(dir);
            f->p[7] = strength * strength * 0.005f;
            float aspect = (t->oh > 0 ? (float)t->ow / (float)t->oh : 1.f) * ratio;
            f->p[3] = aspect < 1e-3f ? 1e-3f : aspect;
            int hasmask = 0;
            kws_tex* mk = kws_fx_tex(s, ovp, matpass, 1, "util/white", &hasmask, KWS_MASKCAP);
            if (kws_combo(ovp, matpass, "MASK", hasmask) && mk) f->m[0] = mk;
            f->m[1] = kws_fx_tex(s, ovp, matpass, 2, "util/noise", NULL, 512);
            if (!f->m[1]) ok = 0;
            if (ok && f->m[0]) {
                float tn = f->p[3] > 1.f ? f->p[3] : 1.f / f->p[3];
                float thr = 0.5f / (f->p[7] * 4.f * tn * (float)(t->w > t->h ? t->w : t->h));
                f->has_act = 1; kws_act_and(f->act, f->m[0], 0, thr < 0.02f ? 0.02f : thr);
            }
            break;
        }
        case KWS_FX_RIPPLE: {
            f->p[0] = kws_pvf(&pv, "strength", "ui_editor_properties_ripple_strength", 0.1f);
            f->p[1] = kws_pvf(&pv, "animationspeed", "ui_editor_properties_animation_speed", 0.15f);
            f->p[2] = kws_pvf(&pv, "scale", "ui_editor_properties_ripple_scale", 1.f);
            f->p[3] = kws_pvf(&pv, "scrollspeed", "ui_editor_properties_scroll_speed", 0.f);
            float dir = kws_pvf(&pv, "scrolldirection", "ui_editor_properties_scroll_direction", 0.f);
            float ratio = kws_pvf(&pv, "ratio", "ui_editor_properties_ratio", 1.f);
            float adj = t->oh > 0 ? (float)t->ow / (float)t->oh : 1.f;
            f->p[4] = adj; f->p[5] = ratio;
            // scroll = rotate((0,-1), dir) * speed^2 * t
            f->p[7] = sinf(dir); f->p[8] = -cosf(dir);
            f->m[0] = kws_fx_tex(s, ovp, matpass, 1, "util/white", NULL, KWS_MASKCAP);
            f->m[2] = kws_fx_tex(s, ovp, matpass, 2, NULL, NULL, 512);
            if (!f->m[0] || !f->m[2]) ok = 0;
            else {
                f->has_act = 1;
                float thr = 0.5f / (f->p[0] * f->p[0] * (float)(t->w > t->h ? t->w : t->h));
                kws_act_and(f->act, f->m[0], 0, thr < 0.02f ? 0.02f : thr);
            }
            break;
        }
        default: ok = 0; break;
        }
        kwj_free(&ej); kwj_free(&mj);
        if (!ok) { kws_skip(s, "fx %s (missing data)", nm); continue; }
        if (f->has_act) {
            // bbox of the active cells
            int x0 = KWS_ACT, y0 = KWS_ACT, x1 = -1, y1 = -1;
            for (int y = 0; y < KWS_ACT; y++)
                for (int x = 0; x < KWS_ACT; x++)
                    if (f->act[y * KWS_ACT + x]) { if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
            if (x1 < 0) continue;            // never visible: drop the effect
            f->bb[0] = x0; f->bb[1] = y0; f->bb[2] = x1; f->bb[3] = y1;
        } else { f->bb[0] = 0; f->bb[1] = 0; f->bb[2] = KWS_ACT - 1; f->bb[3] = KWS_ACT - 1; }
        if (type == KWS_FX_PULSE) L->ncol++;
        L->nfx++;
    }
    (void)lname;
}

// pick the pixel size a layer texture should have and whether it maps 1:1
static int kws_layer_geometry(kws* s, kws_layer* L, int iw, int ih, int* tw, int* th) {
    float sw = hypotf(L->fwd[0], L->fwd[3]), sh = hypotf(L->fwd[1], L->fwd[4]);
    int axis = fabsf(L->fwd[1]) < 1e-3f && fabsf(L->fwd[3]) < 1e-3f && L->fwd[0] > 0.f && L->fwd[4] > 0.f;
    float area = sw * sh, oarea = (float)s->ow * (float)s->oh;
    int w = (int)(sw + 0.5f), h = (int)(sh + 0.5f);
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (axis) {
        if (w <= iw && h <= ih) { *tw = w; *th = h; return 1; }          // downscale to screen size
        if (area >= 0.25f * oarea && (float)w * (float)h <= 4.f * oarea) { *tw = w; *th = h; return 1; }   // big layer: store at screen size
        *tw = iw; *th = ih;                                                // small upscaled layer stays native
        return 0;
    }
    // rotated or mirrored: never larger than the source, never larger than the screen size
    *tw = w < iw ? w : iw; *th = h < ih ? h : ih;
    if (*tw < 1) *tw = 1;
    if (*th < 1) *th = 1;
    return 0;
}

// world transform of object index i (local -> scene), parent chain
typedef struct { int id, parent; float m[6]; int has; int vis; const kwj* o; } kws_obj;

static int kws_obj_world(kws_obj* objs, int n, int i, float* m, int depth) {
    if (depth > 16) return -1;
    memcpy(m, objs[i].m, sizeof objs[i].m);
    if (objs[i].parent >= 0) {
        int pj = -1;
        for (int k = 0; k < n; k++) if (objs[k].id == objs[i].parent) { pj = k; break; }
        if (pj >= 0 && pj != i) {
            float pm[6];
            if (kws_obj_world(objs, n, pj, pm, depth + 1) < 0) return -1;
            kws_mmul(m, pm, m);
        }
    }
    return 0;
}

static int kws_obj_visible(kws_obj* objs, int n, int i, int depth) {
    if (depth > 16) return 1;
    if (!objs[i].vis) return 0;
    if (objs[i].parent >= 0) {
        for (int k = 0; k < n; k++) if (objs[k].id == objs[i].parent && k != i) return kws_obj_visible(objs, n, k, depth + 1);
    }
    return 1;
}

static void kws_free_layer(kws_layer* L) { free(L); }

static int kws_add_image(kws* s, const kwj* o, kws_obj* objs, int nobj, int oi, const char* name) {
    const char* mpath = kwj_cstr(kwj_get(o, "image"));
    kwj_doc md, td;
    memset(&md, 0, sizeof md); memset(&td, 0, sizeof td);
    if (!mpath || kws_json_file(s, mpath, &md) < 0) { kws_skip(s, "model %s", name); return -1; }
    const char* matpath = kwj_cstr(kwj_get(md.root, "material"));
    if (!matpath || kws_json_file(s, matpath, &td) < 0) { kws_skip(s, "material %s", name); kwj_free(&md); return -1; }
    const kwj* pass = kws_pass0(td.root);
    const char* shader = kwj_cstr(kwj_get(pass, "shader"));
    int ret = -1;
    if (kwj_get(md.root, "puppet")) { kws_skip(s, "puppet layer"); goto done; }
    const int flat = shader && strcmp(shader, "flat") == 0;       // solid colour layer
    if (!shader || (strncmp(shader, "genericimage", 12) != 0 && !flat)) {
        kws_skip(s, "layer shader %s", shader ? shader : "?");
        goto done;
    }
    {
        const kwj* inst = kwj_get(o, "instance");
        const char* tname = kwj_cstr(kwj_at(kwj_get(inst, "textures"), 0));
        if (!tname) tname = kwj_cstr(kwj_at(kwj_get(pass, "textures"), 0));
        kws_img im;
        memset(&im, 0, sizeof im);
        if (flat) {
            im.px = (uint32_t*)malloc(4);
            if (!im.px) goto done;
            im.px[0] = 0xFFFFFFFFu; im.w = im.h = 1;
        } else {
            if (!tname || strncmp(tname, "_rt_", 4) == 0) { kws_skip(s, "layer texture %s", tname ? tname : "none"); goto done; }
            if (kws_load_img(s, tname, 0, &im) < 0) { kws_skip(s, "texture %.60s", tname); goto done; }
        }
        // sprite sheet layers show their first frame
        if (im.nfr > 0) {
            uint32_t* c = kws_crop(im.px, im.w, im.h, (int)im.fr[0], (int)im.fr[1], (int)im.fr[2], (int)im.fr[3]);
            if (c) {
                int cw = (int)im.fr[2], ch = (int)im.fr[3];
                if ((int)im.fr[0] + cw > im.w) cw = im.w - (int)im.fr[0];
                if ((int)im.fr[1] + ch > im.h) ch = im.h - (int)im.fr[1];
                free(im.px); im.px = c; im.w = cw; im.h = ch;
            }
            free(im.fr); free(im.frt); im.fr = NULL; im.frt = NULL; im.nfr = 0;
        }
        kws_layer* L = (kws_layer*)calloc(1, sizeof *L);
        if (!L) { free(im.px); goto done; }
        // size and transform
        float size[2] = {(float)im.w, (float)im.h}, dsz[2] = {size[0], size[1]};
        if (kwj_get(md.root, "width") && kwj_get(md.root, "height")) { dsz[0] = (float)kwj_num(kwj_get(md.root, "width"), size[0]); dsz[1] = (float)kwj_num(kwj_get(md.root, "height"), size[1]); }
        if (kwj_get(md.root, "fullscreen") && kwj_bool(kwj_get(md.root, "fullscreen"), 0)) { dsz[0] = s->sw; dsz[1] = s->sh; }
        kwj_rvec(kwj_get(o, "size"), s->props, size, 2, dsz);
        if (size[0] < 1.f || size[1] < 1.f) { size[0] = dsz[0]; size[1] = dsz[1]; }
        float wm[6];
        if (kws_obj_world(objs, nobj, oi, wm, 0) < 0) { free(L); free(im.px); goto done; }
        float lq[6] = { size[0], 0, -size[0] * 0.5f, 0, -size[1], size[1] * 0.5f };     // uv -> local (y up)
        float f1[6];
        kws_mmul(f1, wm, lq);
        kws_mmul(L->fwd, s->fwd, f1);
        if (kws_minv(L->inv, L->fwd) < 0) { free(L); free(im.px); goto done; }
        int tw, th;
        if (flat) {
            // one white texel: the layer is a fill, axis aligned ones are painted as a rectangle
            L->aligned = 0; tw = th = 1;
            L->solid = fabsf(L->fwd[1]) < 1e-3f && fabsf(L->fwd[3]) < 1e-3f && L->fwd[0] > 0.f && L->fwd[4] > 0.f;
        } else L->aligned = kws_layer_geometry(s, L, im.w, im.h, &tw, &th);
        uint32_t* px = im.px;
        int iw = im.w, ih = im.h;
        if (tw != iw || th != ih) {
            uint32_t* r = kws_resize(px, iw, ih, tw, th);
            if (!r) { free(L); free(px); goto done; }
            free(px); px = r;
        } else { tw = iw; th = ih; }
        kws_tex* tex = kws_tex_new(s, px, tw, th, iw, ih);
        if (!tex) { free(L); goto done; }
        L->tex = tex;
        // appearance
        float col[3], dcol[3] = {1, 1, 1};
        kwj_rvec(kwj_get(o, "color"), s->props, col, 3, dcol);
        float br = (float)kwj_rnum(kwj_get(o, "brightness"), s->props, 1.0);
        float al = (float)kwj_rnum(kwj_get(o, "alpha"), s->props, 1.0);
        if (flat) {
            const kwj* cv = kwj_get(pass, "constantshadervalues");
            float mc[3], dm[3] = {1, 1, 1};
            kwj_rvec(kwj_get(cv, "color"), s->props, mc, 3, dm);
            col[0] *= mc[0]; col[1] *= mc[1]; col[2] *= mc[2];
            al *= (float)kwj_rnum(kwj_get(cv, "alpha"), s->props, 1.0);
        }
        al = kws_clampf(al, 0.f, 1.f);
        L->ka = (int)(al * 256.f + 0.5f);
        L->kr = (int)(kws_clampf(col[0] * br, 0.f, 4.f) * al * 256.f + 0.5f);
        L->kg = (int)(kws_clampf(col[1] * br, 0.f, 4.f) * al * 256.f + 0.5f);
        L->kb = (int)(kws_clampf(col[2] * br, 0.f, 4.f) * al * 256.f + 0.5f);
        L->simple = 0;
        const char* bl = kwj_cstr(kwj_get(pass, "blending"));
        L->additive = bl && strcmp(bl, "additive") == 0;
        L->simple = tex->opaque && !L->additive && L->ka == 256 && L->kr == 256 && L->kg == 256 && L->kb == 256;
        // screen box
        float cx[4], cy[4];
        const float uu[4] = {0, 1, 0, 1}, vv[4] = {0, 0, 1, 1};
        float minx = 1e30f, miny = 1e30f, maxx = -1e30f, maxy = -1e30f;
        for (int k = 0; k < 4; k++) {
            cx[k] = L->fwd[0] * uu[k] + L->fwd[1] * vv[k] + L->fwd[2];
            cy[k] = L->fwd[3] * uu[k] + L->fwd[4] * vv[k] + L->fwd[5];
            if (cx[k] < minx) minx = cx[k];
            if (cx[k] > maxx) maxx = cx[k];
            if (cy[k] < miny) miny = cy[k];
            if (cy[k] > maxy) maxy = cy[k];
        }
        L->bx0 = kws_clampi((int)floorf(minx), 0, s->ow); L->bx1 = kws_clampi((int)ceilf(maxx), 0, s->ow);
        L->by0 = kws_clampi((int)floorf(miny), 0, s->oh); L->by1 = kws_clampi((int)ceilf(maxy), 0, s->oh);
        if (L->aligned) {
            // tex size may differ from the float size by a fraction: pin to integer origin
            L->gx = (int)floorf(L->fwd[2] + 0.5f); L->gy = (int)floorf(L->fwd[5] + 0.5f);
            int x1 = L->gx + tex->w, y1 = L->gy + tex->h;
            L->bx0 = kws_clampi(L->gx, 0, s->ow); L->bx1 = kws_clampi(x1, 0, s->ow);
            L->by0 = kws_clampi(L->gy, 0, s->oh); L->by1 = kws_clampi(y1, 0, s->oh);
            // inverse maps pixels onto texels exactly
            L->inv[0] = 1.f / (float)tex->w; L->inv[1] = 0; L->inv[2] = -(float)L->gx / (float)tex->w;
            L->inv[3] = 0; L->inv[4] = 1.f / (float)tex->h; L->inv[5] = -(float)L->gy / (float)tex->h;
            L->fwd[0] = (float)tex->w; L->fwd[2] = (float)L->gx; L->fwd[4] = (float)tex->h; L->fwd[5] = (float)L->gy;
        } else { L->gx = (int)floorf(minx); L->gy = (int)floorf(miny); }
        if (!flat) kws_build_fx(s, L, o, tex, name);
        // tile grid
        L->ts = (tex->w * tex->h > 300000) ? 8 : 4;
        if (L->aligned) { L->ntx = (tex->w + L->ts - 1) / L->ts; L->nty = (tex->h + L->ts - 1) / L->ts; }
        else { L->ntx = (L->bx1 - L->gx + L->ts - 1) / L->ts; L->nty = (L->by1 - L->gy + L->ts - 1) / L->ts; }
        L->ia0 = 0; L->ia1 = L->ntx; L->ja0 = 0; L->ja1 = L->nty;
        if (L->nfx == 0) {
            L->ia0 = L->ia1 = 0; L->ja0 = L->ja1 = 0;           // nothing animated
        } else if (L->aligned) {
            int u0 = KWS_ACT, v0 = KWS_ACT, u1 = -1, v1 = -1;
            for (int i = 0; i < L->nfx; i++) {
                const kws_fx* f = &L->fx[i];
                if (f->bb[0] < u0) u0 = f->bb[0];
                if (f->bb[1] < v0) v0 = f->bb[1];
                if (f->bb[2] > u1) u1 = f->bb[2];
                if (f->bb[3] > v1) v1 = f->bb[3];
            }
            // cells -> texels -> tiles (one cell of slack for the node interpolation)
            float cwid = (float)tex->w / KWS_ACT, chei = (float)tex->h / KWS_ACT;
            int px0 = (int)floorf((float)u0 * cwid), px1 = (int)ceilf((float)(u1 + 1) * cwid);
            int py0 = (int)floorf((float)v0 * chei), py1 = (int)ceilf((float)(v1 + 1) * chei);
            L->ia0 = kws_clampi(px0 / L->ts - 1, 0, L->ntx); L->ia1 = kws_clampi((px1 + L->ts - 1) / L->ts + 1, 0, L->ntx);
            L->ja0 = kws_clampi(py0 / L->ts - 1, 0, L->nty); L->ja1 = kws_clampi((py1 + L->ts - 1) / L->ts + 1, 0, L->nty);
            if (L->ia0 >= L->ia1 || L->ja0 >= L->ja1) { L->ja0 = L->ja1 = 0; L->nfx = 0; }
        }
        {
            int nn = L->ia1 - L->ia0 + 1;
            int stride = 2 + 2 * L->ncol;
            if (!L->aligned && L->nfx == 0) nn = 1;
            int need = nn * stride * 2;
            if (need > s->maxnodes) s->maxnodes = need;
            if (nn * 2 > s->maxnodes) s->maxnodes = nn * 2;
        }
        s->nlayers++;
        kws_item_add(s, 0, L);
        ret = 0;
    }
done:
    kwj_free(&md); kwj_free(&td);
    return ret;
}

// particle system building
static void kws_vec3f(const kwj* n, const kwj* props, float* o, const float* d) {
    float t[3];
    if (!n) { o[0] = d[0]; o[1] = d[1]; o[2] = d[2]; return; }
    kwj_rvec(n, props, t, 3, d);
    o[0] = t[0]; o[1] = t[1]; o[2] = t[2];
}

static void kws_color01(float* c) {
    float m = c[0] > c[1] ? c[0] : c[1];
    if (c[2] > m) m = c[2];
    if (m > 1.5f) { c[0] /= 255.f; c[1] /= 255.f; c[2] /= 255.f; }
}

static int kws_add_particle(kws* s, const kwj* o, kws_obj* objs, int nobj, int oi, const char* name, int idx) {
    const kwj* pn = kwj_get(o, "particle");
    kwj_doc pd, md;
    memset(&pd, 0, sizeof pd); memset(&md, 0, sizeof md);
    const kwj* pj = NULL;
    if (pn->type == KWJ_STR) {
        if (kws_json_file(s, pn->str, &pd) < 0) { kws_skip(s, "particle file %s", name); return -1; }
        pj = pd.root;
    } else if (pn->type == KWJ_OBJ) pj = pn;
    if (!pj) return -1;
    kws_psys* P = (kws_psys*)calloc(1, sizeof *P);
    if (!P) { kwj_free(&pd); return -1; }
    const kwj* pr = s->props;
    // defaults
    P->shape = 0; P->rate = 5.f;
    for (int i = 0; i < 3; i++) { P->dmin[i] = 0.f; P->dmax[i] = 256.f; P->dirs[i] = 1.f; P->origin[i] = 0.f; P->col_min[i] = P->col_max[i] = 1.f; P->vel_min[i] = P->vel_max[i] = 0.f; P->ov_col[i] = 1.f; }
    P->life_min = P->life_max = 1.f;
    P->size_min = P->size_max = 20.f; P->size_exp = 1.f;
    P->al_min = P->al_max = 1.f;
    P->tv_smin = 50.f; P->tv_smax = 100.f;
    P->ov_alpha = P->ov_size = P->ov_life = P->ov_rate = P->ov_speed = P->ov_count = 1.f;
    P->seqmul = 1.f; P->seed = kws_h((uint32_t)idx * 7919u + 17u);
    P->maxcount = (int)kwj_num(kwj_get(pj, "maxcount"), 100);
    if (P->maxcount < 1) P->maxcount = 1;
    P->starttime = (float)kwj_num(kwj_get(pj, "starttime"), 0);
    if (P->starttime < 0.f || P->starttime > 60.f) P->starttime = 0.f;
    const char* am = kwj_cstr(kwj_get(pj, "animationmode"));
    P->seq = am && strcmp(am, "sequence") == 0;
    float sm = (float)kwj_num(kwj_get(pj, "sequencemultiplier"), 1.0);
    if (sm > 0.f) P->seqmul = sm;
    float z3[3] = {0, 0, 0};
    // emitter
    const kwj* em = kwj_at(kwj_get(pj, "emitter"), 0);
    if (em) {
        const char* en = kwj_cstr(kwj_get(em, "name"));
        P->shape = en && strcmp(en, "boxrandom") == 0;
        P->rate = (float)kwj_rnum(kwj_get(em, "rate"), pr, 5.0);
        float dd[3] = {256, 256, 256}, d0[3] = {0, 0, 0}, d1[3] = {1, 1, 1};
        kws_vec3f(kwj_get(em, "distancemax"), pr, P->dmax, dd);
        kws_vec3f(kwj_get(em, "distancemin"), pr, P->dmin, d0);
        kws_vec3f(kwj_get(em, "directions"), pr, P->dirs, d1);
        kws_vec3f(kwj_get(em, "origin"), pr, P->origin, z3);
        P->smin = (float)kwj_rnum(kwj_get(em, "speedmin"), pr, 0.0);
        P->smax = (float)kwj_rnum(kwj_get(em, "speedmax"), pr, 0.0);
        if (kwj_len(kwj_get(pj, "emitter")) > 1) kws_info(s, "extra emitters ignored");
    } else P->rate = 0.f;
    // initializers
    const kwj* ini = kwj_get(pj, "initializer");
    for (int i = 0; i < kwj_len(ini); i++) {
        const kwj* e = kwj_at(ini, i);
        const char* nm = kwj_cstr(kwj_get(e, "name"));
        if (!nm) continue;
        const kwj* mn = kwj_get(e, "min"), *mx = kwj_get(e, "max");
        if (!strcmp(nm, "lifetimerandom")) { P->life_min = (float)kwj_rnum(mn, pr, 1.0); P->life_max = (float)kwj_rnum(mx, pr, 1.0); }
        else if (!strcmp(nm, "sizerandom")) {
            P->size_min = (float)kwj_rnum(mn, pr, 0.0); P->size_max = (float)kwj_rnum(mx, pr, 20.0);
            P->size_exp = (float)kwj_rnum(kwj_get(e, "exponent"), pr, 1.0);
            if (P->size_exp < 0.01f) P->size_exp = 1.f;
            if (!mn && !mx) { P->size_min = 0.f; P->size_max = 20.f; }
        } else if (!strcmp(nm, "colorrandom")) {
            float a[3] = {0, 0, 0}, b[3] = {255, 255, 255};
            kws_vec3f(mn, pr, a, a); kws_vec3f(mx, pr, b, b);
            kws_color01(a); kws_color01(b);
            memcpy(P->col_min, a, sizeof a); memcpy(P->col_max, b, sizeof b); P->has_col = 1;
        } else if (!strcmp(nm, "alpharandom")) { P->al_min = (float)kwj_rnum(mn, pr, 0.0); P->al_max = (float)kwj_rnum(mx, pr, 1.0); if (!mn && !mx) P->al_min = 0.f; }
        else if (!strcmp(nm, "velocityrandom")) {
            float a[3] = {-32, -32, 0}, b[3] = {32, 32, 0};
            kws_vec3f(mn, pr, P->vel_min, a); kws_vec3f(mx, pr, P->vel_max, b);
        } else if (!strcmp(nm, "rotationrandom")) {
            float a[3] = {0, 0, 0}, b[3] = {0, 0, KWS_TWO_PI}, ta[3], tb[3];
            kws_vec3f(mn, pr, ta, a); kws_vec3f(mx, pr, tb, b);
            if (mn && (mn->type == KWJ_NUM)) ta[2] = (float)mn->num;
            if (mx && (mx->type == KWJ_NUM)) tb[2] = (float)mx->num;
            P->rot_min = ta[2]; P->rot_max = tb[2]; P->has_rot = 1;
        } else if (!strcmp(nm, "angularvelocityrandom")) {
            float a[3] = {0, 0, -5}, b[3] = {0, 0, 5}, ta[3], tb[3];
            kws_vec3f(mn, pr, ta, a); kws_vec3f(mx, pr, tb, b);
            P->av_min = ta[2]; P->av_max = tb[2]; P->has_av = 1;
        } else if (!strcmp(nm, "turbulentvelocityrandom")) {
            P->has_tv = 1;
            P->tv_smin = (float)kwj_rnum(kwj_get(e, "speedmin"), pr, 50.0);
            P->tv_smax = (float)kwj_rnum(kwj_get(e, "speedmax"), pr, 100.0);
        } else kws_skip(s, "particle init %s", nm);
    }
    // operators
    const kwj* ops = kwj_get(pj, "operator");
    for (int i = 0; i < kwj_len(ops); i++) {
        const kwj* e = kwj_at(ops, i);
        const char* nm = kwj_cstr(kwj_get(e, "name"));
        if (!nm) continue;
        if (!strcmp(nm, "movement")) {
            P->has_move = 1;
            kws_vec3f(kwj_get(e, "gravity"), pr, P->gravity, z3);
            P->drag = (float)kwj_rnum(kwj_get(e, "drag"), pr, 0.0);
            if (P->drag < 0.f) P->drag = 0.f;
        } else if (!strcmp(nm, "alphafade")) {
            P->has_fade = 1;
            P->fade_in = (float)kwj_rnum(kwj_get(e, "fadeintime"), pr, 0.5);
            P->fade_out = (float)kwj_rnum(kwj_get(e, "fadeouttime"), pr, 0.5);
        } else if (!strcmp(nm, "sizechange")) {
            P->has_sc = 1;
            P->sc_s = (float)kwj_rnum(kwj_get(e, "starttime"), pr, 0.0); P->sc_e = (float)kwj_rnum(kwj_get(e, "endtime"), pr, 1.0);
            P->sc_v0 = (float)kwj_rnum(kwj_get(e, "startvalue"), pr, 1.0); P->sc_v1 = (float)kwj_rnum(kwj_get(e, "endvalue"), pr, 0.0);
        } else if (!strcmp(nm, "alphachange")) {
            P->has_ac = 1;
            P->ac_s = (float)kwj_rnum(kwj_get(e, "starttime"), pr, 0.0); P->ac_e = (float)kwj_rnum(kwj_get(e, "endtime"), pr, 1.0);
            P->ac_v0 = (float)kwj_rnum(kwj_get(e, "startvalue"), pr, 1.0); P->ac_v1 = (float)kwj_rnum(kwj_get(e, "endvalue"), pr, 0.0);
        } else if (!strcmp(nm, "oscillatealpha")) {
            P->has_oa = 1;
            P->oa_fmin = (float)kwj_rnum(kwj_get(e, "frequencymin"), pr, 0.0) * 1.f; P->oa_fmax = (float)kwj_rnum(kwj_get(e, "frequencymax"), pr, 10.0);
            P->oa_smin = (float)kwj_rnum(kwj_get(e, "scalemin"), pr, 0.0); P->oa_smax = (float)kwj_rnum(kwj_get(e, "scalemax"), pr, 1.0);
        } else if (!strcmp(nm, "oscillateposition")) {
            P->has_op = 1;
            P->op_fmin = (float)kwj_rnum(kwj_get(e, "frequencymin"), pr, 0.0); P->op_fmax = (float)kwj_rnum(kwj_get(e, "frequencymax"), pr, 10.0);
            P->op_smin = (float)kwj_rnum(kwj_get(e, "scalemin"), pr, 0.0); P->op_smax = (float)kwj_rnum(kwj_get(e, "scalemax"), pr, 1.0);
            P->op_pmin = (float)kwj_rnum(kwj_get(e, "phasemin"), pr, 0.0); P->op_pmax = (float)kwj_rnum(kwj_get(e, "phasemax"), pr, KWS_TWO_PI);
            float dm[3] = {1, 1, 0};
            kws_vec3f(kwj_get(e, "mask"), pr, P->op_mask, dm);
        } else if (!strcmp(nm, "turbulence")) {
            P->has_tu = 1;
            P->tu_smin = (float)kwj_rnum(kwj_get(e, "speedmin"), pr, 100.0); P->tu_smax = (float)kwj_rnum(kwj_get(e, "speedmax"), pr, 250.0);
            P->tu_scale = (float)kwj_rnum(kwj_get(e, "scale"), pr, 0.01); P->tu_ts = (float)kwj_rnum(kwj_get(e, "timescale"), pr, 1.0);
            float dm[3] = {1, 1, 0};
            kws_vec3f(kwj_get(e, "mask"), pr, P->tu_mask, dm);
        } else if (!strcmp(nm, "angularmovement")) { /* handled by the initial angular velocity */ }
        else kws_skip(s, "particle op %s", nm);
    }
    if (kwj_len(kwj_get(pj, "children")) > 0) kws_skip(s, "particle children");
    const kwj* rend = kwj_at(kwj_get(pj, "renderer"), 0);
    const char* rn = kwj_cstr(kwj_get(rend, "name"));
    if (rn && strcmp(rn, "sprite") != 0 && strcmp(rn, "spritetrail") != 0) { kws_skip(s, "particle renderer %s", rn); free(P); kwj_free(&pd); return -1; }
    // object transform and overrides
    float wm[6];
    if (kws_obj_world(objs, nobj, oi, wm, 0) < 0) { free(P); kwj_free(&pd); return -1; }
    kws_mmul(P->m, s->fwd, wm);
    const kwj* io = kwj_get(o, "instanceoverride");
    if (io && io->type == KWJ_OBJ) {
        P->ov_alpha = (float)kwj_rnum(kwj_get(io, "alpha"), pr, 1.0);
        P->ov_size = (float)kwj_rnum(kwj_get(io, "size"), pr, 1.0);
        P->ov_life = (float)kwj_rnum(kwj_get(io, "lifetime"), pr, 1.0);
        P->ov_rate = (float)kwj_rnum(kwj_get(io, "rate"), pr, 1.0);
        P->ov_speed = (float)kwj_rnum(kwj_get(io, "speed"), pr, 1.0);
        P->ov_count = (float)kwj_rnum(kwj_get(io, "count"), pr, 1.0);
        const kwj* cn = kwj_resolve(kwj_get(io, "color"), pr);
        if (cn && cn->type == KWJ_STR) { float d[3] = {1, 1, 1}; kws_vec3f(cn, pr, P->ov_col, d); }
    }
    // material: sprite texture + blending
    const char* matp = kwj_cstr(kwj_get(pj, "material"));
    if (!matp || kws_json_file(s, matp, &md) < 0) { kws_skip(s, "particle material %s", name); free(P); kwj_free(&pd); return -1; }
    const kwj* pass = kws_pass0(md.root);
    const char* bl = kwj_cstr(kwj_get(pass, "blending"));
    P->additive = bl && strcmp(bl, "additive") == 0;
    P->refract = (int)kwj_num(kwj_get(kwj_get(pass, "combos"), "REFRACT"), 0) != 0;
    const char* tn = kwj_cstr(kwj_at(kwj_get(pass, "textures"), 0));
    if (tn) {
        float lin = sqrtf(fabsf(P->m[0] * P->m[4] - P->m[1] * P->m[3]));
        float smax = (P->size_max > P->size_min ? P->size_max : P->size_min) * P->ov_size * lin;
        int cap = (int)(smax * 1.5f);
        if (cap < 16) cap = 16;
        if (cap > 256) cap = 256;
        kws_tex* t = kws_cache_find(s, tn, 2, cap, 0);
        if (!t) {
            kws_img im;
            if (kws_load_img(s, tn, 2, &im) == 0) {
                int w = im.w, h = im.h, ls = w > h ? w : h;
                uint32_t* px = im.px;
                float fs = 1.f;
                if (ls > cap) {
                    // frames keep their ratio, so scale the whole sheet by one factor
                    fs = (float)cap / (float)ls;
                    if (im.nfr > 0) { float fw = im.fr[2] > 0 ? im.fr[2] : (float)w; float f2 = (float)cap / (fw > im.fr[3] ? fw : im.fr[3]); fs = f2 < 1.f ? f2 : 1.f; }
                    int dw = (int)((float)w * fs + 0.5f), dh = (int)((float)h * fs + 0.5f);
                    if (dw < 1) dw = 1;
                    if (dh < 1) dh = 1;
                    uint32_t* r = kws_resize(px, w, h, dw, dh);
                    if (r) { free(px); px = r; w = dw; h = dh; } else fs = 1.f;
                }
                t = kws_tex_new(s, px, w, h, im.w, im.h);
                if (t) {
                    if (im.nfr > 0) {
                        t->nfr = im.nfr; t->fr = im.fr; t->frt = im.frt;
                        float sx = (float)w / (float)t->ow, sy = (float)h / (float)t->oh;
                        for (int i = 0; i < t->nfr; i++) { t->fr[i * 4] *= sx; t->fr[i * 4 + 1] *= sy; t->fr[i * 4 + 2] *= sx; t->fr[i * 4 + 3] *= sy; }
                        im.fr = NULL; im.frt = NULL;
                    }
                    kws_cache_add(s, tn, 2, cap, 0, t);
                }
                free(im.fr); free(im.frt);
            }
        }
        P->tex = t;
    }
    kwj_free(&md); kwj_free(&pd);
    if (!P->tex) { kws_skip(s, "particle texture %s", name); free(P); return -1; }
    // clamp frames to the stored texture
    if (P->tex->nfr > 0) {
        for (int i = 0; i < P->tex->nfr; i++) {
            float* f = P->tex->fr + i * 4;
            f[0] = kws_clampf(f[0], 0.f, (float)(P->tex->w - 1)); f[1] = kws_clampf(f[1], 0.f, (float)(P->tex->h - 1));
            if (f[0] + f[2] > (float)P->tex->w) f[2] = (float)P->tex->w - f[0];
            if (f[1] + f[3] > (float)P->tex->h) f[3] = (float)P->tex->h - f[1];
            if (f[2] < 1.f) f[2] = 1.f;
            if (f[3] < 1.f) f[3] = 1.f;
        }
    }
    if (!P->tex->fbb) {
        // visible box of every frame, so a thin streak in a big square is not walked pixel by pixel
        int nfb = P->tex->nfr > 0 ? P->tex->nfr : 1;
        float* fb = (float*)calloc((size_t)nfb * 4, sizeof(float));
        if (fb) {
            for (int f = 0; f < nfb; f++) {
                int fx0 = 0, fy0 = 0, fw = P->tex->w, fh = P->tex->h;
                if (P->tex->nfr > 0) { fx0 = (int)P->tex->fr[f * 4]; fy0 = (int)P->tex->fr[f * 4 + 1]; fw = (int)P->tex->fr[f * 4 + 2]; fh = (int)P->tex->fr[f * 4 + 3]; }
                int mnx = fw, mny = fh, mxx = -1, mxy = -1;
                for (int y = 0; y < fh; y++)
                    for (int x = 0; x < fw; x++)
                        if ((P->tex->px[(size_t)(fy0 + y) * P->tex->w + fx0 + x] >> 24) > 6) {
                            if (x < mnx) mnx = x;
                            if (x > mxx) mxx = x;
                            if (y < mny) mny = y;
                            if (y > mxy) mxy = y;
                        }
                if (mxx < 0) { fb[f * 4] = 0.f; fb[f * 4 + 1] = 0.f; fb[f * 4 + 2] = 0.f; fb[f * 4 + 3] = 0.f; }
                else {
                    fb[f * 4] = (float)(mnx - 1) / (float)fw; fb[f * 4 + 1] = (float)(mny - 1) / (float)fh;
                    fb[f * 4 + 2] = (float)(mxx + 2) / (float)fw; fb[f * 4 + 3] = (float)(mxy + 2) / (float)fh;
                    for (int q = 0; q < 4; q++) fb[f * 4 + q] = kws_clampf(fb[f * 4 + q], 0.f, 1.f);
                }
            }
            P->tex->fbb = fb;
        } else { kws_skip(s, "oom"); free(P); return -1; }
    }
    {
        // refracting translucent sprites made of pure white only bend what is behind them
        int vis = 1;
        if (P->refract && !P->additive) {
            vis = 0;
            size_t np = (size_t)P->tex->w * P->tex->h;
            for (size_t i = 0; i < np && !vis; i++) {
                uint32_t v = P->tex->px[i], a = v >> 24;
                if (a && (((v >> 16) & 255) != a || ((v >> 8) & 255) != a || (v & 255) != a)) vis = 1;
            }
        }
        if (!vis) { kws_info(s, "refraction-only particles skipped"); free(P); return -1; }
    }
    P->cap = KWS_PCAP;
    P->spr = (kws_spr*)calloc((size_t)P->cap, sizeof(kws_spr));
    if (!P->spr) { free(P); return -1; }
    s->npsys++;
    kws_item_add(s, 1, P);
    return 0;
}

static void kws_pool_close(kws* s);

// public api
static void kws_close(kws* s) {
    if (!s) return;
    kws_pool_close(s);
    for (int i = 0; i < s->nitems; i++) {
        if (s->items[i].kind == 0) kws_free_layer((kws_layer*)s->items[i].p);
        else { kws_psys* P = (kws_psys*)s->items[i].p; free(P->spr); free(P); }
    }
    free(s->items);
    for (int i = 0; i < s->ntex; i++) kws_tex_free(s->texs[i]);
    free(s->texs); free(s->cache);
    kws_pkg_free(&s->pkg);
    kwj_free(&s->pj); kwj_free(&s->sj);
    free(s);
}

static void kws_set_threads(kws* s, int n) {
    if (!s) return;
    s->threads = n < 1 ? 1 : (n > KWS_MAXTHREADS ? KWS_MAXTHREADS : n);
}

static int kws_supported(kws* s, char* why, int cap) {
    if (why && cap > 0) {
        why[0] = 0;
        const char* src = s->skipped[0] ? s->skipped : s->notes;
        snprintf(why, (size_t)cap, "%s", src);
    }
    return s->unsup ? 0 : 1;
}

static kws* kws_open(kws_read_fn rd, void* ctx, int out_w, int out_h, int fit, char* err, int errcap) {
#define KWS_FAIL(...) do { if (err && errcap > 0) snprintf(err, (size_t)errcap, __VA_ARGS__); kws_close(s); return NULL; } while (0)
    kws* s = (kws*)calloc(1, sizeof *s);
    if (!s) { if (err && errcap > 0) snprintf(err, (size_t)errcap, "oom"); return NULL; }
    if (out_w < 1 || out_h < 1 || out_w > 16384 || out_h > 16384) KWS_FAIL("bad output size");
    s->rd = rd; s->ctx = ctx; s->ow = out_w; s->oh = out_h; s->fit = fit; s->threads = 1;
    // project.json (optional)
    {
        unsigned char* d = NULL; unsigned long l = 0;
        if (rd(ctx, "item/project.json", &d, &l) >= 0 && d) {
            if (kwj_parse(&s->pj, d, l) == 0) s->props = kwj_get(kwj_get(s->pj.root, "general"), "properties");
            free(d);
        }
    }
    const char* sfile = kwj_cstr(kwj_get(s->pj.root, "file"));
    // package
    {
        unsigned char* d = NULL; unsigned long l = 0;
        if (rd(ctx, "item/scene.pkg", &d, &l) < 0 || !d) KWS_FAIL("no scene.pkg");
        s->pkg.data = d; s->pkg.len = l;
        if (kws_pkg_parse(&s->pkg) < 0) KWS_FAIL("bad scene.pkg");
    }
    if (kws_json_file(s, sfile ? sfile : "scene.json", &s->sj) < 0) KWS_FAIL("bad scene.json");
    const kwj* gen = kwj_get(s->sj.root, "general");
    const kwj* proj = kwj_get(gen, "orthogonalprojection");
    float sw = (float)kwj_rnum(kwj_get(proj, "width"), s->props, 0), sh = (float)kwj_rnum(kwj_get(proj, "height"), s->props, 0);
    const kwj* objs = kwj_get(s->sj.root, "objects");
    int nobj = kwj_len(objs);
    if (sw < 16.f || sh < 16.f || sw > 65536.f || sh > 65536.f) {
        // auto projection: take the size of the largest image object, else 1920x1080
        sw = 1920.f; sh = 1080.f;
        float best = 0.f;
        for (int i = 0; i < nobj; i++) {
            float sz[2] = {0, 0}, d0[2] = {0, 0};
            kwj_rvec(kwj_get(kwj_at(objs, i), "size"), s->props, sz, 2, d0);
            if (sz[0] * sz[1] > best && sz[0] >= 16.f && sz[1] >= 16.f) { best = sz[0] * sz[1]; sw = sz[0]; sh = sz[1]; }
        }
        kws_info(s, "auto projection");
    }
    s->sw = sw; s->sh = sh;
    float cc[3], dcc[3] = {1, 1, 1};
    kwj_rvec(kwj_get(gen, "clearcolor"), s->props, cc, 3, dcc);
    memcpy(s->clear, cc, sizeof cc);
    s->clearpx = 0xFF000000u | ((uint32_t)(kws_clampf(cc[0], 0, 1) * 255.f + 0.5f) << 16) | ((uint32_t)(kws_clampf(cc[1], 0, 1) * 255.f + 0.5f) << 8) | (uint32_t)(kws_clampf(cc[2], 0, 1) * 255.f + 0.5f);
    float sc = (float)out_w / sw, sc2 = (float)out_h / sh;
    float k = fit ? (sc < sc2 ? sc : sc2) : (sc > sc2 ? sc : sc2);
    // scene (x, y up) -> output px
    s->fwd[0] = k; s->fwd[1] = 0; s->fwd[2] = (float)out_w * 0.5f - sw * 0.5f * k;
    s->fwd[3] = 0; s->fwd[4] = -k; s->fwd[5] = (float)out_h * 0.5f + sh * 0.5f * k;
    if (kwj_rbool(kwj_get(gen, "cameraparallax"), s->props, 0)) kws_skip(s, "camera parallax");
    if (kwj_rbool(kwj_get(gen, "camerashake"), s->props, 0)) kws_skip(s, "camera shake");
    if (kwj_rbool(kwj_get(gen, "bloom"), s->props, 0)) kws_skip(s, "bloom");
    // object table
    kws_obj* ot = (kws_obj*)calloc((size_t)(nobj ? nobj : 1), sizeof(kws_obj));
    if (!ot) KWS_FAIL("oom");
    for (int i = 0; i < nobj; i++) {
        const kwj* o = kwj_at(objs, i);
        float org[3] = {0, 0, 0}, scl[3] = {1, 1, 1}, ang[3] = {0, 0, 0};
        kwj_rvec(kwj_get(o, "origin"), s->props, org, 3, org);
        kwj_rvec(kwj_get(o, "scale"), s->props, scl, 3, scl);
        kwj_rvec(kwj_get(o, "angles"), s->props, ang, 3, ang);
        ot[i].id = (int)kwj_num(kwj_get(o, "id"), -1 - i);
        const kwj* par = kwj_get(o, "parent");
        ot[i].parent = par ? (int)kwj_num(par, -1) : -1;
        kws_mtrs(ot[i].m, org[0], org[1], ang[2] * (KWS_PI / 180.f), scl[0], scl[1]);
        ot[i].vis = kwj_rbool(kwj_get(o, "visible"), s->props, 1);
        ot[i].o = o;
    }
    int ntext = 0, nsound = 0, nlight = 0, nscript = 0;
    for (int i = 0; i < nobj; i++) {
        const kwj* o = kwj_at(objs, i);
        const char* nm = kwj_cstr(kwj_get(o, "name"));
        char nb[48];
        if (!nm) { snprintf(nb, sizeof nb, "#%d", i); nm = nb; }
        const kwj* img = kwj_get(o, "image");
        const kwj* par = kwj_get(o, "particle");
        if (!kws_obj_visible(ot, nobj, i, 0)) continue;
        if (img && img->type == KWJ_STR) {
            kws_add_image(s, o, ot, nobj, i, nm);
            if (kwj_get(o, "script")) nscript++;
        } else if (par && (par->type == KWJ_OBJ || (par->type == KWJ_STR && strcmp(par->str, "None") != 0 && par->str[0]))) {
            kws_add_particle(s, o, ot, nobj, i, nm, i);
        } else if (kwj_get(o, "text")) ntext++;
        else if (kwj_get(o, "sound")) nsound++;
        else if (kwj_get(o, "light")) nlight++;
    }
    free(ot);
    if (ntext) kws_skip(s, "text x%d", ntext);
    if (nlight) kws_skip(s, "light x%d", nlight);
    if (nscript) kws_skip(s, "script x%d", nscript);
    if (nsound) kws_info(s, "sound x%d ignored", nsound);
    // the first layer covering the whole output needs no clear
    s->skipclear = 0;
    if (s->nitems > 0 && s->items[0].kind == 0) {
        const kws_layer* L = (const kws_layer*)s->items[0].p;
        if (L->tex && L->tex->opaque && !L->additive && L->ka == 256 && L->kr == 256 && L->kg == 256 && L->kb == 256 &&
            L->bx0 == 0 && L->by0 == 0 && L->bx1 == s->ow && L->by1 == s->oh && L->aligned)
            s->skipclear = 1;
    }
    // the pkg is not needed once everything is decoded
    kws_pkg_free(&s->pkg);
    if (err && errcap > 0) err[0] = 0;
    return s;
#undef KWS_FAIL
}

typedef struct { kws* s; uint32_t* out; int y0, y1; } kws_job;

static void kws_render_band(kws* s, uint32_t* out, int y0, int y1) {
    const int ow = s->ow;
    size_t nodes_n = (size_t)(s->maxnodes > 8 ? s->maxnodes : 8);
    float* nodes = (float*)malloc(nodes_n * sizeof(float));
    uint8_t* flags = (uint8_t*)malloc(nodes_n);
    if (!nodes || !flags) { free(nodes); free(flags); return; }
    if (!s->skipclear) {
        for (int y = y0; y < y1; y++) {
            uint32_t* r = out + (size_t)y * ow;
            for (int x = 0; x < ow; x++) r[x] = s->clearpx;
        }
    }
    for (int i = 0; i < s->nitems; i++) {
        if (s->items[i].kind == 0) kws_draw_layer(s, (kws_layer*)s->items[i].p, out, y0, y1, nodes, flags);
        else {
            kws_psys* P = (kws_psys*)s->items[i].p;
            for (int k = 0; k < P->nspr; k++) kws_draw_spr(P, &P->spr[k], out, ow, y0, y1);
        }
    }
    free(nodes); free(flags);
}

static void* kws_band_main(void* a) {
    kws_job* j = (kws_job*)a;
    kws_render_band(j->s, j->out, j->y0, j->y1);
    return NULL;
}

// the band threads stay alive and wait for the next frame. kws_use_pool = 0 creates
// them again for every frame (kwallpaperd: kurono.livewp.pool=0). only one render runs
// at a time in each scene.
static int kws_use_pool = 1;
typedef struct { kws_pool* p; int band; } kws_worker;
struct kws_pool {
    pthread_mutex_t mu;
    pthread_cond_t go, fin;
    pthread_t th[KWS_MAXTHREADS];
    kws_worker w[KWS_MAXTHREADS];
    kws_job job[KWS_MAXTHREADS];
    int nth;                     // threads that exist, for bands 1..nth
    int bands, left, quit;
    unsigned gen;
};

static void* kws_pool_main(void* a) {
    kws_worker* w = (kws_worker*)a;
    kws_pool* p = w->p;
    unsigned seen = 0;
    pthread_mutex_lock(&p->mu);
    for (;;) {
        while (p->gen == seen && !p->quit) pthread_cond_wait(&p->go, &p->mu);
        if (p->quit) break;
        seen = p->gen;
        if (w->band >= p->bands) continue;
        kws_job j = p->job[w->band];
        pthread_mutex_unlock(&p->mu);
        kws_render_band(j.s, j.out, j.y0, j.y1);
        pthread_mutex_lock(&p->mu);
        if (--p->left == 0) pthread_cond_signal(&p->fin);
    }
    pthread_mutex_unlock(&p->mu);
    return NULL;
}

static void kws_pool_close(kws* s) {
    kws_pool* p = s->pool;
    if (!p) return;
    pthread_mutex_lock(&p->mu);
    p->quit = 1;
    pthread_cond_broadcast(&p->go);
    pthread_mutex_unlock(&p->mu);
    for (int i = 1; i <= p->nth; i++) pthread_join(p->th[i], NULL);
    pthread_cond_destroy(&p->go);
    pthread_cond_destroy(&p->fin);
    pthread_mutex_destroy(&p->mu);
    free(p);
    s->pool = NULL;
}

// a pool with threads for bands 1..n-1, grown when more are asked for. a thread
// that cannot be made leaves its band to the caller.
static kws_pool* kws_pool_get(kws* s, int n) {
    kws_pool* p = s->pool;
    if (!p) {
        p = (kws_pool*)calloc(1, sizeof *p);
        if (!p) return NULL;
        pthread_mutex_init(&p->mu, NULL);
        pthread_cond_init(&p->go, NULL);
        pthread_cond_init(&p->fin, NULL);
        s->pool = p;
    }
    while (p->nth + 1 < n) {
        int b = p->nth + 1;
        p->w[b].p = p; p->w[b].band = b;
        if (pthread_create(&p->th[b], NULL, kws_pool_main, &p->w[b]) != 0) break;
        p->nth = b;
    }
    return p;
}

static void kws_render_pooled(kws* s, kws_pool* p, uint32_t* out, int n) {
    int have = n - 1 < p->nth ? n - 1 : p->nth;
    pthread_mutex_lock(&p->mu);
    for (int i = 0; i < n; i++) {
        p->job[i].s = s; p->job[i].out = out;
        p->job[i].y0 = (int)((long)s->oh * i / n); p->job[i].y1 = (int)((long)s->oh * (i + 1) / n);
    }
    p->bands = have + 1;
    p->left = have;
    p->gen++;
    pthread_cond_broadcast(&p->go);
    pthread_mutex_unlock(&p->mu);
    kws_render_band(s, out, p->job[0].y0, p->job[0].y1);
    for (int i = have + 1; i < n; i++) kws_render_band(s, out, p->job[i].y0, p->job[i].y1);
    pthread_mutex_lock(&p->mu);
    while (p->left > 0) pthread_cond_wait(&p->fin, &p->mu);
    pthread_mutex_unlock(&p->mu);
}

static int kws_render(kws* s, double t, uint32_t* out) {
    if (!s || !out) return -1;
    s->t = t;
    for (int i = 0; i < s->nitems; i++) {
        if (s->items[i].kind == 0) {
            kws_layer* L = (kws_layer*)s->items[i].p;
            for (int f = 0; f < L->nfx; f++) kws_fx_frame(&L->fx[f], t);
        } else kws_psys_frame(s, (kws_psys*)s->items[i].p, t);
    }
    int n = s->threads;
    if (n > s->oh / 64) n = s->oh / 64;
    if (n < 1) n = 1;
    if (n == 1) { kws_render_band(s, out, 0, s->oh); return 0; }
    if (kws_use_pool) {
        kws_pool* p = kws_pool_get(s, n);
        if (p) { kws_render_pooled(s, p, out, n); return 0; }
    }
    pthread_t th[KWS_MAXTHREADS];
    kws_job jobs[KWS_MAXTHREADS];
    int started[KWS_MAXTHREADS];
    for (int i = 0; i < n; i++) {
        jobs[i].s = s; jobs[i].out = out;
        jobs[i].y0 = (int)((long)s->oh * i / n); jobs[i].y1 = (int)((long)s->oh * (i + 1) / n);
        started[i] = 0;
    }
    for (int i = 1; i < n; i++) started[i] = pthread_create(&th[i], NULL, kws_band_main, &jobs[i]) == 0;
    kws_render_band(s, out, jobs[0].y0, jobs[0].y1);
    for (int i = 1; i < n; i++) {
        if (started[i]) pthread_join(th[i], NULL);
        else kws_render_band(s, out, jobs[i].y0, jobs[i].y1);
    }
    return 0;
}

#endif
// end of file.
