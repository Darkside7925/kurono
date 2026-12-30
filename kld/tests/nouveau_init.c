// the nouveau family (nvidia, gsp cards): init order, options and self test.
// The limits and laptop steps are in kld/NVIDIA.md.
//
// Render only at first. nouveau's own headless mode (modeset=2) creates no display object, so it
// never touches the heads that light the screens, and runtime power management stays off because
// the kernel powered the card on.
//
// argv words (kernel flag kurono.kld.nvidia.args=a+b+c):
//   check         selftest, and no /dev/dri when it fails
//   selftest      copy a buffer from sysmem to vram and back with the copy engine, then
//                 compare it, after the probe
//   debug:STR     nouveau's debug= option (e.g. debug:gsp=debug)
//   config:STR    nouveau's config= option
//   modeset       let nouveau create the display, for later on the laptop
#include <linux/kernel.h>
#include <linux/pci.h>
#include <linux/err.h>
#include <linux/moduleparam.h>
#include <linux/dma-resv.h>
#include <drm/drm_device.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>

#include "nouveau_drv.h"
#include "nouveau_bo.h"
#include "nouveau_chan.h"
#include "nouveau_fence.h"

#include "kimpl/lx_kshim.h"
#include "drm/kdrm_client.h"

extern int kld_init_drm_drv(void);
extern int kld_init_drm_display_helper_mod(void);
extern int kld_init_i2c_core_base(void);
extern int kld_init_sched_fence(void);
extern int kld_init_nouveau_drm(void);
extern int nouveau_mmap_init(void);
extern struct pci_dev *lx_pci_bound_dev(void);
extern int kdrm_uapi_start(struct drm_device *dev);
extern char **lx_main_argv;
extern int lx_main_argc;

// nouveau's own module parameters: upstream's table, walked by name, so the
// source stays untouched. by type too: the drm core has a "debug" as well.
extern const struct kernel_param __start___param[], __stop___param[];
static const struct kernel_param *param(const char *name, const struct kernel_param_ops *ops)
{
    for (const struct kernel_param *kp = __start___param; kp < __stop___param; kp++) {
        const char *dot = strrchr(kp->name, '.');
        if (kp->ops == ops && !strcmp(dot ? dot + 1 : kp->name, name))
            return kp;
    }
    return NULL;
}

static const char *arg_value(const char *prefix)
{
    size_t n = strlen(prefix);
    for (int i = 1; i < lx_main_argc; i++)
        if (lx_main_argv[i] && !strncmp(lx_main_argv[i], prefix, n))
            return lx_main_argv[i] + n;
    return NULL;
}

extern bool lx_nv_silent;      // the same
extern int lx_nv_serving;   // kimpl/lx_nv_wait.c
static void say(const char *fmt, ...) __printf(1, 2);
static void say(const char *fmt, ...)
{
    char line[240];
    va_list ap;
    int n = scnprintf(line, sizeof(line), "[kld-nouveau] ");
    va_start(ap, fmt);
    vscnprintf(line + n, sizeof(line) - n, fmt, ap);
    va_end(ap);
    lx_log_line(line);
}

int kld_family_init(void)
{
    int rc;
    const char *v;

    nouveau_modeset = arg_value("modeset") ? 1 : 2;
    if (!param("runpm", &param_ops_int) || !param("debug", &param_ops_charp) || !param("config", &param_ops_charp)) {
        say("module parameters not found, refusing to start");
        return -EINVAL;   // without runpm=0 nouveau could power the card down
    }
    *(int *)param("runpm", &param_ops_int)->arg = 0;
    if ((v = arg_value("debug:")))
        *(const char **)param("debug", &param_ops_charp)->arg = v;
    if ((v = arg_value("config:")))
        *(const char **)param("config", &param_ops_charp)->arg = v;

    if ((rc = kld_init_i2c_core_base()))
        return rc;
    if ((rc = kld_init_drm_drv())) {
        say("drm core init rc=%d", rc);
        return rc;
    }
    if ((rc = kld_init_drm_display_helper_mod()))
        return rc;
    if ((rc = kld_init_sched_fence()))
        return rc;
    if ((rc = nouveau_mmap_init()))
        return rc;
    say("init nouveau, %s", nouveau_modeset == 2 ? "headless (no modeset)" : "with display");
    rc = kld_init_nouveau_drm();
    if (rc)
        say("nouveau init rc=%d", rc);
    return rc;
}

