// apitest_pci: the PCI Express / status / reset helpers around probe.
//
// A simulated function (lx_pci_sim_add) gives the container a real 256-byte
// config space and a bound pci_dev, so the DEVCTL read-request field and the
// ERROR_BITS read/clear go through the same config accessors a granted device
// uses. The secondary bus reset has no upstream bridge in this topology and
// must answer -ENOTTY, which is what upstream pci_bus_reset() says.
// end

#include <linux/kernel.h>
#include <linux/pci.h>
#include <linux/pci_regs.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "kimpl/lx_kshim.h"

// lx_pci.c: the function the simulator bound, or NULL before any binding.
struct pci_dev *lx_pci_bound_dev(void);

static int ap_pass, ap_total;

static void ap_result(const char *name, int ok, const char *detail)
{
    lx_log("[apitest] ");
    lx_log(name);
    lx_log(ok ? ": PASS " : ": FAIL ");
    if (detail && detail[0])
        lx_log(detail);
    lx_log("\n");
    ap_total++;
    if (ok)
        ap_pass++;
}

#define AP(name, cond, ...) do { \
    char b_[192]; \
    snprintf(b_, sizeof(b_), __VA_ARGS__); \
    ap_result(name, (cond), b_); \
} while (0)

static int ap_probes, ap_removes;

static int ap_probe(struct pci_dev *dev, const struct pci_device_id *id)
{
    (void)dev;
    (void)id;
    ap_probes++;
    return 0;
}

static void ap_remove(struct pci_dev *dev)
{
    (void)dev;
    ap_removes++;
}

static const struct pci_device_id ap_ids[] = {
    { PCI_DEVICE(0x1234, 0x5678) },
    { }
};

static struct pci_driver ap_driver = {
    .name = "apitest-pci",
    .id_table = ap_ids,
    .probe = ap_probe,
    .remove = ap_remove,
};

static void ap_set_word(u8 *cfg, int off, u16 val)
{
    cfg[off] = (u8)val;
    cfg[off + 1] = (u8)(val >> 8);
}

