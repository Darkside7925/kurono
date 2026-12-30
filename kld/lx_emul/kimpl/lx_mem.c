// lx_emul: memory allocation.
//
// Backed by musl's malloc. GFP flags are honoured only where they change
// OBSERVABLE behaviour: __GFP_ZERO must zero, and an atomic allocation must not
// sleep (malloc does not sleep, so that holds trivially).
//
// DMA-capable memory is NOT provided here: lx_dma.c gets it from the broker.
//
// end

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/shrinker.h>
#include <linux/rcupdate.h>

#include "lx_kshim.h"

// musl entry points, declared by hand: including <stdlib.h> here would collide
// with the kernel headers.
extern void *malloc(unsigned long);
extern void *calloc(unsigned long, unsigned long);
extern void  free(void *);
extern void *memset(void *, int, unsigned long);
extern size_t malloc_usable_size(void *);

// counts live kernel objects. every shim allocation and free moves it, so a test
// can check for leaks across rounds.
static long lx_live_allocs;
long lx_mem_live_allocs(void) { return lx_live_allocs; }

void *__kmalloc_noprof(size_t size, gfp_t flags)
{
    void *p = malloc(size ? size : 1);
    if (p) {
        __atomic_add_fetch(&lx_live_allocs, 1, __ATOMIC_RELAXED);
        if (flags & __GFP_ZERO)
            memset(p, 0, size);
    }
    return p;
}

size_t kmalloc_size_roundup(size_t size)
{
    // devres only needs an upper bound for its size accounting.
    return size;
}

void *__kmalloc_node_noprof(size_t size, gfp_t flags, int node)
{
    (void)node;
    return __kmalloc_noprof(size, flags);
}

void *__kmalloc_node_track_caller_noprof(size_t size, gfp_t flags, int node,
                                         unsigned long caller)
{
    (void)node; (void)caller;
    return __kmalloc_noprof(size, flags);
}

void *__kmalloc_large_noprof(size_t size, gfp_t flags)
{
    return __kmalloc_noprof(size, flags);
}

// slub.c's large kmalloc path: same heap allocation in the container.
void *__kmalloc_large_node_noprof(size_t size, gfp_t flags, int node)
{
    (void)node;
    return __kmalloc_noprof(size, flags);
}

void *__kmalloc_cache_noprof(struct kmem_cache *s, gfp_t flags, size_t size)
{
    (void)s;
    return __kmalloc_noprof(size, flags);
}

// kmalloc_node() with a non-NULL cache: workqueue's kzalloc_node. the node
// hint is meaningless on one node.
void *__kmalloc_cache_node_noprof(struct kmem_cache *s, gfp_t gfpflags,
                                  int node, size_t size)
{
    (void)s; (void)node;
    return __kmalloc_noprof(size, gfpflags);
}

size_t ksize(const void *p)
{
    if (!p)
        return 0;
    return malloc_usable_size((void *)p);
}

void kfree_sensitive(const void *p)
{
    if (!p)
        return;
    memset((void *)p, 0, ksize(p));
    free((void *)p);
    __atomic_sub_fetch(&lx_live_allocs, 1, __ATOMIC_RELAXED);
}

void kfree(const void *p)
{
    if (!p)
        return;
    free((void *)p);
    __atomic_sub_fetch(&lx_live_allocs, 1, __ATOMIC_RELAXED);
}

// caches remember size, alignment and constructor in front of the allocator. the
// constructor runs on every allocation, stricter than SLUB.
struct kmem_cache {
    size_t size;
    unsigned int align;
    void (*ctor)(void *);
    slab_flags_t flags;
    char *name;
    void *spare;                    // freed SLAB_TYPESAFE_BY_RCU objects
    volatile unsigned int lock;
};

// objects in a SLAB_TYPESAFE_BY_RCU cache may be reused at once but stay valid for
// readers. they never return to malloc before the cache is destroyed.
static void **lx_spare_link(struct kmem_cache *s, void *p)
{
    return (void **)((char *)p + ((s->size + 15) & ~(size_t)15));
}

struct kmem_cache *__kmem_cache_create_args(const char *name,
                                            unsigned int object_size,
                                            struct kmem_cache_args *args,
                                            slab_flags_t flags)
{
    struct kmem_cache *s = malloc(sizeof(*s));
    size_t n;
    if (!s)
        return NULL;
    memset(s, 0, sizeof(*s));
    s->size = object_size ? object_size : 1;
    s->align = args ? args->align : 0;
    s->ctor = args ? args->ctor : NULL;
    s->flags = flags;
    n = strlen(name) + 1;
    s->name = malloc(n);
    if (s->name)
        memcpy(s->name, name, n);
    return s;
}

