#include "blit_simd.h"
#include "../drivers/serial.h"
#include "../drivers/cpu_detect.h"
#include "../kernel/pmm.h"   // bench buffers on demand

// this uses gcc vector extensions and the ia32 builtins like boot_anim. SSE2 is
// enabled at boot, the scheduler saves xmm0-15, and YMM is never touched.
namespace BlitSIMD {
namespace {

typedef char           v16qi __attribute__((vector_size(16)));
typedef short          v8hi  __attribute__((vector_size(16)));
typedef unsigned short v8hu  __attribute__((vector_size(16)));

static const v16qi kZ = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static const v8hi  k1 = {1, 1, 1, 1, 1, 1, 1, 1};
// 257/65536 = 1/255.00389: pmulhuw(x+1, 257) = floor((x+1)*257/65536) =
// floor(x/255) exactly for every x <= 65152 (the largest sum these blends
// produce). verified exhaustively in the self-test's reference.
static const v8hi  k257 = {257, 257, 257, 257, 257, 257, 257, 257};
static const v8hi  k255 = {255, 255, 255, 255, 255, 255, 255, 255};
static const v8hi  k127 = {127, 127, 127, 127, 127, 127, 127, 127};
// force the alpha byte of each pixel to 0xFF (lane 3 of each 4).
static const v8hi  kAlphaBits = {0, 0, 0, 255, 0, 0, 0, 255};

static inline v16qi ld4(const uint32_t* p) { v16qi v; __builtin_memcpy(&v, p, 16); return v; }
static inline void  st4(uint32_t* p, v16qi v) { __builtin_memcpy(p, &v, 16); }
static inline v8hi  lo16(v16qi a) { return (v8hi)__builtin_ia32_punpcklbw128(a, kZ); }
static inline v8hi  hi16(v16qi a) { return (v8hi)__builtin_ia32_punpckhbw128(a, kZ); }
static inline v8hi  splat(int v) { return (v8hi)(v8hu){ (unsigned short)v, (unsigned short)v, (unsigned short)v, (unsigned short)v, (unsigned short)v, (unsigned short)v, (unsigned short)v, (unsigned short)v }; }

// divide the 16-bit channel sums by 255 (truncating, i.e. round after the
// caller's +127) and force opaque alpha.
static inline v8hi div255(v8hi x) {
    return __builtin_ia32_pmulhuw128(x + k1, k257) | kAlphaBits;
}

// replicate each pixel's alpha lane across its four channels.
static inline v8hi rep_a(v8hi v) {
    return __builtin_ia32_pshufhw(__builtin_ia32_pshuflw(v, 0xFF), 0xFF);
}

// scalar references (must match the code being replaced exactly)
static inline uint32_t ref_blend(uint32_t src, uint32_t dst, uint32_t a) {
    uint32_t inv = 255u - a;
    uint32_t r = (((src >> 16) & 0xFFu) * a + ((dst >> 16) & 0xFFu) * inv + 127u) / 255u;
    uint32_t g = (((src >> 8)  & 0xFFu) * a + ((dst >> 8)  & 0xFFu) * inv + 127u) / 255u;
    uint32_t b = (( src        & 0xFFu) * a + ( dst        & 0xFFu) * inv + 127u) / 255u;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}
static inline uint32_t ref_premul_over(uint32_t s, uint32_t d, uint32_t a) {
    uint32_t inv = 255u - a;
    uint32_t r = ((s >> 16) & 0xFFu) + ((((d >> 16) & 0xFFu) * inv + 127u) / 255u);
    uint32_t g = ((s >> 8)  & 0xFFu) + ((((d >> 8)  & 0xFFu) * inv + 127u) / 255u);
    uint32_t b = ( s        & 0xFFu) + ((( d        & 0xFFu) * inv + 127u) / 255u);
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}
static inline uint32_t ref_weight(uint32_t s, uint32_t d, uint32_t a) {
    uint32_t rb = (((s & 0xFF00FFu) * a + (d & 0xFF00FFu) * (256u - a)) >> 8) & 0xFF00FFu;
    uint32_t g  = (((s & 0x00FF00u) * a + (d & 0x00FF00u) * (256u - a)) >> 8) & 0x00FF00u;
    return 0xFF000000u | rb | g;
}

}  // namespace

bool Ready() { return CPUDetect::HasSSE2(); }

void Fill(uint32_t* dst, size_t n, uint32_t color) {
    if (!CPUDetect::HasSSE2()) {
        for (size_t i = 0; i < n; i++) dst[i] = color;
        return;
    }
    if (n < 8) { for (size_t i = 0; i < n; i++) dst[i] = color; return; }
    v16qi c = (v16qi)(v8hi){ (short)(color & 0xFFFF), (short)(color >> 16),
                             (short)(color & 0xFFFF), (short)(color >> 16),
                             (short)(color & 0xFFFF), (short)(color >> 16),
                             (short)(color & 0xFFFF), (short)(color >> 16) };
    size_t i = 0;
    for (; i + 16 <= n; i += 16) { st4(dst + i, c); st4(dst + i + 4, c); st4(dst + i + 8, c); st4(dst + i + 12, c); }
    for (; i + 4 <= n; i += 4) st4(dst + i, c);
    for (; i < n; i++) dst[i] = color;
}

void Copy(uint32_t* dst, const uint32_t* src, size_t n) {
    if (!CPUDetect::HasSSE2()) {
        for (size_t i = 0; i < n; i++) dst[i] = src[i];
        return;
    }
    if (n < 8) { for (size_t i = 0; i < n; i++) dst[i] = src[i]; return; }
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        v16qi a = ld4(src + i), b = ld4(src + i + 4), c = ld4(src + i + 8), d = ld4(src + i + 12);
        st4(dst + i, a); st4(dst + i + 4, b); st4(dst + i + 8, c); st4(dst + i + 12, d);
    }
    for (; i + 4 <= n; i += 4) st4(dst + i, ld4(src + i));
    for (; i < n; i++) dst[i] = src[i];
}

