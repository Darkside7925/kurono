// lx_pgobj.c: gem memory as kernel-owned object runs.
//
// the arena in lx_dma.c hands out container-private dma chunks that are reused and freed by the
// container. a gem object's pages must outlive the container's own use: a caller may still map them, a
// dma-buf may still hold them. so while the drm userspace interface is attached every gem allocation
// comes from the kernel (OBJ_ALLOC): the kernel owns the frames, counts every mapping, and frees them
// when the last side lets go.
//
// the runs live in their own va window right behind the dma arena, so the one linear struct page array
// (vmemmap) covers both and virt_to_page(), page_address() and vmap() work as they do for arena pages.
// the window is address space only: struct pages and the maps below are touched, and so backed, only
// where objects are. page to run is one array read, because a client like Mesa keeps thousands of
// buffers and asks about them for every page it maps.
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/gfp.h>
#include "lx_kshim.h"
#include "lx_dri.h"

extern long lx_broker_call(unsigned int op, unsigned long a0, unsigned long a1,
                           unsigned long a2, unsigned long a3);
extern void lx_objwin_view(unsigned long *va, unsigned long *npages, struct page **pages);   // lx_dma.c

unsigned long lx_objwin_bytes = 16ul << 30;   // the weak default in lx_dma.c is 0: no window

#define LX_PGOBJ_RUNS 16384u    // the kernel's object table is this big too

struct lx_seg {
    unsigned long long bus;
    unsigned int pages;
    unsigned int first;
};

struct lx_run {
    unsigned int  used;
    unsigned int  obj;
    unsigned long first;     // window page index of the first page
    unsigned long npages;
    unsigned int  nbus;      // physical runs cached for lx_pgobj_bus (0 = not asked)
    unsigned int  bus_first; // object page the cached run starts at
    unsigned int  bus_pages;
    unsigned long long bus;
    struct lx_seg *seg;      // all runs of the object for lx_pgobj_bus_to_va
    unsigned int  nseg;
    unsigned int  seg_asked;
};

int lx_pgobj_lookup(unsigned long va, unsigned int *obj, unsigned int *index);
extern void lx_bus_cache_flush(void);
unsigned int lx_pgobj_default_cache;   // rig: caching mode given to every new object

static struct lx_run *g_runs;
static unsigned int  *g_page_run;      // window page -> run index + 1, 0 = free
static unsigned long  g_win_va, g_win_pages, g_cursor;
static struct page   *g_win_page;
static unsigned int   g_slot_cursor;
static volatile unsigned int g_pgobj_lock;
static int g_pgobj_on;

void lx_pgobj_enable(void)
{
    lx_objwin_view(&g_win_va, &g_win_pages, &g_win_page);
    g_runs = lx_os_reserve(LX_PGOBJ_RUNS * sizeof(struct lx_run));
    g_page_run = lx_os_reserve(g_win_pages * sizeof(unsigned int));
    if (!g_win_pages || !g_runs || !g_page_run) {
        lx_log("[lx_pgobj] no window: gem memory stays private, clients cannot map it\n");
        return;
    }
    g_pgobj_on = 1;
}
int  lx_pgobj_active(void) { return g_pgobj_on; }

static struct lx_run *run_at(unsigned long va, unsigned long *idx)
{
    unsigned int r;
    if (!g_pgobj_on || va < g_win_va || va >= g_win_va + g_win_pages * PAGE_SIZE)
        return NULL;
    *idx = (va - g_win_va) >> PAGE_SHIFT;
    r = __atomic_load_n(&g_page_run[*idx], __ATOMIC_ACQUIRE);
    return r ? &g_runs[r - 1] : NULL;
}

// next fit over the window, stepping over whole runs. call with the lock held. ~0 = none.
static unsigned long find_window(unsigned long pages)
{
    for (int pass = 0; pass < 2; pass++) {
        unsigned long p = pass ? 0 : g_cursor, end = g_win_pages, start = p;
        while (p < end) {
            unsigned int r = g_page_run[p];
            if (r) { p = g_runs[r - 1].first + g_runs[r - 1].npages; start = p; continue; }
            if (++p - start == pages) return start;
        }
    }
    return ~0ul;
}

