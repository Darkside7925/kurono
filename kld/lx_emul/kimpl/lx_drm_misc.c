// driver-core, sysfs, chrdev and locking edges for drm; real on the container's model.

#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/device/class.h>
#include <linux/fs.h>
#include <linux/workqueue.h>
#include <linux/kthread.h>
#include <linux/ww_mutex.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/sched.h>
#include <linux/interrupt.h>
#include <linux/irq_work.h>
#include <linux/fwnode.h>
#include <linux/property.h>
#include <linux/pci.h>
#include <linux/mm.h>
#include <linux/dma-mapping.h>
#include <linux/scatterlist.h>
#include <linux/i2c.h>
#include <linux/backlight.h>
#include <linux/err.h>
#include <linux/dmi.h>
#include <linux/acpi.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/kobject.h>
#include <linux/debugfs.h>
#include <linux/pid.h>
#include <linux/capability.h>
#include <linux/aperture.h>
#include <video/cmdline.h>
#include <video/nomodeset.h>

#include <linux/sysctl.h>
#include "lx_kshim.h"
#include "lx_broker.h"

// class_create, class_destroy, class_create_file_ns, class_remove_file_ns,
// show_class_attr_string, device_register and device_unregister are in the
// always-compiled lx_device.c. They are generic driver-core calls, and this file is
// built for the drm families only.

// sysfs_emit/sysfs_emit_at/kobject_uevent_env live in lx_corehelpers.c: they
// are generic, and this file is compiled for the drm families only.

// debugfs emulation used by drm_debugfs
// a fake dentry token: nothing in the container walks debugfs.
#ifdef CONFIG_DEBUG_FS
struct dentry *debugfs_create_file(const char *name, umode_t mode, struct dentry *parent,
                                   void *data, const struct file_operations *fops)
{
    (void)name; (void)mode; (void)parent; (void)data; (void)fops;
    return ERR_PTR(-ENODEV);
}
#endif

// sysctl registration is generic (lx_misc.c): scsi_sysctl.c and i915 both call
// it, and lx_misc.c is linked by every family while this file is drm-only.
//

#ifdef CONFIG_DEBUG_FS
void debugfs_create_atomic_t(const char *name, umode_t mode,
                             struct dentry *parent, atomic_t *value)
{
    (void)name; (void)mode; (void)parent; (void)value;
}

struct dentry *debugfs_create_symlink(const char *name, struct dentry *parent,
                                      const char *target)
{
    (void)name; (void)parent; (void)target;
    return ERR_PTR(-ENODEV);
}

struct dentry *debugfs_lookup(const char *name, struct dentry *parent)
{
    (void)name; (void)parent;
    return NULL;
}
#endif

// chrdev registry: the node table that /dev/dri is served from.
#define LX_CHRDEV_MAX 8
struct lx_chrdev {
    bool used;
    unsigned int major, baseminor, count;
    char name[32];
    const struct file_operations *fops;
};
static struct lx_chrdev g_chrdev[LX_CHRDEV_MAX];
static volatile unsigned int g_chrdev_lock;

int __register_chrdev(unsigned int major, unsigned int baseminor, unsigned int count,
                      const char *name, const struct file_operations *fops)
{
    lx_flock(&g_chrdev_lock);
    for (int i = 0; i < LX_CHRDEV_MAX; i++) {
        if (!g_chrdev[i].used) {
            g_chrdev[i].used = true;
            g_chrdev[i].major = major;
            g_chrdev[i].baseminor = baseminor;
            g_chrdev[i].count = count;
            g_chrdev[i].fops = fops;
            int n = 0;
            while (name && name[n] && n < 31) { g_chrdev[i].name[n] = name[n]; n++; }
            g_chrdev[i].name[n] = 0;
            lx_funlock(&g_chrdev_lock);
            lx_log("[lx_drm_misc] chrdev ");
            lx_log(g_chrdev[i].name);
            lx_log(" major ");
            lx_log_u(major);
            lx_log(" registered\n");
            return major ? (int)major : 254;
        }
    }
    lx_funlock(&g_chrdev_lock);
    return -EBUSY;
}

void __unregister_chrdev(unsigned int major, unsigned int baseminor, unsigned int count,
                         const char *name)
{
    (void)baseminor; (void)name;
    lx_flock(&g_chrdev_lock);
    for (int i = 0; i < LX_CHRDEV_MAX; i++)
        if (g_chrdev[i].used && g_chrdev[i].major == major) {
            g_chrdev[i].used = false;
            break;
        }
    lx_funlock(&g_chrdev_lock);
    (void)count;
}

