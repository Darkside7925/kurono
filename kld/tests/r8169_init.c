// r8169 family init plus the in-container r8169 register model.

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/io.h>
#include <linux/pci.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/delay.h>

#include "kimpl/lx_kshim.h"

extern int init_module(void);
extern void lx_result(const char *s);
extern void lx_os_sleep_ns(unsigned long long ns);

#define TXDESC_BASE   0x20
#define RXDESC_BASE   0xe4
#define CHIPCMD       0x37
#define TXPOLL        0x38
#define INTRMASK      0x3c
#define INTRSTATUS    0x3e
#define TXCONFIG      0x40
#define PHYAR         0x60
#define R8169_MAC0    0x00
#define NUM_DESC      256
#define DESC_OWN      0x80000000u
#define FIRST_FRAG    0x20000000u
#define LAST_FRAG     0x10000000u
#define RING_END      0x40000000u
#define RXOK          0x0001u
#define TXOK          0x0004u

static int g_model_on;
static u8 g_reg[0x1000];
static u16 g_phy[32];
static u32 g_intr_status;
static u32 g_tx_idx;
static u32 g_rx_idx;
static int g_tx_frames;
static int g_rx_frames;
static u8 g_rx_buf[2048];
static int g_rx_len;
static volatile int g_tap_hits;

static u8 r8(u32 o) { return g_reg[o & 0xfff]; }
static void w8(u32 o, u8 v) { g_reg[o & 0xfff] = v; }
static u16 r16(u32 o)
{
    o &= 0xffe;
    if (o == INTRSTATUS)
        return (u16)g_intr_status;
    if (o == INTRMASK)
        return (u16)g_intr_status;
    return (u16)r8(o) | ((u16)r8(o + 1) << 8);
}
static u32 r32(u32 o)
{
    o &= 0xffc;
    if (o == INTRMASK)
        return ((u32)(u16)g_intr_status << 16) | (u16)g_intr_status;
    return (u32)r8(o) | ((u32)r8(o + 1) << 8) |
           ((u32)r8(o + 2) << 16) | ((u32)r8(o + 3) << 24);
}
static void w16(u32 o, u16 v)
{
    o &= 0xffe;
    if (o == INTRSTATUS) {
        g_intr_status &= ~(u32)v;
        return;
    }
    if (o == INTRMASK)
        return;
    w8(o, (u8)v);
    w8(o + 1, (u8)(v >> 8));
}
static void w32(u32 o, u32 v)
{
    o &= 0xffc;
    if (o == INTRMASK)
        return;
    w8(o, (u8)v); w8(o + 1, (u8)(v >> 8));
    w8(o + 2, (u8)(v >> 16)); w8(o + 3, (u8)(v >> 24));
}
static u64 r64(u32 o)
{
    return (u64)r32(o) | ((u64)r32(o + 4) << 32);
}

static u32 rdle32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static u64 rdle64(const u8 *p)
{
    return (u64)rdle32(p) | ((u64)rdle32(p + 4) << 32);
}
static void wrle32(u8 *p, u32 v)
{
    p[0] = (u8)v; p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}

static void model_irq(void)
{
    int irq = lx_pci_sim_irq();
    if (irq > 0)
        lx_irq_raise_soft((unsigned int)irq);
}

