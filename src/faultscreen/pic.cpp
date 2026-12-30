#include "pic.h"

struct Bits {
    const uint8_t* p; uint32_t left, past; uint64_t v; uint32_t n;
    void fill() { while (n <= 56) { uint8_t b = 0; if (left) { b = *p++; left--; } else past++; v |= (uint64_t)b << (56 - n); n += 8; } }
    uint32_t get(uint32_t k) { if (!k) return 0; fill(); uint32_t r = (uint32_t)(v >> (64 - k)); v <<= k; n -= k; return r; }
    // zeros before a one, the one is taken as well; FS_LONG zeros stand alone
    uint32_t zeros() {
        fill();
        uint32_t z = v ? (uint32_t)__builtin_clzll(v) : 64;
        if (z >= FS_LONG) { v <<= FS_LONG; n -= FS_LONG; return FS_LONG; }
        v <<= z + 1; n -= z + 1; return z;
    }
};

bool fs_unpack(const uint8_t* src, uint32_t bytes, uint8_t* out, uint32_t w, uint32_t h, uint32_t channels, uint32_t one) {
    if (!bytes || (src[0] != 1 && src[0] != 3)) return false;
    const int step = src[0], near = step / 2;
    Bits b = { src + 1, bytes - 1, 0, 0, 0 };
    FsCtx c[2][3][8];
    for (auto& m : c) for (auto& p : m) for (auto& x : p) { x.a = 16; x.n = 4; }
    const uint32_t line = w * channels, ch = channels;
    for (uint32_t y = 0; y < h; y++) for (uint32_t k = 0; k < ch; k++) {
        if (b.past > 16) return false;
        // red and blue are kept as their difference to green, which is there already
        const uint32_t at = ch == 1 ? 0 : k == 0 ? 1 : k == 1 ? 0 : 2;
        const int32_t g = k ? 1 - (int32_t)at : 0;
        uint8_t* o = out + (uint64_t)y * line + at;
        // later pictures of a strip: this row may be told as its change since the picture before
        const bool since = one && y >= one && b.get(1);
        const uint64_t back = since ? (uint64_t)one * line : 0;
        const uint8_t* up = y && (!since || y % one) ? o - line : 0;
        auto plain = [&](const uint8_t* q) -> int { return k ? (uint8_t)(q[0] - q[g]) : q[0]; };
        auto value = [&](const uint8_t* q) -> int { return since ? (uint8_t)(plain(q) - plain(q - back) + 128) : plain(q); };
        auto put = [&](uint8_t* q, int v) { if (since) v = (uint8_t)(v - 128 + plain(q - back)); q[0] = (uint8_t)(k ? v + q[g] : v); };
        int l = up ? value(up) : since ? 128 : 0, ul = l;
        for (uint32_t x = 0; x < w; x++, o += ch) {
            int u = up ? value(up + x * ch) : l;
            if (!up) ul = l;
            uint32_t e = fs_grad(l, u, ul, near);
            if (!e) {
                const uint32_t z = b.zeros();
                if (z >= FS_LONG) return false;
                uint32_t run = ((1u << z) | b.get(z)) - 1;
                if (run > w - x) return false;
                for (; run; run--, x++, o += ch) put(o, l);
                if (x >= w) break;
                u = up ? value(up + x * ch) : l;
                ul = up ? (x ? value(up + (x - 1) * ch) : u) : l;
                e = fs_grad(l, u, ul, near);
            }
            FsCtx& q = c[since][k][e];
            const uint32_t r = fs_rice(q), z = b.zeros(), v = z >= FS_LONG ? b.get(8) : (z << r) | b.get(r);
            fs_learn(q, v);
            l = (uint8_t)(fs_med(l, u, ul) + ((v & 1) ? -(int)((v + 1) >> 1) : (int)(v >> 1)) * step);
            put(o, l);
            ul = u;
        }
    }
    return b.past <= 16;
}
