// igc family init plus the in-container igc register model.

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

#define IGC_BAR_LEN   0x20000u
#define R_CTRL        0x00000u
#define R_STATUS      0x00008u
#define R_EECD        0x00010u
#define R_MDIC        0x00020u
#define R_RCTL        0x00100u
#define R_TCTL        0x00400u
#define R_PHPM        0x00e14u
#define R_ICR         0x01500u
#define R_ICS         0x01504u
#define R_IMS         0x01508u
#define R_IMC         0x0150cu
#define R_IVAR0       0x01700u
#define R_MANC        0x05820u
#define R_SWSM        0x05b50u
#define R_SW_FW_SYNC  0x05b5cu
#define R_RDBAL       0x0c000u
#define R_RDBAH       0x0c004u
#define R_RDLEN       0x0c008u
#define R_RDT         0x0c018u
#define R_TDBAL       0x0e000u
#define R_TDBAH       0x0e004u
#define R_TDLEN       0x0e008u
#define R_TDT         0x0e018u
#define R_EERD        0x12014u
#define R_RAL0        0x05400u
#define R_RAH0        0x05404u
#define NUM_DESC      256u

static int g_model_on;
static u8 g_reg[IGC_BAR_LEN];
static u16 g_phy[32];
static u16 g_xmdio[8][64];
static int g_mmd_dev, g_mmd_data;
static u16 g_mmd_addr;
static u32 g_icr, g_ims;
static u32 g_tx_idx, g_rx_idx;
static int g_tx_frames, g_rx_frames;
static u8 g_rx_buf[2048];
static int g_rx_len;
static volatile int g_tap_hits;

