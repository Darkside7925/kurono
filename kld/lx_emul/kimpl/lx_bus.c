// lx_bus: the minimal driver-core binding the container needs.
//
// lx_device.c creates devices but does not match them to drivers. i2c-core and
// hid-core register a bus and drivers and expect driver_register()/device_add()
// to run the bus match and probe, exactly as drivers/base does. this file
// implements that subset with plain lists; no sysfs, no uevent, no device
// links. probes run without a lock held, since they sleep.

#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/acpi.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/module.h>
#include <linux/sysfs.h>

#include "lx_kshim.h"

struct lx_bus_rec {
    const struct bus_type *bus;
    struct list_head list;
};

struct lx_drv_rec {
    struct device_driver *drv;
    struct list_head list;
};

struct lx_dev_rec {
    struct device *dev;
    struct list_head list;
};

// bus notifier blocks (drivers/base/bus.c: bus->p->bus_notifier). usbcore
// registers one to hook its sysfs files on ADD/DEL; the shim's sysfs is inert,
// but the notifier must exist and run, not abort.
struct lx_busnb_rec {
    const struct bus_type *bus;
    struct notifier_block *nb;
    struct list_head list;
};

static LIST_HEAD(lx_buses);
static LIST_HEAD(lx_drivers);
static LIST_HEAD(lx_devices);
static LIST_HEAD(lx_busnbs);

static void lx_bus_notify(const struct bus_type *bus, unsigned long action,
                          struct device *dev)
{
    struct lx_busnb_rec *r;

    if (!bus)
        return;
    list_for_each_entry(r, &lx_busnbs, list)
        if (r->bus == bus && r->nb->notifier_call)
            r->nb->notifier_call(r->nb, action, dev);
}

int bus_register_notifier(const struct bus_type *bus, struct notifier_block *nb)
{
    struct lx_busnb_rec *r;

    if (!bus || !nb)
        return -EINVAL;
    r = kzalloc(sizeof(*r), GFP_KERNEL);
    if (!r)
        return -ENOMEM;
    r->bus = bus;
    r->nb = nb;
    list_add_tail(&r->list, &lx_busnbs);
    return 0;
}

int bus_unregister_notifier(const struct bus_type *bus, struct notifier_block *nb)
{
    struct lx_busnb_rec *r, *n;

    list_for_each_entry_safe(r, n, &lx_busnbs, list) {
        if (r->bus == bus && r->nb == nb) {
            list_del(&r->list);
            kfree(r);
            return 0;
        }
    }
    return 0;
}

// one module exists in a container: __this_module. the driver core takes a
// reference around a bound driver; it must not fail on the initial zero
// refcount, so this module is always live.
__attribute__((weak)) bool try_module_get(struct module *module)
{
    if (!module || module == &__this_module)
        return true;
    return atomic_inc_not_zero(&module->refcnt) != 0;
}

__attribute__((weak)) void module_put(struct module *module)
{
    if (!module || module == &__this_module)
        return;
    atomic_dec(&module->refcnt);
}

void __module_get(struct module *module)
{
    if (module && module != &__this_module)
        atomic_inc(&module->refcnt);
}

int module_refcount(struct module *module)
{
    return (module && module != &__this_module) ?
           atomic_read(&module->refcnt) : 1;
}

int bus_register(const struct bus_type *bus)
{
    struct lx_bus_rec *r = kzalloc(sizeof(*r), GFP_KERNEL);
    if (!r)
        return -ENOMEM;
    r->bus = bus;
    list_add_tail(&r->list, &lx_buses);
    return 0;
}

void bus_unregister(const struct bus_type *bus)
{
    struct lx_bus_rec *r, *n;
    list_for_each_entry_safe(r, n, &lx_buses, list) {
        if (r->bus == bus) {
            list_del(&r->list);
            kfree(r);
            return;
        }
    }
}

