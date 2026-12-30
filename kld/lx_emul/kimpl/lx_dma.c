// lx_emul: DMA and the page allocator.
//
// Three kinds of memory a device can see, all from broker-owned frames (the
// container never learns a physical address any other way):
//
//  1. COHERENT  dma_alloc_coherent -> one broker DMA_ALLOC per allocation. x86
//     DMA is cache coherent, so a write-back mapping is correct.
//  2. PAGES     alloc_pages() comes from a 64 MiB VA arena populated on demand
//     in 256 KiB broker chunks, with a REAL struct page array behind it.
//     vmemmap_base is set so the inline virt_to_page()/page_address() maths
//     (page_offset_base = 0, so __pa(x) == x) lands in that array. A page
//     handed to dma_map_page() is mapped directly, zero copy.
//  3. BOUNCE    anything else (kmalloc'd skb heads, stack buffers) is mapped
//     through a bounce pool, the swiotlb design Linux itself uses when there is
//     no IOMMU: map copies TO_DEVICE data in, unmap/sync_for_cpu copies
//     FROM_DEVICE data out. One memcpy per packet, correct for every driver.
//
// Without an IOMMU the bus address equals the physical address; under VFIO or
// VT-d it is the IOVA the broker reports. Nothing here assumes which.
//
// end

#include <linux/kernel.h>
#include <linux/dma-mapping.h>
#include <linux/mm.h>
#include <linux/gfp.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "lx_kshim.h"
#include "lx_broker.h"

// gsp cards need the 64 MB gsp-rm image in device visible pages, on top of the
// buffers. 1 MiB chunks keep the number of broker dma records the same.
#ifdef KLD_LX618
#define LX_CHUNK_PAGES  256u
#define LX_ARENA_MB     256ul
#define LX_MAX_COHERENT 512
#else
#define LX_CHUNK_PAGES  64u
#define LX_ARENA_MB     64ul
#define LX_MAX_COHERENT 128
#endif
#define LX_CHUNK_BYTES  (LX_CHUNK_PAGES * PAGE_SIZE)

static volatile unsigned int lx_dma_lock;

static long lx_broker_dma_alloc(void *va, unsigned long pages, unsigned int bits)
{
    return lx_broker_call(LX_KLD_OP_DMA_ALLOC, (unsigned long)va, pages, bits, 0);
}

static unsigned int lx_mask_bits(u64 mask)
{
    if (!mask)
        return 32;
    return 64u - (unsigned int)__builtin_clzll(mask);
}

// the widest address every device of this container takes, 32 until a driver has set
// its mask. the shared pools below ask for memory by it: asking for memory below 4 gb for a
// card that takes 64 bit addresses (iwlwifi on the be200) lost wi-fi frames on a laptop with
// 1.4 gb down there and 28 gb free above. a family that was tried with it sets lx_dma_wide,
// the others stay below 4 gb.
#ifdef KLD_DMA_WIDE
int lx_dma_wide = 1;
#else
int lx_dma_wide __attribute__((weak));
#endif
static unsigned int lx_pool_bits;
static unsigned int lx_pool_ask(void) { return lx_pool_bits ? lx_pool_bits : 32; }

static void lx_pool_note_mask(u64 mask)
{
    unsigned int b = lx_dma_wide ? lx_mask_bits(mask) : 32;
    if (b < 32)
        b = 32;                   // the pools never went lower; lx_dma_reach below looks again
    if (!lx_pool_bits || b < lx_pool_bits)
        lx_pool_bits = b;
}

static u64 lx_dev_mask(struct device *dev)
{
    u64 mask = dev && dev->dma_mask && *dev->dma_mask ? *dev->dma_mask : DMA_BIT_MASK(32);
    return mask < DMA_BIT_MASK(32) ? DMA_BIT_MASK(32) : mask;   // as before this check existed
}

// may this device reach [bus, bus + size)? a chunk taken before the masks were known, or for
// another device of the container, can lie too high for it.
static int lx_dma_reach(struct device *dev, dma_addr_t bus, size_t size)
{
    return (u64)bus + size - 1 <= lx_dev_mask(dev);
}

// a refused chunk is asked for again after a pause, not for every frame.
static unsigned long long lx_dma_retry_at;
static unsigned long lx_chunk_refused;
static long lx_chunk_alloc(void *va, unsigned int bits)
{
    unsigned long long now = lx_uptime_ns();
    if (now < lx_dma_retry_at)
        return -ENOMEM;
    long bus = lx_broker_dma_alloc(va, LX_CHUNK_PAGES, bits);
    if (bus < 0) {
        lx_chunk_refused++;
        lx_dma_retry_at = now + 100000000ull;
    }
    return bus;
}

// 1. coherent
static struct { void *va; unsigned long pages; dma_addr_t bus; } lx_coh[LX_MAX_COHERENT];

// bus address to container address cache for the register model's page walks.
#define LX_BCACHE_N 256
static struct { unsigned long long key; unsigned long va; unsigned int valid; } lx_bcache[LX_BCACHE_N];
static volatile unsigned int lx_bcache_lock;
static int lx_bcache_used;

void lx_bus_cache_flush(void)
{
    if (!__atomic_load_n(&lx_bcache_used, __ATOMIC_RELAXED))
        return;                  // only the register model fills it
    lx_flock(&lx_bcache_lock);
    for (unsigned int i = 0; i < LX_BCACHE_N; i++)
        lx_bcache[i].valid = 0;
    lx_funlock(&lx_bcache_lock);
}

void *dma_alloc_attrs(struct device *dev, size_t size, dma_addr_t *dma_handle,
                      gfp_t flag, unsigned long attrs)
{
    (void)flag; (void)attrs;
    unsigned long pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    u64 mask = dev ? dev->coherent_dma_mask : DMA_BIT_MASK(32);
    void *va = lx_os_reserve(pages * PAGE_SIZE);
    if (!va)
        return NULL;
    long bus;
    if (lx_nic_model_active() || !lx_broker_available()) {
        bus = (long)(unsigned long)va;
    } else {
        bus = lx_broker_dma_alloc(va, pages, lx_mask_bits(mask));
    }
    if (bus < 0) {
        lx_log("[lx_dma] coherent alloc refused by the broker\n");
        lx_os_unreserve(va, pages * PAGE_SIZE);
        return NULL;
    }
    lx_flock(&lx_dma_lock);
    for (int i = 0; i < LX_MAX_COHERENT; i++) {
        if (!lx_coh[i].va) {
            lx_coh[i].va = va;
            lx_coh[i].pages = pages;
            lx_coh[i].bus = (dma_addr_t)bus;
            break;
        }
    }
    lx_funlock(&lx_dma_lock);
    *dma_handle = (dma_addr_t)bus;
#ifdef KLD_SGDBG
    lx_log("[sgdbg] coherent va=");
    lx_log_hex((unsigned long long)(unsigned long)va);
    lx_log(" bus=");
    lx_log_hex((unsigned long long)bus);
    lx_log(" pages=");
    lx_log_u(pages);
    lx_log("\n");
#endif
    return va;   // broker frames are zeroed
}

void dma_free_attrs(struct device *dev, size_t size, void *cpu_addr,
                    dma_addr_t dma_handle, unsigned long attrs)
{
    (void)dev; (void)size; (void)dma_handle; (void)attrs;
    unsigned long pages = 0;
    lx_flock(&lx_dma_lock);
    for (int i = 0; i < LX_MAX_COHERENT; i++) {
        if (lx_coh[i].va == cpu_addr) {
            pages = lx_coh[i].pages;
            lx_coh[i].va = NULL;
            break;
        }
    }
    lx_funlock(&lx_dma_lock);
    if (!pages)
        return;
    lx_bus_cache_flush();
    if (!lx_nic_model_active() && lx_broker_available())
        lx_broker_call(LX_KLD_OP_DMA_FREE, (unsigned long)cpu_addr, 0, 0, 0);
    lx_os_unreserve(cpu_addr, pages * PAGE_SIZE);
}

// dma capability queries (kernel/dma/mapping.c)
// dma_can_mmap() is asked by sound/core/pcm_native.c's hw_support_mmap() while
// the hw params are constrained: a coherent allocation here is a broker frame
// mapped read/write, so it can be mmap'd (upstream's x86 direct-DMA answer is
// true). __dma_need_sync() is the non-coherent-device sync question; the
// container's frames are cache coherent, so nothing needs a sync step. Both
// answers keep the PCM on its normal path instead of aborting the container.
//
bool dma_can_mmap(struct device *dev)
{
    (void)dev;
    return true;
}

bool __dma_need_sync(struct device *dev, dma_addr_t dma_addr)
{
    (void)dev; (void)dma_addr;
    return false;
}

