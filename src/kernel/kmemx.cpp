#include "kmemx.h"
#include "kmemx_internal.h"
#include "kmemx_lz4.h"
#include "kmemx_pool.h"
#include "pmm.h"
#include "heap.h"
#include "vmm.h"
#include "panic.h"
#include "../drivers/serial.h"
#include "../drivers/cpu_detect.h"
#include "../drivers/timer.h"     // adaptive pool hysteresis clock
#include "../proc/spinlock.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"          // tlb shootdown before freeing a compressed page's frame
#include "../linux/ls_internal.h" // mm_lock_as around the pte swaps
#include "../virt/ept.h"          // ept leaf walk for hypervisor guest-page compression
#include "../virt/hvcalls.h"      // the hypervisor owns the real guest ept while its calls are on

// this is the KMemX engine core for stage 2: pool, metadata table, stats,
// never-compress list and byte primitives. the self-test round-trips 1000 pages.

namespace KMemX {

namespace {

// engine state
bool      g_inited   = false;
bool      g_enabled  = false;       // user toggle (stage 11) - off until enabled
int       g_pool_pct = 20;          // default 20% of ram
int       g_threshold = 8;          // base generation threshold
Pressure  g_pressure = PRESS_GREEN;
Stats     g_stats;
Spinlock  g_lock;                   // protects the metadata table

// adaptive pool state
// the pool starts empty and grows only under pressure (MaintainPool). a store
// that finds the pool full sets g_pool_starved so the next tick grows.
bool      g_lowram_off   = false;   // below the ram floor: fully off
bool      g_pool_starved = false;
uint32_t  g_last_press_ms = 0;      // last tick that saw yellow or worse
uint32_t  g_last_grow_ms  = 0;
uint32_t  g_last_gc_ms    = 0;
uint32_t  g_last_scan_taken_ms = 0; // last scan that took at least one page
bool      g_scan_active_as = false;  // kurono.kmxactive=1: also scan spaces with a running task
bool      g_zero_only = false;       // kurono.kmxzero=1: only all-zero pages (the old conservative mode)
constexpr uint64_t KMEMX_MIN_RAM = 240ULL * 1024 * 1024;   // ~256mb floor, minus firmware holes
// an entry whose address space looked dead at one gc pass; freed if it still
// looks dead at the next one.
constexpr uint16_t KMETA_ORPHAN = 1 << 4;

// flat metadata table (open-addressed hash on (as,vaddr))
// sized at init to ~ (pool_bytes / 1500) entries (avg blob ~1.5kb) rounded up to
// a power of two, capped. open addressing keeps it pointer-free + cache-friendly
// for the fault-path lookup.
PageMeta* g_meta      = nullptr;
uint32_t  g_meta_cap  = 0;          // power-of-two table size
uint32_t  g_meta_mask = 0;
uint32_t  g_meta_live = 0;
// the table is deferred on a normal boot (Init(lazy=true)): an idle machine that
// never leaves green reserves nothing. the first pressure tick allocates it once
// and it then stays (ReleaseResources frees it when the engine is switched off).
bool      g_meta_lazy  = false;
int       g_meta_claim = 0;

// compress/decompress scratch (pre-allocated; never malloc'd on hot path)
uint8_t*  g_scratch_hash = nullptr;   // lz4 compressor hash table
uint8_t*  g_scratch_comp = nullptr;   // CompressBound(4096) staging buffer
uint8_t*  g_scratch_dda  = nullptr;   // dedup decompress buffer A (4kb)
uint8_t*  g_scratch_ddb  = nullptr;   // dedup decompress buffer B (4kb)
constexpr int PAGE = 4096;

// never-compress physical ranges
struct NeverRange { uint64_t base; uint64_t end; const char* who; };
constexpr int MAX_NEVER = 64;
NeverRange g_never[MAX_NEVER];
int        g_never_count = 0;

// guest ept roots (stage 9)
struct GuestReg { uint64_t ept_root; const char* name; };
constexpr int MAX_GUESTS = 8;
GuestReg g_guests[MAX_GUESTS];
int      g_guest_count = 0;

// two compressed pages with identical bytes share one pool extent. it is freed only
// when the last referencing page faults in, so refs live here keyed by pool_off.
struct DedupRef { uint32_t pool_off; uint32_t refs; };
constexpr int MAX_DEDUP = 4096;
DedupRef g_dedup[MAX_DEDUP];
int      g_dedup_count = 0;   // live shared-extent entries (diagnostic)

// find the refcount entry for a shared pool_off, or -1.
static int dedup_find(uint32_t pool_off) {
    for (int i = 0; i < MAX_DEDUP; i++)
        if (g_dedup[i].refs != 0 && g_dedup[i].pool_off == pool_off) return i;
    return -1;
}
// get-or-create the refcount entry for a shared extent, seeded to `init`.
static int dedup_intern(uint32_t pool_off, uint32_t init) {
    int idx = dedup_find(pool_off);
    if (idx >= 0) return idx;
    for (int i = 0; i < MAX_DEDUP; i++) {
        if (g_dedup[i].refs == 0) {
            g_dedup[i].pool_off = pool_off;
            g_dedup[i].refs = init;
            g_dedup_count++;
            return i;
        }
    }
    return -1;   // table full -> dedup declines this merge
}

// fnv-1a-ish hash of (as,vaddr) -> table slot.
static inline uint32_t meta_hash(uint64_t as, uint64_t vaddr) {
    uint64_t h = 1469598103934665603ULL;
    h = (h ^ (as >> 12)) * 1099511628211ULL;
    h = (h ^ (vaddr >> 12)) * 1099511628211ULL;
    return (uint32_t)(h ^ (h >> 32)) & g_meta_mask;
}

// find the slot holding (as,vaddr), or -1. open-addressed linear probe.
static int meta_find(uint64_t as, uint64_t vaddr) {
    if (!g_meta) return -1;
    uint32_t i = meta_hash(as, vaddr);
    for (uint32_t probe = 0; probe <= g_meta_mask; probe++) {
        PageMeta& m = g_meta[i];
        if (m.address_space == 0 && m.pool_off == KMEMX_POOL_NULL) return -1;  // empty -> not present
        if (m.address_space == as && m.vaddr == vaddr && m.pool_off != KMEMX_POOL_NULL) return (int)i;
        i = (i + 1) & g_meta_mask;
    }
    return -1;
}

// claim a free slot for (as, vaddr); returns the slot or -1 when the table is full.
// a slot is free when address_space==0 and pool_off==NULL; delete backfills rather
// than leaving a tombstone, see meta_erase.
static int meta_insert(uint64_t as, uint64_t vaddr) {
    if (!g_meta) return -1;
    uint32_t i = meta_hash(as, vaddr);
    for (uint32_t probe = 0; probe <= g_meta_mask; probe++) {
        PageMeta& m = g_meta[i];
        if (m.pool_off == KMEMX_POOL_NULL) {   // free (or freshly-erased) slot
            m.address_space = as;
            m.vaddr = vaddr;
            return (int)i;
        }
        i = (i + 1) & g_meta_mask;
    }
    return -1;
}

// erase slot `idx` and repair the probe chain (robin-hood-free backward shift)
// so meta_find never stops early at a hole.
static void meta_erase(int idx) {
    if (idx < 0) return;
    uint32_t i = (uint32_t)idx;
    g_meta[i].address_space = 0;
    g_meta[i].vaddr = 0;
    g_meta[i].pool_off = KMEMX_POOL_NULL;
    // shift subsequent entries back into the hole if they probed past it.
    uint32_t j = (i + 1) & g_meta_mask;
    while (g_meta[j].pool_off != KMEMX_POOL_NULL) {
        uint32_t home = meta_hash(g_meta[j].address_space, g_meta[j].vaddr);
        // is `home` cyclically within (i, j]? if so, j can move back to i.
        bool can_move;
        if (i <= j) can_move = !(home > i && home <= j);
        else        can_move = !(home > i || home <= j);
        if (can_move) {
            g_meta[i] = g_meta[j];
            g_meta[j].address_space = 0;
            g_meta[j].vaddr = 0;
            g_meta[j].pool_off = KMEMX_POOL_NULL;
            i = j;
        }
        j = (j + 1) & g_meta_mask;
    }
}

static uint32_t next_pow2(uint32_t v) {
    uint32_t p = 1;
    while (p < v) p <<= 1;
    return p;
}

// timing (rdtsc -> ns for the latency stats + invisibility budget)
static inline uint64_t rdtsc() {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
// tsc ticks per microsecond (cached; pre-warmed in Init so the fault path never
// pays the CPUDetect::GetInfo() cost). guards against a 0 freq.
static uint64_t g_tsc_per_us = 0;
static inline void timing_prewarm() {
    if (g_tsc_per_us == 0) {
        uint64_t hz = CPUDetect::GetInfo().frequency.tsc_frequency;
        g_tsc_per_us = hz ? (hz / 1000000ULL) : 1000;   // assume ~1ghz if unknown
        if (g_tsc_per_us == 0) g_tsc_per_us = 1000;
    }
}
static inline uint64_t tsc_to_ns(uint64_t cycles) {
    if (g_tsc_per_us == 0) timing_prewarm();
    return (cycles * 1000ULL) / g_tsc_per_us;
}

}  // namespace

// a page whose whole snapshot is zero. declared here for IsCompressible (which
// lets a zero page through even inside a live stack window: an all-zero stack
// page holds no live frame, and a later push faults it back as zeros).
static bool page_is_zero(const uint8_t* p);

// store / retrieve primitives (the pool round-trip core)
// compress `src` (4kb) and store the blob + a metadata entry keyed (as,vaddr).
// returns the slot index, or -1 on failure (table/pool full). crc32 of the
// ORIGINAL page is recorded for verify-on-retrieve. internal; CompressPage()
// and the self-test call it. caller holds g_lock.
static int store_compressed_locked(uint64_t as, uint64_t vaddr,
                                    const uint8_t* src, uint32_t pte_flags) {
    // the tables can be released while the engine is off; a racing caller
    // that passed its unlocked enabled check must find nothing here.
    if (!g_meta || !g_scratch_comp || !g_scratch_hash) return -1;
    uint32_t crc = KMemXLZ4::Crc32(src, PAGE);
    int csz = KMemXLZ4::Compress(src, PAGE, g_scratch_comp,
                                 KMemXLZ4::CompressBound(PAGE), g_scratch_hash);
    uint16_t flags = KMETA_NONE;
    const uint8_t* blob;
    uint32_t blob_len;
    if (csz <= 0 || csz >= PAGE) {
        // incompressible (or expanded): store the raw page.
        flags = KMETA_RAW;
        blob = src;
        blob_len = PAGE;
        g_stats.compress_fail++;
    } else {
        blob = g_scratch_comp;
        blob_len = (uint32_t)csz;
    }

    uint32_t off = KMemXPool::Alloc(blob_len);
    if (off == KMEMX_POOL_NULL) { g_pool_starved = true; return -1; }   // pool full: grow next tick

    int slot = meta_insert(as, vaddr);
    if (slot < 0) { KMemXPool::Free(off, blob_len); return -1; }   // table full

    void* dst = KMemXPool::Ptr(off);
    memcpy(dst, blob, blob_len);

    PageMeta& m = g_meta[slot];
    m.pool_off = off;
    m.comp_size = (uint16_t)blob_len;
    m.flags = flags;
    m.crc32 = crc;
    m.orig_pte_flags = pte_flags;
    m.dedup_refs = 1;
    m.generation = 0;
    m.lock_bit = 0;

    g_meta_live++;
    g_stats.pages_in++;
    g_stats.live_pages = g_meta_live;
    g_stats.pool_used = KMemXPool::UsedBytes();
    return slot;
}

// retrieve the page for slot `idx` into `dst` (4kb), verifying crc32. returns
// true on success; a crc mismatch returns false AND the caller must panic
// (silent memory corruption). does NOT free the slot. caller holds g_lock.
static bool retrieve_compressed_locked(int idx, uint8_t* dst) {
    PageMeta& m = g_meta[idx];
    void* src = KMemXPool::Ptr(m.pool_off);
    if (!src) return false;
    if (m.flags & KMETA_RAW) {
        memcpy(dst, src, PAGE);
    } else {
        int dsz = KMemXLZ4::Decompress((const uint8_t*)src, m.comp_size, dst, PAGE);
        if (dsz != PAGE) return false;   // malformed blob
    }
    uint32_t crc = KMemXLZ4::Crc32(dst, PAGE);
    if (crc != m.crc32) {
        g_stats.panics_avoided++;        // a crc mismatch is fatal; counted for diag
        return false;
    }
    return true;
}

// free slot `idx`'s pool extent + metadata. caller holds g_lock. dedup-aware: a
// shared extent (KMETA_DEDUP) is only returned to the pool when its last
// reference is freed; until then we just drop this page's metadata + refcount.
//
static void free_slot_locked(int idx) {
    PageMeta& m = g_meta[idx];
    if (m.pool_off == KMEMX_POOL_NULL) return;

    if (m.flags & KMETA_DEDUP) {
        // a deduped page: decrement the shared extent's refcount and free the pool
        // bytes only when the LAST reference goes (refs reaches 0). the refcount
        // == the number of metas pointing at this extent, so the entry stays live
        // (even at refs==1) until its final page is freed.
        int d = dedup_find(m.pool_off);
        if (d >= 0) {
            if (g_dedup[d].refs > 0) g_dedup[d].refs--;
            if (g_dedup[d].refs == 0) {
                KMemXPool::Free(m.pool_off, m.comp_size);
                g_stats.pool_used = KMemXPool::UsedBytes();
                g_dedup[d].pool_off = 0;
                g_dedup_count--;
            }
            // every freed deduped page (except the one keeping the extent) gives
            // back its saved bytes; track the live dedup-eliminated count.
            if (g_stats.dedup_saved > 0) g_stats.dedup_saved--;
        }
        meta_erase(idx);
        g_meta_live--;
        g_stats.live_pages = g_meta_live;
        return;
    }

    KMemXPool::Free(m.pool_off, m.comp_size);
    meta_erase(idx);
    g_meta_live--;
    g_stats.live_pages = g_meta_live;
    g_stats.pool_used = KMemXPool::UsedBytes();
}

// the vmm reports when a compressed leaf is mapped, unmapped, changed or about to
// be copied by fork. without that, a fork child could inherit an empty page.
static int DecompressMatching(uint64_t as, bool all);   // defined below

static void kmemx_forget_page(uint64_t as, uint64_t vaddr) {
    if (!g_meta) return;
    vaddr &= ~0xFFFULL;
    uint64_t f; g_lock.LockIrqSave(&f);
    if (g_meta) {
        int idx = meta_find(as, vaddr);
        if (idx >= 0) free_slot_locked(idx);
    }
    g_lock.UnlockIrqRestore(f);
}

static void kmemx_update_page_flags(uint64_t as, uint64_t vaddr, uint64_t new_flags) {
    if (!g_meta) return;
    vaddr &= ~0xFFFULL;
    uint64_t f; g_lock.LockIrqSave(&f);
    if (g_meta) {
        int idx = meta_find(as, vaddr);
        if (idx >= 0)
            g_meta[idx].orig_pte_flags = (uint32_t)(new_flags &
                (PTE_WRITABLE | PTE_USER | PTE_PWT | PTE_PCD | PTE_GLOBAL | PTE_NX));
    }
    g_lock.UnlockIrqRestore(f);
}

// restore every compressed page of `as` and report whether any entry that
// still belongs to a compressed leaf remains. entries whose leaf was replaced
// (the mapping was retired or reused) are dropped, not restored.
static int count_live_entries_for(uint64_t as) {
    if (!g_meta) return 0;
    int n = 0;
    uint64_t f; g_lock.LockIrqSave(&f);
    if (g_meta) {
        for (uint32_t i = 0; i < g_meta_cap; i++) {
            if (g_meta[i].pool_off != KMEMX_POOL_NULL && g_meta[i].address_space == as)
                n++;
        }
    }
    g_lock.UnlockIrqRestore(f);
    return n;
}

static bool kmemx_preclone(uint64_t source_root) {
    if (!g_meta || g_meta_live == 0) return true;
    // the background scanner can compress a page of this space again between the
    // drain and the check (the forking shell is runnable, its pages age): one pass
    // and a refusal turned that into a fork ENOMEM ('sh: can't fork') in a shell
    // loop, and on the laptop. drain until nothing is left, a few rounds.
    for (int round = 0; round < 8; round++) {
        DecompressMatching(source_root, /*all=*/false);
        // pages faulted back in concurrently drop out of the entry list. Anything left still points at
        // a compressed leaf, which the child would copy as a hole.
        if (count_live_entries_for(source_root) == 0) return true;
    }
    return false;
}

// public lifecycle
// the table is capped so it never needs a giant contiguous allocation, and the
// pool is sized against *current free* memory with headroom so it can never
// starve the heap/buddy/the rest of the kernel of contiguous frames.
constexpr uint32_t META_MAX_ENTRIES = 256 * 1024;    // 256k entries (~10mb @ 40b), sized by pool cap

// the pool is grown toward its cap under pressure instead of reserved at boot. the
// metadata table is sized to the cap (a percent of ram), and headroom scales with ram
// so a small machine can still compress when it is short of memory.
static uint64_t pool_headroom(uint64_t total_ram) {
    uint64_t h = total_ram / 32;                       // ~3% of ram
    if (h < 16ULL * 1024 * 1024) h = 16ULL * 1024 * 1024;
    return h;
}

// the table's intended size from the pool cap, independent of whether it has
// been allocated yet (lazy init): status text and the pool cap bound use it, so
// an unallocated table reports the same numbers as an allocated one.
static uint32_t meta_target_cap(int pool_pct) {
    // the metadata table takes about one entry per 2 kb of the pool cap and caps at
    // META_MAX_ENTRIES.
    uint64_t total_ram = PMM::GetTotalMemory();
    uint64_t intended_pool = (total_ram / 100) * (uint64_t)pool_pct;
    uint32_t entries = (uint32_t)(intended_pool / 2048);
    if (entries < 2048) entries = 2048;
    if (entries > META_MAX_ENTRIES) entries = META_MAX_ENTRIES;
    uint32_t cap = next_pow2(entries);
    if (cap > META_MAX_ENTRIES) cap = META_MAX_ENTRIES;
    return cap;
}

// allocate the metadata table. caller holds nothing. the table is filled with
// the empty sentinel BEFORE it is published: zeroed pmm bytes have pool_off=0,
// which is a VALID pool offset (chunk 0, byte 0), so a scanner that saw the
// table half-built would treat the whole thing as live entries.
static bool alloc_meta_table(int pool_pct) {
    uint32_t cap = meta_target_cap(pool_pct);
    PageMeta* t = (PageMeta*)PMM::AllocBytes((size_t)cap * sizeof(PageMeta));
    if (!t) {
        SerialLogger::Log("[kmemx] FATAL: could not allocate metadata table\r\n");
        return false;
    }
    for (uint32_t i = 0; i < cap; i++) {
        t[i].address_space = 0;
        t[i].vaddr = 0;
        t[i].pool_off = KMEMX_POOL_NULL;
    }
    g_meta_cap = cap;
    g_meta_mask = cap - 1;
    __atomic_store_n(&g_meta, t, __ATOMIC_RELEASE);
    SerialLogger::Log("[kmemx] metadata table allocated: entries=");
    SerialLogger::LogDec((int)cap);
    SerialLogger::Log(" meta_kb=");
    SerialLogger::LogDec((int)(((uint64_t)cap * sizeof(PageMeta)) / 1024));
    SerialLogger::Log("\r\n");
    return true;
}

// allocate the compress/decompress scratch. caller holds nothing.
static bool alloc_scratch() {
    g_scratch_hash = (uint8_t*)PMM::AllocBytes(KMemXLZ4::SCRATCH_BYTES);
    g_scratch_comp = (uint8_t*)PMM::AllocBytes((size_t)KMemXLZ4::CompressBound(PAGE));
    g_scratch_dda  = (uint8_t*)PMM::AllocBytes(PAGE);   // dedup byte-compare A
    g_scratch_ddb  = (uint8_t*)PMM::AllocBytes(PAGE);   // dedup byte-compare B
    if (!g_scratch_hash || !g_scratch_comp || !g_scratch_dda || !g_scratch_ddb) {
        SerialLogger::Log("[kmemx] FATAL: could not allocate scratch\r\n");
        return false;
    }
    return true;
}

bool Init(int pool_pct) {
    if (g_inited) return true;
    if (pool_pct < 10) pool_pct = 10;
    if (pool_pct > 40) pool_pct = 40;
    g_pool_pct = pool_pct;
    g_meta_claim = 0;

    // below ~256mb of ram the engine stays fully off: no table, no pool.
    if (PMM::GetTotalMemory() < KMEMX_MIN_RAM) {
        if (!g_lowram_off) {
            SerialLogger::Log("[kmemx] off: ram below 256MB, nothing reserved\r\n");
        }
        g_lowram_off = true;
        return false;
    }

    static bool s_stats_zeroed = false;
    if (!s_stats_zeroed) {
        for (int i = 0; i < (int)(sizeof(Stats) / 8); i++) ((uint64_t*)&g_stats)[i] = 0;
        s_stats_zeroed = true;
    }

    // scratch only at boot: it is tiny (16kb + three pages) and the fault path
    // wants it warm. the metadata table is deferred (lazy) so a boot that never
    // leaves green reserves nothing; EnsureMetaTable() allocates it on the first
    // real compression.
    if (!alloc_scratch()) {
        ReleaseResources();
        return false;
    }
    g_meta_lazy = true;
    g_stats.pool_bytes = KMemXPool::TotalBytes();

    // compressed pages are not-present leaves in user page tables: the vmm
    // must tell us when a mapping is retired/reused/protected, and restore
    // them before a fork copies the tree.
    KernelVMM::SetKmemxHooks(kmemx_forget_page, kmemx_update_page_flags, kmemx_preclone);

    // kmemx's own memory (pool chunks, table, scratch) is excluded from
    // compression by a dynamic check in IsCompressible, not by never-list
    // entries: chunks come and go at runtime and the 64-slot list must stay
    // free for the dma rings / framebuffer / ept ranges other subsystems
    // register.

    // pre-warm the fault hot path: build the crc32 table + cache the tsc freq now
    // (one-time costs that would otherwise land on the FIRST decompression fault
    // and blow its latency). a single crc over the scratch buffer builds the
    // table; timing_prewarm caches the frequency.
    (void)KMemXLZ4::Crc32(g_scratch_comp, 64);
    timing_prewarm();

    g_inited = true;
    uint32_t tcap = g_meta_cap ? g_meta_cap : meta_target_cap(pool_pct);
    SerialLogger::Log("[kmemx] initialized: pool=0MB (adaptive, cap=");
    SerialLogger::LogDec((int)(PoolCapBytes() / (1024 * 1024)));
    SerialLogger::Log("MB) meta_entries=");
    SerialLogger::LogDec((int)tcap);
    SerialLogger::Log(g_meta ? " meta_kb=" : " (lazy: allocated at first pressure) meta_kb_when_up=");
    SerialLogger::LogDec((int)(((uint64_t)tcap * sizeof(PageMeta)) / 1024));
    SerialLogger::Log("\r\n");
    return true;
}

// the deferred metadata table is allocated once, by whichever cpu needs it first.
// an atomic exchange picks the winner and the loser defers to its next tick.
bool EnsureMetaTable() {
    if (g_meta) return true;
    if (!g_inited || !g_meta_lazy) return false;
    // a failed allocation (fragmented memory under pressure) is retried at most
    // once a second: a bitmap scan for a big contiguous block every 10ms tick
    // would itself cost more than the engine saves.
    static uint32_t s_last_try_ms = 0;
    uint32_t now = Timer::GetRealMs();
    if (s_last_try_ms && (uint32_t)(now - s_last_try_ms) < 1000u) return false;
    int c = __atomic_exchange_n(&g_meta_claim, 1, __ATOMIC_ACQ_REL);
    if (c != 0) return g_meta != nullptr;   // another cpu is allocating: next tick
    s_last_try_ms = now ? now : 1;
    alloc_meta_table(g_pool_pct);
    if (!g_meta) __atomic_store_n(&g_meta_claim, 0, __ATOMIC_RELEASE);   // retry later
    return g_meta != nullptr;
}

bool IsLowRamOff() { return g_lowram_off; }

// is `phys` memory the engine itself owns (pool chunk, table, scratch)?
static bool engine_owns(uint64_t phys) {
    if (KMemXPool::Contains(phys)) return true;
    uint64_t m = (uint64_t)(uintptr_t)g_meta;
    if (m && phys >= m && phys < m + (uint64_t)g_meta_cap * sizeof(PageMeta)) return true;
    const uint64_t sb[4] = { (uint64_t)(uintptr_t)g_scratch_hash, (uint64_t)(uintptr_t)g_scratch_comp,
                             (uint64_t)(uintptr_t)g_scratch_dda,  (uint64_t)(uintptr_t)g_scratch_ddb };
    const uint64_t sl[4] = { (uint64_t)KMemXLZ4::SCRATCH_BYTES, (uint64_t)KMemXLZ4::CompressBound(PAGE),
                             (uint64_t)PAGE, (uint64_t)PAGE };
    for (int i = 0; i < 4; i++) {
        if (sb[i] && phys >= (sb[i] & ~0xFFFULL) && phys < sb[i] + sl[i]) return true;
    }
    return false;
}

bool IsInitialized() { return g_inited; }
bool IsEnabled()     { return g_enabled; }
void SetEnabled(bool on) { g_enabled = on; }
void SetActiveScan(bool on) { g_scan_active_as = on; }
void SetZeroOnly(bool on) { g_zero_only = on; }

// never-compress list
void ReserveNeverCompress(uint64_t phys_base, uint64_t bytes, const char* who) {
    if (g_never_count >= MAX_NEVER || bytes == 0) return;
    uint64_t f; g_lock.LockIrqSave(&f);
    g_never[g_never_count].base = phys_base & ~0xFFFULL;
    g_never[g_never_count].end  = (phys_base + bytes + 0xFFFULL) & ~0xFFFULL;
    g_never[g_never_count].who  = who;
    g_never_count++;
    g_lock.UnlockIrqRestore(f);
    SerialLogger::Log("[kmemx] never-compress: ");
    SerialLogger::Log(who ? who : "?");
    SerialLogger::Log("\r\n");
}

bool IsCompressible(uint64_t as, uint64_t vaddr) {
    if (!g_inited || !g_enabled) return false;
    vaddr &= ~0xFFFULL;
    // resolve the backing frame; an unmapped / huge / not-present page is not a
    // candidate (we only ever compress 4kb leaf pages).
    uint64_t phys = KernelVMM::QueryMappingInAddressSpace(as, vaddr);
    if (phys == 0) return false;
    phys &= ~0xFFFULL;
    // the leaf must be an ordinary present user page. mmio / device memory
    // (pcd/pwt), a shared mapping (PTE_SHARED: memfd/shm, fork must keep it
    // shared) and supervisor-only leaves are never compression candidates even
    // if some region snapshot pointed here.
    uint64_t pflags = KernelVMM::QueryPageFlagsInAddressSpace(as, vaddr);
    if (!(pflags & PTE_PRESENT) || !(pflags & PTE_USER)) return false;
    if (pflags & (PTE_PCD | PTE_PWT | PTE_SHARED)) return false;
    // never-compress physical ranges (dma rings, framebuffer, ept).
    for (int i = 0; i < g_never_count; i++) {
        if (phys >= g_never[i].base && phys < g_never[i].end) return false;
    }
    // kmemx's own memory, checked live so chunks added or released at runtime
    // are always covered without spending never-list slots.
    if (engine_owns(phys)) return false;
    // only ordinary ram frames with one owner can be compressed. a frame outside pmm or
    // not used is mmio, and a shared frame would lose its cow markers.
    if (phys >= PMM::GetPhysTop() || !PMM::IsFrameUsed(phys)) return false;
    if (PMM::GetFrameRefCount(phys) != 1) return false;
    // already compressed? (a not-present pte would already have failed the query,
    // but guard anyway against a double-take.)
    if (meta_find(as, vaddr) >= 0) return false;
    // an all-zero page is always safe to take, including inside a stack window:
    // it holds no live frame, and the next push faults it back as zeros.
    if (g_zero_only && page_is_zero((const uint8_t*)PMM::PhysToVirt(phys))) return true;
    // never compress a page in a live thread's stack. the compressor takes a snapshot
    // without stopping its owner, so a stale translation could write old data back and
    // corrupt a return address.
    if (Scheduler::PageIsLiveStack(as, nullptr, vaddr, 1ull << 20)) return false;
    // PageIsLiveStack walks the scheduler list only. a thread running on an ap may not be
    // in that list, so cover every cpu's current task here as well; otherwise an active
    // stack frame of a running thread can be taken and its return comes from an old snapshot.
    {
        const uint64_t W = 1ull << 20;
        for (uint32_t ci = 0; ci < SMP::CpuCount(); ci++) {
            PerCpu* pc = SMP::ByIndex(ci);
            Process* cur = pc ? pc->current : nullptr;
            if (!cur || cur->reaped || !cur->is_user() || cur->address_space != as) continue;
            uint64_t rsp = cur->user_frame.rsp & ~0xFFFULL;
            uint64_t lo = (rsp > W) ? (rsp - W) : 0;
            if (vaddr >= lo && vaddr < rsp + W) return false;
        }
    }
    return true;
}

// stats
const Stats& GetStats() {
    // bytes_saved is derived exactly from the live logical size minus the real
    // physical pool bytes in use (the pool allocator tracks UsedBytes() exactly),
    // so dedup + raw-stored pages are all accounted without per-op delta bugs.
    //
    uint64_t logical = (uint64_t)g_meta_live * PAGE;
    uint64_t used = KMemXPool::UsedBytes();
    g_stats.pool_used = used;
    g_stats.bytes_saved = (logical > used) ? (logical - used) : 0;
    return g_stats;
}

int RatioX100() {
    // ratio over live pages: (live*4096) / pool_used.
    uint64_t used = g_stats.pool_used;
    if (used == 0) return 100;
    uint64_t logical = (uint64_t)g_meta_live * PAGE;
    return (int)((logical * 100) / used);
}

int PoolPct() { return g_pool_pct; }
int Threshold() {
    // pressure tightens the threshold so more pages are compressed. the scan does not run at
    // green at all, so the first value is only a fallback. under pressure a page untouched
    // for one sweep (gen 1) is already a candidate; waiting for gen>8 lets allocators OOM.
    switch (g_pressure) {
        case PRESS_GREEN:    return g_threshold;
        case PRESS_YELLOW:   return 2;
        case PRESS_ORANGE:   return 1;
        case PRESS_RED:      return 1;
        case PRESS_CRITICAL: return 1;
    }
    return g_threshold;
}
void SetThreshold(int gen) {
    if (gen < 4) gen = 4;
    if (gen > 16) gen = 16;
    g_threshold = gen;
}

Pressure CurrentPressure() { return g_pressure; }
const char* PressureName(Pressure p) {
    switch (p) {
        case PRESS_GREEN:    return "green";
        case PRESS_YELLOW:   return "yellow";
        case PRESS_ORANGE:   return "orange";
        case PRESS_RED:      return "red";
        case PRESS_CRITICAL: return "critical";
    }
    return "?";
}

static bool g_heap_cache = true;   // kurono.kmxheapcache=0
void SetHeapFreeCache(bool on) { g_heap_cache = on; }

Pressure UpdatePressure() {
    uint64_t total = PMM::GetTotalFrames();
    // the kernel heap claims its whole region at boot, so its free bytes count as
    // available memory. reading them walks every block, so the figure is cached for 250
    // ms; kurono.kmxheapcache=0 walks every time.
    static uint64_t s_heap_free = 0, s_heap_ms = 0;
    uint64_t hnow = Timer::GetRealMs64();
    if (!g_heap_cache || s_heap_ms == 0 || hnow - s_heap_ms >= 250) {
        s_heap_free = KernelHeap::GetFree();
        s_heap_ms = hnow ? hnow : 1;
    }
    uint64_t free  = PMM::GetFreeFrames() + s_heap_free / PAGE;
    if (total == 0) { g_pressure = PRESS_GREEN; return g_pressure; }
    int free_pct = (int)((free * 100) / total);
    if      (free_pct > 50) g_pressure = PRESS_GREEN;
    else if (free_pct > 30) g_pressure = PRESS_YELLOW;
    else if (free_pct > 15) g_pressure = PRESS_ORANGE;
    else if (free_pct > 5)  g_pressure = PRESS_RED;
    else                    g_pressure = PRESS_CRITICAL;
    return g_pressure;
}

// kinit's once-per-second pressure monitor. recompute the level; on a TRANSITION
// log it; at Orange+ aggressively compress guest VM pages (signal them to release
// memory). the returned level drives kinit's service-launch / shed decisions.
Pressure PressureTick() {
    static Pressure last = PRESS_GREEN;
    Pressure p = UpdatePressure();
    if (p != last) {
        SerialLogger::Log("[kmemx] memory pressure -> ");
        SerialLogger::Log(PressureName(p));
        SerialLogger::Log("\r\n");
        last = p;
    }
    // lazy table: allocate it once pressure first appears, while there is still
    // plenty of free memory (yellow = 50% free) for a contiguous block. before
    // this tick the engine did nothing, so nothing needed the table. a tick that
    // finds it is bounded (see EnsureMetaTable) and every other path no-ops
    // until it exists.
    if (g_enabled && p >= PRESS_YELLOW) EnsureMetaTable();
    if (g_enabled && p >= PRESS_ORANGE && g_meta) {
        // orange+: compress idle guest pages so guests give memory back. bounded
        // so this 1hz call never spikes cpu.
        CompressGuests(64);
    }
    return p;
}

bool ShouldBlockNewServices() {
    // red / critical: stop launching new services to avoid pushing into oom.
    return g_enabled && g_pressure >= PRESS_RED;
}

bool ShouldShedServices() {
    // critical: kinit should gracefully terminate its lowest-priority services.
    return g_enabled && g_pressure >= PRESS_CRITICAL;
}

uint64_t PoolCapBytes() {
    if (!g_inited) return 0;
    uint64_t total_ram = PMM::GetTotalMemory();
    uint64_t want = (total_ram / 100) * (uint64_t)g_pool_pct;
    // "free" includes what the pool already holds, so the cap does not shrink
    // just because the pool itself grew.
    uint64_t held = KMemXPool::TotalBytes();
    uint64_t free_plus_pool = PMM::GetFreeMemory() + held;
    uint64_t headroom = pool_headroom(total_ram);
    if (free_plus_pool > headroom) {
        uint64_t max_safe = free_plus_pool - headroom;
        if (want > max_safe) want = max_safe;
    } else {
        want = held;   // too tight to grow further
    }
    // never more than half of (free + held), so growing the pool can never be
    // what drives the system into critical.
    uint64_t half = free_plus_pool / 2;
    if (want > half) want = half;
    // the table holds ~1 entry per 2kb of pool, so it bounds the pool at
    // cap*2kb. use the target size while the table is still deferred so status
    // and the boot banner report the same cap whether or not it is allocated.
    //
    uint32_t tcap = g_meta_cap ? g_meta_cap : meta_target_cap(g_pool_pct);
    uint64_t table_bound = (uint64_t)tcap * 2048ULL;
    if (want > table_bound) want = table_bound;
    uint64_t arena_bound = (uint64_t)KMemXPool::MAX_CHUNKS * KMemXPool::CHUNK_BYTES;
    if (want > arena_bound) want = arena_bound;
    return want;
}

// hand wholly empty pool chunks back to the pmm, keeping a minimum. the chunks are
// kernel-only memory, so no cpu can still hold a translation to them and no shootdown
// is needed; user frames use the deferred path.
static int release_empty_chunks(uint64_t keep, const char* why) {
    uint64_t bases[16];
    int total = 0;
    for (;;) {
        uint64_t f; g_lock.LockIrqSave(&f);
        int n = KMemXPool::ReleaseEmpty(16, keep, bases);
        g_stats.pool_bytes = KMemXPool::TotalBytes();
        g_lock.UnlockIrqRestore(f);
        for (int i = 0; i < n; i++) PMM::FreeContiguous(bases[i], KMemXPool::CHUNK_BYTES / 4096);
        total += n;
        if (n < 16) break;
    }
    if (total > 0) {
        SerialLogger::Log("[kmemx-pool] shrink -");
        SerialLogger::LogDec(total * (int)(KMemXPool::CHUNK_BYTES / (1024 * 1024)));
        SerialLogger::Log("MB -> pool=");
        SerialLogger::LogDec((int)(KMemXPool::TotalBytes() / (1024 * 1024)));
        SerialLogger::Log("MB used_kb=");
        SerialLogger::LogDec((int)(KMemXPool::UsedBytes() / 1024));
        SerialLogger::Log(" (");
        SerialLogger::Log(why);
        SerialLogger::Log(")\r\n");
    }
    return total;
}

// grow the pool by `chunks` 2mb chunks, bounded by the cap. returns bytes
// added.
static uint64_t grow_pool(uint32_t chunks, const char* why) {
    if (!g_meta) return 0;
    uint64_t before = KMemXPool::TotalBytes();
    uint64_t cap = PoolCapBytes();
    uint64_t target = before + (uint64_t)chunks * KMemXPool::CHUNK_BYTES;
    if (target > cap) target = cap;
    // whole chunks only: GrowTo rounds UP, so a cap that is not a chunk
    // multiple must be rounded down here or it would be exceeded.
    target -= target % KMemXPool::CHUNK_BYTES;
    if (target <= before) return 0;
    uint64_t got = KMemXPool::GrowTo(target);
    g_stats.pool_bytes = got;
    if (got > before) {
        SerialLogger::Log("[kmemx-pool] grow +");
        SerialLogger::LogDec((int)((got - before) / (1024 * 1024)));
        SerialLogger::Log("MB -> pool=");
        SerialLogger::LogDec((int)(got / (1024 * 1024)));
        SerialLogger::Log("MB cap=");
        SerialLogger::LogDec((int)(cap / (1024 * 1024)));
        SerialLogger::Log("MB used_kb=");
        SerialLogger::LogDec((int)(KMemXPool::UsedBytes() / 1024));
        SerialLogger::Log(" (");
        SerialLogger::Log(why);
        SerialLogger::Log(")\r\n");
    }
    return got > before ? got - before : 0;
}

bool SetPoolPct(int pct) {
    if (pct < 10) pct = 10;
    if (pct > 40) pct = 40;
    g_pool_pct = pct;
    // the pct is now a CAP, not a reservation: nothing is allocated here. a
    // pool already above the new cap gives back its empty chunks.
    uint64_t cap = PoolCapBytes();
    if (KMemXPool::TotalBytes() > cap) release_empty_chunks(cap, "cap lowered");
    g_stats.pool_bytes = KMemXPool::TotalBytes();
    return true;
}

// reclaim entries whose address space no live task owns. a process that exits with
// pages compressed leaves entries behind that pin chunks forever, so an entry must
// look dead at two passes apart before it is freed.
static int gc_orphans() {
    if (!g_meta || g_meta_live == 0) return 0;
    struct AsLive { uint64_t as; bool live; };
    AsLive cache[16];
    int ncache = 0;
    int freed = 0, marked = 0;
    for (uint32_t i = 0; i < g_meta_cap; i++) {
        // unlocked candidate peek; everything is re-checked under the lock.
        PageMeta* tbl = g_meta;
        if (!tbl) break;
        if (tbl[i].pool_off == KMEMX_POOL_NULL) continue;
        if (tbl[i].flags & KMETA_GUEST) continue;
        uint64_t as = tbl[i].address_space;
        if (as == 0) continue;
        bool live = true;
        int c = 0;
        for (; c < ncache; c++) if (cache[c].as == as) { live = cache[c].live; break; }
        if (c == ncache) {
            // bounded work: past 16 distinct spaces this pass, assume live and
            // leave the rest for a later pass.
            if (ncache >= 16) continue;
            live = Scheduler::AddressSpaceLiveElsewhere(as, nullptr);
            cache[ncache].as = as; cache[ncache].live = live; ncache++;
        }
        uint64_t f; g_lock.LockIrqSave(&f);
        if (g_meta && g_meta[i].pool_off != KMEMX_POOL_NULL && g_meta[i].address_space == as &&
            !(g_meta[i].flags & KMETA_GUEST)) {
            if (live) {
                g_meta[i].flags &= (uint16_t)~KMETA_ORPHAN;
            } else if (g_meta[i].flags & KMETA_ORPHAN) {
                free_slot_locked((int)i);
                freed++;
                // meta_erase may have shifted a later entry into slot i.
                if (i > 0) i--;
            } else {
                g_meta[i].flags |= KMETA_ORPHAN;
                marked++;
            }
        }
        g_lock.UnlockIrqRestore(f);
    }
    if (freed > 0) {
        SerialLogger::Log("[kmemx] orphan reclaim: freed=");
        SerialLogger::LogDec(freed);
        SerialLogger::Log(" marked=");
        SerialLogger::LogDec(marked);
        SerialLogger::Log(" live=");
        SerialLogger::LogDec((int)g_meta_live);
        SerialLogger::Log("\r\n");
    }
    return freed;
}

void MaintainPool(Pressure p) {
    if (!g_inited || !g_meta) return;
    uint32_t now = Timer::GetRealMs();
    const uint64_t CHUNK = KMemXPool::CHUNK_BYTES;
    const uint64_t GROW_SLACK = 256ULL * 1024;   // grow when < 256kb of the pool is free
    const uint32_t GROW_GAP_MS = 100;            // at most one grow per 100ms
    const uint32_t SHRINK_AFTER_MS = 5000;       // green this long before chunks go back
    const uint32_t GC_GAP_MS = 2000;

    if (p >= PRESS_YELLOW) g_last_press_ms = now;

    uint64_t total = KMemXPool::TotalBytes();
    uint64_t used  = KMemXPool::UsedBytes();
    bool near_full = (total == 0) || (total - used < GROW_SLACK) || g_pool_starved;
    if (g_enabled && (p >= PRESS_YELLOW || g_pool_starved) && near_full &&
        (uint32_t)(now - g_last_grow_ms) >= GROW_GAP_MS) {
        // the scan path grows the pool on demand at any pressure (an idle
        // desktop is green but still has idle pages worth compressing); this
        // tick only has to catch a store that just found the pool full.
        g_last_grow_ms = now;
        g_pool_starved = false;
        grow_pool(p >= PRESS_RED ? 4u : 1u, PressureName(p));
    }

    if ((uint32_t)(now - g_last_gc_ms) >= GC_GAP_MS) {
        g_last_gc_ms = now;
        gc_orphans();
    }

    // shrink: pressure has been green for a while (or the engine is off) and
    // some chunks are empty. no page is decompressed to make room; chunks drain
    // naturally as pages fault back in or their processes exit.
    if (total > 0 && (!g_enabled ||
        (p == PRESS_GREEN && (uint32_t)(now - g_last_press_ms) >= SHRINK_AFTER_MS &&
         (uint32_t)(now - g_last_scan_taken_ms) >= SHRINK_AFTER_MS))) {
        release_empty_chunks(0, g_enabled ? "pressure cleared" : "engine off");
    }
    (void)CHUNK;
}

void ReleaseResources() {
    // pool first: every empty chunk goes back. a chunk still holding a blob
    // (a page compressed before the engine went off) stays until it drains.
    //
    release_empty_chunks(0, "release");
    uint64_t f; g_lock.LockIrqSave(&f);
    bool drop_tables = (g_meta_live == 0) && (KMemXPool::TotalBytes() == 0);
    PageMeta* meta = nullptr; uint32_t meta_cap = 0;
    uint8_t *sh = nullptr, *sc = nullptr, *sa = nullptr, *sb = nullptr;
    if (drop_tables) {
        meta = g_meta; meta_cap = g_meta_cap;
        sh = g_scratch_hash; sc = g_scratch_comp; sa = g_scratch_dda; sb = g_scratch_ddb;
        g_meta = nullptr; g_meta_cap = 0; g_meta_mask = 0;
        g_scratch_hash = g_scratch_comp = g_scratch_dda = g_scratch_ddb = nullptr;
        g_inited = false;
        g_meta_lazy = false;
        g_meta_claim = 0;
    }
    g_lock.UnlockIrqRestore(f);
    if (!drop_tables) return;
    // the table + scratch are kernel-only identity memory, read and written
    // under g_lock; nothing user-mapped, so a plain pmm free is the right path.
    //
    if (meta) PMM::FreeBytes(meta, (size_t)meta_cap * sizeof(PageMeta));
    if (sh) PMM::FreeBytes(sh, KMemXLZ4::SCRATCH_BYTES);
    if (sc) PMM::FreeBytes(sc, (size_t)KMemXLZ4::CompressBound(PAGE));
    if (sa) PMM::FreeBytes(sa, PAGE);
    if (sb) PMM::FreeBytes(sb, PAGE);
    g_stats.pool_bytes = 0;
    if (meta) {
        SerialLogger::Log("[kmemx] released: pool=0MB meta_kb=");
        SerialLogger::LogDec((int)(((uint64_t)meta_cap * sizeof(PageMeta)) / 1024));
        SerialLogger::Log(" + scratch (engine off)\r\n");
    }
}

void RegisterGuest(uint64_t ept_root, const char* name) {
    if (g_guest_count >= MAX_GUESTS) return;
    g_guests[g_guest_count].ept_root = ept_root;
    g_guests[g_guest_count].name = name;
    g_guest_count++;
}
void UnregisterGuest(uint64_t ept_root) {
    for (int i = 0; i < g_guest_count; i++) {
        if (g_guests[i].ept_root == ept_root) {
            g_guests[i] = g_guests[--g_guest_count];
            return;
        }
    }
}

// compress guest pages at the ept level. the host backing frame is compressed, the
// ept leaf cleared and the frame freed, and the page is keyed in the same pool. only
// registered guests are touched.
namespace { uint64_t g_guest_scan_gpa = 0; int g_guest_scan_idx = 0; }

// compress one guest-physical page; returns true if taken. caller must NOT hold
// g_lock (this takes it).
static bool compress_guest_page(uint64_t ept_root, uint64_t gpa) {
    if (ept_root == 0 || HvCalls::On()) return false;     // the real ept is the hypervisor's: never free under it
    if (!g_meta && !EnsureMetaTable()) return false;   // lazy table bring-up
    gpa &= ~0xFFFULL;
    EPT_PML4* pml4 = (EPT_PML4*)(uintptr_t)ept_root;
    uint64_t* leaf = EPTManager::KmemxLeafEntry(pml4, gpa);
    if (!leaf) return false;
    uint64_t e = *leaf;
    // a present, writable, 4kb ram leaf is a candidate. skip not-present / pure
    // mmio (uncacheable) / already-compressed.
    if (!(e & (EPT_READ | EPT_WRITE | EPT_EXECUTE))) return false;
    if (e & EPT_LARGE_PAGE) return false;
    uint64_t host_phys = e & EPT_ADDR_MASK;
    if (host_phys == 0) return false;
    // never compress an mmio-typed page (e.g. a passthrough bar).
    if ((e & EPT_MEM_TYPE_MASK) == EPT_MT_UC) return false;
    // never-compress physical ranges still apply (e.g. ept structures).
    for (int i = 0; i < g_never_count; i++)
        if (host_phys >= g_never[i].base && host_phys < g_never[i].end) return false;

    const uint8_t* page = (const uint8_t*)PMM::PhysToVirt(host_phys);   // direct map (identity when off)
    uint64_t f; g_lock.LockIrqSave(&f);
    if (meta_find(ept_root, gpa) >= 0) { g_lock.UnlockIrqRestore(f); return false; }
    int slot = store_compressed_locked(ept_root, gpa, page, 0);
    if (slot < 0) { g_lock.UnlockIrqRestore(f); return false; }
    // record the ept permission/memory-type bits to restore, and tag as guest.
    g_meta[slot].orig_pte_flags = (uint32_t)(e & (EPT_READ | EPT_WRITE | EPT_EXECUTE |
                                                  EPT_MEM_TYPE_MASK | EPT_IGNORE_PAT));
    g_meta[slot].flags |= KMETA_GUEST;
    // clear the ept leaf -> the next guest access ept-violations.
    *leaf = 0;
    g_lock.UnlockIrqRestore(f);

    PMM::FreeFrame(host_phys);
    EPTManager::InvalidateEPT();
    return true;
}

int CompressGuests(int budget) {
    if (!g_inited || !g_enabled || budget <= 0 || HvCalls::On()) return 0;
    if (g_guest_count == 0) return 0;   // no registered guest -> nothing to do
    int taken = 0;
    int regions = EPTManager::GetRegionCount();
    if (regions <= 0) return 0;

    // walk guest-physical pages across the mapped ram regions, round-robined by a
    // persistent cursor, for the FIRST registered guest's ept root. (one guest at
    // a time keeps each pass bounded; the cursor advances guests over passes.)
    if (g_guest_scan_idx >= g_guest_count) g_guest_scan_idx = 0;
    uint64_t ept_root = g_guests[g_guest_scan_idx].ept_root;

    const int AGE_LIMIT = budget * 64;
    int looked = 0;
    for (int r = 0; r < regions && taken < budget && looked < AGE_LIMIT; r++) {
        const GuestMemRegion* reg = EPTManager::GetRegion(r);
        if (!reg) continue;
        // only normal ram is compressible - skip rom / mmio / reserved /
        // framebuffer regions entirely (those must never be compressed). the
        // per-leaf checks in compress_guest_page are a second line of defence.
        if (reg->type != MEM_RAM) continue;
        uint64_t base = reg->guest_phys_start;
        uint64_t end  = reg->guest_phys_start + reg->size;
        uint64_t gpa = base;
        if (g_guest_scan_gpa >= base && g_guest_scan_gpa < end) gpa = g_guest_scan_gpa & ~0xFFFULL;
        for (; gpa < end && taken < budget && looked < AGE_LIMIT; gpa += PAGE) {
            looked++;
            if (compress_guest_page(ept_root, gpa)) taken++;
        }
        g_guest_scan_gpa = gpa;
    }
    // advance to the next guest for the following pass.
    g_guest_scan_idx++;
    return taken;
}

bool HandleGuestFault(uint64_t ept_root, uint64_t guest_phys) {
    if (!g_inited || ept_root == 0) return false;
    uint64_t gpa = guest_phys & ~0xFFFULL;

    // is this a guest page we compressed? (the metadata is keyed by ept root.)
    uint64_t f; g_lock.LockIrqSave(&f);
    int idx = meta_find(ept_root, gpa);
    if (idx < 0 || !(g_meta[idx].flags & KMETA_GUEST)) {
        g_lock.UnlockIrqRestore(f);
        return false;   // not ours - the hypervisor handles it normally
    }
    uint32_t ept_flags = g_meta[idx].orig_pte_flags;
    g_lock.UnlockIrqRestore(f);

    uint64_t t0 = rdtsc();
    uint64_t frame = PMM::AllocFrame();
    if (frame == 0) return false;
    uint8_t* dst = (uint8_t*)PMM::PhysToVirt(frame);

    g_lock.LockIrqSave(&f);
    idx = meta_find(ept_root, gpa);
    if (idx < 0) { g_lock.UnlockIrqRestore(f); PMM::FreeFrame(frame); return false; }
    if (!retrieve_compressed_locked(idx, dst)) {
        uint32_t want = g_meta[idx].crc32;
        g_lock.UnlockIrqRestore(f);
        KernelPanic::KeBugCheckEx(StopCode::KMEMX_CORRUPTION, ept_root, gpa,
                                  (uint64_t)want, 4,
                                  "kmemx: crc mismatch decompressing a guest page",
                                  __FILE__, (uint32_t)__LINE__);
    }
    // re-establish the ept leaf -> fresh frame with the saved r/w/x + memtype.
    EPT_PML4* pml4 = (EPT_PML4*)(uintptr_t)ept_root;
    uint64_t* leaf = EPTManager::KmemxLeafEntry(pml4, gpa);
    if (leaf) *leaf = (frame & EPT_ADDR_MASK) | (uint64_t)ept_flags;
    free_slot_locked(idx);
    g_stats.pages_out++;
    g_stats.faults_served++;
    uint64_t dt = tsc_to_ns(rdtsc() - t0);
    if (dt > g_stats.ns_decompress_max) g_stats.ns_decompress_max = dt;
    g_lock.UnlockIrqRestore(f);

    EPTManager::InvalidateEPT();
    return true;
}

bool HandleGuestFaultAny(uint64_t guest_phys) {
    if (!g_inited || g_guest_count == 0) return false;
    // snapshot the roots under the lock (the list is tiny), then try each.
    uint64_t roots[MAX_GUESTS]; int n;
    {
        uint64_t f; g_lock.LockIrqSave(&f);
        n = g_guest_count;
        for (int i = 0; i < n; i++) roots[i] = g_guests[i].ept_root;
        g_lock.UnlockIrqRestore(f);
    }
    for (int i = 0; i < n; i++) {
        if (HandleGuestFault(roots[i], guest_phys)) return true;
    }
    return false;
}

// a compressed page's frame is freed only after a broadcast shootdown proves no cpu
// still holds a translation to it. freeing it at once let a sibling core keep writing
// into the recycled frame.
struct CFreeEnt {
    uint64_t phys, seq;   // frame + TlbFlushStartSeq proof stamp
    uint64_t as, va;      // for the verify-or-undo pass; va=0 -> free-only
    int      slot;        // meta slot at queue time (re-verified at flush)
};
static CFreeEnt g_cfree[512];
static int g_cfree_n = 0;
static Spinlock g_cfree_lock;

// before decompressing a page whose old frame is still waiting for proof, verify the
// parked frame first. its owner may have written through a stale translation after
// the snapshot; if the checksum differs, undo the compression.
static bool cfree_pending_for(uint64_t as, uint64_t va) {
    bool hit = false;
    uint64_t f; g_cfree_lock.LockIrqSave(&f);
    for (int i = 0; i < g_cfree_n; i++) {
        if (g_cfree[i].as == as && g_cfree[i].va == va) { hit = true; break; }
    }
    g_cfree_lock.UnlockIrqRestore(f);
    return hit;
}

void FlushPendingCompressFrees() {
    uint64_t cf; g_cfree_lock.LockIrqSave(&cf);
    if (g_cfree_n <= 0) { g_cfree_lock.UnlockIrqRestore(cf); return; }
    if (SMP::OnlineCount() <= 1) {
        for (int i = 0; i < g_cfree_n; i++) PMM::FreeFrame(g_cfree[i].phys);
        g_cfree_n = 0;
        return;
    }
    SMP::BroadcastTlbFlush();
    // free only frames whose stamp the full-ack epoch has passed: a flush that started
    // after the pte clear (the stamp) and fully acked. a coarse before/after compare would
    // ride a concurrent flush that started before our clears; keep the rest for the next flush.
    uint64_t safe = SMP::TlbFlushFullSeq();
    int keep = 0;
    for (int i = 0; i < g_cfree_n; i++) {
        if (safe > g_cfree[i].seq) {
            // verify the snapshot after the shootdown proves nobody holds the translation. if
            // the checksum differs the pool copy is stale, so restore the original frame instead
            // of serving old data.
            bool undone = false;
            if (g_cfree[i].va) {
                uint64_t f2; g_lock.LockIrqSave(&f2);
                int s = g_cfree[i].slot;
                if (s >= 0 && meta_find(g_cfree[i].as, g_cfree[i].va) == s) {
                    uint32_t now_crc = KMemXLZ4::Crc32(
                        (const uint8_t*)PMM::PhysToVirt(g_cfree[i].phys), PAGE);   // a user frame
                    if (now_crc != g_meta[s].crc32) {
                        KernelVMM::KmemxRestoreLeaf(g_cfree[i].as, g_cfree[i].va,
                                                    g_cfree[i].phys,
                                                    g_meta[s].orig_pte_flags);
                        free_slot_locked(s);
                        undone = true;
                        static uint32_t s_undo_logs = 0;
                        if (s_undo_logs < 16) {
                            s_undo_logs++;
                            SerialLogger::Log("[kmxundo] as=");
                            SerialLogger::LogHex64(g_cfree[i].as);
                            SerialLogger::Log(" va=");
                            SerialLogger::LogHex64(g_cfree[i].va);
                            SerialLogger::Log("\r\n");
                        }
                    }
                }
                g_lock.UnlockIrqRestore(f2);
            }
            if (!undone) PMM::FreeFrame(g_cfree[i].phys);
        } else {
            g_cfree[keep] = g_cfree[i];
            keep++;
        }
    }
    g_cfree_n = keep;
    g_cfree_lock.UnlockIrqRestore(cf);
}
static void queue_compress_free(uint64_t phys, uint64_t as, uint64_t va, int slot) {
    constexpr int CAP = (int)(sizeof(g_cfree) / sizeof(g_cfree[0]));
    if (SMP::OnlineCount() <= 1) { PMM::FreeFrame(phys); return; }
    uint64_t cf; g_cfree_lock.LockIrqSave(&cf);
    bool full = (g_cfree_n >= CAP);
    g_cfree_lock.UnlockIrqRestore(cf);
    if (full) FlushPendingCompressFrees();
    g_cfree_lock.LockIrqSave(&cf);
    if (g_cfree_n >= CAP) {
        // still full after a failed broadcast: leak one frame rather than
        // free unproven - 4k lost beats a stray write into a recycled frame.
        // (the dropped entry also skips its verify; the leaked frame stays
        // live for any stale-tlb writer, which is the safe direction.)
        g_cfree_n--;
        for (int i = 0; i < g_cfree_n; i++) g_cfree[i] = g_cfree[i + 1];
    }
    g_cfree[g_cfree_n].phys = phys;
    g_cfree[g_cfree_n].seq  = SMP::TlbFlushStartSeq();
    g_cfree[g_cfree_n].as   = as;
    g_cfree[g_cfree_n].va   = va;
    g_cfree[g_cfree_n].slot = slot;
    g_cfree_n++;
    g_cfree_lock.UnlockIrqRestore(cf);
}

// a page whose whole snapshot is zero. taking only these is the safe default:
// a zero snapshot can never be a torn read of live data (a concurrent writer
// that leaves non-zero bytes is caught by the proof-time crc and undone), and
// most idle anonymous memory in a browser is untouched zero pages.
static bool page_is_zero(const uint8_t* p) {
    const uint64_t* q = (const uint64_t*)p;
    for (int i = 0; i < PAGE / 8; i++) if (q[i] != 0) return false;
    return true;
}

// compresses one page into the pool and makes its leaf not-present and marked. the
// page-table changes take the address space's mm lock, in the same order as the mm syscalls.
namespace {
struct MmAsGuard {
    uint64_t as;
    bool held;
    explicit MmAsGuard(uint64_t a) : as(a), held(lsx::mm_lock_as(a)) {}
    ~MmAsGuard() { if (held) lsx::mm_unlock_as(as); }
    MmAsGuard(const MmAsGuard&) = delete;
    MmAsGuard& operator=(const MmAsGuard&) = delete;
};
// a failed mm-lock attempt must defer the swap, not run it unlocked, because a
// concurrent munmap could clear the leaf and free the frame. a refusal from a second
// stripe is not the same as kls fallback.
static bool kmemx_mm_revert() {
    static bool r = false, read = false;
    if (!read) {
        read = true;
        r = ls_kls_global()
            || ls_boot_flag("kurono.kls.mmap=global")
            || ls_boot_flag("kurono.kls.fault=global");
    }
    return r;
}
// the #PF path runs with IF off, so it must not spin on mm that way (LOCK_ORDER
// 2): try first (reentrant or uncontended), else acquire with IF on and put the
// caller's IF back.
static bool kmemx_mm_enter(uint64_t as) {
    if (!as) return false;
    if (lsx::mm_trylock_as(as)) return true;
    uint64_t fl;
    __asm__ __volatile__("pushfq; popq %0; sti" : "=r"(fl) :: "cc", "memory");
    bool h = lsx::mm_lock_as(as);
    __asm__ __volatile__("pushq %0; popfq" :: "r"(fl) : "cc", "memory");
    return h;
}
}  // namespace

bool CompressPage(uint64_t as, uint64_t vaddr) {
    if (!g_inited || !g_enabled) return false;
    if (!g_meta && !EnsureMetaTable()) return false;   // lazy table bring-up
    vaddr &= ~0xFFFULL;
    MmAsGuard mmg(as);   // no munmap or madvise may clear this leaf in the middle of the swap
    if (!mmg.held && !kmemx_mm_revert()) return false;   // refused stripe: defer
    if (!IsCompressible(as, vaddr)) return false;

    uint64_t phys = KernelVMM::QueryMappingInAddressSpace(as, vaddr);
    if (phys == 0) return false;
    phys &= ~0xFFFULL;
    const uint8_t* page = (const uint8_t*)PMM::PhysToVirt(phys);   // direct-mapped when enabled
    if (g_zero_only && !page_is_zero(page)) return false;

    uint64_t t0 = rdtsc();
    uint64_t f; g_lock.LockIrqSave(&f);

    // re-check under the lock: nothing must have compressed this in the gap.
    if (meta_find(as, vaddr) >= 0) { g_lock.UnlockIrqRestore(f); return false; }

    int slot = store_compressed_locked(as, vaddr, page, 0);
    if (slot < 0) { g_lock.UnlockIrqRestore(f); return false; }   // pool/table full

    // take the leaf out of service: capture its perms, mark not-present. on the
    // off chance the leaf vanished (raced an unmap), roll back the pool entry.
    uint64_t cap_phys = 0, cap_flags = 0;
    if (!KernelVMM::KmemxMarkCompressed(as, vaddr, &cap_phys, &cap_flags) || cap_phys != phys) {
        free_slot_locked(slot);
        g_lock.UnlockIrqRestore(f);
        return false;
    }
    // record the real permission bits so the fault path restores them exactly.
    g_meta[slot].orig_pte_flags = (uint32_t)cap_flags;
    g_meta[slot].generation = (uint8_t)KernelVMM::KmemxGetGeneration(as, vaddr);

    uint64_t dt = tsc_to_ns(rdtsc() - t0);
    if (dt > g_stats.ns_compress_max) g_stats.ns_compress_max = dt;
    g_lock.UnlockIrqRestore(f);

    // park the spare frame for a proof-gated free, outside the lock. another core may
    // still hold a translation to it, and the leaf is already not-present so nobody can
    // fault into it.
    queue_compress_free(phys, as, vaddr, slot);   // + verify-or-undo identity
    if (as == KernelVMM::GetCurrentAddressSpace()) KernelVMM::InvalidatePage(vaddr);
    return true;
}

// the page-fault decompression path. a compressed leaf is decompressed into a fresh
// frame, checked, restored and its pool slot freed, and the instruction is retried.
bool HandleFault(uint64_t fault_vaddr) {
    if (!g_inited) return false;
    uint64_t as = KernelVMM::GetCurrentAddressSpace();
    uint64_t va = fault_vaddr & ~0xFFFULL;

    // cheap pte check first: is this even one of ours? (avoids taking the lock on
    // the overwhelmingly-common non-kmemx fault.)
    if (!KernelVMM::KmemxIsCompressed(as, va)) return false;

    // if this page's original frame is still parked waiting for shootdown
    // proof, prove it now: a stale-tlb store after our snapshot must win over
    // the older copy (crc mismatch -> undo), not be silently replaced by it.
    //
    if (cfree_pending_for(as, va)) {
        FlushPendingCompressFrees();
        if (!KernelVMM::KmemxIsCompressed(as, va)) return false;
    }

    uint64_t t0 = rdtsc();

    // a fresh frame to decompress into. allocate BEFORE taking the lock (PMM has
    // its own guard); if the pmm is empty we cannot serve the fault.
    uint64_t frame = PMM::AllocFrame();
    if (frame == 0) {
        // out of memory mid-fault: nothing safe to do but fail the fault (the
        // generic handler will then terminate the process / panic).
        return false;
    }
    uint8_t* dst = (uint8_t*)PMM::PhysToVirt(frame);   // direct-mapped when enabled

    // the fault-path restore needs the address space's mm lock, acquired with interrupts
    // on. a refusal must be deferred, never run unlocked, and the fault is still claimed
    // so the normal fault path does not zero the leaf.
    bool mmh = kmemx_mm_enter(as);
    if (!mmh && !kmemx_mm_revert()) {
        static uint32_t s_refused = 0;
        if (s_refused++ < 8) {
            SerialLogger::Log("[kmxlock] mm stripe refused in fault, restore retried va=0x");
            SerialLogger::LogHex64(va);
            SerialLogger::Log("\r\n");
        }
        PMM::FreeFrame(frame);
        return true;
    }
    uint64_t f; g_lock.LockIrqSave(&f);
    int idx = meta_find(as, va);
    if (idx < 0) {
        // the marker said compressed but the metadata is gone - treat as not-ours
        // (another path may have restored it). free the spare frame.
        g_lock.UnlockIrqRestore(f);
        if (mmh) lsx::mm_unlock_as(as);
        PMM::FreeFrame(frame);
        return false;
    }

    uint32_t saved_flags = g_meta[idx].orig_pte_flags;
    bool ok = retrieve_compressed_locked(idx, dst);
    if (!ok) {
        // crc32 mismatch (or malformed blob) == silent memory corruption. this is
        // the safety backstop the spec demands: never hand back wrong bytes.
        uint32_t want_crc = g_meta[idx].crc32;
        g_lock.UnlockIrqRestore(f);
        KernelPanic::KeBugCheckEx(StopCode::KMEMX_CORRUPTION, as, va,
                                  (uint64_t)want_crc, 0,
                                  "kmemx: crc mismatch decompressing a pooled page",
                                  __FILE__, (uint32_t)__LINE__);
    }

    // restore the leaf to point at the fresh frame with the original perms, then
    // free the pool slot + metadata.
    KernelVMM::KmemxRestoreLeaf(as, va, frame, saved_flags);
    free_slot_locked(idx);
    g_stats.pages_out++;
    g_stats.faults_served++;

    uint64_t dt = tsc_to_ns(rdtsc() - t0);
    if (dt > g_stats.ns_decompress_max) g_stats.ns_decompress_max = dt;
    if (g_stats.ns_decompress_min == 0 || dt < g_stats.ns_decompress_min)
        g_stats.ns_decompress_min = dt;
    g_stats.ns_decompress_sum += dt;
    if (dt > 10000) {
        // blew the 10us invisibility budget - count it (per spec: normal case is
        // 2-3us). do NOT log from the hot path: SerialLogger does port i/o that
        // would itself dwarf the budget and perturb the next measurement. the
        // count is surfaced by `kmemx status` / the self-test instead.
        g_stats.decomp_over_10us++;
    }
    g_lock.UnlockIrqRestore(f);
    if (mmh) lsx::mm_unlock_as(as);
    return true;
}

// stage 5: scan candidate address spaces and compress aged pages
namespace {
// the scan cursor is (pid, region index, next va). it survives calls so a big
// region is aged in bounded slices and every process is reached in turn.
//
uint32_t g_scan_pid_cursor = 0;
uint32_t g_scan_reg_cursor = 0;
uint64_t g_scan_va_cursor  = 0;
// one scanner at a time: the worker and kinit's background tick both call in,
// and a single cursor/scratch array keeps the two from interleaving.
Spinlock g_scan_run;
struct ScanCand { uint64_t as; uint64_t va; };
constexpr int SCAN_MAX_CANDS = 32768;
// 512 kb of candidate slots used only while the engine is enabled. allocated
// from the pmm on the first scan, never from the kernel heap: a late 512 kb
// heap request would make the heap grow a whole 16 mb region.
ScanCand* g_scan_cands = nullptr;

static ScanCand* EnsureScanCands() {
    if (!g_scan_cands) {
        g_scan_cands = (ScanCand*)PMM::AllocBytes(sizeof(ScanCand) * SCAN_MAX_CANDS);
    }
    return g_scan_cands;
}
int g_dbg_scan_procs = 0;   // user processes seen by the last collection
int g_dbg_scan_anon  = 0;   // anonymous regions seen by the last collection

// only anonymous private user memory is safe to take: file-backed pages have
// no writeback path here, and shared mappings (memfd/shm) are not exclusive
// to the faulting process. demand-zero covers heap + anon mmap; STACK is the
// eagerly mapped initial user stack (anonymous).
bool region_is_anonymous(const UserMemoryRegion& reg) {
    if (reg.file_node != nullptr || reg.file_off_base != ~0ull) return false;
    return (reg.flags & (USER_REGION_DEMAND_ZERO | USER_REGION_STACK)) != 0;
}

// copy up to `max` (as,va) candidates out of the live process list under the
// scheduler lock, then release it. only a snapshot is taken: the pages are
// aged/compressed after the lock drops, so a long scan never blocks a wake or
// a pick. membership can change in that window, so every page is re-verified
// (leaf still present, still user) before it is touched.
int collect_scan_candidates(int max) {
    if (max > SCAN_MAX_CANDS) max = SCAN_MAX_CANDS;
    if (!EnsureScanCands()) return 0;
    g_dbg_scan_procs = 0;
    g_dbg_scan_anon = 0;
    uint64_t f; Scheduler::StateLock(&f);
    Process* p = nullptr;
    if (g_scan_pid_cursor) {
        for (Process* q = Scheduler::ready_queue; q; q = q->next) {
            if (q->pid == g_scan_pid_cursor && q->is_user() && !q->reaped &&
                q->address_space != 0) { p = q; break; }
        }
    }
    if (!p) {
        p = Scheduler::ready_queue;
        g_scan_pid_cursor = 0;
        g_scan_reg_cursor = 0;
        g_scan_va_cursor  = 0;
    }
    int n = 0;
    while (p && n < max) {
        if (!p->is_user() || p->reaped || p->state == Process_Terminated ||
            p->address_space == 0) {
            p = p->next;
            g_scan_pid_cursor = 0; g_scan_reg_cursor = 0; g_scan_va_cursor = 0;
            continue;
        }
        g_dbg_scan_procs++;
        uint32_t r  = (p->pid == g_scan_pid_cursor) ? g_scan_reg_cursor : 0;
        uint64_t va = (p->pid == g_scan_pid_cursor) ? g_scan_va_cursor : 0;
        while (r < PROCESS_MAX_USER_REGIONS && n < max) {
            const UserMemoryRegion& reg = p->regions[r];
            if (!reg.active || reg.end <= reg.start || !region_is_anonymous(reg)) {
                r++; va = 0; continue;
            }
            g_dbg_scan_anon++;
            if (va < reg.start || va >= reg.end) va = reg.start;
            va &= ~0xFFFULL;
            while (va < reg.end && n < max) {
                g_scan_cands[n].as = p->address_space;
                g_scan_cands[n].va = va;
                n++;
                va += PAGE;
            }
            g_scan_pid_cursor = p->pid;
            g_scan_reg_cursor = r;
            g_scan_va_cursor  = va;
            if (va >= reg.end) { r++; va = 0; g_scan_reg_cursor = r; g_scan_va_cursor = 0; }
        }
        if (n >= max) break;
        p = p->next;
        g_scan_pid_cursor = 0; g_scan_reg_cursor = 0; g_scan_va_cursor = 0;
    }
    Scheduler::StateUnlock(f);
    return n;
}
// 0 = dead, 1 = live but quiescent, 2 = live with a task Running (or current on some
// cpu). only Running is used: Ready tasks are parked and fault before touching a
// compressed page.
int as_scan_state(uint64_t as) {
    bool live = false, active = false;
    uint64_t f; Scheduler::StateLock(&f);
    for (Process* p = Scheduler::ready_queue; p; p = p->next) {
        if (!p->is_user() || p->reaped || p->address_space != as) continue;
        if (p->state == Process_Terminated) continue;
        live = true;
        // state Running is the authority here. on_cpu stays set on parked threads, so it cannot tell
        // whether a task is active. A Ready task is parked and faults before it touches a compressed
        // page.
        if (p->state == Process_Running) { active = true; break; }
    }
    Scheduler::StateUnlock(f);
    if (!active) {
        for (uint32_t ci = 0; ci < SMP::CpuCount(); ci++) {
            PerCpu* pc = SMP::ByIndex(ci);
            Process* cur = pc ? pc->current : nullptr;
            if (cur && cur->is_user() && !cur->reaped && cur->address_space == as) {
                live = true; active = true; break;
            }
        }
    }
    return active ? 2 : (live ? 1 : 0);
}
}  // namespace

int ScanAndCompress(int budget) {
    if (!g_inited || !g_enabled || budget <= 0) return 0;
    // no work at all when memory is plentiful: below the green line the engine is idle,
    // with no aging, no pte writes and no shootdown.
    if (g_pressure == PRESS_GREEN) return 0;
    // the table is lazy: this is the first hot path to run, so bring it up now
    // if the pressure tick has not. nothing below can run without it.
    if (!g_meta && !EnsureMetaTable()) return 0;
    if (!g_scan_run.TryLock()) return 0;   // another scanner is mid-pass
    int threshold = Threshold();
    int taken = 0;
    int aged = 0;
    int maxgen = 0;
    // keep a reserve of free frames and never compress into it. a decompression and the
    // user's own fault each need a fresh frame, or the next cold page runs out of memory.
    uint64_t free_reserve = PMM::GetTotalFrames() / 128;
    if (free_reserve < 8192) free_reserve = 8192;
    if (free_reserve > 65536) free_reserve = 65536;
    int age_limit = budget * 32;
    if (age_limit < 1024) age_limit = 1024;
    if (age_limit > SCAN_MAX_CANDS) age_limit = SCAN_MAX_CANDS;

    int n = collect_scan_candidates(age_limit);

    // a liveness and quiescence cache so each address space is checked once instead of
    // once per page. an active space is still eligible by default; kurono.kmxactive=0
    // keeps only fully parked spaces.
    struct AsState { uint64_t as; int state; };
    AsState live[64];
    int nlive = 0;

    for (int i = 0; i < n; i++) {
        // stop at the low watermark: no compression may eat the frames a fault
        // needs to come back. checked every 16 pages (cheap counter read).
        if ((i & 15) == 0 && PMM::GetFreeFrames() <= free_reserve) break;
        uint64_t as = g_scan_cands[i].as;
        uint64_t va = g_scan_cands[i].va;
        int st = 0;
        int c = 0;
        for (; c < nlive; c++) if (live[c].as == as) { st = live[c].state; break; }
        if (c == nlive) {
            st = as_scan_state(as);
            if (nlive < 64) { live[nlive].as = as; live[nlive].state = st; nlive++; }
        }
        if (st == 0) continue;                                    // dead space
        if (st == 2 && !g_scan_active_as) continue;               // has a live task

        // the age step writes the leaf (A/gen bits) and the compress swap rewrites it, so hold
        // the space's mm for the whole decision like CompressPage does (reentrant). this also
        // excludes the scan from the empty-table prune, which runs under the same lock.
        {
            MmAsGuard mmg(as);
            if (!mmg.held && !kmemx_mm_revert()) continue;   // refused stripe: next pass
            if (!KernelVMM::KmemxIsLeafPresent(as, va)) continue;
            aged++;
            int gen = KernelVMM::KmemxAgeLeaf(as, va);
            if (gen > maxgen) maxgen = gen;
            if (gen < 0 || gen < threshold) continue;

            if (taken >= budget) break;
            if (CompressPage(as, va)) { taken++; continue; }
            if (g_pool_starved) {
                // the adaptive pool starts empty and grows only when a real
                // candidate needs room; this is the on-demand reserve the engine
                // is supposed to do (and a disabled engine never reaches here).
                //
                g_pool_starved = false;
                if (grow_pool(1u, "scan") == 0) break;
                if (CompressPage(as, va)) taken++;
            }
        }
    }

    // low-volume scan telemetry: a boot log must answer "did it look at pages
    // at all, and is the generation climbing to the threshold".
    {
        static uint32_t s_dbg_ms = 0;
        uint32_t now = Timer::GetRealMs();
        if ((uint32_t)(now - s_dbg_ms) >= 10000u) {
            s_dbg_ms = now;
            SerialLogger::Log("[kmxscan] cand=");
            SerialLogger::LogDec(n);
            SerialLogger::Log(" procs=");
            SerialLogger::LogDec(g_dbg_scan_procs);
            SerialLogger::Log(" anonreg=");
            SerialLogger::LogDec(g_dbg_scan_anon);
            SerialLogger::Log(" aged=");
            SerialLogger::LogDec(aged);
            SerialLogger::Log(" taken=");
            SerialLogger::LogDec(taken);
            SerialLogger::Log(" maxgen=");
            SerialLogger::LogDec(maxgen);
            SerialLogger::Log(" thr=");
            SerialLogger::LogDec(threshold);
            SerialLogger::Log(" live=");
            SerialLogger::LogDec((int)g_meta_live);
            SerialLogger::Log("\r\n");
        }
    }

    if (taken > 0) {
        g_last_scan_taken_ms = Timer::GetRealMs();
        // one shootdown covers every page this batch compressed; frames free
        // only on proof (FlushPendingCompressFrees also invalidates the aged
        // pages' stale translations, since it is a full broadcast).
        FlushPendingCompressFrees();
    } else if (aged > 0) {
        // aging cleared A bits in page tables of address spaces whose threads
        // run on other cores; only a broadcast makes the next access set A
        // again (a local cr3 reload leaves their stale tlb entries alone).
        //
        SMP::BroadcastTlbFlush();
    }
    g_scan_run.Unlock();
    return taken;
}

// decompress live pages back into their address space: all entries, or only those in
// one space. each is checked and restored, and the function returns the number of pages.
static int DecompressMatching(uint64_t as, bool all) {
    int restored = 0;
    // iterate the whole metadata table. we re-acquire the lock per page so a long
    // drain never holds it across thousands of decodes (keeps the fault path
    // responsive).
    for (uint32_t i = 0; i < g_meta_cap; i++) {
        uint64_t f; g_lock.LockIrqSave(&f);
        if (!g_meta || i >= g_meta_cap) { g_lock.UnlockIrqRestore(f); break; }   // tables released
        PageMeta& m = g_meta[i];
        if (m.pool_off == KMEMX_POOL_NULL) { g_lock.UnlockIrqRestore(f); continue; }
        if (!all && m.address_space != as) { g_lock.UnlockIrqRestore(f); continue; }
        // the mapping may have been retired or reused since compression (the
        // vmm hooks normally drop the entry, but a racy path may not have run
        // yet). never restore over a leaf that is not ours any more.
        if (m.address_space != 0 && !(m.flags & KMETA_GUEST) &&
            !KernelVMM::KmemxIsCompressed(m.address_space, m.vaddr)) {
            free_slot_locked((int)i);
            g_lock.UnlockIrqRestore(f);
            continue;
        }
        uint64_t page_as = m.address_space;
        uint64_t va = m.vaddr;
        uint32_t saved_flags = m.orig_pte_flags;
        g_lock.UnlockIrqRestore(f);

        // allocate a frame, then re-find under the lock (it may have been faulted
        // in + freed in the gap).
        uint64_t frame = PMM::AllocFrame();
        if (frame == 0) break;   // out of memory; stop draining
        uint8_t* dst = (uint8_t*)PMM::PhysToVirt(frame);

        {
            // step B: the restore rewrites a user leaf - hold that space's mm
            // lock across the swap (mm -> g_lock). scope guard releases on the
            // continue paths too.
            MmAsGuard mmg(page_as);
            if (!mmg.held && !kmemx_mm_revert()) {   // refused stripe: retry next pass
                PMM::FreeFrame(frame);
                continue;
            }
            g_lock.LockIrqSave(&f);
            int idx = meta_find(page_as, va);
            if (idx < 0) { g_lock.UnlockIrqRestore(f); PMM::FreeFrame(frame); continue; }
            if (!(g_meta[idx].flags & KMETA_GUEST) &&
                !KernelVMM::KmemxIsCompressed(page_as, va)) {
                free_slot_locked(idx);
                g_lock.UnlockIrqRestore(f);
                PMM::FreeFrame(frame);
                continue;
            }
            if (!retrieve_compressed_locked(idx, dst)) {
                uint32_t want_crc = g_meta[idx].crc32;
                g_lock.UnlockIrqRestore(f);
                KernelPanic::KeBugCheckEx(StopCode::KMEMX_CORRUPTION, page_as, va,
                                          (uint64_t)want_crc, 1,
                                          "kmemx: crc mismatch draining a pooled page",
                                          __FILE__, (uint32_t)__LINE__);
            }
            KernelVMM::KmemxRestoreLeaf(page_as, va, frame, saved_flags);
            free_slot_locked(idx);
            g_stats.pages_out++;
            g_lock.UnlockIrqRestore(f);
        }
        restored++;
    }
    return restored;
}

// stage 5: bulk per-process + global operations (shell + toggle)
// compress every eligible page of one process now (a minimized-app / idle-service
// instant candidate). pid is a scheduler pid.
int CompressProcess(uint32_t pid) {
    if (!g_inited || !g_enabled) return 0;
    Process* p = Scheduler::FindProcessByPid(pid);
    if (!p || !p->is_user() || p->address_space == 0) return 0;
    uint64_t as = p->address_space;
    int taken = 0;
    for (int r = 0; r < PROCESS_MAX_USER_REGIONS; r++) {
        const UserMemoryRegion& reg = p->regions[r];
        if (!reg.active || reg.end <= reg.start) continue;
        for (uint64_t va = reg.start; va < reg.end; va += PAGE) {
            if (CompressPage(as, va)) { taken++; continue; }
            // an explicit compress grows the adaptive pool on demand, within
            // the cap; stop when the cap is reached.
            if (g_pool_starved) {
                g_pool_starved = false;
                if (grow_pool(4u, "compress cmd") == 0) { r = PROCESS_MAX_USER_REGIONS; break; }
                if (CompressPage(as, va)) taken++;
            }
        }
    }
    FlushPendingCompressFrees();   // proof-gated frame release
    return taken;
}

// decompress every live page belonging to one process, restoring its working set
// to physical ram. walks the metadata table for entries whose address_space
// matches.
int DecompressProcess(uint32_t pid) {
    if (!g_inited) return 0;
    Process* p = Scheduler::FindProcessByPid(pid);
    if (!p || p->address_space == 0) return 0;
    return DecompressMatching(p->address_space, /*all=*/false);
}

// decompress EVERY live page (kmemx disable / flush). drains the whole pool.
int DecompressAll() {
    if (!g_inited) return 0;
    return DecompressMatching(0, /*all=*/true);
}

// deduplicate compressed pages with identical content onto one shared pool extent.
// matching is by checksum first and then a full byte compare, so non-identical pages
// never merge. a fault drops the shared reference.
namespace { uint32_t g_dedup_cursor = 0; }

int DedupPass(int budget) {
    if (!g_inited || !g_enabled || budget <= 0) return 0;
    if (g_meta_cap == 0) return 0;
    int merged = 0;
    // bound the work: scan at most this many table slots per pass.
    const uint32_t SCAN = g_meta_cap;   // one full sweep, amortized by the cursor
    uint32_t scanned = 0;

    uint64_t f; g_lock.LockIrqSave(&f);
    if (!g_meta || !g_scratch_dda || !g_scratch_ddb) { g_lock.UnlockIrqRestore(f); return 0; }   // tables released
    uint32_t i = g_dedup_cursor & g_meta_mask;
    while (scanned < SCAN && merged < budget) {
        scanned++;
        uint32_t slot_a = i;
        i = (i + 1) & g_meta_mask;

        PageMeta& a = g_meta[slot_a];
        if (a.pool_off == KMEMX_POOL_NULL) continue;
        if (a.flags & (KMETA_DEDUP | KMETA_RAW)) continue;   // skip already-deduped + raw

        // decompress page A into buffer A (crc-verified).
        if (!retrieve_compressed_locked((int)slot_a, g_scratch_dda)) {
            uint32_t want = a.crc32;
            g_lock.UnlockIrqRestore(f);
            KernelPanic::KeBugCheckEx(StopCode::KMEMX_CORRUPTION, a.address_space,
                                      a.vaddr, (uint64_t)want, 2,
                                      "kmemx: crc mismatch during dedup scan",
                                      __FILE__, (uint32_t)__LINE__);
        }
        uint32_t crc_a = a.crc32;

        // scan a bounded window forward for another page with the same crc.
        const uint32_t WINDOW = 512;
        for (uint32_t w = 1; w <= WINDOW && merged < budget; w++) {
            uint32_t slot_b = (slot_a + w) & g_meta_mask;
            PageMeta& b = g_meta[slot_b];
            if (b.pool_off == KMEMX_POOL_NULL) continue;
            if (b.flags & (KMETA_DEDUP | KMETA_RAW)) continue;
            if (b.crc32 != crc_a) continue;
            if (b.pool_off == a.pool_off) continue;          // already the same blob

            // crc matches - confirm with a full byte-compare.
            if (!retrieve_compressed_locked((int)slot_b, g_scratch_ddb)) {
                uint32_t want = b.crc32;
                g_lock.UnlockIrqRestore(f);
                KernelPanic::KeBugCheckEx(StopCode::KMEMX_CORRUPTION, b.address_space,
                                          b.vaddr, (uint64_t)want, 3,
                                          "kmemx: crc mismatch during dedup compare",
                                          __FILE__, (uint32_t)__LINE__);
            }
            if (memcmp(g_scratch_dda, g_scratch_ddb, PAGE) != 0) continue;  // crc collision

            // identical: merge B onto A's extent. intern A's extent as shared
            // (refs start at 1 for A), bump for B, then free B's own extent.
            int d = dedup_intern(a.pool_off, 1);
            if (d < 0) break;   // dedup table full -> stop merging this pass
            // free B's now-redundant pool bytes + point B at A's blob.
            uint32_t b_size = b.comp_size;
            uint32_t b_off  = b.pool_off;
            // mark A as part of a dedup set too (so its free path decrements).
            if (!(a.flags & KMETA_DEDUP)) a.flags |= KMETA_DEDUP;
            b.flags |= KMETA_DEDUP;
            b.pool_off = a.pool_off;
            b.comp_size = a.comp_size;
            g_dedup[d].refs++;            // now A + B reference the shared extent
            KMemXPool::Free(b_off, b_size);
            g_stats.pool_used = KMemXPool::UsedBytes();
            g_stats.dedup_saved++;
            merged++;
        }
    }
    g_dedup_cursor = i;
    g_lock.UnlockIrqRestore(f);
    return merged;
}

// test-only hooks used by the stage-2 pool self-test
// (declared in kmemx_internal.h so the test TU can reach the locked primitives
//  without exposing them on the public api.)
int  TestStore(uint64_t as, uint64_t vaddr, const uint8_t* src) {
    uint64_t f; g_lock.LockIrqSave(&f);
    int slot = store_compressed_locked(as, vaddr, src, 0);
    g_lock.UnlockIrqRestore(f);
    return slot;
}
bool TestRetrieve(uint64_t as, uint64_t vaddr, uint8_t* dst) {
    uint64_t f; g_lock.LockIrqSave(&f);
    int idx = meta_find(as, vaddr);
    bool ok = (idx >= 0) && retrieve_compressed_locked(idx, dst);
    g_lock.UnlockIrqRestore(f);
    return ok;
}
void TestFree(uint64_t as, uint64_t vaddr) {
    uint64_t f; g_lock.LockIrqSave(&f);
    int idx = meta_find(as, vaddr);
    if (idx >= 0) free_slot_locked(idx);
    g_lock.UnlockIrqRestore(f);
}
uint32_t TestMetaLive() { return g_meta_live; }
uint64_t TestGrowPool(uint32_t chunks) { return grow_pool(chunks, "test"); }
int      TestReleasePool() { return release_empty_chunks(0, "test"); }
bool     TestTakePoolStarved() { bool s = g_pool_starved; g_pool_starved = false; return s; }

}  // namespace KMemX

// end of file.
