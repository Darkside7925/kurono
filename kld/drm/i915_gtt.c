// splitting dma sg segments for the gpu model
//
// a pgobj/shmem object's window pages are contiguous in pfns even when the
// broker frames behind them are several runs. shmem_sg_alloc_table merges by
// pfn, so one sg entry can span non-contiguous runs; dma mapping that entry as
// one range then bounces, which the gpu model cannot read. split each entry at
// the real run boundaries before mapping, and keep the same sg_table struct so
// the put_pages path frees the new table.

#include <linux/kernel.h>
#include <linux/scatterlist.h>
#include <linux/dma-mapping.h>
#include <linux/mm.h>
#include <linux/string.h>

#include "kimpl/lx_kshim.h"

extern int lx_dma_run_at(void *va, unsigned long max_pages, unsigned long *out_pages,
                         unsigned long long *out_bus);

struct drm_i915_gem_object;

static int split_pages(struct sg_table *st)
{
    unsigned int total = 0;
    struct scatterlist *sg;
    int i;
    for_each_sg(st->sgl, sg, st->nents, i) {
        if (sg_page(sg) && !sg->offset && !(sg->length & (PAGE_SIZE - 1))) {
            unsigned long npages = sg->length >> PAGE_SHIFT;
            unsigned long p = 0, rp;
            unsigned long long bus;
            void *va = page_address(sg_page(sg));
            if (!npages)
                return -1;
            if (lx_dma_run_at(va, npages, &rp, &bus) != 0)
                goto fallback;
            while (p < npages) {
                va = (char *)page_address(sg_page(sg)) + p * PAGE_SIZE;
                if (lx_dma_run_at(va, npages - p, &rp, &bus) != 0) {
                    total++;        // fallback cannot appear after a run in one entry
                    break;
                }
                total++;
                p += rp;
            }
            continue;
        }
fallback:
        total++;
    }
    if (!total)
        return -1;
    struct sg_table ns;
    if (sg_alloc_table(&ns, total, GFP_KERNEL | __GFP_ZERO))
        return -1;
    ns.nents = total;
    ns.orig_nents = total;
    struct scatterlist *n = ns.sgl;
    unsigned int made = 0;
    for_each_sg(st->sgl, sg, st->nents, i) {
        if (sg_page(sg) && !sg->offset && !(sg->length & (PAGE_SIZE - 1))) {
            unsigned long npages = sg->length >> PAGE_SHIFT;
            unsigned long p = 0, rp;
            unsigned long long bus;
            void *va = page_address(sg_page(sg));
            if (!npages || lx_dma_run_at(va, npages, &rp, &bus) != 0)
                goto map_one;
            while (p < npages) {
                va = (char *)page_address(sg_page(sg)) + p * PAGE_SIZE;
                if (lx_dma_run_at(va, npages - p, &rp, &bus) != 0)
                    goto map_one_rest;
                struct page *pg = nth_page(sg_page(sg), p);
                sg_set_page(n, pg, rp * PAGE_SIZE, 0);
                sg_dma_address(n) = (dma_addr_t)bus;
                sg_dma_len(n) = rp * PAGE_SIZE;
                n = sg_next(n);
                made++;
                p += rp;
            }
            continue;
map_one_rest:
            if (p < npages)
                break;
            continue;
        }
map_one:
        {
            dma_addr_t da = dma_map_page_attrs(NULL, sg_page(sg), sg->offset, sg->length,
                                               DMA_BIDIRECTIONAL, 0);
            if (da == DMA_MAPPING_ERROR)
                goto fail;
            sg_set_page(n, sg_page(sg), sg->length, sg->offset);
            sg_dma_address(n) = da;
            sg_dma_len(n) = sg->length;
            n = sg_next(n);
            made++;
        }
    }
    if (made != total)
        goto fail;
    struct sg_table old = *st;
    *st = ns;
    sg_free_table(&old);
    return 0;
fail:
    {
        unsigned int k = 0;
        struct scatterlist *x;
        int j;
        for_each_sg(ns.sgl, x, made, k) {
            if (k >= made)
                break;
            if (sg_dma_len(x))
                dma_unmap_page_attrs(NULL, sg_dma_address(x), sg_dma_len(x), DMA_BIDIRECTIONAL, 0);
        }
        (void)j;
    }
    sg_free_table(&ns);
    return -1;
}

int __wrap_i915_gem_gtt_prepare_pages(struct drm_i915_gem_object *obj, struct sg_table *pages)
{
    (void)obj;
    return split_pages(pages) == 0 ? 0 : -ENOSPC;
}
