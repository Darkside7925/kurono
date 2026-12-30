// kld container entry point.
//
// One container process per driver. It brings the shim up, runs the driver's
// module_init (which registers the pci driver; the shim then asks the broker
// for a matching device and calls probe), brings any registered net_device up,
// and then serves the device for as long as the container lives.
//
// Launched under Kurono like any other userspace program. Everything it says
// goes to fd 2 (com1) so a headless boot log is the whole story.
//
// end

#include "lx_emul.h"
#include <stdlib.h>   // getenv for KLD_STATS
#include <fcntl.h>    // open() for the net hot-unplug handshake
#include <unistd.h>   // close()

// kernel-context pieces, declared by hand (their headers are kernel-only).
void  lx_dma_init(void);
void  lx_net_bringup_all(void);
void  lx_net_stats_log(void);
void *lx_pci_bound_dev(void);
void  lx_os_sleep_ns(unsigned long long ns);
void  lx_os_idle_ms(int ms);

#ifndef KLD_DRIVER_NAME
#define KLD_DRIVER_NAME "unknown"
#endif
#ifndef KLD_KERNEL_VERSION
#define KLD_KERNEL_VERSION "unknown"
#endif

// provided by the driver via upstream's module_init/module_exit expansion under
// -DMODULE. weak so the container links even with no driver attached.
extern int  init_module(void)    __attribute__((weak));
extern void cleanup_module(void) __attribute__((weak));
// a test family (kld/tests) provides this and runs instead of the probe path.
extern int  kld_test_main(int argc, char **argv) __attribute__((weak));

// the driver interface this container was built with: `kos swap driver` refuses another one
#ifndef KURONO_KLD_ABI
#define KURONO_KLD_ABI "unset"
#endif
__attribute__((used)) const char kurono_kld_abi[] = "KURONO-KLDABI:" KURONO_KLD_ABI;

int lx_main_argc;
char **lx_main_argv;

