// lx_emul: pure-computation helpers and diagnostics.
//
// Everything in here is real, complete, and stateless - no device interaction,
// so there is no reason to stub any of it. These are the cheapest symbols in the
// census to retire.
//
// end

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/sysfs.h>
#include <linux/acpi.h>
#include <linux/gpio/consumer.h>
#include <linux/device.h>
#include <linux/kobject.h>
#include <linux/string.h>
#include <linux/bitmap.h>
#include <linux/crc32.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/netdevice.h>
#include <linux/uaccess.h>
#include <linux/preempt.h>
#include <linux/printk.h>
#include <linux/dmi.h>
#include <linux/property.h>
#include <net/net_namespace.h>
#include <net/netns/generic.h>
#include <net/dropreason.h>
#include <linux/rtnetlink.h>
#include <linux/notifier.h>
#include <linux/suspend.h>
#include <linux/fs.h>
#include <linux/iommu.h>
#include <drm/drm_panel.h>

#include "lx_kshim.h"

extern void *memcpy(void *, const void *, unsigned long);
extern unsigned long strlen(const char *);
extern void *malloc(unsigned long);

// strings
// strscpy semantics: NUL-terminate, return the length copied, or -E2BIG on
// truncation. Getting the return convention wrong here silently truncates
// device names, so it is worth being exact.
ssize_t sized_strscpy(char *dst, const char *src, size_t count)
{
    size_t i;
    if (count == 0)
        return -E2BIG;
    for (i = 0; i < count - 1 && src[i]; i++)
        dst[i] = src[i];
    dst[i] = '\0';
    return src[i] ? -E2BIG : (ssize_t)i;
}

char *kstrdup(const char *s, gfp_t gfp)
{
    size_t n;
    char *p;
    (void)gfp;
    if (!s)
        return NULL;
    n = strlen(s) + 1;
    p = (char *)malloc(n);
    if (p)
        memcpy(p, s, n);
    return p;
}

// bitmap/find_bit/crc32 come from lib/bitmap.c, lib/find_bit.c and
// lib/crc32.c (CORE LIBRARY), so there is no hand-written copy here.

// kobject string helpers used by lib/kobject.c
// kvasprintf_const may return .rodata in the kernel; ours always allocates, so
// kstrdup_const always copies in the container; the strings this shim sees are
// short driver labels, not the firmware's rodata.
__attribute__((weak)) const char *kstrdup_const(const char *s, gfp_t gfp)
{
    return s ? kstrdup(s, gfp) : NULL;
}

// kfree_const is a plain kfree.
extern char *kvasprintf(gfp_t gfp, const char *fmt, va_list ap);
extern void kfree(const void *p);

const char *kvasprintf_const(gfp_t gfp, const char *fmt, va_list ap)
{
    return kvasprintf(gfp, fmt, ap);
}

void kfree_const(const void *x)
{
    kfree((void *)x);
}

// checksums
// only reached on the IPv6 TX-offload path. Folding is standard ones-complement.
__sum16 csum_ipv6_magic(const struct in6_addr *saddr, const struct in6_addr *daddr,
                        __u32 len, __u8 proto, __wsum csum)
{
    u64 sum = (u64)csum;
    int i;
    for (i = 0; i < 4; i++) sum += (u64)saddr->s6_addr32[i];
    for (i = 0; i < 4; i++) sum += (u64)daddr->s6_addr32[i];
    sum += (u64)htonl(len);
    sum += (u64)htonl(proto);
    while (sum >> 32)
        sum = (sum & 0xffffffff) + (sum >> 32);
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (__sum16)~sum;
}

// ethtool link-mode conversion
void ethtool_convert_legacy_u32_to_link_mode(unsigned long *dst, u32 legacy)
{
    bitmap_zero(dst, __ETHTOOL_LINK_MODE_MASK_NBITS);
    dst[0] = legacy;
}

bool ethtool_convert_link_mode_to_legacy_u32(u32 *legacy, const unsigned long *src)
{
    bool retval = true;
    *legacy = (u32)src[0];
    // report whether any bit above 32 was dropped, like upstream does
    if (__ETHTOOL_LINK_MODE_MASK_NBITS > 32) {
        int i;
        for (i = 1; i < BITS_TO_LONGS(__ETHTOOL_LINK_MODE_MASK_NBITS); i++)
            if (src[i])
                retval = false;
    }
    return retval;
}

// warn/bug sites: one line per call site, the first time it fires, for the container log.
struct lx_warn_site_rec {
    const char *file;
    int line;
};

static struct lx_warn_site_rec g_warn_sites[512];
static int g_warn_n;
static volatile unsigned int g_warn_lock;

void lx_warn_site(const char *file, int line, const char *func)
{
    lx_flock(&g_warn_lock);
    for (int i = 0; i < g_warn_n; i++) {
        if (g_warn_sites[i].line == line && g_warn_sites[i].file &&
            file && strcmp(g_warn_sites[i].file, file) == 0) {
            lx_funlock(&g_warn_lock);
            return;
        }
    }
    if (g_warn_n < (int)(sizeof(g_warn_sites) / sizeof(g_warn_sites[0]))) {
        g_warn_sites[g_warn_n].file = file;
        g_warn_sites[g_warn_n].line = line;
        g_warn_n++;
    }
    lx_funlock(&g_warn_lock);
    lx_log("[kld-warn] ");
    lx_log(file ? file : "?");
    lx_log(":");
    lx_log_u((unsigned long)line);
    lx_log(" ");
    lx_log_line(func ? func : "?");
    lx_log("[kld-warn-bt] thread=");
    lx_log(lx_current_name());
    lx_log(" ra0=0x");
    lx_log_hex((unsigned long)__builtin_return_address(0));
    // the work item running on this thread, if any: its callback is the
    // caller to look up with addr2line.
    struct work_struct *rw = lx_work_running();
    if (rw) {
        lx_log(" work_fn=0x");
        lx_log_hex((unsigned long)rw->func);
    }
    lx_log("\n");
}

__attribute__((noreturn)) void lx_bug_site(const char *file, int line, const char *func)
{
    lx_warn_site(file, line, func);
    lx_log("[kld-warn] BUG: aborting container\n");
    lx_os_exit(42);
}

#ifndef KLD_ACPI_BUILD
// no ACPI namespace is exposed; the driver treats NULL as "not supported". the
// ACPICA families link upstream drivers/acpi/utils.c instead.
union acpi_object *acpi_evaluate_dsm(acpi_handle handle, const guid_t *guid,
                                     u64 rev, u64 func, union acpi_object *argv4)
{
    (void)handle; (void)guid; (void)rev; (void)func; (void)argv4;
    return NULL;
}
#endif
int kobject_uevent(struct kobject *kobj, enum kobject_action action)
{
    (void)kobj; (void)action;
    return 0;
}