static int lx_try_bind(struct device *dev, struct device_driver *drv)
{
    struct bus_type *bus = dev->bus;
    int ret;

    if (dev->driver || !bus || bus != drv->bus)
        return 0;
    int is_hda = bus->name && !strcmp(bus->name, "hdaudio");
    if (bus->match && !bus->match(dev, drv)) {
        if (is_hda) {
            lx_log("[lx_bus] hda bus match refused dev=");
            lx_log_line(dev_name(dev));
            lx_log("[lx_bus]   driver=");
            lx_log_line(drv->name ? drv->name : "?");
        }
        return 0;
    }
    if (is_hda) {
        lx_log("[lx_bus] hda bus match ok dev=");
        lx_log_line(dev_name(dev));
        lx_log("[lx_bus]   driver=");
        lx_log_line(drv->name ? drv->name : "?");
    }
    dev->driver = drv;
    // drivers/base/dd.c really_probe()/call_driver_probe(): the bus's probe
    // gets the first call and the driver's own probe is the fallback. usb_bus_type
    // and the hdaudio bus have no .probe, so without this a usb_device never runs
    // usb_probe_device() and an hdaudio codec's driver probe never runs.
    if (bus->probe)
        ret = bus->probe(dev);
    else if (drv->probe)
        ret = drv->probe(dev);
    else
        ret = 0;
    if (ret) {
        if (is_hda) {
            lx_log("[lx_bus] hda probe returned -");
            lx_log_u((unsigned long)(-ret));
            lx_log("\n");
        }
        dev->driver = NULL;
        return ret;
    }
    return 0;
}

int driver_register(struct device_driver *drv)
{
    struct lx_drv_rec *r, *n;

    struct lx_dev_rec *d;

    list_for_each_entry(r, &lx_drivers, list)
        if (r->drv == drv)
            return 0;
    r = kzalloc(sizeof(*r), GFP_KERNEL);
    if (!r)
        return -ENOMEM;
    r->drv = drv;
    list_add_tail(&r->list, &lx_drivers);

    list_for_each_entry(d, &lx_devices, list)
        lx_try_bind(d->dev, drv);
    (void)n;

    return 0;
}

void driver_unregister(struct device_driver *drv)
{
    struct lx_drv_rec *r, *n;
    struct lx_dev_rec *d;

    list_for_each_entry(d, &lx_devices, list) {
        if (d->dev->driver == drv && d->dev->bus && d->dev->bus->remove)
            d->dev->bus->remove(d->dev);
        if (d->dev->driver == drv)
            d->dev->driver = NULL;
    }
    list_for_each_entry_safe(r, n, &lx_drivers, list) {
        if (r->drv == drv) {
            list_del(&r->list);
            kfree(r);
            return;
        }
    }
}

int device_add(struct device *dev)
{
    struct lx_drv_rec *r;
    struct lx_dev_rec *d;

    list_for_each_entry(d, &lx_devices, list)
        if (d->dev == dev)
            return 0;
    d = kzalloc(sizeof(*d), GFP_KERNEL);
    if (!d)
        return -ENOMEM;
    d->dev = dev;
    list_add_tail(&d->list, &lx_devices);
    dev->kobj.state_in_sysfs = 1;
    lx_bus_notify(dev->bus, BUS_NOTIFY_ADD_DEVICE, dev);
    lx_log("[lx_device] device_add ");
    lx_log_line(dev_name(dev) ? dev_name(dev) : "?");
    if (dev->bus) {
        list_for_each_entry(r, &lx_drivers, list)
            lx_try_bind(dev, r->drv);
    }
    return 0;
}

// drivers/base/core.c device_rename(): sysfs has no directory to move and the
// name only feeds dev_name(); record it so a later dev_name() reflects the
// rename. it never fails in the container.
int device_rename(struct device *dev, const char *new_name)
{
    if (!dev || !new_name)
        return -EINVAL;
    return dev_set_name(dev, "%s", new_name);
}

void device_del(struct device *dev)
{
    struct lx_dev_rec *d, *n;

    list_for_each_entry(d, &lx_devices, list) {
        if (d->dev != dev)
            continue;
        if (dev->driver && dev->bus && dev->bus->remove)
            dev->bus->remove(dev);
        dev->driver = NULL;
        lx_bus_notify(dev->bus, BUS_NOTIFY_DEL_DEVICE, dev);
        dev->kobj.state_in_sysfs = 0;
        list_del(&d->list);
        kfree(d);
        break;
    }
    (void)n;
}

// drivers/base/bus.c device_reprobe(): drop the current driver and let every
// registered driver match again. hid-core uses it when hid-multitouch is
// registered after a device already bound to hid-generic.
int device_reprobe(struct device *dev)
{
    struct lx_drv_rec *r;

    if (!dev)
        return -EINVAL;
    if (dev->driver && dev->bus && dev->bus->remove)
        dev->bus->remove(dev);
    dev->driver = NULL;
    if (dev->bus) {
        list_for_each_entry(r, &lx_drivers, list)
            lx_try_bind(dev, r->drv);
    }
    return 0;
}