static void test_pci_helpers(void)
{
    struct lx_pci_sim_dev d;
    struct pci_dev *dev;
    u16 ctl;

    memset(&d, 0, sizeof(d));
    d.vendor = 0x1234;
    d.device = 0x5678;
    d.bar0_len = 0x1000;
    d.irq = 0;

    // a type-0 function with a capability list whose first entry is PCIe
    // version 2 (endpoint). DEVCTL starts at 128-byte read requests. The next
    // entry is a PM capability version 3 that advertises D1/D2 and PME# from
    // D3hot/D3cold, which is what the power-state tests below drive.
    ap_set_word(d.config, PCI_STATUS, PCI_STATUS_CAP_LIST);
    d.config[PCI_HEADER_TYPE] = PCI_HEADER_TYPE_NORMAL;
    d.config[PCI_CAPABILITY_LIST] = 0x40;
    d.config[0x40] = PCI_CAP_ID_EXP;
    d.config[0x41] = 0x50;
    ap_set_word(d.config, 0x42, PCI_EXP_FLAGS_VERS);   // version 2, type 0
    d.config[0x50] = PCI_CAP_ID_PM;
    d.config[0x51] = 0;
    ap_set_word(d.config, 0x50 + PCI_PM_PMC,
                0x0003 | PCI_PM_CAP_D1 | PCI_PM_CAP_D2 |
                PCI_PM_CAP_PME_D3hot | PCI_PM_CAP_PME_D3cold);

    if (__pci_register_driver(&ap_driver, THIS_MODULE, "apitest-pci")) {
        AP("pci/register", 0, "__pci_register_driver failed");
        return;
    }
    if (lx_pci_sim_add(&d)) {
        AP("pci/sim_add", 0, "lx_pci_sim_add failed");
        pci_unregister_driver(&ap_driver);
        return;
    }
    dev = lx_pci_bound_dev();
    AP("pci/bound", dev && ap_probes == 1, "dev=%p probes=%d", dev, ap_probes);
    if (!dev) {
        pci_unregister_driver(&ap_driver);
        return;
    }
    AP("pci/pcie_cap", dev->pcie_cap == 0x40, "pcie_cap=%#x", dev->pcie_cap);

    AP("pci/get_readrq_default", pcie_get_readrq(dev) == 128, "rq=%d",
       pcie_get_readrq(dev));

    {
        int rc = pcie_set_readrq(dev, 4096);
        int rq = pcie_get_readrq(dev);

        AP("pci/set_readrq_4096", rc == 0 && rq == 4096, "rc=%d rq=%d", rc, rq);
    }
    {
        int rc = pcie_set_readrq(dev, 512);
        int rq = pcie_get_readrq(dev);

        AP("pci/set_readrq_512", rc == 0 && rq == 512, "rc=%d rq=%d", rc, rq);
    }

    AP("pci/set_readrq_invalid_low", pcie_set_readrq(dev, 64) == -EINVAL,
       "64 bytes is below the minimum");
    AP("pci/set_readrq_invalid_high", pcie_set_readrq(dev, 8192) == -EINVAL,
       "8192 bytes is above the maximum");
    AP("pci/set_readrq_not_pow2", pcie_set_readrq(dev, 3000) == -EINVAL,
       "3000 is not a power of two");

    // NOTE: the simulated config space is plain memory, so it does not model
    // the W1C behaviour of the status error bits; the helper's return value is
    // what is checked here. the bits are injected through the same config
    // accessor the helper reads, i.e. into the live simulated space.
    pci_write_config_word(dev, PCI_STATUS, PCI_STATUS_CAP_LIST | 0x7900);
    pci_read_config_word(dev, PCI_STATUS, &ctl);
    {
        int errs = pci_status_get_and_clear_errors(dev);

        AP("pci/status_errors", errs == 0x7900, "errs=%#x (status was %#x)",
           errs, ctl);
    }
    pci_write_config_word(dev, PCI_STATUS, PCI_STATUS_CAP_LIST);
    AP("pci/status_clean", pci_status_get_and_clear_errors(dev) == 0,
       "no error bits set");

    // the container's device is on a synthetic root bus with no upstream
    // bridge, so a bus reset has nothing to pulse: upstream's -ENOTTY.
    AP("pci/reset_bus_no_bridge", pci_reset_bus(dev) == -ENOTTY,
       "no upstream bridge");

    AP("pci/pcim_set_mwi", pcim_set_mwi(dev) == 0, "MWI enabled");

    // the PM capability is parsed at bind: the cap offset, D1/D2 support and
    // the PME-from-Dx mask pci_pme_capable() answers from.
    AP("pci/pm_cap",
       dev->pm_cap == 0x50 && dev->d1_support && dev->d2_support,
       "pm_cap=%#x d1=%u d2=%u", dev->pm_cap, dev->d1_support,
       dev->d2_support);
    AP("pci/pm_pme_from_d3",
       pci_pme_capable(dev, PCI_D3hot) && pci_pme_capable(dev, PCI_D3cold) &&
       !pci_pme_capable(dev, PCI_D0), "PME mask follows PMC");

    // real PMCSR transitions: D0 -> D3hot writes the state field, and back to
    // D0 forces the whole word to 0. current_state must be the readback.
    {
        int rc = pci_set_power_state(dev, PCI_D3hot);
        u16 pmcsr = 0;

        pci_read_config_word(dev, dev->pm_cap + PCI_PM_CTRL, &pmcsr);
        AP("pci/pm_d3hot",
           rc == 0 && dev->current_state == PCI_D3hot &&
           (pmcsr & PCI_PM_CTRL_STATE_MASK) == PCI_D3hot,
           "rc=%d state=%d pmcsr=%#x", rc, dev->current_state, pmcsr);
    }
    AP("pci/pm_d3_shallower_refused",
       pci_set_power_state(dev, PCI_D1) == -EINVAL &&
       dev->current_state == PCI_D3hot, "D3hot -> D1 must go through D0");
    {
        int rc = pci_set_power_state(dev, PCI_D0);
        u16 pmcsr = 0;

        pci_read_config_word(dev, dev->pm_cap + PCI_PM_CTRL, &pmcsr);
        AP("pci/pm_d0",
           rc == 0 && dev->current_state == PCI_D0 &&
           (pmcsr & PCI_PM_CTRL_STATE_MASK) == PCI_D0,
           "rc=%d state=%d pmcsr=%#x", rc, dev->current_state, pmcsr);
    }
    {
        int d1 = pci_set_power_state(dev, PCI_D1);
        int d2 = pci_set_power_state(dev, PCI_D2);
        int d0 = pci_set_power_state(dev, PCI_D0);

        AP("pci/pm_d1_d2_walk",
           d1 == 0 && d2 == 0 && d0 == 0 && dev->current_state == PCI_D0,
           "d1=%d d2=%d d0=%d state=%d", d1, d2, d0, dev->current_state);
    }

    // D3cold is D3hot plus the platform removing power. With no ACPI power resources the device
    // stops in D3hot. Upstream returns the D3hot result in that case, so the call is not an error.
    {
        int rc = pci_set_power_state(dev, PCI_D3cold);

        AP("pci/pm_d3cold_stops_at_d3hot",
           rc == 0 && dev->current_state == PCI_D3hot,
           "rc=%d state=%d", rc, dev->current_state);
    }
    pci_set_power_state(dev, PCI_D0);

    pci_unregister_driver(&ap_driver);
    AP("pci/unregister", ap_removes == 1 && lx_pci_bound_dev() == NULL,
       "removes=%d bound=%p", ap_removes, lx_pci_bound_dev());
}

void apitest_pci_run(int *pass, int *total)
{
    lx_log("[apitest] pci: readrq, status errors, bus reset, mwi\n");

    test_pci_helpers();

    *pass += ap_pass;
    *total += ap_total;
}

// end of file.
