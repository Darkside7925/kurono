// lx_emul: the container side of the usb HID pointer bridge (usb-tablet half of kld_usb item 4). The
// unmodified hid-input driver turns an absolute tablet report into input_event() calls (ABS_X, ABS_Y,
// the BTN_* keys) and ends the report with a SYN_REPORT. This file wraps input_event() with linker
// --wrap, so the driver and the input core stay untouched.

#include <linux/kernel.h>
#include <linux/input.h>
#include <linux/types.h>

#include "lx_kshim.h"
#include "lx_broker.h"

// userspace-context OS glue (lx_os.c / lx_sched.c).
struct lx_task *lx_task_spawn(const char *name, int (*fn)(void *), void *arg);
void lx_os_idle_ms(int ms);

void __real_input_event(struct input_dev *dev, unsigned int type,
                        unsigned int code, int value);

// the tablet's logical range. QEMU's usb-tablet declares logical 0..0x7FFF for
// ABS_X/ABS_Y; a report outside it is clamped (hid-input already clamps, this
// is the second guard).
#define LX_TABLET_MAX 0x7FFF

static volatile int g_abs_x, g_abs_y;
static volatile unsigned int g_btn;      // bit0 left, bit1 right, bit2 middle
static volatile unsigned int g_pending;  // a completed report waits to be posted
static volatile unsigned int g_posted, g_failed;
static volatile unsigned int g_have_abs; // 3 once ABS_X and ABS_Y were both seen
// the one input device that owns the absolute pointer. a key report from a
// different device must not complete a tablet sample. written under the irq
// lock that hid-input's callers hold, read by the drain thread.
static struct input_dev *volatile g_abs_dev;

static int clamp_abs(int v)
{
    if (v < 0) return 0;
    if (v > LX_TABLET_MAX) return LX_TABLET_MAX;
    return v;
}

void __wrap_input_event(struct input_dev *dev, unsigned int type,
                        unsigned int code, int value)
{
    if (type == EV_ABS) {
        if (code == ABS_X) { g_abs_x = clamp_abs(value); g_have_abs |= 1u; g_abs_dev = dev; }
        else if (code == ABS_Y) { g_abs_y = clamp_abs(value); g_have_abs |= 2u; g_abs_dev = dev; }
    } else if (type == EV_KEY) {
        unsigned int bit = 0;
        if (code == BTN_LEFT)        bit = 0x01u;
        else if (code == BTN_RIGHT)  bit = 0x02u;
        else if (code == BTN_MIDDLE) bit = 0x04u;
        if (bit) {
            unsigned int b = g_btn;
            if (value) b |= bit; else b &= ~bit;
            g_btn = b;
        }
    } else if (type == EV_SYN && code == SYN_REPORT) {
        // a complete report: publish one sample for the drain thread, but only
        // for the device that produced the ABS events (see the header).
        if (g_have_abs == 3u && dev && dev == g_abs_dev)
            __atomic_store_n(&g_pending, 1u, __ATOMIC_RELEASE);
    }
    __real_input_event(dev, type, code, value);
}

static int lx_usbtablet_thread(void *arg)
{
    (void)arg;
    for (;;) {
        if (!__atomic_load_n(&g_pending, __ATOMIC_ACQUIRE)) {
            lx_os_idle_ms(2);
            continue;
        }
        int x = g_abs_x, y = g_abs_y;
        unsigned int b = g_btn;
        __atomic_store_n(&g_pending, 0u, __ATOMIC_RELEASE);
        // a0=ax, a1=ay (0..32767), a2=button bits (the kernel scales to screen).
        long r = lx_broker_call(LX_KLD_OP_INPUT_ABS,
                                (unsigned long)x, (unsigned long)y,
                                (unsigned long)b, 0);
        if (r == 0) __atomic_add_fetch(&g_posted, 1, __ATOMIC_RELAXED);
        else        __atomic_add_fetch(&g_failed, 1, __ATOMIC_RELAXED);
    }
    return 0;
}

// started from the family's after-probe (tests/usbxhci_init.c). idempotent.
static int g_started;
void lx_usbtablet_bridge_start(void)
{
    if (g_started) return;
    g_started = 1;
    lx_task_spawn("kld-usbtablet", lx_usbtablet_thread, NULL);
    lx_log("[lx_usbtablet] pointer bridge: drain thread up\n");
}

unsigned int lx_usbtablet_posted(void) { return __atomic_load_n(&g_posted, __ATOMIC_ACQUIRE); }
unsigned int lx_usbtablet_failed(void) { return __atomic_load_n(&g_failed, __ATOMIC_ACQUIRE); }

// end
