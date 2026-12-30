// lx_emul: PCI driver registration, the device model, config space and BARs. A driver learns
// everything about its device from the device itself, through the kernel broker: config space reads,
// BAR addresses and BAR sizes (the broker sizes BARs, since the container may not write them). A field
// the shim cannot fill stays zero, which is the state a driver handles as "capability absent".

#include <linux/kernel.h>
#include <linux/pci.h>
#include <linux/device.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/pm_runtime.h>
#include <linux/pm_qos.h>
#include <linux/pm_wakeup.h>

#include "lx_kshim.h"
#include "lx_broker.h"

#define LX_MAX_PCI_DRIVERS 8
#define LX_SIM_BAR_PHYS 0xF0000000ul
#define LX_SIM_BDF      0x00801501u

static struct lx_pci_sim_dev g_sim;
static int g_sim_present;
// the single shimmed pci function's legacy line and whether it came from
// config space (an 8259 source) or from acpi _prt (already a gsi).
static int lx_pci_irq_line;
static int lx_pci_irq_isa;
static void *g_sim_bar;
static unsigned long g_sim_bar_len;
static int g_sim_irq = -1;


void *lx_pci_sim_bar0(void) { return g_sim_bar; }
unsigned long lx_pci_sim_bar_phys(void) { return LX_SIM_BAR_PHYS; }
int lx_pci_sim_active(void) { return g_sim_present; }
int lx_pci_sim_irq(void) { return g_sim_irq; }
unsigned long lx_pci_sim_bar0_len(void) { return g_sim_bar_len; }

static struct pci_driver *lx_drivers[LX_MAX_PCI_DRIVERS];
static int lx_driver_count;

int lx_pci_sim_add(const struct lx_pci_sim_dev *d)
{
    if (!d)
        return -EINVAL;
    if (g_sim_bar)
        kfree(g_sim_bar);
    g_sim = *d;
    g_sim_bar_len = d->bar0_len ? (d->bar0_len + 0xFFF) & ~0xFFFul : 0x1000;
    g_sim_bar = kzalloc(g_sim_bar_len, GFP_KERNEL);
    if (!g_sim_bar)
        return -ENOMEM;
    g_sim_present = 1;
    lx_log("[lx_pci] simulated device ");
    lx_log_hex(d->vendor);
    lx_log(":");
    lx_log_hex(d->device);
    lx_log(" bar0 ");
    lx_log_hex((unsigned long)g_sim_bar);
    lx_log(" size ");
    lx_log_hex(g_sim_bar_len);
    lx_log("\n");
    // a driver registered before the device still gets the normal match.
    for (int i = 0; i < lx_driver_count; i++)
        lx_pci_probe_matching(lx_drivers[i]);
    return 0;
}


void lx_pci_probe_matching(struct pci_driver *drv);
void lx_pci_bind(struct pci_driver *drv, const struct pci_device_id *id,
                 unsigned int bdf);

// driver registration
static bool g_defer_probe;
void lx_pci_defer_probe(bool on) { g_defer_probe = on; }

// --kld-ids runs on the host, where there is no broker: registration must not
// even ask for it. the flag is container-side only and never reaches a boot
// with a real device.
static bool g_bus_disabled;
void lx_pci_set_bus_disabled(bool on) { g_bus_disabled = on; }

struct pci_driver *lx_pci_driver_at(int idx)
{
    return (idx >= 0 && idx < lx_driver_count) ? lx_drivers[idx] : NULL;
}

void lx_pci_probe_deferred(void)
{
    g_defer_probe = false;
    if (g_bus_disabled)
        return;
    for (int i = 0; i < lx_driver_count; i++)
        lx_pci_probe_matching(lx_drivers[i]);
}

int __pci_register_driver(struct pci_driver *drv, struct module *owner,
                          const char *mod_name)
{
    const struct pci_device_id *id;
    int n = 0;

    (void)owner;

    if (!drv)
        return -EINVAL;
    if (lx_driver_count >= LX_MAX_PCI_DRIVERS)
        return -ENOSPC;

    lx_drivers[lx_driver_count++] = drv;

    lx_log("[lx_pci] registered driver '");
    lx_log(drv->name ? drv->name : (mod_name ? mod_name : "?"));
    lx_log("'\n");

    for (id = drv->id_table; id && id->vendor; id++)
        n++;
    lx_log("[lx_pci]   id_table entries = ");
    lx_log_u((unsigned long)n);
    lx_log("\n");

    if (g_bus_disabled)
        return 0;
    if (!g_sim_present && !lx_broker_available()) {
        lx_log("[lx_pci] kernel broker not reachable - no devices bound\n");
        return 0;
    }
    if (!g_defer_probe)
        lx_pci_probe_matching(drv);
    return 0;   // registration succeeded regardless of whether a device bound
}

// a container may need one certain function of several that its driver matches (an i2c
// controller per line, the touchpad behind one of them): vendor/device id in *id.
int lx_pci_wanted(unsigned int *vendor, unsigned int *device) __attribute__((weak));
int lx_family_pre_probe_dev(struct pci_dev *pdev) __attribute__((weak));

// ask the broker for each id_table entry in turn; on the first hit, build a
// pci_dev from real config space and call the driver's probe().
void lx_pci_probe_matching(struct pci_driver *drv)
{
    const struct pci_device_id *id;

    if (g_sim_present) {
        for (id = drv->id_table; id && id->vendor; id++) {
            if ((id->vendor == PCI_ANY_ID || id->vendor == g_sim.vendor) &&
                (id->device == PCI_ANY_ID || id->device == g_sim.device) &&
                (id->subvendor == PCI_ANY_ID || id->subvendor == g_sim.subvendor) &&
                (id->subdevice == PCI_ANY_ID || id->subdevice == g_sim.subdevice)) {
                lx_log("[lx_pci] SIM MATCH ");
                lx_log(drv->name ? drv->name : "?");
                lx_log("\n");
                lx_pci_bind(drv, id, LX_SIM_BDF);
                return;
            }
        }
        return;
    }

    // a vendor-only id_table entry (virtio-pci's { REDHAT_QUMRANET, PCI_ANY_ID }) is asked for
    // as it is. The broker grants a wildcard find only to a container pinned to one bdf (the auto
    // runner's take), and refuses it with KLD_ENODEV for every other container. The policy stays
    // in the kernel, so there is no second copy of it here.
    unsigned int want_v = 0, want_d = 0;
    const int want = lx_pci_wanted && lx_pci_wanted(&want_v, &want_d) == 1;
    for (id = drv->id_table; id && id->vendor; id++) {
        if (want && (id->vendor != want_v || id->device != want_d))
            continue;
        long bdf = lx_broker_pci_find(id->vendor, id->device, 0);
        if (bdf < 0)
            continue;

        lx_log("[lx_pci] MATCH vendor=");
        lx_log_hex(id->vendor);
        lx_log(" device=");
        lx_log_hex(id->device);
        lx_log(" at bdf=");
        lx_log_u((unsigned long)((bdf >> 16) & 0xFF));
        lx_log(":");
        lx_log_u((unsigned long)((bdf >> 8) & 0xFF));
        lx_log(".");
        lx_log_u((unsigned long)(bdf & 0xFF));
        lx_log("\n");

        lx_pci_bind(drv, id, (unsigned int)bdf);
        return;
    }
    lx_log("[lx_pci] no matching device present on this machine\n");
}

void lx_acpi_attach_pci_companion(struct pci_dev *pdev) __attribute__((weak));
int lx_acpi_pci_power_on(struct pci_dev *pdev) __attribute__((weak));
int lx_acpi_pci_set_power_state(struct pci_dev *pdev, pci_power_t state)
    __attribute__((weak));

static struct pci_dev lx_pdev;
static struct pci_bus lx_pbus;
// every linux pci device has a parent: the root bus device "pci0000:00". drivers
// dereference it (e1000e: pm_runtime_suspended(pdev->dev.parent) in its phy
// status path), so it must exist. it is a plain, always-active device.
static struct device lx_pci_root_dev = { .init_name = "pci0000:00" };
static struct pci_driver *lx_bound_drv;
static unsigned int lx_pdev_bdf = 0xFFFFFFFFu;
static char lx_pdev_name[16];

void pci_unregister_driver(struct pci_driver *drv)
{
    int i;
    if (drv == lx_bound_drv && drv->remove) {
        lx_log("[lx_pci] calling driver remove()\n");
        drv->remove(&lx_pdev);
        lx_bound_drv = NULL;
    }
    for (i = 0; i < lx_driver_count; i++) {
        if (lx_drivers[i] == drv) {
            lx_log("[lx_pci] unregistered driver '");
            lx_log(drv->name ? drv->name : "?");
            lx_log("'\n");
            lx_drivers[i] = lx_drivers[--lx_driver_count];
            return;
        }
    }
}

int lx_pci_driver_count(void) { return lx_driver_count; }
struct pci_dev *lx_pci_bound_dev(void) { return lx_bound_drv ? &lx_pdev : NULL; }

// iwlwifi calls device_release_driver() from its async firmware failure path.
// the container has no bus to unbind, so mark the device released and let
// lx_main leave the serving loop with a nonzero status.
static int lx_pci_released;
void lx_pci_mark_released(void) { lx_pci_released = 1; }
int lx_pci_was_released(void) { return lx_pci_released; }

unsigned int lx_pci_own_bdf(void) { return lx_pdev_bdf; }
// the device is granted, the driver has not touched it yet.
__attribute__((weak)) int lx_family_pre_probe(void) { return 0; }

