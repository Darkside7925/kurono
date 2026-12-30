// kwallpaperd - kurono's live wallpaper daemon (ring 3, musl static). The compositor never decodes.
// This process does, on the program cpus. For every output with a live wallpaper it keeps one memfd
// ring of output sized pictures (ui/livewp_proto.h), registers it with SYS_KWP_CALL, and fills its
// free slots with the frames the kernel's clock will want next.

#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <signal.h>
#include <emmintrin.h>
#include "ui/livewp_proto.h"
#include "kwp_ntfs.h"          // the windows volume, for wallpaper engine items
#define KWP_HAVE_NTFS 1
#include "kwp_scene.h"         // wallpaper engine scenes, the 2d subset on the cpu

// stb_image with a per-thread block cache
// a 1600x1200 decode asks for ~16 mb of large blocks every frame; musl turns
// each into an mmap + page faults + munmap. the cache keeps a thread's last
// few large blocks and hands them back on the next frame.
#define KWP_CACHE_N 8
typedef struct { void* p; size_t cap; int used; } Blk;
static __thread Blk t_blk[KWP_CACHE_N];
static void* kw_malloc(size_t n) {
    if (n < (256u << 10)) return malloc(n);
    int best = -1;
    for (int i = 0; i < KWP_CACHE_N; i++)
        if (t_blk[i].p && !t_blk[i].used && t_blk[i].cap >= n && (best < 0 || t_blk[i].cap < t_blk[best].cap)) best = i;
    if (best >= 0) { t_blk[best].used = 1; return t_blk[best].p; }
    void* p = malloc(n);
    if (!p) return NULL;
    for (int i = 0; i < KWP_CACHE_N; i++) if (!t_blk[i].p) { t_blk[i].p = p; t_blk[i].cap = n; t_blk[i].used = 1; return p; }
    // full: replace the smallest idle block
    int sm = -1;
    for (int i = 0; i < KWP_CACHE_N; i++) if (!t_blk[i].used && (sm < 0 || t_blk[i].cap < t_blk[sm].cap)) sm = i;
    if (sm >= 0) { free(t_blk[sm].p); t_blk[sm].p = p; t_blk[sm].cap = n; t_blk[sm].used = 1; }
    return p;
}
static void kw_free(void* p) {
    if (!p) return;
    for (int i = 0; i < KWP_CACHE_N; i++) if (t_blk[i].p == p) { t_blk[i].used = 0; return; }
    free(p);
}
static void* kw_realloc(void* p, size_t n) {
    if (!p) return kw_malloc(n);
    for (int i = 0; i < KWP_CACHE_N; i++) if (t_blk[i].p == p) {
        if (t_blk[i].cap >= n) return p;
        void* q = kw_malloc(n);
        if (q) memcpy(q, p, t_blk[i].cap);
        t_blk[i].used = 0;
        return q;
    }
    return realloc(p, n);
}
static void kw_cache_drop(void) {
    for (int i = 0; i < KWP_CACHE_N; i++) { if (t_blk[i].p && !t_blk[i].used) { free(t_blk[i].p); t_blk[i].p = NULL; } }
}
#define STBI_MALLOC(n) kw_malloc(n)
#define STBI_FREE(p) kw_free(p)
#define STBI_REALLOC(p, n) kw_realloc(p, n)
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_GIF          // wallpaper engine previews
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#include "third_party/stb_image.h"

