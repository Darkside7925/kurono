
#include <linux/kernel.h>
#include <linux/pci.h>
#include <linux/delay.h>
#include <linux/bitfield.h>
#include <linux/log2.h>

#include "lx_kshim.h"

// (linux: drivers/pci/pci.c pcie_get_readrq)
int pcie_get_readrq(struct pci_dev *dev)
{
    u16 ctl;

    pcie_capability_read_word(dev, PCI_EXP_DEVCTL, &ctl);

    return 128 << FIELD_GET(PCI_EXP_DEVCTL_READRQ, ctl);
}

// (linux: drivers/pci/pci.c pcie_set_readrq) the validation and the DEVCTL
// write; the performance-config MPS clamp needs the host bridge.
int pcie_set_readrq(struct pci_dev *dev, int rq)
{
    u16 v;
    int ret;
    unsigned int firstbit;

    if (rq < 128 || rq > 4096 || !is_power_of_2(rq))
        return -EINVAL;

    firstbit = ffs(rq);
    if (firstbit < 8)
        return -EINVAL;
    v = FIELD_PREP(PCI_EXP_DEVCTL_READRQ, firstbit - 8);

    ret = pcie_capability_clear_and_set_word(dev, PCI_EXP_DEVCTL,
                                             PCI_EXP_DEVCTL_READRQ, v);
    return pcibios_err_to_errno(ret);
}

// (linux: drivers/pci/pci.c pci_status_get_and_clear_errors)
int pci_status_get_and_clear_errors(struct pci_dev *pdev)
{
    u16 status;
    int ret;

    ret = pci_read_config_word(pdev, PCI_STATUS, &status);
    if (ret != PCIBIOS_SUCCESSFUL)
        return -EIO;

    status &= PCI_STATUS_ERROR_BITS;
    if (status)
        pci_write_config_word(pdev, PCI_STATUS, status);

    return status;
}

// (linux: drivers/pci/pci.c pci_bridge_secondary_bus_reset /
// pcibios_reset_secondary_bus): pulse the bridge's secondary bus reset. the
// caller must hold the bus lock upstream; the container serializes config
// writes in lx_pci.c already.
static int lx_secondary_bus_reset(struct pci_dev *bridge)
{
    u16 ctrl;
    int ret;

    ret = pci_read_config_word(bridge, PCI_BRIDGE_CONTROL, &ctrl);
    if (ret != PCIBIOS_SUCCESSFUL)
        return pcibios_err_to_errno(ret);

    ctrl |= PCI_BRIDGE_CTL_BUS_RESET;
    ret = pci_write_config_word(bridge, PCI_BRIDGE_CONTROL, ctrl);
    if (ret != PCIBIOS_SUCCESSFUL)
        return pcibios_err_to_errno(ret);
    msleep(100);

    ctrl &= ~PCI_BRIDGE_CTL_BUS_RESET;
    ret = pci_write_config_word(bridge, PCI_BRIDGE_CONTROL, ctrl);
    if (ret != PCIBIOS_SUCCESSFUL)
        return pcibios_err_to_errno(ret);

    return 0;
}

// (linux: drivers/pci/pci.c pci_reset_bus -> pci_bus_reset) the bus reset path.
// the slot/hotplug reset method and the per-device reset list need a slot and
// a bus topology the container does not have; without an upstream bridge the
// answer is upstream's own -ENOTTY.
int pci_reset_bus(struct pci_dev *pdev)
{
    if (!pdev || !pdev->bus || !pdev->bus->self)
        return -ENOTTY;

    return lx_secondary_bus_reset(pdev->bus->self);
}

// (linux: drivers/pci/devres.c pcim_set_mwi) enable MWI and, upstream, register
// the clearing action. nothing runs devres actions when a container device goes
// away (the process exits), so only the enable remains.
int pcim_set_mwi(struct pci_dev *dev)
{
    return pci_set_mwi(dev);
}

// end of file.