static u32 pat(u32 i) { return 0x5a000000u ^ (i * 0x9e3779b1u); }

static int check(struct nouveau_bo *bo, u32 words, const char *where)
{
    u32 bad = 0, first = 0;
    int rc = nouveau_bo_map(bo);
    if (rc) {
        say("selftest: map in %s rc=%d", where, rc);
        return rc;
    }
    for (u32 i = 0; i < words; i++)
        if (nouveau_bo_rd32(bo, i) != pat(i) && !bad++)
            first = i;
    if (bad)
        say("selftest: %u of %u words wrong in %s, first %u = %08x want %08x",
            bad, words, where, first, nouveau_bo_rd32(bo, first), pat(first));
    nouveau_bo_unmap(bo);
    return bad ? -EIO : 0;
}

// upstream's move waits for the copy fence but nouveau_bo_move_m2mf() ignores
// its result: check the fences emitted since seq0 and the channel ourselves.
static int copy_done(struct nouveau_bo *bo, struct nouveau_channel *chan, const char *where, u32 seq0)
{
    struct dma_resv_iter cursor;
    struct dma_fence *fence;
    struct nouveau_fence_chan *fctx = chan ? chan->fence : NULL;
    struct nouveau_fence *f;
    unsigned long flags;
    bool pending = false;
    int ferr = 0;

    if (!chan || !fctx) {
        say("selftest: FAIL copy after %s: no copy channel", where);
        return -ENODEV;
    }
    dma_resv_iter_begin(&cursor, bo->bo.base.resv, DMA_RESV_USAGE_BOOKKEEP);
    dma_resv_for_each_fence_unlocked(&cursor, fence) {
        if (!dma_fence_is_signaled(fence)) {
            say("selftest: FAIL copy after %s: fence not signalled", where);
            dma_resv_iter_end(&cursor);
            return -ETIMEDOUT;
        }
        if (fence->error) {
            say("selftest: FAIL copy after %s: fence error %d", where, fence->error);
            dma_resv_iter_end(&cursor);
            return fence->error;
        }
    }
    dma_resv_iter_end(&cursor);
    spin_lock_irqsave(&fctx->lock, flags);
    list_for_each_entry(f, &fctx->pending, head) {
        if ((int)(f->base.seqno - seq0) <= 0)
            continue;
        // fctx->lock is the fence's own lock and is held here.
        if (!dma_fence_is_signaled_locked(&f->base))
            pending = true;
        else if (f->base.error)
            ferr = f->base.error;
    }
    spin_unlock_irqrestore(&fctx->lock, flags);
    if (atomic_read(&chan->killed) || fctx->killed) {
        say("selftest: FAIL copy after %s: the copy channel was killed", where);
        return -EIO;
    }
    if (ferr) {
        say("selftest: FAIL copy after %s: copy fence error %d", where, ferr);
        return ferr;
    }
    if (pending) {
        say("selftest: FAIL copy after %s: a copy fence is still pending", where);
        return -EIO;
    }
    return 0;
}

static u32 copy_seq(struct nouveau_channel *chan)
{
    struct nouveau_fence_chan *fctx = chan ? chan->fence : NULL;
    return fctx ? fctx->sequence : 0;
}

