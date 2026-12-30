// alx family init and the in-container qualcomm atheros register model.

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

#define ALX_BAR_LEN 0x20000u

static int g_model_on;
static u32 g_reg[ALX_BAR_LEN / 4];
static u16 g_phy[64];
static u16 g_phy_ext[8][512];
static u32 g_mdio, g_mdio_extn;
static u32 g_isr_status, g_imr, g_isr_dis;
static u32 g_tx_head, g_rx_head;
static int g_tx_frames, g_rx_frames;
static u8 g_tx_buf[2048];
static u8 g_rx_buf[2048];
static int g_rx_len;
static volatile int g_tap_hits;

static u32 rd32(u32 o) { return g_reg[(o & ~3u) / 4]; }
static void wr32(u32 o, u32 v) { g_reg[(o & ~3u) / 4] = v; }
static u16 le16(const u8 *p) { return (u16)(p[0] | ((u16)p[1] << 8)); }
static u32 le32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static u64 le64(const u8 *p) { return (u64)le32(p) | ((u64)le32(p + 4) << 32); }
static void wle32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }

static void model_irq(void)
{
    int irq = lx_pci_sim_irq();
    if (irq <= 0)
        irq = lx_irq_last_soft();
    if (irq > 0)
        lx_irq_raise_soft((unsigned int)irq);
}

static void model_rx(const u8 *src, unsigned len)
{
    u32 hi = rd32(0x1540u);
    u64 rrd_pa = (u64)rd32(0x1568u) | ((u64)hi << 32);
    u64 rfd_pa = (u64)rd32(0x1550u) | ((u64)hi << 32);
    u32 n = rd32(0x1578u);
    u32 rn = rd32(0x1560u);
    if (!n) n = 512;
    if (!rn) rn = 512;
    if (len > sizeof(g_tx_buf))
        len = sizeof(g_tx_buf);
    u8 *rrd = rrd_pa ? lx_bus_to_va(rrd_pa) : NULL;
    u8 *rfd = rfd_pa ? lx_bus_to_va(rfd_pa) : NULL;
    if (!rrd || !rfd)
        return;
    u32 idx = g_rx_head % n;
    u32 ridx = g_rx_head % rn;
    u64 buf_pa = le64(rfd + ridx * 8u);
    u8 *dst = buf_pa ? lx_bus_to_va(buf_pa) : NULL;
    if (!dst)
        return;
    memcpy(dst, src, len);
    u8 *d = rrd + idx * 16u;
    memset(d, 0, 16);
    wle32(d + 0, (1u << 16) | (idx << 20));   // nor=1, si=idx.
    wle32(d + 12, (len + 4u) | (1u << 31));    // pktlen with fcs, updated.
    memcpy(g_rx_buf, src, len);
    g_rx_len = (int)len;
    g_rx_frames++;
    g_rx_head = (g_rx_head + 1u) % n;
    g_isr_status |= (1u << 15) | (1u << 16);   // tx q0, rx q0.
    if ((g_imr & ((1u << 15) | (1u << 16))) && !g_isr_dis)
        model_irq();
}

static void model_tx(u16 tail)
{
    u32 hi = rd32(0x1544u);
    u64 tpa = (u64)rd32(0x1580u) | ((u64)hi << 32);
    u32 n = rd32(0x1584u);
    if (!n) n = 256;
    u8 *ring = tpa ? lx_bus_to_va(tpa) : NULL;
    if (!ring)
        return;
    int have = 0;
    while (g_tx_head != tail % n) {
        u8 *d = ring + g_tx_head * 16u;
        u16 len = le16(d);
        u32 w1 = le32(d + 4);
        u64 pa = le64(d + 8);
        const u8 *src = pa ? lx_bus_to_va(pa) : NULL;
        if (src && len && have + len <= (int)sizeof(g_tx_buf)) {
            memcpy(g_tx_buf + have, src, len);
            have += len;
        }
        g_tx_head = (g_tx_head + 1u) % n;
        if (w1 & (1u << 31)) {
            if (have) {
                g_tx_frames++;
                model_rx(g_tx_buf, (unsigned)have);
            }
            have = 0;
        }
    }
}

static void model_tap(const unsigned char *data, unsigned int len)
{
    if (g_rx_len && (int)len == g_rx_len && !memcmp(data, g_rx_buf, len))
        g_tap_hits++;
}

static void mdio_write(u32 v)
{
    int ext = (v & 0x40000000u) != 0;
    int is_read = (v & 0x00200000u) != 0;
    u32 reg = ext ? (g_mdio_extn & 0xffffu) : ((v >> 16) & 0x1fu);
    u32 dev = (g_mdio_extn >> 16) & 0x1fu;
    if (ext) {
        if (dev >= 8) dev = 0;
        if (reg >= 512) reg &= 511;
        if (is_read)
            v = (v & ~0xffffu) | g_phy_ext[dev][reg];
        else
            g_phy_ext[dev][reg] = (u16)(v & 0xffffu);
    } else {
        if (reg >= 64) reg &= 63;
        if (is_read)
            v = (v & ~0xffffu) | g_phy[reg];
        else
            g_phy[reg] = (u16)(v & 0xffffu);
    }
    g_mdio = v & ~((1u << 23) | (1u << 27));
}

static u64 model_read(void *ctx, unsigned long off, int size)
{
    (void)ctx;
    u32 o = (u32)off;
    if (o == 0x1414u)
        return g_mdio;
    if (o == 0x1600u)
        return (g_isr_dis ? 0x80000000u : 0u) | g_isr_status;
    if (size == 2 && (o & ~1u) == 0x15f6u)
        return g_tx_head & 0xffffu;
    return rd32(o & ~3u);
}