// capability / module bookkeeping
// the container is the display owner it was granted by the broker; the DRM
// master checks only ever ask about the container's own file.
bool capable(int cap)
{
    // while serving a userspace request the caller's uid decides (kdrm_uapi.c)
    extern int kdri_caller_euid(void) __attribute__((weak));
    if (kdri_caller_euid && kdri_caller_euid() >= 0)
        return kdri_caller_euid() == 0;
    return cap == CAP_SYS_ADMIN || cap == CAP_SYS_NICE || cap == CAP_SYS_RAWIO;
}

// the crypto container's shim also defines these three; this family has no
// CRYPTOLIB, so it owns them only when the build says so.
#ifdef KLD_DRM_OWNS_MODULE_OPS
bool try_module_get(struct module *module)
{
    (void)module;
    return true;   // every "module" is statically linked into this container
}

void module_put(struct module *module)
{
    (void)module;
}

#endif

// pids: moved to lx_pid.c (every family, not only the DRM containers, needs
// put_pid/get_task_pid: the sound pcm stores the opener's pid).

// ACPI bus type registration: no ACPI device list in the container
int register_acpi_bus_type(struct acpi_bus_type *type)
{
    (void)type;
    return 0;
}

int unregister_acpi_bus_type(struct acpi_bus_type *type)
{
    (void)type;
    return 0;
}

// aperture removal: the broker grant means this device is ours
int aperture_remove_conflicting_devices(resource_size_t base, resource_size_t size,
                                        const char *name)
{
    lx_log("[lx_drm_misc] aperture ");
    lx_log(name ? name : "?");
    lx_log(" base ");
    lx_log_hex((unsigned long)base);
    lx_log(" size ");
    lx_log_u((unsigned long)size);
    lx_log(": no conflicting framebuffer in the container\n");
    return 0;
}

int aperture_remove_conflicting_pci_devices(struct pci_dev *pdev, const char *name)
{
    (void)pdev;
    return aperture_remove_conflicting_devices(0, 0, name);
}

int devm_aperture_acquire_for_platform_device(struct platform_device *pdev,
                                              resource_size_t base, resource_size_t size)
{
    (void)pdev;
    return aperture_remove_conflicting_devices(base, size, "platform");
}

// firmware / device tree / backlight edges
struct fwnode_handle *__dev_fwnode(struct device *dev)
{
    (void)dev;
    return NULL;   // no fwnode/OF graph in the container
}

const struct dmi_system_id *dmi_first_match(const struct dmi_system_id *list)
{
    (void)list;
    return NULL;   // the shim has DMI strings but no dmi_system_id table
}

struct backlight_device *devm_of_find_backlight(struct device *dev)
{
    (void)dev;
    return NULL;   // no backlight class device in the container
}

bool video_firmware_drivers_only(void)
{
    return false;
}

const char *video_get_options(const char *name)
{
    (void)name;
    return NULL;   // no video= options in the container's kernel cmdline
}

// dev_err_probe lives in lx_corehelpers.c (generic driver-core helper).

const char *kstrdup_const(const char *s, gfp_t gfp)
{
    return s ? kstrdup(s, gfp) : NULL;
}

// locking: ww_mutex on the shim's futex mutex with wait/die deadlock avoidance.
// every reservation lock is one ww class and a submit locks its buffers in the
// program's order; when a newer transaction asks for a lock held by an older one
// it must get -EDEADLK so it can release everything and retry slow.
static int ww_ctx_younger(const struct ww_acquire_ctx *a, const struct ww_acquire_ctx *b)
{
    return (signed long)(a->stamp - b->stamp) > 0;
}

int ww_mutex_lock(struct ww_mutex *lock, struct ww_acquire_ctx *ctx)
{
    if (ctx && lock->ctx == ctx)
        return -EALREADY;
    if (!ctx) {
        mutex_lock(&lock->base);
        lock->ctx = NULL;
        return 0;
    }
    if (ctx->acquired == 0) {
        mutex_lock(&lock->base);
        lock->ctx = ctx;
        ctx->acquired++;
        return 0;
    }
    for (int spins = 0;; spins++) {
        if (mutex_trylock(&lock->base)) {
            lock->ctx = ctx;
            ctx->acquired++;
            return 0;
        }
        struct ww_acquire_ctx *hold = __atomic_load_n(&lock->ctx, __ATOMIC_ACQUIRE);
        if (hold && hold != ctx && ww_ctx_younger(ctx, hold))
            return -EDEADLK;
        if (spins < 64)
            __asm__ __volatile__("pause" ::: "memory");
        else
            lx_os_yield();
    }
}

int ww_mutex_lock_interruptible(struct ww_mutex *lock, struct ww_acquire_ctx *ctx)
{
    return ww_mutex_lock(lock, ctx);
}

int ww_mutex_trylock(struct ww_mutex *lock, struct ww_acquire_ctx *ctx)
{
    if (ctx && lock->ctx == ctx)
        return 0;
    if (!mutex_trylock(&lock->base))
        return 0;
    lock->ctx = ctx;
    if (ctx)
        ctx->acquired++;
    return 1;
}

