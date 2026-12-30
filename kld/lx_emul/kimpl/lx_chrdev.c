// lx_chrdev: major/minor registration without a /dev tree.
//
// input-core reserves the input major in its init so it can hand out device
// numbers. a container has no devtmpfs and never opens /dev/input/event*; the
// reservation is bookkeeping, so it succeeds and the unregister is a no-op.
// the input core itself is upstream and unchanged.

#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/slab.h>

int register_chrdev_region(dev_t from, unsigned int count, const char *name)
{
    (void)from;
    (void)count;
    (void)name;
    return 0;
}

void unregister_chrdev_region(dev_t from, unsigned int count)
{
    (void)from;
    (void)count;
}

int alloc_chrdev_region(dev_t *dev, unsigned int baseminor, unsigned int count,
                        const char *name)
{
    (void)count;
    (void)name;
    if (dev)
        *dev = MKDEV(240, baseminor);
    return 0;
}

void cdev_init(struct cdev *cdev, const struct file_operations *fops)
{
    memset(cdev, 0, sizeof(*cdev));
    cdev->ops = fops;
    INIT_LIST_HEAD(&cdev->list);
}

int cdev_add(struct cdev *cdev, dev_t dev, unsigned int count)
{
    (void)cdev; (void)dev; (void)count;
    return 0;
}

// fs/char_dev.c: the TTY core allocates a per-device cdev with cdev_alloc()
// and then sets ->ops before cdev_add(). The add itself is bookkeeping here
// (no /dev tree), so a zeroed cdev is all it needs.
struct cdev *cdev_alloc(void)
{
    return kzalloc(sizeof(struct cdev), GFP_KERNEL);
}

void cdev_del(struct cdev *cdev)
{
    (void)cdev;
}

// fs/char_dev.c: register_chrdev()'s out-of-line half. usbcore's
// usb_major_init() reserves USB_MAJOR for the (unreachable here) usbfs device
// nodes; the reservation is bookkeeping like the region helpers above. The drm
// families have their own node table (lx_drm_misc.c's chrdev registry, which
// D5 serves /dev/dri from) and link that one instead.
#ifndef KLD_DRM_OWNS_CHRDEV
int __register_chrdev(unsigned int major, unsigned int baseminor,
                      unsigned int count, const char *name,
                      const struct file_operations *fops)
{
    (void)baseminor; (void)count; (void)name; (void)fops;
    // upstream: 0 when the caller chose the major, else the allocated one.
    return major ? 0 : 254;
}

void __unregister_chrdev(unsigned int major, unsigned int baseminor,
                         unsigned int count, const char *name)
{
    (void)major; (void)baseminor; (void)count; (void)name;
}
#endif /* !KLD_DRM_OWNS_CHRDEV */

// end of file.
