// usb_storage family init order for the shared KLD container entry. The harness runs the module
// entries in the order a real kernel's initcalls use: usb_init() (subsys_initcall:

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/usb.h>
#include <linux/delay.h>
#include <linux/blkdev.h>

#include "kimpl/lx_kshim.h"

extern int kld_init_usb(void);           // drivers/usb/core/usb.c
extern int kld_init_usb_storage(void);   // drivers/usb/storage/usb.c
extern int kld_init_sd(void);            // drivers/scsi/sd.c
extern int kld_init_xhci_pci(void);      // drivers/usb/host/xhci-pci.c

int kld_family_init(void)
{
    int rc;

    // usb_init() is a MODULE here (drivers/usb/core/usb.c is not in
    // BUILTIN_usb_storage), unlike init_scsi which is obj-y and already ran
    // through lx_corelib_init. usb_init registers the usb bus, the generic
    // driver and the HUB driver - without it the root hubs never become hubs
    // and nothing enumerates.
    rc = kld_init_usb();
    if (rc) {
        lx_log("[kld-usbstrg] usb core init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    // the two true modules still need their usb_driver / scsi driver
    // registered before the controller probe can enumerate anything for them
    // to bind to.
    rc = kld_init_usb_storage();
    if (rc) {
        lx_log("[kld-usbstrg] usb-storage init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    rc = kld_init_sd();
    if (rc) {
        lx_log("[kld-usbstrg] sd init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    // the controller probe schedules the hub workqueue that enumerates the
    // attached mass-storage device; usb-storage then probes it, registers a
    // SCSI host, sd binds the LUN and calls device_add_disk.
    rc = kld_init_xhci_pci();
    if (rc) {
        lx_log("[kld-usbstrg] xhci-pci init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    lx_log("[kld-usbstrg] registered: usb-storage + sd on the scsi bus\n");
    return 0;
}

// the proof is the container's own enumeration of the emulated usb-storage device
// up to a gendisk. poll, because the scan is asynchronous.
struct lx_usb_report {
    int total;
    int roots;
    int devices;
    bool have;
    unsigned int vid, pid, cls, speed;
};

static int lx_usb_each(struct usb_device *udev, void *data)
{
    struct lx_usb_report *r = (struct lx_usb_report *)data;

    r->total++;
    if (udev->devnum == 1 && !udev->parent) {
        r->roots++;
        return 0;
    }
    r->devices++;
    if (!r->have) {
        r->have  = true;
        r->vid   = udev->descriptor.idVendor;
        r->pid   = udev->descriptor.idProduct;
        r->cls   = udev->descriptor.bDeviceClass;
        r->speed = (unsigned int)udev->speed;
    }
    return 0;
}

void kld_family_after_probe(void)
{
    struct lx_usb_report r;
    struct block_device *bdev = NULL;
    struct gendisk *disk = NULL;
    sector_t cap = 0;

    // the scsi scan and sd's device_add_disk run on workqueues, so poll until a
    // disk appears (or the device never made it through the stack).
    for (int i = 0; i < 60; i++) {
        bdev = lx_bdev_last();
        if (bdev && bdev->bd_disk && bdev->bd_queue) {
            disk = bdev->bd_disk;
            cap = get_capacity(disk);
            break;
        }
        msleep(100);
    }
    memset(&r, 0, sizeof(r));
    usb_for_each_dev(&r, lx_usb_each);

    lx_log("[kldtest] usb_storage ");
    lx_log((disk && cap > 0) ? "PASS" : "FAIL");
    lx_log(" (roots=");
    lx_log_u((unsigned long)r.roots);
    lx_log(" devices=");
    lx_log_u((unsigned long)r.devices);
    lx_log(" total=");
    lx_log_u((unsigned long)r.total);
    if (r.have) {
        lx_log(" vid=0x");
        lx_log_hex(r.vid);
        lx_log(" pid=0x");
        lx_log_hex(r.pid);
        lx_log(" class=0x");
        lx_log_hex(r.cls);
        lx_log(" speed=");
        lx_log_u((unsigned long)r.speed);
    }
    if (disk) {
        lx_log(" disk=");
        lx_log(disk->disk_name);
        lx_log(" capacity_sectors=");
        lx_log_u((unsigned long)cap);
    } else {
        lx_log(" disk=(none)");
    }
    lx_log(")\n");

    if (disk && cap > 0)
        lx_disk_attach_from_last();
}

// end of file.
