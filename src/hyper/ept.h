#pragma once
#include <stdint.h>
// the identity ept and the memory types it must carry: under an ept the cpu ignores
// the mtrrs for the guest. plain arithmetic, tested on the host (test/ept_test.cpp).

struct HvMtrr {
    uint64_t def;           // 0x2ff
    uint64_t fix[11];       // 0x250, 0x258, 0x259, 0x268..0x26f
    uint64_t base[32], mask[32];
    uint32_t n;
    uint64_t phys_mask;     // the implemented address bits
};

// the type of [pa, pa+len), len a power of two and pa aligned to it, or -1 when
// it is not the same everywhere in there. never -1 for 4 kb.
int hv_mtrr_type(const HvMtrr& m, uint64_t pa, uint64_t len);

// one zeroed page; va through *va, returns the physical address, 0 when out
typedef uint64_t (*HvPageFn)(uint64_t** va);

// identity map of [0, top), leaving out [hole, hole+hole_len) (2 mb aligned).
// returns the physical address of the pml4, 0 when out of pages.
uint64_t hv_ept_build(const HvMtrr& m, uint64_t top, uint64_t hole, uint64_t hole_len, HvPageFn page);

// sets the rights of [pa, pa+len) (4 kb steps): keep = 5 read and run, 1 read only, 7 all.
// splits large pages where needed. false when out of pages; nothing is half open then,
// the part done so far is protected.
typedef uint64_t* (*HvVaFn)(uint64_t pa);
bool hv_ept_protect(uint64_t root, uint64_t pa, uint64_t len, uint64_t keep, HvPageFn page, HvVaFn va);
