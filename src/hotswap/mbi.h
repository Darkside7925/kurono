#pragma once
#include <stdint.h>
// the start information for a kernel the keeper starts: the one of the first start, with our
// memory marked as taken, the screen as it is now and words on the command line. plain
// arithmetic, tested on the host (tools/hotswap/mbi_test.cpp).

struct HotHole { uint64_t at, len; };
struct HotScreen { uint64_t phys; uint32_t w, h, pitch, bpp; };

// words that start with one of these are dropped from the old command line
static inline bool hot_word_old(const char* s, uint32_t n) {
    static const char a[] = "kurono.hot=", b[] = "kurono.hot.";
    if (n < 11) return false;
    bool x = true, y = true;
    for (uint32_t i = 0; i < 11; i++) { if (s[i] != a[i]) x = false; if (s[i] != b[i]) y = false; }
    // the test's own words stay
    static const char keep[] = "kurono.hot.test";
    bool k = n >= 15;
    for (uint32_t i = 0; k && i < 15; i++) if (s[i] != keep[i]) k = false;
    return (x || y) && !k;
}

// returns the length, 0 when src is damaged or dst too small
static inline uint32_t hot_build_mbi(const uint8_t* src, uint32_t len, const HotHole* hole, uint32_t nhole,
                                     const HotScreen* scr, const char* words, uint8_t* dst, uint32_t max) {
    auto rd32 = [](const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); };
    auto rd64 = [&](const uint8_t* p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); };
    uint32_t out = 8;
    bool full = false, had = false, map = false;
    auto put = [&](uint64_t v, uint32_t n) { for (uint32_t i = 0; i < n; i++) { if (out >= max) { full = true; return; } dst[out++] = (uint8_t)(v >> (8 * i)); } };
    auto pad = [&]() { while ((out & 7) && !full) put(0, 1); };
    auto size_at = [&](uint32_t at) { if (!full) for (uint32_t i = 0; i < 4; i++) dst[at + 4 + i] = (uint8_t)((out - at) >> (8 * i)); };
    if (len < 16 || rd32(src) > len || rd32(src) < 16 || max < 16) return 0;
    len = rd32(src);
    auto cmdline = [&](const uint8_t* s, uint32_t n) {
        uint32_t at = out, i = 0;
        bool any = false;
        put(1, 4); put(0, 4);
        while (i < n && s[i]) {
            while (i < n && s[i] == ' ') i++;
            uint32_t a = i;
            while (i < n && s[i] && s[i] != ' ') i++;
            if (i == a || hot_word_old((const char*)s + a, i - a)) continue;
            if (any) put(' ', 1);
            for (uint32_t k = a; k < i; k++) put(s[k], 1);
            any = true;
        }
        if (any && words[0]) put(' ', 1);
        for (uint32_t k = 0; words[k]; k++) put((uint8_t)words[k], 1);
        put(0, 1);
        size_at(at); pad();
        had = true;
    };
    // the screen first: the boot code looks at the first one it finds
    if (scr && scr->phys) {
        put(8, 4); put(32, 4); put(scr->phys, 8); put(scr->pitch, 4); put(scr->w, 4); put(scr->h, 4);
        put(scr->bpp, 1); put(1, 1); put(0, 1); put(0, 1);
        pad();
    }
    for (uint32_t at = 8; ; ) {
        if (at + 8 > len) return 0;
        uint32_t type = rd32(src + at), size = rd32(src + at + 4);
        if (type == 0) break;
        if (size < 8 || size > len - at) return 0;
        const uint8_t* t = src + at;
        if (type == 1) { if (!had) cmdline(t + 8, size - 8); }
        else if (type == 6 && size >= 16 && rd32(t + 8) >= 20 && rd32(t + 8) <= size) {
            uint32_t es = rd32(t + 8), start = out;
            map = true;
            put(6, 4); put(0, 4); put(24, 4); put(0, 4);
            for (uint64_t e = 16; e + es <= size; e += es) {
                uint64_t b = rd64(t + e), z = b + rd64(t + e + 8);
                uint32_t ty = rd32(t + e + 16);
                auto one = [&](uint64_t lo, uint64_t hi, uint32_t kind) { if (hi > lo) { put(lo, 8); put(hi - lo, 8); put(kind, 4); put(0, 4); } };
                if (ty != 1) { one(b, z, ty); continue; }
                // cut the holes out in order of address
                while (b < z) {
                    uint64_t h0 = z, h1 = z;
                    for (uint32_t k = 0; k < nhole; k++) {
                        uint64_t lo = hole[k].at > b ? hole[k].at : b, hi = hole[k].at + hole[k].len < z ? hole[k].at + hole[k].len : z;
                        if (lo < hi && lo < h0) { h0 = lo; h1 = hi; }
                    }
                    one(b, h0, 1); one(h0, h1, 2);
                    b = h1;
                }
            }
            size_at(start); pad();
        }
        // modules, section headers and the setup's pictures lie in memory that is long used for
        // something else; the workshop's channel belongs to one start only
        else if (type != 3 && type != 9 && type != 0x4B57 && type != 0x4B43 && !(type == 8 && scr && scr->phys)) {
            for (uint32_t i = 0; i < size; i++) put(t[i], 1);
            pad();
        }
        at += (size + 7) & ~7u;
    }
    if (!had) cmdline(src, 0);
    put(0, 4); put(8, 4);
    if (full || !map) return 0;
    for (uint32_t i = 0; i < 4; i++) { dst[i] = (uint8_t)(out >> (8 * i)); dst[4 + i] = 0; }
    return out;
}