int lx_irq_requested(unsigned int irq);
unsigned int lx_pci_own_irq(void)
{
    if (lx_bound_drv) {
        unsigned int irq = (unsigned int)lx_pdev.irq;
        if (irq && lx_irq_requested(irq))
            return irq;
    }
    return 0;
}

unsigned int lx_pci_bdf_of(const struct pci_dev *dev)
{
    return (dev == &lx_pdev) ? lx_pdev_bdf : 0xFFFFFFFFu;
}

// the host bridge 00:00.0 as a read-only device (pci_get_domain_bus_and_slot
// below): its config reads go through the broker's HOST_CFG_READ op, which
// only a family with manifest host_bridge_read 1 gets; writes are refused.
//
static struct pci_dev lx_host_bridge;
static bool lx_host_bridge_ready;

// config space, via the broker
// a failed read returns all-ones, as a real bus does for an absent register,
// and a PCIBIOS error code, as upstream's accessors do.
static int lx_cfg_read(const struct pci_dev *dev, int where, int width, u32 *val)
{
    unsigned int bdf = lx_pci_bdf_of(dev);
    long v;
    if (g_sim_present && bdf == LX_SIM_BDF) {
        u32 r = 0;
        if (where < 0 || where + width > 256)
            return PCIBIOS_BAD_REGISTER_NUMBER;
        for (int i = 0; i < width; i++)
            r |= (u32)g_sim.config[where + i] << (8 * i);
        *val = r;
        return PCIBIOS_SUCCESSFUL;
    }
    if (dev == &lx_host_bridge && lx_host_bridge_ready) {
        v = lx_broker_call(LX_KLD_OP_HOST_CFG_READ, (unsigned long)where,
                           (unsigned long)width, 0, 0);
        if (v < 0) {
            *val = ~0u;
            return PCIBIOS_BAD_REGISTER_NUMBER;
        }
        *val = (u32)v;
        return PCIBIOS_SUCCESSFUL;
    }
    if (bdf == 0xFFFFFFFFu) {
        *val = ~0u;
        return PCIBIOS_DEVICE_NOT_FOUND;
    }
    v = lx_broker_cfg_read(bdf, (unsigned int)where, (unsigned int)width);
    if (v < 0) {
        *val = ~0u;
        return PCIBIOS_BAD_REGISTER_NUMBER;
    }
    *val = (u32)v;
    return PCIBIOS_SUCCESSFUL;
}

static int lx_cfg_write(const struct pci_dev *dev, int where, int width, u32 val)
{
    unsigned int bdf = lx_pci_bdf_of(dev);
    if (g_sim_present && bdf == LX_SIM_BDF) {
        if (where < 0 || where + width > 256)
            return PCIBIOS_BAD_REGISTER_NUMBER;
        for (int i = 0; i < width; i++)
            g_sim.config[where + i] = (u8)(val >> (8 * i));
        return PCIBIOS_SUCCESSFUL;
    }
    if (dev == &lx_host_bridge) {
        lx_log("[lx_pci] host bridge config write refused (read-only)\n");
        return PCIBIOS_SET_FAILED;
    }
    if (bdf == 0xFFFFFFFFu)
        return PCIBIOS_DEVICE_NOT_FOUND;
    long r = lx_broker_cfg_write(bdf, (unsigned int)where, (unsigned int)width, val);
    if (r < 0)
        return PCIBIOS_SET_FAILED;   // includes the broker refusing a bar/msi write
    return PCIBIOS_SUCCESSFUL;
}

int pci_read_config_byte(const struct pci_dev *dev, int where, u8 *val)
{
    u32 v; int r = lx_cfg_read(dev, where, 1, &v); *val = (u8)v; return r;
}

int pci_read_config_word(const struct pci_dev *dev, int where, u16 *val)
{
    u32 v; int r = lx_cfg_read(dev, where, 2, &v); *val = (u16)v; return r;
}

int pci_read_config_dword(const struct pci_dev *dev, int where, u32 *val)
{
    return lx_cfg_read(dev, where, 4, val);
}

int pci_write_config_byte(const struct pci_dev *dev, int where, u8 val)  { return lx_cfg_write(dev, where, 1, val); }
int pci_write_config_word(const struct pci_dev *dev, int where, u16 val) { return lx_cfg_write(dev, where, 2, val); }
int pci_write_config_dword(const struct pci_dev *dev, int where, u32 val) { return lx_cfg_write(dev, where, 4, val); }

static u8 lx_find_cap(struct pci_dev *dev, int cap)
{
    u16 status;
    u8 pos;
    if (pci_read_config_word(dev, PCI_STATUS, &status) || !(status & PCI_STATUS_CAP_LIST))
        return 0;
    pci_read_config_byte(dev, PCI_CAPABILITY_LIST, &pos);
    for (int guard = 0; pos >= 0x40 && guard < 48; guard++) {
        u8 id, next;
        pos &= ~3;
        pci_read_config_byte(dev, pos, &id);
        if (id == 0xFF)
            break;
        if (id == cap)
            return pos;
        pci_read_config_byte(dev, pos + 1, &next);
        pos = next;
    }
    return 0;
}

u8 pci_find_capability(struct pci_dev *dev, int cap) { return lx_find_cap(dev, cap); }

// continue the walk from a capability already found: upstream starts at
// pos + PCI_CAP_LIST_NEXT (the next-capability pointer inside the entry), not
// at pos itself. virtio-pci enumerates every VNDR capability (common/isr/
// notify/device cfg) with this, so returning pos again made its for-loop spin
// on the same entry forever.
u8 pci_find_next_capability(struct pci_dev *dev, u8 pos, int cap)
{
    u8 next;
    // __pci_find_next_cap_ttl() reads the entry's "next" byte first and walks
    // from there; a read failure is a chain end.
    if (pci_read_config_byte(dev, pos + PCI_CAP_LIST_NEXT, &next))
        return 0;
    pos = next;
    for (int guard = 0; pos >= 0x40 && guard < 48; guard++) {
        u8 id, n;
        pos &= ~3;
        pci_read_config_byte(dev, pos, &id);
        if (id == 0xFF)
            break;
        if (id == cap)
            return pos;
        pci_read_config_byte(dev, pos + 1, &n);
        pos = n;
    }
    return 0;
}

// extended capabilities live at 0x100+, which needs ECAM; the broker does not map
// ECAM yet, so they are absent.
u16 pci_find_ext_capability(struct pci_dev *dev, int cap) { (void)dev; (void)cap; return 0; }

// pcie capability accessors (mirrors drivers/pci/access.c)
static bool lx_pcie_reg_ok(struct pci_dev *dev, int pos)
{
    if (!pci_is_pcie(dev))
        return false;
    switch (pos) {
    case PCI_EXP_FLAGS: case PCI_EXP_DEVCAP: case PCI_EXP_DEVCTL: case PCI_EXP_DEVSTA:
    case PCI_EXP_LNKCAP: case PCI_EXP_LNKCTL: case PCI_EXP_LNKSTA:
    case PCI_EXP_DEVCAP2: case PCI_EXP_DEVCTL2: case PCI_EXP_DEVSTA2:
    case PCI_EXP_LNKCAP2: case PCI_EXP_LNKCTL2: case PCI_EXP_LNKSTA2:
        return true;
    default:
        return false;
    }
}

int pcie_capability_read_word(struct pci_dev *dev, int pos, u16 *val)
{
    *val = 0;
    if (pos & 1)
        return PCIBIOS_BAD_REGISTER_NUMBER;
    if (!lx_pcie_reg_ok(dev, pos))
        return 0;   // upstream: unimplemented register reads as 0
    return pci_read_config_word(dev, pci_pcie_cap(dev) + pos, val);
}

int pcie_capability_read_dword(struct pci_dev *dev, int pos, u32 *val)
{
    *val = 0;
    if (pos & 3)
        return PCIBIOS_BAD_REGISTER_NUMBER;
    if (!lx_pcie_reg_ok(dev, pos))
        return 0;
    return pci_read_config_dword(dev, pci_pcie_cap(dev) + pos, val);
}

int pcie_capability_write_word(struct pci_dev *dev, int pos, u16 val)
{
    if (pos & 1)
        return PCIBIOS_BAD_REGISTER_NUMBER;
    if (!lx_pcie_reg_ok(dev, pos))
        return 0;
    return pci_write_config_word(dev, pci_pcie_cap(dev) + pos, val);
}

static volatile unsigned int lx_pcie_cap_lock;

int pcie_capability_clear_and_set_word_unlocked(struct pci_dev *dev, int pos, u16 clear, u16 set)
{
    u16 val;
    int ret = pcie_capability_read_word(dev, pos, &val);
    if (ret)
        return ret;
    val &= ~clear;
    val |= set;
    return pcie_capability_write_word(dev, pos, val);
}

int pcie_capability_clear_and_set_word_locked(struct pci_dev *dev, int pos, u16 clear, u16 set)
{
    lx_flock(&lx_pcie_cap_lock);
    int r = pcie_capability_clear_and_set_word_unlocked(dev, pos, clear, set);
    lx_funlock(&lx_pcie_cap_lock);
    return r;
}