// drivers/base/dd.c device_attach(): bind any registered driver to a device
// that appears without one. usbcore's driver.c calls it after a rebind,
// hda_bind.c's codec_probed() uses its answer to decide whether a codec driver
// matched, so it really runs the bus match and probe (not a constant). returns
// upstream's 1 (a driver is bound) / 0 (none).
int device_attach(struct device *dev)
{
    struct lx_drv_rec *r;

    if (!dev || !dev->bus)
        return 0;
    if (dev->driver)
        return 1;
    list_for_each_entry(r, &lx_drivers, list)
        lx_try_bind(dev, r->drv);
    return dev->driver ? 1 : 0;
}

__attribute__((weak)) int device_register(struct device *dev)
{
    device_initialize(dev);
    return device_add(dev);
}

__attribute__((weak)) void device_unregister(struct device *dev)
{
    device_del(dev);
    put_device(dev);
}

// this binds a device that already points at its driver without running a probe.
// success when a driver is set, -ENODEV otherwise; hwsim has no .probe here.
int device_bind_driver(struct device *dev)
{
    if (!dev)
        return -EINVAL;
    if (!dev->driver)
        return -ENODEV;
    return 0;
}

int bus_for_each_dev(const struct bus_type *bus, struct device *start, void *data,
                     int (*fn)(struct device *dev, void *data))
{
    struct lx_dev_rec *d;
    list_for_each_entry(d, &lx_devices, list) {
        int ret;
        if (d->dev->bus != bus)
            continue;
        if (start && d->dev == start)
            start = NULL;
        if (start)
            continue;
        ret = fn(d->dev, data);
        if (ret)
            return ret;
    }
    return 0;
}

int bus_for_each_drv(const struct bus_type *bus, struct device_driver *start,
                     void *data,
                     int (*fn)(struct device_driver *drv, void *data))
{
    struct lx_drv_rec *r;
    list_for_each_entry(r, &lx_drivers, list) {
        int ret;
        if (r->drv->bus != bus)
            continue;
        if (start && r->drv == start)
            start = NULL;
        if (start)
            continue;
        ret = fn(r->drv, data);
        if (ret)
            return ret;
    }
    return 0;
}

struct device *bus_find_device(const struct bus_type *bus, struct device *start,
                               const void *data,
                               int (*match)(struct device *dev, const void *data))
{
    struct lx_dev_rec *d;
    list_for_each_entry(d, &lx_devices, list) {
        if (d->dev->bus != bus)
            continue;
        if (start && d->dev == start)
            start = NULL;
        if (start)
            continue;
        if (match(d->dev, data))
            return get_device(d->dev);
    }
    return NULL;
}

// drivers/base/dd.c driver_attach(): walk the bus and try to bind every
// device that has no driver yet. hid-core calls it from its own
// __hid_register_driver so a driver registered after the device still binds
// (hid-multitouch after hid-generic); driver_register() does the same for the
// devices registered later.
int driver_attach(const struct device_driver *drv)
{
    struct lx_dev_rec *d;

    if (!drv)
        return -EINVAL;
    list_for_each_entry(d, &lx_devices, list) {
        if (d->dev->driver)
            continue;
        /* upstream's __driver_attach drops every per-device error: probing
         * one device must not stop the walk for the others. */
        lx_try_bind(d->dev, (struct device_driver *)drv);
    }
    return 0;
}

// drivers/base/bus.c bus_rescan_devices(): re-run the driver match for the
// devices on @bus that have no driver. hid-core's hid_bus_type rescan hook
// (the HIDIOCRESCAN ioctl) calls it.
int bus_rescan_devices(const struct bus_type *bus)
{
    struct lx_dev_rec *d;
    struct lx_drv_rec *r;

    if (!bus)
        return -EINVAL;
    list_for_each_entry(d, &lx_devices, list) {
        if (d->dev->bus != bus || d->dev->driver)
            continue;
        list_for_each_entry(r, &lx_drivers, list)
            lx_try_bind(d->dev, r->drv);
    }
    return 0;
}

int device_for_each_child(struct device *parent, void *data,
                          int (*fn)(struct device *dev, void *data))
{
    struct lx_dev_rec *d;
    list_for_each_entry(d, &lx_devices, list) {
        if (d->dev->parent != parent)
            continue;
        if (fn(d->dev, data))
            return 1;
    }
    return 0;
}

// no sysfs in the container: the whole answer set is in lx_sysfs.c now, so
// every family (not only the ones that link this device model) has it.

// drivers/base/core.c: the attribute-group and name-match helpers the imported
// nvmem core calls. add/remove go through the same no-sysfs answer set, so
// they succeed and create nothing. device_match_name is sysfs_streq() upstream;
// a device name never carries a trailing newline, so strcmp is the same test.
//
int device_add_groups(struct device *dev, const struct attribute_group **groups)
{
    return sysfs_create_groups(&dev->kobj, groups);
}