static u32 r32(u32 o)
{
    o &= ~3u;
    if (o + 4 > IGC_BAR_LEN)
        return 0;
    return (u32)g_reg[o] | ((u32)g_reg[o + 1] << 8) |
           ((u32)g_reg[o + 2] << 16) | ((u32)g_reg[o + 3] << 24);
}
static void w32(u32 o, u32 v)
{
    o &= ~3u;
    if (o + 4 > IGC_BAR_LEN)
        return;
    g_reg[o] = (u8)v; g_reg[o + 1] = (u8)(v >> 8);
    g_reg[o + 2] = (u8)(v >> 16); g_reg[o + 3] = (u8)(v >> 24);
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
static void wrle64(u8 *p, u64 v)
{
    wrle32(p, (u32)v); wrle32(p + 4, (u32)(v >> 32));
}

static void model_irq(void)
{
    int irq = lx_irq_last_soft();
    if (irq <= 0)
        irq = lx_pci_sim_irq();
    if (irq > 0)
        lx_irq_raise_soft((unsigned int)irq);
}

static void model_tx_rx(void)
{
    u64 tbase = r64(R_TDBAL);
    u8 *td = lx_bus_to_va(tbase);
    u32 tlen = r32(R_TDLEN);
    u32 count = tlen ? tlen / 16u : NUM_DESC;
    if (!td || !count || count > NUM_DESC)
        return;
    for (u32 n = 0; n < count; n++) {
        u8 *d = td + (g_tx_idx * 16u);
        u32 cmd = rdle32(d + 8);
        if (!cmd)
            break;
        u32 type = cmd & 0x00f00000u;
        if (type == 0x00200000u) {
            wrle32(d + 8, 0);
            g_tx_idx = (g_tx_idx + 1u) % count;
            continue;
        }
        u32 len = cmd & 0xffffu;
        u64 addr = rdle64(d);
        const u8 *src = lx_bus_to_va(addr);
        int eop = (cmd & 0x01000000u) != 0;
        if (src && len && len <= sizeof(g_rx_buf)) {
            g_tx_frames++;
            u64 rbase = r64(R_RDBAL);
            u32 rlen = r32(R_RDLEN);
            u32 rcount = rlen ? rlen / 16u : NUM_DESC;
            u8 *rd = lx_bus_to_va(rbase);
            if (rd && rcount && rcount <= NUM_DESC) {
                for (u32 k = 0; k < rcount; k++) {
                    u8 *r = rd + (g_rx_idx * 16u);
                    u64 raddr = rdle64(r);
                    u16 rl = (u16)(r[12] | (r[13] << 8));
                    if (!raddr || rl) {
                        g_rx_idx = (g_rx_idx + 1u) % rcount;
                        continue;
                    }
                    u8 *dst = lx_bus_to_va(raddr);
                    if (!dst)
                        break;
                    memcpy(dst, src, len);
                    memcpy(g_rx_buf, src, len);
                    g_rx_len = (int)len;
                    wrle32(r + 0, 0);
                    wrle32(r + 4, 0);
                    wrle32(r + 8, 0x00000002u);   // EOP.
                    r[12] = (u8)len; r[13] = (u8)(len >> 8);
                    r[14] = 0; r[15] = 0;
                    g_rx_idx = (g_rx_idx + 1u) % rcount;
                    g_rx_frames++;
                    break;
                }
            }
        }
        wrle32(d + 12, 0x00000001u);   // tx wb.status DD.
        wrle32(d + 8, 0);
        g_tx_idx = (g_tx_idx + 1u) % count;
        if (eop)
            break;
    }
    g_icr |= 0x00000080u | 0x80000000u;   // RXT0 | INT_ASSERTED.
    model_irq();
}

static void model_mdic(u32 v)
{
    u32 op = v & 0x0c000000u;
    u32 reg = (v >> 16) & 0x1fu;
    u16 data = (u16)(v & 0xffffu);
    u16 ret = 0;

    if (reg == 13) {
        if (data & 0x4000u) {
            g_mmd_data = 1;
        } else if (data) {
            g_mmd_dev = data & 0x1fu;
            g_mmd_data = 0;
        } else {
            g_mmd_dev = 0;
            g_mmd_data = 0;
        }
        ret = (u16)(g_mmd_dev | (g_mmd_data ? 0x4000u : 0));
        w32(R_MDIC, (v & ~0xffffu) | ret | 0x10000000u);
        return;
    }
    if (reg == 14) {
        int dev = g_mmd_dev & 7;
        if (op == 0x0c000000u) {   // write.
            g_xmdio[dev][g_mmd_addr & 63] = data;
            ret = data;
        } else if (g_mmd_data) {
            ret = g_xmdio[dev][g_mmd_addr & 63];
        } else {
            ret = g_mmd_addr;
        }
        w32(R_MDIC, (v & ~0xffffu) | ret | 0x10000000u);
        return;
    }
    if (op == 0x0c000000u) {
        if (reg < 32) {
            u16 nv = data;
            if (reg == 0)
                nv &= (u16)~0x8000u;
            g_phy[reg] = nv;
        }
        ret = data;
    } else {
        ret = reg < 32 ? g_phy[reg] : 0xffff;
        if (reg == 1)
            ret |= 0x0004u | 0x0020u;
        if (reg == 14)
            ret = g_mmd_data ? g_xmdio[g_mmd_dev & 7][g_mmd_addr & 63] : g_mmd_addr;
    }
    w32(R_MDIC, (v & ~0xffffu) | ret | 0x10000000u);
}

static u64 model_read(void *ctx, unsigned long off, int size)
{
    (void)ctx;
    u32 o = (u32)off & ~3u;
    if (o == R_STATUS)
        return 0x00000083u;   // FD | LU | 1000M.
    if (o == R_EECD)
        return r32(o) | 0x00000200u;
    if (o == R_PHPM)
        return 0x00000100u;   // PHY_RST_COMP.
    if (o == R_ICR) {
        u32 v = g_icr;
        g_icr = 0;
        return v;
    }
    if (o == R_IMS)
        return g_ims;
    if (o == R_MANC || o == R_SWSM || o == R_SW_FW_SYNC)
        return r32(o);
    u32 v = r32(o);
    if (size == 1)
        return (v >> ((off & 3u) * 8u)) & 0xffu;
    if (size == 2)
        return (v >> ((off & 2u) * 8u)) & 0xffffu;
    return v;
}

static void model_write(void *ctx, unsigned long off, int size, u64 val)
{
    (void)ctx;
    u32 o = (u32)off;
    u32 v = (u32)val;
    u32 align = o & ~3u;
    if (size == 4 && o == R_MDIC) {
        model_mdic(v);
        return;
    }
    if (size == 4 && align == R_EECD) {
        w32(align, (v & ~0x00080000u) | 0x00000200u);
        return;
    }
    if (size == 4 && align == R_IMS) {
        g_ims = v;
        return;
    }
    if (size == 4 && align == R_IMC) {
        g_ims &= ~v;
        return;
    }
    if (size == 4 && align == R_ICS) {
        g_icr |= v;
        return;
    }
    if (size == 4 && align == R_ICR) {
        g_icr &= ~v;
        return;
    }
    if (size == 4)
        w32(align, v);
    else {
        u32 cur = r32(align);
        u32 shift = (o & 3u) * 8u;
        u32 mask = ((size == 1 ? 0xffu : 0xffffu) << shift);
        cur = (cur & ~mask) | ((v << shift) & mask);
        w32(align, cur);
    }
    if (align == R_TDT) {
        model_tx_rx();
    } else if (align == R_RDT) {
        // rx tail written when descriptors are armed.
    }
}

static void model_setup(void)
{
    struct lx_pci_sim_dev d;
    static const u8 mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };

    memset(g_reg, 0, sizeof(g_reg));
    memset(g_phy, 0, sizeof(g_phy));
    memset(g_xmdio, 0, sizeof(g_xmdio));
    g_mmd_dev = g_mmd_data = 0;
    g_icr = g_ims = 0;
    g_tx_idx = g_rx_idx = 0;
    g_tx_frames = g_rx_frames = 0;
    g_rx_len = 0;
    g_tap_hits = 0;
    g_phy[0] = 0x1140;
    g_phy[1] = 0x7b24;
    g_phy[2] = 0x001c;
    g_phy[3] = 0xc942;
    g_phy[4] = 0x0de1;
    g_phy[5] = 0x45e1;
    g_phy[9] = 0x0300;
    g_phy[10] = 0x1c00;
    g_xmdio[7][0x20] = 0x0080;
    w32(R_EECD, 0x200);
    w32(R_RAL0, 0x12005452u);
    w32(R_RAH0, 0x80005634u);

    memset(&d, 0, sizeof(d));
    d.vendor = 0x8086;
    d.device = 0x15f3;
    d.subvendor = 0x8086;
    d.subdevice = 0x15f3;
    d.class_code = 0x020000;
    d.revision = 0x03;
    d.config[0x00] = 0x86; d.config[0x01] = 0x80;
    d.config[0x02] = 0xf3; d.config[0x03] = 0x15;
    d.config[0x08] = 0x03; d.config[0x09] = 0x00;
    d.config[0x0a] = 0x00; d.config[0x0b] = 0x02;
    d.config[0x2c] = 0x86; d.config[0x2d] = 0x80;
    d.config[0x2e] = 0xf3; d.config[0x2f] = 0x15;
    d.bar0_len = IGC_BAR_LEN;
    d.irq = -1;
    if (lx_pci_sim_add(&d)) {
        lx_log("[igcm] sim pci add failed\n");
        return;
    }
    lx_mmio_sim_reset();
    if (lx_mmio_sim_claim((void *)lx_pci_sim_bar_phys(), IGC_BAR_LEN,
                          model_read, model_write, NULL)) {
        lx_log("[igcm] mmio claim failed\n");
        return;
    }
    g_model_on = 1;
    lx_log("[igcm] model device ready\n");
}

