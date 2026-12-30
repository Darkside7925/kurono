// tp_bridge: the touchpad's input device (hid-multitouch, or i2c-hid's generic
// one) to the desktop pointer. collects the multitouch slots, scales the pad to
// about 10 units per millimetre, runs tp_logic on every report and posts the
// result over the broker.

#include <linux/kernel.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/jiffies.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "lx_kshim.h"
#include "lx_broker.h"
#include "../../input/tp_logic.h"
#include "../../input/tp_wire.h"

#define TPB_SLOTS TP_MAX_CONTACTS
#define TPB_TAP_BIT 0x100   // the kernel drops these when tap to click is off
#define TPB_FINE_BIT 0x200  // wheel counts 1/120 of a notch, from fingers (kernel/kld_input.cpp)
#define TPB_END_BIT 0x400   // the fingers lifted, the scroll is over

// what was posted, by kind: moves, wheel notches, left presses, right presses
unsigned long lx_tp_stat[4];

struct tpb {
    struct input_handle handle;
    struct tp_state logic;
    struct tp_frame frame;
    int slot;
    int res_x, res_y;       // device units per millimetre
    int min_x, min_y;
    int rem_x, rem_y;       // sub pixel carry, 1/256
    int phys_left;
    int raw_x[TPB_SLOTS], raw_y[TPB_SLOTS], major[TPB_SLOTS];
    unsigned long posted;
    int max_x, max_y;
    int tool_palm[TPB_SLOTS], track[TPB_SLOTS];
    unsigned int scan_us;
    int legacy;             // the kernel refused the raw reports: work them out here
    int hello;
};

// raw frames the kernel took (tests read it)
unsigned long lx_tp_frames;
int lx_tp_tracks;          // the kernel asked the simulated pad to play its tracks

static void tpb_post(struct tpb *t, int dx, int dy, int buttons, int wheel)
{
    lx_broker_call(LX_KLD_OP_INPUT_POINTER, (unsigned long)(long)dx,
                   (unsigned long)(long)dy, (unsigned long)buttons,
                   (unsigned long)(long)wheel);
    if (dx || dy)
        lx_tp_stat[0]++;
    if (wheel)
        lx_tp_stat[1]++;
    if ((buttons & 3) == 1 && !dx && !dy && !wheel)
        lx_tp_stat[2]++;
    if ((buttons & 3) == 2 && !dx && !dy && !wheel)
        lx_tp_stat[3]++;
    if (!t->posted++)
        lx_log("[tp] first pointer event posted\n");
}

// pointer acceleration: slow fingers are precise, fast ones cross the screen
static void tpb_move(struct tpb *t, int dx, int dy, int buttons)
{
    int speed = max(abs(dx), abs(dy));
    int gain = 200 + min(speed, 40) * 14;   // 1/256 px per unit: 0.8 .. 3.0
    int x = dx * gain + t->rem_x, y = dy * gain + t->rem_y;

    t->rem_x = x % 256;
    t->rem_y = y % 256;
    x /= 256;
    y /= 256;
    while (x || y) {
        int cx = clamp(x, -127, 127), cy = clamp(y, -127, 127);

        tpb_post(t, cx, cy, buttons, 0);
        x -= cx;
        y -= cy;
    }
}

// the whole report to the kernel, in micrometres. 0 when it took it
static int tpb_raw(struct tpb *t)
{
    struct tp_wire w;
    int i;

    memset(&w, 0, sizeof(w));
    w.magic = TPW_MAGIC;
    w.flags = t->hello ? 0 : TPW_HELLO;
    w.pad_w_um = (int)((long long)(t->max_x - t->min_x) * 1000 / t->res_x);
    w.pad_h_um = (int)((long long)(t->max_y - t->min_y) * 1000 / t->res_y);
    w.buttons = t->phys_left;
    w.scan_us = t->scan_us;
    for (i = 0; i < TPW_MAX && i < TPB_SLOTS; i++) {
        struct tp_wire_contact *c = &w.c[i];

        if (!t->frame.c[i].active)
            continue;
        c->active = 1;
        c->palm = t->frame.c[i].palm;
        c->x = (int)((long long)(t->raw_x[i] - t->min_x) * 1000 / t->res_x);
        c->y = (int)((long long)(t->raw_y[i] - t->min_y) * 1000 / t->res_y);
        c->major = (int)((long long)t->major[i] * 1000 / t->res_x);
    }
    {
        const long r = lx_broker_call(LX_KLD_OP_INPUT_TOUCH, (unsigned long)&w, 0, 0, 0);

        if (r < 0)
            return -1;
        if (r == 1)
            lx_tp_tracks = 1;
    }
    t->hello = 1;
    lx_tp_frames++;
    if (!t->posted++)
        lx_log("[tp] first report to the kernel\n");
    return 0;
}

