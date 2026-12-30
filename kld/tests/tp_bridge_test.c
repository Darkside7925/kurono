// host test of the real bridge source: multitouch events in, broker pointer
// calls out. stubs only the kernel pieces it touches.
// run: sh tests/tp_bridge_test.sh
#include <stdio.h>
#include "tp_bridge_stub.h"
#include "tp_bridge_body.c"   // the bridge without its kernel includes

static struct { int dx, dy, b, w; } got[512];
static int ngot, fails;

static long raw_ret = -1;          // what the kernel says to a raw report: -1 = cooked events
static struct tp_wire raw_last;
static int raw_n;

long lx_broker_call(int op, unsigned long a, unsigned long b, unsigned long c, unsigned long d)
{
    if (op == LX_KLD_OP_INPUT_TOUCH) {
        if (raw_ret >= 0) { memcpy(&raw_last, (const void *)a, sizeof(raw_last)); raw_n++; }
        return raw_ret;
    }
    if (ngot < 512) {
        got[ngot].dx = (int)(long)a; got[ngot].dy = (int)(long)b;
        got[ngot].b = (int)c; got[ngot].w = (int)(long)d;
        ngot++;
    }
    return 0;
}

static struct input_handle *h;
static void ev(int type, int code, int val) { tpb_handler.event(h, type, code, val); }
static void syn(void) { jiffies_now += 8; ev(EV_SYN, SYN_REPORT, 0); }
static void down(int slot, int x, int y)
{
    ev(EV_ABS, ABS_MT_SLOT, slot); ev(EV_ABS, ABS_MT_TRACKING_ID, slot + 1);
    ev(EV_ABS, ABS_MT_POSITION_X, x); ev(EV_ABS, ABS_MT_POSITION_Y, y);
}
static void move(int slot, int x, int y)
{
    ev(EV_ABS, ABS_MT_SLOT, slot);
    ev(EV_ABS, ABS_MT_POSITION_X, x); ev(EV_ABS, ABS_MT_POSITION_Y, y);
}
static void up(int slot) { ev(EV_ABS, ABS_MT_SLOT, slot); ev(EV_ABS, ABS_MT_TRACKING_ID, -1); }
static void check(const char *name, int ok)
{
    printf("[tp_bridge] %s %s\n", ok ? "PASS" : "FAIL", name);
    fails += !ok;
    ngot = 0;
    jiffies_now += 1000;
}
static int sum(int which)
{
    int i, s = 0;
    for (i = 0; i < ngot; i++) s += which == 0 ? got[i].dx : which == 1 ? got[i].dy : got[i].w;
    return s;
}
static int count_btn(int bits)
{
    int i, n = 0;
    for (i = 0; i < ngot; i++) n += !got[i].dx && !got[i].dy && got[i].b == bits;
    return n;
}

int main(void)
{
    static struct input_dev dev = { .name = "ELAN06FA Touchpad" };
    int i;

    // 32 units/mm, 110 x 70 mm, like a precision pad
    dev.propbit[0] = 1ul << INPUT_PROP_POINTER;
    set_abs(&dev, ABS_MT_SLOT, 0, 4, 0);
    set_abs(&dev, ABS_MT_POSITION_X, 0, 3520, 32);
    set_abs(&dev, ABS_MT_POSITION_Y, 0, 2240, 32);
    if (tpb_handler.connect(&tpb_handler, &dev, NULL)) return 2;
    h = last_handle;

    down(0, 1000, 1000); syn();
    for (i = 1; i <= 20; i++) { move(0, 1000 + i * 32, 1000); syn(); }
    up(0); syn();
    check("one finger moves right, no click", sum(0) > 100 && sum(1) == 0 && !count_btn(1) && !count_btn(0x101));

    down(0, 1000, 1000); syn(); up(0); syn();
    check("tap is a left press and release, marked as a tap", count_btn(0x101) == 1 && count_btn(0x100) == 1);

    down(0, 1000, 1000); down(1, 1400, 1000); syn(); up(0); up(1); syn();
    check("two finger tap is a right click", count_btn(0x102) == 1);

    down(0, 1000, 600); down(1, 1400, 600); syn();
    for (i = 1; i <= 20; i++) { move(0, 1000, 600 + i * 40); move(1, 1400, 600 + i * 40); syn(); }
    up(0); up(1); syn();
    // 800 of 32 per mm = 25 mm, 40 parts each: 1000, and one end mark. nothing may be lost
    check("two fingers scroll without moving, by the exact distance", sum(2) == -1000 && sum(0) == 0 && sum(1) == 0 && !count_btn(0x102) && count_btn(0x600) == 1);

    down(0, 1000, 600); down(1, 1400, 600); syn();
    move(0, 1000, 604); move(1, 1400, 604); syn();
    check("an eighth of a millimetre already scrolls", sum(2) == -5);

    for (i = 1; i <= 100; i++) { move(0, 1000, 604 + i); syn(); }
    for (i = 1; i <= 100; i++) { move(1, 1400, 604 + i); syn(); }
    up(0); up(1); syn();
    check("a slow, uneven crawl adds up", sum(2) <= -124 && sum(2) >= -126 && count_btn(0x600) == 1);

    down(0, 1000, 900); down(1, 1400, 900); syn();
    for (i = 1; i <= 20; i++) { move(0, 1000, 900 - i * 8); move(1, 1400, 900 - i * 8); syn(); }
    up(1); syn(); up(0); syn();
    check("up is up, one end mark when the first finger lifts", sum(2) == 200 && count_btn(0x600) == 1);

    down(0, 1000, 1000); ev(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PALM); syn();
    for (i = 1; i <= 10; i++) { move(0, 1000 + i * 32, 1000); syn(); }
    up(0); syn();
    check("a palm does nothing", ngot == 0);

    down(0, 1000, 1000); ev(EV_KEY, BTN_LEFT, 1); syn(); ev(EV_KEY, BTN_LEFT, 0); syn(); up(0); syn();
    check("physical click is a plain left button", count_btn(1) == 1 && !count_btn(0x101));

    // the kernel takes the raw reports: micrometres, a hello first, no cooked events
    tpb_handler.disconnect(h);
    raw_ret = 0;
    ngot = 0;
    if (tpb_handler.connect(&tpb_handler, &dev, NULL)) return 1;
    h = last_handle;
    down(0, 1000, 500); syn();
    check("raw report goes to the kernel", raw_n == 1 && ngot == 0 && raw_last.magic == TPW_MAGIC && (raw_last.flags & TPW_HELLO));
    move(0, 1100, 500); syn();
    check("sizes and positions in micrometres", raw_n == 2 && !(raw_last.flags & TPW_HELLO) && raw_last.pad_w_um > 100000 && raw_last.pad_h_um > 50000 && raw_last.c[0].active && raw_last.c[0].x > 30000 && raw_last.c[0].x < 40000);
    up(0); syn();
    check("a lifted finger is in the report", raw_n == 3 && !raw_last.c[0].active);
    printf("[tp_bridge] %d failures\n", fails);
    return fails != 0;
}