int kld_family_init(void)
{
    const char *m = lx_nic_model_name();
    if (m && !strcmp(m, "igc"))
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
    if (!g_model_on || (lx_nic_model_name() && strcmp(lx_nic_model_name(), "igc")))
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
    for (int i = 0; i < 200 && !netif_carrier_ok(dev); i++)
        msleep(50);
    int link = netif_carrier_ok(dev);
    lx_net_tap("eth0", model_tap);
    u8 frame[60];
    memset(frame, 0, sizeof(frame));
    for (int i = 0; i < 6; i++) frame[i] = 0xff;
    for (int i = 0; i < 6; i++) frame[6 + i] = mac[i];
    frame[12] = 0x88; frame[13] = 0xb5;
    const char mark[] = "KURONO-IGC-MODEL";
    memcpy(frame + 14, mark, sizeof(mark));
    int rc = lx_net_send_name("eth0", frame, sizeof(frame));
    for (int i = 0; i < 200 && g_tap_hits == 0; i++)
        msleep(10);
    snprintf(line, sizeof(line),
             "%s mac=%d link=%d tx=%d rx=%d tap=%d rc=%d",
             (mac_ok && link && g_tx_frames > 0 && g_rx_frames > 0 && g_tap_hits > 0) ? "PASS" : "FAIL",
             mac_ok, link, g_tx_frames, g_rx_frames, g_tap_hits, rc);
    lx_log("[igcm] ");
    lx_log_line(line);
    lx_result(line);
}
