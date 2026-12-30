// usb-net family init order for the shared KLD container entry.
//
// a real kernel runs, in initcall order, usb_init() (subsys_initcall: the usb
// bus, the generic/hub drivers), then the two usb_drivers that make up the
// usb-net path (cdc_ether's and rndis_host's module_init), and finally the xhci
// pci driver's module_init, whose probe resets the controller, adds the hcd and
// lets the hub driver enumerate. the container has no initcall sections, so the
// harness runs those entries in that order. QEMU 10's -device usb-net is an
// RNDIS device, so rndis_host is the one that binds; cdc_ether is its shared
// CDC core and registers its own (ECM) driver next to it, exactly as upstream's
// two modules do.

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/usb.h>
#include <linux/delay.h>
#include <linux/netdevice.h>

#include "kimpl/lx_kshim.h"

extern int kld_init_usb(void);          // drivers/usb/core/usb.c
extern int kld_init_cdc_ether(void);    // drivers/net/usb/cdc_ether.c
extern int kld_init_rndis_host(void);   // drivers/net/usb/rndis_host.c
extern int kld_init_ax88179_178a(void); // drivers/net/usb/ax88179_178a.c
extern int kld_init_cdc_ncm(void);      // drivers/net/usb/cdc_ncm.c
extern int kld_init_r8152(void);        // drivers/net/usb/r8152.c
extern int kld_init_xhci_pci(void);     // drivers/usb/host/xhci-pci.c

int kld_family_init(void)
{
    int rc = kld_init_usb();
    if (rc) {
        lx_log("[kld-usbnet] usb core init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    // both usb_drivers must be registered before the controller probe can
    // enumerate anything for them to bind to.
    rc = kld_init_cdc_ether();
    if (rc) {
        lx_log("[kld-usbnet] cdc_ether init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    rc = kld_init_rndis_host();
    if (rc) {
        lx_log("[kld-usbnet] rndis_host init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    rc = kld_init_ax88179_178a();
    if (rc) {
        lx_log("[kld-usbnet] ax88179_178a init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    rc = kld_init_cdc_ncm();
    if (rc) {
        lx_log("[kld-usbnet] cdc_ncm init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    rc = kld_init_r8152();
    if (rc) {
        lx_log("[kld-usbnet] r8152 init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    // the controller probe schedules the hub workqueue that enumerates the
    // attached usb-net device; rndis_host then claims its control interface,
    // usbnet binds and register_netdev publishes eth0.
    rc = kld_init_xhci_pci();
    if (rc) {
        lx_log("[kld-usbnet] xhci-pci init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    lx_log("[kld-usbnet] registered: cdc_ether + rndis_host on the usb bus\n");
    return 0;
}

// the boot-test marker
// the usb core has no class bridge into Kurono, so the container's proof that
// the emulated network device was understood is the net_device usbnet published
// after rndis_host's bind. the hub enumerates from hub_wq, so poll for eth0
// (lx_main's own bringup ran before it existed) and then run the same bringup
// the nic families do: ndo_open, then attach the frame ring to Kurono's eth0.
//
static volatile int g_model_tap_hits;
static int g_model_expect_len;
static unsigned char g_model_expect[256];

static void usbnet_model_tap(const unsigned char *data, unsigned int len)
{
    if ((int)len == g_model_expect_len && !memcmp(data, g_model_expect, len))
        g_model_tap_hits++;
}

static struct net_device *find_our_netdev(void)
{
    static const char *names[] = { "eth0", "usb0", "eth1", "usb1", "wwan0", "wlan0" };
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        int idx = lx_net_ifindex_name(names[i]);
        if (idx >= 0) {
            struct net_device *d = __dev_get_by_index(NULL, idx);
            if (d)
                return d;
        }
    }
    return NULL;
}

void kld_family_after_probe(void)
{
    struct net_device *dev = NULL;
    const char *model = lx_nic_model_name();
    int is_model = model && (!strcmp(model, "r8152") || !strcmp(model, "ax88179") ||
                             !strcmp(model, "cdc_ncm"));

    // usbnet named the interface usb0 (usbnet.c's own "usb%d" name), so poll
    // for any registered net_device instead of guessing the name.
    for (int i = 0; i < 400; i++) {
        if (lx_net_count() > 0)
            break;
        msleep(100);
    }
    lx_net_bringup_all();
    dev = find_our_netdev();
    lx_log("[kld-usbnet] ");
    lx_log(dev ? "netdev present" : "netdev missing");
    if (dev) {
        lx_log(" name ");
        lx_log(dev->name);
        lx_log(" mac ");
        const unsigned char *m = dev->dev_addr;
        for (int i = 0; i < 6; i++) {
            static const char h[] = "0123456789abcdef";
            char b[4] = { h[m[i] >> 4], h[m[i] & 15], (char)(i < 5 ? ':' : '\n'), 0 };
            lx_log(b);
        }
    } else {
        lx_log("\n");
        if (is_model) {
            lx_result("FAIL no net_device");
            return;
        }
        lx_log("[kld-usbnet] no net_device was published\n");
        return;
    }

    if (!is_model) {
        // QEMU's usb-net link is always up; usbnet only turns its carrier on
        // from a status indication, and the emulated device does not send one,
        // so report the link the driver opened instead of waiting forever.
        //
        if (!netif_carrier_ok(dev))
            netif_carrier_on(dev);
        return;
    }

    char want[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x58 };
    if (!strcmp(model, "r8152"))
        want[5] = 0x59;
    else if (!strcmp(model, "ax88179"))
        want[5] = 0x5a;
    int mac_ok = !memcmp(dev->dev_addr, want, 6);
    for (int i = 0; i < 100 && !netif_carrier_ok(dev); i++)
        msleep(50);
    int link = netif_carrier_ok(dev);

    g_model_tap_hits = 0;
    lx_net_tap(dev->name, usbnet_model_tap);
    g_model_expect_len = 60;
    memset(g_model_expect, 0, sizeof(g_model_expect));
    for (int i = 0; i < 6; i++) g_model_expect[i] = 0xff;
    for (int i = 0; i < 6; i++) g_model_expect[6 + i] = want[i];
    g_model_expect[12] = 0x88;
    g_model_expect[13] = 0xb5;
    const char mark[] = "KURONO-USB-MODEL";
    memcpy(g_model_expect + 14, mark, sizeof(mark));
    int rc = lx_net_send_name(dev->name, g_model_expect, (unsigned int)g_model_expect_len);
    for (int i = 0; i < 300 && g_model_tap_hits == 0; i++)
        msleep(20);
    char line[160];
    int pass = mac_ok && link && g_model_tap_hits > 0;
    int n = 0;
    const char *p = pass ? "PASS model=" : "FAIL model=";
    while (*p && n < 140) line[n++] = *p++;
    p = model;
    while (*p && n < 140) line[n++] = *p++;
    snprintf(line + n, sizeof(line) - (size_t)n,
             " mac=%d link=%d tap=%d rc=%d", mac_ok, link, (int)g_model_tap_hits, rc);
    lx_log("[usbnet-model] ");
    lx_log(line);
    lx_log("\n");
    lx_result(line);
}

// end
