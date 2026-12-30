// kernel stubs for tp_bridge_test.c
#pragma once
#include <stdlib.h>
#include <string.h>
#include <linux/input-event-codes.h>

#define INPUT_MT_STUB 1
#define MT_TOOL_PALM 2
#define INPUT_DEVICE_ID_MATCH_EVBIT 0x10
#define BIT_MASK(n) (1ul << ((n) % 64))
#define GFP_KERNEL 0
#define ENODEV 19
#define ENOMEM 12
#define ARRAY_SIZE(a) (int)(sizeof(a) / sizeof((a)[0]))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define clamp(v, lo, hi) min(max(v, lo), hi)
#define container_of(p, t, m) ((t *)((char *)(p) - __builtin_offsetof(t, m)))
#define LX_KLD_OP_INPUT_POINTER 1
#define LX_KLD_OP_INPUT_TOUCH 2
#define lx_log(s) ((void)0)
long lx_broker_call(int op, unsigned long a, unsigned long b, unsigned long c, unsigned long d);

static unsigned long jiffies_now = 1000;
#define jiffies jiffies_now
#define jiffies_to_msecs(j) (j)
static inline void *kzalloc(unsigned long n, int f) { (void)f; return calloc(1, n); }
static inline void kfree(void *p) { free(p); }

struct input_dev { const char *name; unsigned long propbit[2], absbit[2]; int amin[64], amax[64], ares[64]; };
struct input_handler;
struct input_handle { struct input_dev *dev; struct input_handler *handler; const char *name; };
struct input_device_id { unsigned long flags; unsigned long evbit[1]; };
struct input_handler {
    void (*event)(struct input_handle *, unsigned int, unsigned int, int);
    int (*connect)(struct input_handler *, struct input_dev *, const struct input_device_id *);
    void (*disconnect)(struct input_handle *);
    const char *name;
    const struct input_device_id *id_table;
};
static inline int test_bit(int n, const unsigned long *b) { return (b[n / 64] >> (n % 64)) & 1; }
static inline void set_abs(struct input_dev *d, int c, int mn, int mx, int res)
{
    d->absbit[c / 64] |= 1ul << (c % 64);
    d->amin[c] = mn; d->amax[c] = mx; d->ares[c] = res;
}
#define input_abs_get_res(d, c) ((d)->ares[c])
#define input_abs_get_min(d, c) ((d)->amin[c])
#define input_abs_get_max(d, c) ((d)->amax[c])
static struct input_handle *last_handle;
static inline int input_register_handle(struct input_handle *h) { last_handle = h; return 0; }
static inline int input_open_device(struct input_handle *h) { (void)h; return 0; }
static inline void input_close_device(struct input_handle *h) { (void)h; }
static inline void input_unregister_handle(struct input_handle *h) { (void)h; }
static inline int input_register_handler(struct input_handler *h) { (void)h; return 0; }
