// what the 6.18 tree asks for and 6.12.99 did not, plus the few services only nouveau
// wants. empty for every family that builds from the default tree. a service the
// container does not have answers with the error a kernel without that hardware or option gives.
#ifdef KLD_LX618
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/workqueue.h>
#include <linux/hrtimer.h>
#include <linux/file_ref.h>
#include <linux/acpi.h>
#include <acpi/video.h>
#include <linux/wmi.h>
#include <linux/pci.h>
#include <linux/iommu.h>
#include <linux/backlight.h>
#include <linux/dma-mapping.h>
#include <linux/crc32.h>
#include <linux/uaccess.h>
#include <linux/shmem_fs.h>
#include <linux/swap.h>
#include <linux/pagemap.h>
#include <linux/power_supply.h>
#include <linux/reboot.h>
#include <linux/property.h>
#include <linux/gpio/consumer.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_wakeirq.h>
#include <linux/uio.h>
#include <linux/i2c.h>
#include <linux/dcache.h>
#include <linux/dma-resv.h>
#include <drm/drm_gem.h>
#include "lx_kshim.h"

// the shim's tasks belong to lx_sched.c, which frees them itself.
void __put_task_struct_rcu_cb(struct rcu_head *rhp) { (void)rhp; }

// no network stack in a gpu container (lx_main.c calls both).
void lx_net_bringup_all(void) { }
void lx_net_stats_log(void) { }

// lib/file_ref.c: the put that saw the count fall to "no reference".
bool __file_ref_put(file_ref_t *ref, unsigned long cnt)
{
    if (cnt == FILE_REF_NOREF)
        return atomic_long_try_cmpxchg_release(&ref->refcnt, &cnt, FILE_REF_DEAD);
    lx_log("[lx_618] file reference put too often\n");
    atomic_long_set(&ref->refcnt, FILE_REF_DEAD);
    return false;
}

// kernel/time/hrtimer.c: the init + function pair 6.18 merged.
extern void lx_hrtimer_init618(struct hrtimer *timer, clockid_t clock, enum hrtimer_mode mode);
void hrtimer_setup(struct hrtimer *timer, enum hrtimer_restart (*function)(struct hrtimer *),
                   clockid_t clock_id, enum hrtimer_mode mode)
{
    memset(timer, 0, sizeof(*timer));
    lx_hrtimer_init618(timer, clock_id, mode);
    ACCESS_PRIVATE(timer, function) = function;
}
ktime_t hrtimer_cb_get_time(const struct hrtimer *timer)
{
    (void)timer;
    return (ktime_t)lx_mono_ns();
}
int schedule_hrtimeout(ktime_t *expires, const enum hrtimer_mode mode)
{
    s64 left;
    if (!expires) {
        schedule();
        return -EINTR;
    }
    left = *expires - ((mode & HRTIMER_MODE_REL) ? 0 : (s64)lx_mono_ns());
    if (left <= 0) {
        __set_current_state(TASK_RUNNING);
        return 0;
    }
    return schedule_timeout((long)div_u64((u64)left, NSEC_PER_SEC / HZ) + 1) ? -EINTR : 0;
}

// disable = cancel and refuse later queueing; the shim keeps no disable count,
// so the work's function is parked on a no-op, which has the same effect for the
// teardown paths that use it (nothing in nouveau enables it again).
static void lx_work_nop(struct work_struct *work) { (void)work; }
bool disable_work_sync(struct work_struct *work)
{
    bool was = cancel_work_sync(work);
    WRITE_ONCE(work->func, lx_work_nop);
    return was;
}

// lib/crc/crc32-main.c, bitwise form (small headers only).
u32 crc32_le(u32 crc, const void *p, size_t len)
{
    const u8 *b = p;
    while (len--) {
        crc ^= *b++;
        for (int i = 0; i < 8; i++)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
    }
    return crc;
}