// answers for a gpio consumer when there is no controller: no optional descriptor,
// put does nothing, set does nothing. it is weak so real gpiolib wins.
__attribute__((weak)) struct gpio_desc *gpiod_get_optional(struct device *dev,
                                                           const char *con_id,
                                                           enum gpiod_flags flags)
{
    (void)dev; (void)con_id; (void)flags;
    return NULL;
}

__attribute__((weak)) void gpiod_put(struct gpio_desc *desc)
{
    (void)desc;
}

#ifdef KLD_LX618
__attribute__((weak)) int gpiod_set_value_cansleep(struct gpio_desc *desc,
                                                   int value)
{
    (void)desc; (void)value;
    return 0;
}
#else
__attribute__((weak)) void gpiod_set_value_cansleep(struct gpio_desc *desc,
                                                    int value)
{
    (void)desc; (void)value;
}
#endif

// the devres-managed getters, same no-gpiochip answers as gpiod_get(): the
// optional form returns NULL and the mandatory one -ENOENT, exactly what a real
// gpiolib returns when the firmware node describes no line.
__attribute__((weak)) struct gpio_desc *devm_gpiod_get(struct device *dev,
                                                       const char *con_id,
                                                       enum gpiod_flags flags)
{
    (void)dev; (void)con_id; (void)flags;
    return ERR_PTR(-ENOENT);
}

__attribute__((weak)) struct gpio_desc *devm_gpiod_get_optional(struct device *dev,
                                                                const char *con_id,
                                                                enum gpiod_flags flags)
{
    (void)dev; (void)con_id; (void)flags;
    return NULL;
}

__attribute__((weak)) int gpiod_set_consumer_name(struct gpio_desc *desc,
                                                  const char *name)
{
    (void)desc; (void)name;
    return 0;
}
// the netlink extack tracepoint is tracing-only; no tracepoints in this
// config.
void do_trace_netlink_extack(const char *msg)
{
    (void)msg;
}

// no DMI/SMBIOS table is exposed to the container; DMI quirks never match and
// dmi_get_system_info has no string.
int dmi_check_system(const struct dmi_system_id *list)
{
    (void)list;
    return 0;
}

const char *dmi_get_system_info(int field)
{
    (void)field;
    return NULL;
}

#ifndef KLD_ACPI_BUILD
// gpio-mockup is a board device with no firmware node in the container: its
// probe asks for nr-gpios. every other property read is "absent", which makes
// the driver use its own defaults. the ACPICA families link the real matcher
// in lx_acpi_bus.c.
const void *device_get_match_data(const struct device *dev)
{
    (void)dev;
    return NULL;
}
#endif

#ifndef KLD_ACPI_BUILD
int device_match_fwnode(struct device *dev, const void *fwnode)
{
    (void)dev; (void)fwnode;
    return 0;
}

int device_match_acpi_handle(struct device *dev, const void *handle)
{
    (void)dev; (void)handle;
    return 0;
}
#endif

int device_match_of_node(struct device *dev, const void *node)
{
    (void)dev; (void)node;
    return 0;
}

// software nodes: the built-in property arrays platform devices carry
// upstream creates these with fwnode_create_software_node() (gpio-mockup's
// configfs path) or device_create_managed_software_node() (platform core with
// pdevinfo.properties). the container needs the property reads, not the sysfs
// face, so each node is a fwnode plus its property array.
struct lx_swnode {
    struct list_head list;
    struct fwnode_handle fwnode;
    const struct property_entry *props;
    // the graph: a node's children are walked by fwnode_get_next_child_node()
    // and fwnode_get_parent() walks back up. both lists live in the node so the
    // fwnode ops can answer without a side table.
    struct fwnode_handle *parent;
    struct list_head children;
    struct list_head sibling;
};

static LIST_HEAD(lx_swnodes);
static DEFINE_SPINLOCK(lx_swnodes_lock);
static const struct fwnode_operations lx_swnode_ops;

static struct lx_swnode *lx_swnode_of(const struct fwnode_handle *fwnode)
{
    if (!fwnode || fwnode->ops != &lx_swnode_ops)
        return NULL;
    struct lx_swnode *n = container_of(fwnode, struct lx_swnode, fwnode);
    // only a node on our list is one of ours (fwnode ops are address-known, so
    // this also rejects a stale pointer to a removed node).
    struct lx_swnode *it;
    list_for_each_entry(it, &lx_swnodes, list)
        if (it == n)
            return n;
    return NULL;
}

static const struct property_entry *lx_swnode_props(
    const struct fwnode_handle *fwnode)
{
    struct lx_swnode *n;

    if (!fwnode)
        return NULL;
    list_for_each_entry(n, &lx_swnodes, list)
        if (&n->fwnode == fwnode)
            return n->props;
    return NULL;
}

static const struct property_entry *lx_prop_find_array(
    const struct property_entry *p, const char *name)
{
    if (!p || !name)
        return NULL;
    for (; p->name; p++)
        if (!strcmp(p->name, name))
            return p;
    return NULL;
}

static const struct property_entry *lx_prop_find_dev(const struct device *dev,
                                                     const char *name)
{
    const struct fwnode_handle *fwnode;
    const struct property_entry *p;

    if (!dev)
        return NULL;
    fwnode = __dev_fwnode_const(dev);
    p = lx_prop_find_array(lx_swnode_props(fwnode), name);
    if (p)
        return p;
    // a software node attached with device_create_managed_software_node() is
    // the device's secondary fwnode, so the ACPI companion stays primary.
    if (fwnode && !IS_ERR(fwnode->secondary)) {
        p = lx_prop_find_array(lx_swnode_props(fwnode->secondary), name);
        if (p)
            return p;
    }
    return NULL;
}

static const struct property_entry *lx_prop_find_fwnode(
    const struct fwnode_handle *fwnode, const char *name)
{
    return lx_prop_find_array(lx_swnode_props(fwnode), name);
}

static const char *lx_swnode_get_name(const struct fwnode_handle *fwnode)
{
    (void)fwnode;
    return "software-node";
}

static struct fwnode_handle *lx_swnode_get_parent(
    const struct fwnode_handle *fwnode)
{
    struct lx_swnode *n = lx_swnode_of(fwnode);

    return n ? n->parent : NULL;
}

// (linux: drivers/base/swnode.c swnode_get_next_child_node) child == NULL asks
// for the first child; otherwise it asks for the sibling after child.
static struct fwnode_handle *lx_swnode_get_next_child_node(
    const struct fwnode_handle *fwnode, struct fwnode_handle *child)
{
    struct lx_swnode *n = lx_swnode_of(fwnode);
    struct lx_swnode *c;

    if (!n)
        return NULL;
    if (!child) {
        if (list_empty(&n->children))
            return NULL;
        c = list_first_entry(&n->children, struct lx_swnode, sibling);
    } else {
        struct lx_swnode *cc = lx_swnode_of(child);

        if (!cc || cc->parent != &n->fwnode)
            return NULL;
        if (cc->sibling.next == &n->children)
            return NULL;
        c = list_entry(cc->sibling.next, struct lx_swnode, sibling);
    }
    return &c->fwnode;
}

