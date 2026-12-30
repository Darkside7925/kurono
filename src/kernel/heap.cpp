#include "heap.h"
#include "pmm.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"   // cpu index for the cross-core heap lock
#include "../proc/lockcheck.h"   // lockdep-lite: the heap word guard is not a Spinlock
#include "taskmem.h"       // kurono.taskmem=1 per-task accounting hooks
#include "../ui/gfx_trace.h"   // kurono.gfxtrace: per-frame alloc count/bytes

// kernel heap - segregated free-list allocator with coalescing It starts from a 64 KB bootstrap buffer
// in bss, which is always available. Once the pmm is ready, it adds pmm regions as needed. The region
// is sized to a quarter of RAM and grows on demand when an allocation does not fit. Each block has a
// HeapBlock header followed by `size` bytes of payload.

// 64 kb bootstrap heap (in bss - zeroed by boot asm). 16-byte aligned so
// HeapBlock header / FreeLink overlay stays naturally aligned.
#define BOOT_HEAP_SIZE (64ULL * 1024)
alignas(16) uint8_t KernelHeap::boot_buffer[BOOT_HEAP_SIZE];
const size_t   KernelHeap::BOOT_CAPACITY = BOOT_HEAP_SIZE;

uint8_t*       KernelHeap::heap_base     = nullptr;
size_t         KernelHeap::heap_capacity = 0;
bool           KernelHeap::initialized   = false;
bool           KernelHeap::expanded      = false;

// in-payload links for free blocks (overlay the first 16 bytes of payload).
struct FreeLink {
    FreeLink* next;
    FreeLink* prev;
    uint64_t  list;   // FREELIST_TAG | which list it was pushed on
};

// the header is 16 bytes. The smallest free payload must hold FreeLink (16 bytes)
// and the 8 byte trailing footer side by side. Rounding up to 16 byte alignment
// gives 32.
#define HEAP_MIN_PAYLOAD  32
#define HEAP_FOOTER_SIZE  8

static FreeLink* g_free_head = nullptr;   // free blocks with payload < HEAP_BIG_BLOCK
// two freelists split by size. a single first-fit list made a large request walk every
// small block, and a fragmented heap stalled file writes for tens of milliseconds.
// blocks are tagged with their list, with a full walk fallback.
static FreeLink* g_free_big = nullptr;
#define HEAP_BIG_BLOCK  (64ULL * 1024)
#define FREELIST_TAG    0x4B46524545000000ULL   // "KFREE" + list bit

// rate-limit heap diagnostic warnings. a single bad/double free that gets
// logged travels serial -> runtimelog -> kvfs, which itself churns the heap
// and can trigger MORE bad frees: an unbounded feedback loop that floods the
// log and faults during boot. capping total warnings makes a stray free a
// harmless no-op instead of a cascade.
static int g_heap_warn_budget = 64;
static void heap_warn(const char* msg) {
    if (g_heap_warn_budget > 0) { g_heap_warn_budget--; SerialLogger::Log(msg); }
}