// ASPM: clear the requested states in the device's own Link Control. Upstream
// also reprograms the upstream bridge; the container is not granted the
// bridge, so only the endpoint side changes (link stays in L0 either way, the
// purpose of every disable request).
static int lx_disable_link_state(struct pci_dev *pdev, int state)
{
    u16 clr = 0;
    if (state & PCIE_LINK_STATE_L0S)
        clr |= PCI_EXP_LNKCTL_ASPM_L0S;
    if (state & PCIE_LINK_STATE_L1)
        clr |= PCI_EXP_LNKCTL_ASPM_L1;
    if (!clr)
        return 0;
    return pcie_capability_clear_and_set_word_unlocked(pdev, PCI_EXP_LNKCTL, clr, 0);
}

int pci_disable_link_state(struct pci_dev *pdev, int state)        { return lx_disable_link_state(pdev, state); }
int pci_disable_link_state_locked(struct pci_dev *pdev, int state) { return lx_disable_link_state(pdev, state); }

// enable / master / regions
// upstream pci_enable_device -> do_pci_enable_device -> pci_set_power_state(D0):
// PMCSR's state field goes to D0 and, on ACPI systems, the companion's _PS0
// runs (acpi_pci_set_power_state). both happen on the first enable only.
static void lx_pci_power_on(struct pci_dev *dev)
{
    if (dev->pm_cap) {
        u16 pmcsr = 0;

        pci_read_config_word(dev, dev->pm_cap + PCI_PM_CTRL, &pmcsr);
        pmcsr &= ~PCI_PM_CTRL_STATE_MASK;
        pci_write_config_word(dev, dev->pm_cap + PCI_PM_CTRL, pmcsr);
        lx_log("[lx_pci] PMCSR -> D0 at cap ");
        lx_log_hex(dev->pm_cap);
        lx_log("\n");
    }
    if (lx_acpi_pci_power_on)
        lx_acpi_pci_power_on(dev);
}

int pci_enable_device_mem(struct pci_dev *dev)
{
    int first = atomic_read(&dev->enable_cnt) == 0;

    if (g_sim_present && lx_pci_bdf_of(dev) == LX_SIM_BDF) {
        dev->current_state = PCI_D0;
        atomic_inc(&dev->enable_cnt);
        if (first)
            lx_pci_power_on(dev);
        return 0;
    }
    long r = lx_broker_enable(lx_pci_bdf_of(dev));
    if (r < 0)
        return -EIO;
    dev->current_state = PCI_D0;
    atomic_inc(&dev->enable_cnt);
    if (first)
        lx_pci_power_on(dev);
    return 0;
}

int pci_enable_device(struct pci_dev *dev) { return pci_enable_device_mem(dev); }

// pcim_* is the devres-managed wrapper. the container's device teardown already
// releases the broker grant, so enable is the real operation and the mapping
// table is per-pdev bookkeeping.
int pcim_enable_device(struct pci_dev *pdev)
{
    return pci_enable_device(pdev);
}

struct lx_pcim_table {
    struct pci_dev *pdev;
    void __iomem *bar[6];
};
static struct lx_pcim_table g_pcim[8];

static struct lx_pcim_table *lx_pcim_slot(struct pci_dev *pdev, bool create)
{
    for (int i = 0; i < 8; i++)
        if (g_pcim[i].pdev == pdev)
            return &g_pcim[i];
    if (!create)
        return NULL;
    for (int i = 0; i < 8; i++) {
        if (!g_pcim[i].pdev) {
            memset(&g_pcim[i], 0, sizeof(g_pcim[i]));
            g_pcim[i].pdev = pdev;
            return &g_pcim[i];
        }
    }
    return NULL;
}

// (linux: pcim_iomap_regions_request_all) request all six BAR ranges, then
// iomap the ones in @mask. on failure Linux frees what it took; so do we.
int pcim_iomap_regions_request_all(struct pci_dev *pdev, int mask, const char *name)
{
    struct lx_pcim_table *t;
    int bar, ret;

    for (bar = 0; bar < PCI_STD_NUM_BARS; bar++) {
        ret = pci_request_region(pdev, bar, name);
        if (ret)
            goto err_release;
    }

    t = lx_pcim_slot(pdev, true);
    if (!t) {
        ret = -ENOMEM;
        goto err_release;
    }

    for (bar = 0; bar < PCI_STD_NUM_BARS; bar++) {
        if (!(mask & (1 << bar)))
            continue;
        if (t->bar[bar])
            continue;
        t->bar[bar] = pci_iomap(pdev, bar, 0);
        if (!t->bar[bar]) {
            // Linux: a failure at bar 0 is the legacy table, later bars are a
            // bad BAR - the same distinction it reports.
            ret = bar > 0 ? -EINVAL : -ENOMEM;
            goto err_unmap;
        }
    }
    return 0;

err_unmap:
    while (--bar >= 0) {
        if ((mask & (1 << bar)) && t->bar[bar]) {
            pci_iounmap(pdev, t->bar[bar]);
            t->bar[bar] = NULL;
        }
    }
err_release:
    for (int b = 0; b < PCI_STD_NUM_BARS; b++)
        pci_release_region(pdev, b);
    return ret;
}

// (linux: pcim_iomap_regions, the deprecated one) request + iomap each bar in
// @mask and put it in the legacy table.
int pcim_iomap_regions(struct pci_dev *pdev, int mask, const char *name)
{
    struct lx_pcim_table *t;
    int bar, ret;

    t = lx_pcim_slot(pdev, true);
    if (!t)
        return -ENOMEM;

    for (bar = 0; bar < PCI_STD_NUM_BARS; bar++) {
        if (!(mask & (1 << bar)))
            continue;
        ret = pci_request_region(pdev, bar, name);
        if (ret)
            goto err;
        if (t->bar[bar])
            continue;
        t->bar[bar] = pci_iomap(pdev, bar, 0);
        if (!t->bar[bar]) {
            ret = bar > 0 ? -EINVAL : -ENOMEM;
            pci_release_region(pdev, bar);
            goto err;
        }
    }
    return 0;

err:
    while (--bar >= 0) {
        if (!(mask & (1 << bar)))
            continue;
        if (t->bar[bar]) {
            pci_iounmap(pdev, t->bar[bar]);
            t->bar[bar] = NULL;
        }
        pci_release_region(pdev, bar);
    }
    return ret;
}

void __iomem * const *pcim_iomap_table(struct pci_dev *pdev)
{
    struct lx_pcim_table *t = lx_pcim_slot(pdev, true);
    return t ? t->bar : NULL;
}

void __iomem *pcim_iomap(struct pci_dev *pdev, int bar, unsigned long maxlen)
{
    struct lx_pcim_table *t = lx_pcim_slot(pdev, true);
    if (!t || bar < 0 || bar > 5)
        return NULL;
    if (!t->bar[bar])
        t->bar[bar] = pci_iomap(pdev, bar, maxlen);
    return t->bar[bar];
}

void pci_disable_device(struct pci_dev *dev)
{
    lx_broker_disable(lx_pci_bdf_of(dev));
    dev->is_busmaster = 0;
    atomic_dec(&dev->enable_cnt);
}

// the broker's ENABLE op turns bus mastering on together with memory decode;
// set_master records it.
void pci_set_master(struct pci_dev *dev)
{
    if (!(g_sim_present && lx_pci_bdf_of(dev) == LX_SIM_BDF))
        lx_broker_enable(lx_pci_bdf_of(dev));
    dev->is_busmaster = 1;
}
void pci_clear_master(struct pci_dev *dev) { if (!(g_sim_present && lx_pci_bdf_of(dev) == LX_SIM_BDF)) lx_broker_disable(lx_pci_bdf_of(dev)); dev->is_busmaster = 0; }

// drivers/pci/pci.c pci_intx(): toggle PCI_COMMAND's INTx disable bit. the
// command register is a config write the broker allows (only BARs, the rom and
// the MSI/MSI-X bodies are refused), so this is upstream's own body. hda_intel
// calls it after request_irq to turn the legacy line off when the MSI vector it
// got is the one it uses.
void pci_intx(struct pci_dev *pdev, int enable)
{
    u16 pci_command, new;

    pci_read_config_word(pdev, PCI_COMMAND, &pci_command);
    if (enable)
        new = pci_command & ~PCI_COMMAND_INTX_DISABLE;
    else
        new = pci_command | PCI_COMMAND_INTX_DISABLE;
    if (new == pci_command)
        return;
    pci_write_config_word(pdev, PCI_COMMAND, new);
}

int lx_pci_irq_is_isa(unsigned int irq)
{
    return lx_pci_irq_isa && lx_pci_irq_line != 0 && (int)irq == lx_pci_irq_line;
}

int lx_pci_legacy_line(void)
{
    return lx_pci_irq_line;
}

// acpi _prt fills in the gsi for a function whose config line is unassigned;
// that number is already an ioapic gsi, not an 8259 source.
void lx_pci_set_acpi_irq(struct pci_dev *dev, unsigned int gsi)
{
    lx_pci_irq_line = (int)gsi;
    lx_pci_irq_isa = 0;
    dev->irq = (int)gsi;
}

// upstream's msi_enabled global (true unless "pci=nomsi"). vmxnet3's probe
// asks it before choosing msi over intx; the container's broker can program an
// msi/msi-x vector, so answer the normal yes instead of aborting.
#ifdef KLD_LX618
bool pci_msi_enabled(void)
#else
int pci_msi_enabled(void)
#endif
{
    return true;
}

