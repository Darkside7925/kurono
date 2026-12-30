// tg3 family init and the in-container broadcom register model.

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

#define TG3_BAR_LEN 0x10000u
#define R_MAC_MODE 0x0400u
#define R_MAC_STATUS 0x0404u
#define R_MAC_EVENT 0x0408u
#define R_MAC_ADDR0_HI 0x0410u
#define R_MAC_ADDR0_LO 0x0414u
#define R_MAC_MI_COM 0x044cu
#define R_MAC_MI_STAT 0x0450u
#define R_MAC_MI_MODE 0x0454u
#define R_GRC_MODE 0x6800u
#define R_GRC_MISC_CFG 0x6804u
#define R_GRC_LOCAL_CTRL 0x6808u
#define R_NVRAM_CMD 0x7000u
#define R_NVRAM_STAT 0x7004u
#define R_NVRAM_WRDATA 0x7008u
#define R_NVRAM_ADDR 0x700cu
#define R_NVRAM_RDDATA 0x7010u
#define R_NVRAM_CFG1 0x7014u
#define R_NVRAM_SWARB 0x7020u
#define R_NVRAM_ACCESS 0x7024u
#define R_MEM_WIN_BASE 0x007cu
#define R_MEM_WIN_DATA 0x0084u
#define R_HOSTCC_MODE 0x3c00u
#define HOSTCC_MODE_ENABLE 0x2u
#define HOSTCC_MODE_NOW 0x8u
#define R_STATUS_BLK_HI 0x3c38u
#define R_STATUS_BLK_LO 0x3c3cu
#define R_RXSTD_HI 0x2450u
#define R_RXSTD_LO 0x2454u
#define R_TX_MBOX 0x304u
#define R_INT_MBOX 0x204u
#define SRAM_SEND_RCB 0x100u
#define SRAM_RCV_RET_RCB 0x200u

#define SRAM_FW_MBOX 0x0b50u
#define SRAM_MAC_HI_MBOX 0x0c14u
#define SRAM_MAC_LO_MBOX 0x0c18u

static int g_model_on;
static u32 g_reg[TG3_BAR_LEN / 4];
static u8  g_sram[0x2000];
static u16 g_phy[64];
static u32 g_memwin;
static u32 g_nvram_cmd;
static u32 g_tx_cons, g_rx_prod;
static int g_tx_frames, g_rx_frames;
static u8 g_rx_buf[2048];
static int g_rx_len;
static volatile int g_tap_hits;

static u32 rd32(u32 o) { return g_reg[(o & ~3u) / 4]; }
static void wr32(u32 o, u32 v) { g_reg[(o & ~3u) / 4] = v; }

static u32 sram_read(u32 off)
{
    if (off + 4 > sizeof(g_sram))
        return 0;
    return (u32)g_sram[off] | ((u32)g_sram[off + 1] << 8) |
           ((u32)g_sram[off + 2] << 16) | ((u32)g_sram[off + 3] << 24);
}
static void sram_write(u32 off, u32 v)
{
    if (off + 4 > sizeof(g_sram))
        return;
    g_sram[off] = (u8)v; g_sram[off + 1] = (u8)(v >> 8);
    g_sram[off + 2] = (u8)(v >> 16); g_sram[off + 3] = (u8)(v >> 24);
}

static void mdic(u32 v)
{
    u32 cmd = v & 0x0c000000u;
    u32 phy = (v >> 21) & 0x1fu;
    u32 reg = (v >> 16) & 0x1fu;
    u16 data = (u16)(v & 0xffffu);

    if (phy < 64) {
        if (cmd == 0x04000000u)
            g_phy[reg] = data;
        else if (cmd == 0x08000000u)
            g_phy[reg] = g_phy[reg];
    }
}


static u64 sram_read64(u32 off)
{
    // BDINFO stores the high dword first (TG3_64BIT_REG_HIGH).
    return ((u64)sram_read(off) << 32) | (u64)sram_read(off + 4);
}

static u32 rdle32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static void wrle32(u8 *p, u32 v)
{
    p[0] = (u8)v; p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}

static void model_irq(void)
{
    int irq = lx_pci_sim_irq();
    if (irq <= 0)
        irq = lx_irq_last_soft();
    if (irq > 0)
        lx_irq_raise_soft((unsigned int)irq);
}

static u8 *model_status(void)
{
    u64 a = (u64)rd32(R_STATUS_BLK_LO) | ((u64)rd32(R_STATUS_BLK_HI) << 32);
    return a ? lx_bus_to_va(a) : NULL;
}

static void model_status_work(u32 tx_cons, u32 rx_prod)
{
    u8 *st = model_status();
    if (!st)
        return;
    u32 status = rdle32(st);
    u32 tag = rdle32(st + 4);
    wrle32(st, status | 0x1u);   // SD_STATUS_UPDATED.
    wrle32(st + 4, tag + 1);
    if (rx_prod) {
        st[16] = (u8)rx_prod; st[17] = (u8)(rx_prod >> 8);
    }
    if (tx_cons) {
        st[18] = (u8)tx_cons; st[19] = (u8)(tx_cons >> 8);
    }
    model_irq();
}

