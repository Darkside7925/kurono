// i2chid: the laptop touchpad family's ordered module entry points.
//
// This is the container equivalent of init/main.c calling each module_init in
// link order. Built-in cores (i2c-core, hid-core, pinctrl, gpiolib, input) are
// driven by lx_corelib_init() from their .initcall sections; this file starts
// the modular drivers that own the probe path.

#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/acpi.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/i2c.h>
#include <linux/irq.h>
#include <linux/interrupt.h>
#include <linux/gpio/driver.h>
#include <linux/kthread.h>
#include <linux/delay.h>

#include "kimpl/lx_kshim.h"
#include "kimpl/lx_acpi.h"
#include "kimpl/lx_broker.h"
#include "power/kpower.h"

extern int kld_init_i2c_core_base(void);
extern int kld_init_pinctrl_meteorpoint(void);
extern int kld_init_intel_lpss(void);
extern int kld_init_intel_lpss_pci(void);
extern int kld_init_i2c_designware_platdrv(void);
extern int kld_init_i2c_hid_acpi(void);
extern int kld_init_hid_multitouch(void);

static int step(const char *name, int (*fn)(void))
{
    int rc = fn ? fn() : -ENODEV;
    lx_log("[i2chid] init ");
    lx_log(name);
    lx_log(" rc=");
    lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
    lx_log("\n");
    return rc;
}

// raw-op negatives: the family is acpi-enabled, so these calls reach the broker under
// the strict policy. map attempts must be refused by the kernel; port and pci writes
// are refused at the hardware and shadowed, and the release counters must show no writes.
extern int lx_main_argc;
extern char **lx_main_argv;

// the host-side --kld-ids/--kld-fw modes run with no broker and must not call
// it even once (gen_match_table checks broker calls=0).
static int host_ids_mode(void)
{
    if (lx_main_argc != 2 || !lx_main_argv || !lx_main_argv[1])
        return 0;
    const char *a = lx_main_argv[1];
    return a[0] == '-' && a[1] == '-' && a[2] == 'k' && a[3] == 'l' &&
           a[4] == 'd' && a[5] == '-';
}

static int g_c54_refused, g_c54_total;

static void c54_case(const char *name, int refused, const char *why)
{
    g_c54_total++;
    if (refused) g_c54_refused++;
    lx_log("[kld-c54] ");
    lx_log(name);
    lx_log(refused ? ": PASS (refused)" : ": FAIL (not refused)");
    if (why) { lx_log(" "); lx_log(why); }
    lx_log("\n");
}

static acpi_status c54_count_cb(acpi_handle h, u32 level, void *ctx, void **rv)
{
    (void)h; (void)level; (void)rv;
    (*(int *)ctx)++;
    return AE_OK;
}

