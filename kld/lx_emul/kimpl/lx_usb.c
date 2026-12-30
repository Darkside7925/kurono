// lx_emul: usbcore/xhci's kernel hooks a container does not have.
//
// Linked only by the usbxhci family (see USB_FAMILIES in the Makefile): the
// real drivers/base/component.c is in the drm containers, and these answers
// belong to usbcore's device model, not to every driver.
//
// The prototypes come from the upstream headers, so a wrong signature is a
// build error, not a mystery at runtime.

#include <linux/kernel.h>
#include <linux/pci.h>
#include <linux/component.h>
#include <linux/iommu.h>

#include "drivers/usb/host/xhci.h"
#include "drivers/usb/host/xhci-debugfs.h"

#include "lx_kshim.h"

// usb-acpi.c
// the container has no ACPI namespace and does not own port power management
// (the kernel broker owns PCI config and the platform). A KLD usb device
// reaches the container as a granted PCI function, so registration is a clean
// success with no companion, which is exactly the CONFIG_ACPI=n shape upstream
// compiles into usb.h. Everything else in usb-acpi.c is only reachable through
// the companion this returns, so it stays unreferenced (and absent) too.
int usb_acpi_register(void)
{
    return 0;
}

void usb_acpi_unregister(void)
{
}

// the usb port power and LPM hooks: with no ACPI namespace a port has no power resource and no
// _DSM for U1/U2. these are the CONFIG_ACPI=n answers, needed because the config has ACPI on.
bool usb_acpi_power_manageable(struct usb_device *hdev, int index)
{
    (void)hdev; (void)index;
    return false;
}

int usb_acpi_set_power_state(struct usb_device *hdev, int index, bool enable)
{
    (void)hdev; (void)index; (void)enable;
    return 0;
}

int usb_acpi_port_lpm_incapable(struct usb_device *hdev, int index)
{
    (void)hdev; (void)index;
    return -ENODEV;
}

// drivers/usb/host/pci-quirks.c
// the AMD chipset wakeup workaround. On the AMD platforms it targets, it widens a PCIe bridge's
// wakeup mask. No QEMU model, and no container, can reach that bridge, so "not that chipset" is
// the answer, and hcd->amd_resume_bug stays false.
int usb_hcd_amd_remote_wakeup_quirk(struct pci_dev *dev)
{
    (void)dev;
    return 0;
}

// xhci debugfs
// CONFIG_DEBUG_FS is on in the pinned config, so xhci.c calls these on probe,
// slot and endpoint setup. The container has no debugfs mount, so every hook
// is empty; the register/slot bookkeeping they would expose is not needed by
// anything else in the driver.
void xhci_debugfs_init(struct xhci_hcd *xhci)
{
    (void)xhci;
}

void xhci_debugfs_exit(struct xhci_hcd *xhci)
{
    (void)xhci;
}

void xhci_debugfs_create_root(void)
{
}

void xhci_debugfs_remove_root(void)
{
}

void xhci_debugfs_create_slot(struct xhci_hcd *xhci, int slot_id)
{
    (void)xhci; (void)slot_id;
}

void xhci_debugfs_remove_slot(struct xhci_hcd *xhci, int slot_id)
{
    (void)xhci; (void)slot_id;
}

void xhci_debugfs_create_endpoint(struct xhci_hcd *xhci,
                                  struct xhci_virt_device *virt_dev,
                                  int ep_index)
{
    (void)xhci; (void)virt_dev; (void)ep_index;
}

void xhci_debugfs_remove_endpoint(struct xhci_hcd *xhci,
                                  struct xhci_virt_device *virt_dev,
                                  int ep_index)
{
    (void)xhci; (void)virt_dev; (void)ep_index;
}

void xhci_debugfs_create_stream_files(struct xhci_hcd *xhci,
                                      struct xhci_virt_device *virt_dev,
                                      int ep_index)
{
    (void)xhci; (void)virt_dev; (void)ep_index;
}

// drivers/base/component.c: usb Type-C connectors
// usb_hub_create_port_device() registers a component for the port's Type-C
// connector (port.c, connector_ops). There is no component master in a
// container and no Type-C role switch, so the registration is accepted and
// never matched; the hub's port device then registers normally.
int component_add(struct device *dev, const struct component_ops *ops)
{
    (void)dev; (void)ops;
    return 0;
}

void component_del(struct device *dev, const struct component_ops *ops)
{
    (void)dev; (void)ops;
}

// end of file.
