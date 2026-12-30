// virtio-net family init order for the shared KLD container entry.
//
// a real kernel runs, in initcall order, the virtio core's core_initcall
// (bus_register: the virtio bus must exist before any driver registers on it),
// then virtio-pci's module_init (which registers the pci driver for the
// modern/legacy transports), then virtio_net's module_init (which registers
// the net driver on that bus). the container has no initcall sections, so the
// harness runs the three module entries in that order.

#include <linux/kernel.h>

#include "kimpl/lx_kshim.h"

extern int kld_init_virtio(void);            // drivers/virtio/virtio.c
extern int kld_init_virtio_pci_common(void);  // drivers/virtio/virtio_pci_common.c
extern int kld_init_virtio_net(void);         // drivers/net/virtio_net.c

int kld_family_init(void)
{
    int rc = kld_init_virtio();
    if (rc) {
        lx_log("[kld-virtio] virtio bus init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    rc = kld_init_virtio_pci_common();
    if (rc) {
        lx_log("[kld-virtio] virtio-pci init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    return kld_init_virtio_net();
}

// end of file.