// (linux: drivers/pci/pci.c pcie_print_link_status) report the link the
// endpoint's own PCIe capability shows: supported and current speed/width.
// the root complex is not granted, so the available bandwidth is this link.
void pcie_print_link_status(struct pci_dev *dev)
{
    u32 lnkcap = 0, lnksta = 0;
    unsigned int sw, cw, ss, cs;
    static const char *const spd[] = { "2.5", "5.0", "8.0", "16.0", "32.0", "64.0" };

    if (!dev || !pci_is_pcie(dev))
        return;
    pcie_capability_read_dword(dev, PCI_EXP_LNKCAP, &lnkcap);
    pcie_capability_read_dword(dev, PCI_EXP_LNKSTA, &lnksta);
    sw = FIELD_GET(PCI_EXP_LNKCAP_MLW, lnkcap);
    ss = FIELD_GET(PCI_EXP_LNKCAP_SLS, lnkcap);
    cw = FIELD_GET(PCI_EXP_LNKSTA_NLW, lnksta);
    cs = FIELD_GET(PCI_EXP_LNKSTA_CLS, lnksta);
    pci_info(dev, "PCIe link %s Gb/s x%u (capable %s Gb/s x%u)\n",
             cs < ARRAY_SIZE(spd) ? spd[cs] : "?",
             cw,
             ss < ARRAY_SIZE(spd) ? spd[ss] : "?",
             sw);
}

// drivers/pci/vpd.c: parse the read-only VPD resource and find a keyword.
// the image has no VPD capability on the model, so alloc returns -ENODEV
// like the upstream check when dev->vpd.cap is zero.
void *pci_vpd_alloc(struct pci_dev *dev, unsigned int *size)
{
    if (!dev || !dev->vpd.cap)
        return ERR_PTR(-ENODEV);
    (void)size;
    return ERR_PTR(-EOPNOTSUPP);
}

#define LX_PCI_VPD_LRDT 0x80
#define LX_PCI_VPD_LRDT_TAG_SIZE 3
#define LX_PCI_VPD_LRDT_RO_DATA 0x0f

static int lx_vpd_find_tag(const u8 *buf, unsigned int len, u8 rdt, unsigned int *size)
{
    int i = 0;
    while (i + LX_PCI_VPD_LRDT_TAG_SIZE <= (int)len && (buf[i] & LX_PCI_VPD_LRDT)) {
        unsigned int lrdt_len = (unsigned int)buf[i + 1] | ((unsigned int)buf[i + 2] << 8);
        u8 tag = buf[i];
        i += LX_PCI_VPD_LRDT_TAG_SIZE;
        if (tag == rdt) {
            if (i + lrdt_len > len)
                lrdt_len = len - (unsigned int)i;
            if (size)
                *size = lrdt_len;
            return i;
        }
        i += (int)lrdt_len;
    }
    return -ENOENT;
}

static int lx_vpd_find_info_keyword(const u8 *buf, unsigned int off,
                                    unsigned int len, const char *kw)
{
    int i;
    for (i = (int)off; i + 3 <= (int)(off + len);) {
        if (buf[i] == kw[0] && buf[i + 1] == kw[1])
            return i;
        i += 3 + buf[i + 2];
    }
    return -ENOENT;
}

int pci_vpd_find_ro_info_keyword(const void *buf, unsigned int len,
                                 const char *kw, unsigned int *size)
{
    const u8 *vpd = buf;
    unsigned int ro_len = 0, infokw_size;
    int ro_start = lx_vpd_find_tag(vpd, len, LX_PCI_VPD_LRDT_RO_DATA, &ro_len);
    if (ro_start < 0)
        return ro_start;
    int infokw_start = lx_vpd_find_info_keyword(vpd, (unsigned int)ro_start, ro_len, kw);
    if (infokw_start < 0)
        return infokw_start;
    infokw_size = vpd[infokw_start + 2];
    infokw_start += 3;
    if ((unsigned int)infokw_start + infokw_size > len)
        return -EINVAL;
    if (size)
        *size = infokw_size;
    return infokw_start;
}

int pci_vpd_check_csum(const void *buf, unsigned int len)
{
    const u8 *vpd = buf;
    unsigned int size = 0;
    u8 csum = 0;
    int rv_start = pci_vpd_find_ro_info_keyword(buf, len, "RV", &size);
    if (rv_start == -ENOENT)
        return 1;
    if (rv_start < 0)
        return rv_start;
    if (!size)
        return -EINVAL;
    while (rv_start >= 0)
        csum += vpd[rv_start--];
    return csum ? -EILSEQ : 0;
}