static bool lx_swnode_property_present(const struct fwnode_handle *fwnode,
                                       const char *propname)
{
    return lx_prop_find_fwnode(fwnode, propname) != NULL;
}

// (linux: drivers/base/swnode.c property_entry_find and friends) the exact
// property_entry lookup rules: missing is -EINVAL, a length longer than the
// property is -EOVERFLOW, and a NULL value pointer asks for the element count.
static const void *lx_prop_pointer(const struct property_entry *p)
{
    if (!p->length)
        return NULL;
    return p->is_inline ? (const void *)&p->value : p->pointer;
}

static const void *lx_prop_find_length(const struct property_entry *props,
                                       const char *propname, size_t length)
{
    const struct property_entry *p = lx_prop_find_array(props, propname);
    const void *pointer;

    if (!p)
        return ERR_PTR(-EINVAL);
    pointer = lx_prop_pointer(p);
    if (!pointer)
        return ERR_PTR(-ENODATA);
    if (length > p->length)
        return ERR_PTR(-EOVERFLOW);
    return pointer;
}

static int lx_prop_count_elems(const struct property_entry *props,
                               const char *propname, size_t elem_size)
{
    const struct property_entry *p = lx_prop_find_array(props, propname);

    if (!p)
        return -EINVAL;
    return p->length / elem_size;
}

static int lx_swnode_property_read_int_array(const struct fwnode_handle *fwnode,
                                             const char *propname,
                                             unsigned int elem_size, void *val,
                                             size_t nval)
{
    const struct property_entry *props = lx_swnode_props(fwnode);
    const void *pointer;
    size_t length;

    if (!val)
        return lx_prop_count_elems(props, propname, elem_size);
    if (!is_power_of_2(elem_size) || elem_size > sizeof(u64))
        return -ENXIO;

    length = nval * elem_size;
    pointer = lx_prop_find_length(props, propname, length);
    if (IS_ERR(pointer))
        return PTR_ERR(pointer);
    memcpy(val, pointer, length);
    return 0;
}

static int lx_swnode_property_read_string_array(
    const struct fwnode_handle *fwnode, const char *propname, const char **val,
    size_t nval)
{
    const struct property_entry *props = lx_swnode_props(fwnode);
    const void *pointer;
    size_t length;
    int array_len;

    array_len = lx_prop_count_elems(props, propname, sizeof(const char *));
    if (array_len < 0)
        return array_len;
    if (!val)
        return array_len;

    array_len = min_t(size_t, nval, array_len);
    length = array_len * sizeof(*val);
    pointer = lx_prop_find_length(props, propname, length);
    if (IS_ERR(pointer))
        return PTR_ERR(pointer);
    memcpy(val, pointer, length);
    return array_len;
}

static const struct fwnode_operations lx_swnode_ops = {
    .property_present = lx_swnode_property_present,
    .property_read_int_array = lx_swnode_property_read_int_array,
    .property_read_string_array = lx_swnode_property_read_string_array,
    .get_name = lx_swnode_get_name,
    .get_parent = lx_swnode_get_parent,
    .get_next_child_node = lx_swnode_get_next_child_node,
};

struct fwnode_handle *fwnode_create_software_node(
    const struct property_entry *properties, const struct fwnode_handle *parent)
{
    struct lx_swnode *n, *p = NULL;

    if (IS_ERR(parent))
        return ERR_CAST(parent);
    // (linux: drivers/base/swnode.c fwnode_create_software_node) a parent that
    // is not a software node is -EINVAL, not a silently ignored argument.
    if (parent) {
        p = lx_swnode_of(parent);
        if (!p)
            return ERR_PTR(-EINVAL);
    }
    n = kzalloc(sizeof(*n), GFP_KERNEL);
    if (!n)
        return ERR_PTR(-ENOMEM);
    INIT_LIST_HEAD(&n->list);
    INIT_LIST_HEAD(&n->children);
    INIT_LIST_HEAD(&n->sibling);
    fwnode_init(&n->fwnode, &lx_swnode_ops);
    n->props = properties;
    n->parent = parent ? &p->fwnode : NULL;
    spin_lock(&lx_swnodes_lock);
    list_add_tail(&n->list, &lx_swnodes);
    if (p)
        list_add_tail(&n->sibling, &p->children);
    spin_unlock(&lx_swnodes_lock);
    return &n->fwnode;
}

void fwnode_remove_software_node(struct fwnode_handle *fwnode)
{
    struct lx_swnode *n, *tmp;

    if (!fwnode)
        return;
    spin_lock(&lx_swnodes_lock);
    list_for_each_entry_safe(n, tmp, &lx_swnodes, list) {
        if (&n->fwnode == fwnode) {
            list_del(&n->sibling);
            list_del(&n->list);
            kfree(n);
            break;
        }
    }
    spin_unlock(&lx_swnodes_lock);
}

int device_create_managed_software_node(struct device *dev,
                                        const struct property_entry *properties,
                                        const struct software_node *parent)
{
    struct fwnode_handle *fwnode;

    if (!dev || !properties)
        return -EINVAL;
    fwnode = fwnode_create_software_node(properties, NULL);
    if (IS_ERR(fwnode))
        return PTR_ERR(fwnode);
    // upstream swnode.c: a managed software node is the *secondary* fwnode, so
    // an ACPI companion stays primary.
    set_secondary_fwnode(dev, fwnode);
    return 0;
}

// upstream core.c semantics, including the primary/secondary marker.
void set_secondary_fwnode(struct device *dev, struct fwnode_handle *fwnode)
{
    if (!dev)
        return;
    if (fwnode)
        fwnode->secondary = ERR_PTR(-ENODEV);
    if (dev->fwnode && !IS_ERR(dev->fwnode->secondary))
        dev->fwnode->secondary = fwnode;
    else
        dev->fwnode = fwnode;
}

bool is_software_node(const struct fwnode_handle *fwnode)
{
    return fwnode && fwnode->ops == &lx_swnode_ops;
}

// the fwnode property/traversal core (drivers/base/property.c)
// these are the generic dispatchers, not per-type code: every op below goes
// through fwnode->ops and then fwnode->secondary, exactly as property.c does,
// so the software-node ops above and the ACPI ops in the ACPICA families are
// both reachable.

