// a mapped nouveau buffer cannot stay in the BAR when the driver moves it, so it
// is pinned in GART with tt pages the caller's mmap can resolve.

#include <linux/kernel.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/dma-mapping.h>
#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_vma_manager.h>
#include <drm/ttm/ttm_tt.h>

#include "nouveau_drv.h"
#include "nouveau_bo.h"
#include "nouveau_gem.h"

extern struct page *lx_pgobj_run(unsigned long pages);
extern int lx_pgobj_free(struct page *first, unsigned long pages);
extern int lx_pgobj_active(void);
extern int lx_pgobj_lookup(unsigned long va, unsigned int *obj, unsigned int *index);

extern struct ttm_device_funcs nouveau_bo_driver;
extern const struct drm_gem_object_funcs nouveau_gem_object_funcs;

static int (*g_orig_populate)(struct ttm_device *, struct ttm_tt *, struct ttm_operation_ctx *);
static void (*g_orig_unpopulate)(struct ttm_device *, struct ttm_tt *);
static void (*g_orig_free)(struct drm_gem_object *);
static struct drm_gem_object_funcs g_gem_funcs;
static int g_init;

// a buffer's pages are one object run of the object window, so a caller's mmap can name
// them by object id. External and sg buffers keep the path they already take.
static int nv_tt_populate(struct ttm_device *bdev, struct ttm_tt *ttm, struct ttm_operation_ctx *ctx)
{
    struct page *run;
    uint32_t i;

    if (ttm->sg || (ttm->page_flags & TTM_TT_FLAG_EXTERNAL) || !lx_pgobj_active() ||
        !ttm->pages || !ttm->dma_address)
        return g_orig_populate(bdev, ttm, ctx);
    // no object left: ordinary pages do for the card, only an mmap of this buffer fails later.
    run = lx_pgobj_run(ttm->num_pages);
    if (!run)
        return g_orig_populate(bdev, ttm, ctx);
    if (ttm->page_flags & TTM_TT_FLAG_ZERO_ALLOC)
        memset(page_address(run), 0, (size_t)ttm->num_pages * PAGE_SIZE);
    for (i = 0; i < ttm->num_pages; i++) {
        struct page *p = run + i;
        dma_addr_t d;

        set_page_count(p, 1);
        d = dma_map_page(bdev->pool.dev, p, 0, PAGE_SIZE, DMA_BIDIRECTIONAL);
        if (dma_mapping_error(bdev->pool.dev, d)) {
            uint32_t j;
            for (j = 0; j < i; j++) {
                dma_unmap_page(bdev->pool.dev, ttm->dma_address[j], PAGE_SIZE, DMA_BIDIRECTIONAL);
                ttm->dma_address[j] = 0;
                ttm->pages[j] = NULL;
            }
            lx_pgobj_free(run, ttm->num_pages);
            return -ENOMEM;
        }
        ttm->pages[i] = p;
        ttm->dma_address[i] = d;
    }
    return 0;
}

static void nv_tt_unpopulate(struct ttm_device *bdev, struct ttm_tt *ttm)
{
    unsigned int obj, idx;
    uint32_t i;

    if (!ttm->sg && ttm->pages && ttm->num_pages && ttm->dma_address &&
        !lx_pgobj_lookup((unsigned long)page_address(ttm->pages[0]), &obj, &idx)) {
        struct page *first = ttm->pages[0];

        for (i = 0; i < ttm->num_pages; i++) {
            if (ttm->dma_address[i])
                dma_unmap_page(bdev->pool.dev, ttm->dma_address[i], PAGE_SIZE, DMA_BIDIRECTIONAL);
            ttm->dma_address[i] = 0;
            ttm->pages[i] = NULL;
        }
        lx_pgobj_free(first, ttm->num_pages);
        return;
    }
    g_orig_unpopulate(bdev, ttm);
}