// kernel calls
static long kwp(unsigned op, unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3) {
    return syscall(KWP_SYSCALL, op, a0, a1, a2, a3);
}
static void klog(const char* fmt, ...) {
    char b[200];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof b - 1) n = sizeof b - 1;
    kwp(KWP_OP_LOG, (unsigned long)b, (unsigned long)n, 0, 0);
}
static uint64_t now_us(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

// kvid
typedef struct {
    uint32_t magic, version, flags;
    uint16_t width, height;
    uint32_t frame_count;
    uint16_t fps_num, fps_den;
    uint32_t audio_rate;
    uint16_t audio_ch, audio_bits;
    uint32_t index_offset, index_count;
    uint64_t reserved;
} __attribute__((packed)) KvidHdr;
typedef struct { uint32_t offset, video_size, audio_offset, audio_size; uint64_t dts_us, reserved; } __attribute__((packed)) KvidIdx;

typedef struct {
    int fd;
    int root;                // 1: a KURONO root file read through KWP_OP_READ
    char name83[12];
    off_t size;
    KvidHdr h;
    KvidIdx* idx;
} Clip;

// the kernel's user copy does not demand-fault: every buffer handed to a
// SYS_KWP_CALL must be touched first.
static void touch(void* p, size_t n) { volatile uint8_t* b = (volatile uint8_t*)p; for (size_t i = 0; i < n; i += 4096) b[i] = 0; if (n) b[n - 1] = 0; }

static ssize_t clip_pread(const Clip* c, void* buf, size_t len, off_t off) {
    if (!c->root) return pread(c->fd, buf, len, off);
    touch(buf, len);
    size_t done = 0;
    while (done < len) {
        size_t n = len - done > (512u << 10) ? (512u << 10) : len - done;
        long r = kwp(KWP_OP_READ, (unsigned long)c->name83, (unsigned long)(off + (off_t)done), n, (unsigned long)((uint8_t*)buf + done));
        if (r <= 0) return done ? (ssize_t)done : -1;
        done += (size_t)r;
    }
    return (ssize_t)done;
}

// "kurono:NAME.KVD" -> the padded 8.3 name and its size from the root listing
static int root_lookup(const char* src, char name83[12], off_t* size) {
    const char* n = src + strlen(KWP_ROOT_PREFIX);
    memset(name83, ' ', 11); name83[11] = 0;
    int i = 0, k = 0;
    for (; n[i] && n[i] != '.' && k < 8; i++) name83[k++] = (char)((n[i] >= 'a' && n[i] <= 'z') ? n[i] - 32 : n[i]);
    while (n[i] && n[i] != '.') i++;
    if (n[i] == '.') { i++; for (k = 8; n[i] && k < 11; i++) name83[k++] = (char)((n[i] >= 'a' && n[i] <= 'z') ? n[i] - 32 : n[i]); }
    static char list[8192];
    touch(list, sizeof list);
    long got = kwp(KWP_OP_LISTROOT, (unsigned long)list, sizeof list - 1, 0, 0);
    if (got <= 0) { klog("KURONO root listing failed rc=%ld", got); return -1; }
    list[got] = 0;
    char want[16]; int w = 0;
    for (k = 0; k < 8 && name83[k] != ' '; k++) want[w++] = name83[k];
    want[w++] = '.';
    for (k = 8; k < 11 && name83[k] != ' '; k++) want[w++] = name83[k];
    want[w] = 0;
    for (char* l = list; *l; ) {
        char* e = strchr(l, '\n'); if (e) *e = 0;
        char* t = strchr(l, '\t');
        if (t) { *t = 0; if (!strcmp(l, want)) { *size = (off_t)strtoul(t + 1, NULL, 10); return 0; } }
        if (!e) break;
        l = e + 1;
    }
    klog("%s is not in the KURONO root (%ld bytes of listing)", want, got);
    return -1;
}

static int clip_open(Clip* c, const char* path) {
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    if (!strncmp(path, KWP_ROOT_PREFIX, strlen(KWP_ROOT_PREFIX))) {
        if (root_lookup(path, c->name83, &c->size)) return -1;
        c->root = 1;
    } else {
        c->fd = open(path, O_RDONLY | O_CLOEXEC);
        if (c->fd < 0) return -1;
        struct stat st;
        if (fstat(c->fd, &st) != 0) goto bad;
        c->size = st.st_size;
    }
    if (clip_pread(c, &c->h, sizeof c->h, 0) != (ssize_t)sizeof c->h) { klog("%s: header read failed", path); goto bad; }
    if (memcmp(&c->h.magic, "KVID", 4) || c->h.version != 1 || !c->h.frame_count || !c->h.width || !c->h.height ||
        c->h.width > 8192 || c->h.height > 8192 || c->h.frame_count > 2000000u || c->h.index_count < c->h.frame_count) {
        klog("%s: not a kvid v1 header", path); goto bad;
    }
    if (!c->h.fps_num || !c->h.fps_den) { c->h.fps_num = 30; c->h.fps_den = 1; }
    size_t ib = (size_t)c->h.frame_count * sizeof(KvidIdx);
    if ((uint64_t)c->h.index_offset + ib > (uint64_t)c->size) { klog("%s: index past the end (size %ld)", path, (long)c->size); goto bad; }
    c->idx = (KvidIdx*)malloc(ib);
    ssize_t ir = c->idx ? clip_pread(c, c->idx, ib, c->h.index_offset) : -2;
    if (ir != (ssize_t)ib) { klog("%s: index read %ld of %lu", path, (long)ir, (unsigned long)ib); goto bad; }
    return 0;
bad:
    if (c->fd >= 0) close(c->fd);
    free(c->idx);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    return -1;
}
static void clip_close(Clip* c) {
    if (c->fd >= 0) close(c->fd);
    free(c->idx);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}
// decode frame f into rgba (stb's buffer, kw_free it); *w,*h its size
static uint8_t* clip_decode(const Clip* c, uint32_t f, uint8_t** jbuf, size_t* jcap, int* w, int* h) {
    if (f >= c->h.frame_count) return NULL;
    const KvidIdx* e = &c->idx[f];
    if (!e->video_size || e->video_size > (64u << 20) || (uint64_t)e->offset + e->video_size > (uint64_t)c->size) return NULL;
    if (*jcap < e->video_size) {
        free(*jbuf);
        *jcap = e->video_size + 65536;
        *jbuf = (uint8_t*)malloc(*jcap);
        if (!*jbuf) { *jcap = 0; return NULL; }
    }
    if (clip_pread(c, *jbuf, e->video_size, e->offset) != (ssize_t)e->video_size) return NULL;
    int comp = 0;
    return stbi_load_from_memory(*jbuf, (int)e->video_size, w, h, &comp, 4);
}

// scaler: bilinear, centre-aligned, two packed lanes per multiply
// same lane trick as media/video_scale.h: red+blue in 0x00ff00ff, green apart.
// the source is rgba bytes, the output 0xaarrggbb words.
typedef struct {
    int dx, dy, dw, dh;      // destination rect inside the ring picture
    int cx, cy, cw, ch;      // source crop
    int copy;                // 1:1, just swizzle
    uint32_t* xmap;          // per destination column: (src x << 8) | weight
} Fit;

static void fit_build(Fit* f, int W, int H, int w, int h, int mode) {
    free(f->xmap);
    memset(f, 0, sizeof(*f));
    f->dx = 0; f->dy = 0; f->dw = w; f->dh = h;
    f->cx = 0; f->cy = 0; f->cw = W; f->ch = H;
    if (mode == KWP_FIT_FILL) {
        if ((int64_t)W * h > (int64_t)H * w) { f->cw = (int)(((int64_t)H * w + h / 2) / h); f->cx = (W - f->cw) / 2; }
        else { f->ch = (int)(((int64_t)W * h + w / 2) / w); f->cy = (H - f->ch) / 2; }
    } else if (mode == KWP_FIT_FIT) {
        if ((int64_t)W * h > (int64_t)H * w) { f->dh = (int)(((int64_t)w * H + W / 2) / W); f->dy = (h - f->dh) / 2; }
        else { f->dw = (int)(((int64_t)h * W + H / 2) / H); f->dx = (w - f->dw) / 2; }
    } else if (mode == KWP_FIT_CENTER) {
        f->cw = W < w ? W : w; f->ch = H < h ? H : h;
        f->cx = (W - f->cw) / 2; f->cy = (H - f->ch) / 2;
        f->dw = f->cw; f->dh = f->ch;
        f->dx = (w - f->dw) / 2; f->dy = (h - f->dh) / 2;
    }
    if (f->cw < 1) f->cw = 1;
    if (f->ch < 1) f->ch = 1;
    if (f->dw < 1) f->dw = 1;
    if (f->dh < 1) f->dh = 1;
    f->copy = (f->cw == f->dw && f->ch == f->dh);
    f->xmap = (uint32_t*)malloc((size_t)f->dw * 4u);
    if (!f->xmap) return;
    // source x of the centre of column i: cx + (i + .5) * cw / dw - .5, 24.8 fixed
    for (int i = 0; i < f->dw; i++) {
        int64_t q = ((int64_t)(2 * i + 1) * f->cw * 256) / (2 * f->dw) - 128;
        if (q < 0) q = 0;
        int sx = (int)(q >> 8), fx = (int)(q & 255);
        if (sx >= f->cw - 1) { sx = f->cw - 1; fx = 0; }
        f->xmap[i] = ((uint32_t)(f->cx + sx) << 8) | (uint32_t)fx;
    }
}

static void scale_into(const Fit* f, const uint8_t* src, int W, uint32_t* dst, int w, int h, uint32_t bg) {
    // bars (fit / center)
    for (int y = 0; y < h; y++) {
        uint32_t* row = dst + (size_t)y * w;
        if (y < f->dy || y >= f->dy + f->dh) { for (int x = 0; x < w; x++) row[x] = bg; continue; }
        for (int x = 0; x < f->dx; x++) row[x] = bg;
        for (int x = f->dx + f->dw; x < w; x++) row[x] = bg;
    }
    const uint32_t L = 0x00FF00FFu;
    if (f->copy) {
        for (int j = 0; j < f->dh; j++) {
            const uint32_t* s = (const uint32_t*)(src + ((size_t)(f->cy + j) * W + f->cx) * 4);
            uint32_t* d = dst + (size_t)(f->dy + j) * w + f->dx;
            for (int i = 0; i < f->dw; i++) {
                uint32_t p = s[i];
                d[i] = 0xFF000000u | ((p & 0xFFu) << 16) | (p & 0xFF00u) | ((p >> 16) & 0xFFu);
            }
        }
        return;
    }
    // separable: blend the two source rows over the crop first (contiguous
    // bytes, the compiler vectorises it), then two taps per output pixel from
    // that row. about a third of the work of four taps per pixel.
    static __thread uint8_t* t_row = NULL;
    static __thread int t_row_cap = 0;
    if (t_row_cap < f->cw * 4 + 8) {
        free(t_row);
        t_row_cap = f->cw * 4 + 8;
        t_row = (uint8_t*)malloc((size_t)t_row_cap);
        if (!t_row) { t_row_cap = 0; return; }
    }
    const int cb = f->cw * 4;
    int last_sy = -1, last_fy = -1;
    for (int j = 0; j < f->dh; j++) {
        int64_t q = ((int64_t)(2 * j + 1) * f->ch * 256) / (2 * f->dh) - 128;
        if (q < 0) q = 0;
        int sy = (int)(q >> 8), fy = (int)(q & 255);
        if (sy >= f->ch - 1) { sy = f->ch - 1; fy = 0; }
        int sy1 = sy + 1 < f->ch ? sy + 1 : sy;
        if (sy != last_sy || fy != last_fy) {
            const uint8_t* r0 = src + ((size_t)(f->cy + sy) * W + f->cx) * 4;
            const uint8_t* r1 = src + ((size_t)(f->cy + sy1) * W + f->cx) * 4;
            const unsigned w1 = (unsigned)fy, w0 = 256u - w1;
            if (fy == 0) memcpy(t_row, r0, (size_t)cb);
            else {
                int k = 0;
                const __m128i zz = _mm_setzero_si128();
                const __m128i W0 = _mm_set1_epi16((short)w0), W1 = _mm_set1_epi16((short)w1);
                for (; k + 16 <= cb; k += 16) {
                    __m128i a = _mm_loadu_si128((const __m128i*)(r0 + k)), b = _mm_loadu_si128((const __m128i*)(r1 + k));
                    __m128i lo = _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(a, zz), W0),
                                                              _mm_mullo_epi16(_mm_unpacklo_epi8(b, zz), W1)), 8);
                    __m128i hi = _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(a, zz), W0),
                                                              _mm_mullo_epi16(_mm_unpackhi_epi8(b, zz), W1)), 8);
                    _mm_storeu_si128((__m128i*)(t_row + k), _mm_packus_epi16(lo, hi));
                }
                for (; k < cb; k++) t_row[k] = (uint8_t)((r0[k] * w0 + r1[k] * w1) >> 8);
            }
            last_sy = sy; last_fy = fy;
        }
        const uint32_t* p = (const uint32_t*)t_row;
        uint32_t* d = dst + (size_t)(f->dy + j) * w + f->dx;
        const uint32_t lastx = (uint32_t)(f->cw - 1);
        // four output pixels per step in 16-bit lanes: a*(256-w) + b*w <= 65280
        // fits, so the unsigned mullo/add never wrap.
        int i = 0;
        const __m128i z = _mm_setzero_si128();
        const __m128i k256 = _mm_set1_epi16(256);
        const __m128i mrb = _mm_set1_epi32(0x00FF00FF), mg = _mm_set1_epi32(0x0000FF00), ma = _mm_set1_epi32((int)0xFF000000u);
        for (; i + 4 <= f->dw; i += 4) {
            uint32_t m0 = f->xmap[i], m1 = f->xmap[i + 1], m2 = f->xmap[i + 2], m3 = f->xmap[i + 3];
            uint32_t s0 = (m0 >> 8) - (uint32_t)f->cx, s1 = (m1 >> 8) - (uint32_t)f->cx;
            uint32_t s2 = (m2 >> 8) - (uint32_t)f->cx, s3 = (m3 >> 8) - (uint32_t)f->cx;
            uint32_t t0 = s0 < lastx ? s0 + 1 : s0, t1 = s1 < lastx ? s1 + 1 : s1;
            uint32_t t2 = s2 < lastx ? s2 + 1 : s2, t3 = s3 < lastx ? s3 + 1 : s3;
            __m128i A = _mm_set_epi32((int)p[s3], (int)p[s2], (int)p[s1], (int)p[s0]);
            __m128i B = _mm_set_epi32((int)p[t3], (int)p[t2], (int)p[t1], (int)p[t0]);
            short w0 = (short)(m0 & 255), w1 = (short)(m1 & 255), w2 = (short)(m2 & 255), w3 = (short)(m3 & 255);
            __m128i Wl = _mm_set_epi16(w1, w1, w1, w1, w0, w0, w0, w0);
            __m128i Wh = _mm_set_epi16(w3, w3, w3, w3, w2, w2, w2, w2);
            __m128i Al = _mm_unpacklo_epi8(A, z), Ah = _mm_unpackhi_epi8(A, z);
            __m128i Bl = _mm_unpacklo_epi8(B, z), Bh = _mm_unpackhi_epi8(B, z);
            __m128i Rl = _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(Al, _mm_sub_epi16(k256, Wl)), _mm_mullo_epi16(Bl, Wl)), 8);
            __m128i Rh = _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(Ah, _mm_sub_epi16(k256, Wh)), _mm_mullo_epi16(Bh, Wh)), 8);
            __m128i R = _mm_packus_epi16(Rl, Rh);                       // rgba bytes
            __m128i rb = _mm_and_si128(R, mrb);
            rb = _mm_or_si128(_mm_slli_epi32(rb, 16), _mm_srli_epi32(rb, 16));   // r <-> b
            __m128i o = _mm_or_si128(_mm_or_si128(rb, _mm_and_si128(R, mg)), ma);
            _mm_storeu_si128((__m128i*)(d + i), o);
        }
        for (; i < f->dw; i++) {
            uint32_t m = f->xmap[i];
            uint32_t sx = (m >> 8) - (uint32_t)f->cx, wx1 = m & 0xFFu, wx0 = 256u - wx1;
            uint32_t sx1 = sx < lastx ? sx + 1 : sx;
            uint32_t a = p[sx], b = p[sx1];
            uint32_t rb = (((a & L) * wx0 + (b & L) * wx1) >> 8) & L;
            uint32_t g = ((((a >> 8) & 0xFFu) * wx0 + ((b >> 8) & 0xFFu) * wx1) >> 8) & 0xFFu;
            d[i] = 0xFF000000u | ((rb & 0xFFu) << 16) | (g << 8) | (rb >> 16);
        }
    }
}

// sources: a byte range reader over a vfs file, a KURONO root file or a
// file on the windows ntfs volume (we:<id> items)
typedef struct Src {
    int kind;                 // 0 fd, 1 KURONO root, 2 ntfs
    int fd;
    char name83[12];
    kwn_vol* vol;
    kwn_file nf;
    uint64_t size;
} Src;

static ssize_t src_pread(const Src* s, void* buf, size_t len, uint64_t off) {
    if (off >= s->size) return 0;
    if (len > s->size - off) len = (size_t)(s->size - off);
    if (s->kind == 0) return pread(s->fd, buf, len, (off_t)off);
    if (s->kind == 2) return kwn_pread(s->vol, &s->nf, buf, len, off);
    touch(buf, len);
    size_t done = 0;
    while (done < len) {
        size_t n = len - done > (512u << 10) ? (512u << 10) : len - done;
        long r = kwp(KWP_OP_READ, (unsigned long)s->name83, (unsigned long)(off + done), n, (unsigned long)((uint8_t*)buf + done));
        if (r <= 0) return done ? (ssize_t)done : -1;
        done += (size_t)r;
    }
    return (ssize_t)done;
}
static void src_close(Src* s) { if (s->kind == 0 && s->fd >= 0) close(s->fd); s->fd = -1; s->kind = -1; }

// mp4: the box walk for the remux and the frame rate
// most wallpaper mp4s keep their index (moov) after the media data, and ffmpeg
// cannot seek a pipe. the feeder streams [boxes before mdat] [moov, every chunk
// offset moved by the moov's size] [mdat and the rest]: the same file with the
// index first, built on the fly from a read-only source.
static uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static uint64_t be64(const uint8_t* p) { return ((uint64_t)be32(p) << 32) | be32(p + 4); }
static void wbe32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void wbe64(uint8_t* p, uint64_t v) { wbe32(p, (uint32_t)(v >> 32)); wbe32(p + 4, (uint32_t)v); }