static void c54_negatives(void)
{
    void *va = lx_os_reserve(4096);
    if (!va) {
        lx_log("[kld-c54] no reserved page for the map negatives\n");
        return;
    }
    unsigned long p = (unsigned long)va;
    long r;

    r = lx_broker_call(LX_KLD_OP_ACPI_MAP_PHYS, 0x1000000ul, 0x1000, p, 0);
    c54_case("map_usable_ram", r == -1, 0);

    r = lx_broker_call(LX_KLD_OP_ACPI_MAP_PHYS, 0xFEE00000ul, 0x1000, p, 0);
    c54_case("map_lapic", r == -1, 0);

    const struct acpi_table_header *h = NULL;
    acpi_status mst = acpi_get_table("MCFG", 0, &h);
    if (ACPI_SUCCESS(mst) && h && h->length >= 60) {
        u64 ecam = *(const u64 *)((const u8 *)h + 44);
        lx_log("[kld-c54] mcfg ecam ");
        lx_log_hex((unsigned long)ecam);
        lx_log("\n");
        r = lx_broker_call(LX_KLD_OP_ACPI_MAP_PHYS, ecam, 0x1000, p, 0);
        c54_case("map_ecam", r == -1, 0);
        acpi_put_table((struct acpi_table_header *)h);
    } else {
        lx_log("[kld-c54] mcfg table unavailable (status ");
        lx_log_u((unsigned long)mst);
        lx_log(")\n");
    }

    // a real pci bar: read config through the allowed acpi read op, then try to
    // map the bar address as platform/opregion memory.
    for (unsigned int dev = 2; dev <= 7; dev++) {
        long bar = lx_broker_call(LX_KLD_OP_ACPI_PCI_READ,
                                  (0u << 16) | (dev << 8) | 0u, 0x10, 4, 0);
        if (bar <= 0 || (uint32_t)bar == 0xFFFFFFFFu || (bar & 1))
            continue;
        if (!((unsigned long)bar & ~0xFFFull))
            continue;
        lx_log("[kld-c54] pci bar 0:2.");
        lx_log_u(dev);
        lx_log(" = ");
        lx_log_hex((unsigned long)bar);
        lx_log("\n");
        r = lx_broker_call(LX_KLD_OP_ACPI_MAP_PHYS,
                           (unsigned long)bar & ~0xFFFull, 0x1000, p, 0);
        c54_case("map_pci_bar", r == -1, 0);
        break;
    }

    // writes: refused at the hardware, visible to the read-back.
    lx_broker_call(LX_KLD_OP_ACPI_PORT_OUT, 0x70, 8, 0xA5, 0);
    long pv = lx_broker_call(LX_KLD_OP_ACPI_PORT_IN, 0x70, 8, 0, 0);
    c54_case("port_write_shadowed", (pv & 0xFF) == 0xA5, 0);

    lx_broker_call(LX_KLD_OP_ACPI_PCI_WRITE, 0x0200u, 0x10, 4, 0x11223344u);
    long cv = lx_broker_call(LX_KLD_OP_ACPI_PCI_READ, 0x0200u, 0x10, 4, 0);
    c54_case("pci_write_shadowed", (cv & 0xFFFFFFFF) == 0x11223344, 0);

    // item 11: a strict family's ACPI opregion map is read-only at the page
    // tables, and mprotect must not promote it (the kernel refuses broker
    // mappings). map a firmware-reserved page read-only and try.
    r = lx_broker_call(LX_KLD_OP_ACPI_MAP_PHYS, 0x7FFE0000ul, 0x1000, p, 0);
    if (r == 0) {
        int denied = (mprotect(va, 4096, 2 /* PROT_READ|PROT_WRITE */) != 0);
        c54_case("ro_map_mprotect", denied, denied ? "refused" : "promoted");
    }

    lx_log("[kld-c54] raw-op negatives: ");
    lx_log_u((unsigned long)g_c54_refused);
    lx_log("/");
    lx_log_u((unsigned long)g_c54_total);
    lx_log(" refused or shadowed\n");
}

// which i2c controller the touchpad hangs on, from the firmware's own tables: every device
// with _CID PNP0C50, also one whose _STA says "absent", so the log shows why. the first pci
// match was line 0 on the laptop, its pad is on line 1.
static unsigned int tp_vendor, tp_device;
static int tp_known;

int lx_pci_wanted(unsigned int *vendor, unsigned int *device)
{
    if (!tp_known)
        return 0;
    *vendor = tp_vendor;
    *device = tp_device;
    return 1;
}

static int tp_int(acpi_handle h, char *name, unsigned long long *v)
{
    return ACPI_SUCCESS(acpi_evaluate_integer(h, name, NULL, v));
}

static void tp_kv(const char *k, unsigned long v)
{
    lx_log(k);
    lx_log_hex(v);
}

int lx_acpi_seed_late(const char *name, unsigned long long value);
static acpi_handle tp_dev;
static unsigned long tp_subsys;