// dma pools
// each pool allocation is one coherent broker allocation; the driver's gen3
// context-info/prph/IML objects are exactly this, and must be contiguous.
struct dma_pool {
    struct device *dev;
    size_t size;
    size_t align;
    size_t allocation;
};

struct dma_pool *dma_pool_create(const char *name, struct device *dev,
                                 size_t size, size_t align, size_t allocation)
{
    (void)name;
    struct dma_pool *p = kzalloc(sizeof(*p), GFP_KERNEL);
    if (!p)
        return NULL;
    p->dev = dev;
    p->size = size;
    p->align = align;
    p->allocation = allocation ? allocation : size;
    if (p->allocation < size)
        p->allocation = size;
    return p;
}

void dma_pool_destroy(struct dma_pool *pool)
{
    kfree(pool);
}

void *dma_pool_alloc(struct dma_pool *pool, gfp_t mem_flags, dma_addr_t *handle)
{
    if (!pool || !handle)
        return NULL;
    void *v = dma_alloc_coherent(pool->dev, pool->allocation, handle, mem_flags);
    if (v && (mem_flags & __GFP_ZERO))
        memset(v, 0, pool->allocation);
    return v;
}

void dma_pool_free(struct dma_pool *pool, void *vaddr, dma_addr_t addr)
{
    if (!pool)
        return;
    dma_free_coherent(pool->dev, pool->allocation, vaddr, addr);
}

struct dma_pool *dmam_pool_create(const char *name, struct device *dev,
                                  size_t size, size_t align, size_t allocation)
{
    return dma_pool_create(name, dev, size, align, allocation);
}

void dmam_pool_destroy(struct dma_pool *pool)
{
    dma_pool_destroy(pool);
}

int dma_set_mask(struct device *dev, u64 mask)
{
    if (!dev || !dev->dma_mask)
        return -EIO;
    *dev->dma_mask = mask;
    lx_pool_note_mask(mask);
    return 0;
}

int dma_set_coherent_mask(struct device *dev, u64 mask)
{
    if (!dev)
        return -EIO;
    dev->coherent_dma_mask = mask;
    return 0;
}

// 2. the page arena
#define LX_ARENA_BYTES  (LX_ARENA_MB << 20)
#define LX_ARENA_PAGES  (LX_ARENA_BYTES / PAGE_SIZE)
#define LX_ARENA_CHUNKS (LX_ARENA_PAGES / LX_CHUNK_PAGES)

static unsigned long lx_arena_va;
static dma_addr_t lx_arena_chunk_bus[LX_ARENA_CHUNKS];
static unsigned char lx_arena_used[LX_ARENA_PAGES];
static unsigned char lx_arena_order[LX_ARENA_PAGES];
static struct page lx_page_static[LX_ARENA_PAGES];
static struct page *lx_page_array = lx_page_static;
// drm families: a second window right behind the arena for kernel-owned gem runs (lx_pgobj.c), covered
// by the same linear struct page array. 0 = none, every other family.
unsigned long lx_objwin_bytes __attribute__((weak));
static unsigned long lx_objwin_have;

void lx_dma_init(void)
{
    extern void lx_task_shared_init(void);
    lx_task_shared_init();
    if (lx_arena_va)
        return;
    if (lx_objwin_bytes) {
        unsigned long np = (LX_ARENA_BYTES + lx_objwin_bytes) / PAGE_SIZE;
        void *va = lx_os_reserve(LX_ARENA_BYTES + LX_CHUNK_BYTES + lx_objwin_bytes);
        struct page *pa = lx_os_reserve(np * sizeof(struct page));
        if (va && pa) {
            lx_arena_va = (unsigned long)va;
            lx_page_array = pa;
            lx_objwin_have = lx_objwin_bytes;
        } else {
            if (va) lx_os_unreserve(va, LX_ARENA_BYTES + LX_CHUNK_BYTES + lx_objwin_bytes);
            if (pa) lx_os_unreserve(pa, np * sizeof(struct page));
        }
    }
    if (!lx_arena_va)
        lx_arena_va = (unsigned long)lx_os_reserve(LX_ARENA_BYTES + LX_CHUNK_BYTES);
    // align the arena to a chunk so chunk index = offset / 256 KiB.
    lx_arena_va = (lx_arena_va + LX_CHUNK_BYTES - 1) & ~(unsigned long)(LX_CHUNK_BYTES - 1);
    // the inline virt_to_page(x) is vmemmap + (x >> PAGE_SHIFT) because
    // page_offset_base == 0. point vmemmap so that the arena's first page maps
    // onto lx_page_array[0]. addresses outside the arena compute a struct page
    // pointer nobody may dereference - which is why only arena pages are ever
    // treated as pages.
    vmemmap_base = (unsigned long)lx_page_array -
                   (lx_arena_va >> PAGE_SHIFT) * sizeof(struct page);
}

// the object window: va, pages and its first struct page. 0 pages when there is none.
void lx_objwin_view(unsigned long *va, unsigned long *npages, struct page **pages)
{
    lx_dma_init();
    *va = lx_arena_va + LX_ARENA_BYTES;
    *npages = lx_objwin_have / PAGE_SIZE;
    *pages = lx_page_array + LX_ARENA_PAGES;
}

static int lx_arena_chunk_ready(unsigned long chunk)
{
    if (lx_arena_chunk_bus[chunk])
        return 1;
    void *va = (void *)(lx_arena_va + chunk * LX_CHUNK_BYTES);
    // on a host-run test there is no broker, so the virtual address is its own bus
    // address. under kurono the broker is present and this branch never runs.
    if (!lx_broker_available() || lx_nic_model_active()) {
        lx_arena_chunk_bus[chunk] = (dma_addr_t)(unsigned long)va;
        return 1;
    }
    long bus = lx_chunk_alloc(va, lx_pool_ask());
    if (bus < 0)
        return 0;
    lx_arena_chunk_bus[chunk] = (dma_addr_t)bus;
    return 1;
}

static int lx_va_in_arena(unsigned long va)
{
    return lx_arena_va && va >= lx_arena_va && va < lx_arena_va + LX_ARENA_BYTES;
}

// vmap()/vunmap() need to know whether a mapping is the arena's own contiguous
// run (no alias) or a broker alias of scattered pages.
int lx_arena_contains(const void *p)
{
    unsigned long va = (unsigned long)p;
    return va && (lx_va_in_arena(va) ||
                  (lx_objwin_have && va >= lx_arena_va + LX_ARENA_BYTES &&
                   va < lx_arena_va + LX_ARENA_BYTES + lx_objwin_have));
}

// pages from arena va to the end of its broker DMA record (one 256 KiB
// chunk): the broker aliases only runs inside one record.
unsigned long lx_arena_chunk_left(unsigned long va)
{
    if (!lx_va_in_arena(va))
        return 1;
    unsigned long off = (va - lx_arena_va) % LX_CHUNK_BYTES;
    return (LX_CHUNK_BYTES - off) / PAGE_SIZE;
}

static dma_addr_t lx_arena_bus(unsigned long va)
{
    unsigned long off = va - lx_arena_va;
    return lx_arena_chunk_bus[off / LX_CHUNK_BYTES] + (off % LX_CHUNK_BYTES);
}

extern int lx_pgobj_active(void);
extern int lx_pgobj_bus_to_va(unsigned long long bus, void **va);

// the container address behind a bus address handed to the device.
void *lx_bus_to_va(unsigned long long bus)
{
    if (lx_nic_model_active())
        return bus ? (void *)(unsigned long)bus : NULL;
    unsigned long long key = bus & ~0xfffull;
    unsigned int h = (unsigned int)((key >> 12) ^ (key >> 20)) & (LX_BCACHE_N - 1);
    unsigned long va = 0;

    if (!key)
        return NULL;
    lx_flock(&lx_bcache_lock);
    if (lx_bcache[h].valid && lx_bcache[h].key == key) {
        va = lx_bcache[h].va;
        lx_funlock(&lx_bcache_lock);
        return (void *)(va + (unsigned long)(bus & 0xfffu));
    }
    lx_funlock(&lx_bcache_lock);

    if (lx_arena_va) {
        for (unsigned long c = 0; c < LX_ARENA_CHUNKS; c++) {
            dma_addr_t b = lx_arena_chunk_bus[c];
            if (!b || key < b || key >= (unsigned long long)b + LX_CHUNK_BYTES)
                continue;
            va = lx_arena_va + c * LX_CHUNK_BYTES + (unsigned long)(key - b);
            break;
        }
    }
    if (!va) {
        for (int i = 0; i < LX_MAX_COHERENT; i++) {
            if (!lx_coh[i].va)
                continue;
            unsigned long long b = (unsigned long long)lx_coh[i].bus;
            if (key < b || key >= b + (unsigned long long)lx_coh[i].pages * PAGE_SIZE)
                continue;
            va = (unsigned long)lx_coh[i].va + (unsigned long)(key - b);
            break;
        }
    }
    if (!va && lx_pgobj_active()) {
        void *pv = NULL;
        if (lx_pgobj_bus_to_va(key, &pv))
            va = (unsigned long)pv;
    }
    if (!va)
        return NULL;
    lx_flock(&lx_bcache_lock);
    __atomic_store_n(&lx_bcache_used, 1, __ATOMIC_RELAXED);
    lx_bcache[h].key = key;
    lx_bcache[h].va = va;
    lx_bcache[h].valid = 1;
    lx_funlock(&lx_bcache_lock);
    return (void *)(va + (unsigned long)(bus & 0xfffu));
}