void CopyOpaque(uint32_t* dst, const uint32_t* src, size_t n) {
    if (!CPUDetect::HasSSE2()) {
        for (size_t i = 0; i < n; i++) dst[i] = src[i] | 0xFF000000u;
        return;
    }
    if (n < 8) { for (size_t i = 0; i < n; i++) dst[i] = src[i] | 0xFF000000u; return; }
    const v16qi ka = { 0, 0, 0, -1, 0, 0, 0, -1, 0, 0, 0, -1, 0, 0, 0, -1 };
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        st4(dst + i, ld4(src + i) | ka);
        st4(dst + i + 4, ld4(src + i + 4) | ka);
        st4(dst + i + 8, ld4(src + i + 8) | ka);
        st4(dst + i + 12, ld4(src + i + 12) | ka);
    }
    for (; i + 4 <= n; i += 4) st4(dst + i, ld4(src + i) | ka);
    for (; i < n; i++) dst[i] = src[i] | 0xFF000000u;
}

void CopyNT(void* dst, const void* src, size_t bytes) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    // movntdq needs a 16-byte aligned destination.
    while (bytes > 0 && ((uintptr_t)d & 15)) { *d++ = *s++; bytes--; }
    // the loop copies 256 bytes per pass, using 4 write-combine buffers, to match
    // fb_copy_nt. a 64-byte-only loop ran about 16% slower per present.
    while (bytes >= 256) {
        __asm__ __volatile__(
            "prefetchnta 256(%0)\n\t"
            "prefetchnta 320(%0)\n\t"
            "movdqu    (%0), %%xmm0\n\t  movdqu  16(%0), %%xmm1\n\t"
            "movdqu  32(%0), %%xmm2\n\t  movdqu  48(%0), %%xmm3\n\t"
            "movdqu  64(%0), %%xmm4\n\t  movdqu  80(%0), %%xmm5\n\t"
            "movdqu  96(%0), %%xmm6\n\t  movdqu 112(%0), %%xmm7\n\t"
            "movntdq %%xmm0,    (%1)\n\t movntdq %%xmm1,  16(%1)\n\t"
            "movntdq %%xmm2,  32(%1)\n\t movntdq %%xmm3,  48(%1)\n\t"
            "movntdq %%xmm4,  64(%1)\n\t movntdq %%xmm5,  80(%1)\n\t"
            "movntdq %%xmm6,  96(%1)\n\t movntdq %%xmm7, 112(%1)\n\t"
            "movdqu 128(%0), %%xmm0\n\t  movdqu 144(%0), %%xmm1\n\t"
            "movdqu 160(%0), %%xmm2\n\t  movdqu 176(%0), %%xmm3\n\t"
            "movdqu 192(%0), %%xmm4\n\t  movdqu 208(%0), %%xmm5\n\t"
            "movdqu 224(%0), %%xmm6\n\t  movdqu 240(%0), %%xmm7\n\t"
            "movntdq %%xmm0, 128(%1)\n\t movntdq %%xmm1, 144(%1)\n\t"
            "movntdq %%xmm2, 160(%1)\n\t movntdq %%xmm3, 176(%1)\n\t"
            "movntdq %%xmm4, 192(%1)\n\t movntdq %%xmm5, 208(%1)\n\t"
            "movntdq %%xmm6, 224(%1)\n\t movntdq %%xmm7, 240(%1)\n\t"
            :: "r"(s), "r"(d)
            : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "memory");
        d += 256; s += 256; bytes -= 256;
    }
    while (bytes >= 64) {
        __asm__ __volatile__(
            "movdqu   (%0), %%xmm0;  movdqu 16(%0), %%xmm1;"
            "movdqu 32(%0), %%xmm2;  movdqu 48(%0), %%xmm3;"
            "movntdq %%xmm0,   (%1); movntdq %%xmm1, 16(%1);"
            "movntdq %%xmm2, 32(%1); movntdq %%xmm3, 48(%1);"
            :: "r"(s), "r"(d) : "xmm0", "xmm1", "xmm2", "xmm3", "memory");
        d += 64; s += 64; bytes -= 64;
    }
    while (bytes >= 16) {
        __asm__ __volatile__("movdqu (%0), %%xmm0; movntdq %%xmm0, (%1);"
                             :: "r"(s), "r"(d) : "xmm0", "memory");
        d += 16; s += 16; bytes -= 16;
    }
    while (bytes > 0) { *d++ = *s++; bytes--; }
}

