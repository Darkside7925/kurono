// usb/xhci family init order for the shared KLD container entry.
//
// a real kernel runs, in initcall order, usb_init() (subsys_initcall: the usb
// bus, the generic/hub drivers, usbfs) and then the xhci pci driver's
// module_init, whose probe resets the controller and adds the hcd (which
// registers the root hub and lets the hub driver enumerate). the container has
// no initcall sections, so the harness runs the two module entries in that
// order.

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/usb.h>
#include <linux/hid.h>
#include <linux/delay.h>

#include "kimpl/lx_kshim.h"

extern int kld_init_usb(void);         // drivers/usb/core/usb.c
extern int kld_init_xhci_pci(void);    // drivers/usb/host/xhci-pci.c
extern int kld_init_usbhid(void);      // drivers/hid/usbhid/hid-core.c
extern int kld_init_hid_generic(void); // drivers/hid/hid-generic.c

int kld_family_init(void)
{
    int rc = kld_init_usb();
    if (rc) {
        lx_log("[kld-usb] usb core init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    // usbhid's usb_driver must be registered before the hub workqueue
    // enumerates the attached devices, so its module entry runs before the
    // controller probe (which only schedules that work).
    rc = kld_init_usbhid();
    if (rc)
        return rc;
    // hid-core registered the hid bus inside usbhid's init, so hid-generic can
    // now register its driver; without it no HID interface has a driver to
    // bind to and the keyboard never becomes an input device.
    rc = kld_init_hid_generic();
    if (rc)
        return rc;
    return kld_init_xhci_pci();
}

// the proof is the container's own enumeration of the QEMU controller: one root
// hub per hcd and the descriptor the hub read. poll, since hub_wq is async.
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

// usbhid is part of this family: the hub reads the descriptor, hid-core parses
// the report descriptor into a HID device on the hid bus, and hid-generic
// starts it and registers an input device. count both from their own buses.
struct lx_hid_report {
    int hid_devices;
    bool have;
    unsigned int vendor, product, bus;
    const char *driver;
    struct hid_device *kbd;   // the first non-mouse hid device
    struct hid_device *ptr;   // the absolute-pointer hid device (usb-tablet)
};

static int lx_hid_each(struct device *dev, void *data)
{
    struct lx_hid_report *r = (struct lx_hid_report *)data;
    struct hid_device *hdev = to_hid_device(dev);

    r->hid_devices++;
    if (!r->have) {
        r->have   = true;
        r->vendor = hdev->vendor;
        r->product = hdev->product;
        r->bus    = hdev->bus;
        r->driver = dev->driver ? dev->driver->name : NULL;
    }
    // the pointer is the hid device whose input_dev reports ABS_X/ABS_Y. the
    // qemu usb-tablet's interface protocol is 0 (not USB_INTERFACE_PROTOCOL_MOUSE),
    // so hdev->type is HID_TYPE_USBNONE exactly like a boot keyboard: the ABS
    // capability is the authoritative discriminator, not the type.
    struct hid_input *hi = list_first_entry_or_null(&hdev->inputs, struct hid_input, list);
    bool is_ptr = hi && hi->input && test_bit(ABS_X, hi->input->absbit);
    if (!r->ptr && is_ptr)
        r->ptr = hdev;
    // the boot keyboard is the hid device that is NOT the absolute pointer; the
    // pointer bridge owns the tablet.
    if (!r->kbd && !is_ptr && hdev->type != HID_TYPE_USBMOUSE)
        r->kbd = hdev;
    return 0;
}

// the keyboard bridge. It is opt-in: only a container started with "usbhid" forwards decoded keyboard
// reports to the kernel, so a normal boot's input path is untouched. "usbhid-test" additionally
// injects one synthetic boot-protocol report pair on the real hid device, which makes the boot test
// self-contained (no qemu monitor keystroke).
extern void lx_usbhid_bridge_start(void);
extern void lx_usbtablet_bridge_start(void);
extern unsigned int lx_usbtablet_posted(void);
extern int  lx_main_argc;
extern char **lx_main_argv;

static int lx_arg_is(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static int lx_have_arg(const char *want)
{
    for (int i = 1; i < lx_main_argc; i++)
        if (lx_main_argv && lx_main_argv[i] && lx_arg_is(lx_main_argv[i], want))
            return 1;
    return 0;
}

// the usbhid irq thread may hold hid->driver_input_lock when we call; a busy
// return is retried rather than treated as a failure.
static int lx_usbhid_inject(struct hid_device *hid, u8 *rep)
{
    int rc = -1;
    for (int i = 0; i < 20; i++) {
        rc = hid_safe_input_report(hid, HID_INPUT_REPORT, rep, 8, 8, 0);
        if (rc != -EBUSY && rc != -EAGAIN)
            break;
        msleep(20);
    }
    return rc;
}

// drive one absolute pointer sample on the tablet's own input_dev, emitting the
// same EV_ABS/EV_KEY/EV_SYN sequence hid-input produces after decoding a report
// (ABS_X then ABS_Y then the BTN_* edge then SYN_REPORT). the input_event
// wrapper coalesces it into one broker post. no raw report is synthesised: the
// decoded-event path is exactly where the bridge lives, and it does not depend
// on qemu's report-descriptor bytes.
static int lx_usbtablet_inject(struct hid_device *hid, int x, int y, int btn)
{
    struct hid_input *hi = list_first_entry_or_null(&hid->inputs, struct hid_input, list);
    struct input_dev *in = hi ? hi->input : NULL;

    if (!in)
        return 0;
    input_event(in, EV_ABS, ABS_X, x);
    input_event(in, EV_ABS, ABS_Y, y);
    if (btn & 1) input_event(in, EV_KEY, BTN_LEFT, 1);
    input_sync(in);
    if (btn & 1) input_event(in, EV_KEY, BTN_LEFT, 0);
    msleep(5);
    input_sync(in);
    return 1;
}

void kld_family_after_probe(void)
{
    struct lx_usb_report r;
    struct lx_hid_report h;

    // the hub enumerates from hub_wq and hid_add_device from the usbhid probe,
    // so poll until a HID device exists (or the keyboard never arrives).
    for (int i = 0; i < 60; i++) {
        memset(&r, 0, sizeof(r));
        memset(&h, 0, sizeof(h));
        usb_for_each_dev(&r, lx_usb_each);
        bus_for_each_dev(&hid_bus_type, NULL, &h, lx_hid_each);
        if (h.hid_devices || i == 59)
            break;
        msleep(100);
    }

    lx_log("[kldtest] usbxhci ");
    lx_log((r.roots > 0 && r.devices > 0 && h.hid_devices > 0) ? "PASS" : "FAIL");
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
    lx_log(" hid=");
    lx_log_u((unsigned long)h.hid_devices);
    if (h.have) {
        lx_log(" hdev=0x");
        lx_log_hex((h.vendor << 16) | h.product);
        lx_log(" hbus=0x");
        lx_log_hex(h.bus);
        lx_log(" hdrv=");
        lx_log(h.driver ? h.driver : "(none)");
    }
    lx_log(")\n");

    if (!lx_have_arg("usbhid") && !lx_have_arg("usbhidetest") &&
        !lx_have_arg("usbtablet") && !lx_have_arg("usbtablettest"))
        return;
    // each bridge starts only for its own arg: the keyboard half for
    // "usbhid"/"usbhidetest", the pointer half for "usbtablet"/"usbtablettest".
    // a plain usbxhci kldtest passes "usbhidetest" (keyboard half) and must not
    // start the pointer bridge, so a normal boot's input path never changes.
    //
    if (lx_have_arg("usbhid") || lx_have_arg("usbhidetest"))
        lx_usbhid_bridge_start();
    if (lx_have_arg("usbtablet") || lx_have_arg("usbtablettest"))
        lx_usbtablet_bridge_start();
    // a real boot's "usbhid"/"usbtablet" opt-in starts the bridges; only the
    // boot test's "...test" arg additionally injects (self-contained proof).
    if (!lx_have_arg("usbhidetest") && !lx_have_arg("usbtablettest"))
        return;
    if (lx_have_arg("usbhidetest")) {
        if (!h.kbd) {
            lx_log("[kldtest] usbhid inject: no keyboard hid device\n");
        } else {
            // 'a' down then up: one key edge is enough for the kernel self-test,
            // and the release leaves no key logically held.
            u8 press[8]   = { 0, 0, 0x04, 0, 0, 0, 0, 0 };
            u8 release[8] = { 0 };
            msleep(200);
            int down = lx_usbhid_inject(h.kbd, press);
            msleep(20);
            int up = lx_usbhid_inject(h.kbd, release);
            lx_log("[kldtest] usbhid inject rc=");
            lx_log_u((unsigned long)(down < 0 ? -down : down));
            lx_log(down < 0 ? "(err) " : " ");
            lx_log_u((unsigned long)(up < 0 ? -up : up));
            lx_log(up < 0 ? "(err)\n" : "\n");
        }
    }
    if (lx_have_arg("usbtablettest")) {
        if (!h.ptr) {
            lx_log("[kldtest] usbtablet inject: no pointer hid device\n");
            return;
        }
        // two absolute samples on the tablet's own input_dev: the same
        // EV_ABS/EV_KEY/EV_SYN sequence hid-input emits after decoding a report,
        // so the input_event wrapper sees exactly what a real report produces.
        // the wrapper coalesces each completed sample into one broker post.
        //
        msleep(200);
        int n = lx_usbtablet_inject(h.ptr, 0x2000, 0x1000, 0);
        msleep(20);
        n += lx_usbtablet_inject(h.ptr, 0x4000, 0x2000, 1);   // left button down
        msleep(20);
        n += lx_usbtablet_inject(h.ptr, 0x4000, 0x2000, 0);   // ... and up
        msleep(50);
        lx_log("[kldtest] usbtablet inject samples=");
        lx_log_u((unsigned long)n);
        lx_log(" posted=");
        lx_log_u((unsigned long)lx_usbtablet_posted());
        lx_log("\n");
    }
}

// end of file.