#ifdef KLD_PAGE_CENSUS
// what the page allocator is asked for (the d3 report's ttm census): requests
// and refusals per order, and whether any request wanted dma32 / zeroed /
// highmem pages. one line when an order's count reaches 1, 8, 64, 512, 4096.
//
static unsigned long lx_census_req[MAX_PAGE_ORDER + 1];
static unsigned long lx_census_fail[MAX_PAGE_ORDER + 1];
static unsigned long lx_census_dma32, lx_census_zero, lx_census_high;

static void lx_census_note(gfp_t gfp, unsigned int order, int failed)
{
    if (order > MAX_PAGE_ORDER)
        order = MAX_PAGE_ORDER;
    unsigned long c = failed ? ++lx_census_fail[order] : ++lx_census_req[order];
    if (!failed) {
        if (gfp & __GFP_DMA32) lx_census_dma32++;
        if (gfp & __GFP_ZERO) lx_census_zero++;
        if (gfp & __GFP_HIGHMEM) lx_census_high++;
    }
    if (c != 1 && c != 8 && c != 64 && c != 512 && c != 4096)
        return;
    lx_log(failed ? "[lx_dma] census refused order=" : "[lx_dma] census order=");
    lx_log_u(order);
    lx_log(" count=");
    lx_log_u(c);
    lx_log(" gfp=");
    lx_log_hex((unsigned int)gfp);
    lx_log(" dma32=");
    lx_log_u(lx_census_dma32);
    lx_log(" zero=");
    lx_log_u(lx_census_zero);
    lx_log(" highmem=");
    lx_log_u(lx_census_high);
    lx_log("\n");
}
#else
// built for the bochs family only (-DKLD_PAGE_CENSUS); free elsewhere.
static inline void lx_census_note(gfp_t gfp, unsigned int order, int failed)
{
    (void)gfp; (void)order; (void)failed;
}
#endif

struct page *alloc_pages_noprof(gfp_t gfp, unsigned int order)
{
    unsigned long n = 1ul << order;
    lx_census_note(gfp, order, 0);
    if (n > LX_CHUNK_PAGES) {
        lx_census_note(gfp, order, 1);
        return NULL;   // a block may not straddle two broker chunks
    }
    lx_dma_init();
    lx_flock(&lx_dma_lock);
    for (unsigned long i = 0; i + n <= LX_ARENA_PAGES; i += n) {
        unsigned long j;
        for (j = 0; j < n; j++)
            if (lx_arena_used[i + j])
                break;
        if (j < n)
            continue;
        if (!lx_arena_chunk_ready(i / LX_CHUNK_PAGES)) {
            lx_funlock(&lx_dma_lock);
            return NULL;
        }
        for (j = 0; j < n; j++) {
            lx_arena_used[i + j] = 1;
            memset(&lx_page_array[i + j], 0, sizeof(struct page));
        }
        lx_arena_order[i] = (unsigned char)order;
        set_page_count(&lx_page_array[i], 1);
        lx_funlock(&lx_dma_lock);
        if (gfp & __GFP_ZERO)
            memset((void *)(lx_arena_va + i * PAGE_SIZE), 0, n * PAGE_SIZE);
        return &lx_page_array[i];
    }
    lx_funlock(&lx_dma_lock);
    lx_census_note(gfp, order, 1);
    lx_log("[lx_dma] page arena exhausted\n");
    return NULL;
}

// allocates a contiguous run of order-0 pages for objects that need a stable vmap,
// such as drm shm objects. the arena is one contiguous reservation, so no remap is needed.
struct page *lx_alloc_page_run(unsigned long pages)
{
    if (!pages || pages > LX_ARENA_PAGES)
        return NULL;
    lx_dma_init();
    lx_flock(&lx_dma_lock);
    // a run starts on a 256 KiB broker-chunk boundary. Each chunk has its own
    // bus base, so an object's sg entries must not span two chunks: aligning
    // the start makes dma_max_mapping_size()'s chunk-sized cap fall exactly on
    // the boundaries (virtio-gpu's shmem sg table merges by page adjacency and
    // would otherwise hand the device one 3 MiB segment whose tail is in a
    // different broker frame). The cost is at most 63 unused pages per object.
    //
    for (unsigned long i = 0; i + pages <= LX_ARENA_PAGES; i += LX_CHUNK_PAGES) {
        unsigned long j;
        for (j = 0; j < pages; j++)
            if (lx_arena_used[i + j])
                break;
        if (j < pages)
            continue;
        // all touched chunks must exist before anything is marked used.
        int ok = 1;
        for (unsigned long c = i / LX_CHUNK_PAGES;
             c <= (i + pages - 1) / LX_CHUNK_PAGES; c++)
            if (!lx_arena_chunk_ready(c)) { ok = 0; break; }
        if (!ok) {
            lx_funlock(&lx_dma_lock);
            return NULL;
        }
        for (j = 0; j < pages; j++) {
            lx_arena_used[i + j] = 1;
            lx_arena_order[i + j] = 0;
            memset(&lx_page_array[i + j], 0, sizeof(struct page));
        }
        set_page_count(&lx_page_array[i], 1);
        lx_funlock(&lx_dma_lock);
        return &lx_page_array[i];
    }
    lx_funlock(&lx_dma_lock);
    lx_log("[lx_dma] no contiguous page run for ");
    lx_log_u(pages);
    lx_log(" pages\n");
    return NULL;
}

static void lx_arena_free(struct page *pg)
{
    unsigned long i = (unsigned long)(pg - lx_page_array);
    if (i >= LX_ARENA_PAGES)
        return;   // not ours: never touch it
    lx_flock(&lx_dma_lock);
    unsigned long n = 1ul << lx_arena_order[i];
    for (unsigned long j = 0; j < n && i + j < LX_ARENA_PAGES; j++)
        lx_arena_used[i + j] = 0;
    lx_funlock(&lx_dma_lock);
    lx_bus_cache_flush();
}

void __free_pages(struct page *page, unsigned int order)
{
    (void)order;
    if (page && put_page_testzero(page))
        lx_arena_free(page);
}

void free_pages(unsigned long addr, unsigned int order)
{
    if (addr)
        __free_pages(virt_to_page((void *)addr), order);
}

// exact-size pages (mm/page_alloc.c)
// two callers, one implementation (below): sound/core/pcm.c's
// snd_pcm_new_stream() for the substream status/control pages, and
// virtio_ring's split queue for the vring it hands virt_to_phys of to the
// device. Keep the one body; a second copy is a duplicate-symbol build error.

// the page cache for skb packet heads. the arena's order-3 blocks have no
// compound_head in their tail pages, so only order-0 pages are fed to it.
#ifndef KLD_LX618   // network only; 6.18 encodes the page in one word
static struct page *lx_page_frag_refill(struct page_frag_cache *nc, gfp_t gfp_mask)
{
    struct page *page = alloc_pages_noprof(gfp_mask | __GFP_COMP, 0);

    nc->va = page ? page_address(page) : NULL;
    if (nc->va)
        nc->size = PAGE_SIZE;
    return page;
}

void *__page_frag_alloc_align(struct page_frag_cache *nc,
                              unsigned int fragsz, gfp_t gfp_mask,
                              unsigned int align_mask)
{
    unsigned int size = PAGE_SIZE;
    struct page *page;
    int offset;

    if (unlikely(!nc->va)) {
refill:
        page = lx_page_frag_refill(nc, gfp_mask);
        if (!page)
            return NULL;
        size = nc->size;
        page_ref_add(page, PAGE_FRAG_CACHE_MAX_SIZE);

        nc->pfmemalloc = page_is_pfmemalloc(page);
        nc->pagecnt_bias = PAGE_FRAG_CACHE_MAX_SIZE + 1;
        nc->offset = size;
    }

    offset = nc->offset - fragsz;
    if (unlikely(offset < 0)) {
        page = virt_to_page(nc->va);

        if (!page_ref_sub_and_test(page, nc->pagecnt_bias))
            goto refill;

        if (unlikely(nc->pfmemalloc)) {
            lx_arena_free(page);
            goto refill;
        }

        size = nc->size;
        set_page_count(page, PAGE_FRAG_CACHE_MAX_SIZE + 1);
        nc->pagecnt_bias = PAGE_FRAG_CACHE_MAX_SIZE + 1;
        offset = size - fragsz;
        if (unlikely(offset < 0))
            return NULL;
    }

    nc->pagecnt_bias--;
    offset &= align_mask;
    nc->offset = offset;

    return nc->va + offset;
}