void BlendConst(uint32_t* dst, size_t n, uint32_t src, uint8_t a) {
    if (a == 0) return;
    if (a >= 255) { Fill(dst, n, src); return; }
    if (!CPUDetect::HasSSE2()) {
        for (size_t i = 0; i < n; i++) dst[i] = ref_blend(src, dst[i], a);
        return;
    }
    if (n < 8) { for (size_t i = 0; i < n; i++) dst[i] = ref_blend(src, dst[i], a); return; }
    v8hi inv = splat(255 - a);
    // src*a + 127 pre-added per channel; the +dst*inv keeps the sum <= 65152.
    //
    // lanes are B,G,R,A (little-endian pixel), so the constant goes B first.
    v8hi cadd = { (short)((src & 0xFFu) * a + 127u), (short)(((src >> 8) & 0xFFu) * a + 127u),
                  (short)(((src >> 16) & 0xFFu) * a + 127u), 0,
                  (short)((src & 0xFFu) * a + 127u), (short)(((src >> 8) & 0xFFu) * a + 127u),
                  (short)(((src >> 16) & 0xFFu) * a + 127u), 0 };
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        v16qi D = ld4(dst + i);
        v8hi l = div255(lo16(D) * inv + cadd);
        v8hi h = div255(hi16(D) * inv + cadd);
        st4(dst + i, __builtin_ia32_packuswb128(l, h));
    }
    for (; i < n; i++) dst[i] = ref_blend(src, dst[i], a);
}

void BlendConstFrom(uint32_t* dst, const uint32_t* from, size_t n, uint32_t src, uint8_t a) {
    if (a == 0) { Copy(dst, from, n); return; }
    if (a >= 255) { Fill(dst, n, src); return; }
    if (!CPUDetect::HasSSE2() || n < 8) {
        for (size_t i = 0; i < n; i++) dst[i] = ref_blend(src, from[i], a);
        return;
    }
    // BlendConst's arithmetic, the destination value read from `from`.
    v8hi inv = splat(255 - a);
    v8hi cadd = { (short)((src & 0xFFu) * a + 127u), (short)(((src >> 8) & 0xFFu) * a + 127u),
                  (short)(((src >> 16) & 0xFFu) * a + 127u), 0,
                  (short)((src & 0xFFu) * a + 127u), (short)(((src >> 8) & 0xFFu) * a + 127u),
                  (short)(((src >> 16) & 0xFFu) * a + 127u), 0 };
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        v16qi D = ld4(from + i);
        v8hi l = div255(lo16(D) * inv + cadd);
        v8hi h = div255(hi16(D) * inv + cadd);
        st4(dst + i, __builtin_ia32_packuswb128(l, h));
    }
    for (; i < n; i++) dst[i] = ref_blend(src, from[i], a);
}