typedef struct { uint64_t off, size; char type[5]; } Box;
typedef struct {
    Box top[32]; int ntop;
    int imoov, imdat;
    uint8_t* moov; uint64_t moov_size;   // possibly patched copy
    int moved;                           // moov goes in front of mdat
    uint32_t fps_milli;                  // video track rate, 0 unknown
    uint32_t dur_ms;
    int vw, vh;
} Mp4Plan;

// walk moov: patch stco/co64 by delta (when delta != 0), read the video track's
// rate and size. false on a malformed or unsupported index.
static int mp4_walk(uint8_t* p, uint64_t n, int64_t delta, Mp4Plan* pl, int depth, int* is_video, uint32_t* ts, uint64_t* dur, uint32_t* count) {
    uint64_t o = 0;
    if (depth > 8) return 0;
    while (o + 8 <= n) {
        uint64_t sz = be32(p + o); uint64_t hl = 8;
        if (sz == 1) { if (o + 16 > n) return 0; sz = be64(p + o + 8); hl = 16; }
        else if (sz == 0) sz = n - o;
        if (sz < hl || sz > n - o) return 0;   // no u64 wrap
        const uint8_t* t = p + o + 4;
        uint8_t* b = p + o + hl; uint64_t bl = sz - hl;
        if (!memcmp(t, "trak", 4)) {
            int v = 0; uint32_t tts = 0; uint64_t td = 0; uint32_t tc = 0;
            if (!mp4_walk(b, bl, delta, pl, depth + 1, &v, &tts, &td, &tc)) return 0;
            if (v && tts && td && tc && !pl->fps_milli) {
                pl->fps_milli = (uint32_t)((uint64_t)tc * tts * 1000u / td);
                pl->dur_ms = (uint32_t)(td * 1000u / tts);
            }
        } else if (!memcmp(t, "mdia", 4) || !memcmp(t, "minf", 4) || !memcmp(t, "stbl", 4)) {
            if (!mp4_walk(b, bl, delta, pl, depth + 1, is_video, ts, dur, count)) return 0;
        } else if (!memcmp(t, "hdlr", 4) && bl >= 12) {
            if (!memcmp(b + 8, "vide", 4) && is_video) *is_video = 1;
        } else if (!memcmp(t, "mdhd", 4) && bl >= 24 && ts) {
            if (b[0] == 1 && bl >= 32) { *ts = be32(b + 20); *dur = be64(b + 24); }
            else { *ts = be32(b + 12); *dur = be32(b + 16); }
        } else if (!memcmp(t, "stsz", 4) && bl >= 12 && count) {
            *count = be32(b + 8);
        } else if (!memcmp(t, "tkhd", 4) && bl >= 84) {
            uint64_t wo = b[0] == 1 ? 88 : 76;
            if (bl >= wo + 8 && is_video) { pl->vw = (int)(be32(b + wo) >> 16); pl->vh = (int)(be32(b + wo + 4) >> 16); }
        } else if (!memcmp(t, "stco", 4) && bl >= 8) {
            uint32_t ne = be32(b + 4);
            if ((uint64_t)ne * 4 + 8 > bl) return 0;
            if (delta) for (uint32_t i = 0; i < ne; i++) {
                uint64_t v = (uint64_t)be32(b + 8 + 4 * i) + (uint64_t)delta;
                if (v > 0xFFFFFFFFull) return 0;   // would need co64: rare, refuse
                wbe32(b + 8 + 4 * i, (uint32_t)v);
            }
        } else if (!memcmp(t, "co64", 4) && bl >= 8) {
            uint32_t ne = be32(b + 4);
            if ((uint64_t)ne * 8 + 8 > bl) return 0;
            if (delta) for (uint32_t i = 0; i < ne; i++) wbe64(b + 8 + 8 * i, be64(b + 8 + 8 * i) + (uint64_t)delta);
        }
        o += sz;
    }
    return 1;
}

static int mp4_plan(const Src* s, Mp4Plan* pl) {
    memset(pl, 0, sizeof(*pl));
    pl->imoov = pl->imdat = -1;
    uint64_t o = 0;
    uint8_t h[16];
    while (o + 8 <= s->size && pl->ntop < 32) {
        if (src_pread(s, h, 16, o) < 8) return -1;
        uint64_t sz = be32(h), hl = 8;
        if (sz == 1) { sz = be64(h + 8); hl = 16; }
        else if (sz == 0) sz = s->size - o;
        if (sz < hl || sz > s->size - o) break;   // a truncated tail: stop there, no wrap
        Box* b = &pl->top[pl->ntop];
        b->off = o; b->size = sz; memcpy(b->type, h + 4, 4); b->type[4] = 0;
        if (!memcmp(b->type, "moov", 4) && pl->imoov < 0) pl->imoov = pl->ntop;
        if (!memcmp(b->type, "mdat", 4) && pl->imdat < 0) pl->imdat = pl->ntop;
        pl->ntop++;
        o += sz;
    }
    if (pl->imoov < 0 || pl->imdat < 0) return -1;
    Box* mv = &pl->top[pl->imoov];
    if (mv->size > (64u << 20)) return -1;
    pl->moov = (uint8_t*)malloc(mv->size);
    if (!pl->moov || src_pread(s, pl->moov, mv->size, mv->off) != (ssize_t)mv->size) return -1;
    pl->moov_size = mv->size;
    pl->moved = pl->imoov > pl->imdat;
    // moov's own header is 8 or 16 bytes; walk its body
    uint64_t hl = be32(pl->moov) == 1 ? 16 : 8;
    if (!mp4_walk(pl->moov + hl, mv->size - hl, pl->moved ? (int64_t)mv->size : 0, pl, 0, NULL, NULL, NULL, NULL)) return -1;
    return 0;
}

// write the reordered stream to fd until it ends or the reader goes away
static int write_all(int fd, const uint8_t* p, size_t n) {
    while (n) { ssize_t w = write(fd, p, n); if (w < 0 && errno == EINTR) continue; if (w <= 0) return -1; p += w; n -= (size_t)w; }
    return 0;
}
static int feed_range(const Src* s, int fd, uint64_t off, uint64_t len, uint8_t* buf, size_t cap, volatile int* stop) {
    while (len && !*stop) {
        size_t n = len > cap ? cap : (size_t)len;
        ssize_t r = src_pread(s, buf, n, off);
        if (r <= 0) return -1;
        if (write_all(fd, buf, (size_t)r)) return -1;
        off += (uint64_t)r; len -= (uint64_t)r;
    }
    return 0;
}

// a video source: ffmpeg decodes, we read raw pictures
typedef struct Video {
    Src src;
    Mp4Plan plan;
    int out_w, out_h, fit;
    uint32_t F;               // pictures per second ffmpeg emits
    pid_t pid;
    int rfd;                  // ffmpeg's stdout
    pthread_t feeder; int feeder_on; int wfd;
    volatile int stop_feed;
    uint64_t got;             // pictures read in this pass
    uint64_t loop_base;       // pictures of the earlier passes
    uint64_t loops;
    uint32_t* last; int have_last;
    int last_status;          // ffmpeg's wait status, for the log
    int last_touched;
    uint64_t slips;
    int fails;
} Video;

static void* feeder_main(void* arg) {
    Video* V = (Video*)arg;
    const Mp4Plan* pl = &V->plan;
    size_t cap = 256u << 10;
    uint8_t* buf = (uint8_t*)malloc(cap);
    if (buf) {
        int ok = 1;
        if (pl->moved) {
            for (int i = 0; i < pl->ntop && ok && !V->stop_feed; i++) {
                if (i == pl->imoov) continue;
                if (i == pl->imdat && write_all(V->wfd, pl->moov, (size_t)pl->moov_size)) { ok = 0; break; }
                if (feed_range(&V->src, V->wfd, pl->top[i].off, pl->top[i].size, buf, cap, &V->stop_feed)) ok = 0;
            }
        } else {
            for (int i = 0; i < pl->ntop && ok && !V->stop_feed; i++)
                if (feed_range(&V->src, V->wfd, pl->top[i].off, pl->top[i].size, buf, cap, &V->stop_feed)) ok = 0;
        }
        free(buf);
    }
    close(V->wfd);
    V->wfd = -1;
    return NULL;
}

static void video_stop_pass(Video* V) {
    if (V->pid > 0) {
        int st = 0;
        if (waitpid(V->pid, &st, WNOHANG) == V->pid) { V->last_status = st | 0x10000; V->pid = -1; }   // it ended by itself
        else kill(V->pid, SIGKILL);
    }
    if (V->rfd >= 0) { close(V->rfd); V->rfd = -1; }
    if (V->feeder_on) { V->stop_feed = 1; pthread_join(V->feeder, NULL); V->feeder_on = 0; }
    if (V->pid > 0) { int st = 0; waitpid(V->pid, &st, 0); V->last_status = st; V->pid = -1; }
    V->got = 0; V->have_last = 0;
}

static int video_start_pass(Video* V) {
    int pin[2], pout[2];
    if (pipe2(pin, O_CLOEXEC)) return -1;
    if (pipe2(pout, O_CLOEXEC)) { close(pin[0]); close(pin[1]); return -1; }
    char sz[64], vf[256];
    snprintf(sz, sizeof sz, "%d:%d", V->out_w, V->out_h);
    // fit modes as filters: fill = cover + crop, fit = contain + pad
    if (V->fit == KWP_FIT_FILL)
        snprintf(vf, sizeof vf, "fps=%u,scale=%s:force_original_aspect_ratio=increase:flags=bilinear,crop=%s", V->F, sz, sz);
    else if (V->fit == KWP_FIT_FIT || V->fit == KWP_FIT_CENTER)
        snprintf(vf, sizeof vf, "fps=%u,scale=%s:force_original_aspect_ratio=decrease:flags=bilinear,pad=%s:(ow-iw)/2:(oh-ih)/2:black", V->F, sz, sz);
    else
        snprintf(vf, sizeof vf, "fps=%u,scale=%s:flags=bilinear", V->F, sz);
    char* argv[] = { "ffmpeg", "-hide_banner", "-loglevel", "error", "-nostdin", "-threads", "2",
                     "-f", "mp4", "-i", "pipe:0", "-an", "-vf", vf,
                     "-f", "rawvideo", "-pix_fmt", "bgra", "pipe:1", NULL };
    char* envp[] = { "PATH=/usr/bin:/bin", NULL };
    pid_t pid = fork();
    if (pid == 0) {
        dup2(pin[0], 0); dup2(pout[1], 1);
        const char* ff = getenv("KWP_FFMPEG");   // host harness only
        // the kernel registers it at the kvfs /usr/bin, which is the canonical
        // /kurono/linux/compat/bin; a linux process's /usr/bin maps to /system/bin
        execve(ff ? ff : "/kurono/linux/compat/bin/ffmpeg", argv, envp);
        execve("/usr/bin/ffmpeg", argv, envp);
        _exit(100 + (errno & 63));   // exec failed: errno in the status
    }
    close(pin[0]); close(pout[1]);
    if (pid < 0) { close(pin[1]); close(pout[0]); return -1; }
    V->pid = pid; V->rfd = pout[0]; V->wfd = pin[1];
    V->stop_feed = 0; V->got = 0;
    if (pthread_create(&V->feeder, NULL, feeder_main, V) != 0) { close(V->wfd); V->wfd = -1; video_stop_pass(V); return -1; }
    V->feeder_on = 1;
    return 0;
}

