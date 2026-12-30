#include "../kernel/heap.h"
#include "../kernel/types.h"

#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
// the kernel image is built without sse; the ring-3 apps are not, and the sse2 idct and colour convert
// decode a 1080x1920 jpeg about three times faster (host, -O2). (satoru)
#ifndef KUI_BACKEND_WAYLAND
#define STBI_NO_SIMD
#endif
#define STBI_NO_THREAD_LOCALS
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ASSERT(x)

// one-shot output buffer: the video player arms a buffer of exactly the frame's rgba size and the next
// allocation of that exact size gets it, so a 1080x1920 frame is not a fresh 8 MB map (about 2000 demand
// zero faults) plus an 8 MB copy every time. an armed buffer that is never taken stays the caller's. (satoru)
// per thread in ring 3: the video player decodes on several worker threads at once. (the kernel image
// has no tls and decodes on one thread.) (satoru)
#ifdef KUI_BACKEND_WAYLAND
#define STBI_GLUE_TLS __thread
#else
#define STBI_GLUE_TLS
#endif
static STBI_GLUE_TLS void* g_stbi_reuse = nullptr;
static STBI_GLUE_TLS size_t g_stbi_reuse_n = 0;
static STBI_GLUE_TLS bool g_stbi_reuse_taken = false;
static void* stbi_glue_malloc(size_t n) {
    if (g_stbi_reuse && n == g_stbi_reuse_n) {
        void* p = g_stbi_reuse;
        g_stbi_reuse = nullptr;
        g_stbi_reuse_taken = true;
        return p;
    }
    return KernelHeap::Alloc(n);
}
extern "C" void stbi_glue_arm(void* buf, size_t bytes) {
    g_stbi_reuse = buf; g_stbi_reuse_n = bytes; g_stbi_reuse_taken = false;
}
// disarm; true if the decode took the buffer (so it is now the result, or stb freed it). (satoru)
extern "C" bool stbi_glue_disarm(void) {
    bool t = g_stbi_reuse_taken;
    g_stbi_reuse = nullptr; g_stbi_reuse_n = 0; g_stbi_reuse_taken = false;
    return t;
}
#define STBI_MALLOC stbi_glue_malloc
#define STBI_REALLOC KernelHeap::Realloc
#define STBI_FREE KernelHeap::Free

#define STBI_memcpy memcpy
#define STBI_memset memset
#define STBI_abs(x) ((x)<0?-(x):(x))

// proper pow approximation for png gamma correction
static float stbi_pow_approx(float base, float exp) {
    if (base <= 0.0f) return 0.0f;
    if (exp == 0.0f) return 1.0f;
    if (exp == 1.0f) return base;
    // exp(exp * ln(base)) approximation using repeated squaring
    float result = 1.0f;
    float b = base;
    int n = (int)exp;
    float frac = exp - (float)n;
    // integer part
    if (n < 0) { b = 1.0f / b; n = -n; }
    for (int i = 0; i < n; i++) result *= b;
    // fractional part: linear interpolation for small fracs
    if (frac > 0.001f || frac < -0.001f) {
        result *= (1.0f + frac * (base - 1.0f));
    }
    return result;
}
#define STBI_pow(x,y) stbi_pow_approx(x,y)

// proper ldexp: x * 2^n (handles negative n)
static float stbi_ldexp_impl(float x, int n) {
    if (n >= 0) {
        for (int i = 0; i < n && i < 30; i++) x *= 2.0f;
    } else {
        for (int i = 0; i < -n && i < 30; i++) x *= 0.5f;
    }
    return x;
}
#define STBI_ldexp(x,n) stbi_ldexp_impl(x,n)

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

// gcc fortified function stub for freestanding builds
extern "C" void* __memset_chk(void* dest, int c, size_t len, size_t destlen) {
    (void)destlen;
    return memset(dest, c, len);
}