static void model_tx_rx(void)
{
    u64 tbase = r64(TXDESC_BASE);
    u8 *td = lx_bus_to_va(tbase);
    if (!td)
        return;
    for (int n = 0; n < NUM_DESC; n++) {
        u8 *d = td + (g_tx_idx * 16);
        u32 opts1 = rdle32(d);
        if (!(opts1 & DESC_OWN))
            break;
        u32 len = opts1 & 0x3fff;
        u64 addr = rdle64(d + 8);
        const u8 *src = lx_bus_to_va(addr);
        if (src && len) {
            g_tx_frames++;
            wrle32(d, opts1 & ~DESC_OWN);
            // loop the frame into the next rx descriptor.
            u64 rbase = r64(RXDESC_BASE);
            u8 *rd = lx_bus_to_va(rbase);
            if (rd && len >= 14 && len + 4 <= sizeof(g_rx_buf)) {
                for (int k = 0; k < NUM_DESC; k++) {
                    u8 *r = rd + (g_rx_idx * 16);
                    u32 ropts = rdle32(r);
                    if (!(ropts & DESC_OWN)) {
                        g_rx_idx = (g_rx_idx + 1) % NUM_DESC;
                        continue;
                    }
                    u64 raddr = rdle64(r + 8);
                    u8 *dst = lx_bus_to_va(raddr);
                    if (!dst)
                        break;
                    memcpy(dst, src, len);
                    memset(dst + len, 0, 4);
                    memcpy(g_rx_buf, src, len);
                    g_rx_len = (int)len;
                    wrle32(r + 4, 0);
                    wrle32(r, (ropts & RING_END) | FIRST_FRAG | LAST_FRAG | (len + 4));
                    g_rx_idx = (g_rx_idx + 1) % NUM_DESC;
                    g_rx_frames++;
                    g_intr_status |= RXOK;
                    break;
                }
            }
        }
        g_tx_idx = (g_tx_idx + 1) % NUM_DESC;
    }
    g_intr_status |= TXOK;
    if (g_intr_status & (RXOK | TXOK))
        model_irq();
}

static void model_phy_write(u32 val)
{
    if (val & 0x80000000u) {
        u32 reg = (val >> 16) & 0x1f;
        u16 data = (u16)(val & 0xffff);
        if (reg == 0) {
            // bmcr: a reset completes at once, autoneg stays on.
            data &= ~(u16)0x8000;
        }
        if (reg < 32)
            g_phy[reg] = data;
        w32(PHYAR, 0);
        return;
    }
    u32 reg = (val >> 16) & 0x1f;
    u16 data = reg < 32 ? g_phy[reg] : 0xffff;
    if (reg == 1)
        data |= 0x0004 | 0x0020;   // link up, autoneg complete.
    w32(PHYAR, 0x80000000u | data);
}

static u64 model_read(void *ctx, unsigned long off, int size)
{
    (void)ctx;
    u32 o = (u32)off;
    if (o == CHIPCMD)
        return r8(o) & ~0x10;
    if (size == 1) return r8(o);
    if (size == 2) return r16(o);
    if (size == 4) return r32(o);
    return r32(o) | ((u64)r32(o + 4) << 32);
}

static void model_write(void *ctx, unsigned long off, int size, u64 val)
{
    (void)ctx;
    u32 o = (u32)off;
    u32 v = (u32)val;
    if (size == 1) {
        if (o == CHIPCMD)
            w8(o, (u8)(v & ~0x10u));
        else
            w8(o, (u8)v);
        if (o == TXPOLL && (v & 0x40))
            model_tx_rx();
        return;
    }
    if (size == 2) {
        w16(o, (u16)v);
        if (o == TXPOLL && (v & 0x40))
            model_tx_rx();
        return;
    }
    if (o == PHYAR) {
        model_phy_write(v);
        return;
    }
    w32(o, v);
    if (o == TXPOLL && (v & 0x40))
        model_tx_rx();
}

