// virtio_gpu_cpu.c - a virgl resource lives on the host; its guest pages hold the picture only after a
// TRANSFER_FROM_HOST. Mesa's own maps do that, a compositor that reads the shared pages needs it done for
// it. same command, objects and fence as virtio_gpu_transfer_from_host_ioctl, in context 0.
#include <linux/kernel.h>
#include <linux/dma-fence.h>
#include <drm/drm_file.h>
#include "../../third_party/linux-6.12.99/drivers/gpu/drm/virtio/virtgpu_drv.h"

int kdri_family_cpu_read(struct drm_gem_object *obj, unsigned int x, unsigned int y,
                         unsigned int w, unsigned int h, unsigned int stride, unsigned int offset)
{
    struct virtio_gpu_device *vgdev = obj->dev->dev_private;
    struct virtio_gpu_object *bo = gem_to_virtio_gpu_obj(obj);
    struct virtio_gpu_object_array *objs;
    struct virtio_gpu_fence *fence;
    struct drm_virtgpu_3d_box box = { .x = x, .y = y, .w = w, .h = h, .d = 1 };
    long rc;
    if (!vgdev->has_virgl_3d || bo->dumb || bo->host3d_blob || bo->guest_blob)
        return 0;                // the pages are the picture
    objs = virtio_gpu_array_alloc(1);
    if (!objs)
        return -ENOMEM;
    drm_gem_object_get(obj);
    virtio_gpu_array_add_obj(objs, obj);
    drm_gem_object_put(obj);     // the array holds its own
    rc = virtio_gpu_array_lock_resv(objs);
    if (rc) {
        virtio_gpu_array_put_free(objs);
        return rc;
    }
    fence = virtio_gpu_fence_alloc(vgdev, vgdev->fence_drv.context, 0);
    if (!fence) {
        virtio_gpu_array_unlock_resv(objs);
        virtio_gpu_array_put_free(objs);
        return -ENOMEM;
    }
    // the host wants where the box starts in the pages, like the ioctl's offset
    virtio_gpu_cmd_transfer_from_host_3d(vgdev, 0, (u64)offset + (u64)y * stride + (u64)x * 4, 0, 0, 0, &box, objs, fence);
    virtio_gpu_notify(vgdev);
    rc = dma_fence_wait_timeout(&fence->f, true, 2 * HZ);
    dma_fence_put(&fence->f);
    return rc < 0 ? rc : rc == 0 ? -ETIMEDOUT : 0;
}