// the heap can be entered from an interrupt when PIT IRQ0 runs proc_refresh, so every public heap
// operation takes this guard. with smp it also needs a cross-core lock, recursive per cpu because
// a page fault during an allocation can re-enter on the same core. IF is saved and restored.
static volatile uint32_t g_heap_lock_word  = 0;
static volatile int      g_heap_lock_owner = -1;
struct HeapIrqGuard {
    uint64_t flags;
    bool nested;
    int cpu;   // kept for the taskmem owner lookup
    HeapIrqGuard() {
        __asm__ __volatile__("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
        cpu = (int)SMP::CpuIndex();
        if (g_heap_lock_owner == cpu) { nested = true; return; }
        nested = false;
        for (;;) {
            uint32_t expected = 0;
            if (__atomic_compare_exchange_n(&g_heap_lock_word, &expected, 1u, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
            do { __asm__ __volatile__("pause" ::: "memory"); }
            while (__atomic_load_n(&g_heap_lock_word, __ATOMIC_RELAXED) != 0);
        }
        g_heap_lock_owner = cpu;
        // lockdep-lite (kurono.lockcheck): custom word lock - register and
        // report by hand, once per non-nested hold.
        if (__builtin_expect(g_lockcheck_on, 0)) {
            static bool lc_reg = false;
            if (!lc_reg) { lc_reg = true; LockCheck::Register((const void*)&g_heap_lock_word, LockCheck::RANK_PMM, "heap"); }
            LockCheck::OnAcquire((const void*)&g_heap_lock_word, (uint64_t)__builtin_return_address(0));
        }
    }
    ~HeapIrqGuard() {
        if (!nested) {
            if (__builtin_expect(g_lockcheck_on, 0)) LockCheck::OnRelease((const void*)&g_heap_lock_word);
            g_heap_lock_owner = -1;
            __atomic_store_n(&g_heap_lock_word, 0u, __ATOMIC_RELEASE);
        }
        if (flags & 0x200ULL) __asm__ __volatile__("sti" ::: "memory");
    }
};

// for `crash lock`: this cpu takes the heap lock and never gives it back
void KernelHeap::HoldForTest(volatile uint32_t* held) {
    HeapIrqGuard g;
    *held = 1;
    for (;;) __asm__ __volatile__("pause");
}

static inline uint64_t* footer_of(HeapBlock* b) {
    return (uint64_t*)((uint8_t*)b + HEAP_HEADER_SIZE + b->size - HEAP_FOOTER_SIZE);
}

static inline bool block_used(const HeapBlock* b) {
    return (b->flags & HEAP_BLOCK_USED) != 0;
}

static inline bool valid_magic(uint64_t flags) {
    uint64_t m = flags & ~HEAP_BLOCK_USED;
    return m == (HEAP_MAGIC_FREE & ~HEAP_BLOCK_USED) ||
           m == (HEAP_MAGIC_USED & ~HEAP_BLOCK_USED);
}

// validate every freelist link before following it: in bounds of a heap region, aligned, free
// magic in the header and a sane size. a stray write can otherwise point the walk at garbage and
// crash. on failure log and stop instead of walking.
static uint8_t* g_val_boot = nullptr;
static size_t   g_val_boot_cap = 0;

// active heap regions. before expansion the only region is the bootstrap
// buffer; ExpandWithPMM installs region 0 and heap_grow appends more when an
// allocation does not fit. blocks never span regions, so coalescing and
// link validation are bounded by the region a block lives in.
#define HEAP_MAX_REGIONS 64   // the limit leaves headroom above the 30 regions a churn run reaches
static uint8_t* g_reg_base[HEAP_MAX_REGIONS];
static size_t   g_reg_cap[HEAP_MAX_REGIONS];
static int      g_reg_count = 0;
static size_t   g_total_cap = 0;
static bool     g_growing   = false;   // blocks re-entrant growth from a nested alloc

// live bytes per region, kept at alloc and free, so the 500 ms refill and GetUsed stop walking every
// block with the heap lock held. kurono.heap.counters=0 walks again.
static size_t   g_reg_used[HEAP_MAX_REGIONS];
static bool     g_counters = true;
// a region that becomes empty stays for the trim (3 s of calm) instead of going
// back on the spot. kurono.heap.lazyfree=0 frees it on the spot.
static bool     g_lazy_free = true;
static bool     g_realloc_locked = false;   // kurono.heap.realloclock=1: copy under the heap lock (old)
static uint32_t g_grows, g_drops;           // regions bought and given back

// trim hysteresis (see heap_trim_locked): consecutive refill passes a region has
// shown a free tail worth handing back, keyed by the region's base so a reused
// slot restarts the count. any growth clears every counter, so the trim waits
// for the workload to stop asking for memory before it gives any back.
static uint8_t  g_trim_seen[HEAP_MAX_REGIONS];
static uint8_t* g_trim_base[HEAP_MAX_REGIONS];

static int region_of(const uint8_t* p) {
    for (int i = 0; i < g_reg_count; i++)
        if (p >= g_reg_base[i] && p < g_reg_base[i] + g_reg_cap[i]) return i;
    return -1;
}

// the heap just grew: whatever free tail the regions had was not enough, so the
// trim's dwell counter starts over everywhere (see heap_trim_locked).
static void trim_forget_tails() {
    for (int i = 0; i < HEAP_MAX_REGIONS; i++) { g_trim_seen[i] = 0; g_trim_base[i] = nullptr; }
}

// drop region slot r, moving the last slot into its place (the hysteresis state
// moves with it). callers hold the heap guard.
static void region_drop_slot(int r) {
    g_reg_count--;
    if (r != g_reg_count) {
        g_reg_base[r]  = g_reg_base[g_reg_count];
        g_reg_cap[r]   = g_reg_cap[g_reg_count];
        g_trim_base[r] = g_trim_base[g_reg_count];
        g_trim_seen[r] = g_trim_seen[g_reg_count];
        g_reg_used[r]  = g_reg_used[g_reg_count];
    }
    g_reg_used[g_reg_count] = 0;
    g_trim_base[g_reg_count] = nullptr;
    g_trim_seen[g_reg_count] = 0;
}

static bool link_ok(FreeLink* l) {
    uint8_t* p = (uint8_t*)l;
    int r = region_of(p);
    bool in_active = r >= 0 && p >= g_reg_base[r] + HEAP_HEADER_SIZE &&
                     p + sizeof(FreeLink) <= g_reg_base[r] + g_reg_cap[r];
    bool in_boot   = g_val_boot && p >= g_val_boot + HEAP_HEADER_SIZE &&
                     p + sizeof(FreeLink) <= g_val_boot + g_val_boot_cap;
    if (!in_active && !in_boot) return false;
    if (((uintptr_t)p & 15) != 0) return false;   // blocks + payloads are 16-aligned
    HeapBlock* b = (HeapBlock*)(p - HEAP_HEADER_SIZE);
    if (!valid_magic(b->flags) || block_used(b)) return false;
    uint64_t cap = in_active ? (uint64_t)g_reg_cap[r] : (uint64_t)g_val_boot_cap;
    if (b->size < HEAP_MIN_PAYLOAD || b->size > cap) return false;
    return true;
}

static FreeLink** freelist_head(uint64_t which) { return which ? &g_free_big : &g_free_head; }

static void freelist_push(HeapBlock* b) {
    FreeLink* l = (FreeLink*)((uint8_t*)b + HEAP_HEADER_SIZE);
    uint64_t which = b->size >= HEAP_BIG_BLOCK ? 1 : 0;
    FreeLink** head = freelist_head(which);
    l->prev = nullptr;
    l->list = FREELIST_TAG | which;
    l->next = *head;
    if (*head) (*head)->prev = l;
    *head = l;
}

// the validated walk of one list, unlinking l if found. a corrupt entry truncates
// the list there (leak, contained). returns true when l was found.
static bool freelist_heal_remove(FreeLink** head, FreeLink* l) {
    FreeLink* prev = nullptr;
    for (FreeLink* it = *head; it; it = it->next) {
        if (!link_ok(it)) {   // corrupt tail: truncate the list here (leak)
            if (prev) prev->next = nullptr; else *head = nullptr;
            return false;
        }
        if (it == l) {
            FreeLink* nx = (l->next && link_ok(l->next)) ? l->next : nullptr;
            if (prev) prev->next = nx; else *head = nx;
            if (nx) nx->prev = prev;
            return true;
        }
        prev = it;
    }
    return false;
}

static void freelist_remove(HeapBlock* b) {
    FreeLink* l = (FreeLink*)((uint8_t*)b + HEAP_HEADER_SIZE);
    // validate both neighbor links before storing through them - a trampled
    // payload would otherwise redirect these writes over live memory. on a bad
    // link, fall back to a validated walk from the head; entries that cannot be
    // safely unlinked are leaked (contained), never written through.
    bool pv = (l->prev == nullptr) || link_ok(l->prev);
    bool nv = (l->next == nullptr) || link_ok(l->next);
    bool tag_ok = (l->list & ~1ULL) == FREELIST_TAG;
    if (pv && nv && tag_ok) {
        if (l->prev) l->prev->next = l->next;
        else         *freelist_head(l->list & 1) = l->next;
        if (l->next) l->next->prev = l->prev;
        l->next = l->prev = nullptr;
        return;
    }
    heap_warn("Heap: freelist corrupt link in remove (healed)\r\n");
    if (!freelist_heal_remove(&g_free_head, l)) freelist_heal_remove(&g_free_big, l);
    l->next = l->prev = nullptr;
}

static HeapBlock* block_from_link(FreeLink* l) {
    return (HeapBlock*)((uint8_t*)l - HEAP_HEADER_SIZE);
}

static void mark_free(HeapBlock* b) {
    b->flags = HEAP_MAGIC_FREE;
    *footer_of(b) = b->size;
}

static void mark_used(HeapBlock* b) {
    b->flags = HEAP_MAGIC_USED;
    *footer_of(b) = b->size | (1ULL << 63);
}

// Large allocations go straight to pmm frames, each with the normal block header and
// footer. The region heap kept them in arenas, where growing kvfs files left the
// reserve climbing while live use stayed low. `kurono.heapdirect=0` restores the
// arenas.
#define HEAP_DIRECT_MIN  (128ULL * 1024)   // so the 193 KB per-fork Process block stays out of the regions
#define HEAP_DIRECT_MAX  4096
struct DirectAlloc { uint8_t* base; size_t bytes; };
static DirectAlloc g_direct[HEAP_DIRECT_MAX];
static int         g_direct_n = 0;
static size_t      g_direct_bytes = 0;
// large blocks come straight from pmm frames, so the region heap does not keep
// grabbing new regions.
bool g_heap_direct = true;
static int direct_find(const uint8_t* payload) {
    for (int i = 0; i < g_direct_n; i++)
        if (g_direct[i].base + HEAP_HEADER_SIZE == payload) return i;
    return -1;
}

static HeapBlock* prev_block(uint8_t* heap_base_ptr, HeapBlock* b) {
    if ((uint8_t*)b <= heap_base_ptr + HEAP_HEADER_SIZE) return nullptr;
    uint64_t* prev_footer = (uint64_t*)((uint8_t*)b - HEAP_FOOTER_SIZE);
    uint64_t footer = *prev_footer;
    uint64_t prev_size = footer & ~(1ULL << 63);
    if (prev_size == 0 || prev_size > 0x10000000ULL) return nullptr;
    uint64_t total_off = HEAP_HEADER_SIZE + prev_size;
    if ((uint8_t*)b < heap_base_ptr + total_off) return nullptr;
    HeapBlock* p = (HeapBlock*)((uint8_t*)b - total_off);
    if (!valid_magic(p->flags)) return nullptr;
    if (p->size != prev_size) return nullptr;
    return p;
}

static HeapBlock* next_block(uint8_t* heap_end, HeapBlock* b) {
    uint8_t* n = (uint8_t*)b + HEAP_HEADER_SIZE + b->size;
    if (n + HEAP_HEADER_SIZE > heap_end) return nullptr;
    HeapBlock* nb = (HeapBlock*)n;
    if (!valid_magic(nb->flags)) return nullptr;
    return nb;
}

void KernelHeap::Init() {
    if (initialized) return;

    heap_base     = boot_buffer;
    heap_capacity = BOOT_HEAP_SIZE;

    HeapBlock* first = (HeapBlock*)heap_base;
    first->size  = heap_capacity - HEAP_HEADER_SIZE;
    mark_free(first);
    g_free_head = nullptr;
    g_free_big = nullptr;
    freelist_push(first);

    // seed the link-validation bounds (see link_ok).
    g_val_boot = boot_buffer; g_val_boot_cap = BOOT_HEAP_SIZE;
    g_reg_base[0] = heap_base; g_reg_cap[0] = heap_capacity;
    g_reg_count = 1; g_total_cap = heap_capacity;
    g_reg_used[0] = 0;
    trim_forget_tails();

    initialized = true;
    SerialLogger::Log("Heap: Bootstrap (64 KB BSS)\r\n");
}

void KernelHeap::ExpandWithPMM() {
    if (expanded) return;
    if (!initialized) Init();

    uint64_t total_phys = PMM::GetTotalMemory();

    // start small and grow on demand (heap_grow). the idle desktop needs ~15 mb, and
    // firefox's closure grows the arena in a few steps when launched, so taking a
    // quarter of ram up front wastes it.
    const uint64_t MAX_HEAP = 2ULL * 1024 * 1024 * 1024;
    const uint64_t MIN_HEAP = 16ULL * 1024 * 1024;
    uint64_t target = MIN_HEAP;
    if (target > MAX_HEAP) target = MAX_HEAP;
    if (target < MIN_HEAP) target = MIN_HEAP;

    void* big = nullptr;
    while (target >= MIN_HEAP) {
        big = PMM::AllocBytes((size_t)target);
        if (big) break;
        target /= 2;
    }

    if (!big) {
        SerialLogger::Log("Heap: PMM expand FAILED - staying on 64 KB bootstrap\r\n");
        return;
    }

    uint8_t* new_base = (uint8_t*)big;
    size_t   new_cap  = (size_t)target;

    HeapBlock* first = (HeapBlock*)new_base;
    first->size  = new_cap - HEAP_HEADER_SIZE;
    mark_free(first);

    heap_base     = new_base;
    heap_capacity = new_cap;
    expanded      = true;
    g_reg_base[0] = heap_base; g_reg_cap[0] = heap_capacity;   // re-seed link validation bounds
    g_reg_count = 1; g_total_cap = heap_capacity;
    g_reg_used[0] = 0;
    trim_forget_tails();

    // abandon the bootstrap freelist; allocations in bss remain valid because
    // their headers don't move. New allocations come from the expanded pool.
    g_free_head = nullptr;
    g_free_big = nullptr;
    freelist_push(first);

    uint32_t mb = (uint32_t)(target / (1024 * 1024));
    SerialLogger::Log("Heap: Expanded to ");
    SerialLogger::LogDec(mb);
    SerialLogger::Log(" MB (PMM-backed, ");
    SerialLogger::LogDec((uint32_t)(total_phys / (1024*1024)));
    SerialLogger::Log(" MB physical RAM detected)\r\n");
    LogMemReport("heap-up");
}

// add a pmm region big enough for a need-byte block. grow geometrically to keep the region count
// small, or fall back to what the request needs when memory is tight. called with the heap lock
// held, before pmm.
static void heap_add_region(void* mem, size_t chunk) {
    HeapBlock* first = (HeapBlock*)mem;
    first->size = chunk - HEAP_HEADER_SIZE;
    mark_free(first);
    g_reg_base[g_reg_count] = (uint8_t*)mem;
    g_reg_cap[g_reg_count]  = chunk;
    g_reg_used[g_reg_count] = 0;
    g_reg_count++;
    g_grows++;
    g_total_cap += chunk;
    freelist_push(first);
    trim_forget_tails();   // demand just grew the heap: hold the trim (hysteresis)
}

// the lean default grows by a quarter of the heap (at least 8 mb) and reserves a
// contiguous free block. reserve and growth are sized from live bytes, not region
// total. kurono.heap.lean=0 restores the half-heap sizing.
static bool g_heap_lean = true;
static size_t g_live_bytes = 0;   // the live byte count from the last refill
static inline size_t heap_chunk_for(size_t need) {
    // grow by a slice of what is actually live, not of the total: the total
    // only ever grows, so a total-based chunk grew without bound.
    size_t lo = g_heap_lean ? 8ULL * 1024 * 1024 : 16ULL * 1024 * 1024;
    size_t c = g_live_bytes / 8;
    if (c < lo) c = lo;
    size_t cap = g_heap_lean ? 32ULL * 1024 * 1024 : 64ULL * 1024 * 1024;
    if (c > cap) c = cap;
    if (c < need) c = need;
    return c;
}
static inline size_t heap_reserve_want(size_t used) {
    size_t w = used / 4;
    size_t lo = g_heap_lean ? 4ULL * 1024 * 1024 : 16ULL * 1024 * 1024;
    size_t hi = 8ULL * 1024 * 1024;
    if (w < lo) w = lo;
    if (w > hi) w = hi;
    return w;
}
void KernelHeap::SetLean(bool on) { g_heap_lean = on; }

static bool heap_grow(size_t need) {
    if (g_growing || g_reg_count >= HEAP_MAX_REGIONS) return false;
    const size_t ALIGN = 2ULL * 1024 * 1024;
    size_t min_chunk = need + HEAP_HEADER_SIZE + HEAP_MIN_PAYLOAD;
    if (min_chunk < need) return false;
    min_chunk = (min_chunk + ALIGN - 1) & ~(ALIGN - 1);
    size_t chunk = heap_chunk_for(min_chunk);
    chunk = (chunk + ALIGN - 1) & ~(ALIGN - 1);
    if (chunk < min_chunk) chunk = min_chunk;

    g_growing = true;
    void* mem = nullptr;
    for (;;) {
        mem = PMM::AllocBytes(chunk);
        if (mem || chunk == min_chunk) break;
        chunk /= 2;
        if (chunk < min_chunk) chunk = min_chunk;
    }
    if (mem) {
        heap_add_region(mem, chunk);
        SerialLogger::Log("Heap: grew by ");
        SerialLogger::LogDec((uint32_t)(chunk / (1024 * 1024)));
        SerialLogger::Log(" MB (total ");
        SerialLogger::LogDec((uint32_t)(g_total_cap / (1024 * 1024)));
        SerialLogger::Log(" MB)\r\n");
    }
    g_growing = false;
    return mem != nullptr;
}

HeapBlock* KernelHeap::FindFree(size_t size) {
    // first-fit over a freelist of free blocks instead of walking every block. every hop is validated
    // so a trampled link is caught and truncated. a big request starts with the big list; a small
    // request tries small then big.
    for (uint64_t which = (size >= HEAP_BIG_BLOCK) ? 1 : 0; which < 2; which++) {
        FreeLink** head = freelist_head(which);
        FreeLink* prev = nullptr;
        for (FreeLink* l = *head; l; l = l->next) {
            if (!link_ok(l)) {
                heap_warn("Heap: freelist corrupt link in find (truncated)\r\n");
                if (prev) prev->next = nullptr; else *head = nullptr;
                break;
            }
            HeapBlock* b = block_from_link(l);
            if (b->size >= size) return b;
            prev = l;
        }
    }
    return nullptr;
}

// kurono.memcensus=1: a side table of live allocations (pointer -> caller
// return address + size), so the census can name who holds the heap. off (null)
// on a normal boot; maintained under the heap's own guard. open addressing with
// tombstones; when it fills, further allocations go uncounted.
struct HeapCensusSlot { uint64_t ptr; uint32_t site; uint32_t size; };
static HeapCensusSlot* g_hc = nullptr;
static constexpr uint32_t HC_CAP = 1u << 17;          // 2 mb of slots
static constexpr uint64_t HC_TOMB = 1;
static uint32_t g_hc_overflow = 0;
static inline uint32_t hc_hash(uint64_t p) { return (uint32_t)((p >> 4) * 2654435761u) & (HC_CAP - 1); }
static void hc_add(void* ptr, size_t size, void* ra) {
    if (!g_hc || !ptr) return;
    uint64_t p = (uint64_t)(uintptr_t)ptr;
    uint32_t h = hc_hash(p);
    for (uint32_t i = 0; i < 64; i++) {
        HeapCensusSlot& s = g_hc[(h + i) & (HC_CAP - 1)];
        if (s.ptr == 0 || s.ptr == HC_TOMB) {
            s.ptr = p; s.site = (uint32_t)(uintptr_t)ra;
            s.size = size > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)size;
            return;
        }
    }
    g_hc_overflow++;
}
static void hc_del(void* ptr) {
    if (!g_hc || !ptr) return;
    uint64_t p = (uint64_t)(uintptr_t)ptr;
    uint32_t h = hc_hash(p);
    for (uint32_t i = 0; i < 64; i++) {
        HeapCensusSlot& s = g_hc[(h + i) & (HC_CAP - 1)];
        if (s.ptr == p) { s.ptr = HC_TOMB; return; }
        if (s.ptr == 0) return;
    }
}
void KernelHeap::CensusEnable() {
    if (g_hc) return;
    g_hc = (HeapCensusSlot*)PMM::AllocBytes(sizeof(HeapCensusSlot) * HC_CAP);   // zeroed
}
uint32_t KernelHeap::CensusCapacity() { return g_hc ? HC_CAP : 0; }
uint32_t KernelHeap::CensusOverflow() { return g_hc_overflow; }
bool KernelHeap::CensusEntry(uint32_t i, uint32_t* site, uint32_t* size) {
    if (!g_hc || i >= HC_CAP) return false;
    uint64_t p = g_hc[i].ptr;
    if (p == 0 || p == HC_TOMB) return false;
    *site = g_hc[i].site; *size = g_hc[i].size;
    return true;
}

// the synchronous heap grow ran while a syscall held kls and took 40-130 ms for pmm to find and
// zero a large chunk, stalling the gui. this refill grows from the logging process with the heap
// guard dropped during the pmm call. kurono.heapreserve=0 turns it off.
static bool g_reserve_on = true;

// give unused regions back to pmm. keep one free block for the refill reserve, and return every
// other free tail and fully free region. it runs under the heap guard so no allocator holds a
// pointer into a released block, and only cuts free blocks.
#define HEAP_TRIM_MIN  (2ULL * 1024 * 1024)   // do not bother below this much tail
static size_t g_trim_returned = 0;            // bytes given back by the last pass
static bool   g_trim_on = true;               // kurono.heap.trim=0 reverts

// walk one region's block chain. returns false when the chain is not
// trustworthy (then the region is left alone). sets used bytes, the last
// block's offset/size and whether the region is a single block.
static bool region_walk(int r, size_t* used, size_t* last_off, size_t* last_size,
                        bool* last_used, bool* single) {
    uint8_t* base = g_reg_base[r];
    uint8_t* end  = base + g_reg_cap[r];
    *used = 0; *single = true; *last_off = 0; *last_size = 0; *last_used = false;
    int n = 0;
    for (uint8_t* p = base; p + HEAP_HEADER_SIZE <= end; ) {
        HeapBlock* b = (HeapBlock*)p;
        if (!valid_magic(b->flags) || b->size < HEAP_MIN_PAYLOAD) return false;
        if (p + HEAP_HEADER_SIZE + b->size > end) return false;
        if (n > 0) *single = false;
        if (block_used(b)) *used += b->size;
        *last_off  = (size_t)(p - base);
        *last_size = (size_t)b->size;
        *last_used = block_used(b);
        p += HEAP_HEADER_SIZE + b->size;
        n++;
    }
    return n > 0;
}

// what the trim needs from one region without walking it: the live bytes from the counter and the
// last block from the footer at the very end (blocks tile a region exactly).
static bool region_info(int r, size_t* used, size_t* last_off, size_t* last_size,
                        bool* last_used, bool* single) {
    if (!g_counters) return region_walk(r, used, last_off, last_size, last_used, single);
    uint8_t* base = g_reg_base[r];
    size_t cap = g_reg_cap[r];
    uint64_t foot = *(uint64_t*)(base + cap - HEAP_FOOTER_SIZE);
    uint64_t sz = foot & ~(1ULL << 63);
    if (sz < HEAP_MIN_PAYLOAD || sz + HEAP_HEADER_SIZE > cap) return false;
    HeapBlock* b = (HeapBlock*)(base + cap - sz - HEAP_HEADER_SIZE);
    if (!valid_magic(b->flags) || b->size != sz) return false;
    *used = g_reg_used[r];
    *last_off = cap - (size_t)sz - HEAP_HEADER_SIZE;
    *last_size = (size_t)sz;
    *last_used = block_used(b);
    *single = *last_off == 0;
    return true;
}

// free-block census for the [heapreg] log: free payload bytes, the number of free blocks and the
// largest one. head_bytes is the free run at the front of each region, the only other part that
// can go back to pmm without moving a live block.
static void region_free_stats(size_t* free_bytes, int* free_blocks, size_t* largest,
                              size_t* head_bytes) {
    *free_bytes = 0; *free_blocks = 0; *largest = 0; *head_bytes = 0;
    for (int r = 0; r < g_reg_count; r++) {
        uint8_t* base = g_reg_base[r];
        uint8_t* end  = base + g_reg_cap[r];
        bool prefix_free = true;
        for (uint8_t* p = base; p + HEAP_HEADER_SIZE <= end; ) {
            HeapBlock* b = (HeapBlock*)p;
            if (!valid_magic(b->flags) || b->size < HEAP_MIN_PAYLOAD) break;
            if (p + HEAP_HEADER_SIZE + b->size > end) break;
            if (!block_used(b)) {
                *free_bytes += b->size;
                (*free_blocks)++;
                if (b->size > *largest) *largest = b->size;
                if (prefix_free) *head_bytes += b->size;
            } else {
                prefix_free = false;
            }
            p += HEAP_HEADER_SIZE + b->size;
        }
    }
}

// give the free space at the end of one region (and whole empty regions) back
// to the pmm, keeping the largest free block untouched as the reserve. called
// with the heap guard held; every pmm call is for a purely free tail.
// one measurement pass: live bytes, and the biggest free tail plus its region.
//
static void region_measure(size_t* live_out, size_t* largest_tail, int* largest_reg) {
    size_t live = 0, largest = 0;
    int lr = -1;
    for (int r = 0; r < g_reg_count; r++) {
        size_t used, off, sz; bool lu, single;
        if (!region_info(r, &used, &off, &sz, &lu, &single)) continue;
        live += used;
        if (!lu && sz > largest) { largest = sz; lr = r; }
    }
    *live_out = live; *largest_tail = largest; *largest_reg = lr;
}

// hysteresis: a free tail is handed back only after the SAME region has shown a
// trim-eligible tail for this many consecutive refill passes (500 ms each), and
// any growth restarts every count. without it the trim ran on every pass, so a
// churn loop that peaked just above the reserve could grow a region and have it
// cut back on alternating passes. 6 passes = 3 s of calm before memory goes back.
#define HEAP_TRIM_DWELL 6

// gives back memory the workload does not hold. It keeps one free block big enough
// for the refill, trims that reserve to what live data needs, and returns other free
// tails or whole free regions to pmm. The ranges stay in the kernel direct map
// (`kurono.directmap=0` boot identity), so no page table entries change.
static size_t heap_trim_locked(size_t* live_out) {
    size_t live = 0, largest_tail = 0;
    int reserve_reg = -1;
    region_measure(&live, &largest_tail, &reserve_reg);
    size_t returned = 0;
    if (live_out) *live_out = live;
    if (!g_trim_on || g_reg_count <= 0) return 0;
    // one hysteresis step per refill pass: note which regions show a free tail
    // worth handing back, and how long they have shown it. a slot reused by a
    // different region restarts its count; growth cleared them all already.
    for (int r = 0; r < g_reg_count; r++) {
        size_t used, off, sz; bool last_used, single;
        bool ok = region_info(r, &used, &off, &sz, &last_used, &single);
        size_t tail = ok ? (g_reg_cap[r] - off - HEAP_HEADER_SIZE) : 0;
        if (g_trim_base[r] != g_reg_base[r]) { g_trim_base[r] = g_reg_base[r]; g_trim_seen[r] = 0; }
        if (ok && !last_used && tail >= HEAP_TRIM_MIN) {
            if (g_trim_seen[r] < 255) g_trim_seen[r]++;
        } else {
            g_trim_seen[r] = 0;
        }
    }
    size_t want = heap_reserve_want(live);
    for (;;) {
        if (g_reg_count <= 0) break;
        // recompute after every change: freeing a region swaps the last slot
        // into its place, so a cached index would name the wrong region.
        region_measure(&live, &largest_tail, &reserve_reg);
        want = heap_reserve_want(live);
        bool did = false;
        for (int r = 0; r < g_reg_count; r++) {
            size_t used, off, sz; bool last_used, single;
            if (!region_info(r, &used, &off, &sz, &last_used, &single)) continue;
            if (last_used) continue;
            if (g_trim_seen[r] < HEAP_TRIM_DWELL) continue;   // hysteresis
            HeapBlock* last = (HeapBlock*)(g_reg_base[r] + off);
            size_t cap = g_reg_cap[r];
            uint8_t* base = g_reg_base[r];
            size_t keep = (r == reserve_reg) ? want : 0;   // bytes of tail to keep
            // never release the LAST region even if it happens to be all free:
            // the heap must keep an arena to allocate from. with live bytes this
            // cannot happen (the kernel itself holds allocations), but a bug that
            // emptied the heap must not turn into g_reg_count == 0 here.
            if (single && keep == 0 && g_reg_count > 1) {
                // the whole region is one free block: hand the region back.
                freelist_remove(last);
                region_drop_slot(r);
                g_total_cap -= cap;
                g_drops++;
                returned += cap;
                PMM::FreeBytes(base, cap);
                did = true;
                break;
            }
            // shrink the free tail, keeping at least `keep` (or the block minimum).
            size_t tail = cap - off - HEAP_HEADER_SIZE;
            size_t req  = HEAP_MIN_PAYLOAD > keep ? HEAP_MIN_PAYLOAD : keep;
            if (tail <= req) continue;
            size_t R = ((tail - req) / PAGE_SIZE) * PAGE_SIZE;
            if (R < HEAP_TRIM_MIN) continue;
            size_t new_cap = cap - R;
            freelist_remove(last);
            last->size = new_cap - off - HEAP_HEADER_SIZE;
            mark_free(last);
            g_reg_cap[r] = new_cap;
            g_total_cap -= R;
            freelist_push(last);
            g_trim_seen[r] = 0;   // the tail is at `keep` now: dwell before the next bite
            PMM::FreeBytes(base + new_cap, R);
            returned += R;
            did = true;
            break;
        }
        if (!did) break;
    }
    if (returned) g_trim_returned += returned;
    return returned;
}

// kurono.heap.verify=1: every refill pass compares the counters with a full walk
static bool g_verify = false;
static uint32_t g_verify_bad;
static void heap_verify_locked() {
    for (int r = 0; r < g_reg_count; r++) {
        size_t used, off, sz; bool lu, single;
        if (!region_walk(r, &used, &off, &sz, &lu, &single)) continue;
        if (used != g_reg_used[r] && g_verify_bad++ < 8) {
            SerialLogger::Log("Heap: counter mismatch, region "); SerialLogger::LogDec(r);
            SerialLogger::Log(" walk_kb="); SerialLogger::LogDec((uint32_t)(used >> 10));
            SerialLogger::Log(" counter_kb="); SerialLogger::LogDec((uint32_t)(g_reg_used[r] >> 10));
            SerialLogger::Log("\r\n");
        }
    }
}

void KernelHeap::RefillReserve() {
    if (!expanded || (!g_reserve_on && !g_trim_on)) return;
    size_t largest = 0, live = 0;
    {
        HeapIrqGuard _g;
        if (g_growing) return;
        // one walk over the regions: trims the tails it can give back and
        // reports the live bytes the reserve is sized from.
        heap_trim_locked(&live);
        g_live_bytes = live;
        if (g_verify) heap_verify_locked();
        if (g_reg_count >= HEAP_MAX_REGIONS - 1) return;   // after the trim: a full table must still shrink
        int hops = 0;
        for (FreeLink* l = g_free_big; l && hops < 4096; l = l->next, hops++) {
            if (!link_ok(l)) break;
            HeapBlock* b = block_from_link(l);
            if (b->size > largest) largest = b->size;
        }
    }
    if (!g_reserve_on) return;
    const size_t ALIGN = 2ULL * 1024 * 1024;
    size_t want = heap_reserve_want(live);
    if (largest >= want) return;
    // a fragmented free space (lots of small blocks, no big one) is not fixed by
    // buying more memory: that only grew the total, never shrank a fragment.
    // grow only when the heap is genuinely short of free bytes; a request that
    // still cannot be served falls back to the synchronous heap_grow in Alloc.
    size_t freeb = g_total_cap > live ? g_total_cap - live : 0;
    if (freeb >= want * 2) return;
    size_t chunk = heap_chunk_for(want);
    chunk = (chunk + ALIGN - 1) & ~(ALIGN - 1);
    void* mem = PMM::AllocBytes(chunk);   // no heap guard held
    if (!mem) return;
    bool added = false;
    {
        HeapIrqGuard _g;
        if (g_reg_count < HEAP_MAX_REGIONS) { heap_add_region(mem, chunk); added = true; }
    }
    if (!added) { PMM::FreeBytes(mem, chunk); return; }
    SerialLogger::Log("Heap: reserve grew by ");
    SerialLogger::LogDec((uint32_t)(chunk / (1024 * 1024)));
    SerialLogger::Log(" MB (total ");
    SerialLogger::LogDec((uint32_t)(g_total_cap / (1024 * 1024)));
    SerialLogger::Log(" MB)\r\n");
}

// one "[heapreg] <tag> ..." line: regions, total cap, live bytes, free tail of
// each region. the memcensus prints it so "the heap holds 403 mb" can be split
// into live, free reserve and free tail handed back.
void KernelHeap::LogLayout(const char* tag) {
    HeapIrqGuard _g;
    size_t freeb = 0, flargest = 0, headb = 0; int fblocks = 0;
    region_free_stats(&freeb, &fblocks, &flargest, &headb);
    SerialLogger::Log("[heapreg] ");
    SerialLogger::Log(tag);
    SerialLogger::Log(" regions="); SerialLogger::LogDec((int)g_reg_count);
    SerialLogger::Log(" total_kb="); SerialLogger::LogDec((uint32_t)(g_total_cap >> 10));
    SerialLogger::Log(" free_kb="); SerialLogger::LogDec((uint32_t)(freeb >> 10));
    SerialLogger::Log(" free_blocks="); SerialLogger::LogDec(fblocks);
    SerialLogger::Log(" largest_free_kb="); SerialLogger::LogDec((uint32_t)(flargest >> 10));
    SerialLogger::Log(" head_free_kb="); SerialLogger::LogDec((uint32_t)(headb >> 10));
    SerialLogger::Log(" direct_kb="); SerialLogger::LogDec((uint32_t)(g_direct_bytes >> 10));
    SerialLogger::Log("/"); SerialLogger::LogDec((int)g_direct_n);
    SerialLogger::Log(" direct_max="); SerialLogger::LogDec((int)HEAP_DIRECT_MAX);
    SerialLogger::Log(" trim_kb="); SerialLogger::LogDec((uint32_t)(g_trim_returned >> 10));
    SerialLogger::Log("\r\n");
    for (int r = 0; r < g_reg_count; r++) {
        size_t used, off, sz; bool lu, single;
        bool ok = region_walk(r, &used, &off, &sz, &lu, &single);
        size_t head = 0;   // free run at the front of this region
        if (ok) {
            uint8_t* hp = g_reg_base[r];
            uint8_t* hend = hp + g_reg_cap[r];
            while (hp + HEAP_HEADER_SIZE <= hend) {
                HeapBlock* hb = (HeapBlock*)hp;
                if (!valid_magic(hb->flags) || hb->size < HEAP_MIN_PAYLOAD) break;
                if (hp + HEAP_HEADER_SIZE + hb->size > hend || block_used(hb)) break;
                head += hb->size;
                hp += HEAP_HEADER_SIZE + hb->size;
            }
        }
        SerialLogger::Log("[heapreg]   r"); SerialLogger::LogDec((int)r);
        SerialLogger::Log(" cap_kb="); SerialLogger::LogDec((int)(g_reg_cap[r] >> 10));
        if (!ok) { SerialLogger::Log(" BADCHAIN\r\n"); continue; }
        SerialLogger::Log(" used_kb="); SerialLogger::LogDec((int)(used >> 10));
        SerialLogger::Log(" head_kb="); SerialLogger::LogDec((int)(head >> 10));
        SerialLogger::Log(" tail_kb=");
        if (!lu) SerialLogger::LogDec((int)((g_reg_cap[r] - off - HEAP_HEADER_SIZE) >> 10));
        else SerialLogger::Log("0");
        SerialLogger::Log(" single="); SerialLogger::Log(single ? "1" : "0");
        SerialLogger::Log("\r\n");
    }
}
void KernelHeap::SetCounters(bool on) { g_counters = on; }
void KernelHeap::SetLazyFree(bool on) { g_lazy_free = on; }
void KernelHeap::SetReallocLocked(bool on) { g_realloc_locked = on; }
void KernelHeap::SetVerify(bool on) { g_verify = on; }
void KernelHeap::Churn(uint32_t* grows, uint32_t* drops, uint32_t* mismatches) {
    *grows = g_grows; *drops = g_drops; *mismatches = g_verify_bad;
}
void KernelHeap::SetReserve(bool on) { g_reserve_on = on; }
void KernelHeap::SetTrim(bool on) { g_trim_on = on; }

void* KernelHeap::Alloc(size_t size) {
    return AllocFrom(size, __builtin_return_address(0));
}

void* KernelHeap::AllocFrom(size_t size, void* site) {
    if (g_heap_direct && expanded && size >= HEAP_DIRECT_MIN && size < (1ULL << 40)) {
        // the pmm call (and its zeroing) runs without the heap lock
        size_t payload = (size + HEAP_FOOTER_SIZE + 15) & ~(size_t)15;
        size_t bytes = (HEAP_HEADER_SIZE + payload + 4095) & ~(size_t)4095;
        uint8_t* mem = (uint8_t*)PMM::AllocBytes(bytes);
        if (mem) {
            HeapIrqGuard _g;
            if (g_direct_n < HEAP_DIRECT_MAX) {
                g_direct[g_direct_n].base = mem;
                g_direct[g_direct_n].bytes = bytes;
                g_direct_n++;
                g_direct_bytes += bytes;
                HeapBlock* b = (HeapBlock*)mem;
                b->size = bytes - HEAP_HEADER_SIZE;
                mark_used(b);
                void* out = mem + HEAP_HEADER_SIZE;
                hc_add(out, size, site);
                if (TaskMem::g_on) TaskMem::OnHeapAlloc(out, b->size, (uint32_t)_g.cpu);
                if (GfxTrace::On()) GfxTrace::NoteHeap(size);   // gfxtrace alloc delta
                return out;
            }
            PMM::FreeBytes(mem, bytes);   // table full: the region heap takes it
        }
    }
    HeapIrqGuard _g;   // interrupt-safe: blocks IRQ-context re-entry
    size_t asked = size;
    if (!initialized) Init();
    if (size == 0) size = 1;
    // reserve the 8-byte footer outside the caller's payload. it is read during backward coalesce; if
    // it overlapped user data a full-size write could clobber it and later trip free() bad magic.
    // round size plus footer to 16 bytes.
    if (size > (size_t)-1 - 15 - HEAP_FOOTER_SIZE) return nullptr;
    size = (size + HEAP_FOOTER_SIZE + 15) & ~(size_t)15;
    if (size < HEAP_MIN_PAYLOAD) size = HEAP_MIN_PAYLOAD;

    HeapBlock* block = FindFree(size);
    if (!block && expanded && heap_grow(size)) block = FindFree(size);
    if (!block) {
        heap_warn("Heap: OOM!\r\n");
        return nullptr;
    }

    freelist_remove(block);

    uint64_t remaining = block->size - size;
    // need room for header + min payload + footer for the split-off remainder.
    if (remaining >= HEAP_HEADER_SIZE + HEAP_MIN_PAYLOAD) {
        HeapBlock* next = (HeapBlock*)((uint8_t*)block + HEAP_HEADER_SIZE + size);
        next->size  = remaining - HEAP_HEADER_SIZE;
        mark_free(next);
        freelist_push(next);
        block->size = size;
    }

    mark_used(block);
    int br = region_of((const uint8_t*)block);
    if (br >= 0) g_reg_used[br] += block->size;
    void* out = (void*)((uint8_t*)block + HEAP_HEADER_SIZE);
    hc_add(out, asked, site);
    if (TaskMem::g_on) TaskMem::OnHeapAlloc(out, block->size, (uint32_t)_g.cpu);   // owner side table, no header change
    if (GfxTrace::On()) GfxTrace::NoteHeap(asked);   // gfxtrace alloc delta
    return out;
}

// if u break this nothing crashes right away, it just slowly corrupts everything
void KernelHeap::Free(void* ptr) {
    if (!ptr) return;
    HeapIrqGuard _g;   // interrupt-safe: blocks IRQ-context re-entry

    uint8_t* data = (uint8_t*)ptr;

    int region = region_of(data);
    bool in_active = region >= 0;
    bool in_boot   = expanded &&
                     (data >= boot_buffer && data < boot_buffer + BOOT_CAPACITY);
    if (!in_active && !in_boot) {
        int di = direct_find(data);   // a direct (pmm-backed) block
        if (di < 0) return;
        HeapBlock* db = (HeapBlock*)(data - HEAP_HEADER_SIZE);
        if (!valid_magic(db->flags) || !block_used(db)) { heap_warn("Heap: direct Free() bad block (ignored)\r\n"); return; }
        hc_del(ptr);
        if (TaskMem::g_on) TaskMem::OnHeapFree(ptr, db->size);
        uint8_t* base = g_direct[di].base;
        size_t bytes = g_direct[di].bytes;
        db->flags = 0;
        g_direct[di] = g_direct[g_direct_n - 1];
        g_direct_n--;
        g_direct_bytes -= bytes;
        PMM::FreeBytes(base, bytes);
        return;
    }

    HeapBlock* block = (HeapBlock*)(data - HEAP_HEADER_SIZE);

    if (!valid_magic(block->flags)) {
        // freeing a pointer whose header isn't a live block (stray/double free
        // of an already-coalesced region). ignore it safely; rate-limited log
        // so it can never cascade into a flood.
        heap_warn("Heap: Free() bad magic (ignored)\r\n");
        return;
    }
    if (!block_used(block)) {
        heap_warn("Heap: Double free (ignored)\r\n");
        return;
    }
    hc_del(ptr);
    // sanity check: header size matches footer
    uint64_t fsz = *footer_of(block) & ~(1ULL << 63);
    if (fsz != block->size) {
        heap_warn("Heap: Free() corrupt footer (ignored)\r\n");
        return;
    }
    // charge back to the block's original owner. bootstrap blocks freed after
    // expansion were never in the enable-time baseline, so they are skipped.
    if (in_active && TaskMem::g_on) TaskMem::OnHeapFree(ptr, block->size);
    if (in_active) g_reg_used[region] -= block->size < g_reg_used[region] ? block->size : g_reg_used[region];

    mark_free(block);

    // only coalesce within the block's own region; bootstrap fragments after
    // expansion stay isolated.
    if (!in_active) {
        // no freelist insertion for boot-region frees post-expansion
        return;
    }

    uint8_t* region_base = g_reg_base[region];
    uint8_t* heap_end    = region_base + g_reg_cap[region];

    // forward coalesce - O(1) via footer
    while (true) {
        HeapBlock* n = next_block(heap_end, block);
        if (!n || block_used(n)) break;
        freelist_remove(n);
        block->size += HEAP_HEADER_SIZE + n->size;
        n->flags = 0;
        n->size  = 0;
        mark_free(block);
    }

    // backward coalesce - O(1) via previous footer
    while (true) {
        HeapBlock* p2 = prev_block(region_base, block);
        if (!p2 || block_used(p2)) break;
        freelist_remove(p2);
        p2->size += HEAP_HEADER_SIZE + block->size;
        block->flags = 0;
        block->size  = 0;
        block = p2;
        mark_free(block);
    }

    // an extra region that is now one free block goes back to the pmm, so a
    // launched app's arena is reclaimed when it exits instead of staying
    // reserved for the rest of the boot. the first region stays as the floor.
    // with the trim on, an empty region waits there (see g_lazy_free); a nearly full table still
    // gives it back at once
    if ((!g_lazy_free || !g_trim_on || g_reg_count > HEAP_MAX_REGIONS * 3 / 4) &&
        g_reg_count > 1 && block == (HeapBlock*)region_base &&
        block->size == g_reg_cap[region] - HEAP_HEADER_SIZE) {
        size_t cap = g_reg_cap[region];
        region_drop_slot(region);
        g_total_cap -= cap;
        g_drops++;
        PMM::FreeBytes(region_base, cap);
        return;
    }

    freelist_push(block);
}

void KernelHeap::Coalesce(HeapBlock* block) {
    // coalescing is folded into Free() for O(1) behaviour; retained for ABI.
    (void)block;
}

void* KernelHeap::Realloc(void* ptr, size_t new_size) {
    if (!ptr) return Alloc(new_size);
    if (new_size == 0) { Free(ptr); return nullptr; }
    if (new_size > (size_t)-1 - 15) return nullptr;
    if (g_realloc_locked) { HeapIrqGuard _g; return ReallocCopy(ptr, new_size, __builtin_return_address(0)); }
    // the caller owns ptr, so the new block and the copy need no heap lock.
    return ReallocCopy(ptr, new_size, __builtin_return_address(0));
}

void* KernelHeap::ReallocCopy(void* ptr, size_t new_size, void* site) {
    uint64_t old_size;
    {
        HeapIrqGuard _g;
        HeapBlock* block = (HeapBlock*)((uint8_t*)ptr - HEAP_HEADER_SIZE);
        if (!valid_magic(block->flags) || !block_used(block)) return nullptr;
        old_size = block->size;
    }

    // match Alloc's footer reservation so the grow threshold is computed
    // against the same block geometry (last 8 bytes reserved for the
    // boundary-tag footer, never handed to the caller).
    size_t want = (new_size + HEAP_FOOTER_SIZE + 15) & ~(size_t)15;
    if (want < HEAP_MIN_PAYLOAD) want = HEAP_MIN_PAYLOAD;
    if (old_size >= want) return ptr;

    void* new_ptr = AllocFrom(new_size, site);
    if (!new_ptr) return nullptr;

    size_t copy_size = old_size < new_size ? (size_t)old_size : new_size;
    __builtin_memcpy(new_ptr, ptr, copy_size);

    Free(ptr);
    return new_ptr;
}

void KernelHeap::LockedCall(void (*fn)(void*), void* arg) {
    HeapIrqGuard _g;   // same guard as Alloc/Free: serialized with every heap op
    fn(arg);
}

void KernelHeap::Reset() {
    initialized = false;
    g_free_head = nullptr;
    g_free_big = nullptr;
    Init();
}

size_t KernelHeap::GetTotal() {
    return g_total_cap + g_direct_bytes;   // regions + direct blocks
}

size_t KernelHeap::GetUsed() {
    HeapIrqGuard _g;   // interrupt-safe: walk must not race an IRQ-context alloc
    size_t used = 0;
    if (g_counters) {
        for (int r = 0; r < g_reg_count; r++) used += g_reg_used[r];
        return used + g_direct_bytes;
    }
    for (int r = 0; r < g_reg_count; r++) {
        uint8_t* ptr = g_reg_base[r];
        uint8_t* end = g_reg_base[r] + g_reg_cap[r];
        while (ptr + HEAP_HEADER_SIZE <= end) {
            HeapBlock* block = (HeapBlock*)ptr;
            if (!valid_magic(block->flags)) break;
            if (block_used(block)) used += block->size;
            ptr += HEAP_HEADER_SIZE + block->size;
            if (block->size == 0) break;
        }
    }
    return used + g_direct_bytes;   // direct blocks are all in use
}

size_t KernelHeap::GetFree() {
    size_t total = g_total_cap;
    size_t used  = GetUsed();
    return total > used + HEAP_HEADER_SIZE ? total - used - HEAP_HEADER_SIZE : 0;
}

bool KernelHeap::IsValidBlock(void* ptr) {
    if (!ptr) return false;
    HeapIrqGuard _g;
    uint8_t* data = (uint8_t*)ptr;
    int r = region_of(data);
    if (r < 0 && direct_find(data) >= 0) {   // a direct block
        HeapBlock* db = (HeapBlock*)(data - HEAP_HEADER_SIZE);
        return valid_magic(db->flags) && block_used(db);
    }
    if (r < 0 || data < g_reg_base[r] + HEAP_HEADER_SIZE) return false;
    HeapBlock* block = (HeapBlock*)(data - HEAP_HEADER_SIZE);
    return valid_magic(block->flags) && block_used(block);
}

void KernelHeap::LogMemReport(const char* tag) {
    const uint64_t MB = 1024 * 1024;
    SerialLogger::Log("[memrep] ");
    SerialLogger::Log(tag);
    SerialLogger::Log(" ram=");
    SerialLogger::LogDec((uint32_t)(PMM::GetTotalMemory() / MB));
    SerialLogger::Log("MB pmm_free=");
    SerialLogger::LogDec((uint32_t)(PMM::GetFreeMemory() / MB));
    SerialLogger::Log("MB heap_used=");
    SerialLogger::LogDec((uint32_t)(GetUsed() / MB));
    SerialLogger::Log("MB heap_total=");
    SerialLogger::LogDec((uint32_t)(GetTotal() / MB));
    SerialLogger::Log("MB\r\n");
}

// kurono.heaptest=1: 40 rounds that grow regions, shrink and grow blocks and free everything, with the
// refill running beside it, then 12 s of calm. prints what is left, so old and new flags compare.
void KernelHeap::SelfTest() {
    while (Timer::GetTicks() < 25000u) Scheduler::SleepMs(250);
    const int N = 300;
    void** p = (void**)Alloc(N * sizeof(void*));
    size_t* sz = (size_t*)Alloc(N * sizeof(size_t));
    if (!p || !sz) return;
    uint32_t g0, d0, m0; Churn(&g0, &d0, &m0);
    size_t used0 = GetUsed(), total0 = GetTotal();
    uint64_t pmm0 = PMM::GetFreeMemory();
    uint32_t bad = 0, seed = 12345, worst = 0;
    for (int round = 0; round < 40; round++) {
        for (int i = 0; i < N; i++) {
            seed = seed * 1103515245u + 12345u;
            sz[i] = 64 + (seed >> 8) % (100u * 1024u);
            p[i] = Alloc(sz[i]);
            if (p[i]) { __builtin_memset(p[i], i & 0xFF, sz[i]); }
        }
        for (int i = 0; i < N; i += 3) {
            if (!p[i]) continue;
            size_t ns = sz[i] * 2;
            uint32_t t0 = Timer::GetTicks();
            void* q = Realloc(p[i], ns);
            uint32_t dt = Timer::GetTicks() - t0;
            if (dt > worst) worst = dt;
            if (!q) continue;
            for (size_t k = 0; k < sz[i]; k += 997) if (((uint8_t*)q)[k] != (uint8_t)(i & 0xFF)) { bad++; break; }
            p[i] = q; sz[i] = ns;
        }
        for (int i = 0; i < N; i++) { if (p[i]) Free(p[i]); p[i] = nullptr; }
        Scheduler::SleepMs(round % 4 == 3 ? 700 : 100);
    }
    Scheduler::SleepMs(12000);
    uint32_t g1, d1, m1; Churn(&g1, &d1, &m1);
    SerialLogger::Log("[heaptest] grows="); SerialLogger::LogDec(g1 - g0);
    SerialLogger::Log(" drops="); SerialLogger::LogDec(d1 - d0);
    SerialLogger::Log(" counter_mismatch="); SerialLogger::LogDec(m1 - m0);
    SerialLogger::Log(" data_bad="); SerialLogger::LogDec(bad);
    SerialLogger::Log(" used_kb="); SerialLogger::LogDec((uint32_t)(used0 >> 10)); SerialLogger::Log("->"); SerialLogger::LogDec((uint32_t)(GetUsed() >> 10));
    SerialLogger::Log(" total_kb="); SerialLogger::LogDec((uint32_t)(total0 >> 10)); SerialLogger::Log("->"); SerialLogger::LogDec((uint32_t)(GetTotal() >> 10));
    SerialLogger::Log(" pmm_free_kb="); SerialLogger::LogDec((uint32_t)(pmm0 >> 10)); SerialLogger::Log("->"); SerialLogger::LogDec((uint32_t)(PMM::GetFreeMemory() >> 10));
    SerialLogger::Log(" realloc_worst_ms="); SerialLogger::LogDec(worst);
    SerialLogger::Log("\r\n");
    Free(p); Free(sz);
    LogLayout("heaptest");
}