static void model_tx_rx(u32 tx_prod)
{
    u64 tbase = sram_read64(SRAM_SEND_RCB);
    u64 rbase = sram_read64(SRAM_RCV_RET_RCB);
    u64 rstd = (u64)rd32(R_RXSTD_LO) | ((u64)rd32(R_RXSTD_HI) << 32);
    u8 *td = tbase ? lx_bus_to_va(tbase) : NULL;
    u8 *rb = rbase ? lx_bus_to_va(rbase) : NULL;
    u8 *rd = rstd ? lx_bus_to_va(rstd) : NULL;
    if (!td || !rb || !rd)
        return;
    if (tx_prod > 511)
        tx_prod &= 511;
    while (g_tx_cons != tx_prod) {
        u8 *d = td + g_tx_cons * 16u;
        u32 hi = rdle32(d), lo = rdle32(d + 4), lf = rdle32(d + 8);
        u32 len = lf >> 16;
        u64 addr = (u64)lo | ((u64)hi << 32);
        const u8 *src = addr ? lx_bus_to_va(addr) : NULL;
        if (!len || !src) {
            g_tx_cons = (g_tx_cons + 1u) & 511u;
            continue;
        }
        if (len > sizeof(g_rx_buf) - 4)
            len = sizeof(g_rx_buf) - 4;
        g_tx_frames++;
        memcpy(g_rx_buf, src, len);
        memset(g_rx_buf + len, 0, 4);
        g_rx_len = (int)len;

        u32 ri = g_rx_prod & 511u;
        // write the frame into the standard rx buffer.
        u32 bidx = ri;
        u8 *bd = rd + bidx * 32u;
        u64 baddr = (u64)rdle32(bd + 4) | ((u64)rdle32(bd) << 32);
        u8 *dst = baddr ? lx_bus_to_va(baddr) : NULL;
        if (dst) {
            memcpy(dst, src, len);
            memset(dst + len, 0, 4);
        }
        // fill the return-status descriptor.
        u8 *sd = rb + (g_rx_prod & 511u) * 32u;
        memset(sd, 0, 32);
        wrle32(sd + 8, (len + 4u) & 0xffffu);
        wrle32(sd + 12, 0);
        wrle32(sd + 20, 0);
        wrle32(sd + 28, 0x00010000u | (bidx & 0xffffu));   // RING_STD | index.
        g_rx_prod++;
        g_rx_frames++;
        g_tx_cons = (g_tx_cons + 1u) & 511u;
    }
    model_status_work(g_tx_cons, g_rx_prod);
}

static void model_tap(const unsigned char *data, unsigned int len)
{
    if (g_rx_len && (int)len == g_rx_len && !memcmp(data, g_rx_buf, len))
        g_tap_hits++;
}

static u64 model_read(void *ctx, unsigned long off, int size)
{
    (void)ctx;
    u32 o = (u32)off & ~3u;
    if (o == R_MAC_MI_COM) {
        u32 v = rd32(o);
        u32 cmd = v & 0x0c000000u;
        u32 reg = (v >> 16) & 0x1fu;
        v &= ~0x20000000u;   // MI_COM_BUSY/START.
        if (cmd == 0x08000000u && reg < 64)
            v = (v & ~0xffffu) | g_phy[reg];
        return v;
    }
    if (o == R_NVRAM_SWARB)
        return 0x00000200u;  // SWARB_GNT1.
    if (o == R_NVRAM_CMD)
        return g_nvram_cmd | 0x00000008u;   // DONE.
    if (o == R_NVRAM_RDDATA)
        return 0;
    if (o == R_MEM_WIN_BASE)
        return 0;
    if (o == R_MEM_WIN_DATA)
        return sram_read(g_memwin);
    if (o == R_MAC_STATUS)
        return rd32(o) | 0x00000004u;   // link.
    if (o == R_MAC_ADDR0_HI)
        return (0x5254u << 16) | 0x5254u;
    if (o == R_MAC_ADDR0_LO)
        return 0x00123460u;
    return rd32(o);
}

static void model_write(void *ctx, unsigned long off, int size, u64 val)
{
    (void)ctx;
    u32 o = (u32)off & ~3u;
    u32 v = (u32)val;
    if (o == R_MAC_MI_COM) {
        mdic(v);
        wr32(o, v);
        return;
    }
    if (o == R_NVRAM_CMD) {
        g_nvram_cmd = v | 0x00000008u;
        return;
    }
    if (o == R_MEM_WIN_BASE) {
        g_memwin = v;
        return;
    }
    if (o == R_MEM_WIN_DATA) {
        sram_write(g_memwin, v);
        return;
    }
    wr32(o, v);
    if (o == R_HOSTCC_MODE && (v & HOSTCC_MODE_ENABLE) && (v & HOSTCC_MODE_NOW))
        model_status_work(g_tx_cons, g_rx_prod);
    if (o == R_TX_MBOX)
        model_tx_rx(v);
}