void BlendSrcConstA(uint32_t* dst, const uint32_t* src, size_t n, uint8_t a) {
    if (a == 0) return;
    if (a >= 255) { Copy(dst, src, n); return; }
    if (!CPUDetect::HasSSE2()) {
        for (size_t i = 0; i < n; i++) dst[i] = ref_blend(src[i], dst[i], a);
        return;
    }
    if (n < 8) { for (size_t i = 0; i < n; i++) dst[i] = ref_blend(src[i], dst[i], a); return; }
    v8hi av = splat(a), inv = splat(255 - a);
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        v16qi S = ld4(src + i), D = ld4(dst + i);
        v8hi l = div255(lo16(S) * av + lo16(D) * inv + k127);
        v8hi h = div255(hi16(S) * av + hi16(D) * inv + k127);
        st4(dst + i, __builtin_ia32_packuswb128(l, h));
    }
    for (; i < n; i++) dst[i] = ref_blend(src[i], dst[i], a);
}

void BlendPremulOver(uint32_t* dst, const uint32_t* src, size_t n) {
    if (!CPUDetect::HasSSE2()) {
        for (size_t i = 0; i < n; i++) {
            uint32_t s = src[i], al = s >> 24;
            if (al == 0) continue;
            dst[i] = ref_premul_over(s, dst[i], al);
        }
        return;
    }
    const v16qi ones = { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };
    const v16qi amask = { 0, 0, 0, -1, 0, 0, 0, -1, 0, 0, 0, -1, 0, 0, 0, -1 };
    const v16qi namask = ~amask;
    size_t i = 0;
    for (; i + 4 <= n; ) {
        if (i + 16 <= n) {
            v16qi A = ld4(src + i), B = ld4(src + i + 4), C = ld4(src + i + 8), D = ld4(src + i + 12);
            v16qi ok = (__builtin_ia32_pcmpeqb128(A, ones) | namask) &
                       (__builtin_ia32_pcmpeqb128(B, ones) | namask) &
                       (__builtin_ia32_pcmpeqb128(C, ones) | namask) &
                       (__builtin_ia32_pcmpeqb128(D, ones) | namask);
            if (__builtin_ia32_pmovmskb128(ok) == 0xFFFF) {
                st4(dst + i, A); st4(dst + i + 4, B); st4(dst + i + 8, C); st4(dst + i + 12, D);
                i += 16;
                continue;
            }
        }
        v16qi S = ld4(src + i);
        if (__builtin_ia32_pmovmskb128(__builtin_ia32_pcmpeqb128(S, ones) | namask) == 0xFFFF) {
            st4(dst + i, S);
            i += 4;
            continue;
        }
        v16qi D = ld4(dst + i);
        v8hi sl = lo16(S), sh = hi16(S), dl = lo16(D), dh = hi16(D);
        v8hi al = rep_a(sl), ah = rep_a(sh);
        v8hi il = k255 - al, ih = k255 - ah;
        v8hi ol = sl + __builtin_ia32_pmulhuw128(dl * il + k127 + k1, k257);
        v8hi oh = sh + __builtin_ia32_pmulhuw128(dh * ih + k127 + k1, k257);
        // a == 0 leaves the destination pixel untouched (including its alpha).
        //
        v8hi zl = (al == 0), zh = (ah == 0);
        ol = (ol & ~zl) | (dl & zl);
        oh = (oh & ~zh) | (dh & zh);
        v8hi am = kAlphaBits;
        ol = ol | (am & ~zl);
        oh = oh | (am & ~zh);
        st4(dst + i, __builtin_ia32_packuswb128(ol, oh));
        i += 4;
    }
    for (; i < n; i++) {
        uint32_t s = src[i], al = s >> 24;
        if (al == 0) continue;
        dst[i] = ref_premul_over(s, dst[i], al);
    }
}