#endif
void page_frag_free(void *addr)
{
    struct page *page = virt_to_head_page(addr);

    if (unlikely(put_page_testzero(page)))
        lx_arena_free(page);
}

// mm/page_alloc.c: drop a page cache's bias and free the page when it was the
// last reference.
void __page_frag_cache_drain(struct page *page, unsigned int count)
{
    if (page && page_ref_sub_and_test(page, count))
        lx_arena_free(page);
}

// refills packet fragments with order-0 pages for the same reason: the high-order
// path needs compound tail pages that the arena does not provide.
#ifndef KLD_REAL_SOCK
bool skb_page_frag_refill(unsigned int sz, struct page_frag *pfrag, gfp_t gfp)
{
    if (pfrag->page) {
        if (page_ref_count(pfrag->page) == 1) {
            pfrag->offset = 0;
            return true;
        }
        if (pfrag->offset + sz <= pfrag->size)
            return true;
        put_page(pfrag->page);
    }

    pfrag->offset = 0;
    pfrag->page = alloc_pages_noprof((gfp & ~__GFP_DIRECT_RECLAIM) |
                                     __GFP_COMP | __GFP_NOWARN | __GFP_NORETRY, 0);
    if (likely(pfrag->page)) {
        pfrag->size = PAGE_SIZE;
        return true;
    }
    return false;
}
#endif

unsigned long get_free_pages_noprof(gfp_t gfp_mask, unsigned int order)
{
    struct page *p = alloc_pages_noprof(gfp_mask, order);
    return p ? (unsigned long)page_address(p) : 0;
}

unsigned long get_zeroed_page_noprof(gfp_t gfp_mask)
{
    return get_free_pages_noprof(gfp_mask | __GFP_ZERO, 0);
}

// alloc_pages_exact for virtio rings, which pass the physical address to the device.
// the whole arena block is kept, so freeing exact works and tail pages stay reserved.
void *alloc_pages_exact_noprof(size_t size, gfp_t gfp_mask)
{
    unsigned int order = get_order(size);
    struct page *p;

    // upstream: __GFP_COMP/__GFP_HIGHMEM are not allowed for an exact alloc.
    gfp_mask &= ~(__GFP_COMP | __GFP_HIGHMEM);
    p = alloc_pages_noprof(gfp_mask, order);
    return p ? page_address(p) : NULL;
}

void free_pages_exact(void *virt, size_t size)
{
    (void)size;
    if (!virt)
        return;
    struct page *p = virt_to_page(virt);
    if (p && put_page_testzero(p))
        lx_arena_free(p);
}

// alloc_pages_bulk (mm/page_alloc.c). This is the bulk order-0 allocator that net/core/page_pool.c
// fills its alloc cache with. __page_pool_alloc_pages_slow calls alloc_pages_bulk_array_node, 64 pages
// at once. The arena only has a single-page free scan, so this is a per-page loop. It fills page_list
// or page_array from alloc_pages_noprof, stops at the first failure and returns how many pages landed.
unsigned long alloc_pages_bulk_noprof(gfp_t gfp, int preferred_nid,
                                      nodemask_t *nodemask, int nr_pages,
#ifndef KLD_LX618
                                      struct list_head *page_list,
#endif
                                      struct page **page_array)
{
#ifdef KLD_LX618
    struct list_head *page_list = NULL;   // the list form is gone in 6.18
#endif
    unsigned long allocated = 0;

    (void)preferred_nid; (void)nodemask;
    if (nr_pages <= 0 || (!page_list && !page_array))
        return 0;
    while (allocated < (unsigned long)nr_pages) {
        struct page *p;
        if (page_array && page_array[allocated])    // pre-populated slot
            { allocated++; continue; }
        p = alloc_pages_noprof(gfp, 0);
        if (!p)
            break;
        if (page_array)
            page_array[allocated] = p;
        else
            list_add_tail(&p->lru, page_list);
        allocated++;
    }
    return allocated;
}

// the physical address of a buffer is the bus address the broker mapped it at.
// with page_offset_base 0, __pa is the identity, which is wrong for a device buffer.
unsigned long lx_phys_bus(unsigned long va)
{
    unsigned long long ob;

    if (lx_va_in_arena(va)) {
        unsigned long chunk = (va - lx_arena_va) / LX_CHUNK_BYTES;
        if (lx_arena_chunk_bus[chunk])
            return (unsigned long)(lx_arena_chunk_bus[chunk] +
                                   ((va - lx_arena_va) % LX_CHUNK_BYTES));
        return va;
    }
    for (int i = 0; i < LX_MAX_COHERENT; i++) {
        if (lx_coh[i].va && va >= (unsigned long)lx_coh[i].va &&
            va < (unsigned long)lx_coh[i].va + lx_coh[i].pages * PAGE_SIZE)
            return (unsigned long)(lx_coh[i].bus +
                                   (va - (unsigned long)lx_coh[i].va));
    }
    if (lx_pgobj_active() && !lx_pgobj_bus(va, 1, &ob))
        return (unsigned long)ob;
    return va;
}

// put_page() on the last reference ends up here.
void __folio_put(struct folio *folio)
{
    lx_arena_free(&folio->page);
}

// the physically contiguous bus run of va within the arena/pgobj/coherent maps.
extern int lx_pgobj_run_at(unsigned long va, unsigned long max_pages, unsigned long *out_pages,
                           unsigned long long *out_bus);
int lx_dma_run_at(void *va, unsigned long max_pages, unsigned long *out_pages,
                  unsigned long long *out_bus)
{
    unsigned long a = (unsigned long)va;
    if (!max_pages)
        return -1;
    if (lx_arena_va && a >= lx_arena_va && a < lx_arena_va + LX_ARENA_BYTES) {
        unsigned long off = a - lx_arena_va;
        unsigned long chunk = off / LX_CHUNK_BYTES;
        if (!lx_arena_chunk_bus[chunk])
            return -1;
        unsigned long left = (LX_CHUNK_BYTES - off % LX_CHUNK_BYTES) / PAGE_SIZE;
        *out_pages = left < max_pages ? left : max_pages;
        *out_bus = (unsigned long long)lx_arena_bus(a);
        return 0;
    }
    for (int i = 0; i < LX_MAX_COHERENT; i++) {
        unsigned long b = (unsigned long)lx_coh[i].va;
        if (!b)
            continue;
        unsigned long end = b + lx_coh[i].pages * PAGE_SIZE;
        if (a < b || a >= end)
            continue;
        unsigned long left = (end - a) / PAGE_SIZE;
        *out_pages = left < max_pages ? left : max_pages;
        *out_bus = (unsigned long long)lx_coh[i].bus + (a - b);
        return 0;
    }
    return lx_pgobj_run_at(a, max_pages, out_pages, out_bus);
}

// 3. bounce pool
#define LX_BOUNCE_SLOT     2048u
#define LX_SLOTS_PER_CHUNK (LX_CHUNK_BYTES / LX_BOUNCE_SLOT)
#define LX_BOUNCE_CHUNKS   64u   /* up to 16 MiB in flight, taken as needed; 8 MiB ran out on the laptop */

struct lx_bounce_rec {
    void *orig;
    unsigned int size;
    unsigned short nslots;
    unsigned char dir;
    unsigned char used;
};

static struct {
    unsigned char *va;
    dma_addr_t bus;
    struct lx_bounce_rec rec[LX_SLOTS_PER_CHUNK];
    unsigned char slot_used[LX_SLOTS_PER_CHUNK];
} lx_bounce[LX_BOUNCE_CHUNKS];

unsigned long lx_bounce_maps;   // statistics

static unsigned int lx_bounce_inuse, lx_bounce_peak;
static unsigned long lx_bounce_failed;

static int lx_bounce_chunk_ready(unsigned int c, unsigned int bits)
{
    if (lx_bounce[c].va)
        return 1;
    void *va = lx_os_reserve(LX_CHUNK_BYTES);
    if (!va)
        return 0;
    if (lx_nic_model_active()) {
        lx_bounce[c].bus = (dma_addr_t)(unsigned long)va;
        lx_bounce[c].va = va;
        return 1;
    }
    long bus = lx_chunk_alloc(va, bits);
    if (bus < 0) {
        lx_os_unreserve(va, LX_CHUNK_BYTES);
        return 0;
    }
    lx_bounce[c].bus = (dma_addr_t)bus;
    lx_bounce[c].va = va;
    return 1;
}

