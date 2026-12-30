// ath12k family init order for the shared KLD container entry.
//
// cfg80211 and mac80211 first, then the ath12k pci driver (the only
// module_init in this family's source list). LINK-ONLY family: there is no
// ath12k hardware or emulation here, so nothing in this job runs it on a
// device; the init order is the same the mt7921e/mt7925 families use.
//
// end

#include <linux/kernel.h>

#include "kimpl/lx_kshim.h"

extern int kld_init_core(void);
extern int kld_init_main(void);
extern int kld_init_pci(void);

int kld_family_init(void)
{
    int rc = kld_init_core();
    if (rc < 0)
        return rc;
    rc = kld_init_main();
    if (rc < 0)
        return rc;
    return kld_init_pci();
}

// end of file.