void BlendWeight256(uint32_t* dst, size_t n, uint32_t src, int a256) {
    if (a256 <= 0) return;
    if (a256 >= 256) { Fill(dst, n, src | 0xFF000000u); return; }
    if (!CPUDetect::HasSSE2()) {
        for (size_t i = 0; i < n; i++) dst[i] = ref_weight(src, dst[i], (uint32_t)a256);
        return;
    }
    if (n < 8) { for (size_t i = 0; i < n; i++) dst[i] = ref_weight(src, dst[i], (uint32_t)a256); return; }
    v8hi av = splat(a256), iv = splat(256 - a256);
    v8hi s = { (short)(src & 0xFFu), (short)((src >> 8) & 0xFFu), (short)((src >> 16) & 0xFFu), 0,
               (short)(src & 0xFFu), (short)((src >> 8) & 0xFFu), (short)((src >> 16) & 0xFFu), 0 };
    v8hi sp = s * av;
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        v16qi D = ld4(dst + i);
        v8hi l = __builtin_ia32_psrlwi128(lo16(D) * iv + sp, 8) | kAlphaBits;
        v8hi h = __builtin_ia32_psrlwi128(hi16(D) * iv + sp, 8) | kAlphaBits;
        st4(dst + i, __builtin_ia32_packuswb128(l, h));
    }
    for (; i < n; i++) dst[i] = ref_weight(src, dst[i], (uint32_t)a256);
}

// self-test
static uint32_t g_rng = 0x12345678u;
static inline uint32_t rnd() { g_rng = g_rng * 1664525u + 1013904223u; return g_rng; }

static int check(const char* name, const uint32_t* a, const uint32_t* b, int n, int* shown) {
    for (int i = 0; i < n; i++) {
        if (a[i] == b[i]) continue;
        if ((*shown)++ < 6) {
            SerialLogger::Log("[blittest] FAIL "); SerialLogger::Log(name);
            SerialLogger::Log(" i="); SerialLogger::LogDec(i);
            SerialLogger::Log(" got=0x"); SerialLogger::LogHex(a[i]);
            SerialLogger::Log(" want=0x"); SerialLogger::LogHex(b[i]);
            SerialLogger::Log("\r\n");
        }
        return 1;
    }
    return 0;
}

