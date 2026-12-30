// this provides the acpi power pieces the linux drivers call. it is poll-only, so
// notification handlers do nothing and the drivers re-read when asked.

#include <linux/kernel.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/acpi.h>
#include <linux/device.h>
#include <linux/ctype.h>
#include <linux/dmi.h>
#include <linux/suspend.h>
#include <linux/kobject.h>
#include <linux/pm_wakeup.h>
#include <linux/fwnode.h>
#include <linux/property.h>
#include <linux/power_supply.h>
#include <linux/sysfs.h>
#include <linux/platform_device.h>
#include <linux/err.h>

#include "lx_acpi.h"
#include "lx_kshim.h"

// acpi_bus_register_driver: bind to every present matching namespace device
struct lx_pw_bound {
    struct acpi_driver *drv;
    struct acpi_device *adev;
};

static struct lx_pw_bound lx_pw_bound[8];
static int lx_pw_nbound;

struct lx_pw_walk {
    struct acpi_driver *drv;
    int added;
};

static acpi_status lx_pw_walk_cb(acpi_handle h, u32 level, void *ctx, void **ret)
{
    struct lx_pw_walk *w = ctx;
    struct acpi_device *adev;
    int rc;

    (void)level;
    (void)ret;
    adev = acpi_fetch_acpi_dev(h);
    // the companion was created (and its _STA read) before the EC's _REG ran:
    // with ECAV still 0 the battery's _STA fails. read it again now.
    if (adev)
        acpi_bus_get_status(adev);
    if (!adev || !acpi_device_is_present(adev))
        return AE_OK;
    if (acpi_match_device_ids(adev, w->drv->ids))
        return AE_OK;
    if (lx_pw_nbound >= 8 || !w->drv->ops.add)
        return AE_OK;
    rc = w->drv->ops.add(adev);
    lx_log("[kld-power] ");
    lx_log(w->drv->name);
    lx_log(" add ");
    lx_log(acpi_device_bid(adev));
    lx_log(" rc=");
    lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
    lx_log("\n");
    if (rc)
        return AE_OK;
    lx_pw_bound[lx_pw_nbound].drv = w->drv;
    lx_pw_bound[lx_pw_nbound].adev = adev;
    lx_pw_nbound++;
    w->added++;
    return AE_OK;
}

int __acpi_bus_register_driver(struct acpi_driver *driver, struct module *owner)
{
    struct lx_pw_walk w = { .drv = driver, .added = 0 };

    (void)owner;
    if (!driver || !driver->ids)
        return -EINVAL;
    acpi_walk_namespace(ACPI_TYPE_DEVICE, ACPI_ROOT_OBJECT, 32, lx_pw_walk_cb,
                        NULL, &w, NULL);
    lx_log("[kld-power] register ");
    lx_log(driver->name);
    lx_log(": devices bound ");
    lx_log_u((unsigned long)w.added);
    lx_log("\n");
    return 0;   // like acpi_bus_register_driver: success even with no device
}

void acpi_bus_unregister_driver(struct acpi_driver *driver)
{
    for (int i = 0; i < lx_pw_nbound; i++) {
        if (lx_pw_bound[i].drv != driver || !lx_pw_bound[i].adev)
            continue;
        if (driver->ops.remove)
            driver->ops.remove(lx_pw_bound[i].adev);
        lx_pw_bound[i].adev = NULL;
    }
}

// notify handlers are only REMEMBERED: no event ever arrives. the translator's
// poll round calls them by hand (lx_acpi_power_notify), as an event would have:
// battery.c and ac.c then re-evaluate _BST/_BIX/_PSR and register or drop their
// supply. no hardware event is involved.
static struct {
    struct acpi_device *adev;
    acpi_notify_handler fn;
    void *ctx;
} lx_pw_nh[8];

int lx_acpi_power_notify(const char *bid, u32 event)
{
    for (int i = 0; i < 8; i++) {
        if (!lx_pw_nh[i].adev || strcmp(acpi_device_bid(lx_pw_nh[i].adev), bid))
            continue;
        lx_pw_nh[i].fn(lx_pw_nh[i].adev->handle, event, lx_pw_nh[i].ctx);
        return 0;
    }
    return -ENODEV;
}

int acpi_dev_install_notify_handler(struct acpi_device *adev, u32 handler_type,
                                    acpi_notify_handler handler, void *context)
{
    (void)handler_type;
    for (int i = 0; i < 8; i++) {
        if (lx_pw_nh[i].adev)
            continue;
        lx_pw_nh[i].adev = adev;
        lx_pw_nh[i].fn = handler;
        lx_pw_nh[i].ctx = context;
        return 0;
    }
    return -ENOMEM;
}

void acpi_dev_remove_notify_handler(struct acpi_device *adev, u32 handler_type,
                                    acpi_notify_handler handler)
{
    (void)handler_type;
    for (int i = 0; i < 8; i++)
        if (lx_pw_nh[i].adev == adev && lx_pw_nh[i].fn == handler)
            lx_pw_nh[i].adev = NULL;
}