static dma_addr_t lx_bounce_map(struct device *dev, void *orig, size_t size, enum dma_data_direction dir)
{
    unsigned int need = (unsigned int)((size + LX_BOUNCE_SLOT - 1) / LX_BOUNCE_SLOT);
    if (!need || need > LX_SLOTS_PER_CHUNK)
        return DMA_MAPPING_ERROR;
    // a new chunk must suit this device too
    unsigned int bits = lx_mask_bits(lx_dev_mask(dev));
    if (bits > lx_pool_ask())
        bits = lx_pool_ask();
    lx_flock(&lx_dma_lock);
    for (unsigned int c = 0; c < LX_BOUNCE_CHUNKS; c++) {
        if (!lx_bounce_chunk_ready(c, bits))
            break;
        if (!lx_dma_reach(dev, lx_bounce[c].bus, LX_CHUNK_BYTES))
            continue;
        for (unsigned int s = 0; s + need <= LX_SLOTS_PER_CHUNK; s++) {
            unsigned int k;
            for (k = 0; k < need; k++)
                if (lx_bounce[c].slot_used[s + k])
                    break;
            if (k < need) {
                s += k;
                continue;
            }
            for (k = 0; k < need; k++)
                lx_bounce[c].slot_used[s + k] = 1;
            struct lx_bounce_rec *r = &lx_bounce[c].rec[s];
            r->orig = orig;
            r->size = (unsigned int)size;
            r->nslots = (unsigned short)need;
            r->dir = (unsigned char)dir;
            r->used = 1;
            lx_bounce_maps++;
            lx_bounce_inuse += need;
            if (lx_bounce_inuse > lx_bounce_peak)
                lx_bounce_peak = lx_bounce_inuse;
            unsigned char *slot = lx_bounce[c].va + s * LX_BOUNCE_SLOT;
            lx_funlock(&lx_dma_lock);
            if (dir == DMA_TO_DEVICE || dir == DMA_BIDIRECTIONAL)
                memcpy(slot, orig, size);
            return lx_bounce[c].bus + s * LX_BOUNCE_SLOT;
        }
    }
    // who holds the slots, for the first failure and every 256th.
    unsigned long failed = lx_bounce_failed;
    unsigned long to_dev = 0, from_dev = 0, bytes = 0;
    int say = (failed++ % 256) == 0;
    lx_bounce_failed = failed;
    if (say) {
        for (unsigned int c = 0; c < LX_BOUNCE_CHUNKS && lx_bounce[c].va; c++)
            for (unsigned int s = 0; s < LX_SLOTS_PER_CHUNK; s++)
                if (lx_bounce[c].rec[s].used) {
                    if (lx_bounce[c].rec[s].dir == DMA_FROM_DEVICE) from_dev++;
                    else to_dev++;
                    bytes += lx_bounce[c].rec[s].size;
                }
    }
    lx_funlock(&lx_dma_lock);
    if (say) {
        if (failed == 1) lx_log("[full] dma bounce pool, limit 64 chunks\n");
        lx_log("[lx_dma] bounce full: failed=");
        lx_log_u(failed);
        lx_log(" size=");
        lx_log_u((unsigned long)size);
        lx_log(" held to_device=");
        lx_log_u(to_dev);
        lx_log(" from_device=");
        lx_log_u(from_dev);
        lx_log(" kb=");
        lx_log_u(bytes >> 10);
        lx_log("\n");
    }
    return DMA_MAPPING_ERROR;
}

// one line with the state of the buffers, when something was refused since the last one or
// all is set. the wi-fi service calls it.
void lx_dma_report(int all)
{
    static unsigned long told_failed, told_refused;
    if (!all && told_failed == lx_bounce_failed && told_refused == lx_chunk_refused)
        return;
    unsigned int have = 0, high = 0, pages = 0;
    for (unsigned int c = 0; c < LX_BOUNCE_CHUNKS && lx_bounce[c].va; c++) {
        have++;
        if ((u64)lx_bounce[c].bus >> 32) high++;
    }
    for (unsigned long c = 0; c < LX_ARENA_CHUNKS; c++)
        if (lx_arena_chunk_bus[c]) pages++;
    lx_log("[lx_dma] buffers: address bits="); lx_log_u(lx_pool_ask());
    lx_log(" pool chunks="); lx_log_u(have);
    lx_log(" above 4 gb="); lx_log_u(high);
    lx_log(" slots used="); lx_log_u(lx_bounce_inuse);
    lx_log(" peak="); lx_log_u(lx_bounce_peak);
    lx_log(" page chunks="); lx_log_u(pages);
    lx_log(" chunks refused="); lx_log_u(lx_chunk_refused);
    lx_log(" (+"); lx_log_u(lx_chunk_refused - told_refused);
    lx_log(") frames without a buffer="); lx_log_u(lx_bounce_failed);
    lx_log(" (+"); lx_log_u(lx_bounce_failed - told_failed);
    lx_log(")\n");
    told_failed = lx_bounce_failed;
    told_refused = lx_chunk_refused;
}

// find the record + slot for a bounce bus address; NULL if not a bounce.
static struct lx_bounce_rec *lx_bounce_find(dma_addr_t addr, unsigned char **slot_va,
                                            unsigned int *chunk, unsigned int *slot)
{
    for (unsigned int c = 0; c < LX_BOUNCE_CHUNKS && lx_bounce[c].va; c++) {
        if (addr < lx_bounce[c].bus || addr >= lx_bounce[c].bus + LX_CHUNK_BYTES)
            continue;
        unsigned int s = (unsigned int)((addr - lx_bounce[c].bus) / LX_BOUNCE_SLOT);
        if (!lx_bounce[c].rec[s].used)
            return NULL;
        *slot_va = lx_bounce[c].va + s * LX_BOUNCE_SLOT;
        *chunk = c;
        *slot = s;
        return &lx_bounce[c].rec[s];
    }
    return NULL;
}

// streaming api
// test-only negative iommu test (kurono.kld.iommutest=1): one dma-from-device
// mapping is replaced by the kernel canary address, so the NIC's rx descriptor
// points at kernel memory. with translation on the write must fault and the
// canary stay intact; with kurono.kld.iommu=0 it must be overwritten.
static unsigned long long lx_test_canary;
static int lx_test_armed;
static int lx_test_done;

void lx_dma_iommu_test_arm(void)
{
    long p = lx_broker_test_canary();
    if (p <= 0) {
        lx_log("[lx_dma] iommutest: canary refused\n");
        return;
    }
    lx_test_canary = (unsigned long long)p;
    lx_test_armed = 1;
    lx_log("[lx_dma] iommutest armed\n");
}

extern int lx_pgobj_active(void);   // lx_pgobj.c
extern int lx_pgobj_bus(unsigned long va, unsigned long size, unsigned long long *bus);

dma_addr_t dma_map_page_attrs(struct device *dev, struct page *page, size_t offset,
                              size_t size, enum dma_data_direction dir, unsigned long attrs)
{
    (void)attrs;
    if (lx_nic_model_active())
        return (dma_addr_t)(unsigned long)((unsigned long)page_address(page) + offset);
    if (lx_test_armed && !lx_test_done && dir == DMA_FROM_DEVICE && size >= 1024) {
        lx_test_done = 1;
        lx_log("[lx_dma] iommutest: one rx buffer points at the canary\n");
        return (dma_addr_t)lx_test_canary;
    }
    // the same arithmetic as the inline page_address(): exact inverse of the
    // virt_to_page() the caller used, whether or not it is an arena page.
    unsigned long va = (unsigned long)page_address(page) + offset;
    if (lx_pgobj_active()) {     // object frames: the device address comes from the kernel's frame list
        unsigned long long ob;
        if (!lx_pgobj_bus(va, size, &ob))
            return (dma_addr_t)ob;
    }
    if (lx_va_in_arena(va) && lx_va_in_arena(va + size - 1) &&
        (va - lx_arena_va) / LX_CHUNK_BYTES == (va + size - 1 - lx_arena_va) / LX_CHUNK_BYTES) {
#ifdef KLD_SGDBG
        lx_log("[sgdbg] page arena va=");
        lx_log_hex((unsigned long long)va);
        lx_log(" size=");
        lx_log_u((unsigned long)size);
        lx_log("\n");
#endif
        // a page that lies too high for this card goes through the pool, like on linux
        if (lx_dma_reach(dev, lx_arena_bus(va), size))
            return lx_arena_bus(va);
    }
#ifdef KLD_SGDBG
    {
        dma_addr_t b = lx_bounce_map(dev, (void *)va, size, dir);
        lx_log("[sgdbg] bounce va=");
        lx_log_hex((unsigned long long)va);
        lx_log(" size=");
        lx_log_u((unsigned long)size);
        lx_log(" bus=");
        lx_log_hex((unsigned long long)(unsigned long)b);
        lx_log("\n");
        return b;
    }
#else
    return lx_bounce_map(dev, (void *)va, size, dir);
#endif
}

