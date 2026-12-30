
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/tty.h>
#include <linux/tty_driver.h>
#include <linux/tty_flip.h>
#include <linux/tty_port.h>
#include <linux/usb.h>
#include <linux/usb/serial.h>
#include <linux/delay.h>
#include <linux/kdev_t.h>

#include "kimpl/lx_kshim.h"

extern int kld_init_usb(void);         // drivers/usb/core/usb.c
extern int kld_init_usb_serial(void);  // drivers/usb/serial/usb-serial.c
extern int kld_init_ftdi_sio(void);    // drivers/usb/serial/ftdi_sio.c
extern int kld_init_xhci_pci(void);    // drivers/usb/host/xhci-pci.c
// lx_emul/kimpl/lx_tty_deps.c: n_tty_init() + tty_init(), the two start-up
// calls the container gets from neither printk nor drivers/char/mem.c.
extern void lx_tty_core_start(void);
// userspace-half handshake (lx_emul/lx_emul.c): writes /tmp/usbserial.result.
extern void lx_result(const char *s);
// receive capture (lx_emul/kimpl/lx_usbserial.c): the bytes ftdi_sio handed to
// the TTY core, i.e. the host's echo.
extern unsigned int lx_ttyrx_total(void);
extern int lx_ttyrx_copy(char *out, int max);

static int run_one(const char *name, int (*fn)(void))
{
    lx_log("[kld-usbserial] init ");
    lx_log(name);
    lx_log(" -> ");
    int rc = fn ? fn() : -1;
    if (rc < 0) { lx_log("-"); lx_log_u((unsigned long)(-rc)); }
    else        { lx_log_u((unsigned long)rc); }
    lx_log("\n");
    return rc;
}

int kld_family_init(void)
{
    int rc;
    lx_tty_core_start();   // n_tty + /dev/tty, before any usb-serial port exists
    rc = run_one("usb-core", kld_init_usb);
    if (rc < 0)
        return rc;
    rc = run_one("usb-serial", kld_init_usb_serial);
    if (rc < 0)
        return rc;
    rc = run_one("ftdi_sio", kld_init_ftdi_sio);
    if (rc < 0)
        return rc;
    rc = run_one("xhci-pci", kld_init_xhci_pci);
    if (rc < 0)
        return rc;
    return 0;
}

// the minor of the first port the usb-serial core registered. tty_port_
// register_device() links the port into the driver's ports[] array at its
// index, which is the ttyUSB minor (the probe runs on the hub workqueue, so
// after_probe polls for it).
static int find_ttyusb_minor(void)
{
    struct tty_driver *drv = usb_serial_tty_driver;
    if (!drv || !drv->ports)
        return -1;
    for (int i = 0; i < drv->num; i++)
        if (drv->ports[i])
            return i;
    return -1;
}

void kld_family_after_probe(void)
{
    const char *line = "KLDUSBSER hello from the guest\n";
    int len = (int)strlen(line);
    int minor = -1;

    for (int i = 0; i < 300 && minor < 0; i++) {
        minor = find_ttyusb_minor();
        if (minor < 0)
            msleep(100);
    }
    if (minor < 0) {
        lx_log("[kld-usbserial] no ttyUSB port registered after 30 s\n");
        lx_result("FAIL no ttyUSB port");
        return;
    }
    lx_log("[kld-usbserial] ttyUSB");
    lx_log_u((unsigned long)minor);
    lx_log(" registered\n");

    dev_t dev = MKDEV(188, minor);   // USB_SERIAL_TTY_MAJOR
    struct tty_struct *tty = tty_kopen_exclusive(dev);
    if (IS_ERR(tty)) {
        lx_log("[kld-usbserial] tty_kopen_exclusive failed rc=");
        lx_log_u((unsigned long)PTR_ERR(tty));
        lx_log("\n");
        lx_result("FAIL tty open");
        return;
    }
    if (!tty->ops || !tty->ops->open || !tty->ops->write) {
        lx_log("[kld-usbserial] tty has no open/write op\n");
        tty_unlock(tty);
        lx_result("FAIL no tty ops");
        return;
    }
    int rc = tty->ops->open(tty, NULL);
    if (rc) {
        lx_log("[kld-usbserial] tty open rc=-");
        lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
        lx_log("\n");
        tty_unlock(tty);
        lx_result("FAIL tty open op");
        return;
    }
    clear_bit(TTY_HUPPED, &tty->flags);
    tty_unlock(tty);

    // switch to raw mode before writing. The default termios carries ECHO|ICANON, so the incoming
    // echo would be echoed straight back out, and the host's echo would bounce forever. A serial test
    // wants raw mode anyway. tty_set_termios() runs the driver's own set_termios (ftdi_set_termios)
    // and the ldisc change together.
    struct ktermios tio;
    down_read(&tty->termios_rwsem);
    tio = tty->termios;
    up_read(&tty->termios_rwsem);
    tio.c_lflag &= ~(ICANON | ECHO | ECHOE | ECHOK | ECHONL | ISIG | IEXTEN);
    tio.c_iflag &= ~(IXON | IXOFF | IXANY | ICRNL | INLCR | BRKINT | ISTRIP);
    tio.c_oflag &= ~OPOST;
    tio.c_cflag |= CLOCAL | CREAD;
    tio.c_cflag &= ~CRTSCTS;
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    tty_set_termios(tty, &tio);

    lx_log("[kld-usbserial] tty opened, writing the test line\n");

    // straight through the driver's write op: this is what the ldisc would do,
    // and it keeps the proof free of line-discipline canonicalisation (the host
    // echoes a newline-terminated line, but nothing here depends on it).
    //
    ssize_t wrote = tty->ops->write(tty, (const u8 *)line, (size_t)len);
    lx_log("[kld-usbserial] wrote=");
    lx_log_u((unsigned long)(wrote < 0 ? 0 : wrote));
    lx_log("\n");

    // the bulk-out URB carries it to the chardev, the rig's host echo server
    // sends it back, ftdi_sio's read path inserts it into the tty buffer and the
    // wrapper captured it. poll for our line.
    bool match = false;
    char got[192];
    for (int i = 0; i < 200 && !match; i++) {
        msleep(100);
        lx_ttyrx_copy(got, (int)sizeof(got));
        if (strstr(got, "KLDUSBSER hello") != NULL)
            match = true;
        else if (lx_ttyrx_total() == 0 && i > 60)
            break;   // nothing is ever coming (no echo backend)
    }
    lx_log("[kld-usbserial] rx total=");
    lx_log_u((unsigned long)lx_ttyrx_total());
    lx_log(" got=\"");
    lx_log_line(got);
    lx_log("\"\n");

    char res[160];
    if (match) {
        scnprintf(res, sizeof(res), "PASS tx=%d rx=%u match=1 ttyUSB%d",
                  (int)wrote, lx_ttyrx_total(), minor);
    } else if (wrote >= len) {
        scnprintf(res, sizeof(res), "FAIL tx=%d but no echo (rx=%u)",
                  (int)wrote, lx_ttyrx_total());
    } else {
        scnprintf(res, sizeof(res), "FAIL tty write failed tx=%d",
                  (int)wrote);
    }
    lx_log("[kld-usbserial] ");
    lx_log(res);
    lx_log("\n");
    lx_result(res);
}

// end