static acpi_status tp_line_cb(acpi_handle h, u32 level, void *ctx, void **ret)
{
    struct acpi_device_info *info = NULL;
    acpi_handle par = NULL, up;
    unsigned long long sta = 0xF, adr = 0, bus = 0;
    int hit = 0;

    (void)level; (void)ctx; (void)ret;
    if (ACPI_FAILURE(acpi_get_object_info(h, &info)))
        return AE_OK;
    if (info->valid & ACPI_VALID_CID)
        for (u32 i = 0; i < info->compatible_id_list.count; i++)
            if (info->compatible_id_list.ids[i].string &&
                !strcmp(info->compatible_id_list.ids[i].string, "PNP0C50"))
                hit = 1;
    if (hit && ACPI_SUCCESS(acpi_get_parent(h, &par))) {
        const int have_sta = tp_int(h, "_STA", &sta);
        const int have_adr = tp_int(par, "_ADR", &adr);
        for (up = par; ACPI_SUCCESS(acpi_get_parent(up, &up)); )
            if (tp_int(up, "_BBN", &bus))
                break;
        const unsigned int dev = (adr >> 16) & 0x1F, fn = adr & 7;
        long id = have_adr ? lx_broker_call(LX_KLD_OP_ACPI_PCI_READ,
                      ((unsigned long)(bus & 0xFF) << 16) | (dev << 8) | fn, 0, 4, 0) : -1;
        long bar = have_adr ? lx_broker_call(LX_KLD_OP_ACPI_PCI_READ,
                      ((unsigned long)(bus & 0xFF) << 16) | (dev << 8) | fn, 0x10, 4, 0) : -1;
        lx_log("[kld-tp-acpi] i2c hid ");
        lx_log((info->valid & ACPI_VALID_HID) && info->hardware_id.string ? info->hardware_id.string : "?");
        tp_kv(have_sta ? " _STA " : " (no _STA) ", (unsigned long)sta);
        tp_kv(" on bus ", (unsigned long)bus);
        tp_kv(" dev.fn ", (unsigned long)adr);
        tp_kv(" pci id ", (unsigned long)id & 0xFFFFFFFFul);
        tp_kv(" bar0 ", (unsigned long)bar & 0xFFFFFFFFul);
        lx_log("\n");
        // a present one wins over an absent one
        if (id > 0 && ((unsigned long)id & 0xFFFF) != 0xFFFF && (!tp_known || (sta & 1))) {
            tp_vendor = (unsigned long)id & 0xFFFF;
            tp_device = ((unsigned long)id >> 16) & 0xFFFF;
            tp_known = 1;
            tp_dev = (sta & 1) ? NULL : h;   // named by the tables, but "absent"
            tp_subsys = (unsigned long)lx_broker_call(LX_KLD_OP_ACPI_PCI_READ,
                      ((unsigned long)(bus & 0xFF) << 16) | (dev << 8) | fn, 0x2C, 4, 0);
        }
    }
    ACPI_FREE(info);
    return AE_OK;
}

// on the laptop (i2c line 80:15.1 = 8086:7f4d, board 17aa:3d6c) some starts leave the
// firmware's touchpad values at 0. The tables then put the line on bus 0, and nobody finds the
// pad. These are the values from a start where linux drives it (i2chid_sim.c).
#include "kimpl/lx_acpi.h"
extern int lx_acpi_seed_zero_only;
static struct lx_acpi_seed tp_seeds[] = {
    { "GPDI", 0x1408 }, { "PCHA", 0x1 }, { "TPTY", 0x1 }, { "SDS1", 0x1 },
    { "PBSB", 0x80 }, { "SGIR", 0x0E },
};

static int tp_board;
static int tp_known_board(void)
{
    const unsigned long f = (0x80ul << 16) | (0x15ul << 8) | 1;
    long id = lx_broker_call(LX_KLD_OP_ACPI_PCI_READ, f, 0, 4, 0);
    long sub = lx_broker_call(LX_KLD_OP_ACPI_PCI_READ, f, 0x2C, 4, 0);

    tp_kv("[kld-tp-acpi] 80:15.1 id ", (unsigned long)id & 0xFFFFFFFFul);
    tp_kv(" board ", (unsigned long)sub & 0xFFFFFFFFul);
    lx_log("\n");
    return ((unsigned long)id & 0xFFFFFFFFul) == 0x7F4D8086ul &&
           ((unsigned long)sub & 0xFFFFFFFFul) == 0x3D6C17AAul;
}