static void model_write(void *ctx, unsigned long off, int size, u64 val)
{
    (void)ctx;
    u32 o = (u32)off;
    u32 v = (u32)val;
    if (o == 0x1414u) { mdio_write(v); return; }
    if (o == 0x1418u) { g_mdio_extn = v; return; }
    if (o == 0x1400u) {
        if (v & 1u) {
            wr32(0x15e0u, 0);   // dma mac reset clears rfd pidx.
            v &= ~1u;
        }
        wr32(0x1400u, v);
        return;
    }
    if (o == 0x1600u) {
        if (v & 0x80000000u) g_isr_dis = 1;
        else if (v == 0) g_isr_dis = 0;
        g_isr_status &= ~(v & 0x7fffffffu);
        return;
    }
    if (o == 0x1604u) { g_imr = v; wr32(o, v); return; }
    if (size == 2 && (o & ~1u) == 0x15f2u) { model_tx((u16)v); return; }
    if (o == 0x15e0u) { wr32(o, v); return; }
    wr32(o & ~3u, v);
}

static void model_setup(void)
{
    struct lx_pci_sim_dev d;
    memset(g_reg, 0, sizeof(g_reg));
    memset(g_phy, 0, sizeof(g_phy));
    memset(g_phy_ext, 0, sizeof(g_phy_ext));
    g_mdio = g_mdio_extn = 0;
    g_isr_status = g_imr = g_isr_dis = 0;
    g_tx_head = g_rx_head = 0;
    g_tx_frames = g_rx_frames = 0;
    g_rx_len = 0;
    g_tap_hits = 0;

    wr32(0x1488u, 0x0012346au);   // stad0.
    wr32(0x148cu, 0x00005254u);   // stad1.
    g_phy[0] = 0x1140;
    g_phy[1] = 0x796d;
    g_phy[2] = 0x001c;
    g_phy[3] = 0xc942;
    g_phy[4] = 0x01e1;
    g_phy[9] = 0x0300;
    g_phy[0x11] = 0xa800;        // 1000 full resolved + link.
    g_phy[0x12] = 0x0000;
    g_phy[0x13] = 0x0000;
    g_phy_ext[3][8] = 0x0003;
    g_phy_ext[3][9] = 0x0000;

    memset(&d, 0, sizeof(d));
    d.vendor = 0x1969;
    d.device = 0x1091;
    d.subvendor = 0x1969;
    d.subdevice = 0x1091;
    d.class_code = 0x020000;
    d.revision = 0x10;            // rev b0, no cr.
    d.config[0x00] = 0x69; d.config[0x01] = 0x19;
    d.config[0x02] = 0x91; d.config[0x03] = 0x10;
    d.config[0x08] = 0x10; d.config[0x09] = 0x00;
    d.config[0x06] = 0x10; d.config[0x07] = 0x00;   // cap list.
    d.config[0x0a] = 0x00; d.config[0x0b] = 0x02;
    d.config[0x2c] = 0x69; d.config[0x2d] = 0x19;
    d.config[0x2e] = 0x91; d.config[0x2f] = 0x10;
    d.config[0x34] = 0x40;        // pm capability.
    d.config[0x40] = 0x01;
    d.config[0x41] = 0x00;
    d.config[0x42] = 0x03;
    d.bar0_len = ALX_BAR_LEN;
    d.irq = -1;
    if (lx_pci_sim_add(&d)) {
        lx_log("[alxm] sim pci add failed\n");
        return;
    }
    lx_mmio_sim_reset();
    if (lx_mmio_sim_claim((void *)lx_pci_sim_bar_phys(), ALX_BAR_LEN,
                          model_read, model_write, NULL)) {
        lx_log("[alxm] mmio claim failed\n");
        return;
    }
    g_model_on = 1;
    lx_log("[alxm] model device ready\n");
}

int kld_family_init(void)
{
    const char *m = lx_nic_model_name();
    if (m && !strcmp(m, "alx"))
        model_setup();
    return init_module();
}

void kld_family_after_probe(void)
{
    char line[128];
    if (!g_model_on || (lx_nic_model_name() && strcmp(lx_nic_model_name(), "alx")))
        return;
    for (int i = 0; i < 100 && lx_net_count() == 0; i++)
        msleep(50);
    int idx = lx_net_ifindex_name("eth0");
    struct net_device *dev = idx >= 0 ? __dev_get_by_index(NULL, idx) : NULL;
    if (!dev) {
        lx_result("FAIL no eth0");
        return;
    }
    static const u8 mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x6a };
    int mac_ok = !memcmp(dev->dev_addr, mac, 6);
    for (int i = 0; i < 200 && !netif_carrier_ok(dev); i++)
        msleep(50);
    int link = netif_carrier_ok(dev);
    lx_net_tap("eth0", model_tap);
    u8 frame[60];
    memset(frame, 0, sizeof(frame));
    for (int i = 0; i < 6; i++) frame[i] = 0xff;
    for (int i = 0; i < 6; i++) frame[6 + i] = mac[i];
    frame[12] = 0x88; frame[13] = 0xb5;
    const char mark[] = "KURONO-ALX-MODEL";
    memcpy(frame + 14, mark, sizeof(mark));
    int rc = lx_net_send_name("eth0", frame, sizeof(frame));
    for (int i = 0; i < 200 && g_tap_hits == 0; i++)
        msleep(10);
    snprintf(line, sizeof(line), "%s mac=%d link=%d tx=%d rx=%d tap=%d rc=%d",
             (mac_ok && link && g_tx_frames > 0 && g_rx_frames > 0 && g_tap_hits > 0) ? "PASS" : "FAIL",
             mac_ok, link, g_tx_frames, g_rx_frames, g_tap_hits, rc);
    lx_log("[alxm] ");
    lx_log_line(line);
    lx_result(line);
}