bool fwnode_property_present(const struct fwnode_handle *fwnode, const char *propname)
{
    bool ret;

    if (IS_ERR_OR_NULL(fwnode))
        return false;
    ret = fwnode_call_bool_op(fwnode, property_present, propname);
    if (ret)
        return ret;
    return fwnode_call_bool_op(fwnode->secondary, property_present, propname);
}

static int lx_fwnode_read_int_array(const struct fwnode_handle *fwnode,
                                    const char *propname, unsigned int elem_size,
                                    void *val, size_t nval)
{
    int ret;

    if (IS_ERR_OR_NULL(fwnode))
        return -EINVAL;
    ret = fwnode_call_int_op(fwnode, property_read_int_array, propname,
                             elem_size, val, nval);
    if (ret != -EINVAL)
        return ret;
    return fwnode_call_int_op(fwnode->secondary, property_read_int_array,
                              propname, elem_size, val, nval);
}

int fwnode_property_read_u32_array(const struct fwnode_handle *fwnode,
                                   const char *propname, u32 *val, size_t nval)
{
    return lx_fwnode_read_int_array(fwnode, propname, sizeof(u32), val, nval);
}

// (linux: drivers/base/property.c) the u8 form is what fwnode_get_mac_addr()
// reads 'mac-address'/'local-mac-address' with, i.e. the firmware MAC path
// eth_platform_get_mac_address() takes before the platform address.
int fwnode_property_read_u8_array(const struct fwnode_handle *fwnode,
                                  const char *propname, u8 *val, size_t nval)
{
    return lx_fwnode_read_int_array(fwnode, propname, sizeof(u8), val, nval);
}

int fwnode_property_read_string_array(const struct fwnode_handle *fwnode,
                                      const char *propname, const char **val,
                                      size_t nval)
{
    int ret;

    if (IS_ERR_OR_NULL(fwnode))
        return -EINVAL;
    ret = fwnode_call_int_op(fwnode, property_read_string_array, propname,
                             val, nval);
    if (ret != -EINVAL)
        return ret;
    return fwnode_call_int_op(fwnode->secondary, property_read_string_array,
                              propname, val, nval);
}

int fwnode_property_read_string(const struct fwnode_handle *fwnode,
                                const char *propname, const char **val)
{
    int ret = fwnode_property_read_string_array(fwnode, propname, val, 1);

    return ret < 0 ? ret : 0;
}

int fwnode_property_match_string(const struct fwnode_handle *fwnode,
                                 const char *propname, const char *string)
{
    const char **values;
    int nval, ret;

    nval = fwnode_property_read_string_array(fwnode, propname, NULL, 0);
    if (nval < 0)
        return nval;

    values = kmalloc_array(nval, sizeof(*values), GFP_KERNEL);
    if (!values)
        return -ENOMEM;

    ret = fwnode_property_read_string_array(fwnode, propname, values, nval);
    if (ret < 0)
        goto out;

    ret = -ENODATA;
    for (int i = 0; i < nval; i++) {
        if (!strcmp(values[i], string)) {
            ret = i;
            break;
        }
    }
out:
    kfree(values);
    return ret;
}

struct fwnode_handle *fwnode_get_parent(const struct fwnode_handle *fwnode)
{
    return fwnode_call_ptr_op(fwnode, get_parent);
}

struct fwnode_handle *fwnode_get_next_parent(struct fwnode_handle *fwnode)
{
    struct fwnode_handle *parent = fwnode_get_parent(fwnode);

    fwnode_handle_put(fwnode);
    return parent;
}

struct fwnode_handle *
fwnode_get_next_child_node(const struct fwnode_handle *fwnode,
                           struct fwnode_handle *child)
{
    struct fwnode_handle *next;

    if (IS_ERR_OR_NULL(fwnode))
        return NULL;
    next = fwnode_call_ptr_op(fwnode, get_next_child_node, child);
    if (next)
        return next;
    return fwnode_call_ptr_op(fwnode->secondary, get_next_child_node, child);
}

struct fwnode_handle *fwnode_handle_get(struct fwnode_handle *fwnode)
{
    if (!fwnode_has_op(fwnode, get))
        return fwnode;
    return fwnode_call_ptr_op(fwnode, get);
}

// a container software node cannot hold a device-reference property, so the lookup
// says no reference. x86 gpios come through acpi, not software nodes.
int swnode_gpio_count(const struct fwnode_handle *fwnode, const char *con_id)
{
    (void)fwnode; (void)con_id;
    return -ENOENT;
}

struct gpio_desc *swnode_find_gpio(struct fwnode_handle *fwnode,
                                   const char *con_id, unsigned int idx,
                                   unsigned long *flags)
{
    (void)fwnode; (void)con_id; (void)idx; (void)flags;
    return ERR_PTR(-ENOENT);
}

struct fwnode_handle *device_get_next_child_node(const struct device *dev,
                                                 struct fwnode_handle *child)
{
    // (linux: drivers/base/property.c) no DT here, so the primary fwnode (and
    // then its secondary) is the whole story.
    return fwnode_get_next_child_node(dev ? __dev_fwnode_const(dev) : NULL, child);
}

#ifndef KLD_DRM_OWNS_MODULE_OPS
// a container has no device tree, so no panel follower link can be found. add
// returns -ENODEV and there is nothing to remove.
int drm_panel_add_follower(struct device *follower_dev,
                           struct drm_panel_follower *follower)
{
    (void)follower_dev;
    (void)follower;
    return -ENODEV;
}

void drm_panel_remove_follower(struct drm_panel_follower *follower)
{
    (void)follower;
}
#endif /* !KLD_DRM_OWNS_MODULE_OPS */


void device_set_node(struct device *dev, struct fwnode_handle *fwnode)
{
    if (dev)
        dev->fwnode = fwnode;
}

__attribute__((weak)) struct fwnode_handle *__dev_fwnode(struct device *dev)
{
    return dev ? dev->fwnode : NULL;
}

const struct fwnode_handle *__dev_fwnode_const(const struct device *dev)
{
    return dev ? dev->fwnode : NULL;
}

bool device_property_present(const struct device *dev, const char *propname)
{
    return lx_prop_find_dev(dev, propname) != NULL;
}

int device_property_read_u16_array(const struct device *dev, const char *propname,
                                   u16 *val, size_t nval)
{
    const struct property_entry *p = lx_prop_find_dev(dev, propname);
    size_t n;

    if (!p || p->type != DEV_PROP_U16 || !val)
        return -EINVAL;
    n = p->length / sizeof(u16);
    if (nval < n)
        n = nval;
    for (size_t i = 0; i < n; i++)
        val[i] = p->is_inline ? p->value.u16_data[i] :
                 ((const u16 *)p->pointer)[i];
    return 0;
}