void ww_mutex_unlock(struct ww_mutex *lock)
{
    struct ww_acquire_ctx *ctx = lock->ctx;
    lock->ctx = NULL;
    if (ctx && ctx->acquired)
        ctx->acquired--;
    mutex_unlock(&lock->base);
}

int atomic_dec_and_mutex_lock(atomic_t *cnt, struct mutex *lock)
{
    if (atomic_dec_and_test(cnt)) {
        mutex_lock(lock);
        return 1;
    }
    return 0;
}

// legacy vga port i/o via the broker (asm/io.h override)
void lx_drm_port_out(unsigned int port, unsigned int width, unsigned int val)
{
    // a negative return means the broker refused (EINVAL/EPERM) or deliberately
    // did not route the access (KLD_ENOROUTE); the kernel logs the one
    // not-routed line per container, so the shim just drops the write.
    (void)lx_broker_call(LX_KLD_OP_PORT_OUT, port, width, val, 0);
}

unsigned int lx_drm_port_in(unsigned int port, unsigned int width)
{
    long r = lx_broker_call(LX_KLD_OP_PORT_IN, port, width, 0, 0);
    return r < 0 ? 0xffu : (unsigned int)r;
}

// irq work / scheduling helpers
// irq_work runs deferred like the kernel's: i915 calls it under rq->lock
// (fence enable signaling) and the callback takes that lock itself, so
// running it inline deadlocks. A dedicated thread runs queued works; sync
// waits for the claimed bit to clear.
#include <linux/llist.h>
static struct llist_head lx_iw_head = LLIST_HEAD_INIT(lx_iw_head);
static volatile unsigned int lx_iw_kick;
static struct lx_task *lx_iw_task;
static volatile unsigned int lx_iw_glock;

static int lx_iw_thread(void *arg)
{
    (void)arg;
    for (;;) {
        unsigned int k = __atomic_load_n(&lx_iw_kick, __ATOMIC_ACQUIRE);
        struct llist_node *n = llist_del_all(&lx_iw_head);
        if (!n) {
            lx_os_futex_wait(&lx_iw_kick, k, -1);
            continue;
        }
        // reverse so callbacks run in queue order
        struct llist_node *rev = NULL, *next;
        while (n) {
            next = n->next;
            n->next = rev;
            rev = n;
            n = next;
        }
        for (n = rev; n; n = next) {
            next = n->next;
            struct irq_work *w = container_of(n, struct irq_work, node.llist);
            // as kernel/irq_work.c: pending goes before the callback, so a queue
            // call from inside it runs the work once more. busy goes after it,
            // unless the work was queued again.
            int fl = atomic_read(&w->node.a_flags) & ~IRQ_WORK_PENDING;
            atomic_set(&w->node.a_flags, fl);
            smp_mb();
            if (w->func)
                w->func(w);
            (void)atomic_cmpxchg(&w->node.a_flags, fl, fl & ~IRQ_WORK_BUSY);
        }
    }
    return 0;
}

bool irq_work_queue(struct irq_work *work)
{
    if (!work || !work->func)
        return false;
    if (atomic_fetch_or(IRQ_WORK_CLAIMED, &work->node.a_flags) & IRQ_WORK_PENDING)
        return false;
    lx_flock(&lx_iw_glock);
    if (!lx_iw_task) {
        lx_iw_task = lx_task_spawn("kld-irqwork", lx_iw_thread, NULL);
        if (!lx_iw_task) {
            lx_funlock(&lx_iw_glock);
            atomic_andnot(IRQ_WORK_CLAIMED, &work->node.a_flags);
            return false;
        }
    }
    lx_funlock(&lx_iw_glock);
    llist_add(&work->node.llist, &lx_iw_head);
    __atomic_fetch_add(&lx_iw_kick, 1, __ATOMIC_RELEASE);
    lx_os_futex_wake(&lx_iw_kick, 0x7fffffff);
    return true;
}

void irq_work_sync(struct irq_work *work)
{
    if (!work)
        return;
    while (atomic_read(&work->node.a_flags) & IRQ_WORK_BUSY) {
        if (lx_current() == lx_iw_task)
            return;
        lx_os_sleep_ns(100000ull);
    }
}

void sched_set_fifo(struct task_struct *p)
{
    (void)p;
    // no rt priority model in the shim scheduler; ordering is cooperatively
    // driven by the caller's wait, which is what the driver wants.
}

// dma_map_sgtable moved to lx_dma.c: it is the shared DMA bottom layer, and
// iwlwifi (not only drm) calls it. dma_max_mapping_size lives there too now -
// a DRM-only copy is a duplicate-symbol link error for the drm families once
// the shared dma layer provides it.

// end of file.