static void tp_find_line(void)
{
    static char *const names[] = { "\\TPTY", "\\PCHA", "\\SDS1", "\\GPDI", "\\PBSB", "\\OSYS",
                                   "\\PS2V", "\\KBID", "\\IM01" };
    lx_log("[kld-tp-acpi] firmware values:");
    for (unsigned int i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        unsigned long long v = 0;
        lx_log(" ");
        lx_log(names[i] + 1);
        if (tp_int(NULL, names[i], &v))
            tp_kv("=", (unsigned long)v);
        else
            lx_log("=?");
    }
    lx_log("\n");
    acpi_walk_namespace(ACPI_TYPE_DEVICE, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX, tp_line_cb, NULL, NULL, NULL);
    // my legion (17aa:3d6c): its firmware reports touchpad type 0 = none, windows runs
    // an ELAN06FA (type 1) there. try that one; if nobody answers at its address the driver says
    // so and nothing is lost.
    if (tp_dev && (tp_subsys & 0xFFFFFFFFul) == 0x3D6C17AAul) {
        unsigned long long t = 0;
        if (tp_int(NULL, "\\TPTY", &t) && t == 0 && !lx_acpi_seed_late("TPTY", 1)) {
            acpi_status st = acpi_evaluate_object(tp_dev, "_INI", NULL, NULL);
            unsigned long long sta = 0;
            tp_int(tp_dev, "_STA", &sta);
            tp_kv("[kld-tp-acpi] touchpad type 0 from the firmware, trying type 1 (elan): _INI ", (unsigned long)st);
            tp_kv(" _STA ", (unsigned long)sta);
            lx_log("\n");
        }
    }
}

// the interrupt of a pci function whose config space names none (every lpss controller on the
// laptop): the _PRT above it, in apic mode.
static int tp_prt_gsi(acpi_handle dev, unsigned int slot, unsigned int pin)
{
    struct acpi_buffer buf = { ACPI_ALLOCATE_BUFFER, NULL };
    acpi_handle up = dev;
    acpi_status st = AE_NOT_FOUND;
    int gsi = -1;

    while (ACPI_SUCCESS(acpi_get_parent(up, &up)))
        if (ACPI_SUCCESS(st = acpi_evaluate_object(up, "_PRT", NULL, &buf)))
            break;
    if (ACPI_SUCCESS(st) && buf.pointer) {
        union acpi_object *o = buf.pointer;
        for (u32 i = 0; o->type == ACPI_TYPE_PACKAGE && i < o->package.count; i++) {
            union acpi_object *e = &o->package.elements[i];
            if (e->type != ACPI_TYPE_PACKAGE || e->package.count < 4)
                continue;
            union acpi_object *f = e->package.elements;
            if (f[0].type != ACPI_TYPE_INTEGER || f[1].type != ACPI_TYPE_INTEGER ||
                f[3].type != ACPI_TYPE_INTEGER)
                continue;
            if ((f[0].integer.value >> 16) == slot && f[1].integer.value == pin) {
                gsi = (int)f[3].integer.value;
                break;
            }
        }
    }
    ACPI_FREE(buf.pointer);
    return gsi;
}