int SelfTest() {
    SerialLogger::Log("[blittest] begin sse2=");
    SerialLogger::LogDec(CPUDetect::HasSSE2() ? 1 : 0);
    SerialLogger::Log("\r\n");
    // 4-byte aligned backing stores with every byte offset 0..3 tested, and a
    // length that exercises the scalar tail (67 px).
    static uint32_t in[4][80], got[4][80], want[4][80];
    static uint32_t ntbase[96] __attribute__((aligned(64)));
    int fails = 0, shown = 0;
    for (int t = 0; t < 8; t++) {
        int off = t & 3;
        uint32_t* g = got[t & 3] + off;
        uint32_t* w = want[t & 3] + off;
        uint32_t* s = in[t & 3] + off;
        int n = (t & 4) ? 67 : 64;
        for (int i = 0; i < n; i++) { s[i] = rnd(); g[i] = rnd(); w[i] = g[i]; }
        uint32_t col = (rnd() & 0x00FFFFFFu) | ((rnd() & 0xFFu) << 24);
        uint32_t a = (uint32_t)(rnd() & 0xFFu); if (a == 0 || a == 255) a = 37;
        uint32_t sv = rnd();
        int a256 = (int)(rnd() & 0xFFu); if (a256 == 0) a256 = 200;

        // Fill
        Fill(g, n, sv);
        for (int i = 0; i < n; i++) w[i] = sv;
        fails += check("fill", g, w, n, &shown);

        // Copy
        for (int i = 0; i < n; i++) { s[i] = rnd(); }
        Copy(g, s, n);
        fails += check("copy", g, s, n, &shown);

        // BlendConst vs scalar reference
        for (int i = 0; i < n; i++) { g[i] = rnd(); w[i] = g[i]; }
        BlendConst(g, n, col, (uint8_t)a);
        for (int i = 0; i < n; i++) w[i] = ref_blend(col, w[i], a);
        fails += check("blendconst", g, w, n, &shown);

        // BlendConstFrom == Copy then BlendConst
        for (int i = 0; i < n; i++) { s[i] = rnd(); g[i] = rnd(); w[i] = ref_blend(col, s[i], a); }
        BlendConstFrom(g, s, n, col, (uint8_t)a);
        fails += check("blendconstfrom", g, w, n, &shown);

        // BlendSrcConstA
        for (int i = 0; i < n; i++) { s[i] = rnd(); g[i] = rnd(); w[i] = g[i]; }
        BlendSrcConstA(g, s, n, (uint8_t)a);
        for (int i = 0; i < n; i++) w[i] = ref_blend(s[i], w[i], a);
        fails += check("blendsrc", g, w, n, &shown);

        // BlendPremulOver: mix of a=0, a=255, random, with junk RGB at a=0.
        for (int i = 0; i < n; i++) {
            uint32_t al = (i % 7 == 0) ? 0u : (i % 11 == 0) ? 255u : (rnd() & 0xFFu);
            s[i] = (rnd() & 0x00FFFFFFu) | (al << 24);
            g[i] = rnd(); w[i] = g[i];
        }
        BlendPremulOver(g, s, n);
        for (int i = 0; i < n; i++) {
            uint32_t al = s[i] >> 24;
            if (al) w[i] = ref_premul_over(s[i], w[i], al);
        }
        fails += check("premul", g, w, n, &shown);

        // BlendWeight256
        for (int i = 0; i < n; i++) { g[i] = rnd(); w[i] = g[i]; }
        BlendWeight256(g, n, sv, a256);
        for (int i = 0; i < n; i++) w[i] = ref_weight(sv, w[i], (uint32_t)a256);
        fails += check("weight256", g, w, n, &shown);

        // CopyOpaque forces the alpha byte.
        for (int i = 0; i < n; i++) { s[i] = rnd(); g[i] = 0; }
        CopyOpaque(g, s, n);
        for (int i = 0; i < n; i++) w[i] = s[i] | 0xFF000000u;
        fails += check("copyopaque", g, w, n, &shown);

        // CopyNT with every destination misalignment 0..15, so the 16-byte
        // alignment prefix loop is exercised too (an aligned ntdst left it
        // dead).
        for (int i = 0; i < n; i++) in[t & 3][i] = rnd();
        const uint8_t* ntsrc = (const uint8_t*)in[t & 3];
        for (int noff = 0; noff < 16; noff++) {
            uint8_t* ntd = (uint8_t*)ntbase + noff;
            CopyNT(ntd, ntsrc, (size_t)n * 4);
            __asm__ __volatile__("sfence" ::: "memory");
            bool bad = false;
            for (int i = 0; i < n * 4; i++) if (ntd[i] != ntsrc[i]) { bad = true; break; }
            if (bad) {
                fails++;
                if (shown++ < 6) {
                    SerialLogger::Log("[blittest] FAIL copynt off=");
                    SerialLogger::LogDec(noff);
                    SerialLogger::Log("\r\n");
                }
            }
        }
    }
    SerialLogger::Log(fails ? "[blittest] FAIL total=" : "[blittest] PASS total=");
    SerialLogger::LogDec(fails);
    SerialLogger::Log("\r\n");
    return fails;
}

