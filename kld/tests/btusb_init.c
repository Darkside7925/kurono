// btusb family init order for the shared KLD container entry. A real kernel runs usb_init() (the usb
// bus, the generic device driver, the hub driver, usbfs) before btusb's module_init, which registers
// its usb_driver on that bus. The container has no initcall sections, so the harness calls the two
// module entries in that order.

#include <linux/kernel.h>
#include <linux/usb.h>

#include "kimpl/lx_kshim.h"

// usb_bus_type lives in drivers/usb/core/usb.h (driver-private, like the hub
// internals); the family build already carries the linux tree on the include
// path, so the test can read the same declaration the driver does.
#include "drivers/usb/core/usb.h"

extern int kld_init_usb(void);   // drivers/usb/core/usb.c
extern int kld_init_btusb(void); // drivers/bluetooth/btusb.c
extern int lx_usbbridge_start(void);
extern int lx_btmgr_start(void);
extern void lx_btcore_init(void);
extern int kld_init_input(void);
extern int kld_init_hid_core(void);
extern int kld_init_hid_generic(void);
extern int kld_init_core(void);   // net/bluetooth/hidp/core.c
extern int kld_init_af_bluetooth(void);   // net/bluetooth/af_bluetooth.c // lx_emul/kimpl/lx_usbbridge.c

static int lx_btusb_serving;

int kld_family_init(void)
{
    int rc = kld_init_usb();
    if (rc) {
        lx_log("[kld-btusb] usb core init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    // btusb registers a usb_driver; without usb_init's bus there is nothing to
    // register onto, which is why the order matters.
    rc = kld_init_input();
    if (!rc) rc = kld_init_hid_core();
    if (!rc) rc = kld_init_hid_generic();
    if (rc)
        return rc;
    lx_btcore_init();
    rc = kld_init_af_bluetooth();
    if (rc)
        return rc;
    rc = kld_init_btusb();
    if (rc)
        return rc;
    // the real dongle, if the kernel lends one (a host load has none)
    rc = lx_usbbridge_start();
    if (rc)
        lx_log("[kld-btusb] no dongle from the usb bridge\n");
    else
        lx_btusb_serving = !lx_btmgr_start();
    return 0;
}

int kld_family_serving(void) { return lx_btusb_serving; }

// the container's own proof, printed to com1: the bluetooth HCI transport
// registered on the usb bus. there is no controller to bind, so PASS is
// "usb_init ran and btusb's driver is on the bus with its id table", which is
// exactly what a host load shows.
struct lx_usb_drv_report {
    int usb_drivers;
    bool found;
};

static int lx_usb_driver_each(struct device_driver *drv, void *data)
{
    struct lx_usb_drv_report *r = (struct lx_usb_drv_report *)data;

    r->usb_drivers++;
    if (!r->found && drv && drv->name && !strcmp(drv->name, "btusb"))
        r->found = true;
    return 0;
}

void kld_family_after_probe(void)
{
    struct lx_usb_drv_report r;

    memset(&r, 0, sizeof(r));
    bus_for_each_drv(&usb_bus_type, NULL, &r, lx_usb_driver_each);

    lx_log("[kldtest] btusb ");
    lx_log(r.found ? "PASS" : "FAIL");
    lx_log(" (usb_drivers=");
    lx_log_u((unsigned long)r.usb_drivers);
    lx_log(" btusb=");
    lx_log(r.found ? "1" : "0");
    lx_log(")\n");
}

// end of file.