int lx_msix_irq(int nr);
int lx_soft_msix_alloc(struct pci_dev *dev, unsigned int maxvec);
int lx_soft_msix_irq(struct pci_dev *dev, int nr);
int pci_alloc_irq_vectors(struct pci_dev *dev, unsigned int minvec,
                          unsigned int maxvec, unsigned int flags)
{
    if (minvec < 1)
        minvec = 1;
    if (g_sim_present || lx_nic_model_active()) {
        unsigned int irq;
        if (minvec > 1) {
            int n = lx_soft_msix_alloc(dev, maxvec);
            if (n < (int)minvec)
                return -ENOSPC;
            return n;
        }
        if (lx_irq_alloc_soft(&irq))
            return -ENOSPC;
        dev->irq = (int)irq;
        g_sim_irq = (int)irq;
        return 1;
    }
    // upstream's order: msi-x, then msi, then intx (whichever the caller allows). qemu's
    // xhci advertises msi-x only, so that branch carries it and the broker programs the
    // table. a driver that also takes intx must still try msi-x before the legacy line.
    {
        if ((flags & PCI_IRQ_MSIX) && dev->msix_cap) {
            // the generic helper builds an entries array of maxvec; a container
            // can hold at most LX_IRQ_MAX handles, and 16 is well above what a
            // single device needs here.
            struct msix_entry entries[16];
            unsigned int want = maxvec < 16 ? maxvec : 16;
            for (unsigned int i = 0; i < want; i++)
                entries[i].entry = i;
            int n = pci_enable_msix_range(dev, entries, (int)minvec, (int)want);
            if (n > 0) {
                dev->irq = (int)entries[0].vector;
                return n;
            }
        }
        if ((flags & PCI_IRQ_MSI) && minvec == 1 && pci_enable_msi(dev) == 0)
            return 1;
    }
    if (minvec > 1)
        return -ENOSPC;
    int irq = lx_pci_irq_line ? lx_pci_irq_line : dev->irq;
    if (irq > 0 && irq < 256) {
        dev->irq = irq;
        return 1;
    }
    return -ENOSPC;
}
int pci_irq_vector(struct pci_dev *dev, unsigned int nr)
{
    if (dev->msix_enabled) {
        int r = lx_soft_msix_irq(dev, (int)nr);
        if (r >= 0)
            return r;
        return lx_msix_irq((int)nr);
    }
    return nr ? -EINVAL : dev->irq;
}

// the container serves one irq vector per device, so this offers one and returns ENOSPC if
// more are required. upstream then falls back to INTx.
int pci_alloc_irq_vectors_affinity(struct pci_dev *dev, unsigned int min_vecs,
                                   unsigned int max_vecs, unsigned int flags,
                                   struct irq_affinity *affd)
{
    (void)affd;
    if (min_vecs > 1)
        return -ENOSPC;
    int n = pci_alloc_irq_vectors(dev, 1, max_vecs, flags);
    return n > 0 ? n : -ENOSPC;
}
void pci_free_irq_vectors(struct pci_dev *dev)
{
    if (dev->msix_enabled) pci_disable_msix(dev);
    if (dev->msi_enabled)  pci_disable_msi(dev);
}
int pci_try_set_mwi(struct pci_dev *dev) { (void)dev; return 0; }

// MWI (memory-write-invalidate) is a cache-coherency hint for the bus. The
// container's MMIO is uncached and the broker owns command-register decode, so
// the hint changes nothing; answer success like pci_try_set_mwi rather than
// rewrite PCI_COMMAND, which can drop MEMORY decode.
int pci_set_mwi(struct pci_dev *dev) { (void)dev; return 0; }
void pci_clear_mwi(struct pci_dev *dev) { (void)dev; }

// the whole BAR is already mapped by the broker grant; pci_ioremap_bar is the
// upstream shortcut for "map this bar whole".
void __iomem *pci_ioremap_bar(struct pci_dev *pdev, int bar)
{
    return pci_iomap(pdev, bar, 0);
}

// PCI-X maximum memory read byte count is in the PCI-X command register. This
// is a real config round-trip: the broker owns config writes, so a refused
// write surfaces as its error.
int pcix_get_mmrbc(struct pci_dev *dev)
{
    u32 cmd;
    u8 cap = pci_find_capability(dev, PCI_CAP_ID_PCIX);

    if (!cap)
        return -EINVAL;
    if (pci_read_config_dword(dev, cap + PCI_X_CMD, &cmd))
        return -EIO;

    switch ((cmd >> 12) & 7) {
    case 0: return 512;
    case 1: return 1024;
    case 2: return 2048;
    case 3: return 4096;
    default: return 1024;
    }
}

int pcix_set_mmrbc(struct pci_dev *dev, int mmrbc)
{
    u32 cmd, enc;
    u8 cap = pci_find_capability(dev, PCI_CAP_ID_PCIX);

    switch (mmrbc) {
    case 512:  enc = 0; break;
    case 1024: enc = 1; break;
    case 2048: enc = 2; break;
    case 4096: enc = 3; break;
    default:   return -EINVAL;
    }
    if (!cap)
        return -EINVAL;
    if (pci_read_config_dword(dev, cap + PCI_X_CMD, &cmd))
        return -EIO;
    cmd &= ~(7u << 12);
    cmd |= enc << 12;
    return pci_write_config_dword(dev, cap + PCI_X_CMD, cmd);
}

const struct pci_device_id *pci_match_id(const struct pci_device_id *ids,
                                         struct pci_dev *dev)
{
    for (; ids && ids->vendor; ids++)
        if ((ids->vendor == PCI_ANY_ID || ids->vendor == dev->vendor) &&
            (ids->device == PCI_ANY_ID || ids->device == dev->device) &&
            (ids->subvendor == PCI_ANY_ID || ids->subvendor == dev->subsystem_vendor) &&
            (ids->subdevice == PCI_ANY_ID || ids->subdevice == dev->subsystem_device) &&
            ((ids->class ^ dev->class) & ids->class_mask) == 0)
            return ids;
    return NULL;
}

int pci_select_bars(struct pci_dev *dev, unsigned long flags)
{
    int i, bars = 0;
    for (i = 0; i < PCI_NUM_RESOURCES && i < 6; i++)
        if (pci_resource_flags(dev, i) & flags)
            bars |= (1 << i);
    return bars;
}

// the broker grants the device, but the range bookkeeping is real: a BAR claim
// goes through request_region()/__request_mem_region() so a second claim of an
// overlapping range answers -EBUSY exactly as on Linux. (linux:
// __pci_request_region / __pci_request_selected_regions)
static int lx_pci_request_region(struct pci_dev *pdev, int bar,
                                 const char *res_name, int exclusive)
{
    if (bar < 0 || bar >= PCI_STD_NUM_BARS)
        return -EINVAL;
    if (pci_resource_len(pdev, bar) == 0)
        return 0;
    if (pci_resource_flags(pdev, bar) & IORESOURCE_IO) {
        if (!request_region(pci_resource_start(pdev, bar),
                            pci_resource_len(pdev, bar), res_name))
            goto err_out;
    } else if (pci_resource_flags(pdev, bar) & IORESOURCE_MEM) {
        if (!__request_mem_region(pci_resource_start(pdev, bar),
                                  pci_resource_len(pdev, bar), res_name,
                                  exclusive))
            goto err_out;
    }
    return 0;

err_out:
    pci_warn(pdev, "BAR %d: can't reserve region\n", bar);
    return -EBUSY;
}

static int lx_pci_request_selected_regions(struct pci_dev *pdev, int bars,
                                           const char *res_name, int exclusive)
{
    int i;

    for (i = 0; i < PCI_STD_NUM_BARS; i++)
        if (bars & (1 << i))
            if (lx_pci_request_region(pdev, i, res_name, exclusive))
                goto err_out;
    return 0;

err_out:
    while (--i >= 0)
        if (bars & (1 << i))
            pci_release_region(pdev, i);
    return -EBUSY;
}

int pci_request_selected_regions_exclusive(struct pci_dev *pdev, int bars, const char *name)
{
    return lx_pci_request_selected_regions(pdev, bars, name, IORESOURCE_EXCLUSIVE);
}
int pci_request_selected_regions(struct pci_dev *pdev, int bars, const char *name)
{
    return lx_pci_request_selected_regions(pdev, bars, name, 0);
}
void pci_release_selected_regions(struct pci_dev *pdev, int bars)
{
    for (int i = 0; i < PCI_STD_NUM_BARS; i++)
        if (bars & (1 << i))
            pci_release_region(pdev, i);
}
int pci_request_regions(struct pci_dev *pdev, const char *name)
{
    return pci_request_selected_regions(pdev, (1 << PCI_STD_NUM_BARS) - 1, name);
}
void pci_release_regions(struct pci_dev *pdev)
{
    pci_release_selected_regions(pdev, (1 << PCI_STD_NUM_BARS) - 1);
}

// save: the standard header dwords. restore: everything EXCEPT the BARs and
// the rom (the broker owns decode and refuses those writes anyway).
int pci_save_state(struct pci_dev *dev)
{
    for (int i = 0; i < 16; i++)
        pci_read_config_dword(dev, i * 4, &dev->saved_config_space[i]);
    dev->state_saved = true;
    return 0;
}

void pci_restore_state(struct pci_dev *dev)
{
    if (!dev->state_saved)
        return;
    for (int i = 15; i >= 0; i--) {
        if (i >= 4 && i <= 9)
            continue;   // bars
        if (i == 12 || i == 0 || i == 2)
            continue;   // rom, ids, class (read-only)
        pci_write_config_dword(dev, i * 4, dev->saved_config_space[i]);
    }
}