int device_property_read_u32_array(const struct device *dev, const char *propname,
                                   u32 *val, size_t nval)
{
    const struct property_entry *p = lx_prop_find_dev(dev, propname);
    size_t n;

    if (!p || p->type != DEV_PROP_U32 || !val)
        return -EINVAL;
    n = p->length / sizeof(u32);
    if (nval < n)
        n = nval;
    for (size_t i = 0; i < n; i++)
        val[i] = p->is_inline ? p->value.u32_data[i] :
                 ((const u32 *)p->pointer)[i];
    return 0;
}

int device_property_read_string_array(const struct device *dev,
                                      const char *propname, const char **val,
                                      size_t nval)
{
    const struct property_entry *p = lx_prop_find_dev(dev, propname);
    size_t n;

    if (!p || p->type != DEV_PROP_STRING || !val)
        return -EINVAL;
    n = p->length / sizeof(char *);
    if (nval < n)
        n = nval;
    for (size_t i = 0; i < n; i++)
        val[i] = p->is_inline ? p->value.str[i] :
                 ((const char *const *)p->pointer)[i];
    return 0;
}

int device_property_match_string(const struct device *dev, const char *propname,
                                 const char *string)
{
    (void)dev; (void)propname; (void)string;
    return -EINVAL;
}

int device_property_read_string(const struct device *dev, const char *propname,
                                const char **val)
{
    (void)dev; (void)propname; (void)val;
    return -EINVAL;
}

__attribute__((weak)) const struct dmi_system_id *dmi_first_match(const struct dmi_system_id *list)
{
    (void)list;
    return NULL;
}

#ifndef KLD_ACPI_BUILD
// no ACPI fwnode is attached to the shim's devices; the ACPICA families link
// upstream drivers/acpi/property.c, which owns these two.
bool is_acpi_data_node(const struct fwnode_handle *fwnode)
{
    (void)fwnode;
    return false;
}

bool is_acpi_device_node(const struct fwnode_handle *fwnode)
{
    (void)fwnode;
    return false;
}
#endif

// local_bh_disable is the inline per-thread preempt_count_add; the enable half
// must subtract the same softirq offset or every local_bh_disable/enable pair
// leaks count. the container has no softirq core to run here.
void __local_bh_enable_ip(unsigned long ip, unsigned int cnt)
{
    (void)ip;
    preempt_count_sub(cnt);
}

// drop-reason names are used by tracing/debug only; no tracing in the pinned
// config, so registration is bookkeeping. net/core/skbuff.c defines these
// itself when the upstream skb core is linked.
#ifndef KLD_SKB_UPSTREAM
void drop_reasons_register_subsys(enum skb_drop_reason_subsys subsys,
                                  const struct drop_reason_list *list)
{
    (void)subsys; (void)list;
}

void drop_reasons_unregister_subsys(enum skb_drop_reason_subsys subsys)
{
    (void)subsys;
}
#endif

// one network namespace and the per-netns storage mac80211_hwsim needs. a subsystem
// registers with an id and reads its state through net_generic.
#define LX_PERNET_MAX 16
static struct pernet_operations *g_pernet[LX_PERNET_MAX];
static int g_pernet_n;

// net->gen layout is net_generic's: a union of {len, rcu_head} and ptr[]. the
// first MIN_PERNET_OPS_ID slots are the len/rcu header; ids start above them.
#define LX_PERNET_MIN_ID 3          /* (sizeof(struct net_generic) / 8) rounded */
static unsigned int g_pernet_max_ptrs = 16;
static struct net_generic *g_init_net_gen;

static struct net_generic *lx_net_alloc_generic(unsigned int ptrs)
{
    unsigned int sz = offsetof(struct net_generic, ptr[ptrs]);
    struct net_generic *ng = kzalloc(sz, GFP_KERNEL);
    if (ng)
        ng->s.len = ptrs;
    return ng;
}

struct net_generic *lx_net_generic_of(const struct net *net)
{
    if (!net)
        return NULL;
    return net->gen;
}

// grow the table to hold id, keep every existing pointer, and publish it. one
// netns, so the old copy is freed at once (no rcu reader can be mid-walk: the
// shim's RCU is synchronous).
static int lx_net_assign_generic(struct net *net, unsigned int id, void *data)
{
    struct net_generic *old_ng = (struct net_generic *)net->gen;
    if (!old_ng) {
        old_ng = lx_net_alloc_generic(g_pernet_max_ptrs);
        if (!old_ng)
            return -ENOMEM;
        net->gen = old_ng;
    }
    if (id < old_ng->s.len) {
        old_ng->ptr[id] = data;
        return 0;
    }
    struct net_generic *ng = lx_net_alloc_generic(id + 1 > g_pernet_max_ptrs
                                                  ? id + 1 : g_pernet_max_ptrs);
    if (!ng)
        return -ENOMEM;
    for (unsigned int i = LX_PERNET_MIN_ID; i < old_ng->s.len; i++)
        ng->ptr[i] = old_ng->ptr[i];
    ng->ptr[id] = data;
    net->gen = ng;
    if (old_ng != g_init_net_gen)
        kfree(old_ng);
    return 0;
}

static int lx_ops_init(struct pernet_operations *ops, struct net *net)
{
    void *data = NULL;
    int err = 0;
    if (ops->id && ops->size)
        data = kzalloc(ops->size, GFP_KERNEL);
    if (ops->id) {
        err = lx_net_assign_generic(net, *ops->id, data);
        if (err)
            return err;
    }
    if (ops->init) {
        err = ops->init(net);
        if (err && ops->id) {
            kfree(data);
            net->gen->ptr[*ops->id] = NULL;
        }
    }
    return err;
}

static int lx_register_pernet(struct pernet_operations *ops)
{
    if (!ops)
        return -EINVAL;
    if (g_pernet_n >= LX_PERNET_MAX)
        return -ENOSPC;
    // the ida: ids are handed out once and never reused while registered. the
    // container's are tiny and monotonic, so a counter is the ida exactly.
    if (ops->id) {
        static unsigned int next_id = LX_PERNET_MIN_ID;
        *ops->id = next_id++;
        if (*ops->id + 1 > g_pernet_max_ptrs)
            g_pernet_max_ptrs = *ops->id + 1;
    }
    int err = lx_ops_init(ops, &init_net);
    if (err)
        return err;
    g_pernet[g_pernet_n++] = ops;
    return 0;
}

int register_pernet_device(struct pernet_operations *ops)
{
    return lx_register_pernet(ops);
}

void unregister_pernet_device(struct pernet_operations *ops)
{
    for (int i = 0; i < g_pernet_n; i++) {
        if (g_pernet[i] != ops)
            continue;
        if (ops->exit)
            ops->exit(&init_net);
        if (ops->id && init_net.gen)
            init_net.gen->ptr[*ops->id] = NULL;
        for (int j = i; j + 1 < g_pernet_n; j++)
            g_pernet[j] = g_pernet[j + 1];
        g_pernet_n--;
        return;
    }
}