// mm/util.c
char *kstrndup(const char *s, size_t max, gfp_t gfp)
{
    size_t len;
    char *p;
    if (!s)
        return NULL;
    len = strnlen(s, max);
    p = kmalloc(len + 1, gfp);
    if (p) {
        memcpy(p, s, len);
        p[len] = 0;
    }
    return p;
}
void *kvrealloc_node_align_noprof(const void *p, size_t size, unsigned long align,
                                  gfp_t flags, int nid)
{
    return krealloc_node_align_noprof(p, size, align, flags, nid);
}

// mm/slub.c sheaves (maple tree): a filled array the caller takes objects from
// without a fresh allocation.
struct slab_sheaf { unsigned int size, cap; void *obj[]; };
struct slab_sheaf *kmem_cache_prefill_sheaf(struct kmem_cache *s, gfp_t gfp, unsigned int size)
{
    unsigned int cap = max(size, 32u);
    struct slab_sheaf *sh = kzalloc(struct_size(sh, obj, cap), gfp);
    if (!sh)
        return NULL;
    sh->cap = cap;
    if (kmem_cache_refill_sheaf(s, gfp, &sh, size)) {
        kmem_cache_return_sheaf(s, gfp, sh);
        return NULL;
    }
    return sh;
}
int kmem_cache_refill_sheaf(struct kmem_cache *s, gfp_t gfp, struct slab_sheaf **shp, unsigned int size)
{
    struct slab_sheaf *sh = *shp;
    if (size > sh->cap) {
        struct slab_sheaf *n = krealloc(sh, struct_size(sh, obj, size), gfp);
        if (!n)
            return -ENOMEM;
        n->cap = size;
        *shp = sh = n;
    }
    while (sh->size < size) {
        void *o = kmem_cache_alloc(s, gfp);
        if (!o)
            return -ENOMEM;
        sh->obj[sh->size++] = o;
    }
    return 0;
}
void *kmem_cache_alloc_from_sheaf_noprof(struct kmem_cache *s, gfp_t gfp, struct slab_sheaf *sh)
{
    void *o;
    (void)s;
    if (!sh->size)
        return NULL;
    o = sh->obj[--sh->size];
    if (gfp & __GFP_ZERO)
        memset(o, 0, kmem_cache_size(s));
    return o;
}
unsigned int kmem_cache_sheaf_size(struct slab_sheaf *sh) { return sh->size; }
void kmem_cache_return_sheaf(struct kmem_cache *s, gfp_t gfp, struct slab_sheaf *sh)
{
    (void)gfp;
    while (sh->size)
        kmem_cache_free(s, sh->obj[--sh->size]);
    kfree(sh);
}

// kernel/dma/mapping.c: pages the cpu sees cached. x86 dma is coherent, so the
// arena's pages and their bus address are all there is to it.
struct page *dma_alloc_pages(struct device *dev, size_t size, dma_addr_t *handle,
                             enum dma_data_direction dir, gfp_t gfp)
{
    struct page *page = alloc_pages(gfp | __GFP_ZERO, get_order(size));
    if (!page)
        return NULL;
    *handle = dma_map_page(dev, page, 0, size, dir);
    if (dma_mapping_error(dev, *handle)) {
        __free_pages(page, get_order(size));
        return NULL;
    }
    return page;
}
void dma_free_pages(struct device *dev, size_t size, struct page *page,
                    dma_addr_t handle, enum dma_data_direction dir)
{
    dma_unmap_page(dev, handle, size, dir);
    __free_pages(page, get_order(size));
}