// power management. Wake stays at the answer that the container never suspends, so no wake
// source is armed. The state machine itself is real: PMCSR is written, the mandatory delays
// are kept, and the state is read back. A driver's suspend and resume path therefore sees
// what the device did, not what it asked for.
int pci_enable_wake(struct pci_dev *dev, pci_power_t state, bool enable)
{
    (void)dev; (void)state; (void)enable;
    return 0;
}

// drivers/pci/pci.h pci_no_d1d2(): the device or its upstream bridge may
// forbid D1/D2 even when the PM capability advertises them.
static bool lx_pci_no_d1d2(struct pci_dev *dev)
{
    return dev->no_d1d2 ||
           (dev->bus && dev->bus->self && dev->bus->self->no_d1d2);
}

// upstream pci_platform_power_transition(): the firmware gets the first say
// through the ACPI companion's _PSn. Without CONFIG_ACPI there is no hook and
// the PMCSR transition is the whole operation, which is upstream's -ENODEV
// path (it does not fail the transition).
static int lx_pci_platform_power_transition(struct pci_dev *dev,
                                            pci_power_t state)
{
    if (!lx_acpi_pci_set_power_state)
        return -ENODEV;
    return lx_acpi_pci_set_power_state(dev, state);
}

// upstream pci_set_low_power_state(): write PMCSR's state field. -EIO without
// a PM capability (there is no register to write), -EINVAL for a transition
// that would skip D0 (D3 -> D1 must go through D0 first), -EIO for a D1/D2 the
// device does not advertise. The state recorded afterwards is the one the
// device reports: a refused write must not look like a suspend.
static int lx_pci_set_low_power_state(struct pci_dev *dev, pci_power_t state)
{
    u16 pmcsr;

    if (!dev->pm_cap)
        return -EIO;
    if (dev->current_state <= PCI_D3cold && dev->current_state > state)
        return -EINVAL;
    if ((state == PCI_D1 && !dev->d1_support) ||
        (state == PCI_D2 && !dev->d2_support))
        return -EIO;
    if (dev->current_state == state)
        return 0;

    pci_read_config_word(dev, dev->pm_cap + PCI_PM_CTRL, &pmcsr);
    if (PCI_POSSIBLE_ERROR(pmcsr)) {
        /* no answer at all: the link behind the device is already off, so it
         * is in D3cold whatever it was asked for. */
        dev->current_state = PCI_D3cold;
        return -EIO;
    }
    pmcsr &= ~PCI_PM_CTRL_STATE_MASK;
    pmcsr |= state & PCI_PM_CTRL_STATE_MASK;
    pci_write_config_word(dev, dev->pm_cap + PCI_PM_CTRL, pmcsr);

    /* PCI PM 1.2 mandatory transition delays before config space may be
     * touched again (drivers/pci/pci.h: PCI_PM_D3HOT_WAIT, PCI_PM_D2_DELAY). */
    if (state == PCI_D3hot)
        msleep(10);
    else if (state == PCI_D2)
        udelay(200);

    pci_read_config_word(dev, dev->pm_cap + PCI_PM_CTRL, &pmcsr);
    dev->current_state = pmcsr & PCI_PM_CTRL_STATE_MASK;
    if (dev->current_state != state) {
        lx_log("[lx_pci] PMCSR refused state ");
        lx_log_u((unsigned long)state);
        lx_log(", device is in ");
        lx_log_u((unsigned long)dev->current_state);
        lx_log("\n");
    }
    return 0;
}

// upstream pci_power_up(): force the whole PMCSR word to 0 (that also clears
// PME_En and PME_Status), keep the transition delay and report 1 when the
// device may have reset its BARs on the way out of D3hot. The ACPI companion
// runs _PS0 first and its result does not decide the outcome, exactly as
// upstream, where a missing PM capability leaves the platform state.
static int lx_pci_power_up(struct pci_dev *dev)
{
    bool need_restore;
    pci_power_t regstate;
    u16 pmcsr;

    lx_pci_platform_power_transition(dev, PCI_D0);

    if (!dev->pm_cap) {
        dev->current_state = PCI_D0;
        return -EIO;
    }

    pci_read_config_word(dev, dev->pm_cap + PCI_PM_CTRL, &pmcsr);
    if (PCI_POSSIBLE_ERROR(pmcsr)) {
        dev->current_state = PCI_D3cold;
        return -EIO;
    }

    regstate = pmcsr & PCI_PM_CTRL_STATE_MASK;
    need_restore = (regstate == PCI_D3hot || dev->current_state >= PCI_D3hot) &&
                   !(pmcsr & PCI_PM_CTRL_NO_SOFT_RESET);
    if (regstate != PCI_D0) {
        pci_write_config_word(dev, dev->pm_cap + PCI_PM_CTRL, 0);
        if (regstate == PCI_D3hot)
            msleep(10);
        else if (regstate == PCI_D2)
            udelay(200);
    }
    dev->current_state = PCI_D0;
    return need_restore ? 1 : 0;
}

// drivers/pci/pci.c __pci_set_power_state(), without the bus walk. A driver
// that asks for a state the device or the bridge does not support gets 0, not
// an error: many call this blind in their resume path. The BARs are assigned
// by the kernel, not by the container, so a D3hot exit cannot lose them here
// and nothing needs restoring (upstream's pci_restore_bars step).
int pci_set_power_state(struct pci_dev *dev, pci_power_t state)
{
    int error, ret;

    if (!dev)
        return -EINVAL;

    if (state > PCI_D3cold)
        state = PCI_D3cold;
    else if (state < PCI_D0)
        state = PCI_D0;
    else if ((state == PCI_D1 || state == PCI_D2) &&
             (lx_pci_no_d1d2(dev) || !dev->pm_cap))
        return 0;

    if (dev->current_state == state)
        return 0;

    if (state == PCI_D0) {
        ret = lx_pci_power_up(dev);
        if (ret < 0) {
            if (dev->current_state == PCI_D0)
                return 0;
            return ret;
        }
        return 0;
    }

    if (state >= PCI_D3hot && (dev->dev_flags & PCI_DEV_FLAGS_NO_D3))
        return 0;

    if (state == PCI_D3cold) {
        /* D3cold is D3hot plus the platform removing power. With no ACPI
         * power resources that second half cannot happen and the device stays
         * in D3hot; upstream then returns the D3hot result. */
        error = lx_pci_set_low_power_state(dev, PCI_D3hot);
        if (lx_pci_platform_power_transition(dev, PCI_D3cold))
            return error;
        dev->current_state = PCI_D3cold;
        return 0;
    }

    error = lx_pci_set_low_power_state(dev, state);
    if (lx_pci_platform_power_transition(dev, state))
        return error;
    return 0;
}
int pci_set_power_state_locked(struct pci_dev *dev, pci_power_t state)
{
    return pci_set_power_state(dev, state);
}

// a container never suspends and keeps every device powered, so D0 is right for any event.
// xhci then holds a runtime-PM reference instead of allowing autosuspend.
pci_power_t pci_choose_state(struct pci_dev *dev, pm_message_t state)
{
    (void)dev; (void)state;
    return PCI_D0;
}

// upstream pci_wake_from_d3(): prefer D3cold when the device can signal PME# from there.
// pci_enable_wake() above gives the no-suspend answer.
int pci_wake_from_d3(struct pci_dev *dev, bool enable)
{
    return pci_pme_capable(dev, PCI_D3cold) ?
           pci_enable_wake(dev, PCI_D3cold, enable) :
           pci_enable_wake(dev, PCI_D3hot, enable);
}

// (linux: pci_pme_capable) true when the device can signal PME# from @state.
// pme_support bit N = PME# from D<N>, filled from the PM capability above.
bool pci_pme_capable(struct pci_dev *dev, pci_power_t state)
{
    if (!dev || !dev->pm_cap)
        return false;
    return !!(dev->pme_support & (1 << state));
}
int pci_prepare_to_sleep(struct pci_dev *dev) { (void)dev; return -EIO; }
bool pci_dev_run_wake(struct pci_dev *dev)    { (void)dev; return false; }

int __pm_runtime_resume(struct device *dev, int rpmflags) { (void)dev; (void)rpmflags; return 1; }
int __pm_runtime_idle(struct device *dev, int rpmflags)   { (void)dev; (void)rpmflags; return -EAGAIN; }
int __pm_runtime_suspend(struct device *dev, int rpmflags) { (void)dev; (void)rpmflags; return -EAGAIN; }
int pm_schedule_suspend(struct device *dev, unsigned int delay) { (void)dev; (void)delay; return -EAGAIN; }
int device_set_wakeup_enable(struct device *dev, bool enable) { (void)dev; (void)enable; return 0; }
int device_wakeup_enable(struct device *dev) { (void)dev; return 0; }

// cpu latency qos: no cpuidle governor in the container to constrain.
// no cpu idle states to constrain in a container; the request is still
// tracked so _request_active tells added from never added.
static struct pm_qos_constraints lx_cpu_latency_qos;
void cpu_latency_qos_add_request(struct pm_qos_request *req, s32 value) { (void)value; req->qos = &lx_cpu_latency_qos; }
void cpu_latency_qos_update_request(struct pm_qos_request *req, s32 new_value) { (void)req; (void)new_value; }
void cpu_latency_qos_remove_request(struct pm_qos_request *req) { req->qos = NULL; }
bool cpu_latency_qos_request_active(struct pm_qos_request *req) { return req->qos == &lx_cpu_latency_qos; }