static int g_read_err = 0;
static long g_read_ret = 0;
static int read_full(int fd, uint8_t* p, size_t n) {
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { g_read_err = errno; g_read_ret = (long)r; return -1; }
        p += r; n -= (size_t)r;
    }
    return 0;
}

// the picture for clip time cus into dst: skip forward in the stream, reuse
// the last one when the clock did not move a whole picture (drift, caps), and
// start the next pass at the end of the file (the loop).
static int video_produce(Video* V, uint64_t cus, uint32_t* dst, int hold) {
    size_t fb = (size_t)V->out_w * V->out_h * 4u;
    uint64_t want = (cus * V->F + 500000ull) / 1000000ull;
    for (int guard = 0; guard < 4; guard++) {
        if (want < V->loop_base) want = V->loop_base;   // an epoch went back
        uint64_t local = want - V->loop_base;
        if (V->have_last && V->got && local + 1 == V->got) { memcpy(dst, V->last, fb); return 1; }
        // no held copy of a picture already passed: the next one will do
        if (V->got > local) local = V->got;
        // behind by more than a couple of pictures (decode slower than the
        // clip): let the video time slip rather than decode and drop pictures
        // to catch up, which only falls further behind
        if (V->rfd >= 0 && local > V->got + 2) { V->loop_base += local - V->got; local = V->got; V->slips++; }
        if (V->rfd < 0 && video_start_pass(V)) return 0;
        while (V->got <= local) {
            uint8_t* to = V->got == local ? (uint8_t*)dst : (uint8_t*)V->last;
            if (!to) to = (uint8_t*)dst;
            if (to == (uint8_t*)V->last && !V->last_touched) { touch(V->last, fb); V->last_touched = 1; }
            if (read_full(V->rfd, to, fb)) break;
            V->got++;
            if (V->got - 1 == local) {
                // keep a copy only when the clock steps slower than the stream
                if (hold && V->last) { memcpy(V->last, dst, fb); V->have_last = 1; }
                else V->have_last = 0;
                return 1;
            }
        }
        // end of this pass: the clip is V->got pictures long
        uint64_t len = V->got;
        if (getenv("KWP_DEBUG")) fprintf(stderr, "pass end got=%lu want=%lu local=%lu base=%lu\n", (unsigned long)V->got, (unsigned long)want, (unsigned long)local, (unsigned long)V->loop_base);
        video_stop_pass(V);
        if (len == 0) {   // ffmpeg produced nothing
            if (V->fails++ < 3) klog("ffmpeg pass gave no picture: wait status 0x%x read=%ld errno=%d", V->last_status, g_read_ret, g_read_err);
            return 0;
        }
        V->loops++;
        V->loop_base += len;
        // a clock far ahead (long pause) wraps instead of decoding whole passes
        if (want >= V->loop_base + len) want = V->loop_base + (want - V->loop_base) % len;
    }
    return 0;
}

static void video_close(Video* V) {
    if (!V) return;
    video_stop_pass(V);
    src_close(&V->src);
    free(V->plan.moov);
    free(V->last);
    free(V);
}

// a wallpaper engine driver that reads the steam library from an ntfs volume. there
// is no ntfs driver, so the reader accesses the block device read-only and probes
// partitions for the workshop folder of app 431960.
static const char* kWsRoots[] = {
    "/Program Files (x86)/Steam/steamapps/workshop/content/431960",
    "/Program Files/Steam/steamapps/workshop/content/431960",
    "/SteamLibrary/steamapps/workshop/content/431960",
    "/Steam/steamapps/workshop/content/431960",
    "/Games/Steam/steamapps/workshop/content/431960", NULL,
};
static const char* kWeApps[] = {
    "/Program Files (x86)/Steam/steamapps/common/wallpaper_engine",
    "/Program Files/Steam/steamapps/common/wallpaper_engine",
    "/SteamLibrary/steamapps/common/wallpaper_engine", NULL,
};
typedef struct {
    int tried, ok;
    int fd;
    kwn_vol* vol;
    char dev[32];
    char ws[200];      // workshop content dir on the volume
    char app[200];     // wallpaper engine's install dir ("" when on another drive)
} WinLib;
static WinLib g_win;
static pthread_mutex_t g_win_mu = PTHREAD_MUTEX_INITIALIZER;

// the volume is read through SYS_KWP_CALL (KWP_OP_DISKREAD): partition tables
// and NTFS volumes only, 64-bit offsets.
typedef struct { int dev; uint64_t part_off; } WinCtx;
static long win_kread(void* ctx, void* buf, unsigned long len, unsigned long long off) {
    const WinCtx* c = (const WinCtx*)ctx;
    touch(buf, len);
    unsigned long done = 0;
    while (done < len) {
        unsigned long n = len - done > (1ul << 20) ? (1ul << 20) : len - done;
        long r = kwp(KWP_OP_DISKREAD, (unsigned long)c->dev | (n << 8), c->part_off, off + done, (unsigned long)((uint8_t*)buf + done));
        if (r <= 0) return done ? (long)done : -1;
        done += (unsigned long)r;
        if ((unsigned long)r < n) break;
    }
    return (long)done;
}

static uint64_t le64(const uint8_t* p) { uint64_t v = 0; for (int k = 7; k >= 0; k--) v = (v << 8) | p[k]; return v; }
static uint32_t le32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

// partition start offsets of one disk (gpt, else mbr primaries)
static int disk_parts(int dev, uint32_t ss, uint64_t* offs, int max) {
    static uint8_t t[34 * 4096];
    WinCtx c = { dev, 0 };
    long got = win_kread(&c, t, 34ul * ss, 0);
    if (got < (long)(2 * ss)) return 0;
    int n = 0;
    if (t[510] != 0x55 || t[511] != 0xAA) return 0;
    if (t[446 + 4] == 0xEE && !memcmp(t + ss, "EFI PART", 8)) {
        uint64_t elba = le64(t + ss + 72);
        uint32_t ne = le32(t + ss + 80), es = le32(t + ss + 84);
        if (es < 128 || es > 512 || elba < 2) return 0;
        for (uint32_t i = 0; i < ne && n < max; i++) {
            if (elba > 33) break;   // outside the 34 sectors read
            uint64_t eo = elba * ss + (uint64_t)i * es;
            if (eo > (uint64_t)got || es > (uint64_t)got - eo) break;
            const uint8_t* e = t + eo;
            int used = 0;
            for (int k = 0; k < 16; k++) used |= e[k];
            uint64_t first = le64(e + 32);
            if (used && first) offs[n++] = first * ss;
        }
    } else {
        for (int i = 0; i < 4 && n < max; i++) {
            const uint8_t* e = t + 446 + 16 * i;
            uint32_t start = le32(e + 8);
            if (e[4] && e[4] != 0x05 && e[4] != 0x0F && start) offs[n++] = (uint64_t)start * ss;
        }
    }
    return n;
}

static int win_open(void) {
    pthread_mutex_lock(&g_win_mu);
    if (g_win.tried) { int ok = g_win.ok; pthread_mutex_unlock(&g_win_mu); return ok ? 0 : -1; }
    g_win.tried = 1;
    g_win.fd = -1;
    static char dl[2048];
    touch(dl, sizeof dl);
    long got = kwp(KWP_OP_DISKS, (unsigned long)dl, sizeof dl - 1, 0, 0);
    if (got > 0) dl[got] = 0; else dl[0] = 0;
    for (char* l = dl; *l && !g_win.ok; ) {
        char* e = strchr(l, '\n'); if (e) *e = 0;
        int dev = atoi(l);
        char* f1 = strchr(l, '\t'); char* f2 = f1 ? strchr(f1 + 1, '\t') : NULL; char* f3 = f2 ? strchr(f2 + 1, '\t') : NULL;
        uint32_t ss = f3 ? (uint32_t)atoi(f3 + 1) : 512;
        char name[16] = "";
        if (f1 && f2) { int k = (int)(f2 - f1 - 1); if (k > 15) k = 15; memcpy(name, f1 + 1, (size_t)k); name[k] = 0; }
        uint64_t offs[32];
        int np = (ss == 512 || ss == 4096) ? disk_parts(dev, ss, offs, 32) : 0;
        for (int i = 0; i < np && !g_win.ok; i++) {
            WinCtx* ctx = (WinCtx*)malloc(sizeof(WinCtx));
            ctx->dev = dev; ctx->part_off = offs[i];
            char err[96] = "";
            kwn_vol* v = kwn_probe(win_kread, ctx, 0) == 1 ? kwn_open(win_kread, ctx, 0, err, sizeof err) : NULL;
            if (v) {
                kwn_file f;
                for (int r = 0; kWsRoots[r]; r++) {
                    if (kwn_lookup(v, kWsRoots[r], &f) == 0 && f.is_dir) {
                        g_win.ok = 1; g_win.vol = v;
                        snprintf(g_win.dev, sizeof g_win.dev, "%s@%lluM", name, (unsigned long long)(offs[i] >> 20));
                        snprintf(g_win.ws, sizeof g_win.ws, "%s", kWsRoots[r]);
                        for (int a = 0; kWeApps[a]; a++) if (kwn_lookup(v, kWeApps[a], &f) == 0) { snprintf(g_win.app, sizeof g_win.app, "%s", kWeApps[a]); break; }
                        break;
                    }
                }
                if (!g_win.ok) kwn_close(v);
            } else if (err[0]) klog("%s partition at %llu MB: %s", name, (unsigned long long)(offs[i] >> 20), err);
            if (!g_win.ok) free(ctx);
        }
        if (!e) break;
        l = e + 1;
    }
    if (g_win.ok) klog("wallpaper engine library: %s %s%s%s", g_win.dev, g_win.ws, g_win.app[0] ? ", app " : "", g_win.app);
    else klog("no wallpaper engine library on any ntfs partition");
    int ok = g_win.ok;
    pthread_mutex_unlock(&g_win_mu);
    return ok ? 0 : -1;
}

// a whole small file from the volume, NUL terminated
static uint8_t* win_read(const char* path, size_t* len, size_t max) {
    if (win_open()) return NULL;
    kwn_file f;
    if (kwn_lookup(g_win.vol, path, &f) != 0 || f.is_dir || f.size > max) return NULL;
    uint8_t* b = (uint8_t*)malloc((size_t)f.size + 1);
    if (!b) return NULL;
    long r = f.size ? kwn_pread(g_win.vol, &f, b, (unsigned long)f.size, 0) : 0;
    if (r != (long)f.size) { free(b); return NULL; }
    b[f.size] = 0;
    if (len) *len = (size_t)f.size;
    return b;
}