struct page *lx_pgobj_run(unsigned long pages)
{
    unsigned long start;
    unsigned int slot = ~0u;
    long id;
    if (!pages || !g_pgobj_on)
        return NULL;
    lx_flock(&g_pgobj_lock);
    for (unsigned int k = 0; k < LX_PGOBJ_RUNS; k++) {
        unsigned int i = (g_slot_cursor + k) % LX_PGOBJ_RUNS;
        if (!g_runs[i].used) { slot = i; break; }
    }
    start = slot == ~0u ? ~0ul : find_window(pages);
    if (start == ~0ul) {
        lx_funlock(&g_pgobj_lock);
        lx_log(slot == ~0u ? "[lx_pgobj] object table full\n" : "[lx_pgobj] no free window for an object run\n");
        return NULL;
    }
    g_slot_cursor = slot + 1;
    g_cursor = start + pages;
    memset(&g_runs[slot], 0, sizeof(g_runs[slot]));
    g_runs[slot].used = 1;       // reserved while the broker call runs
    g_runs[slot].first = start;
    g_runs[slot].npages = pages;
    for (unsigned long p = start; p < start + pages; p++)
        g_page_run[p] = slot + 1;
    lx_funlock(&g_pgobj_lock);

    id = lx_broker_call(LX_KLD_OP_DRI_OBJ_ALLOC, g_win_va + start * PAGE_SIZE, pages, 0, 0);
    if (id <= 0) {
        static unsigned int said;
        lx_flock(&g_pgobj_lock);
        for (unsigned long p = start; p < start + pages; p++)
            g_page_run[p] = 0;
        g_runs[slot].used = 0;
        lx_funlock(&g_pgobj_lock);
        if (said++ < 20) {       // a client can ask for too much as often as it likes
            lx_log("[lx_pgobj] OBJ_ALLOC refused rc=-");
            lx_log_u((unsigned long)-id);
            lx_log(" pages=");
            lx_log_u(pages);
            lx_log("\n");
        }
        return NULL;
    }
    memset(&g_win_page[start], 0, pages * sizeof(struct page));
    __atomic_store_n(&g_runs[slot].obj, (unsigned int)id, __ATOMIC_RELEASE);
    if (lx_pgobj_default_cache)
        lx_broker_call(LX_KLD_OP_DRI_OBJ_CACHING, (unsigned long)id, lx_pgobj_default_cache, 0, 0);
    return &g_win_page[start];
}

// 0 when `first` was an object run (now released), -1 when it was not.
int lx_pgobj_free(struct page *first, unsigned long pages)
{
    struct lx_run *r;
    unsigned long idx = 0;
    (void)pages;
    if (!g_pgobj_on || !first || first < g_win_page || first >= g_win_page + g_win_pages)
        return -1;
    r = run_at(g_win_va + (unsigned long)(first - g_win_page) * PAGE_SIZE, &idx);
    if (!r || !r->obj || r->first != idx)
        return -1;
    lx_broker_call(LX_KLD_OP_DRI_OBJ_FREE, r->obj, 0, 0, 0);     // unmaps the window range first
    lx_flock(&g_pgobj_lock);
    struct lx_seg *oldsegs = r->seg;
    for (unsigned long p = r->first; p < r->first + r->npages; p++)
        g_page_run[p] = 0;
    r->obj = 0;
    r->used = 0;
    r->seg = NULL;
    r->nseg = 0;
    r->seg_asked = 0;
    lx_funlock(&g_pgobj_lock);
    if (oldsegs)
        lx_os_free(oldsegs);
    lx_bus_cache_flush();
    return 0;
}