// MMIO: BAR mapping through the broker
struct lx_bar_map {
    resource_size_t start;
    resource_size_t len;
    void *va;
};
static struct lx_bar_map lx_bars[6];

// ioremap(phys) is only legitimate for a phys inside one of OUR granted BARs.
// Any other address is refused loudly - a container has no business mapping
// physical memory it was not granted.
// a family may own one more window than its bars (i915 render only: the ggtt
// entries by their own address).
__attribute__((weak)) void __iomem *lx_family_ioremap(unsigned long phys, unsigned long size)
{
    (void)phys; (void)size;
    return NULL;
}

void __iomem *ioremap(resource_size_t offset, unsigned long size)
{
    lx_log("[lx_pci] ioremap off=");
    lx_log_hex((unsigned int)offset);
    lx_log(" size=");
    lx_log_u(size);
    lx_log("\n");
#ifdef KLD_MMIO_SIM
    // a register model claimed this range: the model lives at the physical
    // address and the MMIO accessors dispatch there.
    if (lx_mmio_sim_claimed((unsigned long)offset, (unsigned long)size))
        return (void __iomem *)(unsigned long)offset;
#endif
    if (g_sim_present && offset >= LX_SIM_BAR_PHYS &&
        offset + size <= LX_SIM_BAR_PHYS + g_sim_bar_len)
        return (void __iomem *)((char *)g_sim_bar + (offset - LX_SIM_BAR_PHYS));
    for (int b = 0; b < 6; b++) {
        struct resource *r = &lx_pdev.resource[b];
        if (!(r->flags & IORESOURCE_MEM) || !r->start)
            continue;
        if (offset < r->start || offset + size - 1 > r->end)
            continue;
        if (!lx_bars[b].va) {
            unsigned long len = (unsigned long)resource_size(r);
            unsigned long rlen = (len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
            void *va = lx_os_reserve(rlen);
            if (!va)
                return NULL;
            long rc = lx_broker_call(LX_KLD_OP_MAP_BAR, lx_pdev_bdf, (unsigned long)b,
                                     (unsigned long)va, rlen);
            if (rc < 0) {
                lx_log("[lx_pci] broker refused MAP_BAR\n");
                lx_os_unreserve(va, rlen);
                return NULL;
            }
            lx_bars[b].start = r->start;
            lx_bars[b].len = len;
            lx_bars[b].va = va;
            lx_log("[lx_pci] bar mapped bar=");
            lx_log_u((unsigned long)b);
            lx_log(" rel=");
            lx_log_hex((unsigned int)(offset - r->start));
            lx_log(" va=");
            lx_log_hex((unsigned int)(unsigned long)va);
            lx_log("\n");
        }
        return (void __iomem *)((char *)lx_bars[b].va + (offset - r->start));
    }
    {
        void __iomem *fva = lx_family_ioremap((unsigned long)offset, size);
        if (fva)
            return fva;
    }
    lx_log("[lx_pci] ioremap of a physical address outside every granted BAR: refused\n");
    return NULL;
}

// the container va of a mapped bar (0 when that bar is not mapped yet): the
// i915 register model asks which accesses are its own.
int lx_pci_bar_range(int bar, unsigned long *va, unsigned long *len)
{
    if (bar < 0 || bar > 5 || !lx_bars[bar].va)
        return -1;
    *va = (unsigned long)lx_bars[bar].va;
    *len = (unsigned long)lx_bars[bar].len;
    return 0;
}

void __iomem *ioremap_uc(resource_size_t offset, unsigned long size) { return ioremap(offset, size); }
void __iomem *ioremap_wc(resource_size_t offset, unsigned long size) { return ioremap(offset, size); }
// WB is the third cache variant (arch/x86/mm/ioremap.c). The broker grants the
// mapping with fixed attributes, so all three are the same mapping here.
void __iomem *ioremap_cache(resource_size_t offset, unsigned long size) { return ioremap(offset, size); }

// BAR mappings live as long as the container; the broker tears them down.
void iounmap(volatile void __iomem *addr) { (void)addr; }

void __iomem *pci_iomap(struct pci_dev *dev, int bar, unsigned long maxlen)
{
    resource_size_t start = pci_resource_start(dev, bar);
    resource_size_t len = pci_resource_len(dev, bar);
    if (!start || !len || !(pci_resource_flags(dev, bar) & IORESOURCE_MEM))
        return NULL;
    if (maxlen && len > maxlen)
        len = maxlen;
    return ioremap(start, len);
}

void pci_iounmap(struct pci_dev *dev, void __iomem *addr) { (void)dev; (void)addr; }

// binding a real device
static void lx_fill_resources(struct pci_dev *pdev, unsigned int bdf)
{
    if (g_sim_present && bdf == LX_SIM_BDF) {
        struct resource *r = &pdev->resource[0];
        r->start = LX_SIM_BAR_PHYS;
        r->end = LX_SIM_BAR_PHYS + g_sim_bar_len - 1;
        r->flags = IORESOURCE_MEM;
        r->name = lx_pdev_name;
        lx_log("[lx_pci]   SIM BAR0 = ");
        lx_log_hex((unsigned long)r->start);
        lx_log(" size ");
        lx_log_hex(g_sim_bar_len);
        lx_log("\n");
        return;
    }
    for (int b = 0; b < 6; b++) {
        long raw = lx_broker_bar(bdf, (unsigned int)b);
        long size = lx_broker_bar_size(bdf, (unsigned int)b);
        struct resource *r = &pdev->resource[b];
        if (raw < 0 || size <= 0 || raw == 0)
            continue;
        unsigned long lo = (unsigned long)raw;
        if (lo & PCI_BASE_ADDRESS_SPACE_IO) {
            r->start = lo & PCI_BASE_ADDRESS_IO_MASK;
            r->flags = IORESOURCE_IO;
        } else {
            unsigned long long base = lo & PCI_BASE_ADDRESS_MEM_MASK;
            r->flags = IORESOURCE_MEM;
            if (lo & PCI_BASE_ADDRESS_MEM_PREFETCH)
                r->flags |= IORESOURCE_PREFETCH;
            if ((lo & PCI_BASE_ADDRESS_MEM_TYPE_MASK) == PCI_BASE_ADDRESS_MEM_TYPE_64 && b < 5) {
                long hi = lx_broker_bar(bdf, (unsigned int)(b + 1));
                if (hi > 0)
                    base |= (unsigned long long)hi << 32;
                r->flags |= IORESOURCE_MEM_64;
            }
            r->start = base;
        }
#ifdef KLD_LX618
        // a resizable vram bar can be 16 gb. ring 3 maps a bar whole, so the
        // driver sees its first 256 mb (what linux gets without rebar).
        if (!(r->flags & IORESOURCE_IO) && size > (256L << 20)) {
            lx_log("[lx_pci]   BAR");
            lx_log_u((unsigned long)b);
            lx_log(" clipped to 256 mb from ");
            lx_log_u((unsigned long)size >> 20);
            lx_log(" mb\n");
            size = 256L << 20;
        }
#endif
        r->end = r->start + (unsigned long)size - 1;
        r->name = lx_pdev_name;
        lx_log("[lx_pci]   BAR");
        lx_log_u((unsigned long)b);
        lx_log(" = ");
        lx_log_hex((unsigned long)r->start);
        lx_log(" size ");
        lx_log_hex((unsigned long)size);
        lx_log((r->flags & IORESOURCE_IO) ? " io\n" : " mem\n");
        if (r->flags & IORESOURCE_MEM_64)
            b++;   // the upper half is not a bar of its own
    }
}

// (linux: pci_assign_resource) the container never assigns BAR addresses: the
// broker and the Kurono kernel already placed every BAR before the container
// started. the one case a driver hits - iwlwifi's runtime-PM recovery when the
// config BAR reads back as the bare type mask - is answered from the broker's
// own record; nothing is written to config space, because the address there is
// already the kernel's.
int pci_assign_resource(struct pci_dev *dev, int resno)
{
    struct resource *res;

    if (resno < 0 || resno >= PCI_NUM_RESOURCES)
        return -EINVAL;
    res = &dev->resource[resno];
    if (res->flags & IORESOURCE_PCI_FIXED)
        return 0;
    if (res->start && resource_size(res) > 0)
        return 0;

    lx_fill_resources(dev, lx_pci_bdf_of(dev));
    if (!res->start || resource_size(res) == 0) {
        pci_info(dev, "BAR %d: no address to assign\n", resno);
        return -ENODEV;
    }
    return 0;
}

// drivers/pci/pci.c pci_pm_init(): everything the PM capability advertises -
// the PME-from-Dx mask pci_pme_capable() answers from and the D1/D2 support
// pci_set_power_state() checks before writing PMCSR.
static void lx_pci_pm_init(struct pci_dev *dev)
{
    u16 pmc = 0;

    dev->pme_support = 0;
    dev->d1_support = false;
    dev->d2_support = false;
    if (!dev->pm_cap)
        return;
    pci_read_config_word(dev, dev->pm_cap + PCI_PM_PMC, &pmc);
    dev->pme_support = (pmc & PCI_PM_CAP_PME_MASK) >> PCI_PM_CAP_PME_SHIFT;
    dev->d1_support = !!(pmc & PCI_PM_CAP_D1);
    dev->d2_support = !!(pmc & PCI_PM_CAP_D2);
}

static const char lx_hexd[] = "0123456789abcdef";

static void lx_fmt_name(char *out, unsigned int bdf)
{
    unsigned int bus = (bdf >> 16) & 0xFF, dev = (bdf >> 8) & 0xFF, fn = bdf & 7;
    // "0000:bb:dd.f"
    out[0] = '0'; out[1] = '0'; out[2] = '0'; out[3] = '0'; out[4] = ':';
    out[5] = lx_hexd[bus >> 4]; out[6] = lx_hexd[bus & 15]; out[7] = ':';
    out[8] = lx_hexd[dev >> 4]; out[9] = lx_hexd[dev & 15]; out[10] = '.';
    out[11] = lx_hexd[fn]; out[12] = 0;
}

void lx_pci_bind(struct pci_driver *drv, const struct pci_device_id *id,
                 unsigned int bdf)
{
    u32 v;
    int rc;

    lx_pdev_bdf = bdf;
    lx_fmt_name(lx_pdev_name, bdf);

    // the Linux device core requires device_initialize before devres/devm_*
    // can use dev->devres_head; iwlwifi's probe starts with pcim_enable_device
    // and devm_kmalloc on &pdev->dev. the root "pci0000:00" parent needs the
    // same one-time setup.
    static bool root_inited;
    if (!root_inited) {
        root_inited = true;
        device_initialize(&lx_pci_root_dev);
    }
    device_initialize(&lx_pdev.dev);
    // upstream pci_alloc_dev(): a device is allocated with its channel in the
    // normal state. the static struct zero-initializes this field, but
    // pci_channel_io_normal is 1, so a zero error_state means "offline" to
    // pci_channel_offline(). libata's ata_adapter_is_online() checks exactly
    // that and skips ->error_handler when it fails, so the port probe never
    // ran and the drive was never classified.
    lx_pdev.error_state = pci_channel_io_normal;
#ifdef CONFIG_PM
    // upstream pci_pm_init(): a PCI device is active and runtime-PM enabled,
    // with autosuspend forbidden, before its driver's probe runs.
    pm_runtime_forbid(&lx_pdev.dev);
    pm_runtime_set_active(&lx_pdev.dev);
    pm_runtime_enable(&lx_pdev.dev);
#ifdef KLD_PM_DEBUG
    lx_log("[lx_pci] pm state at probe: enabled=");
    lx_log_u(pm_runtime_enabled(&lx_pdev.dev) ? 1 : 0);
    lx_log(" active=");
    lx_log_u(pm_runtime_active(&lx_pdev.dev) ? 1 : 0);
    lx_log(" suspended=");
    lx_log_u(pm_runtime_suspended(&lx_pdev.dev) ? 1 : 0);
    lx_log(" runtime_auto=");
    lx_log_u(lx_pdev.dev.power.runtime_auto ? 1 : 0);
    lx_log("\n");
#endif
#endif
    lx_pdev.dev.parent = &lx_pci_root_dev;
    dev_set_name(&lx_pdev.dev, "%s", lx_pdev_name);

    // pci_setup_device fills vendor and device from config space, not the matched id_table entry.
    // the wildcard 0xffffffff made virtio-pci look like an unknown device and fall back to legacy.
    // the simulated device keeps its ids in lx_pci_sim_dev.
    if (g_sim_present && bdf == LX_SIM_BDF) {
        lx_pdev.vendor = g_sim.vendor;
        lx_pdev.device = g_sim.device;
    } else {
        lx_cfg_read(&lx_pdev, PCI_VENDOR_ID, 4, &v);
        lx_pdev.vendor = (u16)(v & 0xFFFFu);
        lx_pdev.device = (u16)(v >> 16);
    }
    lx_pdev.devfn  = (unsigned int)(((bdf >> 8) & 0xFF) << 3) | (bdf & 0x7);
    lx_pdev.cfg_size = PCI_CFG_SPACE_SIZE;   // no ecam yet
    lx_pdev.current_state = PCI_D0;

    lx_cfg_read(&lx_pdev, PCI_SUBSYSTEM_VENDOR_ID, 2, &v); lx_pdev.subsystem_vendor = (u16)v;
    lx_cfg_read(&lx_pdev, PCI_SUBSYSTEM_ID, 2, &v);        lx_pdev.subsystem_device = (u16)v;
    lx_cfg_read(&lx_pdev, PCI_REVISION_ID, 1, &v);         lx_pdev.revision = (u8)v;
    lx_cfg_read(&lx_pdev, PCI_CLASS_REVISION, 4, &v);      lx_pdev.class = v >> 8;
    lx_cfg_read(&lx_pdev, PCI_HEADER_TYPE, 1, &v);         lx_pdev.hdr_type = (u8)(v & 0x7F);

    // A synthetic device MUST have a bus: e1000e's probe starts with
    // `pdev->bus->self`. self stays NULL (root bus, no upstream bridge granted),
    // which the driver checks before use.
    lx_pbus.number = (unsigned char)((bdf >> 16) & 0xFF);
    lx_pbus.self   = NULL;
    lx_pdev.bus    = &lx_pbus;
    // pci_domain_nr() reads the bus sysdata (CONFIG_PCI_DOMAINS): domain 0.
    //
    {
        static struct pci_sysdata lx_sysdata;
        lx_pbus.sysdata = &lx_sysdata;
    }
    // dev_is_pci() compares dev->bus with &pci_bus_type; the drm core uses it
    // to tell a real pci device from a platform one.
    lx_pdev.dev.bus = &pci_bus_type;

    lx_pdev.pcie_cap = lx_find_cap(&lx_pdev, PCI_CAP_ID_EXP);
    if (lx_pdev.pcie_cap) {
        u16 f;
        pci_read_config_word(&lx_pdev, lx_pdev.pcie_cap + PCI_EXP_FLAGS, &f);
        lx_pdev.pcie_flags_reg = f;
    }
    lx_pdev.msi_cap = lx_find_cap(&lx_pdev, PCI_CAP_ID_MSI);
    lx_pdev.msix_cap = lx_find_cap(&lx_pdev, PCI_CAP_ID_MSIX);
    lx_pdev.pm_cap = lx_find_cap(&lx_pdev, PCI_CAP_ID_PM);
    lx_pci_pm_init(&lx_pdev);

    // dma masks: 32-bit until the driver negotiates, like upstream.
    lx_pdev.dma_mask = DMA_BIT_MASK(32);
    lx_pdev.dev.dma_mask = &lx_pdev.dma_mask;
    lx_pdev.dev.coherent_dma_mask = DMA_BIT_MASK(32);
    // like the pci core: the segment limits live in the pci_dev.
    lx_pdev.dev.dma_parms = &lx_pdev.dma_parms;

    // legacy line from config space. the value is an 8259 source irq (or 0xff
    // = no line); request_irq() attaches it through the broker's line ops,
    // and the broker resolves the MADT source override.
    lx_cfg_read(&lx_pdev, PCI_INTERRUPT_LINE, 1, &v);
    lx_pdev.irq = g_sim_present ? 0 : ((v & 0xFF) == 0xFF ? 0 : (int)(v & 0xFF));
    lx_pci_irq_line = lx_pdev.irq;
    lx_pci_irq_isa = 1;

    lx_pdev.dev.init_name = lx_pdev_name;
    lx_pdev.dev.parent = &lx_pci_root_dev;
    lx_pbus.bridge = &lx_pci_root_dev;
    lx_pdev.dev.driver = &drv->driver;

    lx_log("[lx_pci] config read: subsys=");
    lx_log_hex(lx_pdev.subsystem_vendor);
    lx_log(":");
    lx_log_hex(lx_pdev.subsystem_device);
    lx_log(" rev=");
    lx_log_u((unsigned long)lx_pdev.revision);
    lx_log(" pcie_cap=");
    lx_log_hex(lx_pdev.pcie_cap);
    lx_log(" msi_cap=");
    lx_log_hex(lx_pdev.msi_cap);
    lx_log(" msix_cap=");
    lx_log_hex(lx_pdev.msix_cap);
    lx_log("\n");

    lx_fill_resources(&lx_pdev, bdf);

    // the ACPICA family binds the device to its ACPI namespace node by _ADR
    // under the _BBN/_SEG bridge; other families do not link this.
    if (lx_acpi_attach_pci_companion)
        lx_acpi_attach_pci_companion(&lx_pdev);

    if (!drv->probe) {
        lx_log("[lx_pci] driver has no probe()\n");
        return;
    }

    if (lx_family_pre_probe() != 0) {
        lx_log("[lx_pci] the family refused the device, probe not called\n");
        return;
    }
    if (lx_family_pre_probe_dev && lx_family_pre_probe_dev(&lx_pdev))
        return;
    lx_bound_drv = drv;
    lx_log("[lx_pci] calling driver probe() with a REAL device ");
    lx_log_line(lx_pdev_name);
    rc = drv->probe(&lx_pdev, id);
    lx_log("[lx_pci] probe() returned ");
    if (rc < 0) { lx_log("-"); lx_log_u((unsigned long)(-rc)); }
    else        { lx_log_u((unsigned long)rc); }
    lx_log("\n");
    if (rc != 0)
        lx_bound_drv = NULL;
}


// region claims
// (linux: pci_request_region / pci_release_region) the managed-device branch
// is absent on purpose: this shim's pcim_enable_device() does not set
// dev->is_managed, so pci_is_managed() is false and every claim is a plain
// range claim, as it is on a non-pcim Linux driver.
int pci_request_region(struct pci_dev *pdev, int bar, const char *res_name)
{
    return lx_pci_request_region(pdev, bar, res_name, 0);
}

void pci_release_region(struct pci_dev *pdev, int bar)
{
    if (bar < 0 || bar >= PCI_STD_NUM_BARS)
        return;
    if (pci_resource_len(pdev, bar) == 0)
        return;
    if (pci_resource_flags(pdev, bar) & IORESOURCE_IO)
        release_region(pci_resource_start(pdev, bar),
                       pci_resource_len(pdev, bar));
    else if (pci_resource_flags(pdev, bar) & IORESOURCE_MEM)
        release_mem_region(pci_resource_start(pdev, bar),
                           pci_resource_len(pdev, bar));
}


// host bridge, pci_iomap_range, the graphics opregion (d4)
static void lx_host_bridge_release(struct device *dev) { (void)dev; }

struct pci_dev *pci_get_domain_bus_and_slot(int domain, unsigned int bus,
                                            unsigned int devfn)
{
    long v;
    if (domain != 0 || bus != 0 || devfn != 0) {
        lx_log("[lx_pci] pci_get_domain_bus_and_slot: only the host bridge 00:00.0 is reachable\n");
        return NULL;
    }
    if (!lx_host_bridge_ready) {
        v = lx_broker_call(LX_KLD_OP_HOST_CFG_READ, PCI_VENDOR_ID, 4, 0, 0);
        if (v < 0 || (u32)v == 0xFFFFFFFFu) {
            lx_log("[lx_pci] host bridge not readable (broker refused)\n");
            return NULL;
        }
        device_initialize(&lx_host_bridge.dev);
        lx_host_bridge.dev.release = lx_host_bridge_release;
        dev_set_name(&lx_host_bridge.dev, "0000:00:00.0");
        lx_host_bridge.vendor = (u16)v;
        lx_host_bridge.device = (u16)((u32)v >> 16);
        lx_host_bridge.devfn = 0;
        lx_host_bridge.bus = lx_pdev.bus;
        lx_host_bridge.cfg_size = PCI_CFG_SPACE_SIZE;
        lx_host_bridge_ready = true;
        lx_log("[lx_pci] host bridge 00:00.0 vendor=");
        lx_log_hex(lx_host_bridge.vendor);
        lx_log(" device=");
        lx_log_hex(lx_host_bridge.device);
        lx_log(" (read-only)\n");
    }
    get_device(&lx_host_bridge.dev);
    return &lx_host_bridge;
}

// references handed out by pci_get_* on the bound device; a put without a matching
// get (iwlwifi's removal path) must not drop the device's own reference.
static int lx_pdev_got;

// (linux: pci_device_is_present) a device that answers config space with a
// real vendor id is present; the broker reports a vanished device as ffff.
bool pci_device_is_present(struct pci_dev *pdev)
{
    u32 v;

    if (!pdev)
        return false;
    if (pci_dev_is_disconnected(pdev))
        return false;
    if (pci_read_config_dword(pdev, PCI_VENDOR_ID, &v) != PCIBIOS_SUCCESSFUL)
        return false;
    return (v & 0xffff) != 0xffff;
}

// (linux: pci_dev_get) take a reference; the container tracks the bound
// device's get count so an unmatched put is reported rather than underflowing.
struct pci_dev *pci_dev_get(struct pci_dev *dev)
{
    if (!dev)
        return NULL;
    if (dev == &lx_pdev)
        lx_pdev_got++;
    get_device(&dev->dev);
    return dev;
}

void pci_dev_put(struct pci_dev *dev)
{
    if (!dev)
        return;
    if (dev == &lx_pdev) {
        if (lx_pdev_got <= 0) {
            lx_log("[lx_pci] pci_dev_put without a matching get: ignored\n");
            return;
        }
        lx_pdev_got--;
    }
    put_device(&dev->dev);
}

void __iomem *pci_iomap_range(struct pci_dev *dev, int bar, unsigned long offset,
                              unsigned long maxlen)
{
    resource_size_t len = pci_resource_len(dev, bar);
    void __iomem *base;
    if (!len || offset >= len)
        return NULL;
    base = pci_iomap(dev, bar, 0);
    return base ? (void __iomem *)((char __iomem *)base + offset) : NULL;
}

// memremap serves exactly one thing: the bound display device's graphics
// opregion (config 0xFC) and its rvda vbt, as the broker's private copy
// (manifest opregion 1). any other physical address is refused with NULL,
// which every caller handles.
#define LX_OPREGION_VA_PAGES 20
static void *lx_opregion_va;
static unsigned long lx_opregion_phys;
static unsigned long lx_opregion_bytes;

void *memremap(resource_size_t offset, size_t size, unsigned long flags)
{
    u32 asls = 0;
    (void)flags;
    if (!lx_bound_drv || pci_read_config_dword(&lx_pdev, 0xFC, &asls) != 0 || !asls)
        goto refuse;
    if (!lx_opregion_va) {
        void *va = lx_os_reserve(LX_OPREGION_VA_PAGES * PAGE_SIZE);
        long rc;
        if (!va)
            return NULL;
        rc = lx_broker_call(LX_KLD_OP_OPREGION_MAP, (unsigned long)va,
                            lx_pdev_bdf, 0, 0);
        if (rc < 0) {
            lx_log("[lx_pci] opregion copy refused by the broker\n");
            lx_os_unreserve(va, LX_OPREGION_VA_PAGES * PAGE_SIZE);
            return NULL;
        }
        lx_opregion_va = (char *)va + (rc & 0xFFF);
        lx_opregion_phys = asls;
        lx_opregion_bytes = (unsigned long)rc >> 12;
        lx_log("[lx_pci] opregion private copy mapped, bytes=");
        lx_log_u(lx_opregion_bytes);
        lx_log("\n");
    }
    if (offset >= lx_opregion_phys && size <= lx_opregion_bytes &&
        offset - lx_opregion_phys <= lx_opregion_bytes - size)
        return (char *)lx_opregion_va + (offset - lx_opregion_phys);
refuse:
    lx_log("[lx_pci] memremap of a physical address that is not the device opregion: refused\n");
    return NULL;
}

// the opregion mapping lives as long as the container (like bar maps).
void memunmap(void *addr) { (void)addr; }

// hotplug: what a container can and cannot do
// The container has no enumerator and cannot unplug the device the broker
// granted it. The observable half of removal is real: the pci_dev is marked
// disconnected, which is exactly how Linux reports a vanished device
// (pci_dev_is_disconnected()), and later config/presence checks answer from
// that. A rescan finds nothing new because there is no bus to walk.
static DEFINE_MUTEX(lx_pci_rescan_remove_lock);

void pci_lock_rescan_remove(void)   { mutex_lock(&lx_pci_rescan_remove_lock); }
void pci_unlock_rescan_remove(void) { mutex_unlock(&lx_pci_rescan_remove_lock); }

void pci_stop_and_remove_bus_device(struct pci_dev *dev)
{
    if (!dev)
        return;
    WRITE_ONCE(dev->error_state, pci_channel_io_perm_failure);
    lx_log("[lx_pci] device marked disconnected (the broker grant cannot be unplugged)\n");
}

void pci_stop_and_remove_bus_device_locked(struct pci_dev *dev)
{
    pci_stop_and_remove_bus_device(dev);
}

unsigned int pci_rescan_bus(struct pci_bus *bus)
{
    (void)bus;
    lx_log("[lx_pci] rescan: the container's device list is fixed by the broker; 0 new devices\n");
    return 0;
}

// pci_get_class: the container sees exactly one device, its own.
struct pci_dev *pci_get_class(unsigned int class, struct pci_dev *from)
{
    struct pci_dev *dev = NULL;
    if (!from && lx_bound_drv && lx_pdev.class == class) {
        get_device(&lx_pdev.dev);
        lx_pdev_got++;
        dev = &lx_pdev;
    }
    if (from)
        pci_dev_put(from);
    return dev;
}

// pci_get_subsys and pci_get_device can only match the device the broker granted, since a
// container cannot enumerate. xhci's AMD quirk therefore finds nothing.
struct pci_dev *pci_get_subsys(unsigned int vendor, unsigned int device,
                               unsigned int ss_vendor, unsigned int ss_device,
                               struct pci_dev *from)
{
    struct pci_dev *dev = NULL;

    if (!from && lx_bound_drv &&
        (vendor == PCI_ANY_ID || vendor == lx_pdev.vendor) &&
        (device == PCI_ANY_ID || device == lx_pdev.device) &&
        (ss_vendor == PCI_ANY_ID || ss_vendor == lx_pdev.subsystem_vendor) &&
        (ss_device == PCI_ANY_ID || ss_device == lx_pdev.subsystem_device)) {
        get_device(&lx_pdev.dev);
        lx_pdev_got++;
        dev = &lx_pdev;
    }
    if (from)
        pci_dev_put(from);
    return dev;
}

struct pci_dev *pci_get_device(unsigned int vendor, unsigned int device,
                               struct pci_dev *from)
{
    return pci_get_subsys(vendor, device, PCI_ANY_ID, PCI_ANY_ID, from);
}
// drivers/pci/search.c: only the granted device exists in a container.
int pci_dev_present(const struct pci_device_id *ids)
{
    if (!lx_bound_drv || !ids)
        return 0;
    return pci_match_id(ids, &lx_pdev) ? 1 : 0;
}

// end of file.
