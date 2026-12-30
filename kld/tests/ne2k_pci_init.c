// ne2k-pci family init order for the shared KLD container entry.
//
// upstream links two modules here: 8390.ko (the shared national-semi 8390 core,
// whose module_init is a no-op that only exists to make it a module) and
// ne2k-pci.ko (the pci driver). a real kernel loads 8390 first, then ne2k-pci.
// the container has no initcall sections, so run both module entries in that
// order.

#include <linux/kernel.h>

#include "kimpl/lx_kshim.h"

extern int kld_init_8390(void);       // drivers/net/ethernet/8390/8390.c
extern int kld_init_ne2k_pci(void);   // drivers/net/ethernet/8390/ne2k-pci.c

int kld_family_init(void)
{
    int rc = kld_init_8390();
    if (rc) return rc;
    return kld_init_ne2k_pci();
}

// end of file.
