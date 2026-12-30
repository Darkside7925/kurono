// lx_pm: runtime PM is bookkeeping in the container.
//
// a container has no system suspend and no runtime power states; drivers and
// the i2c/hid cores still call the PM helpers during probe. they report the
// device as active and do nothing, which is the truth.

#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/pm_runtime.h>
#include <linux/pm_wakeup.h>
#include <linux/pm_qos.h>
#include <linux/kobject.h>
#include <linux/stdarg.h>
#include <linux/sprintf.h>
#include <linux/string.h>

void pm_runtime_no_callbacks(struct device *dev) { (void)dev; }

// the status is read by drivers (i2c-designware's isr bails out while the
// device is suspended), so it must follow the calls, not stay zeroed.
int __pm_runtime_set_status(struct device *dev, unsigned int status)
{
    dev->power.runtime_status = status;
    return 0;
}
void __pm_runtime_use_autosuspend(struct device *dev, bool use)
{
    (void)dev; (void)use;
}
void pm_runtime_set_autosuspend_delay(struct device *dev, int delay)
{
    (void)dev; (void)delay;
}
// pm_runtime_barrier: the container's runtime-PM state is just a flag and devices are always
// active, so there is never a transition to wait for. runtime_auto is the autosuspend permission,
// and pci_pm_init forbids it before probe.
int pm_runtime_barrier(struct device *dev)
{
    (void)dev;
    return 0;
}
void pm_runtime_allow(struct device *dev) { dev->power.runtime_auto = true; }
void pm_runtime_forbid(struct device *dev) { dev->power.runtime_auto = false; }
// device_add_disk marks the disk and its ancestors memalloc_noio so a runtime resume cannot
// deadlock on reclaim. the container keeps the same fields and walk, without the hotplug mutex.
static int lx_dev_memalloc_noio(struct device *dev, void *data)
{
    (void)data;
    return dev->power.memalloc_noio;
}

void pm_runtime_set_memalloc_noio(struct device *dev, bool enable)
{
    for (;;) {
        bool enabled;

        spin_lock_irq(&dev->power.lock);
        enabled = dev->power.memalloc_noio;
        dev->power.memalloc_noio = enable;
        spin_unlock_irq(&dev->power.lock);

        if (enabled && enable)
            break;

        dev = dev->parent;
        if (!dev || (!enable &&
            device_for_each_child(dev, NULL, lx_dev_memalloc_noio)))
            break;
    }
}
// drivers/base/power/qos.c: the device PM QoS requests. usbcore's port model
// adds NO_POWER_OFF on every hub port and reads the flags back before it
// powers a port down; the container has no runtime PM at all, so recording
// the request and answering "no flags set" keeps the port model working and
// lets hub power sequencing proceed.
int dev_pm_qos_add_request(struct device *dev, struct dev_pm_qos_request *req,
                           enum dev_pm_qos_req_type type, s32 value)
{
    if (!req)
        return -EINVAL;
    req->dev = dev;
    req->type = type;
    return 0;
}

int dev_pm_qos_remove_request(struct dev_pm_qos_request *req)
{
    if (req)
        req->dev = NULL;
    return 0;
}

enum pm_qos_flags_status dev_pm_qos_flags(struct device *dev, s32 mask)
{
    (void)dev; (void)mask;
    return PM_QOS_FLAGS_NONE;
}

int dev_pm_qos_expose_flags(struct device *dev, s32 value)
{
    (void)dev; (void)value;
    return 0;
}

int dev_pm_qos_expose_latency_tolerance(struct device *dev) { (void)dev; return 0; }
void dev_pm_qos_hide_latency_tolerance(struct device *dev) { (void)dev; }
// disable_depth as upstream tracks it: enable clears the initial depth (set in
// device_initialize), disable adds one, so pm_runtime_enabled() answers the
// same question it would on a real device.
void pm_runtime_enable(struct device *dev)
{
    if (dev->power.disable_depth)
        dev->power.disable_depth--;
}
void __pm_runtime_disable(struct device *dev, bool check_resume)
{
    (void)check_resume;
    dev->power.disable_depth++;
}
void dev_pm_set_wake_irq(struct device *dev, int irq) { (void)dev; (void)irq; }
void dev_pm_clear_wake_irq(struct device *dev) { (void)dev; }
int dev_pm_domain_attach(struct device *dev, bool power_on)
{
    (void)dev; (void)power_on;
    return 0;
}
void dev_pm_domain_detach(struct device *dev, bool power_off)
{
    (void)dev; (void)power_off;
}
void pm_wakeup_dev_event(struct device *dev, unsigned int msec, bool hard)
{
    (void)dev; (void)msec; (void)hard;
}