static void model_setup(void)
{
    struct lx_pci_sim_dev d;
    memset(g_reg, 0, sizeof(g_reg));
    memset(g_sram, 0, sizeof(g_sram));
    memset(g_phy, 0, sizeof(g_phy));
    g_memwin = 0;
    g_nvram_cmd = 0;
    g_tx_cons = 0; g_rx_prod = 0;
    g_tx_frames = g_rx_frames = 0;
    g_rx_len = 0;
    g_tap_hits = 0;

    static const u8 mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x60 };
    u32 hi = 0x484b0000u | ((u32)mac[0] << 8) | mac[1];
    u32 lo = ((u32)mac[2] << 24) | ((u32)mac[3] << 16) |
             ((u32)mac[4] << 8) | mac[5];
    sram_write(SRAM_FW_MBOX, ~0x4b657654u);   // firmware mailbox magic, no 100k wait.
    sram_write(SRAM_MAC_HI_MBOX, hi);
    sram_write(SRAM_MAC_LO_MBOX, lo);
    wr32(R_NVRAM_CFG1, 0x03400001u);   // Atmel flash 1, 512 KiB.

    u32 id = 0xbc050cc0u;   // BCM5755 phy id.
    g_phy[0] = 0x1140;
    g_phy[1] = 0x7b24;
    g_phy[2] = (u16)((id >> 10) & 0xffffu);
    g_phy[3] = (u16)((((id >> 26) & 0x3fu) << 10) | (id & 0x3ffu));
    g_phy[4] = 0x0de1;
    g_phy[5] = 0x45e1;
    g_phy[9] = 0x0300;
    g_phy[10] = 0x1c00;

    memset(&d, 0, sizeof(d));
    d.vendor = 0x14e4;
    d.device = 0x167b;
    d.subvendor = 0x14e4;
    d.subdevice = 0x167b;
    d.class_code = 0x020000;
    d.revision = 0x00;
    d.config[0x00] = 0xe4; d.config[0x01] = 0x14;
    d.config[0x02] = 0x7b; d.config[0x03] = 0x16;
    d.config[0x08] = 0x00; d.config[0x09] = 0x00;
    d.config[0x0a] = 0x00; d.config[0x0b] = 0x02;
    d.config[0x0c] = 0x10; d.config[0x0d] = 0x40;
    d.config[0x2c] = 0xe4; d.config[0x2d] = 0x14;
    d.config[0x2e] = 0x7b; d.config[0x2f] = 0x16;
    // MISC_HOST_CTRL: chiprev 0x0a00 (BCM5755) in the upper half.
    d.config[0x68] = 0x00; d.config[0x69] = 0x00;
    d.config[0x6a] = 0x00; d.config[0x6b] = 0xa0;
    d.bar0_len = TG3_BAR_LEN;
    d.irq = -1;
    if (lx_pci_sim_add(&d)) {
        lx_log("[tg3m] sim pci add failed\n");
        return;
    }
    lx_mmio_sim_reset();
    if (lx_mmio_sim_claim((void *)lx_pci_sim_bar_phys(), TG3_BAR_LEN,
                          model_read, model_write, NULL)) {
        lx_log("[tg3m] mmio claim failed\n");
        return;
    }
    g_model_on = 1;
    lx_log("[tg3m] model device ready\n");
}

int kld_family_init(void)
{
    const char *m = lx_nic_model_name();
    if (m && !strcmp(m, "tg3"))
        model_setup();
    return init_module();
}

void kld_family_after_probe(void)
{
    char line[128];
    if (!g_model_on || (lx_nic_model_name() && strcmp(lx_nic_model_name(), "tg3")))
        return;
    for (int i = 0; i < 100 && lx_net_count() == 0; i++)
        msleep(50);
    int idx = lx_net_ifindex_name("eth0");
    struct net_device *dev = idx >= 0 ? __dev_get_by_index(NULL, idx) : NULL;
    if (!dev) {
        lx_result("FAIL no eth0");
        return;
    }
    static const u8 mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x60 };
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
    const char mark[] = "KURONO-TG3-MODEL";
    memcpy(frame + 14, mark, sizeof(mark));
    int rc = lx_net_send_name("eth0", frame, sizeof(frame));
    for (int i = 0; i < 200 && g_tap_hits == 0; i++)
        msleep(10);
    snprintf(line, sizeof(line),
             "%s mac=%d link=%d tx=%d rx=%d tap=%d rc=%d",
             (mac_ok && link && g_tx_frames > 0 && g_rx_frames > 0 && g_tap_hits > 0) ? "PASS" : "FAIL",
             mac_ok, link, g_tx_frames, g_rx_frames, g_tap_hits, rc);
    lx_log("[tg3m] ");
    lx_log_line(line);
    lx_result(line);
}