int register_pernet_subsys(struct pernet_operations *ops) { return register_pernet_device(ops); }
void unregister_pernet_subsys(struct pernet_operations *ops) { unregister_pernet_device(ops); }

// debugfs is absent in the container. Linux returns NULL when debugfs is
// disabled, and every debugfs_create_* caller tolerates it.
struct dentry *debugfs_create_dir(const char *name, struct dentry *parent)
{
    (void)name; (void)parent;
    return NULL;
}

struct dentry *debugfs_create_x32(const char *name, umode_t mode,
                                  struct dentry *parent, u32 *value)
{
    (void)name; (void)mode; (void)parent; (void)value;
    return NULL;
}

// the rest of the create_* surface, same answer: upstream's CONFIG_DEBUG_FS=n
// inlines return NULL or do nothing, and every caller tolerates that.
void debugfs_create_u8(const char *name, umode_t mode, struct dentry *parent,
                       u8 *value)
{
    (void)name; (void)mode; (void)parent; (void)value;
}

void debugfs_create_u32(const char *name, umode_t mode, struct dentry *parent,
                        u32 *value)
{
    (void)name; (void)mode; (void)parent; (void)value;
}

struct dentry *debugfs_create_blob(const char *name, umode_t mode,
                                   struct dentry *parent,
                                   struct debugfs_blob_wrapper *blob)
{
    (void)name; (void)mode; (void)parent; (void)blob;
    return NULL;
}

void debugfs_create_devm_seqfile(struct device *dev, const char *name,
                                 struct dentry *parent,
                                 int (*read_fn)(struct seq_file *s, void *data))
{
    (void)dev; (void)name; (void)parent; (void)read_fn;
}

void debugfs_lookup_and_remove(const char *name, struct dentry *parent)
{
    (void)name; (void)parent;
}

__attribute__((weak)) struct dentry *debugfs_create_file(const char *name, umode_t mode,
                                   struct dentry *parent, void *data,
                                   const struct file_operations *fops)
{
    (void)name; (void)mode; (void)parent; (void)data; (void)fops;
    return NULL;
}

struct dentry *debugfs_create_file_unsafe(const char *name, umode_t mode,
                                          struct dentry *parent, void *data,
                                          const struct file_operations *fops)
{
    (void)name; (void)mode; (void)parent; (void)data; (void)fops;
    return ERR_PTR(-ENODEV);
}

void debugfs_create_bool(const char *name, umode_t mode, struct dentry *parent,
                         bool *value)
{
    (void)name; (void)mode; (void)parent; (void)value;
}

void debugfs_create_str(const char *name, umode_t mode, struct dentry *parent,
                        char **value)
{
    (void)name; (void)mode; (void)parent; (void)value;
}

struct dentry *debugfs_create_file_size(const char *name, umode_t mode,
                                        struct dentry *parent, void *data,
                                        const struct file_operations *fops,
                                        loff_t file_size)
{
    (void)name; (void)mode; (void)parent; (void)data; (void)fops;
    (void)file_size;
    return NULL;
}

void debugfs_remove(struct dentry *dentry)
{
    (void)dentry;
}

struct dentry *debugfs_rename(struct dentry *old_dir, struct dentry *old_dentry,
                              struct dentry *new_dir, const char *new_name)
{
    (void)old_dir; (void)old_dentry; (void)new_dir; (void)new_name;
    return NULL;
}

__attribute__((weak)) char *kasprintf(gfp_t gfp, const char *fmt, ...)
{
    va_list ap;
    int n;
    char *p;

    (void)gfp;
    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0)
        return NULL;
    p = malloc((unsigned long)n + 1);
    if (!p)
        return NULL;
    va_start(ap, fmt);
    vsnprintf(p, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return p;
}

void dump_stack(void)
{
    lx_log("[lx_emul] dump_stack called\n");
}

void dump_stack_lvl(const char *log_lvl)
{
    (void)log_lvl;
    lx_log("[lx_emul] dump_stack called\n");
}

// cpu hotplug state registration is bookkeeping in a container with no hotplug;
// radix_tree_init() calls it once at archive-cache creation.
int __cpuhp_setup_state(enum cpuhp_state state, const char *name, bool invoke,
                        int (*startup)(unsigned int cpu),
                        int (*teardown)(unsigned int cpu), bool multi_instance)
{
    (void)state; (void)name; (void)invoke; (void)startup; (void)teardown;
    (void)multi_instance;
    return 0;
}

int __cpuhp_setup_state_cpuslocked(enum cpuhp_state state, const char *name,
                                   bool invoke, int (*startup)(unsigned int cpu),
                                   int (*teardown)(unsigned int cpu),
                                   bool multi_instance)
{
    return __cpuhp_setup_state(state, name, invoke, startup, teardown, multi_instance);
}

// multi-instance cpu hotplug registration. a container cannot hotplug a cpu, so
// adding and removing the instance is bookkeeping that always succeeds.
int __cpuhp_state_add_instance(enum cpuhp_state state, struct hlist_node *node, bool invoke)
{ (void)state; (void)node; (void)invoke; return 0; }

int __cpuhp_state_add_instance_cpuslocked(enum cpuhp_state state, struct hlist_node *node, bool invoke)
{
    return __cpuhp_state_add_instance(state, node, invoke);
}

void __cpuhp_remove_state(enum cpuhp_state state, bool bringdown) { (void)state; (void)bringdown; }
void __cpuhp_remove_state_cpuslocked(enum cpuhp_state state, bool bringdown)
{
    __cpuhp_remove_state(state, bringdown);
}
// upstream signature carries the "invoke" flag: (state, node, invoke).
int __cpuhp_state_remove_instance(enum cpuhp_state state, struct hlist_node *node, bool invoke)
{ (void)state; (void)node; (void)invoke; return 0; }

// random
// one source: lx_os_random (getrandom(2), the same crng as /dev/urandom).
void get_random_bytes(void *buf, size_t len)
{
    lx_os_random(buf, (unsigned long)len);
}

u8 get_random_u8(void)
{
    u8 v = 0;
    lx_os_random(&v, sizeof(v));
    return v;
}

u16 get_random_u16(void)
{
    u16 v = 0;
    lx_os_random(&v, sizeof(v));
    return v;
}

u32 get_random_u32(void)
{
    u32 v = 0;
    lx_os_random(&v, sizeof(v));
    return v;
}

u64 get_random_u64(void)
{
    u64 v = 0;
    lx_os_random(&v, sizeof(v));
    return v;
}

u32 __get_random_u32_below(u32 ceil)
{
    if (ceil <= 1)
        return 0;
    return get_random_u32() % ceil;
}

