#pragma once
#include <stdint.h>
// pictures are colour planes predicted from neighbours, then adaptive rice codes,
// and later pictures may be stored as changes. the first byte is the step, with 1
// lossless and 3 small errors.
struct FsCtx { uint32_t a, n; };
static inline int fs_med(int l, int u, int ul) {
    int mx = l > u ? l : u, mn = l > u ? u : l;
    return ul >= mx ? mn : ul <= mn ? mx : l + u - ul;
}
// 0 = flat: the neighbours are no further apart than the allowed error
static inline uint32_t fs_grad(int l, int u, int ul, int near) {
    const int a = l > ul ? l - ul : ul - l, b = u > ul ? u - ul : ul - u;
    int d = a <= near && b <= near ? 0 : near ? (a + b + 2) / 3 : a + b;
    return d == 0 ? 0 : d < 3 ? 1 : d < 6 ? 2 : d < 11 ? 3 : d < 20 ? 4 : d < 36 ? 5 : d < 70 ? 6 : 7;
}
static inline uint32_t fs_rice(const FsCtx& c) { uint32_t k = 0; while ((c.n << k) < c.a && k < 7) k++; return k; }
static inline void fs_learn(FsCtx& c, uint32_t v) { c.a += v; if (++c.n == 64) { c.a = (c.a + 1) >> 1; c.n = 32; } }
#define FS_LONG 24u     // so many zeros: the value follows as it is

// w * h * channels bytes to out, red first. channels: 1 or 3. one: rows of one picture of a
// strip, 0 = not a strip. false = the data ends too soon.
bool fs_unpack(const uint8_t* src, uint32_t bytes, uint8_t* out, uint32_t w, uint32_t h, uint32_t channels, uint32_t one);