// no DRM panel follower in the container.
__attribute__((weak)) bool drm_is_panel_follower(struct device *dev)
{
    (void)dev;
    return false;
}

// without CONFIG_ACPI there is no firmware id, so return -ENODEV as upstream does. i2c and hid
// then fall back to their own modalias form. weak, because ACPICA families build the real string.
__attribute__((weak)) int acpi_device_modalias(struct device *dev, char *buf,
                                              int size)
{
    (void)dev; (void)buf; (void)size;
    return -ENODEV;
}

__attribute__((weak)) int acpi_device_uevent_modalias(const struct device *dev,
                                                      struct kobj_uevent_env *env)
{
    (void)dev; (void)env;
    return -ENODEV;
}

// input event entropy stirring is not needed; the container crng is seeded
// from hardware entropy (see lx_os_random).
void add_input_randomness(unsigned int type, unsigned int code,
                          unsigned int value)
{
    (void)type; (void)code; (void)value;
}
// runtime pm: the query + the force pair
// hdac_device.c's snd_hdac_keep_power_up() asks get_if_active while it already
// holds the codec's own in_pm count, so the answer decides whether the regmap
// path powers the codec up first. upstream pm_runtime_get_conditional(): the
// count only moves when runtime PM is enabled and the device is active.
//
int pm_runtime_get_conditional(struct device *dev, bool ign_usage_count)
{
    if (dev->power.disable_depth > 0)
        return -EINVAL;
    if (dev->power.runtime_status != RPM_ACTIVE)
        return 0;
    if (!ign_usage_count && atomic_read(&dev->power.usage_count) == 0)
        return 0;
    atomic_inc(&dev->power.usage_count);
    return 1;
}
int pm_runtime_get_if_active(struct device *dev) { return pm_runtime_get_conditional(dev, true); }
int pm_runtime_get_if_in_use(struct device *dev) { return pm_runtime_get_conditional(dev, false); }

// the system sleep pair: upstream disables runtime PM, runs the driver's own
// runtime_suspend/resume for the device, then re-enables it. A container has
// no system sleep, but a driver calls these from its own suspend/resume hooks
// and expects the callback to run, so the callbacks are honoured. the callback
// lookup is drivers/base/power/runtime.c's __rpm_get_callback() (dev_pm_ops
// member by offset, driver's pm last).
static int (*lx_rpm_callback(struct device *dev, size_t off))(struct device *)
{
    const struct dev_pm_ops *ops;
    int (*cb)(struct device *);

    if (dev->pm_domain)
        ops = &dev->pm_domain->ops;
    else if (dev->type && dev->type->pm)
        ops = dev->type->pm;
    else if (dev->class && dev->class->pm)
        ops = dev->class->pm;
    else if (dev->bus && dev->bus->pm)
        ops = dev->bus->pm;
    else
        ops = NULL;
    cb = ops ? *(int (**)(struct device *))((void *)ops + off) : NULL;
    if (!cb && dev->driver && dev->driver->pm)
        cb = *(int (**)(struct device *))((void *)dev->driver->pm + off);
    return cb;
}

int pm_runtime_force_suspend(struct device *dev)
{
    int (*callback)(struct device *);
    int ret;

    __pm_runtime_disable(dev, false);
    if (pm_runtime_status_suspended(dev))
        return 0;
    callback = lx_rpm_callback(dev, offsetof(struct dev_pm_ops, runtime_suspend));
    ret = callback ? callback(dev) : 0;
    if (ret) {
        pm_runtime_enable(dev);
        return ret;
    }
    dev->power.runtime_status = RPM_SUSPENDED;
    dev->power.needs_force_resume = 1;
    return 0;
}

int pm_runtime_force_resume(struct device *dev)
{
    int (*callback)(struct device *);
    int ret = 0;

    if (!pm_runtime_status_suspended(dev) || !dev->power.needs_force_resume)
        goto out;
    dev->power.runtime_status = RPM_ACTIVE;
    callback = lx_rpm_callback(dev, offsetof(struct dev_pm_ops, runtime_resume));
    ret = callback ? callback(dev) : 0;
    if (ret) {
        dev->power.runtime_status = RPM_SUSPENDED;
        goto out;
    }
    pm_runtime_mark_last_busy(dev);
out:
    dev->power.needs_force_resume = 0;
    pm_runtime_enable(dev);
    return ret;
}

// end of file.