void dma_unmap_page_attrs(struct device *dev, dma_addr_t addr, size_t size,
                          enum dma_data_direction dir, unsigned long attrs)
{
    (void)dev; (void)attrs;
    unsigned char *slot;
    unsigned int c, s;
    struct lx_bounce_rec *r = lx_bounce_find(addr, &slot, &c, &s);
    if (!r)
        return;   // arena page: nothing to undo
    if ((dir == DMA_FROM_DEVICE || dir == DMA_BIDIRECTIONAL) && r->orig)
        memcpy(r->orig, slot, size < r->size ? size : r->size);
    lx_flock(&lx_dma_lock);
    for (unsigned int k = 0; k < r->nslots; k++)
        lx_bounce[c].slot_used[s + k] = 0;
    lx_bounce_inuse -= r->nslots;
    r->used = 0;
    lx_funlock(&lx_dma_lock);
}

void __dma_sync_single_for_cpu(struct device *dev, dma_addr_t addr, size_t size,
                               enum dma_data_direction dir)
{
    (void)dev;
    unsigned char *slot;
    unsigned int c, s;
    struct lx_bounce_rec *r = lx_bounce_find(addr, &slot, &c, &s);
    if (r && (dir == DMA_FROM_DEVICE || dir == DMA_BIDIRECTIONAL))
        memcpy(r->orig, slot, size < r->size ? size : r->size);
}

void __dma_sync_single_for_device(struct device *dev, dma_addr_t addr, size_t size,
                                  enum dma_data_direction dir)
{
    (void)dev;
    unsigned char *slot;
    unsigned int c, s;
    struct lx_bounce_rec *r = lx_bounce_find(addr, &slot, &c, &s);
    if (r && (dir == DMA_TO_DEVICE || dir == DMA_BIDIRECTIONAL))
        memcpy(slot, r->orig, size < r->size ? size : r->size);
}

// kernel/dma/mapping.c: the scatterlist forms, one per-entry walk of the single
// version. virtio-gpu calls dma_sync_sgtable_for_device() on a shmem object's
// sg table right before TRANSFER_TO_HOST, and that inline reaches these two
// whenever dma_dev_need_sync() is true. The generated stub aborted the whole
// container (rc=42) the moment the display client flushed its first frame, so
// the drawing path could never run. Entries that came from the page arena (all
// of virtio-gpu's shmem backing) are DMA-coherent and lx_bounce_find() answers
// NULL for them, so this is a no-op for them exactly as on a real x86 device;
// only a bounce-mapped segment copies.
void __dma_sync_sg_for_cpu(struct device *dev, struct scatterlist *sg,
                           int nelems, enum dma_data_direction dir)
{
    struct scatterlist *s;
    int i;
    for_each_sg(sg, s, nelems, i)
        __dma_sync_single_for_cpu(dev, s->dma_address, sg_dma_len(s), dir);
}

void __dma_sync_sg_for_device(struct device *dev, struct scatterlist *sg,
                              int nelems, enum dma_data_direction dir)
{
    struct scatterlist *s;
    int i;
    for_each_sg(sg, s, nelems, i)
        __dma_sync_single_for_device(dev, s->dma_address, sg_dma_len(s), dir);
}

// lib/scatterlist.c: the sg list primitives. A scatterlist is an array of struct scatterlist, chained
// when it is longer than SG_MAX_SINGLE_ALLOC. Every body below is the upstream one (lib/scatterlist.c,
// 6.12.99), with the same arithmetic and the same early returns. They live in the shared DMA layer,
// because every family that maps a buffer through an sg list needs them.
#ifndef KLD_LX618
__attribute__((weak)) struct scatterlist *sg_next(struct scatterlist *sg)
{
    if (sg_is_last(sg))
        return NULL;
    sg++;
    if (unlikely(sg_is_chain(sg)))
        sg = sg_chain_ptr(sg);
    return sg;
}
#endif

// lib/scatterlist.c: the entries chained into the array, following SG_CHAIN.
__attribute__((weak)) int sg_nents(struct scatterlist *sg)
{
    int nents;

    for (nents = 0; sg; sg = sg_next(sg))
        nents++;
    return nents;
}

// lib/scatterlist.c: entries needed to hold len bytes; ecdh (LE secure
// connections) asks for it and the buffers are ordinary sg entries.
__attribute__((weak)) int sg_nents_for_len(struct scatterlist *sg, u64 len)
{
    int nents;
    u64 total;

    if (!len)
        return 0;
    for (nents = 0, total = 0; sg; sg = sg_next(sg)) {
        nents++;
        total += sg->length;
        if (total >= len)
            return nents;
    }
    return -EINVAL;
}

// sg_init_marker() (inline) ends the list. With nents == 0 there are no entries to
// mark. The zero-length case cannot be reached from a driver, since every caller has
// at least one entry. sg_init_marker() would write before the array in that case, so
// only the memset runs.
__attribute__((weak)) void sg_init_table(struct scatterlist *sgl,
                                         unsigned int nents)
{
    memset(sgl, 0, sizeof(*sgl) * nents);
    if (nents)
        sg_init_marker(sgl, nents);
}

__attribute__((weak)) void sg_init_one(struct scatterlist *sg, const void *buf,
                                       unsigned int buflen)
{
    sg_init_table(sg, 1);
    sg_set_buf(sg, buf, buflen);
}

// lib/scatterlist.c: free a table built by __sg_alloc_table()/sg_alloc_table().
// The two allocation helpers reproduce sg_kmalloc()/sg_kfree() with the
// container's ordinary page/array allocator: the SG_MAX_SINGLE_ALLOC case is
// one page (that is what upstream does, so the chained pointer stays
// page-aligned), everything else an array.
__attribute__((weak)) void __sg_free_table(struct sg_table *table,
                                           unsigned int max_ents,
                                           unsigned int nents_first_chunk,
                                           sg_free_fn *free_fn,
                                           unsigned int num_ents)
{
    struct scatterlist *sgl, *next;
    unsigned int curr_max_ents = nents_first_chunk ?: max_ents;

    if (unlikely(!table->sgl))
        return;

    sgl = table->sgl;
    while (num_ents) {
        unsigned int alloc_size = num_ents;
        unsigned int sg_size;

        if (alloc_size > curr_max_ents) {
            next = sg_chain_ptr(&sgl[curr_max_ents - 1]);
            alloc_size = curr_max_ents;
            sg_size = alloc_size - 1;
        } else {
            sg_size = alloc_size;
            next = NULL;
        }

        num_ents -= sg_size;
        if (nents_first_chunk)
            nents_first_chunk = 0;
        else
            free_fn(sgl, alloc_size);
        sgl = next;
        curr_max_ents = max_ents;
    }

    table->sgl = NULL;
}

static struct scatterlist *lx_sg_kmalloc(unsigned int nents, gfp_t gfp_mask)
{
    if (nents == SG_MAX_SINGLE_ALLOC)
        return (struct scatterlist *)__get_free_page(gfp_mask);
    return kmalloc_array(nents, sizeof(struct scatterlist), gfp_mask);
}

static void lx_sg_kfree(struct scatterlist *sg, unsigned int nents)
{
    if (nents == SG_MAX_SINGLE_ALLOC)
        free_page((unsigned long)sg);
    else
        kfree(sg);
}

__attribute__((weak)) void sg_free_table(struct sg_table *table)
{
    __sg_free_table(table, SG_MAX_SINGLE_ALLOC, 0, lx_sg_kfree,
                    table->orig_nents);
}

