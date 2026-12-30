// the camera container: upstream v4l2 core, videobuf2, uvcvideo and vivid on the
// upstream usb core. usb devices arrive through lx_usbdev.c (urbs forwarded to
// the native xhci driver). vivid is only registered when asked for.
#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/string.h>

#include "kimpl/lx_kshim.h"

extern int kld_init_v4l2_dev(void);       /* v4l2-dev.c */
extern int kld_init_usb(void);       /* usb.c */
extern int kld_init_uvc_driver(void);    /* uvc_driver.c */
extern int kld_init_vivid_core(void);      /* vivid-core.c */
extern int lx_v4l2_start(void);
extern void lx_os_sleep_ns(unsigned long long ns);
extern int lx_usbbridge_start(void);
extern unsigned vivid_debug;
extern int lx_main_argc;
extern char **lx_main_argv;

static int lx_flag(const char *name)
{
    for (int i = 1; i < lx_main_argc; i++)
        if (!strcmp(lx_main_argv[i], name))
            return 1;
    return 0;
}

static int run_one(const char *name, int (*fn)(void))
{
    int rc = fn();
    lx_log("[kld-uvc] init ");
    lx_log(name);
    lx_log(rc < 0 ? " failed " : " ok ");
    lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
    lx_log("\n");
    return rc;
}

int kld_family_init(void)
{
    int rc;
    if (lx_flag("--kld-ids"))
        return 0;    /* no pci ids: the kernel starts this family itself */
    rc = run_one("videodev", kld_init_v4l2_dev);
    if (rc < 0)
        return rc;
    rc = run_one("bridge", lx_v4l2_start);
    if (rc < 0)
        return rc;
    if (lx_flag("vivid")) {
        vivid_debug = lx_flag("vdebug");
        run_one("vivid", kld_init_vivid_core);
    }
    if (run_one("usbcore", kld_init_usb) >= 0) {
        run_one("uvcvideo", kld_init_uvc_driver);
        rc = lx_usbbridge_start();
        lx_log("[kld-uvc] init usbdev ");
        lx_log(rc < 0 ? "failed " : "ok ");
        lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
        lx_log("\n");
    }
    lx_log("[kld-uvc] serving\n");
    for (;;)
        lx_os_sleep_ns(1000000000ull);
}

void kld_family_after_probe(void)
{
}