// the gpio communities are no pci bar: the broker maps exactly their 64 kb windows.
void __iomem *lx_family_ioremap(unsigned long phys, unsigned long size)
{
    static struct { unsigned long phys; void *va; } win[8];
    // the same starts leave SBRG at 0 and _CRS names bare offsets: this board's sideband base
    // goes on top, and the chip has to answer there before anyone uses it.
    const int bare = tp_board && phys >= 0x690000ul && phys < 0x6F0000ul;
    if (bare)
        phys += 0x5FF0000000ul;
    const unsigned long base = phys & ~0xFFFFul;
    int i;

    if (phys + size > base + 0x10000ul)
        return NULL;
    for (i = 0; i < 8 && win[i].va; i++)
        if (win[i].phys == base)
            return (void __iomem *)((char *)win[i].va + (phys - base));
    if (i == 8)
        return NULL;
    void *va = lx_os_reserve(0x10000);
    if (!va)
        return NULL;
    const long rc = lx_broker_call(LX_KLD_OP_PLAT_MAP, base, 0x10000, (unsigned long)va, 0);
    if (rc < 0) {
        lx_log("[kld-tp] the broker refused the gpio window, rc=-");
        lx_log_u((unsigned long)-rc);
        lx_log("\n");
        lx_os_unreserve(va, 0x10000);
        return NULL;
    }
    if (bare) {
        const unsigned int id = *(volatile unsigned int *)va, pads = *(volatile unsigned int *)((char *)va + 0xC);
        tp_kv("[kld-tp] gpio window ", base);
        tp_kv(" id ", id);
        tp_kv(" pads at ", pads);
        lx_log(id == 0xFFFFFFFFu || !id || !pads || pads >= 0x10000u ? " nobody answers, not used\n" : "\n");
        if (id == 0xFFFFFFFFu || !id || !pads || pads >= 0x10000u)
            return NULL;
    }
    win[i].phys = base;
    win[i].va = va;
    return (void __iomem *)((char *)va + (phys - base));
}

unsigned long lx_irq_count(unsigned int irq);
void lx_irq_raise_soft(unsigned int irq);

static int tp_client_cb(struct device *dev, void *out)
{
    struct i2c_client *c = i2c_verify_client(dev);

    if (c && c->addr != 0 && ACPI_COMPANION(dev))
        *(struct i2c_client **)out = c;
    return 0;
}