int register_acpi_notifier(struct notifier_block *nb) { (void)nb; return 0; }
int unregister_acpi_notifier(struct notifier_block *nb) { (void)nb; return 0; }
int acpi_notifier_call_chain(struct acpi_device *dev, u32 type, u32 data)
{
    (void)dev; (void)type; (void)data;
    return 0;
}
int acpi_bus_generate_netlink_event(const char *c, const char *b, u8 t, int d)
{
    (void)c; (void)b; (void)t; (void)d;
    return 0;
}
void acpi_pm_wakeup_event(struct device *dev) { (void)dev; }
int register_pm_notifier(struct notifier_block *nb) { (void)nb; return 0; }
int unregister_pm_notifier(struct notifier_block *nb) { (void)nb; return 0; }
void pm_stay_awake(struct device *dev) { (void)dev; }
void pm_relax(struct device *dev) { (void)dev; }
bool acpi_quirk_skip_acpi_ac_and_battery(void) { return false; }

// no dmi table in the container: the quirk tables simply do not match.
int dmi_walk(void (*decode)(const struct dmi_header *, void *), void *private_data)
{
    (void)decode; (void)private_data;
    return -ENXIO;
}
int dmi_name_in_vendors(const char *str) { (void)str; return 0; }


// driver-core / power-supply plumbing without sysfs
// kobject_uevent is generic now (lx_misc.c, next to kobject_uevent_env): the
// wifi families need it and they do not link this file.
int power_supply_add_hwmon_sysfs(struct power_supply *psy) { (void)psy; return 0; }
void power_supply_remove_hwmon_sysfs(struct power_supply *psy) { (void)psy; }
int fwnode_property_get_reference_args(const struct fwnode_handle *fwnode,
                                       const char *prop, const char *nargs_prop,
                                       unsigned int nargs, unsigned int index,
                                       struct fwnode_reference_args *args)
{
    (void)fwnode; (void)prop; (void)nargs_prop; (void)nargs; (void)index; (void)args;
    return -ENOENT;
}

// sysfs_emit/sysfs_emit_at live in lx_corehelpers.c: they are generic, and
// this file is compiled for the ACPI families only.
int strcasecmp(const char *a, const char *b)
{
    while (*a && tolower((unsigned char)*a) == tolower((unsigned char)*b)) {
        a++;
        b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

int strncasecmp(const char *a, const char *b, size_t n)
{
    while (n && *a && tolower((unsigned char)*a) == tolower((unsigned char)*b)) {
        a++;
        b++;
        n--;
    }
    return n ? tolower((unsigned char)*a) - tolower((unsigned char)*b) : 0;
}

// the EmbeddedControl space: present, never touches a port
// installing a handler on the EC makes acpica run its _REG(3, 1), which sets
// ECAV: without it every battery/AC method returns its static defaults. the
// handler itself answers every access with an error and counts it, so the
// 0x62/0x66 ports are never used (poll-only).
static unsigned long lx_pw_ec_refused;

static acpi_status lx_pw_ec_handler(u32 function, acpi_physical_address address,
                                    u32 bit_width, u64 *value, void *hctx,
                                    void *rctx)
{
    (void)hctx; (void)rctx; (void)bit_width;
    lx_pw_ec_refused++;
    if (function == ACPI_WRITE)
        lx_acpi_write_note("EmbeddedControl", address, bit_width);
    if (value && function == ACPI_READ)
        *value = 0;
    return AE_NOT_EXIST;
}

static acpi_status lx_pw_find_handle(acpi_handle h, u32 level, void *ctx, void **ret)
{
    acpi_handle *out = ctx;
    (void)level; (void)ret;
    if (!*out)
        *out = h;
    return AE_OK;
}

static acpi_handle lx_pw_handle_for_hid(const char *hid)
{
    acpi_handle h = NULL;
    if (hid)
        acpi_get_devices(hid, lx_pw_find_handle, &h, NULL);
    return h;
}

int lx_acpi_power_bid(const char *hid, char *out, unsigned long n)
{
    acpi_handle h = lx_pw_handle_for_hid(hid);
    struct acpi_device *adev;

    if (!h || !out || !n)
        return -ENODEV;
    adev = acpi_fetch_acpi_dev(h);
    if (!adev || !acpi_device_bid(adev)[0])
        return -ENODEV;
    strscpy(out, acpi_device_bid(adev), n);
    return 0;
}

int lx_acpi_power_lid_state(void)
{
    acpi_handle h = lx_pw_handle_for_hid("PNP0C0D");
    u64 v = 0;

    if (!h || ACPI_FAILURE(acpi_evaluate_integer(h, "_LID", NULL, &v)))
        return -1;
    return v ? 1 : 0;
}

int lx_acpi_power_add_platform(const char *hid)
{
    acpi_handle h = lx_pw_handle_for_hid(hid);
    struct acpi_buffer buf = { ACPI_ALLOCATE_BUFFER, NULL };
    struct platform_device *ap;
    int rc;

    if (!h || ACPI_FAILURE(acpi_get_name(h, ACPI_FULL_PATHNAME, &buf)))
        return -ENODEV;
    ap = lx_acpi_platform_device_alloc(buf.pointer);
    ACPI_FREE(buf.pointer);
    if (IS_ERR(ap))
        return (int)PTR_ERR(ap);
    rc = platform_device_add(ap);
    return rc;
}

int lx_acpi_power_ec_install(const char *path)
{
    acpi_handle h;
    acpi_status st = acpi_get_handle(NULL, (char *)path, &h);

    if (ACPI_FAILURE(st))
        return -ENODEV;
    st = acpi_install_address_space_handler(h, ACPI_ADR_SPACE_EC, lx_pw_ec_handler,
                                            NULL, NULL);
    return ACPI_SUCCESS(st) ? 0 : -EIO;
}

unsigned long lx_acpi_power_ec_refused(void) { return lx_pw_ec_refused; }

// end of file.