// ttm's swap-out needs a memory shrinker and page cache writeback; the container
// has neither, so ttm keeps the pages.
struct page *shmem_read_mapping_page_gfp(struct address_space *mapping, pgoff_t index, gfp_t gfp)
{
    struct folio *f = shmem_read_folio_gfp(mapping, index, gfp);
    return IS_ERR(f) ? ERR_CAST(f) : folio_file_page(f, index);
}
int shmem_writeout(struct folio *folio, struct swap_iocb **plug, struct list_head *list)
{
    (void)folio; (void)plug; (void)list;
    return -EOPNOTSUPP;
}
bool folio_clear_dirty_for_io(struct folio *folio) { (void)folio; return false; }
void __folio_lock(struct folio *folio) { (void)folio; }
void folio_unlock(struct folio *folio) { clear_bit(PG_locked, folio_flags(folio, 0)); }
void __vma_start_write(struct vm_area_struct *vma, unsigned int seq) { (void)vma; (void)seq; }
ssize_t iov_iter_extract_pages(struct iov_iter *i, struct page ***pages, size_t maxsize,
                               unsigned int maxpages, iov_iter_extraction_t flags, size_t *offset0)
{
    (void)i; (void)pages; (void)maxsize; (void)maxpages; (void)flags; (void)offset0;
    return -EOPNOTSUPP;
}

// 6.18's drm core pins only from the prime path; kdrm_uapi.c wants the older
// entry. nouveau's pin hook expects the reservation held.
int drm_gem_pin(struct drm_gem_object *obj)
{
    int rc;
    if (!obj->funcs->pin)
        return 0;
    dma_resv_lock(obj->resv, NULL);
    rc = obj->funcs->pin(obj);
    dma_resv_unlock(obj->resv);
    return rc;
}
void drm_gem_unpin(struct drm_gem_object *obj)
{
    if (!obj->funcs->unpin)
        return;
    dma_resv_lock(obj->resv, NULL);
    obj->funcs->unpin(obj);
    dma_resv_unlock(obj->resv);
}

// names of files: there is no mount tree to walk.
char *d_path(const struct path *path, char *buf, int len)
{ (void)path; (void)buf; (void)len; return ERR_PTR(-ENOENT); }
char *__d_path(const struct path *path, const struct path *root, char *buf, int len)
{ (void)path; (void)root; (void)buf; (void)len; return ERR_PTR(-ENOENT); }
char *dentry_path(const struct dentry *d, char *buf, int len)
{ (void)d; (void)buf; (void)len; return ERR_PTR(-ENOENT); }
char *file_path(struct file *f, char *buf, int len)
{ (void)f; (void)buf; (void)len; return ERR_PTR(-ENOENT); }
char *dynamic_dname(char *buf, int len, const char *fmt, ...)
{ (void)buf; (void)len; (void)fmt; return ERR_PTR(-ENOENT); }

// acpi: the kernel owns the tables (kld-acpi runs the aml). the pci device has no
// companion here, so nouveau's gsp code skips its _dsm calls; these are the
// answers of a method that does not exist.
bool acpi_check_dsm(acpi_handle h, const guid_t *guid, u64 rev, u64 funcs)
{ (void)h; (void)guid; (void)rev; (void)funcs; return false; }
acpi_status acpi_evaluate_integer(acpi_handle h, acpi_string path,
                                  struct acpi_object_list *args, unsigned long long *data)
{ (void)h; (void)path; (void)args; (void)data; return AE_NOT_FOUND; }
acpi_status acpi_evaluate_object(acpi_handle h, acpi_string path,
                                 struct acpi_object_list *args, struct acpi_buffer *ret)
{ (void)h; (void)path; (void)args; (void)ret; return AE_NOT_FOUND; }
acpi_status acpi_get_handle(acpi_handle parent, const char *path, acpi_handle *ret)
{ (void)parent; (void)path; (void)ret; return AE_NOT_FOUND; }
acpi_status acpi_get_next_object(acpi_object_type type, acpi_handle parent,
                                 acpi_handle child, acpi_handle *out)
{ (void)type; (void)parent; (void)child; (void)out; return AE_NOT_FOUND; }
const char *acpi_format_exception(acpi_status s) { (void)s; return "no acpi in the container"; }
bool acpi_has_method(acpi_handle h, char *name) { (void)h; (void)name; return false; }
void acpi_handle_printk(const char *level, acpi_handle h, const char *fmt, ...)
{ (void)level; (void)h; (void)fmt; }
int acpi_lid_open(void) { return -ENODEV; }
int acpi_video_get_edid(struct acpi_device *d, int type, int id, void **edid)
{ (void)d; (void)type; (void)id; (void)edid; return -ENODEV; }
bool wmi_has_guid(const char *guid) { (void)guid; return false; }
acpi_status wmi_evaluate_method(const char *guid, u8 inst, u32 method,
                                const struct acpi_buffer *in, struct acpi_buffer *out)
{ (void)guid; (void)inst; (void)method; (void)in; (void)out; return AE_NOT_FOUND; }