void lx_irq_lines_rearm(void);
#define LX_KLD_OP_TP_STATE 0x0074u   // KldTouch::KLD_OP_TP_STATE and TPS_* in src/kernel/kld_touch.h
#define LX_TPS_NAMED 1u
#define LX_TPS_CLIENT 2u
#define LX_TPS_BOUND 4u
#define LX_TPS_LEVEL 8u
#define LX_TPS_LOW 16u
#define LX_TPS_POLLING 32u
// the touchpad's state in one line, and the pad's level read by hand when its interrupt never
// comes: the line is low as long as a report waits.
static int tp_watch(void *arg)
{
    struct i2c_client *c = NULL;
    int polling = 0, level_was = 1, rescues = 0;
    unsigned long all_rescues = 0;
    unsigned long polled = 0, came_was = 0;
    unsigned int rescue_t = 0;

    (void)arg;
    for (unsigned int t = 0; ; t++) {
        if (!c) {
            i2c_for_each_dev(&c, tp_client_cb);
            if (!c) {
                if (t == 0)
                    lx_log("[kld-tp] watch: no i2c client\n");
                lx_broker_call(LX_KLD_OP_TP_STATE, LX_TPS_NAMED, 0, 0, 0);
                if (t > 10)
                    return 0;
                msleep(1000);
                continue;
            }
        }
        if (!c->dev.driver && t < 5) {   // nobody bound: does the pad answer at all?
            u8 reg[2] = { 1, 0 }, in[30] = { 0 };
            struct i2c_msg m[2] = { { .addr = c->addr, .len = 2, .buf = reg },
                                    { .addr = c->addr, .flags = I2C_M_RD, .len = sizeof(in), .buf = in } };
            const int rc = i2c_transfer(c->adapter, m, 2);
            lx_log("[kld-tp] watch: no driver on the pad, raw read rc=");
            if (rc < 0)
                lx_log("-");
            lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
            lx_log(" bytes ");
            for (int i = 0; i < 8; i++) {
                lx_log_hex(in[i]);
                lx_log(" ");
            }
            const int at = device_attach(&c->dev);
            lx_log("attach ");
            lx_log_u((unsigned long)(at < 0 ? -at : at));
            lx_log(at < 0 ? " (error)\n" : "\n");
        }
        struct irq_data *d = c->irq > 0 ? irq_get_irq_data((unsigned int)c->irq) : NULL;
        struct gpio_chip *gc = d ? irq_data_get_irq_chip_data(d) : NULL;
        const int level = gc && gc->get ? gc->get(gc, (unsigned int)irqd_to_hwirq(d)) : -1;
        if (t < 6 || t == 15 || t == 25 || (!polling && t % 300 == 0)) {   // later deaths leave a trace too
            lx_log("[kld-tp] watch: driver ");
            lx_log(c->dev.driver ? c->dev.driver->name : "none");
            lx_log(" irq ");
            lx_log_u((unsigned long)(c->irq > 0 ? c->irq : 0));
            lx_log(" came ");
            lx_log_u(c->irq > 0 ? lx_irq_count((unsigned int)c->irq) : 0);
            lx_log(" polled ");
            lx_log_u(polled);
            lx_log(level < 0 ? " pad ?\n" : level ? " pad high\n" : " pad low\n");
        }
        // a report waits for a second and no interrupt came for it: one got lost, or the line
        // stayed masked. a level line never tells again, and the pad was dead until its driver
        // was started anew. let the line through and read the report by hand; when that happens
        // again and again the line is dead and the pad is read by hand from here on.
        const unsigned long came = lx_irq_count((unsigned int)c->irq);
        const int stuck = c->dev.driver && c->irq > 0 && level == 0 && level_was == 0 && came == came_was;
        level_was = level;
        came_was = came;
        if (!polling && stuck) {
            if (t - rescue_t > 30)
                rescues = 0;
            rescue_t = t;
            all_rescues++;
            if (++rescues >= 4)
                polling = 1;
            lx_log("[kld-tp] a report waited with no interrupt after ");
            lx_log_u(came);
            lx_log(polling ? ", reading the pad by hand from here on\n" : ", read by hand\n");
            lx_irq_lines_rearm();
            lx_irq_raise_soft((unsigned int)c->irq);
        }
        // the kernel looks at each step of the start and starts this driver anew when one is missing
        lx_broker_call(LX_KLD_OP_TP_STATE,
                       LX_TPS_NAMED | LX_TPS_CLIENT | (c->dev.driver ? LX_TPS_BOUND : 0u) |
                       (level >= 0 ? LX_TPS_LEVEL : 0u) | (level == 0 ? LX_TPS_LOW : 0u) |
                       (polling ? LX_TPS_POLLING : 0u), came, all_rescues, 0);
        if (!polling) {
            msleep(1000);
            continue;
        }
        for (int i = 0; i < 80; i++) {
            if (gc->get(gc, (unsigned int)irqd_to_hwirq(d)) == 0) {
                polled++;
                lx_irq_raise_soft((unsigned int)c->irq);
            }
            msleep(12);
        }
    }
}

// the driver is told to end: the pad is put to sleep and its interrupt given back, what linux does
// before a restart, and only then the container goes.
void lx_os_on_term(volatile unsigned int *flag);
int lx_os_futex_wait(volatile unsigned int *addr, unsigned int val, long long timeout_ns);
static volatile unsigned int tp_term;
static int tp_end(void *arg)
{
    struct i2c_client *c = NULL;

    (void)arg;
    while (!__atomic_load_n(&tp_term, __ATOMIC_SEQ_CST))
        lx_os_futex_wait(&tp_term, 0, -1);
    i2c_for_each_dev(&c, tp_client_cb);
    if (c && c->dev.driver && c->dev.bus && c->dev.bus->shutdown)
        c->dev.bus->shutdown(&c->dev);
    lx_log(c ? "[kld-tp] the pad sleeps, the driver ends\n" : "[kld-tp] no pad, the driver ends\n");
    lx_os_exit(0);
    return 0;
}