void device_remove_groups(struct device *dev,
                          const struct attribute_group **groups)
{
    sysfs_remove_groups(&dev->kobj, groups);
}

int device_match_name(struct device *dev, const void *name)
{
    return !strcmp(dev_name(dev), name);
}

// devtmpfs is absent; hidraw still creates a class device per node. keep the
// object alive for the caller but never publish a /dev node.
struct device *device_create(const struct class *cls, struct device *parent,
                             dev_t devt, void *drvdata, const char *fmt, ...)
{
    struct device *dev = kzalloc(sizeof(*dev), GFP_KERNEL);
    va_list ap;

    if (!dev)
        return ERR_PTR(-ENOMEM);
    device_initialize(dev);
    dev->class = (struct class *)cls;
    dev->parent = parent;
    dev->devt = devt;
    dev->driver_data = drvdata;
    va_start(ap, fmt);
    kobject_set_name_vargs(&dev->kobj, fmt, ap);
    va_end(ap);
    device_add(dev);
    return dev;
}

// drivers/base/core.c: same as device_create() plus an attribute-group list the
// caller wants on the device. There is no sysfs here, so the groups are unused;
// the TTY core's tty_init() uses this for the /dev/console node.
struct device *device_create_with_groups(const struct class *cls,
                                         struct device *parent, dev_t devt,
                                         void *drvdata,
                                         const struct attribute_group **groups,
                                         const char *fmt, ...)
{
    struct device *dev = kzalloc(sizeof(*dev), GFP_KERNEL);
    va_list ap;

    if (!dev)
        return ERR_PTR(-ENOMEM);
    device_initialize(dev);
    dev->class = (struct class *)cls;
    dev->parent = parent;
    dev->devt = devt;
    dev->driver_data = drvdata;
    dev->groups = groups;
    va_start(ap, fmt);
    kobject_set_name_vargs(&dev->kobj, fmt, ap);
    va_end(ap);
    device_add(dev);
    return dev;
}

int device_create_file(struct device *dev,
                       const struct device_attribute *attr)
{
    (void)dev;
    (void)attr;
    return 0;
}

void device_remove_file(struct device *dev,
                        const struct device_attribute *attr)
{
    (void)dev;
    (void)attr;
}

int device_create_bin_file(struct device *dev,
                           const struct bin_attribute *attr)
{
    (void)dev;
    (void)attr;
    return 0;
}

void device_remove_bin_file(struct device *dev,
                            const struct bin_attribute *attr)
{
    (void)dev;
    (void)attr;
}

void device_destroy(const struct class *cls, dev_t devt)
{
    (void)cls;
    (void)devt;
}

// no ACPI hotplug in the container; the reconfig notifier is bookkeeping.
int acpi_reconfig_notifier_register(struct notifier_block *nb)
{
    (void)nb;
    return 0;
}

int acpi_reconfig_notifier_unregister(struct notifier_block *nb)
{
    (void)nb;
    return 0;
}

#ifndef KLD_ACPI_BUILD
// no ACPI companion is ever attached to a hidsim/upstream-generated device;
// the ACPICA families bind upstream's acpi_match_device_ids instead.
bool acpi_driver_match_device(struct device *dev, const struct device_driver *drv)
{
    (void)dev;
    (void)drv;
    return false;
}
#endif

// class iteration over the recorded devices (power_supply_get_by_name and the
// supply change notifier walk the power_supply class). weak: the drm shim or
// upstream may define their own.
__attribute__((weak)) struct device *class_find_device(const struct class *class,
        const struct device *start, const void *data,
        int (*match)(struct device *, const void *))
{
    struct lx_dev_rec *d;
    int past = start == NULL;

    list_for_each_entry(d, &lx_devices, list) {
        if (!past) {
            if (d->dev == start)
                past = 1;
            continue;
        }
        if (d->dev->class != class)
            continue;
        if (match(d->dev, data)) {
            get_device(d->dev);
            return d->dev;
        }
    }
    return NULL;
}

__attribute__((weak)) int class_for_each_device(const struct class *class,
        const struct device *start, void *data,
        int (*fn)(struct device *, void *))
{
    struct lx_dev_rec *d;
    int past = start == NULL, err = 0;

    list_for_each_entry(d, &lx_devices, list) {
        if (!past) {
            if (d->dev == start)
                past = 1;
            continue;
        }
        if (d->dev->class != class)
            continue;
        err = fn(d->dev, data);
        if (err)
            break;
    }
    return err;
}

// end of file.
