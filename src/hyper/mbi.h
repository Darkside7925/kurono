#pragma once
#include <stdint.h>
// the multiboot2 information for a restarted kurono: the one of the first start with
// the hypervisor's memory marked as taken and a word on the command line. plain
// arithmetic, tested on the host (test/mbi_test.cpp).

// returns the length, 0 when src is damaged or dst too small. *digit is the offset of the
// one character in "kurono.hyper.back=N" that counts.
static inline uint32_t hyper_build_mbi(const uint8_t* src, uint32_t len, uint64_t hole, uint64_t hole_len,
                                       uint8_t* dst, uint32_t max, uint32_t* digit) {
    auto rd32 = [](const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); };
    auto rd64 = [&](const uint8_t* p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); };
    uint32_t out = 8;
    bool full = false;
    auto put = [&](uint64_t v, uint32_t n) { for (uint32_t i = 0; i < n; i++) { if (out >= max) { full = true; return; } dst[out++] = (uint8_t)(v >> (8 * i)); } };
    auto pad = [&]() { while ((out & 7) && !full) put(0, 1); };
    static const char word[] = " kurono.hyper.back=0";
    *digit = 0;
    if (len < 16 || rd32(src) > len || max < 16) return 0;
    len = rd32(src);
    auto cmdline = [&](const uint8_t* s, uint32_t n) {
        uint32_t at = out;
        put(1, 4); put(0, 4);
        for (uint32_t i = 0; i < n && s[i]; i++) put(s[i], 1);
        for (uint32_t i = 0; word[i]; i++) put((uint8_t)word[i], 1);
        *digit = out - 1;
        put(0, 1);
        if (!full) for (uint32_t i = 0; i < 4; i++) dst[at + 4 + i] = (uint8_t)((out - at) >> (8 * i));
        pad();
    };
    for (uint32_t at = 8; ; ) {
        if (at + 8 > len) return 0;
        uint32_t type = rd32(src + at), size = rd32(src + at + 4);
        if (type == 0) break;
        if (size < 8 || size > len - at) return 0;
        const uint8_t* t = src + at;
        if (type == 1) { if (!*digit) cmdline(t + 8, size - 8); }
        else if (type == 6 && size >= 16 && rd32(t + 8) >= 20 && rd32(t + 8) <= size) {
            uint32_t es = rd32(t + 8), start = out;
            put(6, 4); put(0, 4); put(24, 4); put(0, 4);
            for (uint64_t e = 16; e + es <= size; e += es) {
                uint64_t b = rd64(t + e), n = rd64(t + e + 8), z = b + n;
                uint32_t ty = rd32(t + e + 16);
                auto one = [&](uint64_t lo, uint64_t hi, uint32_t kind) { if (hi > lo) { put(lo, 8); put(hi - lo, 8); put(kind, 4); put(0, 4); } };
                uint64_t h0 = hole > b ? hole : b, h1 = hole + hole_len < z ? hole + hole_len : z;
                if (ty == 1 && h0 < h1) { one(b, h0, 1); one(h0, h1, 2); one(h1, z, 1); }
                else one(b, z, ty);
            }
            if (!full) for (uint32_t i = 0; i < 4; i++) dst[start + 4 + i] = (uint8_t)((out - start) >> (8 * i));
            pad();
        }
        // 0x4B48 is the key of the hypervisor: it has it, nobody else may keep it.
        // modules and section headers lie in memory that is long used for something else
        else if (type != 3 && type != 9 && type != 0x4B57 && type != 0x4B48) { for (uint32_t i = 0; i < size; i++) put(t[i], 1); pad(); }
        at += (size + 7) & ~7u;
    }
    if (!*digit) cmdline(src, 0);
    put(0, 4); put(8, 4);
    if (full) return 0;
    for (uint32_t i = 0; i < 4; i++) { dst[i] = (uint8_t)(out >> (8 * i)); dst[4 + i] = 0; }
    return out;
}