void *kmem_cache_alloc_noprof(struct kmem_cache *s, gfp_t flags)
{
    void *p;
    if (!s)
        return NULL;
    size_t bytes = s->size;
    if (s->flags & SLAB_TYPESAFE_BY_RCU) {
        lx_flock(&s->lock);
        p = s->spare;
        if (p)
            s->spare = *lx_spare_link(s, p);
        lx_funlock(&s->lock);
        if (p) {
            __atomic_add_fetch(&lx_live_allocs, 1, __ATOMIC_RELAXED);
            return p;
        }
        bytes = ((s->size + 15) & ~(size_t)15) + sizeof(void *);
    }
    p = s->align ? lx_os_aligned_alloc(s->align, bytes) : malloc(bytes);
    if (p) {
        __atomic_add_fetch(&lx_live_allocs, 1, __ATOMIC_RELAXED);
        if (flags & __GFP_ZERO)
            memset(p, 0, s->size);
        if (s->ctor)
            s->ctor(p);
    }
    return p;
}

void *kmem_cache_alloc_lru_noprof(struct kmem_cache *s, struct list_lru *lru,
                                  gfp_t flags)
{
    (void)lru;
    return kmem_cache_alloc_noprof(s, flags);
}

// net/core/skbuff.c allocates its head caches through the node-aware entry;
// one numa node means the node is irrelevant.
void *kmem_cache_alloc_node_noprof(struct kmem_cache *s, gfp_t flags, int node)
{
    (void)node;
    return kmem_cache_alloc_noprof(s, flags);
}

void kmem_cache_free(struct kmem_cache *s, void *objp)
{
    if (!objp)
        return;
    __atomic_sub_fetch(&lx_live_allocs, 1, __ATOMIC_RELAXED);
    if (s && (s->flags & SLAB_TYPESAFE_BY_RCU)) {
        lx_flock(&s->lock);
        *lx_spare_link(s, objp) = s->spare;
        s->spare = objp;
        lx_funlock(&s->lock);
        return;
    }
    free(objp);
}

// bulk allocation is used by the imported maple tree (node preloading).
// upstream is all-or-nothing and returns the number allocated (0 on failure);
// this shim has no slab magazine, so it loops over the same allocator and
// unwinds on the first failure rather than returning a partial array.
//
int kmem_cache_alloc_bulk_noprof(struct kmem_cache *s, gfp_t flags, size_t size,
                                 void **p)
{
    size_t i;
    if (!size)
        return 0;
    for (i = 0; i < size; i++) {
        p[i] = kmem_cache_alloc_noprof(s, flags);
        if (!p[i]) {
            while (i--)
                kmem_cache_free(s, p[i]);
            return 0;
        }
    }
    return (int)size;
}

void kmem_cache_free_bulk(struct kmem_cache *s, size_t size, void **p)
{
    size_t i;
    for (i = 0; i < size; i++)
        kmem_cache_free(s, p[i]);
}

unsigned int kmem_cache_size(struct kmem_cache *s)
{
    return s ? (unsigned int)s->size : 0;
}

void kmem_cache_destroy(struct kmem_cache *s)
{
    if (!s)
        return;
    if (s->spare)
        synchronize_rcu();
    while (s->spare) {
        void *p = s->spare;
        s->spare = *lx_spare_link(s, p);
        free(p);
    }
    free(s->name);
    free(s);
}

// percpu
// the shim reports one cpu today (__cpu_possible_mask has one bit), so one
// copy is exactly "one per shim cpu" and per_cpu_ptr() adds a zero offset.
//
void *pcpu_alloc_noprof(size_t size, size_t align, bool reserved, gfp_t gfp)
{
    (void)reserved; (void)gfp;
    // pcpu_alloc always returns zeroed memory upstream; mac80211 reads
    // pcpu_rx_stats (last_rx, last_rate, packets) before any frame wrote them.
    //
    void *p = lx_os_aligned_alloc(align ? align : sizeof(void *), size ? size : 1);
    if (p) {
        __atomic_add_fetch(&lx_live_allocs, 1, __ATOMIC_RELAXED);
        memset(p, 0, size ? size : 1);
    }
    return p;
}

void free_percpu(void *p)
{
    if (!p)
        return;
    lx_os_free(p);
    __atomic_sub_fetch(&lx_live_allocs, 1, __ATOMIC_RELAXED);
}

// vmalloc
// no separate vmalloc arena in the container: same allocator, different name.
// is_vmalloc_addr() therefore has to answer "no" for everything, which is
// correct here because nothing is in a vmalloc range.
#ifdef KLD_LX618
// nouveau hands vmalloc_to_page() of its firmware image to the device, so large
// areas come from the dma arena as one run of real pages.
#define LX_VM_RUNS 16
static struct { void *va; unsigned long pages; } lx_vm_runs[LX_VM_RUNS];
static volatile unsigned int lx_vm_lock;
static void *lx_vmalloc_run(unsigned long size)
{
    unsigned long pages = (size + PAGE_SIZE - 1) >> PAGE_SHIFT;
    struct page *pg;
    int i;
    lx_flock(&lx_vm_lock);
    for (i = 0; i < LX_VM_RUNS && lx_vm_runs[i].pages; i++)
        ;
    if (i < LX_VM_RUNS)
        lx_vm_runs[i].pages = pages;   // va set below; 0 pages = free slot
    lx_funlock(&lx_vm_lock);
    if (i == LX_VM_RUNS)
        return NULL;
    pg = lx_alloc_page_run(pages);
    if (!pg) {
        lx_vm_runs[i].pages = 0;
        return NULL;
    }
    for (unsigned long j = 1; j < pages; j++)
        set_page_count(pg + j, 1);
    lx_vm_runs[i].va = page_address(pg);
    return lx_vm_runs[i].va;
}
static int lx_vfree_run(const void *p)
{
    for (int i = 0; i < LX_VM_RUNS; i++) {
        unsigned long pages = lx_vm_runs[i].pages;
        if (!pages || lx_vm_runs[i].va != p)
            continue;
        lx_vm_runs[i].va = NULL;
        for (unsigned long j = 0; j < pages; j++)
            __free_pages(virt_to_page((char *)p + j * PAGE_SIZE), 0);
        lx_vm_runs[i].pages = 0;
        return 1;
    }
    return 0;
}
#endif

