// lx_emul: the container has no sysfs. CONFIG_SYSFS is on in the pinned config, so every driver and
// core expects the sysfs core to exist. The container does not model a filesystem, so these are the
// answers of a kernel built without sysfs (include/linux/sysfs.h): objects are accepted, nothing is
// created and kobj->sd stays NULL. Callers treat a failure here as non-fatal, so they tolerate it.

#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/kernfs.h>
#include "lx_kshim.h"

// the one node kernfs lookups get back. usbcore's usb_hub_create_port_device()
// insists on sysfs_get_dirent(port_dev->dev.kobj.sd, "state") returning a
// handle before it creates the port device; a no-sysfs kernel would fail there
// and the hub probe with it. a single inert node satisfies the check and every
// later kernfs call on it is a no-op anyway.
static struct kernfs_node lx_kernfs_dummy;

int sysfs_create_dir_ns(struct kobject *kobj, KLD_NS_PTR ns)
{
    (void)ns;
    if (kobj && !kobj->sd)
        kobj->sd = &lx_kernfs_dummy;
    return 0;
}

struct kernfs_node *kernfs_find_and_get_ns(struct kernfs_node *parent,
                                           const char *name, KLD_NS_PTR ns)
{
    (void)parent; (void)name; (void)ns;
    return &lx_kernfs_dummy;
}

void kernfs_notify(struct kernfs_node *kn)
{
    (void)kn;
}

void sysfs_remove_dir(struct kobject *kobj)
{
    if (kobj)
        kobj->sd = NULL;
}

int sysfs_rename_dir_ns(struct kobject *kobj, const char *new_name,
                        KLD_NS_PTR new_ns)
{
    (void)kobj; (void)new_name; (void)new_ns;
    return 0;
}

int sysfs_move_dir_ns(struct kobject *kobj, struct kobject *new_parent_kobj,
                      KLD_NS_PTR new_ns)
{
    (void)kobj; (void)new_parent_kobj; (void)new_ns;
    return 0;
}

int sysfs_create_file_ns(struct kobject *kobj, const struct attribute *attr,
                         KLD_NS_PTR ns)
{
    (void)kobj; (void)attr; (void)ns;
    return 0;
}

void sysfs_remove_file_ns(struct kobject *kobj, const struct attribute *attr,
                          KLD_NS_PTR ns)
{
    (void)kobj; (void)attr; (void)ns;
}

int sysfs_create_files(struct kobject *kobj,
                       const struct attribute * const *attr)
{
    (void)kobj; (void)attr;
    return 0;
}

// drivers/base/driver.c: the per-driver bind/unbind/uevent files the bus core
// adds when a driver registers. Nothing to create in a container.
int driver_create_file(const struct device_driver *drv,
                       const struct driver_attribute *attr)
{
    (void)drv; (void)attr;
    return 0;
}

void driver_remove_file(const struct device_driver *drv,
                        const struct driver_attribute *attr)
{
    (void)drv; (void)attr;
}

// the remaining group/notify calls usbcore's sysfs files make. Nothing is
// created, so every one is a successful no-op (the no-sysfs kernel's answer
// for the create side and a plain return for the remove side).
int sysfs_add_file_to_group(struct kobject *kobj, const struct attribute *attr,
                            const char *group)
{
    (void)kobj; (void)attr; (void)group;
    return 0;
}

void sysfs_remove_file_from_group(struct kobject *kobj,
                                  const struct attribute *attr,
                                  const char *group)
{
    (void)kobj; (void)attr; (void)group;
}

int sysfs_update_group(struct kobject *kobj, const struct attribute_group *grp)
{
    (void)kobj; (void)grp;
    return 0;
}

void sysfs_unmerge_group(struct kobject *kobj, const struct attribute_group *grp)
{
    (void)kobj; (void)grp;
}

struct kernfs_node *sysfs_break_active_protection(struct kobject *kobj,
                                                  const struct attribute *attr)
{
    (void)kobj; (void)attr;
    return NULL;
}

void sysfs_unbreak_active_protection(struct kernfs_node *kn)
{
    (void)kn;
}

void sysfs_notify(struct kobject *kobj, const char *dir, const char *attr)
{
    (void)kobj; (void)dir; (void)attr;
}

int sysfs_create_group(struct kobject *kobj, const struct attribute_group *grp)
{
    (void)kobj; (void)grp;
    return 0;
}

void sysfs_remove_group(struct kobject *kobj,
                        const struct attribute_group *grp)
{
    (void)kobj; (void)grp;
}

int sysfs_create_groups(struct kobject *kobj,
                        const struct attribute_group **groups)
{
    (void)kobj; (void)groups;
    return 0;
}

void sysfs_remove_groups(struct kobject *kobj,
                         const struct attribute_group **groups)
{
    (void)kobj; (void)groups;
}

int sysfs_merge_group(struct kobject *kobj, const struct attribute_group *grp)
{
    (void)kobj; (void)grp;
    return 0;
}

// the wiphy/netdev symlinks are cosmetic; nothing reads them.
int sysfs_create_link(struct kobject *kobj, struct kobject *target,
                      const char *name)
{
    (void)kobj; (void)target; (void)name;
    return 0;
}

// the "do not warn if the target is missing" variant: same no-sysfs answer.
int sysfs_create_link_nowarn(struct kobject *kobj, struct kobject *target,
                             const char *name)
{
    (void)kobj; (void)target; (void)name;
    return 0;
}

void sysfs_remove_link(struct kobject *kobj, const char *name)
{
    (void)kobj; (void)name;
}

// kernfs nodes only exist under sysfs, so there is no reference to take.
void kernfs_get(struct kernfs_node *kn) { (void)kn; }
void kernfs_put(struct kernfs_node *kn) { (void)kn; }