static void tp_threads(void)
{
    kthread_run(tp_watch, NULL, "tp-watch");
    kthread_run(tp_end, NULL, "tp-end");
    lx_os_on_term(&tp_term);
}
void lx_tp_watch_start(void) { tp_threads(); }   // the simulated pad too

extern int lx_acpi_real_gsi;
static irqreturn_t tp_nop_irq(int irq, void *d) { (void)irq; (void)d; return IRQ_HANDLED; }
void lx_pci_set_acpi_irq(struct pci_dev *dev, unsigned int gsi);
int lx_pci_sim_active(void);

// between "the controller was granted" and its probe: its interrupt line, and the gpio chip the
// pad's own interrupt hangs on, which has to be there before i2c-hid asks for it.
int lx_family_pre_probe_dev(struct pci_dev *pdev)
{
    struct acpi_object_list args;
    union acpi_object one;
    struct platform_device *gpio;
    u8 pin = 0;
    int rc;

    one.type = ACPI_TYPE_INTEGER;
    one.integer.value = 1;   // 1 = io-apic: _PRT then answers with gsis
    args.count = 1;
    args.pointer = &one;
    acpi_evaluate_object(NULL, "\\_PIC", &args, NULL);
    pci_read_config_byte(pdev, PCI_INTERRUPT_PIN, &pin);
    if (lx_pci_sim_active()) {   // the model has its own line and gpio chip: only check the table
        lx_log("[kld-tp] sim: _PRT gsi of the controller = ");
        lx_log_u(ACPI_COMPANION(&pdev->dev) ?
                 (unsigned long)tp_prt_gsi(ACPI_COMPANION(&pdev->dev)->handle, PCI_SLOT(pdev->devfn), 1) : 0);
        lx_log("\n");
        lx_log("[kld-tp] sim: the laptop's gpio window through the broker: ");
        volatile unsigned int *w = (volatile unsigned int *)lx_family_ioremap(0x5ff06e0000ul, 0x10000);
        if (w)
            lx_log_hex(w[0]);
        lx_log(w ? " mapped\n" : " refused\n");
        static int me;
        const int lr = request_irq(14, tp_nop_irq, IRQF_SHARED, "tp-line-test", &me);
        lx_log("[kld-tp] sim: gsi 14 as a line rc=");
        lx_log_u((unsigned long)(lr < 0 ? -lr : lr));
        lx_log("\n");
        if (!lr)
            free_irq(14, &me);
        return 0;
    }
    lx_log("[kld-tp] controller irq from config ");
    lx_log_u((unsigned long)pdev->irq);
    lx_log(" pin ");
    lx_log_u(pin);
    if (!pdev->irq && pin && ACPI_COMPANION(&pdev->dev)) {
        const int gsi = tp_prt_gsi(ACPI_COMPANION(&pdev->dev)->handle, PCI_SLOT(pdev->devfn), pin - 1u);
        lx_log(" -> _PRT gsi ");
        if (gsi > 0) {
            lx_log_u((unsigned long)gsi);
            lx_pci_set_acpi_irq(pdev, (unsigned int)gsi);
        } else {
            lx_log("none");
        }
    }
    lx_log("\n");
    if (!tp_known)
        return 0;
    lx_acpi_real_gsi = 1;
    gpio = lx_acpi_platform_device_alloc("\\_SB.PGPI");
    lx_acpi_real_gsi = 0;
    if (IS_ERR(gpio)) {
        lx_log("[kld-tp] no gpio controller in the tables\n");
        return 0;
    }
    rc = platform_device_add(gpio);
    lx_log("[kld-tp] gpio controller added rc=");
    lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
    lx_log(gpio->dev.driver ? " driver bound\n" : " NO driver bound\n");
    return 0;
}