// the value of a top-level string member "key" of a json object (project.json):
// a small scanner that keeps track of depth and strings, \u escapes to utf-8.
static int json_top_str(const char* js, const char* key, char* out, int cap) {
    int depth = 0, klen = (int)strlen(key);
    out[0] = 0;
    for (const char* p = js; *p; p++) {
        if (*p == '{' || *p == '[') { depth++; continue; }
        if (*p == '}' || *p == ']') { depth--; continue; }
        if (*p != '"') continue;
        const char* s = ++p;
        while (*p && *p != '"') { if (*p == '\\' && p[1]) p++; p++; }
        if (!*p) return -1;
        if (depth != 1 || p - s != klen || strncmp(s, key, (size_t)klen)) continue;
        const char* q = p + 1;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        if (*q != ':') continue;
        q++;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        if (*q != '"') return -1;   // not a string
        q++;
        int n = 0;
        while (*q && *q != '"' && n < cap - 4) {
            if (*q == '\\' && q[1]) {
                q++;
                if (*q == 'u' && q[1] && q[2] && q[3] && q[4]) {
                    unsigned c = (unsigned)strtoul((char[5]){ q[1], q[2], q[3], q[4], 0 }, NULL, 16);
                    q += 5;
                    if (c < 0x80) out[n++] = (char)c;
                    else if (c < 0x800) { out[n++] = (char)(0xC0 | (c >> 6)); out[n++] = (char)(0x80 | (c & 63)); }
                    else { out[n++] = (char)(0xE0 | (c >> 12)); out[n++] = (char)(0x80 | ((c >> 6) & 63)); out[n++] = (char)(0x80 | (c & 63)); }
                    continue;
                }
                out[n++] = *q == 'n' ? ' ' : *q == 't' ? ' ' : *q;
                q++;
                continue;
            }
            out[n++] = *q++;
        }
        out[n] = 0;
        return n;
    }
    return -1;
}

typedef struct {
    char id[24];
    char type[16];        // video / scene / web / preset (lower case)
    char title[96];
    char file[160];       // project "file" (inside the item dir; for scenes inside the pkg)
    char preview[96];
    char dep[24];         // a preset's base item
    char dir[240];        // the item dir on the volume
} WeItem;

static int we_item(const char* id, WeItem* it) {
    memset(it, 0, sizeof(*it));
    snprintf(it->id, sizeof it->id, "%s", id);
    snprintf(it->dir, sizeof it->dir, "%s/%s", g_win.ws, id);
    char p[300];
    snprintf(p, sizeof p, "%s/project.json", it->dir);
    char* js = (char*)win_read(p, NULL, 1u << 20);
    if (!js) return -1;
    char* body = js;
    if ((uint8_t)body[0] == 0xEF && (uint8_t)body[1] == 0xBB && (uint8_t)body[2] == 0xBF) body += 3;   // utf-8 bom
    json_top_str(body, "type", it->type, sizeof it->type);
    json_top_str(body, "title", it->title, sizeof it->title);
    json_top_str(body, "file", it->file, sizeof it->file);
    json_top_str(body, "preview", it->preview, sizeof it->preview);
    json_top_str(body, "dependency", it->dep, sizeof it->dep);
    free(js);
    // fields that reach the catalog: a type is letters only, no tab / newline
    // anywhere (an item must not add catalog lines of its own)
    { int k = 0; for (char* c = it->type; *c; c++) { char ch = *c; if (ch >= 'A' && ch <= 'Z') ch += 32; if (ch >= 'a' && ch <= 'z') it->type[k++] = ch; } it->type[k] = 0; }
    for (char* c = it->title; *c; c++) if (*c == '\t' || *c == '\n' || *c == '\r') *c = ' ';
    for (char* c = it->preview; *c; c++) if (*c == '\t' || *c == '\n' || *c == '\r') *c = '_';
    if (!it->type[0] && it->dep[0]) snprintf(it->type, sizeof it->type, "preset");
    return 0;
}

// "we:<id>" or "we:follow" for output `out` -> the item to play (a preset
// resolves to its base item).
static int we_resolve(const char* src, int out, WeItem* it, char* why, int wcap) {
    if (win_open()) { snprintf(why, wcap, "no wallpaper engine library found"); return -1; }
    char id[24] = "";
    const char* a = src + 3;
    if (!strcmp(a, "follow")) {
        if (!g_win.app[0]) { snprintf(why, wcap, "wallpaper engine's install dir not found"); return -1; }
        char p[260];
        snprintf(p, sizeof p, "%s/config.json", g_win.app);
        char* js = (char*)win_read(p, NULL, 4u << 20);
        if (!js) { snprintf(why, wcap, "cannot read wallpaper engine's config.json"); return -1; }
        // selectedwallpapers.MonitorN.file is a windows path into the workshop dir
        char mon[16];
        for (int pass = 0; pass < 2 && !id[0]; pass++) {
            snprintf(mon, sizeof mon, "\"Monitor%d\"", pass ? 0 : out);
            char* m = strstr(js, mon);
            char* f = m ? strstr(m, "\"file\"") : NULL;
            char* w = f ? strstr(f, "431960/") : NULL;
            if (!w) w = f ? strstr(f, "431960\\\\") : NULL;
            if (w && f && w - f < 400) {
                w += 7;
                if (*w == '\\') w++;
                int n = 0;
                while (w[n] >= '0' && w[n] <= '9' && n < 20) { id[n] = w[n]; n++; }
                id[n] = 0;
            }
        }
        free(js);
        if (!id[0]) { snprintf(why, wcap, "config.json selects no workshop item for monitor %d", out); return -1; }
    } else {
        snprintf(id, sizeof id, "%s", a);
        for (const char* c = id; *c; c++) if (*c < '0' || *c > '9') { snprintf(why, wcap, "not a workshop id"); return -1; }
    }
    for (int hop = 0; hop < 3; hop++) {
        if (we_item(id, it)) { snprintf(why, wcap, "workshop item %s not found", id); return -1; }
        if (strcmp(it->type, "preset")) return 0;
        snprintf(id, sizeof id, "%s", it->dep);
    }
    snprintf(why, wcap, "preset chain too long");
    return -1;
}

static int src_open_win(Src* s, const char* path) {
    memset(s, 0, sizeof(*s));
    s->fd = -1;
    if (win_open()) return -1;
    if (kwn_lookup(g_win.vol, path, &s->nf) != 0 || s->nf.is_dir) return -1;
    s->kind = 2; s->vol = g_win.vol; s->size = s->nf.size;
    return 0;
}

// catalog lines for every workshop item
typedef struct { char ids[1024][24]; int n; } WeList;
static int we_list_cb(void* u, const char* name, const kwn_file* f) {
    WeList* l = (WeList*)u;
    if (!f->is_dir || l->n >= 1024 || name[0] < '0' || name[0] > '9') return 0;
    for (const char* c = name; *c; c++) if (*c < '0' || *c > '9') return 0;   // workshop ids are numbers
    snprintf(l->ids[l->n++], 24, "%s", name);
    return 0;
}

// one output's player
enum { SRC_KVID = 0, SRC_VIDEO = 1, SRC_SCENE = 2 };
typedef struct Player {
    int kind;                         // SRC_*
    char we_id[24];                   // the workshop item a we: source resolved to
    kws* scene;                       // SRC_SCENE
    char we_dir[240];
    Video* vid;
    uint32_t fps_milli;
    int out;
    uint32_t src_gen;
    char path[KWP_PATH_MAX];
    int w, h, fit;
    uint32_t bg;
    Clip clip;
    int mfd;
    uint8_t* map;
    size_t map_size;
    struct kwp_ring* ring;
    int nslots;
    pthread_mutex_t mu;
    uint64_t next_idx;
    uint32_t my_epoch;
    int claimed[KWP_MAX_SLOTS];
    volatile int stop;
    pthread_t th[4];
    int nth;
    // stats
    volatile uint64_t dec_us, scale_us;
    volatile uint32_t dec_n;
    uint64_t t_stat;
} Player;

static Player* g_pl[KWP_MAX_OUT];

static int seq_read(struct kwp_ring* R, uint32_t* ep, uint64_t* clock, uint64_t* shown,
                    uint64_t* bidx, uint64_t* cbase, uint64_t* cstep, uint32_t* paused) {
    for (int tries = 0; tries < 64; tries++) {
        uint32_t s1 = __atomic_load_n(&R->k_seq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) { sched_yield(); continue; }
        *ep = R->k_epoch; *clock = R->k_clock; *shown = R->k_shown;
        *bidx = R->k_base_idx; *cbase = R->k_clip_base_us; *cstep = R->k_clip_step_us; *paused = R->k_paused;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&R->k_seq, __ATOMIC_ACQUIRE) == s1) return 1;
    }
    return 0;
}