// static keys are plain branches here. The enabled counter is real, so
// static_branch_unlikely() reads the current count, and inc/dec pairs balance.
// There is no text patching.
bool static_key_slow_inc(struct static_key *key)
{
    return atomic_inc_not_zero(&key->enabled) ? true : (atomic_inc_return(&key->enabled) == 1);
}

bool static_key_fast_inc_not_disabled(struct static_key *key)
{
    return static_key_slow_inc(key);
}

void static_key_slow_dec(struct static_key *key)
{
    atomic_dec(&key->enabled);
}

bool static_key_slow_inc_cpuslocked(struct static_key *key)
{
    return static_key_slow_inc(key);
}

void static_key_slow_dec_cpuslocked(struct static_key *key)
{
    static_key_slow_dec(key);
}

int static_key_count(struct static_key *key)
{
    return atomic_read(&key->enabled);
}

void static_key_enable(struct static_key *key)
{
    if (atomic_read(&key->enabled) <= 0)
        atomic_set(&key->enabled, 1);
}

void static_key_disable(struct static_key *key)
{
    atomic_set(&key->enabled, 0);
}

void static_key_enable_cpuslocked(struct static_key *key)
{
    static_key_enable(key);
}

void static_key_disable_cpuslocked(struct static_key *key)
{
    static_key_disable(key);
}

u32 ethtool_op_get_link(struct net_device *dev)
{
    return netif_carrier_ok(dev) ? 1 : 0;
}

int ethtool_op_get_ts_info(struct net_device *dev, struct kernel_ethtool_ts_info *info)
{
    (void)dev;
    info->so_timestamping = 0;
    info->phc_index = -1;
    info->tx_types = 0;
    info->rx_filters = 0;
    return 0;
}

// diagnostics
int net_ratelimit(void)
{
    return 1;   // never suppress: a container's log volume is not a problem
}

void __warn_printk(const char *fmt, ...)
{
    (void)fmt;
    lx_log("[lx_emul] WARN from driver (see preceding context)\n");
}

void refcount_warn_saturate(refcount_t *r, enum refcount_saturation_type t)
{
    (void)r; (void)t;
    lx_log("[lx_emul] refcount saturated - a real refcount bug in the shim\n");
}

void print_hex_dump(const char *level, const char *prefix_str, int prefix_type,
                    int rowsize, int groupsize, const void *buf, size_t len,
                    bool ascii)
{
    (void)level; (void)prefix_type; (void)rowsize; (void)groupsize; (void)ascii;
    lx_log("[lx_emul] hexdump ");
    lx_log(prefix_str ? prefix_str : "");
    lx_log(" len=");
    lx_log_u((unsigned long)len);
    lx_log(" (contents omitted)\n");
    (void)buf;
}

// user copies reached only from the ethtool ioctl path. the container and caller
// share an address space, so a straight copy is right. the drm container routes
// copies to the calling process instead.
unsigned long (*lx_uaccess_hook)(int dir, unsigned long uptr, void *kbuf, unsigned long n);

unsigned long _copy_from_user(void *to, const void __user *from, unsigned long n)
{
    if (lx_uaccess_hook)
        return lx_uaccess_hook(1, (unsigned long)from, to, n);
    memcpy(to, (const void *)from, n);
    return 0;
}

unsigned long _copy_to_user(void __user *to, const void *from, unsigned long n)
{
    if (lx_uaccess_hook)
        return lx_uaccess_hook(2, (unsigned long)to, (void *)from, n);
    memcpy((void *)to, from, n);
    return 0;
}
// (linux: drivers/base/devcoredump.c, the !CONFIG_DEV_COREDUMP body) the
// container has no devcoredump device to hand the dump to, so the driver's
// buffer is freed and the same message a kernel built without the option
// prints is logged. A driver's error path still runs; nothing leaks.
extern void vfree(const void *p);

void dev_coredumpv(struct device *dev, void *data, size_t datalen, gfp_t gfp)
{
    (void)datalen; (void)gfp;
    vfree(data);
    if (dev)
        dev_err(dev, "devcoredump support not compiled in\n");
}

// ptp
// there is no PTP clock class in the container (no /dev/ptpN, no consumer).
// refusing registration is upstream's own "PTP unavailable" path: e1000e logs
// "ptp_clock_register failed" and carries on without hardware timestamps.
//
#include <linux/ptp_clock_kernel.h>

struct ptp_clock *ptp_clock_register(struct ptp_clock_info *info, struct device *parent)
{
    (void)info; (void)parent;
    return ERR_PTR(-EOPNOTSUPP);
}

int ptp_clock_unregister(struct ptp_clock *ptp) { (void)ptp; return 0; }
// hwmon has no sysfs class in the container; refusing registration leaves the
// driver without a temperature file and its probe carries on.
#include <linux/hwmon.h>
struct device *devm_hwmon_device_register_with_info(struct device *dev,
    const char *name, void *drvdata, const struct hwmon_chip_info *info,
    const struct attribute_group **groups)
{
    (void)dev; (void)name; (void)drvdata; (void)info; (void)groups;
    return ERR_PTR(-EOPNOTSUPP);
}

// the older call: mt7921_thermal_init hands its result back as the init work's own, so an
// error here would end the card's start. there is no sysfs to show it in: take it.
struct device *devm_hwmon_device_register_with_groups(struct device *dev, const char *name,
    void *drvdata, const struct attribute_group **groups)
{
    static struct device s_hwmon;
    (void)dev; (void)name; (void)drvdata; (void)groups;
    return &s_hwmon;
}


int ptp_clock_index(struct ptp_clock *ptp)      { (void)ptp; return -1; }

// lib/vsprintf.c number parsing
unsigned long long simple_strtoull(const char *cp, char **endp, unsigned int base)
{
    unsigned long long v = 0;
    if (!base) {
        base = 10;
        if (cp[0] == '0') {
            base = 8;
            if ((cp[1] | 0x20) == 'x') { base = 16; cp += 2; }
        }
    } else if (base == 16 && cp[0] == '0' && (cp[1] | 0x20) == 'x') {
        cp += 2;
    }
    for (;; cp++) {
        unsigned int d;
        char c = *cp;
        if (c >= '0' && c <= '9') d = (unsigned int)(c - '0');
        else if ((c | 0x20) >= 'a' && (c | 0x20) <= 'f') d = (unsigned int)((c | 0x20) - 'a' + 10);
        else break;
        if (d >= base) break;
        v = v * base + d;
    }
    if (endp) *endp = (char *)cp;
    return v;
}

unsigned long simple_strtoul(const char *cp, char **endp, unsigned int base)
{
    return (unsigned long)simple_strtoull(cp, endp, base);
}

// strlcat/strncat are provided by lx_corehelpers.c (compiled for every
// family): the sound core's jack code needs them too, and a copy here is a
// duplicate-symbol link error.