static void tpb_report(struct tpb *t)
{
    struct tp_event ev[24];
    int n, i;

    if (!t->legacy) {
        if (!tpb_raw(t))
            return;
        t->legacy = 1;
        lx_log("[tp] the kernel wants cooked pointer events\n");
    }

    for (i = 0; i < TPB_SLOTS; i++) {
        struct tp_contact *c = &t->frame.c[i];

        if (!c->active)
            continue;
        c->x = (t->raw_x[i] - t->min_x) * 10 / t->res_x;
        c->y = (t->raw_y[i] - t->min_y) * 10 / t->res_y;
        // 3 mm are one notch, so 40 of its 120 parts are a millimetre.
        c->fy = (t->raw_y[i] - t->min_y) * 40 / t->res_y;
        c->size = t->major[i] * 10 / t->res_x;
    }
    t->frame.buttons = t->phys_left;
    t->frame.now_ms = jiffies_to_msecs(jiffies);
    n = tp_logic_frame(&t->logic, &t->frame, ev, ARRAY_SIZE(ev));
    for (i = 0; i < n; i++) {
        if (ev[i].type == TP_EV_MOVE)
            tpb_move(t, ev[i].dx, ev[i].dy, ev[i].buttons);
        else if (ev[i].type == TP_EV_SCROLL)
            tpb_post(t, 0, 0, ev[i].buttons | TPB_FINE_BIT, ev[i].wheel);
        else if (ev[i].type == TP_EV_SCROLL_END)
            tpb_post(t, 0, 0, ev[i].buttons | TPB_FINE_BIT | TPB_END_BIT, 0);
        else
            tpb_post(t, 0, 0, ev[i].buttons | (ev[i].tap ? TPB_TAP_BIT : 0), 0);
    }
}

static void tpb_event(struct input_handle *handle, unsigned int type,
                      unsigned int code, int value)
{
    struct tpb *t = container_of(handle, struct tpb, handle);
    int s = t->slot;

    if (type == EV_ABS && code == ABS_MT_SLOT) {
        t->slot = value;
        return;
    }
    if (type == EV_SYN && code == SYN_REPORT) {
        tpb_report(t);
        return;
    }
    if (type == EV_KEY && code == BTN_LEFT) {
        t->phys_left = value ? 1 : 0;
        return;
    }
    if (type == EV_MSC && code == MSC_TIMESTAMP) {
        t->scan_us = value;
        return;
    }
    if (type != EV_ABS || s < 0 || s >= TPB_SLOTS)
        return;
    switch (code) {
    case ABS_MT_TRACKING_ID:
        t->frame.c[s].active = value >= 0;
        if (value < 0)
            t->frame.c[s].palm = 0;
        break;
    case ABS_MT_POSITION_X:
        t->raw_x[s] = value;
        break;
    case ABS_MT_POSITION_Y:
        t->raw_y[s] = value;
        break;
    case ABS_MT_TOUCH_MAJOR:
        t->major[s] = value;
        break;
    case ABS_MT_TOOL_TYPE:
        t->frame.c[s].palm = value == MT_TOOL_PALM;
        break;
    }
}

static int tpb_connect(struct input_handler *handler, struct input_dev *dev,
                       const struct input_device_id *id)
{
    static const struct tp_config cfg = {
        .tap_slop = 14,       // 1.4 mm
        .tap_ms = 180,
        .scroll_step = 30,    // one wheel notch per 3 mm
        .palm_size = 200,     // a 2 cm contact is not a fingertip
        .max_contacts = 3,
        .fine = 1,
    };
    struct tpb *t;
    int rx, ry, err;

    (void)id;
    // a touchpad is a pointer with multitouch slots, not a direct screen
    if (!test_bit(INPUT_PROP_POINTER, dev->propbit) ||
        !test_bit(ABS_MT_POSITION_X, dev->absbit) ||
        !test_bit(ABS_MT_SLOT, dev->absbit))
        return -ENODEV;
    t = kzalloc(sizeof(*t), GFP_KERNEL);
    if (!t)
        return -ENOMEM;
    rx = input_abs_get_res(dev, ABS_MT_POSITION_X);
    ry = input_abs_get_res(dev, ABS_MT_POSITION_Y);
    t->min_x = input_abs_get_min(dev, ABS_MT_POSITION_X);
    t->min_y = input_abs_get_min(dev, ABS_MT_POSITION_Y);
    // no resolution in the descriptor: assume an 11 cm wide pad
    if (rx <= 0)
        rx = max((input_abs_get_max(dev, ABS_MT_POSITION_X) - t->min_x) / 110, 1);
    if (ry <= 0)
        ry = rx;
    t->res_x = rx;
    t->res_y = ry;
    t->max_x = input_abs_get_max(dev, ABS_MT_POSITION_X);
    t->max_y = input_abs_get_max(dev, ABS_MT_POSITION_Y);
    tp_logic_init(&t->logic, &cfg);
    t->handle.dev = dev;
    t->handle.handler = handler;
    t->handle.name = "tp_bridge";
    err = input_register_handle(&t->handle);
    if (!err) {
        err = input_open_device(&t->handle);
        if (err)
            input_unregister_handle(&t->handle);
    }
    if (err) {
        kfree(t);
        return err;
    }
    lx_log("[tp] touchpad attached: ");
    lx_log(dev->name ? dev->name : "?");
    lx_log("\n");
    return 0;
}

static void tpb_disconnect(struct input_handle *handle)
{
    struct tpb *t = container_of(handle, struct tpb, handle);

    input_close_device(handle);
    input_unregister_handle(handle);
    kfree(t);
}

static const struct input_device_id tpb_ids[] = {
    { .flags = INPUT_DEVICE_ID_MATCH_EVBIT, .evbit = { BIT_MASK(EV_ABS) } },
    { }
};

static struct input_handler tpb_handler = {
    .event = tpb_event,
    .connect = tpb_connect,
    .disconnect = tpb_disconnect,
    .name = "tp_bridge",
    .id_table = tpb_ids,
};

int lx_tp_bridge_start(void)
{
    return input_register_handler(&tpb_handler);
}

// end of file.