static void nv_gem_free(struct drm_gem_object *gem)
{
    struct nouveau_bo *nvbo = nouveau_gem_object(gem);

    if (gem->funcs == &g_gem_funcs) {
        if (nvbo && nvbo->bo.pin_count)
            nouveau_bo_unpin(nvbo);
        gem->funcs = &nouveau_gem_object_funcs;
    }
    g_orig_free(gem);
}

int nouveau_mmap_init(void)
{
    if (g_init)
        return 0;
    if (!nouveau_bo_driver.ttm_tt_populate || !nouveau_bo_driver.ttm_tt_unpopulate ||
        !nouveau_gem_object_funcs.free)
        return -EINVAL;
    g_orig_populate = nouveau_bo_driver.ttm_tt_populate;
    g_orig_unpopulate = nouveau_bo_driver.ttm_tt_unpopulate;
    g_orig_free = nouveau_gem_object_funcs.free;
    g_gem_funcs = nouveau_gem_object_funcs;
    g_gem_funcs.free = nv_gem_free;
    nouveau_bo_driver.ttm_tt_populate = nv_tt_populate;
    nouveau_bo_driver.ttm_tt_unpopulate = nv_tt_unpopulate;
    g_init = 1;
    return 0;
}

long kdri_family_prepare_mmap(struct file *filp, unsigned long pgoff, unsigned long npages)
{
    struct drm_file *priv = filp->private_data;
    struct drm_vma_offset_manager *mgr;
    struct drm_vma_offset_node *node;
    struct drm_gem_object *gem = NULL;
    struct nouveau_bo *nvbo;
    u32 old_valid;
    int ret;

    if (!priv || !priv->minor || !priv->minor->dev)
        return 0;
    mgr = priv->minor->dev->vma_offset_manager;
    if (!mgr || nouveau_mmap_init())
        return 0;
    drm_vma_offset_lock_lookup(mgr);
    node = drm_vma_offset_exact_lookup_locked(mgr, pgoff, npages);
    if (node) {
        gem = container_of(node, struct drm_gem_object, vma_node);
        if (!kref_get_unless_zero(&gem->refcount))
            gem = NULL;
    }
    drm_vma_offset_unlock_lookup(mgr);
    if (!gem)
        return -EINVAL;
    if (!drm_vma_node_is_allowed(node, priv)) {
        drm_gem_object_put(gem);
        return -EACCES;
    }
    nvbo = nouveau_gem_object(gem);
    ret = ttm_bo_reserve(&nvbo->bo, false, false, NULL);
    if (ret) {
        drm_gem_object_put(gem);
        return ret;
    }
    if (gem->funcs == &g_gem_funcs) {
        ttm_bo_unreserve(&nvbo->bo);
        drm_gem_object_put(gem);
        return 0;
    }
    // a bo that was already in gart before our populate ran has ordinary
    // arena pages: move it through vram so it is repopulated in an object run.
    if (nvbo->bo.resource && nvbo->bo.resource->mem_type == TTM_PL_TT &&
        nvbo->bo.ttm && nvbo->bo.ttm->pages && nvbo->bo.ttm->num_pages) {
        unsigned int obj, idx;
        if (lx_pgobj_lookup((unsigned long)page_address(nvbo->bo.ttm->pages[0]), &obj, &idx)) {
            nouveau_bo_placement_set(nvbo, NOUVEAU_GEM_DOMAIN_VRAM, 0);
            ret = nouveau_bo_validate(nvbo, false, false);
            if (ret) {
                ttm_bo_unreserve(&nvbo->bo);
                drm_gem_object_put(gem);
                return ret;
            }
        }
    }
    old_valid = nvbo->valid_domains;
    nvbo->valid_domains = NOUVEAU_GEM_DOMAIN_GART;
    ret = nouveau_bo_pin_locked(nvbo, NOUVEAU_GEM_DOMAIN_GART, false);
    if (ret)
        nvbo->valid_domains = old_valid;
    else
        gem->funcs = &g_gem_funcs;
    ttm_bo_unreserve(&nvbo->bo);
    drm_gem_object_put(gem);
    return ret;
}