// the expansion rom bar is not granted; the vbios comes from the card's prom
// window in bar 0 instead.
int pci_enable_rom(struct pci_dev *pdev) { (void)pdev; return -EIO; }
void pci_disable_rom(struct pci_dev *pdev) { (void)pdev; }
void __iomem *pci_map_rom(struct pci_dev *pdev, size_t *size) { (void)pdev; *size = 0; return NULL; }
void pci_unmap_rom(struct pci_dev *pdev, void __iomem *rom) { (void)pdev; (void)rom; }
void pci_ignore_hotplug(struct pci_dev *dev) { dev->ignore_hotplug = 1; }
bool video_is_primary_device(struct device *dev) { (void)dev; return false; }

int iommu_map(struct iommu_domain *d, unsigned long iova, phys_addr_t pa, size_t size, int prot, gfp_t gfp)
{ (void)d; (void)iova; (void)pa; (void)size; (void)prot; (void)gfp; return -ENODEV; }
size_t iommu_unmap(struct iommu_domain *d, unsigned long iova, size_t size)
{ (void)d; (void)iova; (void)size; return 0; }

struct backlight_device *devm_backlight_device_register(struct device *dev, const char *name,
    struct device *parent, void *data, const struct backlight_ops *ops,
    const struct backlight_properties *props)
{ (void)dev; (void)name; (void)parent; (void)data; (void)ops; (void)props; return ERR_PTR(-ENODEV); }
int power_supply_is_system_supplied(void) { return -ENOSYS; }
void orderly_poweroff(bool force)
{
    (void)force;
    // a container cannot switch the machine off. the card has its own limit.
    lx_log("[lx_618] the driver asked for a thermal power off: not available\n");
}

// what the i2c core asks about a client's wiring: none is described here.
bool fwnode_device_is_available(const struct fwnode_handle *f) { (void)f; return false; }
struct fwnode_handle *fwnode_find_reference(const struct fwnode_handle *f, const char *n, unsigned int i)
{ (void)f; (void)n; (void)i; return ERR_PTR(-ENOENT); }
int fwnode_irq_get_byname(const struct fwnode_handle *f, const char *n) { (void)f; (void)n; return -EINVAL; }
int gpiod_direction_output(struct gpio_desc *d, int v) { (void)d; (void)v; return -ENODEV; }
int gpiod_get_direction(struct gpio_desc *d) { (void)d; return -ENODEV; }
int gpiod_get_value_cansleep(const struct gpio_desc *d) { (void)d; return -ENODEV; }
struct pinctrl_state *pinctrl_lookup_state(struct pinctrl *p, const char *n)
{ (void)p; (void)n; return ERR_PTR(-ENODEV); }
int pinctrl_select_state(struct pinctrl *p, struct pinctrl_state *s) { (void)p; (void)s; return -ENODEV; }
int dev_pm_set_dedicated_wake_irq(struct device *dev, int irq) { (void)dev; (void)irq; return -ENODEV; }
int i2c_acpi_get_irq(struct i2c_client *c, bool *wake) { (void)c; (void)wake; return -ENOENT; }
bool i2c_acpi_waive_d0_probe(struct device *dev) { (void)dev; return false; }
#endif
// end of file.