// microbenchmark (kurono.blittest=1). it times the primitives against their scalar
// references on a 1 MiB run and keeps the best of 24 passes. the minimum is the
// uncontended cost, so a preemption does not skew it. results are logged as
// cycles/pixel and ns/pixel.
static inline uint64_t bench_tsc() {
    uint32_t lo, hi;
    __asm__ __volatile__("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static void blit_bench() {
    enum { N = 1 << 18 };   // 1 MiB of pixels
    // taken from the pmm only when the bench runs, so the 2 mb buffers are not resident
    // in the kernel's .bss on every boot.
    static uint32_t* src = nullptr;
    static uint32_t* dst = nullptr;
    if (!src) src = (uint32_t*)PMM::AllocBytes((size_t)N * 4);
    if (!dst) dst = (uint32_t*)PMM::AllocBytes((size_t)N * 4);
    if (!src || !dst) { SerialLogger::Log("[blitbench] skipped: no memory\r\n"); return; }
    uint32_t st = 0x9E3779B9u;
    for (int i = 0; i < N; i++) {
        st = st * 1664525u + 1013904223u;
        uint32_t a = (i % 13 == 0) ? 0u : (i % 7 == 0) ? 255u : (st >> 24);
        src[i] = (st & 0x00FFFFFFu) | (a << 24);
        dst[i] = 0xFF101820u ^ (st & 0x000F0F0Fu);
    }
    uint32_t tsc = CPUDetect::GetInfo().frequency.tsc_frequency;
    if (tsc < 1000000u) tsc = 2000000000u;

    const int REPS = 24;
    auto report = [&](const char* name, uint64_t cyc_s, uint64_t cyc_v) {
        // cycles/pixel * 1000 for a stable integer ratio
        uint64_t s_pp = cyc_s * 1000u / N, v_pp = cyc_v * 1000u / N;
        SerialLogger::Log("[blitbench] "); SerialLogger::Log(name);
        SerialLogger::Log(" scalar="); SerialLogger::LogDec((int)s_pp);
        SerialLogger::Log(" simd="); SerialLogger::LogDec((int)v_pp);
        SerialLogger::Log(" milli_cyc_per_px speedup_x100=");
        SerialLogger::LogDec((int)(v_pp ? (s_pp * 100u / v_pp) : 0));
        // ns/px = cyc/px / tsc * 1000 (tsc in Hz); report milli-ns.
        SerialLogger::Log(" scalar_mns="); SerialLogger::LogDec((int)(s_pp * 1000000ull / (tsc / 1000ull)));
        SerialLogger::Log(" simd_mns="); SerialLogger::LogDec((int)(v_pp * 1000000ull / (tsc / 1000ull)));
        SerialLogger::Log("\r\n");
    };

    // fill
    {
        uint64_t bs = ~0ull, bv = ~0ull;
        uint32_t col = 0xFF335577u;
        for (int r = 0; r < REPS; r++) {
            uint64_t t0 = bench_tsc();
            for (int i = 0; i < N; i++) dst[i] = col;
            uint64_t t1 = bench_tsc();
            Fill(dst, N, col);
            uint64_t t2 = bench_tsc();
            if (t1 - t0 < bs) bs = t1 - t0;
            if (t2 - t1 < bv) bv = t2 - t1;
        }
        report("fill", bs, bv);
    }
    // constant-alpha blend
    {
        uint64_t bs = ~0ull, bv = ~0ull;
        uint32_t col = 0xFF8899AAu; uint8_t a = 96;
        for (int r = 0; r < REPS; r++) {
            uint64_t t0 = bench_tsc();
            for (int i = 0; i < N; i++) dst[i] = ref_blend(col, dst[i], a);
            uint64_t t1 = bench_tsc();
            BlendConst(dst, N, col, a);
            uint64_t t2 = bench_tsc();
            if (t1 - t0 < bs) bs = t1 - t0;
            if (t2 - t1 < bv) bv = t2 - t1;
        }
        report("blend_const", bs, bv);
    }
    // premultiplied over (wayland ARGB)
    {
        uint64_t bs = ~0ull, bv = ~0ull;
        for (int r = 0; r < REPS; r++) {
            uint64_t t0 = bench_tsc();
            for (int i = 0; i < N; i++) {
                uint32_t a = src[i] >> 24;
                if (a) dst[i] = ref_premul_over(src[i], dst[i], a);
            }
            uint64_t t1 = bench_tsc();
            BlendPremulOver(dst, src, N);
            uint64_t t2 = bench_tsc();
            if (t1 - t0 < bs) bs = t1 - t0;
            if (t2 - t1 < bv) bv = t2 - t1;
        }
        report("premul_over", bs, bv);
    }
    // MDraw 8-bit weight
    {
        uint64_t bs = ~0ull, bv = ~0ull;
        uint32_t col = 0xFF445566u; int a = 200;
        for (int r = 0; r < REPS; r++) {
            uint64_t t0 = bench_tsc();
            for (int i = 0; i < N; i++) dst[i] = ref_weight(col, dst[i], (uint32_t)a);
            uint64_t t1 = bench_tsc();
            BlendWeight256(dst, N, col, a);
            uint64_t t2 = bench_tsc();
            if (t1 - t0 < bs) bs = t1 - t0;
            if (t2 - t1 < bv) bv = t2 - t1;
        }
        report("weight256", bs, bv);
    }
}

int RunBootSelfTest() { int f = SelfTest(); blit_bench(); return f; }

}  // namespace BlitSIMD