// lib/scatterlist.c: allocate and initialize an sg table. Same chunking as
// upstream (SG_MAX_SINGLE_ALLOC entries per allocation, every chunk's last
// entry links the next), and the same cleanup on a failed allocation.
__attribute__((weak)) int __sg_alloc_table(struct sg_table *table,
                                           unsigned int nents,
                                           unsigned int max_ents,
                                           struct scatterlist *first_chunk,
                                           unsigned int nents_first_chunk,
                                           gfp_t gfp_mask,
                                           sg_alloc_fn *alloc_fn)
{
    struct scatterlist *sg, *prv;
    unsigned int left;
    unsigned int curr_max_ents = nents_first_chunk ?: max_ents;
    unsigned int prv_max_ents;

    memset(table, 0, sizeof(*table));

    if (nents == 0)
        return -EINVAL;

    left = nents;
    prv = NULL;
    do {
        unsigned int sg_size, alloc_size = left;

        if (alloc_size > curr_max_ents) {
            alloc_size = curr_max_ents;
            sg_size = alloc_size - 1;
        } else
            sg_size = alloc_size;

        left -= sg_size;

        if (first_chunk) {
            sg = first_chunk;
            first_chunk = NULL;
        } else {
            sg = alloc_fn(alloc_size, gfp_mask);
        }
        if (unlikely(!sg)) {
            /* the last entry of the previous chunk is the chain pointer */
            if (prv)
                table->nents = ++table->orig_nents;
            return -ENOMEM;
        }

        sg_init_table(sg, alloc_size);
        table->nents = table->orig_nents += sg_size;

        if (prv)
            sg_chain(prv, prv_max_ents, sg);
        else
            table->sgl = sg;

        if (!left)
            sg_mark_end(&sg[sg_size - 1]);

        prv = sg;
        prv_max_ents = curr_max_ents;
        curr_max_ents = max_ents;
    } while (left);

    return 0;
}

__attribute__((weak)) int sg_alloc_table(struct sg_table *table,
                                         unsigned int nents, gfp_t gfp_mask)
{
    int ret;

    ret = __sg_alloc_table(table, nents, SG_MAX_SINGLE_ALLOC, NULL, 0,
                           gfp_mask, lx_sg_kmalloc);
    if (unlikely(ret))
        sg_free_table(table);
    return ret;
}

// lib/scatterlist.c: an sg table over an array of pages. Contiguous pages are
// squashed into one entry up to max_segment, exactly as upstream.
// (sg_alloc_table_from_pages() is the header's static-inline wrapper.)
__attribute__((weak)) int
sg_alloc_table_from_pages_segment(struct sg_table *sgt, struct page **pages,
                                  unsigned int n_pages, unsigned int offset,
                                  unsigned long size, unsigned int max_segment,
                                  gfp_t gfp_mask)
{
    unsigned int i, cur_page, nents = 0;
    unsigned long chunk, seg_len;
    struct scatterlist *s;

    if (!n_pages)
        return -EINVAL;

    /* one entry per contiguous run of pages, each at most max_segment long */
    max_segment = ALIGN_DOWN(max_segment, PAGE_SIZE);
    if (!max_segment)
        max_segment = PAGE_SIZE;

    nents = 1;
    for (i = 1, seg_len = 0; i < n_pages; i++) {
        seg_len += PAGE_SIZE;
        if (seg_len >= max_segment ||
            page_to_pfn(pages[i]) != page_to_pfn(pages[i - 1]) + 1) {
            nents++;
            seg_len = 0;
        }
    }

    if (sg_alloc_table(sgt, nents, gfp_mask))
        return -ENOMEM;

    cur_page = 0;
    for (i = 0, s = sgt->sgl; i < nents; i++, s = sg_next(s)) {
        unsigned int j;

        for (j = cur_page + 1, seg_len = 0; j < n_pages; j++) {
            seg_len += PAGE_SIZE;
            if (seg_len >= max_segment ||
                page_to_pfn(pages[j]) != page_to_pfn(pages[j - 1]) + 1)
                break;
        }
        chunk = ((j - cur_page) << PAGE_SHIFT) - offset;
        sg_set_page(s, pages[cur_page], min_t(unsigned long, size, chunk),
                    offset);
        size -= chunk;
        offset = 0;
        cur_page = j;
    }

    return 0;
}

// lib/scatterlist.c: iterate one page at a time over an sg list. The miter is
// the mapping walker (sg_miter_*) and sg_copy_buffer's loop; kmap() is
// page_address() with CONFIG_HIGHMEM off, so the "mapping" is the direct map.
__attribute__((weak)) void __sg_page_iter_start(struct sg_page_iter *piter,
                                               struct scatterlist *sglist,
                                               unsigned int nents,
                                               unsigned long pgoffset)
{
    piter->__pg_advance = 0;
    piter->__nents = nents;
    piter->sg = sglist;
    piter->sg_pgoffset = pgoffset;
}

static int lx_sg_page_count(struct scatterlist *sg)
{
    return PAGE_ALIGN(sg->offset + sg->length) >> PAGE_SHIFT;
}

static int lx_sg_dma_page_count(struct scatterlist *sg)
{
    return PAGE_ALIGN(sg->offset + sg_dma_len(sg)) >> PAGE_SHIFT;
}

__attribute__((weak)) bool __sg_page_iter_next(struct sg_page_iter *piter)
{
    if (!piter->__nents || !piter->sg)
        return false;

    piter->sg_pgoffset += piter->__pg_advance;
    piter->__pg_advance = 1;

    while (piter->sg_pgoffset >= (unsigned int)lx_sg_page_count(piter->sg)) {
        piter->sg_pgoffset -= lx_sg_page_count(piter->sg);
        piter->sg = sg_next(piter->sg);
        if (!--piter->__nents || !piter->sg)
            return false;
    }

    return true;
}

__attribute__((weak)) bool __sg_page_iter_dma_next(struct sg_dma_page_iter *dma_iter)
{
    struct sg_page_iter *piter = &dma_iter->base;

    if (!piter->__nents || !piter->sg)
        return false;

    piter->sg_pgoffset += piter->__pg_advance;
    piter->__pg_advance = 1;

    while (piter->sg_pgoffset >= (unsigned int)lx_sg_dma_page_count(piter->sg)) {
        piter->sg_pgoffset -= lx_sg_dma_page_count(piter->sg);
        piter->sg = sg_next(piter->sg);
        if (!--piter->__nents || !piter->sg)
            return false;
    }

    return true;
}

__attribute__((weak)) void sg_miter_start(struct sg_mapping_iter *miter,
                                          struct scatterlist *sgl,
                                          unsigned int nents,
                                          unsigned int flags)
{
    memset(miter, 0, sizeof(struct sg_mapping_iter));

    __sg_page_iter_start(&miter->piter, sgl, nents, 0);
    miter->__flags = flags;
}

static bool lx_sg_miter_get_next_page(struct sg_mapping_iter *miter)
{
    if (!miter->__remaining) {
        struct scatterlist *sg;

        if (!__sg_page_iter_next(&miter->piter))
            return false;

        sg = miter->piter.sg;

        miter->__offset = miter->piter.sg_pgoffset ? 0 : sg->offset;
        miter->piter.sg_pgoffset += miter->__offset >> PAGE_SHIFT;
        miter->__offset &= PAGE_SIZE - 1;
        miter->__remaining = sg->offset + sg->length -
                             (miter->piter.sg_pgoffset << PAGE_SHIFT) -
                             miter->__offset;
        miter->__remaining = min_t(unsigned long, miter->__remaining,
                                    PAGE_SIZE - miter->__offset);
    }

    return true;
}

__attribute__((weak)) bool sg_miter_skip(struct sg_mapping_iter *miter,
                                         off_t offset)
{
    sg_miter_stop(miter);

    while (offset) {
        off_t consumed;

        if (!lx_sg_miter_get_next_page(miter))
            return false;

        consumed = min_t(off_t, offset, miter->__remaining);
        miter->__offset += consumed;
        miter->__remaining -= consumed;
        offset -= consumed;
    }

    return true;
}

__attribute__((weak)) bool sg_miter_next(struct sg_mapping_iter *miter)
{
    sg_miter_stop(miter);

    if (!lx_sg_miter_get_next_page(miter))
        return false;

    miter->page = sg_page_iter_page(&miter->piter);
    miter->consumed = miter->length = miter->__remaining;
    /* CONFIG_HIGHMEM=n: kmap()/kmap_atomic() are page_address() */
    miter->addr = page_address(miter->page) + miter->__offset;

    return true;
}

__attribute__((weak)) void sg_miter_stop(struct sg_mapping_iter *miter)
{
    if (miter->addr) {
        miter->__offset += miter->consumed;
        miter->__remaining -= miter->consumed;

        /* CONFIG_HIGHMEM=n: kunmap()/kunmap_atomic() are no-ops */
        miter->page = NULL;
        miter->addr = NULL;
        miter->length = 0;
        miter->consumed = 0;
    }
}