// sysmem -> vram -> sysmem. ttm moves the buffer with the card's copy engine:
// page tables, channel, pushbuffer, semaphore and fence interrupt all have to
// work for the words to come back.
static int selftest(struct nouveau_drm *drm)
{
    const u32 size = 1u << 20, words = size / 4;
    struct nouveau_bo *bo = NULL;
    struct nouveau_channel *chan = drm->ttm.chan;
    u32 seq = copy_seq(chan);
    int rc;

    if (!drm->ttm.move) {
        say("selftest: FAIL no copy engine channel, ttm would copy with the cpu");
        return -ENODEV;
    }
    rc = nouveau_bo_new(&drm->client, size, 0, NOUVEAU_GEM_DOMAIN_GART | NOUVEAU_GEM_DOMAIN_VRAM,
                        0, 0, NULL, NULL, &bo);
    if (rc) {
        say("selftest: FAIL buffer rc=%d", rc);
        return rc;
    }
    rc = copy_done(bo, chan, "the buffer new", seq);
    if (rc)
        goto out;
    seq = copy_seq(chan);
    rc = nouveau_bo_pin(bo, NOUVEAU_GEM_DOMAIN_GART, false);
    if (!rc)
        rc = copy_done(bo, chan, "the first pin", seq);
    if (rc) {
        if (bo->bo.pin_count)
            nouveau_bo_unpin(bo);
        goto out;
    }
    rc = nouveau_bo_map(bo);
    if (!rc) {
        for (u32 i = 0; i < words; i++)
            nouveau_bo_wr32(bo, i, pat(i));
        nouveau_bo_unmap(bo);
    }
    nouveau_bo_unpin(bo);
    seq = copy_seq(chan);
    if (!rc)
        rc = nouveau_bo_pin(bo, NOUVEAU_GEM_DOMAIN_VRAM, false);
    if (!rc)
        rc = copy_done(bo, chan, "the vram pin", seq);
    if (rc) {
        if (bo->bo.pin_count)
            nouveau_bo_unpin(bo);
        goto out;
    }
    say("selftest: buffer in vram at 0x%llx", (unsigned long long)bo->offset);
    rc = check(bo, words, "vram (bar 1)");
    nouveau_bo_unpin(bo);
    seq = copy_seq(chan);
    if (!rc)
        rc = nouveau_bo_pin(bo, NOUVEAU_GEM_DOMAIN_GART, false);
    if (!rc)
        rc = copy_done(bo, chan, "the return pin", seq);
    if (rc) {
        if (bo->bo.pin_count)
            nouveau_bo_unpin(bo);
        goto out;
    }
    rc = check(bo, words, "system memory");
    nouveau_bo_unpin(bo);
out:
    nouveau_bo_fini(bo);
    say(rc ? "selftest: FAIL rc=%d" : "selftest: PASS 1 MiB there and back, rc=%d", rc);
    return rc;
}

void kld_family_after_probe(void)
{
    struct pci_dev *pdev = lx_pci_bound_dev();
    struct nouveau_drm *drm = pdev ? pci_get_drvdata(pdev) : NULL;

    if (!drm || !drm->dev) {
        say("no drm device after probe");
        return;
    }
    say("probe done: chipset 0x%x, vram %llu MB, gart %llu MB, copy engine %s",
        drm->client.device.info.chipset,
        (unsigned long long)(drm->client.device.info.ram_size >> 20),
        (unsigned long long)(drm->gem.gart_available >> 20),
        drm->ttm.move ? "ready" : "missing");
    if (arg_value("check") && selftest(drm)) {
        say("the copy test failed, not serving programs");
        lx_os_exit(5);
    } else if (arg_value("selftest")) {
        selftest(drm);
    }
    if (lx_nv_silent) {
        say("the gsp stopped answering during start, not serving programs");
        lx_os_exit(5);
    }
    lx_nv_serving = 1;
    if (kdrm_uapi_start(drm->dev) == 0)
        say("/dev/dri serving");
    if (nouveau_modeset != 2 && kdrm_client_setup(drm->dev) == 0)
        kdrm_client_serve_enable();
}

int kld_family_vmap(struct drm_framebuffer *fb, struct iosys_map *map)
{
    return drm_gem_vmap(fb->obj[0], map);
}
// end of file.
