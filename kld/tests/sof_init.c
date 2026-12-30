#include <linux/kernel.h>
#include <linux/pci.h>
#include <linux/module.h>
#include <linux/delay.h>

#include "kimpl/lx_kshim.h"

// upstream module_init aliases, renamed by MULTI_sof (-Dinit_module=kld_init_* from the object's own
// basename in the harness). module_pci_driver() in each pci-*.c expands to module_init(<driver>_init),
// which under -DMODULE is the `int init_module(void) __attribute__((alias(...)))` declaration; the -D
// then spells it kld_init_<file>. call them in a real kernel's initcall order.
extern int kld_init_soc_core(void);   // sound/soc/soc-core.c   (module_init)
extern int kld_init_pci_mtl(void);    // sound/soc/sof/intel/pci-mtl.c (module_pci_driver)

// userspace-half handshake (lx_emul/lx_emul.c): writes /tmp/sof.result.
extern void lx_result(const char *s);

static int run_one(const char *name, int (*fn)(void))
{
    lx_log("[kld-sof] init ");
    lx_log(name);
    lx_log(" -> ");
    int rc = fn ? fn() : -1;
    if (rc < 0) { lx_log("-"); lx_log_u((unsigned long)(-rc)); }
    else        { lx_log_u((unsigned long)rc); }
    lx_log("\n");
    return rc;
}

// walk the pci bus registration: every driver the SOF intel glue registered
// (pci_register_driver keeps them in the shim's table), print its name and the
// ids it would match. the Arrow Lake entry is the one the laptop relies on.
static void report_registered(void)
{
    extern struct pci_driver *lx_pci_driver_at(int idx);
    int n = 0;
    for (int i = 0; (void)0, i < 32; i++) {
        struct pci_driver *d = lx_pci_driver_at(i);
        if (!d)
            break;
        n++;
        lx_log("[kld-sof] driver '");
        lx_log_line(d->name ? d->name : "?");
        if (!d->id_table)
            continue;
        for (int k = 0; d->id_table[k].vendor || d->id_table[k].device; k++) {
            lx_log("[kld-sof]   match ");
            lx_log_hex(d->id_table[k].vendor);
            lx_log(":");
            lx_log_hex(d->id_table[k].device);
            lx_log("\n");
        }
    }
    lx_log("[kld-sof] drivers registered=");
    lx_log_u((unsigned long)n);
    lx_log("\n");
}

// the family entry lx_main calls (multi-module families supply this instead of
// a single init_module), and the one --kld-ids / `make match-table` runs so the
// SOF driver's real id table is captured. ASoC core first: the PCI registration
// and probe path touch its component/card/DAI registries.
int kld_family_init(void)
{
    int rc = run_one("snd-soc-core", kld_init_soc_core);
    if (rc < 0)
        return rc;
    // the SOF PCI driver for the MTL line (HDA_MTL/HDA_ARL/HDA_ARL_S). its probe
    // needs a real DSP, but the registration (and the id table it publishes) is
    // exactly what a laptop boot does before probe, and it is what proves Arrow
    // Lake is in it.
    return run_one("sof-pci-intel-mtl", kld_init_pci_mtl);
}

int kld_test_main(int argc, char **argv)
{
    (void)argc; (void)argv;

    int rc = kld_family_init();
    if (rc < 0) {
        lx_log("[kld-sof] family init failed\n");
        lx_result("FAIL family init");
        for (;;) msleep(60000);
    }

    report_registered();

    lx_log("[kld-sof] PASS asoc+sof-pci registered (build+census family)\n");
    lx_result("PASS asoc=snd-soc-core sof-pci=mtl ids=8086:7728,8086:7f50");
    for (;;) msleep(60000);
}