// lib/scatterlist.c: the bounce-copy helpers. xhci-ring.c and xhci.c copy a
// URB's data through these, so a usb transfer of an sg-listed buffer works.
__attribute__((weak)) size_t sg_copy_buffer(struct scatterlist *sgl,
                                             unsigned int nents, void *buf,
                                             size_t buflen, off_t skip,
                                             bool to_buffer)
{
    unsigned int offset = 0;
    struct sg_mapping_iter miter;

    sg_miter_start(&miter, sgl, nents, 0);

    if (!sg_miter_skip(&miter, skip))
        return 0;

    while ((offset < buflen) && sg_miter_next(&miter)) {
        unsigned int len;

        len = min(miter.length, buflen - offset);

        if (to_buffer)
            memcpy(buf + offset, miter.addr, len);
        else
            memcpy(miter.addr, buf + offset, len);

        offset += len;
    }

    sg_miter_stop(&miter);

    return offset;
}

__attribute__((weak)) size_t sg_copy_from_buffer(struct scatterlist *sgl,
                                                 unsigned int nents,
                                                 const void *buf, size_t buflen)
{
    return sg_copy_buffer(sgl, nents, (void *)buf, buflen, 0, false);
}

__attribute__((weak)) size_t sg_copy_to_buffer(struct scatterlist *sgl,
                                               unsigned int nents, void *buf,
                                               size_t buflen)
{
    return sg_copy_buffer(sgl, nents, buf, buflen, 0, true);
}

__attribute__((weak)) size_t sg_pcopy_from_buffer(struct scatterlist *sgl,
                                                  unsigned int nents,
                                                  const void *buf,
                                                  size_t buflen, off_t skip)
{
    return sg_copy_buffer(sgl, nents, (void *)buf, buflen, skip, false);
}

__attribute__((weak)) size_t sg_pcopy_to_buffer(struct scatterlist *sgl,
                                                unsigned int nents, void *buf,
                                                size_t buflen, off_t skip)
{
    return sg_copy_buffer(sgl, nents, buf, buflen, skip, true);
}

unsigned int dma_map_sg_attrs(struct device *dev, struct scatterlist *sg, int nents,
                              enum dma_data_direction dir, unsigned long attrs)
{
    struct scatterlist *s;
    int i;
#ifdef KLD_SGDBG
    lx_log("[sgdbg] map nents=");
    lx_log_u((unsigned long)nents);
    lx_log(":");
#endif
    for_each_sg(sg, s, nents, i) {
        s->dma_address = dma_map_page_attrs(dev, sg_page(s), s->offset, s->length, dir, attrs);
        if (s->dma_address == DMA_MAPPING_ERROR) {
            // as upstream: what was mapped is unmapped, or its bounce slots
            // stay taken for good.
            struct scatterlist *u;
            int j;
            for_each_sg(sg, u, i, j)
                dma_unmap_page_attrs(dev, u->dma_address, sg_dma_len(u), dir, attrs);
            return 0;
        }
        sg_dma_len(s) = s->length;
#ifdef KLD_SGDBG
        lx_log(" [");
        lx_log_u((unsigned long)s->length);
        lx_log("@");
        lx_log_hex((unsigned long long)(unsigned long)s->dma_address);
        lx_log("]");
#endif
    }
#ifdef KLD_SGDBG
    lx_log("\n");
#endif
    return (unsigned int)nents;
}

void dma_unmap_sg_attrs(struct device *dev, struct scatterlist *sg, int nents,
                        enum dma_data_direction dir, unsigned long attrs)
{
    struct scatterlist *s;
    int i;
    for_each_sg(sg, s, nents, i)
        dma_unmap_page_attrs(dev, s->dma_address, sg_dma_len(s), dir, attrs);
}

// kernel/dma/mapping.c's dma_map_sgtable() is the sg_table form drivers call
// (iwlwifi's rx/tx, drm). upstream maps sgt->orig_nents and stores the mapped
// count back in sgt->nents; here phys == bus and every entry maps, so the
// count is unchanged. this was drm-only in lx_drm_misc.c; it belongs in the
// shared DMA bottom layer.
int dma_map_sgtable(struct device *dev, struct sg_table *sgt,
                    enum dma_data_direction dir, unsigned long attrs)
{
    unsigned int nents;

    if (!sgt || !sgt->sgl)
        return -EINVAL;
    nents = dma_map_sg_attrs(dev, sgt->sgl, sgt->orig_nents, dir, attrs);
    if (!nents)
        return -ENOMEM;
    sgt->nents = nents;    return 0;
}

// kernel/dma/mapping.c: the largest single mapping the DMA layer accepts. The arena and the bounce
// pool are both based on 256 KiB broker chunks, so that is the real per-segment bound. See the comment
// in the body. virtio_max_dma_size() also reads it, only when ACCESS_PLATFORM is negotiated, to bound
// the per-segment size of a virtio request. The device's seg_max still bounds the number of segments.
size_t dma_max_mapping_size(struct device *dev)
{
    (void)dev;
    // it is not SIZE_MAX. The page arena's bus addresses are contiguous only inside one 256 KiB broker
    // chunk, and so is a bounce mapping. A segment larger than a chunk cannot be mapped as one device
    // range. drm_prime_pages_to_sg passes this bound as max_segment. With a page run aligned to a
    // chunk, every split lands on a chunk boundary and each segment maps directly.
    return LX_CHUNK_BYTES;
}


// CONFIG_NUMA=1 in the pinned config: the inline alloc_pages_node() path calls
// this 4-argument entry. the container has one node, so the node hint and mask
// are irrelevant.
struct page *__alloc_pages_noprof(gfp_t gfp, unsigned int order,
                                  int preferred_nid, nodemask_t *nodemask)
{
    (void)preferred_nid; (void)nodemask;
    return alloc_pages_noprof(gfp, order);
}

// kernel/dma/mapping.c: the managed coherent allocation
// devres wrapper around dma_alloc_attrs(); upstream body and struct. The free
// runs from devres_release_all(), which is the real drivers/base/devres.c every
// container links.
struct dma_devres {
    size_t      size;
    void        *vaddr;
    dma_addr_t  dma_handle;
    unsigned long attrs;
};

static void dmam_release(struct device *dev, void *res)
{
    struct dma_devres *this = res;

    dma_free_attrs(dev, this->size, this->vaddr, this->dma_handle, this->attrs);
}

void *dmam_alloc_attrs(struct device *dev, size_t size, dma_addr_t *dma_handle,
                       gfp_t gfp, unsigned long attrs)
{
    struct dma_devres *dr;
    void *v;

    dr = devres_alloc(dmam_release, sizeof(*dr), gfp);
    if (!dr)
        return NULL;

    v = dma_alloc_attrs(dev, size, dma_handle, gfp, attrs);
    if (!v) {
        devres_free(dr);
        return NULL;
    }

    dr->vaddr = v;
    dr->dma_handle = *dma_handle;
    dr->size = size;
    dr->attrs = attrs;

    devres_add(dev, dr);

    return v;
}

// end of file.

// kernel/dma/mapping.c noncontiguous allocators: uvcvideo allocates its URB
// buffers this way. one coherent broker allocation serves, exposed as a
// one-entry sg table whose dma_address is the bus address.
struct lx_nc_buf {
    struct sg_table sgt;
    struct scatterlist sgl;
    void *va;
    size_t size;
    dma_addr_t bus;
};

struct sg_table *dma_alloc_noncontiguous(struct device *dev, size_t size,
        enum dma_data_direction dir, gfp_t gfp, unsigned long attrs)
{
    struct lx_nc_buf *w = kmalloc(sizeof(*w), gfp);
    dma_addr_t bus = 0;
    void *va;
    (void)dir;
    if (!w)
        return NULL;
    va = dma_alloc_attrs(dev, size, &bus, gfp, attrs);
    if (!va) {
        kfree(w);
        return NULL;
    }
    memset(w, 0, sizeof(*w));
    w->va = va;
    w->size = size;
    w->bus = bus;
    sg_init_table(&w->sgl, 1);
    w->sgl.length = (unsigned int)size;
    w->sgl.dma_address = bus;
    sg_dma_len(&w->sgl) = (unsigned int)size;
    w->sgt.sgl = &w->sgl;
    w->sgt.nents = 1;
    w->sgt.orig_nents = 1;
    return &w->sgt;
}

void dma_free_noncontiguous(struct device *dev, size_t size,
        struct sg_table *sgt, enum dma_data_direction dir)
{
    struct lx_nc_buf *w = (struct lx_nc_buf *)sgt;
    (void)dir;
    if (!w)
        return;
    dma_free_attrs(dev, w->size ? w->size : size, w->va, w->bus, 0);
    kfree(w);
}

void *dma_vmap_noncontiguous(struct device *dev, size_t size, struct sg_table *sgt)
{
    struct lx_nc_buf *w = (struct lx_nc_buf *)sgt;
    (void)dev; (void)size;
    return w ? w->va : NULL;
}

void dma_vunmap_noncontiguous(struct device *dev, void *vaddr)
{
    (void)dev; (void)vaddr;
}
