// host test of the start information builder:
//   g++ -O1 -g -fsanitize=address,undefined tools/hotswap/mbi_test.cpp -o /tmp/mbi_test && /tmp/mbi_test
#include "../../src/hotswap/mbi.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <vector>
static int bad = 0;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); bad++; } } while (0)
typedef std::vector<uint8_t> V;
static void u32(V& v, uint32_t x) { for (int i = 0; i < 4; i++) v.push_back((uint8_t)(x >> (8 * i))); }
static void u64(V& v, uint64_t x) { u32(v, (uint32_t)x); u32(v, (uint32_t)(x >> 32)); }
static void pad(V& v) { while (v.size() & 7) v.push_back(0); }
static void end(V& v) { u32(v, 0); u32(v, 8); uint32_t n = (uint32_t)v.size(); memcpy(v.data(), &n, 4); }
static V start(const char* cl, const std::vector<std::vector<uint64_t>>& map) {
    V v; u32(v, 0); u32(v, 0);
    u32(v, 1); u32(v, 8 + (uint32_t)strlen(cl) + 1);
    for (const char* p = cl;; p++) { v.push_back((uint8_t)*p); if (!*p) break; }
    pad(v);
    u32(v, 8); u32(v, 32); u64(v, 0x80000000); u32(v, 4096); u32(v, 1024); u32(v, 768); u32(v, 0x120); pad(v);
    u32(v, 3); u32(v, 20); u32(v, 0x1000); u32(v, 0x2000); u32(v, 0); pad(v);
    u32(v, 6); u32(v, 16 + 24 * (uint32_t)map.size()); u32(v, 24); u32(v, 0);
    for (auto& e : map) { u64(v, e[0]); u64(v, e[1]); u32(v, (uint32_t)e[2]); u32(v, 0); }
    end(v); return v;
}
static const uint8_t* tag(const uint8_t* b, uint32_t type, int* count = nullptr) {
    const uint8_t* f = nullptr; uint32_t len; memcpy(&len, b, 4); int n = 0;
    for (uint32_t at = 8; at < len;) {
        uint32_t t, s; memcpy(&t, b + at, 4); memcpy(&s, b + at + 4, 4);
        if (t == type) { if (!f) f = b + at; n++; }
        if (!t) break;
        at += (s + 7) & ~7u;
    }
    if (count) *count = n;
    return f;
}
int main() {
    static uint8_t out[0x8000], two[0x8000];
    HotHole h[3] = { { 0x1C200000, 0x50000 }, { 0x100000000, 0x3000000 }, { 0x103000000, 0x3000000 } };
    HotScreen s = { 0xC0000000, 1280, 800, 5120, 32 };
    V a = start("efi kurono.x=1 kurono.hot=0x5 kurono.hot.break=panic0 kurono.hot.test=1",
                { { 0, 0x9F000, 1 }, { 0x100000, 0x7FF00000, 1 }, { 0x80000000, 0x1000, 2 }, { 0x100000000, 0x80000000, 1 } });
    uint32_t n = hot_build_mbi(a.data(), (uint32_t)a.size(), h, 3, &s, "kurono.hot=0x1c200000", out, sizeof(out));
    CHECK(n > 0 && !(n & 7));
    CHECK(!strcmp((const char*)tag(out, 1) + 8, "efi kurono.x=1 kurono.hot.test=1 kurono.hot=0x1c200000"));
    int c; const uint8_t* f = tag(out, 8, &c); uint64_t fb; memcpy(&fb, f + 8, 8);
    CHECK(c == 1 && fb == 0xC0000000 && f == out + 8);
    CHECK(!tag(out, 3));
    const uint8_t* m = tag(out, 6); uint32_t ms; memcpy(&ms, m + 4, 4);
    uint64_t want[][3] = { { 0, 0x9F000, 1 }, { 0x100000, 0x1C100000, 1 }, { 0x1C200000, 0x50000, 2 }, { 0x1C250000, 0x63DB0000, 1 },
                           { 0x80000000, 0x1000, 2 }, { 0x100000000, 0x3000000, 2 }, { 0x103000000, 0x3000000, 2 }, { 0x106000000, 0x7A000000, 1 } };
    CHECK((ms - 16) / 24 == 8);
    for (int i = 0; i < 8; i++) for (int k = 0; k < 3; k++) { uint64_t v = 0; memcpy(&v, m + 16 + i * 24 + k * 8, k == 2 ? 4 : 8); CHECK(v == want[i][k]); }
    // the result taken as the source gives the same again: ten swaps do not make it grow
    uint32_t n2 = hot_build_mbi(out, n, h, 3, &s, "kurono.hot=0x1c200000", two, sizeof(two));
    CHECK(n2 == n && !memcmp(out, two, n));
    // damaged input never reads or writes outside (the sanitizer says so)
    srand(1);
    for (int i = 0; i < 200000; i++) {
        V b = a;
        for (int k = 0; k < 1 + rand() % 6; k++) b[(size_t)rand() % b.size()] = (uint8_t)rand();
        uint8_t* e = (uint8_t*)malloc(b.size()); memcpy(e, b.data(), b.size());
        uint32_t max = 16 + (uint32_t)rand() % 1000;
        uint8_t* o = (uint8_t*)malloc(max);
        uint32_t r = hot_build_mbi(e, (uint32_t)b.size(), h, 3, &s, "kurono.hot=0x1c200000", o, max);
        CHECK(r <= max);
        free(e); free(o);
    }
    if (bad) printf("%d failed\n", bad); else printf("mbi: ok\n");
    return bad != 0;
}