// kernel/module/kmod.c: module autoload
// A container has no module store and cannot run modprobe, so a request is a
// clean -ENOENT: the caller reports the missing algorithm/PHY/driver the
// normal way instead of aborting the container. Every module the families use
// is linked in and initialised by its own shim/initcall driver.
int __request_module(bool wait, const char *fmt, ...)
{
    (void)wait; (void)fmt;
    return -ENOENT;
}

// net/ethtool/common.c: the PHY operations singleton
// libphy's module_init calls the setter with its real table. The container
// never runs that initcall, so the pointer stays NULL and any (unlinked here)
// ethtool PHY path would answer "not supported" - the truth. Storing it is the
// whole upstream body; no net/ethtool file is linked to read it.
const struct ethtool_phy_ops *ethtool_phy_ops;

void ethtool_set_ethtool_phy_ops(const struct ethtool_phy_ops *ops)
{
    rtnl_lock();
    ethtool_phy_ops = ops;
    rtnl_unlock();
}

// drivers/iommu/iommu.c: the container sees no iommu domain
// xhci asks before its 64-bit-register zeroing quirk (only for a Renesas
// controller behind an iommu). The broker owns DMA and the container is never
// in a translation domain, so NULL is the truth and the quirk does not apply.
//
struct iommu_domain *iommu_get_domain_for_dev(struct device *dev)
{
    (void)dev;
    return NULL;
}

// drivers/char/random.c: mix a device's serial strings into the pool. The
// container has no pool and no entropy consumer; usbcore calls this on every
// device whose descriptor carried those strings.
void add_device_randomness(const void *buf, size_t len)
{
    (void)buf; (void)len;
}

// mixes block request timing into the entropy pool; a no-op here.
struct gendisk;
void add_disk_randomness(struct gendisk *disk)
{
    (void)disk;
}

// no_seek_end_llseek from fs/read_write.c, without the vfs_setpos call. usbcore keeps it
// in its fops table, so it has to be a real function, but f_pos is all a container file has.
loff_t no_seek_end_llseek(struct file *file, loff_t offset, int whence)
{
    switch (whence) {
    case SEEK_SET:
    case SEEK_CUR:
        if (offset < 0)
            return -EINVAL;
        break;
    default:                    // SEEK_END (and anything else) is refused
        return -EINVAL;
    }
    file->f_pos = offset;
    return offset;
}

// kernel/panic.c's panic_notifier_list. ath12k/ath11k register a panic notifier
// (ath12k_core_register -> atomic_notifier_chain_register), so the address is
// DATA in their code and gen_stubs refuses a function stub for it. a container
// never panics the kernel, so the chain only ever needs to be a valid empty
// head; the real kernel/notifier.c body does the rest.
struct atomic_notifier_head panic_notifier_list = ATOMIC_NOTIFIER_INIT(panic_notifier_list);

// platform_bus is a plain struct device named "platform". scsi points hosts at its address,
// so it cannot be a stub. the container only uses it as a parent pointer and never registers it.
struct device platform_bus = {
    .init_name = "platform",
};

// drivers/base/core.c: the bus_find_device() match every "find the next one"
// helper passes. Upstream: return 1. Used as a function pointer (bus_find_next_
// device / driver_find_next_device), so DATA. scsi_proc.c takes its address.
//
int device_match_any(struct device *dev, const void *unused)
{
    (void)dev; (void)unused;
    return 1;
}

// kernel/sysctl.c: the shared boundary table SYSCTL_ZERO / SYSCTL_INT_MAX /
// SYSCTL_ONE point into (scsi_sysctl.c's extra1/extra2). gen_stubs refuses a
// stub for a DATA reference. The container has no /proc/sys, so the table is
// never parsed; the values are upstream's.
const int sysctl_vals[] = { 0, 1, 2, 3, 4, 100, 200, 1000, 3000, INT_MAX, 65535, -1 };

// kernel/sysctl.c's proc_dointvec_minmax. scsi_sysctl.c stores its ADDRESS in
// the ctl_table's .proc_handler, so it is DATA. No /proc/sys exists in the
// container, so this handler can never be called; it returns 0 like a parser
// that wrote nothing.
int proc_dointvec_minmax(const struct ctl_table *table, int write, void *buffer,
                         size_t *lenp, loff_t *ppos)
{
    (void)table; (void)write; (void)buffer; (void)lenp; (void)ppos;
    return 0;
}

// register_sysctl_sz and unregister_sysctl_table are inert because there is no /proc/sys.
// return a non-null header so i915 and scsi do not take their registration-failed path.
#ifdef KLD_LX618
#define KLD_CTL_TABLE const struct ctl_table
#define KLD_MODATTR const struct module_attribute
#else
#define KLD_CTL_TABLE struct ctl_table
#define KLD_MODATTR struct module_attribute
#endif
static char lx_sysctl_dummy;
struct ctl_table_header *register_sysctl_sz(const char *path, KLD_CTL_TABLE *table,
                                            size_t table_size)
{
    (void)path; (void)table; (void)table_size;
    return (struct ctl_table_header *)&lx_sysctl_dummy;
}

void unregister_sysctl_table(struct ctl_table_header *header)
{
    (void)header;
}

// kernel/sysctl.c's register_sysctl_init() (the macro passes __func__/ARRAY_
// SIZE). tty_init() registers the dev/tty table through it; with no /proc/sys
// the registration is inert, exactly like register_sysctl_sz above. (kld_usb
// track)
void __register_sysctl_init(const char *path, KLD_CTL_TABLE *table,
                            const char *table_name, size_t table_size)
{
    (void)path; (void)table; (void)table_name; (void)table_size;
}


#ifndef KLD_ACPI_BUILD
// kernel/power/main.c: the container has no system suspend, but a driver can
// still register its notifier; the chain is real and just never called.
static BLOCKING_NOTIFIER_HEAD(lx_pm_chain);
int register_pm_notifier(struct notifier_block *nb)
{
    return blocking_notifier_chain_register(&lx_pm_chain, nb);
}
int unregister_pm_notifier(struct notifier_block *nb)
{
    return blocking_notifier_chain_unregister(&lx_pm_chain, nb);
}
#endif

// end of file.

// kernel/params.c's show callback for the attribute include/linux/module.h's
// MODULE_VERSION() puts in the __modver section. libata uses MODULE_VERSION
// (DRV_VERSION), so libata-core.o stores this ADDRESS in data; the container
// has no module sysfs to call it through, but the formatter itself is real and
// is what the census needs (a function stub for a data reference is refused).
//
ssize_t __modver_version_show(KLD_MODATTR *mattr,
                              struct module_kobject *mk, char *buf)
{
    const struct module_version_attribute *vattr =
        container_of(mattr, struct module_version_attribute, mattr);
    (void)mk;
    return sprintf(buf, "%s\n", vattr->version);
}
