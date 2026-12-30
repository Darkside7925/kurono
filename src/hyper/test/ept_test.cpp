// host test of ept.cpp: g++ -fsanitize=address,undefined -g ept_test.cpp ../ept.cpp && ./a.out
#include "../ept.h"
#include <cstdio>
#include <cstdlib>
#include <map>

static std::map<uint64_t, uint64_t*> pages;
static uint64_t next_pa; static int budget;
static uint64_t page(uint64_t** va) {
    if (budget-- <= 0) return 0;
    *va = (uint64_t*)aligned_alloc(4096, 4096);
    for (int i = 0; i < 512; i++) (*va)[i] = 0;
    next_pa += 4096; pages[next_pa] = *va; return next_pa;
}
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)

// one byte at a time, straight from the manual, as the reference
static int ref_type(const HvMtrr& m, uint64_t pa) {
    if (!(m.def & 2048)) return 0;
    if ((m.def & 1024) && pa < 0x100000) {
        if (pa < 0x80000) return (m.fix[0] >> ((pa / 0x10000) * 8)) & 255;
        if (pa < 0xC0000) { uint64_t k = (pa - 0x80000) / 0x4000; return (m.fix[1 + k / 8] >> (k % 8 * 8)) & 255; }
        uint64_t k = (pa - 0xC0000) / 0x1000; return (m.fix[3 + k / 8] >> (k % 8 * 8)) & 255;
    }
    bool uc = false, wt = false, wb = false, other = false; int o = 0, n = 0;
    for (uint32_t i = 0; i < m.n; i++) {
        if (!(m.mask[i] & 2048)) continue;
        uint64_t k = m.mask[i] & m.phys_mask & ~4095ull;
        if ((pa & k) != (m.base[i] & k)) continue;
        n++; int t = m.base[i] & 255;
        if (t == 0) uc = true; else if (t == 4) wt = true; else if (t == 6) wb = true;
        else { if (other && o != t) uc = true; other = true; o = t; }
    }
    if (!n) return m.def & 255;
    if (uc) return 0;
    if (other) return (wt || wb) ? 0 : o;
    return wt ? 4 : 6;
}
// -1 = not mapped
static int walk(uint64_t root, uint64_t pa) {
    uint64_t e = pages[root][(pa >> 39) & 511];
    for (int s = 30; s >= 12; s -= 9) {
        if (!(e & 7)) return -1;
        e = pages[e & 0xFFFFFFFFF000ull][(pa >> s) & 511];
        if (!(e & 7)) return -1;
        if (s == 12 || (e & 0x80)) {
            uint64_t sz = 1ull << s;
            CHECK((e & 7) == 7 && (e & 0xFFFFFFFFF000ull) == (pa & ~(sz - 1)), "pa %llx entry %llx", (unsigned long long)pa, (unsigned long long)e);
            return (e >> 3) & 7;
        }
    }
    return -2;
}
static void run(const char* name, const HvMtrr& m, uint64_t top, uint64_t hole, uint64_t hl) {
    pages.clear(); next_pa = 0; budget = 100000;
    uint64_t root = hv_ept_build(m, top, hole, hl, page);
    CHECK(root, "%s: no root", name);
    auto one = [&](uint64_t pa) {
        if (pa >= top) return;
        int got = walk(root, pa), want = (pa >= hole && pa < hole + hl) ? -1 : ref_type(m, pa);
        CHECK(got == want, "%s: pa %llx got %d want %d", name, (unsigned long long)pa, got, want);
    };
    for (uint64_t pa = 0; pa < 0x200000; pa += 4096) one(pa);
    for (uint64_t pa = 0; pa < 0x200000000ull; pa += 0x200000) { one(pa); one(pa + 0x1FFFFF); }
    for (int i = 0; i < 200000; i++) one((((uint64_t)rand() << 31) ^ (uint64_t)rand()) & (top - 1));
    for (uint32_t i = 0; i < m.n; i++) { uint64_t b = m.base[i] & ~4095ull; one(b); one(b + 4096); if (b) one(b - 1); }
    one(hole - 1); one(hole); one(hole + hl - 1); one(hole + hl);
    printf("%s: %zu table pages\n", name, pages.size());
    if (hl) {   // seals: some inside large pages, over borders, over types; nothing else may change
        struct { uint64_t pa, len, keep; } s[] = { { 0x1000000, 0x1234000, 5 }, { 0x2235000, 0x3000, 1 }, { 0x3FFFF000, 0x2000, 1 }, { 0xFFF000, 0x1000, 1 } };
        for (auto& x : s) CHECK(hv_ept_protect(root, x.pa, x.len, x.keep, page, [](uint64_t p) { return pages[p]; }), "%s: protect", name);
        auto rights = [&](uint64_t pa) { uint64_t e = pages[root][(pa >> 39) & 511];
            for (int k = 30; ; k -= 9) { if (!(e & 7)) return 0; e = pages[e & 0xFFFFFFFFF000ull][(pa >> k) & 511]; if (k == 12 || (e & 0x80)) return (int)(e & 7); } };
        auto two = [&](uint64_t pa) {
            int want = pa >= hole && pa < hole + hl ? 0 : 7;
            if (want) for (auto& x : s) if (pa >= x.pa && pa < x.pa + x.len) want = (int)x.keep;
            CHECK(rights(pa) == want, "%s: rights of %llx are %d, want %d", name, (unsigned long long)pa, rights(pa), want);
            if (want) { uint64_t e = 0; (void)e; int t = -9; uint64_t en = pages[root][(pa >> 39) & 511];
                for (int k = 30; ; k -= 9) { en = pages[en & 0xFFFFFFFFF000ull][(pa >> k) & 511]; if (k == 12 || (en & 0x80)) { t = (en >> 3) & 7;
                    CHECK((en & 0xFFFFFFFFF000ull) == (pa & ~((1ull << k) - 1)), "%s: %llx leads elsewhere", name, (unsigned long long)pa); break; } }
                CHECK(t == ref_type(m, pa), "%s: type of %llx", name, (unsigned long long)pa); } };
        for (uint64_t pa = 0; pa < 0x42000000; pa += 0x1000) two(pa);
        for (uint64_t pa = 0x42000000; pa < top && pa < 0x500000000ull; pa += 0x200000) two(pa);
        printf("%s: %zu table pages with seals\n", name, pages.size());
    }
    budget = 2; CHECK(!hv_ept_build(m, top, hole, hl, page), "%s: must say when it runs out", name);
}
int main() {
    HvMtrr q = {}; q.phys_mask = (1ull << 40) - 1; q.def = 0xC06; q.n = 8;
    q.fix[0] = 0x0606060606060606; q.fix[1] = 0x0606060606060606; q.fix[2] = 0;
    for (int i = 3; i < 11; i++) q.fix[i] = 0x0505050505050505;
    q.base[0] = 0xC0000000; q.mask[0] = (q.phys_mask & ~0x3FFFFFFFull) | 2048;
    run("qemu", q, 1ull << 40, 0x7F800000, 0x400000);
    HvMtrr l = q; l.phys_mask = (1ull << 42) - 1; l.def = 0xC00;     // a laptop: default uncached, ram ranges on top
    auto rng = [&](int i, uint64_t b, uint64_t sz, int t) { l.base[i] = b | t; l.mask[i] = (l.phys_mask & ~(sz - 1)) | 2048; };
    rng(0, 0, 0x80000000, 6); rng(1, 0x7C000000, 0x4000000, 0); rng(2, 0x7B800000, 0x800000, 0);
    rng(3, 0x100000000, 0x100000000, 6); rng(4, 0x200000000, 0x200000000, 6); rng(5, 0x47F800000, 0x1000, 4);
    rng(6, 0x4000000000, 0x10000000, 1); rng(7, 0x40000000, 0x40000000, 4);
    run("laptop", l, 1ull << 42, 0x47F400000, 0x400000);
    HvMtrr off = q; off.def = 6; run("off", off, 1ull << 36, 0x1000000, 0x400000);
    // the real thing: 2 gb qemu, kurono's sealed ranges. how many pages of which size
    pages.clear(); next_pa = 0; budget = 1000;
    uint64_t r = hv_ept_build(q, 1ull << 40, 0x16000000, 0xC00000, page);
    struct { uint64_t pa, len, keep; } s[] = { { 0x1000000, 7684 << 10, 5 }, { 0x1000000 + (7684 << 10), 15844 << 10, 1 }, { 0x100000, 4096, 5 }, { 0x2828000, 4096, 1 }, { 0xFED90000, 4096, 0 } };
    for (auto& x : s) hv_ept_protect(r, x.pa, x.len, x.keep, page, [](uint64_t p) { return pages[p]; });
    uint64_t n[3] = {}; 
    for (uint64_t g = 0; g < 4; g++) { uint64_t e1 = pages[pages[r][0] & 0xFFFFFFFFF000ull][g]; if (e1 & 0x80) { n[0]++; continue; }
        for (int i = 0; i < 512; i++) { uint64_t e2 = pages[e1 & 0xFFFFFFFFF000ull][i]; if (e2 & 0x80) n[1]++; else if (e2 & 7) { n[2]++; printf("  4 kb pages in the 2 mb at %llx\n", (unsigned long long)(g << 30 | (uint64_t)i << 21)); } } }
    printf("first 4 gb: %llu of 1 gb, %llu of 2 mb, %llu times 2 mb in 4 kb pages\n", (unsigned long long)n[0], (unsigned long long)n[1], (unsigned long long)n[2]);
    puts(bad ? "FAIL" : "PASS"); return bad != 0;
}
