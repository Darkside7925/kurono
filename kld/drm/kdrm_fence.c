// kdrm_fence.c - what the kernel asks about a container file that a program or the compositor holds as a
// real fd: is this fence signaled, may this buffer be read, and the file's own ioctls (SYNC_IOC_*,
// DMA_BUF_IOCTL_*), all answered by the upstream sync_file and dma-buf code. shared by every drm
// family.
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/fs.h>
#include <linux/dma-buf.h>
#include <linux/dma-resv.h>
#include <linux/dma-fence.h>
#include <linux/sync_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_prime.h>

#include "kimpl/lx_kshim.h"
#include "kimpl/lx_dri.h"
#include "kdrm_fence.h"

extern long lx_broker_call(unsigned int op, unsigned long a0, unsigned long a1,
                           unsigned long a2, unsigned long a3);

// a driver whose buffers live somewhere the cpu cannot see (virtio-gpu: on the host) copies the
// rectangle into the object's pages here.
int __weak kdri_family_cpu_read(struct drm_gem_object *obj, unsigned int x, unsigned int y,
                                unsigned int w, unsigned int h, unsigned int stride, unsigned int offset)
{
    (void)stride; (void)offset; (void)obj; (void)x; (void)y; (void)w; (void)h;
    return 0;
}

struct kdri_arm {
    struct dma_fence_cb cb;
    struct dma_fence   *fence;
    unsigned int        cfd, bits;
};

static void fd_ready(unsigned int cfd, unsigned int bits)
{
    lx_broker_call(LX_KLD_OP_DRI_FD_READY, cfd, bits, 0, 0);
}

static void arm_signaled(struct dma_fence *f, struct dma_fence_cb *cb)
{
    struct kdri_arm *a = container_of(cb, struct kdri_arm, cb);
    (void)f;
    fd_ready(a->cfd, a->bits);
    // the callback runs under the fence's lock and the fence may be the last thing it holds: the
    // reference is dropped by the next arm, not here.
    kdri_arm_retire(&a->fence);
    kfree(a);
}

// fences whose reference cannot be dropped in their own callback
static struct dma_fence *g_retired[256];
static unsigned int g_nretired;
static volatile unsigned int g_retire_lock;

void kdri_arm_retire(struct dma_fence **f)
{
    lx_flock(&g_retire_lock);
    if (g_nretired < 256)
        g_retired[g_nretired++] = *f;
    lx_funlock(&g_retire_lock);
}

static void reap_retired(void)
{
    for (;;) {
        struct dma_fence *f = NULL;
        lx_flock(&g_retire_lock);
        if (g_nretired)
            f = g_retired[--g_nretired];
        lx_funlock(&g_retire_lock);
        if (!f)
            return;
        dma_fence_put(f);
    }
}

// tell the kernel once `f` (may be NULL: nothing to wait for) has signaled. takes the reference.
static long arm(struct dma_fence *f, unsigned int cfd, unsigned int bits)
{
    struct kdri_arm *a;
    reap_retired();
    if (!f || dma_fence_is_signaled(f)) {
        dma_fence_put(f);
        fd_ready(cfd, bits);
        return 0;
    }
    a = kzalloc(sizeof(*a), GFP_KERNEL);
    if (!a) {
        dma_fence_put(f);
        return -ENOMEM;
    }
    a->fence = f; a->cfd = cfd; a->bits = bits;
    if (dma_fence_add_callback(f, &a->cb, arm_signaled)) {      // signaled meanwhile
        kfree(a);
        dma_fence_put(f);
        fd_ready(cfd, bits);
    }
    return 0;
}

long kdri_fd_op(struct file *file, int is_sync, unsigned int cfd, unsigned int op,
                unsigned long a0, unsigned long a1, unsigned int stride, unsigned int offset)
{
    struct dma_fence *f = NULL;
    struct dma_buf *db;
    long rc;
    if (is_sync) {
        struct sync_file *sf = file->private_data;
        if (op != LXDRI_FDOP_ARM_READ && op != LXDRI_FDOP_ARM_WRITE)
            return -EINVAL;
        return arm(dma_fence_get(sf->fence), cfd, op);
    }
    db = file->private_data;
    if (!db || db->file != file || !db->resv)
        return -EINVAL;
    switch (op) {
    case LXDRI_FDOP_ARM_READ:       // readable: every writer is done
    case LXDRI_FDOP_ARM_WRITE:      // writable: every reader too
        rc = dma_resv_lock_interruptible(db->resv, NULL);
        if (rc)
            return rc;
        rc = dma_resv_get_singleton(db->resv, op == LXDRI_FDOP_ARM_READ ? DMA_RESV_USAGE_WRITE
                                                                        : DMA_RESV_USAGE_READ, &f);
        dma_resv_unlock(db->resv);
        return rc ? rc : arm(f, cfd, op);
    case LXDRI_FDOP_CPU_READ: {
        // the compositor is about to read the rectangle with the cpu. a client whose gpu work never ends
        // must not hold its worker for ever: after 2 s the picture is taken as it is.
        rc = dma_resv_wait_timeout(db->resv, DMA_RESV_USAGE_WRITE, true, 2 * HZ);
        if (rc < 0)
            return rc;
        if (db->ops->release == drm_gem_dmabuf_release && db->priv) {
            int r = kdri_family_cpu_read(db->priv, (unsigned int)a0, (unsigned int)(a0 >> 32),
                                         (unsigned int)a1, (unsigned int)(a1 >> 32), stride, offset);
            if (r)
                return r;
        }
        rc = dma_buf_begin_cpu_access(db, DMA_FROM_DEVICE);
        if (!rc)
            dma_buf_end_cpu_access(db, DMA_FROM_DEVICE);
        return rc;
    }
    default:
        return -EINVAL;
    }
}