static void* worker(void* arg) {
    Player* P = (Player*)arg;
    struct kwp_ring* R = P->ring;
    uint8_t* jbuf = NULL; size_t jcap = 0;
    uint8_t* rgba = NULL; int rw = 0, rh = 0; int64_t rgba_f = -1;   // last decoded clip frame
    Fit fit; memset(&fit, 0, sizeof fit);                            // this worker's own table
    int fit_W = 0, fit_H = 0;
    while (!P->stop) {
        uint32_t ep, paused; uint64_t clock, shown, bidx, cbase, cstep;
        if (!seq_read(R, &ep, &clock, &shown, &bidx, &cbase, &cstep, &paused) || ep == 0) { sleep_ms(4); continue; }
        int s = -1; uint64_t idx = 0;
        pthread_mutex_lock(&P->mu);
        if (ep != P->my_epoch) { P->my_epoch = ep; P->next_idx = shown == ~0ull ? clock : clock + 1; }
        if (shown != ~0ull && P->next_idx <= clock) {
            R->d_drops += (uint32_t)(clock + 1 - P->next_idx);
            P->next_idx = clock + 1;
        }
        if (P->next_idx <= clock + (uint64_t)(P->nslots - 1) || shown == ~0ull) {
            for (int k = 0; k < P->nslots; k++) {
                if (P->claimed[k]) continue;
                if (__atomic_load_n(&R->slot[k].state, __ATOMIC_ACQUIRE) != KWP_FREE) continue;
                s = k; break;
            }
            if (shown == ~0ull && P->next_idx > clock) s = -1;   // the still first, once
        }
        if (s >= 0) {
            P->claimed[s] = 1;
            __atomic_store_n(&R->slot[s].state, (uint32_t)KWP_WRITING, __ATOMIC_RELEASE);
            idx = P->next_idx++;
        }
        pthread_mutex_unlock(&P->mu);
        if (s < 0) { sleep_ms(paused ? 20 : 2); continue; }

        uint64_t cus = cbase + (idx - bidx) * cstep;
        if (P->kind == SRC_VIDEO || P->kind == SRC_SCENE) {
            uint64_t tv0 = now_us();
            int vok = P->kind == SRC_SCENE
                ? kws_render(P->scene, (double)cus / 1e6, (uint32_t*)(P->map + R->slot_off[s])) == 0
                : video_produce(P->vid, cus, (uint32_t*)(P->map + R->slot_off[s]), cstep * P->vid->F < 1000000ull);
            __atomic_add_fetch(&P->dec_us, now_us() - tv0, __ATOMIC_RELAXED);
            __atomic_add_fetch(&P->dec_n, 1u, __ATOMIC_RELAXED);
            pthread_mutex_lock(&P->mu);
            P->claimed[s] = 0;
            if (vok) {
                R->slot[s].idx = idx; R->slot[s].epoch = ep;
                __atomic_store_n(&R->slot[s].state, (uint32_t)KWP_READY, __ATOMIC_RELEASE);
                R->d_frames++;
            } else __atomic_store_n(&R->slot[s].state, (uint32_t)KWP_FREE, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&P->mu);
            if (!vok) {
                // a clip ffmpeg cannot decode: after a few empty passes report the
                // source as failed instead of re-spawning ffmpeg forever
                if (P->kind == SRC_VIDEO && P->vid->fails >= 5) {
                    klog("out%d: %s: ffmpeg gave no picture %d times, giving up", P->out, P->path, P->vid->fails);
                    kwp(KWP_OP_FAIL, (unsigned long)P->out, P->src_gen, 0, 0);
                    while (!P->stop) sleep_ms(100);
                    break;
                }
                sleep_ms(200);
            }
            continue;
        }
        // clip frame for this timeline index
        uint64_t fr = cus * P->clip.h.fps_num / (1000000ull * P->clip.h.fps_den);
        uint32_t f = (uint32_t)(fr % P->clip.h.frame_count);
        uint64_t t0 = now_us();
        if ((int64_t)f != rgba_f || !rgba) {
            if (rgba) kw_free(rgba);
            rgba = clip_decode(&P->clip, f, &jbuf, &jcap, &rw, &rh);
            rgba_f = rgba ? (int64_t)f : -1;
        }
        uint64_t t1 = now_us();
        int ok = 0;
        if (rgba) {
            if (fit_W != rw || fit_H != rh) { fit_build(&fit, rw, rh, P->w, P->h, P->fit); fit_W = rw; fit_H = rh; }
            if (fit.xmap) {
                scale_into(&fit, rgba, rw, (uint32_t*)(P->map + R->slot_off[s]), P->w, P->h, P->bg);
                ok = 1;
            }
        }
        uint64_t t2 = now_us();
        __atomic_add_fetch(&P->dec_us, t1 - t0, __ATOMIC_RELAXED);
        __atomic_add_fetch(&P->scale_us, t2 - t1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&P->dec_n, 1u, __ATOMIC_RELAXED);
        pthread_mutex_lock(&P->mu);
        P->claimed[s] = 0;
        if (ok) {
            R->slot[s].idx = idx;
            R->slot[s].epoch = ep;
            __atomic_store_n(&R->slot[s].state, (uint32_t)KWP_READY, __ATOMIC_RELEASE);
            R->d_frames++;
        } else {
            __atomic_store_n(&R->slot[s].state, (uint32_t)KWP_FREE, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&P->mu);
        if (!ok) sleep_ms(50);
    }
    if (rgba) kw_free(rgba);
    free(jbuf);
    free(fit.xmap);
    kw_cache_drop();
    return NULL;
}

static void player_destroy(Player* P) {
    if (!P) return;
    P->stop = 1;
    for (int i = 0; i < P->nth; i++) pthread_join(P->th[i], NULL);
    if (P->map) munmap(P->map, P->map_size);
    if (P->mfd >= 0) close(P->mfd);
    if (P->kind == SRC_KVID) clip_close(&P->clip);
    video_close(P->vid);
    if (P->scene) kws_close(P->scene);
    pthread_mutex_destroy(&P->mu);
    free(P);
}

static int src_open(Src* s, const char* path) {
    memset(s, 0, sizeof(*s));
    s->fd = -1;
    if (!strncmp(path, KWP_ROOT_PREFIX, strlen(KWP_ROOT_PREFIX))) {
        off_t sz = 0;
        if (root_lookup(path, s->name83, &sz)) return -1;
        s->kind = 1; s->size = (uint64_t)sz;
        return 0;
    }
    s->fd = open(path, O_RDONLY | O_CLOEXEC);
    if (s->fd < 0) return -1;
    struct stat st;
    if (fstat(s->fd, &st) != 0) { close(s->fd); s->fd = -1; return -1; }
    s->kind = 0; s->size = (uint64_t)st.st_size;
    return 0;
}

// scene files: "item/<rel>" inside the workshop item, "assets/<rel>" in
// wallpaper engine's own assets dir (particle sprites and the like)
static int scene_read(void* ctx, const char* path, unsigned char** data, unsigned long* len) {
    const Player* P = (const Player*)ctx;
    char full[600];
    if (!strncmp(path, "item/", 5)) snprintf(full, sizeof full, "%s/%s", P->we_dir, path + 5);
    else if (!strncmp(path, "assets/", 7) && g_win.app[0]) snprintf(full, sizeof full, "%s/assets/%s", g_win.app, path + 7);
    else return -1;
    size_t n = 0;
    uint8_t* b = win_read(full, &n, 256u << 20);
    if (!b) return -1;
    *data = b; *len = (unsigned long)n;
    return 0;
}

// a video: the mp4 index, its rate, ffmpeg made runnable
static int video_open(Player* P, const struct kwp_out* o, const char* win_path) {
    Video* V = (Video*)calloc(1, sizeof(Video));
    if (!V) return -1;
    V->pid = -1; V->rfd = -1; V->wfd = -1;
    P->vid = V;
    if (win_path ? src_open_win(&V->src, win_path) : src_open(&V->src, P->path)) {
        klog("out%d: cannot open %s", P->out, win_path ? win_path : P->path);
        return -1;
    }
    if (mp4_plan(&V->src, &V->plan)) { klog("out%d: %s: not an mp4 this can stream", P->out, P->path); return -1; }
    if (kwp(KWP_OP_TOOL, 1, 0, 0, 0) != 0) { klog("out%d: ffmpeg is not available (FFMPEG.ELF)", P->out); return -1; }
    uint32_t clip = V->plan.fps_milli ? (V->plan.fps_milli + 500) / 1000 : 30;
    if (clip < 1) clip = 30;
    // 30 unless 60 (or more) is picked explicitly: a cpu h.264 decode plus the
    // scale at 2560x1600 does not hold 60
    uint32_t F = clip > 30 ? 30 : clip;
    if (o->fps_cap >= 60) F = clip > 60 ? 60 : clip;
    else if (o->fps_cap && o->fps_cap < F) F = o->fps_cap;
    V->F = F;
    V->out_w = P->w; V->out_h = P->h; V->fit = P->fit;
    V->last = (uint32_t*)malloc((size_t)P->w * P->h * 4u);   // held picture for drift and caps
    P->fps_milli = F * 1000u;
    return 0;
}

// open the source and the ring, attach it. returns NULL and sets *fail when the
// source cannot play (the kernel then stops asking until it changes).
static Player* player_create(int out, const struct kwp_out* o, int slots, int workers, int* fail, int* retry) {
    *fail = 0; *retry = 0;
    Player* P = (Player*)calloc(1, sizeof(Player));
    if (!P) { *retry = 1; return NULL; }
    P->out = out; P->src_gen = o->src_gen; P->w = (int)o->w; P->h = (int)o->h; P->fit = (int)o->fit; P->bg = o->bg;
    P->mfd = -1;
    memcpy(P->path, o->path, KWP_PATH_MAX);
    P->path[KWP_PATH_MAX - 1] = 0;
    pthread_mutex_init(&P->mu, NULL);
    P->clip.fd = -1;
    size_t pl = strlen(P->path);
    int is_mp4 = pl > 4 && !strcasecmp(P->path + pl - 4, ".mp4");
    if (!strncmp(P->path, "we:", 3)) {
        WeItem it; char why[160];
        if (we_resolve(P->path, out, &it, why, sizeof why)) {
            klog("out%d: %s: %s", out, P->path, why);
            *fail = 1; player_destroy(P); return NULL;
        }
        snprintf(P->we_id, sizeof P->we_id, "%s", it.id);
        if (!strcmp(it.type, "video")) {
            char fp[420];
            snprintf(fp, sizeof fp, "%s/%s", it.dir, it.file);
            P->kind = SRC_VIDEO;
            if (video_open(P, o, fp) != 0) { *fail = 1; player_destroy(P); return NULL; }
            workers = 1;
            klog("out%d: wallpaper engine %s \"%s\" (video)", out, it.id, it.title);
        } else if (!strcmp(it.type, "scene")) {
            snprintf(P->we_dir, sizeof P->we_dir, "%s", it.dir);
            char err[160] = "";
            uint64_t t0 = now_us();
            P->scene = kws_open(scene_read, P, P->w, P->h, P->fit == KWP_FIT_FIT ? 1 : 0, err, sizeof err);
            if (!P->scene) { klog("out%d: scene %s: %s", out, it.id, err); *fail = 1; player_destroy(P); return NULL; }
            kws_set_threads(P->scene, 3);
            char why[200] = "";
            int full = kws_supported(P->scene, why, sizeof why);
            P->kind = SRC_SCENE;
            uint32_t F = o->fps_cap && o->fps_cap < 30 ? o->fps_cap : 30;   // a cpu scene at 30
            P->fps_milli = F * 1000u;
            workers = 1;
            klog("out%d: wallpaper engine %s \"%s\" (scene, loaded in %lu ms)%s%s", out, it.id, it.title,
                 (unsigned long)((now_us() - t0) / 1000), full ? "" : ", skipped: ", full ? "" : why);
        } else {
            klog("out%d: wallpaper engine %s \"%s\" is a %s wallpaper: not playable yet", out, it.id, it.title, it.type);
            *fail = 1; player_destroy(P); return NULL;
        }
    } else if (is_mp4) {
        P->kind = SRC_VIDEO;
        if (video_open(P, o, NULL) != 0) { *fail = 1; player_destroy(P); return NULL; }
        workers = 1;   // one ordered stream
    } else {
        if (clip_open(&P->clip, P->path) != 0) {
            klog("out%d: cannot open %s as kvid", out, P->path);
            *fail = 1; player_destroy(P); return NULL;
        }
        P->fps_milli = (uint32_t)((uint64_t)P->clip.h.fps_num * 1000u / P->clip.h.fps_den);
    }
    size_t sb = (size_t)P->w * (size_t)P->h * 4u;
    sb = (sb + 4095u) & ~(size_t)4095u;
    if (slots < 2) slots = 2;
    if (slots > KWP_MAX_SLOTS) slots = KWP_MAX_SLOTS;
    // the backing is one contiguous kernel block: fall back to fewer slots
    for (; slots >= 2; slots--) {
        P->mfd = (int)syscall(SYS_memfd_create, "kwp-ring", 1u /*MFD_CLOEXEC*/);
        if (P->mfd < 0) break;
        P->map_size = KWP_HDR_BYTES + sb * (size_t)slots;
        if (ftruncate(P->mfd, (off_t)P->map_size) == 0) {
            P->map = (uint8_t*)mmap(NULL, P->map_size, PROT_READ | PROT_WRITE, MAP_SHARED, P->mfd, 0);
            if (P->map != MAP_FAILED) break;
            P->map = NULL;
        }
        close(P->mfd); P->mfd = -1;
    }
    if (!P->map) { klog("out%d: no memory for a %dx%d ring", out, P->w, P->h); *retry = 1; player_destroy(P); return NULL; }
    P->nslots = slots;
    // map every page now: a read() straight into a slot (the video pipe) goes
    // through the kernel's user copy, which does not demand-fault
    touch(P->map, P->map_size);
    P->ring = (struct kwp_ring*)P->map;
    memset(P->ring, 0, sizeof(*P->ring));
    P->ring->magic = KWP_MAGIC; P->ring->version = KWP_VERSION;
    P->ring->w = (uint32_t)P->w; P->ring->h = (uint32_t)P->h; P->ring->stride = (uint32_t)P->w * 4u;
    P->ring->nslots = (uint32_t)slots;
    for (int s = 0; s < slots; s++) P->ring->slot_off[s] = KWP_HDR_BYTES + sb * (size_t)s;
    long rc = kwp(KWP_OP_ATTACH, (unsigned long)out, (unsigned long)P->mfd, P->fps_milli, P->src_gen);
    if (rc != 0) {
        klog("out%d: attach refused rc=%ld (%dx%d)", out, rc, P->w, P->h);
        *retry = 1; player_destroy(P); return NULL;
    }
    if (workers < 1) workers = 1;
    if (workers > 4) workers = 4;
    for (int i = 0; i < workers; i++) {
        pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 256 * 1024);
        if (pthread_create(&P->th[P->nth], &at, worker, P) == 0) P->nth++;
        pthread_attr_destroy(&at);
    }
    P->t_stat = now_us();
    if (P->kind == SRC_KVID)
        klog("out%d: %s %ux%u %u frames @%u/%u -> %dx%d fit=%d slots=%d workers=%d ring_kb=%lu",
             out, P->path, P->clip.h.width, P->clip.h.height, P->clip.h.frame_count, P->clip.h.fps_num, P->clip.h.fps_den,
             P->w, P->h, P->fit, slots, P->nth, (unsigned long)(P->map_size >> 10));
    else if (P->kind == SRC_VIDEO)
        klog("out%d: %s video %dx%d %u.%03u fps %u ms%s -> %dx%d @%u fps fit=%d slots=%d ring_kb=%lu",
             out, P->path, P->vid->plan.vw, P->vid->plan.vh, P->vid->plan.fps_milli / 1000, P->vid->plan.fps_milli % 1000,
             P->vid->plan.dur_ms, P->vid->plan.moved ? " (index moved to the front)" : "",
             P->w, P->h, P->vid->F, P->fit, slots, (unsigned long)(P->map_size >> 10));
    return P;
}