// ask once for every physical run of an object.
static void ask_runs(unsigned int slot)
{
    unsigned int obj;
    unsigned long npages;
    struct lx_seg *segs = NULL;
    unsigned int nseg = 0, cap = 0;
    int ok = 1;

    lx_flock(&g_pgobj_lock);
    struct lx_run *r = &g_runs[slot];
    if (!r->used || !r->obj || r->seg_asked) {
        lx_funlock(&g_pgobj_lock);
        return;
    }
    r->seg_asked = 1;
    obj = r->obj;
    npages = r->npages;
    lx_funlock(&g_pgobj_lock);

    unsigned long at = 0;
    while (at < npages && ok) {
        struct lxdri_run b[64];
        long n = lx_broker_call(LX_KLD_OP_DRI_OBJ_RUNS, obj, at, (unsigned long)b, 64);
        if (n <= 0) {
            ok = 0;
            break;
        }
        unsigned int sum = 0;
        for (long i = 0; i < n; i++) {
            if (!b[i].pages || b[i].pages > npages - at - sum) {
                ok = 0;
                break;
            }
            if (nseg == cap) {
                unsigned int ncap = cap ? cap * 2 : 64;
                if (ncap > npages)
                    ncap = (unsigned int)npages;
                if (ncap <= cap) {
                    ok = 0;
                    break;
                }
                struct lx_seg *ns = lx_os_malloc(ncap * sizeof(*ns));
                if (!ns) {
                    ok = 0;
                    break;
                }
                if (segs) {
                    memcpy(ns, segs, nseg * sizeof(*ns));
                    lx_os_free(segs);
                }
                segs = ns;
                cap = ncap;
            }
            segs[nseg].bus = b[i].bus;
            segs[nseg].pages = b[i].pages;
            segs[nseg].first = (unsigned int)(at + sum);
            nseg++;
            sum += b[i].pages;
        }
        if (!sum)
            ok = 0;
        at += sum;
    }

    lx_flock(&g_pgobj_lock);
    r = &g_runs[slot];
    if (!ok || !r->used || r->obj != obj || r->seg) {
        lx_funlock(&g_pgobj_lock);
        if (segs)
            lx_os_free(segs);
        return;
    }
    r->seg = segs;
    r->nseg = nseg;
    lx_funlock(&g_pgobj_lock);
}

// one physically contiguous run starting at object page index for va, capped to max_pages.
int lx_pgobj_run_at(unsigned long va, unsigned long max_pages, unsigned long *out_pages,
                    unsigned long long *out_bus)
{
    unsigned long idx = 0;
    struct lx_run *r = run_at(va, &idx);
    if (!r || !r->obj || !max_pages)
        return -1;
    unsigned int slot = (unsigned int)(r - g_runs);
    if (!r->seg_asked)
        ask_runs(slot);
    int found = -1;
    lx_flock(&g_pgobj_lock);
    r = &g_runs[slot];
    if (r->used && r->obj) {
        unsigned long at = idx - r->first;
        for (unsigned int j = 0; j < r->nseg; j++) {
            struct lx_seg *sg = &r->seg[j];
            if (at < sg->first || at >= (unsigned long)sg->first + sg->pages)
                continue;
            unsigned long offp = at - sg->first;
            unsigned long avail = sg->pages - offp;
            if (avail > max_pages)
                avail = max_pages;
            *out_pages = avail;
            *out_bus = sg->bus + (unsigned long long)offp * PAGE_SIZE;
            found = 0;
            break;
        }
    }
    lx_funlock(&g_pgobj_lock);
    return found;
}

int lx_pgobj_bus_to_va(unsigned long long bus, void **out)
{
    if (!g_pgobj_on || !bus)
        return 0;
    for (int pass = 0; pass < 2; pass++) {
        int ask = 0;
        lx_flock(&g_pgobj_lock);
        for (unsigned int slot = 0; slot < LX_PGOBJ_RUNS; slot++) {
            struct lx_run *r = &g_runs[slot];
            if (!r->used || !r->obj)
                continue;
            if (pass == 0 && !r->seg_asked) {
                ask = 1;
                break;
            }
            for (unsigned int j = 0; j < r->nseg; j++) {
                struct lx_seg *s = &r->seg[j];
                unsigned long long len = (unsigned long long)s->pages * PAGE_SIZE;
                if (bus < s->bus || bus >= s->bus + len)
                    continue;
                unsigned long long off = bus - s->bus;
                unsigned long wpage = r->first + s->first + (unsigned long)(off >> PAGE_SHIFT);
                *out = (void *)(g_win_va + wpage * PAGE_SIZE + (unsigned long)(off & (PAGE_SIZE - 1)));
                lx_funlock(&g_pgobj_lock);
                return 1;
            }
        }
        if (pass == 0 && ask) {
            unsigned int slot = 0;
            lx_funlock(&g_pgobj_lock);
            while (slot < LX_PGOBJ_RUNS) {
                lx_flock(&g_pgobj_lock);
                unsigned int s;
                for (s = slot; s < LX_PGOBJ_RUNS; s++)
                    if (g_runs[s].used && g_runs[s].obj && !g_runs[s].seg_asked)
                        break;
                lx_funlock(&g_pgobj_lock);
                if (s >= LX_PGOBJ_RUNS)
                    break;
                ask_runs(s);
                slot = s + 1;
            }
            continue;
        }
        lx_funlock(&g_pgobj_lock);
        break;
    }
    return 0;
}

