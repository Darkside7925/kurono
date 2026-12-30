#include "ept.h"
//

#define GB  (1ull << 30)
#define MB2 (1ull << 21)
#define KB4 (1ull << 12)

static int fixed_type(const HvMtrr& m, uint64_t pa) {
    uint32_t reg, idx;
    if (pa < 0x80000)       { reg = 0; idx = (uint32_t)(pa >> 16); }
    else if (pa < 0xC0000)  { uint32_t k = (uint32_t)((pa - 0x80000) >> 14); reg = 1 + k / 8; idx = k & 7; }
    else                    { uint32_t k = (uint32_t)((pa - 0xC0000) >> 12); reg = 3 + k / 8; idx = k & 7; }
    return (int)((m.fix[reg] >> (idx * 8)) & 0xFF);
}

int hv_mtrr_type(const HvMtrr& m, uint64_t pa, uint64_t len) {
    if (!(m.def & (1u << 11))) return 0;                 // mtrrs off: all uncached
    if ((m.def & (1u << 10)) && pa < 0x100000) {
        if (len > KB4) return -1;
        return fixed_type(m, pa);
    }
    int type = -2;
    for (uint32_t i = 0; i < m.n; i++) {
        if (!(m.mask[i] & (1u << 11))) continue;
        uint64_t mask = m.mask[i] & m.phys_mask & ~0xFFFull;
        uint64_t diff = (pa ^ m.base[i]) & mask;
        if (diff & ~(len - 1)) continue;                 // outside, all of it
        if (mask & (len - 1)) return -1;                 // some of it inside
        int t = (int)(m.base[i] & 0xFF);
        if (type == -2 || type == t) type = t;
        else if ((type == 4 && t == 6) || (type == 6 && t == 4)) type = 4;   // wt wins over wb
        else type = 0;                                   // uc wins, anything else is undefined
    }
    return type == -2 ? (int)(m.def & 0xFF) : type;
}

uint64_t hv_ept_build(const HvMtrr& m, uint64_t top, uint64_t hole, uint64_t hole_len, HvPageFn page) {
    uint64_t *l4, *l3 = 0;
    uint64_t root = page(&l4);
    if (!root) return 0;
    for (uint64_t g = 0; g < top; g += GB) {
        uint32_t i3 = (uint32_t)((g >> 30) & 511);
        if (i3 == 0) {
            uint64_t p = page(&l3);
            if (!p) return 0;
            l4[g >> 39] = p | 7;
        }
        bool has_hole = hole < g + GB && hole + hole_len > g;
        int t = has_hole ? -1 : hv_mtrr_type(m, g, GB);
        if (t >= 0) { l3[i3] = g | ((uint64_t)t << 3) | 0x80 | 7; continue; }
        uint64_t* l2;
        uint64_t p2 = page(&l2);
        if (!p2) return 0;
        l3[i3] = p2 | 7;
        for (uint32_t i2 = 0; i2 < 512; i2++) {
            uint64_t a = g + i2 * MB2;
            if (a >= hole && a < hole + hole_len) continue;
            t = hv_mtrr_type(m, a, MB2);
            if (t >= 0) { l2[i2] = a | ((uint64_t)t << 3) | 0x80 | 7; continue; }
            uint64_t* l1;
            uint64_t p1 = page(&l1);
            if (!p1) return 0;
            l2[i2] = p1 | 7;
            for (uint32_t i1 = 0; i1 < 512; i1++) {
                uint64_t b = a + i1 * KB4;
                l1[i1] = b | ((uint64_t)hv_mtrr_type(m, b, KB4) << 3) | 7;
            }
        }
    }
    return root;
}

bool hv_ept_protect(uint64_t root, uint64_t pa, uint64_t len, uint64_t keep, HvPageFn page, HvVaFn va) {
    const uint64_t addr = 0x000FFFFFFFFFF000ull;
    uint64_t fresh = ~0ull;          // the 2 mb whose last-level table is new
    for (uint64_t end = pa + len; pa < end; ) {
        uint64_t* t = va(root);
        for (uint32_t shift = 39; ; shift -= 9) {
            uint64_t* e = &t[(pa >> shift) & 511];
            uint64_t size = 1ull << shift;
            if (!(*e & 7)) { pa = (pa & ~(size - 1)) + size; break; }          // not mapped at all
            bool leaf = shift == 12 || (*e & 0x80);
            if (leaf && ((pa & (size - 1)) || end - pa < size)) {               // only a part of it: split
                uint64_t* n; uint64_t p = page(&n);
                if (!p) return false;
                uint64_t step = size >> 9, low = *e & 0xFFF;
                if (shift == 21) low &= ~0x80ull;
                uint64_t base = *e & addr & ~(size - 1);
                for (uint32_t i = 0; i < 512; i++) n[i] = (base + i * step) | low;
                *e = p | 7;
                if (shift == 21) fresh = pa >> 21;
                leaf = false;
            }
            if (leaf) { *e = (*e & ~7ull) | keep; pa += size; break; }
            // a new copy instead of a change in place: kvm on hyper-v loses the second
            // change of a last-level table that is in use
            if (shift == 21 && fresh != pa >> 21) {
                uint64_t* n; uint64_t p = page(&n);
                if (!p) return false;
                const uint64_t* o = va(*e & addr);
                for (uint32_t i = 0; i < 512; i++) n[i] = o[i];
                *e = p | 7;
                fresh = pa >> 21;
            }
            t = va(*e & addr);
        }
    }
    return true;
}