// catalog for settings
static const char* kDirs[] = {
    "/home/user/Videos/Wallpapers", "/home/user/Pictures/Wallpapers", "/home/user/Videos",
    "/system/share/wallpapers", NULL,
};

static void title_of(const char* name, char* out, int cap) {
    int n = 0;
    for (const char* p = name; *p && n < cap - 1; p++) {
        if (*p == '.' && !strchr(p + 1, '.')) break;
        out[n++] = (*p == '-' || *p == '_') ? ' ' : *p;
    }
    out[n] = 0;
    if (n && out[0] >= 'a' && out[0] <= 'z') out[0] -= 32;
}

// box filtered crop-to-fill thumbnail of an rgba picture
static void thumb_of(const uint8_t* src, int W, int H, uint32_t* th) {
    Fit f; memset(&f, 0, sizeof f);
    fit_build(&f, W, H, KWP_THUMB_W, KWP_THUMB_H, KWP_FIT_FILL);
    for (int y = 0; y < KWP_THUMB_H; y++) {
        int y0 = f.cy + y * f.ch / KWP_THUMB_H, y1 = f.cy + (y + 1) * f.ch / KWP_THUMB_H;
        if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < KWP_THUMB_W; x++) {
            int x0 = f.cx + x * f.cw / KWP_THUMB_W, x1 = f.cx + (x + 1) * f.cw / KWP_THUMB_W;
            if (x1 <= x0) x1 = x0 + 1;
            uint32_t r = 0, g = 0, b = 0, n = 0;
            int sy = (y1 - y0) > 4 ? (y1 - y0) / 4 : 1, sx = (x1 - x0) > 4 ? (x1 - x0) / 4 : 1;
            for (int yy = y0; yy < y1; yy += sy)
                for (int xx = x0; xx < x1; xx += sx) {
                    const uint8_t* p = src + ((size_t)yy * W + xx) * 4;
                    r += p[0]; g += p[1]; b += p[2]; n++;
                }
            if (!n) n = 1;
            th[y * KWP_THUMB_W + x] = 0xFF000000u | ((r / n) << 16) | ((g / n) << 8) | (b / n);
        }
    }
    free(f.xmap);
}

static int write_file(const char* path, const void* data, size_t n) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    const uint8_t* p = (const uint8_t*)data;
    while (n) { ssize_t w = write(fd, p, n); if (w <= 0) { close(fd); return -1; } p += w; n -= (size_t)w; }
    close(fd);
    return 0;
}

static void scan_catalog(void) {
    mkdir("/system/run", 0755);
    mkdir(KWP_THUMB_DIR, 0755);
    static char tsv[262144];
    int tn = 0, count = 0;
    uint32_t* th = (uint32_t*)malloc(KWP_THUMB_W * KWP_THUMB_H * 4);
    uint64_t t0 = now_us();
    for (int d = 0; kDirs[d] && count < 256; d++) {
        DIR* dir = opendir(kDirs[d]);
        if (!dir) continue;
        struct dirent* de;
        while ((de = readdir(dir)) && count < 256) {
            size_t ln = strlen(de->d_name);
            if (ln < 6 || strcasecmp(de->d_name + ln - 5, ".kvid")) continue;
            char path[KWP_PATH_MAX];
            snprintf(path, sizeof path, "%s/%s", kDirs[d], de->d_name);
            int dup = 0;   // /home/user/Videos is scanned after its Wallpapers folder
            for (int i = 0; i < tn; ) { /* cheap: path is the first column */
                const char* l = tsv + i; size_t pl = strlen(path);
                if (!strncmp(l, path, pl) && l[pl] == '\t') { dup = 1; break; }
                while (i < tn && tsv[i] != '\n') i++;
                i++;
            }
            if (dup) continue;
            Clip c;
            if (clip_open(&c, path) != 0) continue;
            uint8_t* jb = NULL; size_t jc = 0; int w = 0, h = 0;
            uint8_t* rgba = clip_decode(&c, 0, &jb, &jc, &w, &h);
            char thp[96] = "";
            if (rgba && th) {
                thumb_of(rgba, w, h, th);
                snprintf(thp, sizeof thp, "%s/th%d.raw", KWP_THUMB_DIR, count);
                if (write_file(thp, th, KWP_THUMB_W * KWP_THUMB_H * 4)) thp[0] = 0;
            }
            if (rgba) kw_free(rgba);
            free(jb);
            char title[64];
            title_of(de->d_name, title, sizeof title);
            unsigned dur10 = (unsigned)((uint64_t)c.h.frame_count * 10u * c.h.fps_den / c.h.fps_num);
            int n = snprintf(tsv + tn, sizeof tsv - tn, "%s\tkvid\t%s\t%s\t%d\t%d\t%ux%u, %u fps, %u.%u s\n",
                             path, title, thp, thp[0] ? KWP_THUMB_W : 0, thp[0] ? KWP_THUMB_H : 0,
                             c.h.width, c.h.height, (unsigned)(c.h.fps_num / c.h.fps_den), dur10 / 10, dur10 % 10);
            clip_close(&c);
            if (n > 0 && tn + n < (int)sizeof tsv) { tn += n; count++; }
        }
        closedir(dir);
    }
    // clips in the KURONO partition root (L: on the laptop)
    {
        static char list[8192];
        touch(list, sizeof list);
        long got = kwp(KWP_OP_LISTROOT, (unsigned long)list, sizeof list - 1, 0, 0);
        if (got > 0) {
            list[got] = 0;
            for (char* l = list; *l && count < 256; ) {
                char* e = strchr(l, '\n'); if (e) *e = 0;
                char* t = strchr(l, '\t'); if (t) *t = 0;
                char path[KWP_PATH_MAX];
                snprintf(path, sizeof path, "%s%s", KWP_ROOT_PREFIX, l);
                Clip c;
                // the media player's demo clips live in the same root: not wallpapers
                if (strcmp(l, "SSSTIK.KVD") && strcmp(l, "DENJI.KVD") && clip_open(&c, path) == 0) {
                    uint8_t* jb = NULL; size_t jc = 0; int w = 0, h = 0;
                    uint8_t* rgba = clip_decode(&c, 0, &jb, &jc, &w, &h);
                    char thp[96] = "";
                    if (rgba && th) {
                        thumb_of(rgba, w, h, th);
                        snprintf(thp, sizeof thp, "%s/th%d.raw", KWP_THUMB_DIR, count);
                        if (write_file(thp, th, KWP_THUMB_W * KWP_THUMB_H * 4)) thp[0] = 0;
                    }
                    if (rgba) kw_free(rgba);
                    free(jb);
                    char title[64];
                    title_of(l, title, sizeof title);
                    for (char* q = title + 1; *q; q++) if (*q >= 'A' && *q <= 'Z') *q += 32;
                    unsigned dur10 = (unsigned)((uint64_t)c.h.frame_count * 10u * c.h.fps_den / c.h.fps_num);
                    int n = snprintf(tsv + tn, sizeof tsv - tn, "%s\tkvid\t%s\t%s\t%d\t%d\t%ux%u, %u fps, %u.%u s, KURONO partition\n",
                                     path, title, thp, thp[0] ? KWP_THUMB_W : 0, thp[0] ? KWP_THUMB_H : 0,
                                     c.h.width, c.h.height, (unsigned)(c.h.fps_num / c.h.fps_den), dur10 / 10, dur10 % 10);
                    clip_close(&c);
                    if (n > 0 && tn + n < (int)sizeof tsv) { tn += n; count++; }
                }
                if (!e) break;
                l = e + 1;
            }
        }
    }
    // wallpaper engine items from the windows volume
    if (th && win_open() == 0) {
        static WeList wl;
        wl.n = 0;
        kwn_file d;
        if (kwn_lookup(g_win.vol, g_win.ws, &d) == 0) kwn_readdir(g_win.vol, &d, we_list_cb, &wl);
        // "follow" first: whatever wallpaper engine shows on that monitor in windows
        for (int i = -1; i < wl.n && count < 512; i++) {
            WeItem it; char why[96];
            int ok = i < 0 ? we_resolve("we:follow", 0, &it, why, sizeof why) : we_item(wl.ids[i], &it);
            if (ok) continue;
            if (i >= 0 && !strcmp(it.type, "preset") && it.dep[0]) { WeItem b; if (!we_item(it.dep, &b)) snprintf(it.type, sizeof it.type, "%s", b.type); }
            char thp[96] = "";
            if (it.preview[0]) {
                char pp[400]; size_t pn = 0;
                snprintf(pp, sizeof pp, "%s/%s", it.dir, it.preview);
                uint8_t* pv = win_read(pp, &pn, 24u << 20);
                int w = 0, h = 0, comp = 0;
                uint8_t* rgba = pv ? stbi_load_from_memory(pv, (int)pn, &w, &h, &comp, 4) : NULL;
                free(pv);
                if (rgba) {
                    thumb_of(rgba, w, h, th);
                    kw_free(rgba);
                    snprintf(thp, sizeof thp, "%s/th%d.raw", KWP_THUMB_DIR, count);
                    if (write_file(thp, th, KWP_THUMB_W * KWP_THUMB_H * 4)) thp[0] = 0;
                }
            }
            const char* play = (!strcmp(it.type, "video") || !strcmp(it.type, "scene")) ? "" : " (not playable yet)";
            char title[110];
            if (i < 0) snprintf(title, sizeof title, "Wallpaper Engine's choice");
            else { snprintf(title, sizeof title, "%s", it.title[0] ? it.title : it.id); for (char* q = title; *q; q++) if (*q == '\t' || *q == '\n') *q = ' '; }
            int n = snprintf(tsv + tn, sizeof tsv - tn, "we:%s\twe-%s\t%s\t%s\t%d\t%d\tWallpaper Engine %s %s%s%s\n",
                             i < 0 ? "follow" : it.id, it.type, title, thp, thp[0] ? KWP_THUMB_W : 0, thp[0] ? KWP_THUMB_H : 0,
                             it.type, it.id, i < 0 ? ", follows the choice made in windows" : "", play);
            if (n > 0 && tn + n < (int)sizeof tsv) { tn += n; count++; }
        }
    }
    if (count >= 512) klog("[full] wallpaper catalog, limit 512");
    free(th);
    kw_cache_drop();
    write_file(KWP_CATALOG, tsv, (size_t)tn);
    klog("catalog: %d clips in %lu ms", count, (unsigned long)((now_us() - t0) / 1000u));
}

