// lx_emul: the container side of the usb HID keyboard bridge (kld_usb item 4).
//
// The unmodified usbhid driver decodes a boot-protocol KEYBOARD report in
// hid_irq_in() and hands it to hid_safe_input_report(). This file wraps that
// exact call (linker --wrap, so the driver source stays untouched): it still
// runs the real parser (the container's own input core sees the keys, exactly
// as on a machine), and additionally copies the raw 8-byte report into a small
// lock-free ring. A kthread drains the ring and posts each report to Kurono's
// broker (LX_KLD_OP_INPUT_KEY), where the kernel hands the same bytes to its
// native Keyboard::ProcessUSBReport - so the desktop's InputManager gets the
// key edge through the same path a native USB keyboard uses.
//
// WHY a ring + thread and not a direct broker call in the wrapper: the wrapper
// runs on the xhci irq thread, under the irq lock. lx_broker_call() performs a
// syscall into the broker and may block, which is not safe there; a lock-free
// SPSC ring keeps the irq path allocation- and block-free, and the drain thread
// does the blocking call in process context. This is the same shape lx_net.c
// and lx_audio.c use.

#include <linux/kernel.h>
#include <linux/hid.h>
#include <linux/string.h>

#include "lx_kshim.h"
#include "lx_broker.h"

// userspace-context OS glue (lx_os.c / lx_sched.c).
struct lx_task *lx_task_spawn(const char *name, int (*fn)(void *), void *arg);
void lx_os_idle_ms(int ms);

// the real symbol the linker redirects to __real_hid_safe_input_report.
int __real_hid_safe_input_report(struct hid_device *hid, enum hid_report_type type,
                                 u8 *data, size_t bufsize, u32 size, int interrupt);

#define LX_USBHID_RING 32
static u8 g_ring[LX_USBHID_RING][8];
static volatile unsigned int g_head, g_tail;
static volatile unsigned int g_posted, g_failed;

// is this a keyboard input report? the qemu usb-kbd (and a real boot keyboard)
// delivers the standard 8-byte report: [modifiers, reserved, key1..key6]. the
// usb-tablet is HID_TYPE_USBMOUSE and its report layout differs, so it is
// excluded here (pointers go through the existing KLD_OP_INPUT_POINTER path).
static int is_kbd_report(struct hid_device *hid, enum hid_report_type type, u32 size)
{
    if (!hid || type != HID_INPUT_REPORT) return 0;
    if (hid->type == HID_TYPE_USBMOUSE) return 0;
    return size == 8;
}

int __wrap_hid_safe_input_report(struct hid_device *hid, enum hid_report_type type,
                                 u8 *data, size_t bufsize, u32 size, int interrupt)
{
    // copy the raw report BEFORE the parser runs: hid-core may swap or rewrite
    // the buffer, and the ring must carry what the device actually sent. the
    // real parser still runs exactly once, so the container's own input core
    // sees what it would without the bridge.
    if (is_kbd_report(hid, type, size)) {
        unsigned int h = __atomic_load_n(&g_head, __ATOMIC_RELAXED);
        unsigned int t = __atomic_load_n(&g_tail, __ATOMIC_ACQUIRE);
        if ((unsigned int)(h - t) < LX_USBHID_RING) {
            u8 *slot = g_ring[h % LX_USBHID_RING];
            for (int i = 0; i < 8; i++) slot[i] = data[i];
            __atomic_store_n(&g_head, h + 1, __ATOMIC_RELEASE);
        }
    }
    return __real_hid_safe_input_report(hid, type, data, bufsize, size, interrupt);
}

static int lx_usbhid_thread(void *arg)
{
    (void)arg;
    unsigned int served = 0;
    for (;;) {
        unsigned int h = __atomic_load_n(&g_head, __ATOMIC_ACQUIRE);
        if (h == served) {
            // match the report cadence; a 1 ms sleep keeps a held key's
            // typematic reports from piling up without burning a cpu.
            lx_os_idle_ms(1);
            continue;
        }
        u8 *slot = g_ring[served % LX_USBHID_RING];
        // a0..a3 carry 2 report bytes each; the kernel rebuilds rep[0..7].
        unsigned long a0 = (unsigned long)slot[0] | ((unsigned long)slot[1] << 8);
        unsigned long a1 = (unsigned long)slot[2] | ((unsigned long)slot[3] << 8);
        unsigned long a2 = (unsigned long)slot[4] | ((unsigned long)slot[5] << 8);
        unsigned long a3 = (unsigned long)slot[6] | ((unsigned long)slot[7] << 8);
        long r = lx_broker_call(LX_KLD_OP_INPUT_KEY, a0, a1, a2, a3);
        if (r == 0) __atomic_add_fetch(&g_posted, 1, __ATOMIC_RELAXED);
        else        __atomic_add_fetch(&g_failed, 1, __ATOMIC_RELAXED);
        served++;
        __atomic_store_n(&g_tail, served, __ATOMIC_RELEASE);
    }
    return 0;
}

// started from the family's after-probe (tests/usbxhci_init.c). idempotent.
static int g_started;
void lx_usbhid_bridge_start(void)
{
    if (g_started) return;
    g_started = 1;
    lx_task_spawn("kld-usbhid", lx_usbhid_thread, NULL);
    lx_log("[lx_usbhid] keyboard bridge: drain thread up\n");
}

unsigned int lx_usbhid_posted(void) { return __atomic_load_n(&g_posted, __ATOMIC_ACQUIRE); }

// end of file.