void *vmalloc_noprof(unsigned long size)
{
#ifdef KLD_LX618
    if (size >= (4ul << 20)) {
        void *r = lx_vmalloc_run(size);
        if (r)
            return r;   // else plain memory: vmalloc_to_page() then says no
    }
#endif
    void *p = malloc(size ? size : 1);
    if (p)
        __atomic_add_fetch(&lx_live_allocs, 1, __ATOMIC_RELAXED);
    return p;
}

void *kvmemdup(const void *src, size_t len, gfp_t gfp)
{
    void *p = __kmalloc_noprof(len, gfp);
    if (p && src)
        memcpy(p, src, len);
    return p;
}

void *vzalloc_noprof(unsigned long size)
{
    void *p = malloc(size ? size : 1);
    if (p) {
        __atomic_add_fetch(&lx_live_allocs, 1, __ATOMIC_RELAXED);
        memset(p, 0, size);
    }
    return p;
}

void vfree(const void *p)
{
    if (!p)
        return;
#ifdef KLD_LX618
    if (lx_arena_contains(p) && lx_vfree_run(p))
        return;
#endif
    free((void *)p);
    __atomic_sub_fetch(&lx_live_allocs, 1, __ATOMIC_RELAXED);
}

// pages
// alloc_pages / __free_pages / __folio_put moved to lx_dma.c: pages now come
// from a broker-backed arena with a real struct page array, so page_address()
// and dma_map_page() agree.

bool is_vmalloc_addr(const void *x)
{
    (void)x;
    return false;
}

// mm/vmalloc.c: true for the vmalloc and module address windows. Neither
// exists here: vmalloc_noprof() is the ordinary allocator under another name,
// and no module is ever loaded, so every address is false. Drivers use this to
// choose between vmalloc_to_page() and virt_to_page(); false sends them to
// virt_to_page(), which is right for the arena-backed buffers they DMA.
int is_vmalloc_or_module_addr(const void *x)
{
    return is_vmalloc_addr(x);
}

// mm/vmalloc.c: the struct page behind a vmalloc address. The container's
// vmalloc is not page-backed, so the only addresses with a struct page are the
// DMA arena's (virt_to_page() is valid there, see lx_dma.c). For anything else
// upstream's failure answer is NULL - which is a real, observable contract
// (drm's vmalloc_to_sgt frees its table and fails cleanly), not a lie.
struct page *vmalloc_to_page(const void *addr)
{
    if (!addr || !lx_arena_contains(addr))
        return NULL;
    return virt_to_page(addr);
}

// mm/gup.c: drop one reference taken by pin_user_pages(). The pages a driver
// pins in this container are arena pages (gup returns the arena's struct page),
// and __free_pages() is exactly upstream's "decrement the head page, free the
// run at zero" for an order-0 page.
void unpin_user_page(struct page *page)
{
    if (page)
        __free_pages(page, 0);
}

// MMIO
// ioremap/iounmap moved to lx_pci.c: they map a granted BAR through the
// broker.


// ttm page-allocator probes
// ttm sizes its global pool and shrinker from si_meminfo; the container owns a
// 2 GiB guest, so report the whole guest as ram and half of it free. the pool
// only uses this for a cap, not for an allocation decision.
void si_meminfo(struct sysinfo *val)
{
    if (!val) return;
    memset(val, 0, sizeof(*val));
    val->totalram = (2ull << 30) / 4096ull;
    val->freeram  = val->totalram / 2;
    val->sharedram = 0;
    val->bufferram = 0;
    val->totalswap = 0;
    val->freeswap = 0;
    val->procs = 1;
    val->totalhigh = 0;
    val->freehigh = 0;
    val->mem_unit = PAGE_SIZE;   // users multiply totalram by this
}

// the shrinker is registered so ttm's pool counts can be seen by an mm that
// would shrink them; this container has no such mm, so registration is inert.
//
struct shrinker *shrinker_alloc(unsigned int flags, const char *fmt, ...)
{
    (void)flags; (void)fmt;
    return (struct shrinker *)kzalloc(sizeof(struct shrinker), GFP_KERNEL);
}

void shrinker_register(struct shrinker *shrinker) { (void)shrinker; }
void shrinker_free(struct shrinker *shrinker) { kfree(shrinker); }

// end of file.