// main loop
// host / device timing harness: kwallpaperd --bench CLIP.kvid W H FIT [N] [OUT.ppm]
// decodes and scales N frames like a worker does and prints the cost.
static int bench(int argc, char** argv) {
    if (argc < 6) { fprintf(stderr, "usage: kwallpaperd --bench clip.kvid w h fit [n] [out.ppm]\n"); return 1; }
    Clip c;
    if (clip_open(&c, argv[2])) { fprintf(stderr, "cannot open %s\n", argv[2]); return 1; }
    int w = atoi(argv[3]), h = atoi(argv[4]), fit = atoi(argv[5]), n = argc > 6 ? atoi(argv[6]) : 60;
    uint32_t* out = (uint32_t*)malloc((size_t)w * h * 4);
    uint8_t* jb = NULL; size_t jc = 0;
    Fit f; memset(&f, 0, sizeof f);
    uint64_t td = 0, ts = 0;
    for (int i = 0; i < n; i++) {
        int rw, rh;
        uint64_t t0 = now_us();
        uint8_t* rgba = clip_decode(&c, (uint32_t)i % c.h.frame_count, &jb, &jc, &rw, &rh);
        uint64_t t1 = now_us();
        if (!rgba) { fprintf(stderr, "decode failed at %d\n", i); return 1; }
        if (!i) fit_build(&f, rw, rh, w, h, fit);
        scale_into(&f, rgba, rw, out, w, h, 0xFF000000u);
        uint64_t t2 = now_us();
        td += t1 - t0; ts += t2 - t1;
        kw_free(rgba);
    }
    printf("%ux%u -> %dx%d fit=%d copy=%d: decode %.2f ms, scale %.2f ms per frame (%d frames)\n",
           c.h.width, c.h.height, w, h, fit, f.copy, td / 1000.0 / n, ts / 1000.0 / n, n);
    if (argc > 7) {
        FILE* fo = fopen(argv[7], "wb");
        fprintf(fo, "P6\n%d %d\n255\n", w, h);
        for (int i = 0; i < w * h; i++) { uint8_t px[3] = { (uint8_t)(out[i] >> 16), (uint8_t)(out[i] >> 8), (uint8_t)out[i] }; fwrite(px, 1, 3, fo); }
        fclose(fo);
    }
    return 0;
}

// host harness: kwallpaperd --video CLIP.mp4 W H FIT N [out.ppm] (KWP_FFMPEG=ffmpeg path)
static int bench_video(int argc, char** argv) {
    if (argc < 7) return 1;
    Video* V = (Video*)calloc(1, sizeof(Video));
    V->pid = -1; V->rfd = -1; V->wfd = -1;
    if (src_open(&V->src, argv[2])) { fprintf(stderr, "open failed\n"); return 1; }
    if (mp4_plan(&V->src, &V->plan)) { fprintf(stderr, "mp4 plan failed\n"); return 1; }
    V->out_w = atoi(argv[3]); V->out_h = atoi(argv[4]); V->fit = atoi(argv[5]);
    int n = atoi(argv[6]);
    V->F = V->plan.fps_milli ? (V->plan.fps_milli + 500) / 1000 : 30;
    if (V->F > 60) V->F = 60;
    printf("%s: %dx%d %u mfps %u ms moved=%d -> F=%u\n", argv[2], V->plan.vw, V->plan.vh, V->plan.fps_milli, V->plan.dur_ms, V->plan.moved, V->F);
    uint32_t* dst = (uint32_t*)malloc((size_t)V->out_w * V->out_h * 4);
    uint64_t t0 = now_us();
    int ok = 0;
    for (int i = 0; i < n; i++) ok += video_produce(V, (uint64_t)i * 1000000ull / V->F, dst, 0);
    uint64_t t1 = now_us();
    printf("%d/%d pictures in %.1f ms (%.2f ms each), passes=%lu\n", ok, n, (t1 - t0) / 1000.0, (t1 - t0) / 1000.0 / n, (unsigned long)V->loops);
    if (argc > 7) {
        FILE* fo = fopen(argv[7], "wb");
        fprintf(fo, "P6\n%d %d\n255\n", V->out_w, V->out_h);
        for (int i = 0; i < V->out_w * V->out_h; i++) { uint8_t px[3] = { (uint8_t)(dst[i] >> 16), (uint8_t)(dst[i] >> 8), (uint8_t)dst[i] }; fwrite(px, 1, 3, fo); }
        fclose(fo);
    }
    video_close(V);
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "--bench")) return bench(argc, argv);
    if (argc > 3 && !strcmp(argv[1], "--remux")) {   // host harness: the reordered stream to a file
        Video V; memset(&V, 0, sizeof V);
        if (src_open(&V.src, argv[2]) || mp4_plan(&V.src, &V.plan)) return 1;
        V.wfd = open(argv[3], O_WRONLY | O_CREAT | O_TRUNC, 0644);
        feeder_main(&V);
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--video")) { signal(SIGPIPE, SIG_IGN); return bench_video(argc, argv); }
    signal(SIGPIPE, SIG_IGN);   // ffmpeg going away must not kill the feeder
    long v = kwp(KWP_OP_HELLO, 0, 0, 0, 0);
    if (v != KWP_VERSION) { fprintf(stderr, "kwallpaperd: kernel said %ld\n", v); return 2; }
    uint64_t linger_us = 200000ull;   // a catalog-only start
    // the boot flags arrive as arguments: /proc/cmdline here is a made up line.
    // --nopool (kurono.livewp.pool=0): scene frames make their threads anew, as
    // before. --linger (kurono.livewp.lazyscan=0): the old 2 s
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--nopool")) kws_use_pool = 0;
        if (!strcmp(argv[i], "--linger")) linger_us = 2000000ull;
    }
    klog("start pid=%d pool=%d", (int)getpid(), kws_use_pool);
    static struct kwp_state st;
    uint32_t last_scan = 0;
    int first = 1;
    uint64_t idle_since = 0, t_stat = now_us();
    int ever_played = 0;
    uint32_t want_detach[KWP_MAX_OUT] = { 0 };
    for (;;) {
        touch(&st, sizeof st);
        if (kwp(KWP_OP_STATE, (unsigned long)&st, 0, 0, 0) != 0) { sleep_ms(200); continue; }
        if (first) { last_scan = st.scan_done; first = 0; }
        if (st.scan_gen != st.scan_done && st.scan_gen != last_scan) {
            scan_catalog();
            last_scan = st.scan_gen;
            kwp(KWP_OP_SCANNED, st.scan_gen, 0, 0, 0);
        }
        int live = 0;
        for (int i = 0; i < KWP_MAX_OUT && i < (int)st.nout; i++) {
            const struct kwp_out* o = &st.out[i];
            Player* P = g_pl[i];
            int same = P && o->live && P->src_gen == o->src_gen && P->w == (int)o->w && P->h == (int)o->h;
            if (P && !same) {
                // drop the old ring first and let the kernel let go of it, so
                // two rings never sit in memory at once
                kwp(KWP_OP_DETACH, (unsigned long)i, 0, 0, 0);
                player_destroy(P);
                g_pl[i] = NULL;
                want_detach[i] = 1;
                live = 1;
                continue;
            }
            if (!o->live) { want_detach[i] = 0; continue; }
            live = 1;
            ever_played = 1;
            if (P) continue;
            if (want_detach[i] && o->attached) continue;   // the kernel still holds the old one
            want_detach[i] = 0;
            int fail = 0, retry = 0;
            g_pl[i] = player_create(i, o, (int)st.slots, (int)st.workers, &fail, &retry);
            if (!g_pl[i] && fail) kwp(KWP_OP_FAIL, (unsigned long)i, o->src_gen, 0, 0);
        }
        uint64_t now = now_us();
        // we:follow: re-read wallpaper engine's choice now and then; a change
        // restarts that output's player on the new item
        static uint64_t t_follow = 0;
        if (now - t_follow >= 20000000ull) {
            t_follow = now;
            for (int i = 0; i < KWP_MAX_OUT; i++) {
                Player* P = g_pl[i];
                if (!P || strcmp(P->path, "we:follow")) continue;
                WeItem it; char why[96];
                if (we_resolve("we:follow", i, &it, why, sizeof why) == 0 && strcmp(it.id, P->we_id)) {
                    klog("out%d: wallpaper engine now shows %s, switching", i, it.id);
                    kwp(KWP_OP_DETACH, (unsigned long)i, 0, 0, 0);
                    player_destroy(P);
                    g_pl[i] = NULL;
                    want_detach[i] = 1;
                }
            }
        }
        if (now - t_stat >= 10000000ull) {
            for (int i = 0; i < KWP_MAX_OUT; i++) {
                Player* P = g_pl[i];
                if (!P) continue;
                uint32_t n = P->dec_n; uint64_t du = P->dec_us, su = P->scale_us;
                P->dec_n = 0; P->dec_us = 0; P->scale_us = 0;
                uint32_t avg = n ? (uint32_t)((du + su) / n) : 0;
                kwp(KWP_OP_STAT, (unsigned long)i, avg, n, 0);
                klog("out%d: %u frames in 10 s, decode %lu us + scale %lu us per frame, pub=%u drops=%u paused=%u",
                     i, n, (unsigned long)(n ? du / n : 0), (unsigned long)(n ? su / n : 0),
                     P->ring->d_frames, P->ring->d_drops, P->ring->k_paused);
            }
            t_stat = now;
        }
        if (!live && st.quit) {
            if (!idle_since) idle_since = now;
            // a start that was only for the catalog ends at once. after a wallpaper
            // was up, two seconds for the next one to be picked
            else if (now - idle_since > (ever_played ? 2000000ull : linger_us)) { klog("nothing to play, exiting"); return 0; }
        } else idle_since = 0;
        sleep_ms(100);
    }
}

// end of file.