// the device address of [va, va + size): 0 and *bus set when it lies in one physically contiguous run of
// an object, -1 when it is not object memory or spans runs (the caller then bounces, or maps page by
// page). bus == physical, also behind kld_iommu (the frames are mapped in the domain at alloc). the last
// answer is kept per object: a driver walks a buffer page by page.
int lx_pgobj_bus(unsigned long va, unsigned long size, unsigned long long *bus)
{
    unsigned long idx = 0, off = va & (PAGE_SIZE - 1);
    struct lx_run *r = run_at(va, &idx);
    struct lxdri_run b[1];
    unsigned int at;
    int ok = 0;
    if (!r || !r->obj)
        return -1;
    at = (unsigned int)(idx - r->first);
    lx_flock(&g_pgobj_lock);
    if (r->nbus && at >= r->bus_first && at < r->bus_first + r->bus_pages) {
        b[0].bus = r->bus + (unsigned long long)(at - r->bus_first) * PAGE_SIZE;
        b[0].pages = r->bus_pages - (at - r->bus_first);
        ok = 1;
    }
    lx_funlock(&g_pgobj_lock);
    if (!ok) {
        if (lx_broker_call(LX_KLD_OP_DRI_OBJ_RUNS, r->obj, at, (unsigned long)b, 1) != 1)
            return -1;
        lx_flock(&g_pgobj_lock);
        r->bus = b[0].bus; r->bus_first = at; r->bus_pages = b[0].pages; r->nbus = 1;
        lx_funlock(&g_pgobj_lock);
    }
    if (off + size > (unsigned long)b[0].pages * PAGE_SIZE)
        return -1;
    *bus = b[0].bus + off;
    return 0;
}

// WB / WC / UC for the whole object that owns the run starting at `first`
int lx_pgobj_set_caching(struct page *first, unsigned int mode)
{
    struct lx_run *r;
    unsigned long idx = 0;
    if (!g_pgobj_on || !first || first < g_win_page || first >= g_win_page + g_win_pages)
        return -1;
    r = run_at(g_win_va + (unsigned long)(first - g_win_page) * PAGE_SIZE, &idx);
    if (!r || !r->obj || r->first != idx)
        return -1;
    return (int)lx_broker_call(LX_KLD_OP_DRI_OBJ_CACHING, r->obj, mode, 0, 0);
}

// rig (dri_app test 14): a raw object and its virtual address, outside the drm core
void *lx_pgobj_test_alloc(unsigned long pages, unsigned int *obj)
{
    struct page *pg = lx_pgobj_run(pages);
    unsigned int index;
    unsigned long va;
    if (!pg)
        return NULL;
    va = g_win_va + (unsigned long)(pg - g_win_page) * PAGE_SIZE;
    return lx_pgobj_lookup(va, obj, &index) ? NULL : (void *)va;
}
void lx_pgobj_test_free(void *va)
{
    lx_pgobj_free(&g_win_page[((unsigned long)va - g_win_va) >> PAGE_SHIFT], 0);
}

// which object and page index does this virtual address belong to?
int lx_pgobj_lookup(unsigned long va, unsigned int *obj, unsigned int *index)
{
    unsigned long idx = 0;
    struct lx_run *r = run_at(va, &idx);
    if (!r || !r->obj)
        return -1;
    *obj = r->obj;
    *index = (unsigned int)(idx - r->first);
    return 0;
}