int kld_family_init(void)
{
    int rc;

    // the real family has no table blob, so its namespace comes from the kernel and
    // its devices from real firmware. the host --kld-ids mode skips the namespace.
    int we_own_acpi = 0;
    if (host_ids_mode()) {
        lx_log("[i2chid] host mode: acpi provider skipped\n");
    } else if (!lx_acpi_provider_rsdp()) {
    we_own_acpi = 1;
    if ((rc = lx_acpi_set_provider(LX_ACPI_PROVIDER_BROKER))) {
        lx_log("[i2chid] acpi broker provider rc=");
        lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
        lx_log("\n");
        return rc;
    }
    const int board = tp_board = tp_known_board();
    lx_acpi_seed_zero_only = 1;
    if ((rc = lx_acpi_init(board ? tp_seeds : NULL, board ? (int)ARRAY_SIZE(tp_seeds) : 0))) {
        lx_log("[i2chid] acpi namespace bring-up rc=");
        lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
        lx_log("\n");
        return rc;
    }
    }
    if (we_own_acpi) {
    int tp = 0;
    acpi_get_devices("PNP0C50", c54_count_cb, &tp, NULL);
    lx_log("[kld-tp-acpi] PNP0C50 devices: ");
    lx_log_u((unsigned long)tp);
    lx_log(tp ? " (namespace readable)\n" : " (none on this machine; namespace readable)\n");

    tp_find_line();
    c54_negatives();
    // hostile-store gate: map a firmware-reserved page read-only and write it. The kernel must
    // kill this container, because a broker map is not the container's to promote. It must never
    // make the page writable.
    for (int ai = 1; ai < lx_main_argc; ai++)
        if (lx_main_argv[ai] && strcmp(lx_main_argv[ai], "--hostile") == 0) {
            void *hv = lx_os_reserve(4096);
            unsigned long hp = (unsigned long)hv;
            long hr = lx_broker_call(LX_KLD_OP_ACPI_MAP_PHYS, 0x7FFE0000ul, 0x1000, hp, 0);
            lx_log("[kld-c58] hostile map rc=");
            lx_log_u((unsigned long)(hr < 0 ? -hr : hr));
            lx_log(", storing now (must die)\n");
            *(volatile unsigned char *)(uintptr_t)hp = 0x5A;
            lx_log("[kld-c58] FAIL: the store survived\n");
            return -1;
        }
    }
    // the touchpad is switched off or its start guard holds it back: the acpi
    // tables are up, read the battery and the lid and load nothing else.
    if (we_own_acpi && kpower_args() && kpower_only()) {
        (void)kpower_start();
        kpower_wait();
        return 0;
    }
    if ((rc = step("i2c-core-base", kld_init_i2c_core_base)))
        return rc;
    if ((rc = step("pinctrl-meteorpoint", kld_init_pinctrl_meteorpoint)))
        return rc;
    if ((rc = step("intel-lpss", kld_init_intel_lpss)))
        return rc;
    if ((rc = step("intel-lpss-pci", kld_init_intel_lpss_pci)))
        return rc;
    if ((rc = step("i2c-designware-platdrv", kld_init_i2c_designware_platdrv)))
        return rc;
    if ((rc = step("i2c-hid-acpi", kld_init_i2c_hid_acpi)))
        return rc;
    // before hid-multitouch registers the pad, so the handler sees it
    extern int lx_tp_bridge_start(void);
    if (!host_ids_mode() && (rc = lx_tp_bridge_start()))
        return rc;
    if ((rc = step("hid-multitouch", kld_init_hid_multitouch)))
        return rc;
    if (we_own_acpi && tp_known && !lx_pci_sim_active())
        tp_threads();
    else if (we_own_acpi && !lx_pci_sim_active())
        lx_broker_call(LX_KLD_OP_TP_STATE, 0, 0, 0, 0);   // the tables name no touchpad
    // poll-only battery, AC and lid, run only with kurono.kld.acpi.events=1. The kernel then starts
    // the container with --power. A run with no bound touchpad would otherwise exit here, and the
    // power poller keeps the container alive.
    if (!host_ids_mode() && kpower_args()) {
        extern int lx_pci_bound_dev(void);

        (void)kpower_start();
        if (we_own_acpi && !lx_pci_bound_dev())
            kpower_wait();
    }
    return 0;
}

// end of file.