static int lx_arg_is(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

int main(int argc, char **argv) {
    lx_main_argc = argc;
    lx_main_argv = argv;
    // KLD_STATS=1 enables the per-shim-thread wait/yield dump (N1).
    if (getenv("KLD_STATS")) {
        extern void lx_stats_start(void);
        lx_stats_start();
    }
    // --kld-ids / --kld-fw: run the family's initcalls with the pci bus
    // disabled and print the driver's own id table (host-side build step; no
    // broker call is made). --kld-fw also prints the per-family cfg fields.
    //
    if (argc == 2 && (lx_arg_is(argv[1], "--kld-ids") ||
                      lx_arg_is(argv[1], "--kld-fw"))) {
        extern int lx_ids_run(int with_extra);
        return lx_ids_run(argv[1][6] == 'f');
    }
    // the drm userspace test program started itself as a child process (kld/tests/dri_app.c)
    extern int kdri_child_main(int argc, char **argv) __attribute__((weak));
    if (kdri_child_main && argc >= 3 && lx_arg_is(argv[1], "--dri-child"))
        return kdri_child_main(argc, argv);
    if (kld_test_main) {
        extern void lx_corelib_init(void);
        extern void lx_os_heartbeat_start(void);
        lx_dma_init();
        lx_corelib_init();
        // a supervised test family (hwsim in the auto-start path) needs the beat.
        lx_os_heartbeat_start();
        return kld_test_main(argc, argv);
    }
    lx_log("[kld] container starting\n");
    // supervisor heartbeat thread, harmless without kurono.kld.sup
    extern void lx_os_heartbeat_start(void);
    lx_os_heartbeat_start();
    lx_log("[kld]   driver  = ");
    lx_log_line(KLD_DRIVER_NAME);
    lx_log("[kld]   kernel  = ");
    lx_log_line(KLD_KERNEL_VERSION);

    // built with -DMODULE, so module_init is init_module and module_exit is cleanup_module, the real
    // entry points. multi-module families like iwlwifi supply kld_family_init and per-object aliases.
    extern int kld_family_init(void) __attribute__((weak));
    if (!kld_family_init && !init_module) {
        lx_log("[kld] FAIL: no init_module symbol - the driver's module_init()\n"
               "[kld]       never produced an alias. check that -DMODULE is set\n"
               "[kld]       and the driver object is actually linked (not GC'd).\n");
        return 2;
    }

    // kurono.kld.iommutest=1 starts the container with this argument: arm the
    // negative iommu test before the driver maps its rx buffers.
    int test_mode = 0;
    // kurono.kld.replug=1 passes "diskexit" to a disk family: after the disk is
    // attached and the kernel has had time to read it, exit cleanly so the
    // auto-loop releases this container (the real teardown path) and, under the
    // same flag, relaunches it - which re-probes and re-attaches kld0. that is
    // the hot-unplug test's re-plug half.
    int disk_exit = 0;
    // kurono.kld.replug=1 passes "netexit" to a nic family: the container waits
    // until the kernel's net self-test has proved eth0 carried traffic (it
    // creates /tmp/netexit), then exits so the auto-loop tears the net bridge
    // down for real and relaunches it once.
    int net_exit = 0;
    for (int i = 1; i < argc; i++) {
        if (lx_arg_is(argv[i], "iommutest")) test_mode = 1;
        if (lx_arg_is(argv[i], "diskexit")) disk_exit = 1;
        if (lx_arg_is(argv[i], "netexit")) net_exit = 1;
    }
    if (test_mode)
        lx_dma_iommu_test_arm();

    // the page arena must exist before any driver code can call virt_to_page:
    // it defines vmemmap_base.
    lx_dma_init();
    // radix_tree_init() is an init/main.c call in Linux. xarray and idr users
    // (mac80211, iwlwifi, the apitest family) need its node cache.
    extern void lx_corelib_init(void);
    lx_corelib_init();

    lx_log("[kld] calling init_module() - driver probe path begins here\n");
    int rc = kld_family_init ? kld_family_init() : init_module();
    lx_log("[kld] init_module returned ");
    if (rc < 0) { lx_log("-"); lx_log_u((unsigned long)(-rc)); }
    else        { lx_log_u((unsigned long)rc); }
    lx_log("\n");
    if (rc != 0)
        return 1;

    // a probed driver is now a live device: bring its interfaces up (what
    // `ip link set up` does on linux) and serve it. the container only exits
    // by crashing or by an LX_UNIMPL trap, and the kernel runner then releases
    // every broker resource it held.
    // a family without a pci device may still be serving (btusb)
    extern int kld_family_serving(void) __attribute__((weak));
    if (lx_pci_bound_dev() || (kld_family_serving && kld_family_serving())) {
        lx_net_bringup_all();
        extern void kld_family_after_probe(void) __attribute__((weak));
        if (kld_family_after_probe)
            kld_family_after_probe();
        lx_log("[kld] driver is live; container serving\n");
        if (test_mode) {
            // let dhcp drive a frame into the canary, then exit so the runner
            // releases the domain and the teardown check runs.
            lx_os_sleep_ns(15000000000ull);
            lx_log("[kld] iommutest done, exiting for the domain teardown\n");
            return 0;
        }
        if (disk_exit) {
            // give the kernel's disk self-test time to read the attached disk
            // (klddisk/kldfs/kldfswr), then exit cleanly: exit_group ends every
            // thread, the runner returns, the auto-loop runs the REAL teardown
            // and (under the same boot flag) relaunches us. that cycle - exit,
            // release, re-probe, re-attach kld0 - is the hot-unplug test's
            // re-plug half.
            lx_os_sleep_ns(12000000000ull);
            lx_log("[kld] diskexit: exiting for the hot-unplug re-plug test\n");
            return 0;
        }
        if (net_exit) {
            // the kernel's nic self-test writes /tmp/netexit once eth0 has
            // carried traffic both ways (DHCP). exit then: exit_group ends every
            // thread, the runner returns, the auto-loop runs the REAL teardown
            // (KldNet::Detach + ring free) and relaunches us without this arg.
            // the second container re-probes the device and re-attaches eth0.
            //
            for (int i = 0; i < 2400; i++) {
                int fd = open("/tmp/netexit", O_RDONLY);
                if (fd >= 0) { close(fd); break; }
                lx_os_sleep_ns(50000000ull);   // 50 ms
            }
            lx_log("[kld] netexit: exiting for the net hot-unplug test\n");
            return 0;
        }
        // a dongle unplug leaves no device behind: leave so the kernel runner
        // releases the bridge and relaunches when one is plugged back.
        extern int lx_usbbridge_gone(void) __attribute__((weak));
        // the leader idles in poll(): on the bsp that donates time to Kurono's
        // cooperative kernel processes instead of starving them (lx_os.c).
        extern int lx_os_hang_requested(void);
        for (;;) {
            for (int i = 0; i < 5; i++)
                lx_os_idle_ms(1000);
            extern int lx_pci_was_released(void);
            if (lx_pci_was_released()) {
                lx_log("[kld] driver released without a live device; exiting\n");
                return 1;
            }
            // injected exit0: a clean return; injected hang: block the
            // serving loop for good
            if (lx_usbbridge_gone && lx_usbbridge_gone()) {
                lx_log("[kld] dongle gone; exiting for replug\n");
                return 0;
            }
            if (lx_os_hang_requested() == 2)
                return 0;
            while (lx_os_hang_requested())
                lx_os_idle_ms(1000);
            lx_net_stats_log();
        }
    }

    if (cleanup_module) {
        lx_log("[kld] no device bound; calling cleanup_module()\n");
        cleanup_module();
    }

    // also drive anything that registered through the shim registry (reserved
    // for future multi-module containers).
    if (lx_initcall_count() > 0) lx_run_initcalls();

    lx_log("[kld] container done\n");
    return 0;
}

// end of file.