static void model_setup(void)
{
    struct lx_pci_sim_dev d;
    static const u8 mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };

    memset(g_reg, 0, sizeof(g_reg));
    memset(g_phy, 0, sizeof(g_phy));
    g_intr_status = 0;
    g_tx_idx = g_rx_idx = 0;
    g_tx_frames = g_rx_frames = 0;
    g_rx_len = 0;
    g_tap_hits = 0;
    for (int i = 0; i < 6; i++)
        w8(R8169_MAC0 + (u32)i, mac[i]);
    w32(TXCONFIG, 0x38000000u);    // xid 0x380: rtl8168b.
    w16(0xe2, 0);
    g_phy[0] = 0x1140;
    g_phy[1] = 0x7b24;
    g_phy[2] = 0x001c;
    g_phy[3] = 0xc912;
    g_phy[4] = 0x0de1;
    g_phy[5] = 0x45e1;
    g_phy[9] = 0x0300;
    g_phy[10] = 0x0c00;

    memset(&d, 0, sizeof(d));
    d.vendor = 0x10ec;
    d.device = 0x8168;
    d.subvendor = 0x10ec;
    d.subdevice = 0x8168;
    d.class_code = 0x020000;
    d.revision = 0x10;
    d.config[0x00] = 0xec; d.config[0x01] = 0x10;
    d.config[0x02] = 0x68; d.config[0x03] = 0x81;
    d.config[0x08] = 0x10; d.config[0x09] = 0x00;
    d.config[0x0a] = 0x00; d.config[0x0b] = 0x02;
    d.config[0x2c] = 0xec; d.config[0x2d] = 0x10;
    d.config[0x2e] = 0x68; d.config[0x2f] = 0x81;
    d.bar0_len = 0x1000;
    d.irq = -1;
    if (lx_pci_sim_add(&d)) {
        lx_log("[r8169m] sim pci add failed\n");
        return;
    }
    lx_mmio_sim_reset();
    if (lx_mmio_sim_claim((void *)lx_pci_sim_bar_phys(), 0x1000,
                          model_read, model_write, NULL)) {
        lx_log("[r8169m] mmio claim failed\n");
        return;
    }
    g_model_on = 1;
    lx_log("[r8169m] model device ready\n");
}

int kld_family_init(void)
{
    const char *m = lx_nic_model_name();
    if (m && !strcmp(m, "r8169"))
        model_setup();
    return init_module();
}

static void model_tap(const unsigned char *data, unsigned int len)
{
    if (g_rx_len && (int)len == g_rx_len && !memcmp(data, g_rx_buf, len))
        g_tap_hits++;
}

void kld_family_after_probe(void)
{
    char line[128];
    if (!g_model_on || (lx_nic_model_name() && strcmp(lx_nic_model_name(), "r8169")))
        return;
    for (int i = 0; i < 100 && lx_net_count() == 0; i++)
        msleep(50);
    int idx = lx_net_ifindex_name("eth0");
    struct net_device *dev = idx >= 0 ? __dev_get_by_index(NULL, idx) : NULL;
    if (!dev) {
        lx_result("FAIL no eth0");
        return;
    }
    static const u8 mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    int mac_ok = !memcmp(dev->dev_addr, mac, 6);
    for (int i = 0; i < 100 && !netif_carrier_ok(dev); i++)
        msleep(50);
    int link = netif_carrier_ok(dev);
    lx_net_tap("eth0", model_tap);
    u8 frame[60];
    memset(frame, 0, sizeof(frame));
    for (int i = 0; i < 6; i++) frame[i] = 0xff;
    for (int i = 0; i < 6; i++) frame[6 + i] = mac[i];
    frame[12] = 0x88; frame[13] = 0xb5;
    const char mark[] = "KURONO-R8169-MODEL";
    memcpy(frame + 14, mark, sizeof(mark));
    int rc = lx_net_send_name("eth0", frame, sizeof(frame));
    for (int i = 0; i < 200 && g_tap_hits == 0; i++)
        msleep(10);
    snprintf(line, sizeof(line),
             "%s mac=%d link=%d tx=%d rx=%d tap=%d rc=%d",
             (mac_ok && link && g_tx_frames > 0 && g_rx_frames > 0 && g_tap_hits > 0) ? "PASS" : "FAIL",
             mac_ok, link, g_tx_frames, g_rx_frames, g_tap_hits, rc);
    lx_log("[r8169m] ");
    lx_log_line(line);
    lx_result(line);
}
